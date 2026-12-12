#!/usr/bin/env python3
"""Interactive curses TUI for GP104 Nouveau pstate, DVFS, and telemetry."""

import argparse
import curses
import glob
import os
import re
import sys
import time


def find_device_paths(bdf: str):
    pci_dir = f"/sys/bus/pci/devices/{bdf}"
    hwmon_dirs = sorted(glob.glob(f"{pci_dir}/hwmon/hwmon*"))
    hwmon_dir = hwmon_dirs[0] if hwmon_dirs else None

    debugfs_dir = f"/sys/kernel/debug/dri/{bdf}"
    if not os.path.isdir(debugfs_dir):
        cards = sorted(glob.glob(f"{pci_dir}/drm/card[0-9]*"))
        if cards:
            idx = os.path.basename(cards[0]).removeprefix("card")
            cand = f"/sys/kernel/debug/dri/{idx}"
            if os.path.isdir(cand):
                debugfs_dir = cand
    return hwmon_dir, debugfs_dir


def read_text(path: str):
    try:
        with open(path, "r", encoding="utf-8") as f:
            return f.read().strip()
    except OSError:
        return None


def read_int(path: str):
    s = read_text(path)
    if s is None:
        return None
    try:
        return int(s)
    except ValueError:
        return None


def read_kv(path: str):
    s = read_text(path)
    out = {}
    if not s:
        return out
    for line in s.splitlines():
        if ":" in line:
            k, v = line.split(":", 1)
            out[k.strip()] = v.strip()
    return out


def parse_pstates(pstate_path: str):
    """Return (list_of_hex_ids, active_idx, is_auto, raw_lines)."""
    s = read_text(pstate_path)
    if not s:
        return [], -1, False, []
    ids = []
    active_idx = -1
    is_auto = False
    lines = s.splitlines()
    for line in lines:
        if line.startswith(("AC:", "DC:", "--:")):
            if " AC" in line or " DC" in line:
                is_auto = True
            continue
        m = re.match(r"^([0-9a-fA-F]{2}):\s*(.*)$", line)
        if m:
            pid = m.group(1).lower()
            rest = m.group(2)
            idx = len(ids)
            ids.append(pid)
            if rest.endswith("*") or " * " in rest:
                active_idx = idx
    return ids, active_idx, is_auto, lines


def write_sys(path: str, value: str):
    t0 = time.monotonic()
    try:
        with open(path, "w", encoding="utf-8") as f:
            f.write(value)
        dt_ms = (time.monotonic() - t0) * 1000.0
        return True, f"wrote '{value}' -> {os.path.basename(path)} ({dt_ms:.1f} ms)"
    except OSError as e:
        dt_ms = (time.monotonic() - t0) * 1000.0
        return False, f"ERR writing '{value}' ({dt_ms:.1f} ms): {e.strerror or e}"


def fmt_bar(pct: float, width: int = 24) -> str:
    pct = max(0.0, min(100.0, pct))
    filled = int(round((pct / 100.0) * width))
    return "[" + "#" * filled + "-" * (width - filled) + f"] {pct:5.1f}%"


def draw_tui(stdscr, bdf: str, hwmon_dir: str, debugfs_dir: str, interval_ms: int):
    curses.curs_set(0)
    stdscr.nodelay(True)
    stdscr.timeout(interval_ms)

    if curses.has_colors():
        curses.start_color()
        curses.use_default_colors()
        curses.init_pair(1, curses.COLOR_CYAN, -1)
        curses.init_pair(2, curses.COLOR_GREEN, -1)
        curses.init_pair(3, curses.COLOR_YELLOW, -1)
        curses.init_pair(4, curses.COLOR_RED, -1)
        curses.init_pair(5, curses.COLOR_BLACK, curses.COLOR_CYAN)
        curses.init_pair(6, curses.COLOR_BLACK, curses.COLOR_GREEN)

    pstate_path = os.path.join(debugfs_dir, "pstate")
    clk_path = os.path.join(debugfs_dir, "clk_status")
    act_path = os.path.join(debugfs_dir, "activity")
    fan_path = os.path.join(debugfs_dir, "fan_status")
    lpwr_path = os.path.join(debugfs_dir, "lpwr")

    status_msg = "Ready (run with sudo for pstate/power1_cap writes)"
    status_err = False
    manual_idx = 0
    history = []

    def render():
        nonlocal manual_idx
        ids, active_idx, is_auto, pstate_lines = parse_pstates(pstate_path)
        if active_idx >= 0:
            manual_idx = active_idx

        clk_kv = read_kv(clk_path)
        act_kv = read_kv(act_path)
        fan_kv = read_kv(fan_path)
        lpwr_kv = read_kv(lpwr_path)

        freq1 = read_int(os.path.join(hwmon_dir, "freq1_input")) if hwmon_dir else None
        freq2 = read_int(os.path.join(hwmon_dir, "freq2_input")) if hwmon_dir else None
        volt = read_int(os.path.join(hwmon_dir, "in0_input")) if hwmon_dir else None
        temp = read_int(os.path.join(hwmon_dir, "temp1_input")) if hwmon_dir else None
        pwr = read_int(os.path.join(hwmon_dir, "power1_input")) if hwmon_dir else None
        cap = read_int(os.path.join(hwmon_dir, "power1_cap")) if hwmon_dir else None
        cap_min = read_int(os.path.join(hwmon_dir, "power1_cap_min")) if hwmon_dir else None
        cap_max = read_int(os.path.join(hwmon_dir, "power1_cap_max")) if hwmon_dir else None
        fan_rpm = read_int(os.path.join(hwmon_dir, "fan1_input")) if hwmon_dir else None
        pwm = read_int(os.path.join(hwmon_dir, "pwm1")) if hwmon_dir else None
        pwm_max = read_int(os.path.join(hwmon_dir, "pwm1_max")) if hwmon_dir else None
        if not pwm_max or pwm_max <= 0:
            pwm_max = 100

        mode = clk_kv.get("mode", "auto" if is_auto else "manual")

        stdscr.erase()
        max_y, max_x = stdscr.getmaxyx()

        def put(y, x, text, attr=0):
            if 0 <= y < max_y and 0 <= x < max_x:
                stdscr.addnstr(y, x, text, max_x - x - 1, attr)

        hdr = f" GP104 Nouveau Control & Telemetry ({bdf})   [q: quit] "
        put(0, 0, hdr.ljust(max(0, max_x - 1)), curses.color_pair(5) | curses.A_BOLD)

        # Mode & P-state selector row
        y = 2
        put(y, 1, "Mode: ", curses.A_BOLD)
        if mode == "auto":
            put(y, 7, " AUTO ", curses.color_pair(6) | curses.A_BOLD)
            put(y, 14, " MANUAL ", curses.A_DIM)
        else:
            put(y, 7, " AUTO ", curses.A_DIM)
            put(y, 14, f" {mode.upper()} ", curses.color_pair(5) | curses.A_BOLD)

        put(y, 26, "P-State: ", curses.A_BOLD)
        x = 35
        for i, pid in enumerate(ids):
            tag = f" {pid} "
            attr = (curses.color_pair(6) | curses.A_BOLD) if i == active_idx else curses.A_NORMAL
            put(y, x, tag, attr)
            x += len(tag) + 1

        # Telemetry block
        y = 4
        core_s = f"{freq1 / 1e6:7.1f} MHz" if freq1 is not None else "    n/a"
        mem_s = f"{freq2 / 1e6:7.1f} MHz" if freq2 is not None else "    n/a"
        volt_s = f"{volt:4d} mV" if volt is not None else "  n/a"
        pol_q8 = fan_kv.get("policy0_input_q8")
        if temp is not None:
            temp_s = f"{temp / 1000.0:5.2f} C"
            if pol_q8 is not None:
                try:
                    temp_s += f" (pol {int(pol_q8) / 256.0:.2f} C)"
                except ValueError:
                    pass
        else:
            temp_s = "  n/a"
        pwr_s = f"{pwr / 1e6:6.2f} W" if pwr is not None else "   n/a"
        cap_s = f"{cap / 1e6:5.1f} W" if cap is not None else "  n/a"
        fan_s = f"{fan_rpm:4d} RPM" if fan_rpm is not None else " n/a"
        pwm_s = f"{pwm * 100 // pwm_max:3d}%" if pwm is not None else " n/a"
        zrpm = fan_kv.get("zero_rpm_max_c", "0")
        zrpm_s = f" [0-RPM<={zrpm}C]" if zrpm and zrpm != "0" else ""

        put(y, 1, f"Core: {core_s}   Memory: {mem_s}   NVVDD: {volt_s}", curses.color_pair(1))
        put(y + 1, 1, f"Power: {pwr_s} / Cap {cap_s}   Temp: {temp_s}   Fan: {fan_s} ({pwm_s}){zrpm_s}")

        # Activity bar
        y = 7
        busy_d = int(act_kv.get("busy_delta", "0") or 0)
        fb_d = int(act_kv.get("fb_busy_delta", "0") or 0)
        tot_d = int(act_kv.get("total_delta", "0") or 0)
        valid = act_kv.get("valid", "0") == "1"
        dvfs_act = act_kv.get("dvfs_active", "0") == "1"
        util = (busy_d * 100.0 / tot_d) if (valid and tot_d > 0) else 0.0
        fb_util = (fb_d * 100.0 / tot_d) if (valid and tot_d > 0) else 0.0
        val_tag = "valid" if valid else "stale"
        dvfs_tag = "active" if dvfs_act else "dormant"
        put(y, 1, f"GR|CE0-3: {fmt_bar(util)}   FB: {fb_util:4.1f}%  ({val_tag}, dvfs: {dvfs_tag})",
            curses.color_pair(2) if valid else curses.color_pair(3))

        # Clock decision & clamp status
        y = 9
        clamped = clk_kv.get("pmu_clamped", "0") == "1"
        clamp_ns = int(clk_kv.get("clamp_time_ns", "0") or 0)
        clamp_cnt = clk_kv.get("clamp_count", "0")
        req_khz = clk_kv.get("gpc_req_khz", "0")
        ceil_khz = clk_kv.get("gpc_pmu_ceiling_khz", "0")
        eff_khz = clk_kv.get("gpc_eff_khz", "0")
        put(y, 1, f"GPC req={req_khz}  ceil={ceil_khz}  eff={eff_khz} kHz")
        clamp_attr = (curses.color_pair(4) | curses.A_BOLD) if clamped else curses.A_NORMAL
        lpwr_s = ""
        if lpwr_kv.get("gr_rppg_inited") == "1":
            if lpwr_kv.get("gr_rppg_allowed") == "1":
                lpwr_st = "ON"
            elif lpwr_kv.get("gr_rppg_user_disable") == "1":
                lpwr_st = "user-off"
            elif lpwr_kv.get("gr_rppg_p0_blocked") == "1":
                lpwr_st = "P0-hold"
            else:
                lpwr_st = "hold"
            spct = lpwr_kv.get("gr_rppg_sleep_pct", "-")
            ecnt = lpwr_kv.get("gr_rppg_entry_count", "0")
            lpwr_s = f"   GR_RPPG: {lpwr_st} (sleep {spct}%, n={ecnt})"
        put(y + 1, 1,
            f"PMU clamp: {'ACTIVE' if clamped else 'none'}   count={clamp_cnt}   total={clamp_ns / 1e6:.1f} ms{lpwr_s}",
            clamp_attr)

        # Raw pstate table
        y = 12
        put(y, 1, "P-State table:", curses.A_BOLD)
        for i, pl in enumerate(pstate_lines[:6]):
            put(y + 1 + i, 3, pl)

        # Controls footer
        fy = max(y + 8, max_y - 4)
        put(fy, 1,
            "Keys: [Left/Right] step pstate  [Up/Down] auto/manual  [1/2/3] P8/P5/P0  [+/-] cap 10W  [b] boot  [q] quit",
            curses.A_BOLD)
        put(fy + 1, 1, f"Status: {status_msg}",
            curses.color_pair(4) if status_err else curses.color_pair(2))
        if history:
            put(fy + 2, 1, "Recent: " + " | ".join(history[-4:]), curses.A_DIM)

        stdscr.refresh()
        return ids, active_idx, mode, cap, cap_min, cap_max

    def do_pstate(label_from: str, target_val: str):
        nonlocal status_msg, status_err
        t0 = time.monotonic()
        ok, status_msg = write_sys(pstate_path, target_val)
        dt_ms = (time.monotonic() - t0) * 1000.0
        status_err = not ok
        if ok:
            history.append(f"{label_from}->{target_val} {dt_ms:.1f}ms")
        curses.flushinp()
        render()

    while True:
        ids, active_idx, mode, cap, cap_min, cap_max = render()
        cur_lbl = ids[active_idx] if 0 <= active_idx < len(ids) else mode

        ch = stdscr.getch()
        if ch == -1:
            continue
        if ch in (ord("q"), ord("Q")):
            break
        elif ch in (curses.KEY_LEFT, ord("h")) and ids:
            target = max(0, manual_idx - 1)
            if target == manual_idx and mode == "manual":
                status_msg = f"already at {ids[target]}"
                status_err = False
            else:
                manual_idx = target
                do_pstate(cur_lbl, ids[target])
        elif ch in (curses.KEY_RIGHT, ord("l")) and ids:
            target = min(len(ids) - 1, manual_idx + 1)
            if target == manual_idx and mode == "manual":
                status_msg = f"already at {ids[target]}"
                status_err = False
            else:
                manual_idx = target
                do_pstate(cur_lbl, ids[target])
        elif ch in (curses.KEY_UP, curses.KEY_DOWN, ord("k"), ord("j")):
            if mode == "auto" and ids:
                do_pstate("auto", ids[manual_idx])
            else:
                do_pstate(cur_lbl, "auto")
        elif ch == ord("a"):
            do_pstate(cur_lbl, "auto")
        elif ch == ord("m") and ids:
            do_pstate(cur_lbl, ids[manual_idx])
        elif ch == ord("b"):
            do_pstate(cur_lbl, "none")
        elif ch in (ord("1"), ord("2"), ord("3")) and ids:
            idx = ch - ord("1")
            if idx < len(ids):
                manual_idx = idx
                do_pstate(cur_lbl, ids[idx])
        elif ch in (ord("+"), ord("="), ord("]")) and hwmon_dir and cap is not None:
            new_cap = cap + 10_000_000
            if cap_max is not None:
                new_cap = min(new_cap, cap_max)
            ok, status_msg = write_sys(os.path.join(hwmon_dir, "power1_cap"), str(new_cap))
            status_err = not ok
            render()
        elif ch in (ord("-"), ord("_"), ord("[")) and hwmon_dir and cap is not None:
            new_cap = cap - 10_000_000
            if cap_min is not None:
                new_cap = max(new_cap, cap_min)
            ok, status_msg = write_sys(os.path.join(hwmon_dir, "power1_cap"), str(new_cap))
            status_err = not ok
            render()


def main():
    ap = argparse.ArgumentParser(description="GP104 Nouveau interactive pstate/telemetry TUI")
    ap.add_argument("--bdf", default=os.environ.get("GP104_BDF", "0000:01:00.0"),
                    help="PCI BDF of the GPU (default: 0000:01:00.0)")
    ap.add_argument("--interval", type=int, default=250,
                    help="Refresh interval in ms (default: 250)")
    args = ap.parse_args()

    hwmon_dir, debugfs_dir = find_device_paths(args.bdf)
    if not os.path.isdir(debugfs_dir):
        print(f"Cannot access debugfs dir {debugfs_dir}. Try running with sudo.", file=sys.stderr)
        return 1

    curses.wrapper(draw_tui, args.bdf, hwmon_dir, debugfs_dir, args.interval)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
