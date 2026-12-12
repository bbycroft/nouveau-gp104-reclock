# Event-Driven DVFS, TDP Throttling, & Idle Power Management

This document describes the current opt-in DVFS governor, hardware utilization counters, closed-loop TDP clamping, and idle power-gating stack implemented for GP104 in `nvkm/subdev/pmu/gp102_{dvfs,power,lpwr}.c`, `nvkm/subdev/therm/gp100.c`, `nvkm/subdev/fb/gp102.c`, and `nvkm/subdev/gr/gp104.c`.

All features below leave boot clocks active by default (`NvClkMode` unset) unless explicitly opted in via `nouveau.config=NvClkMode=auto` or `echo auto > /sys/kernel/debug/dri/<N>/pstate`.

---

## 1. `PMU_IDLE` Hardware Counters & `gpu_busy_percent` `[Open/HW]` `[Boundary/Verified]`

GP104's `NV_PPWR` block exposes Level-0 readable hardware activity counters driven by the 540 MHz `PWRCLK` domain (zero PMU RPC overhead):

| Register (PMU offset) | Address | Purpose |
|---|---:|---|
| `NV_PPWR_PMU_IDLE_MASK(i)` | `0x10a504 + i * 0x10` | Engine busy mask (bits `[31:0]`) |
| `NV_PPWR_PMU_IDLE_COUNT(i)` | `0x10a508 + i * 0x10` | 31-bit counter (`& 0x7fffffff`, saturates at ~3.977 s @ 540 MHz); write `BIT(31)` to reset |
| `NV_PPWR_PMU_IDLE_CTRL(i)` | `0x10a50c + i * 0x10` | Mode: `0x2` = `BUSY`, `0x3` = `ALWAYS` |
| `NV_PPWR_PMU_IDLE_MASK_1(i)` | `0x10aa34 + i * 0x08` | Extended engine busy mask (upper CE/engine bits) |

`gp102_pmu_idle_init()` configures three slots:
- **Slot `0` (`GP102_DVFS_BUSY_SLOT`):** `MASK = 0x00380001` (`GR | CE0 | CE1 | CE2`), `MASK_1 = 0x00100000` (`CE3` — tracking `GR | CE0..3` combined), `CTRL = 0x2` (`BUSY`).
- **Slot `1` (`GP102_DVFS_FB_SLOT`):** `MASK = 0x00000080` (`FB`), `MASK_1 = 0`, `CTRL = 0x2` (`BUSY`).
- **Slot `7` (`GP102_DVFS_CLK_SLOT`):** `CTRL = 0x3` (`ALWAYS`, 540 MHz reference).

### Harvesting & `gpu_busy_percent`
- A single owner (`pmu->idle_lock`) harvests and resets the hardware counters into 64-bit monotonic accumulators (`idle_{busy,fb,total}_ticks`) whenever `0 < total < 0x7fffffff` and `elapsed_ns < 3.8 s` (`GP102_IDLE_MAX_VALID_WINDOW_NS`). External callers enforce `GP102_IDLE_MIN_HARVEST_NS = 5 ms`; the fast-attack path uses a non-resetting raw snapshot (`gp102_pmu_idle_snapshot_raw()`).
- PCI sysfs **`gpu_busy_percent`** (`0444`) diffs the monotonic accumulators once `dtotal >= 27,000,000` ticks (`>= 50 ms` @ 540 MHz) to prevent frame-phase aliasing from rapid readers, returning `min(100, (dbusy * 100 + dtotal / 2) / dtotal)`.

---

## 2. Event-Driven DVFS Governor (`gp102_dvfs.c`) `[Boundary/Verified]`

### 2.1 Activation, 0-Wakeup Dormancy, & Event Kicks
- Active only when `ustate == -2` (`auto`). Runs on `system_highpri_wq` with a **`33 ms`** poll period (`GP102_DVFS_POLL_MS`).
- **Zero-wakeup dormancy:** When at `P8` (`cur == 0`), `util == 0`, `avg_load == 0`, and `cur_gpc_khz <= min_gpc` for `15` consecutive ticks (`~500 ms`, `GP102_DVFS_IDLE_SLEEP_TICKS`), the governor clears `dvfs_active` and stops rescheduling.
- **Event wakeups:** `gp102_pmu_dvfs_kick()` (lockless `dvfs_gen++` + `dvfs_active` CAS) wakes the workqueue on `nvkm_clk_ustate()` changes, CRTC active-state changes (`nv50_disp_atomic_commit_tail()`), and fence submissions (`nouveau_fence_emit()` / `gp102_pmu_dvfs_busy_begin()` on GFX channel idle → busy transitions).

### 2.2 Clock-Normalized Per-Channel Burst Classifier (`nouveau_fence.c`)
To keep desktop compositors from triggering unnecessary P0 jumps without adding latency to real 3D/compute workloads, each GFX channel tracks a clock-normalized work EMA (`1 GHz`-equivalent microseconds):
- On GFX channel busy → idle (`nouveau_fence_acct_locked()`):
  ```text
  burst_us = min(dvfs_burst_ns / 1000, 200000)
  avg_gpc  = (dvfs_burst_start_gpc_khz + cur_gpc_khz) / 2
  work_us  = min(burst_us * avg_gpc / 1_000_000, 200000)
  ```
- EMA update (`dvfs_ema_work_us`): first sample sets directly; if `work_us >= 3000`, immediately takes `max(ema, work_us)`; otherwise decays smoothly via `(ema * 3 + work_us) / 4`.
- On the next idle → busy submission (`nouveau_fence_emit()`), the channel's fast-attack class is:
  - `samples < 2 || ema >= 3000` → **`DIRECT_P0`**
  - `ema >= 1500` → **`GPC_FIRST`**
  - `ema < 1500` → **`NONE`** (light desktop/compositor channels bypass fast-attack entirely).

### 2.3 Two-Stage Fast-Attack (`hrtimer`)
On a qualifying GFX idle → busy edge, an `hrtimer` fires after **`8 ms`** (`GP102_DVFS_ATTACK_NS`, with `GP102_DVFS_ATTACK_MIN_TICKS = 3,600,000` ≈ `6.7 ms` @ 540 MHz and `20 ms` cooldown). The hardirq callback performs zero MMIO—it checks `gfx_pending_chans > 0 && !clk->waiting`, sets `dvfs_fast_attack = 1`, and queues `dvfs_work`:
- Micro-window utilization: `feff = max(fgr, min(100, ffb * 2))`, requiring `feff >= 75`.
- **Stage 1 (`GPC_FIRST`):** On non-P0, boosts `GPCCLK` up to the current MCLK rung's voltage-safe ceiling (`gp102_pmu_dvfs_non_p0_max_gpc(cur)`, bounded by `gp102_pmu_vf_gpc_for_uv(mclk_min_uv)`), and arms a **`16 ms`** `CONFIRM_P0` timer if the same burst sequence (`dvfs_burst_end_seq`) is still pending and not in backoff.
- **Stage 2 (`DIRECT_P0` or `CONFIRM_P0`):** If `fgr >= 85 || ffb >= 25` (with unchanged burst sequence for `CONFIRM_P0`), jumps directly to `P0` (`nvkm_clk_astate(clk, state_nr - 1)`), marking `dvfs_p0_confirmed = false` with a **`500 ms`** confirmation deadline (`dvfs_p0_spec_deadline`).
- **Speculative P0 confirmation & backoff:** Requires 2 ticks with raw `util >= 25%` to confirm (`dvfs_p0_confirmed = true`). If unconfirmed after `500 ms` (or `15` ticks), steps down to `P5` and sets a **`15 s`** `CONFIRM_P0` backoff (`GP102_DVFS_CONFIRM_BACKOFF_MS`).

### 2.4 Outer MCLK / P-State Loop & Inner NAFLL `GPCCLK` Loop (`33 ms`)
Effective utilization combines GR/CE and FB activity: `util = max(gr_util, min(100, fb_util * 2))` (also max'd with any mid-tick `dvfs_burst_snap`), smoothed via `avg_load = (prev_avg_load + util) / 2`.

- **Multi-head P0 MCLK pinning:** When `gp102_pmu_find_sync_head()` reports `active_heads >= 2`, `MCLK` is pinned to `P0` (`5005 MHz`) while the inner `GPCCLK` + `NVVDD` loop still scales smoothly.
- **Single-head MCLK promotion** (skips `P5` upward; `P5` is a step-down landing pad only):
  - `avg_load >= 80` → immediate confirmed `P0`.
  - `util >= 85` or (`avg_load >= 50` while `cur_gpc` is within 2 NAFLL steps of `max_gpc`) for `2` ticks (`~66 ms`) → confirmed `P0`.
- **MCLK demotion & hysteresis:**
  - When `avg_load <= 15 && util < 45`, increments `dvfs_cool_ticks`:
    - `P0 → P5`: `90` ticks (`~3.0 s`) with an open GFX context, `45` ticks (`~1.5 s`) without, or `15` ticks (`~500 ms`) for unconfirmed speculative `P0`.
    - `P5 → P8`: `45` ticks (`~1.5 s`) with an open GFX context, `30` ticks (`~1.0 s`) without.
  - `dvfs_cool_ticks` hard-resets only on `avg_load >= 45 || util >= 75`; brief desktop blips only decrement it by 2 so 1 Hz repaints cannot stall `P5 → P8` cooldown.
- **Inner NAFLL `GPCCLK` scaling (`12.65625 MHz` NDIV step, min step `>= 2` NDIVs unless clamping):**
  - **Recurring-repaint deferral:** At `P8` floor (`cur == 0 && cur_gpc == min_gpc && prev_avg <= 10 && !gfx_pending_chans`), defers speculative GPC boosts for an already-completed burst while keeping its load in `dvfs_avg_load` so a second consecutive busy tick can boost.
  - **Deadbands:** `P0` uses `db_hi = 75`, `db_lo = 45`, `target = 62` (with a `vf_p0_knee_gpc_khz` floor when `util > 12 || avg_load > 15`); `P8`/`P5` use `db_hi = 30`, `db_lo = 15`, `target = 25`.
  - **Ramp-up / glide-down:** `util >= 85` jumps to `max_gpc`; `avg/util > db_hi` scales proportionally (`max(cur_gpc * max(avg, util) / target, cur_gpc + 2 steps)`). `avg_load < db_lo` for `4` ticks (`~132 ms`) glides halfway toward the proportional target, snapping to `floor_gpc` when `avg <= 12 && util <= 12`.
  - **Thermal VFE & TDP ceilings:** In `P0`, `gp102_pmu_vf_refresh_maybe()` refreshes evaluated `CLK_VF_POINT_STATUS` (`0x0b8c50`) every `2 s` for the live thermal boost ceiling (`vf_max_gpc_khz <= volt_cfg.rel_max_uv`). Upward steps are suppressed while `tdp_gpc_cap_khz` is active and `cur_gpc >= tdp_cap - 1 step`.

---

## 3. Closed-Loop TDP Throttling (`gp102_power.c`, `gp102.c`) `[Boundary/Verified]`

1. **VBIOS power limits:** `gp102_pmu_parse_pwr_bios()` parses `BIT 'P' + 0x2c` (`PWR_POLICY` v0x30) `tgp_idx` (`TOTAL_GPU`, class `0x01`) for `min_mw / rated_mw / max_mw` (e.g. `100 / 200 / 216 W` on `1458:3702`), plus any `DOMGRP` policy (`WORKLOAD_SINGLE_1X` `0x05` / `PROP_LIMIT` `0x04`) sharing `rated_mw` into `cap_pol_mask`.
2. **Live `hwmon` `power1_cap` writes:** `gp102_pmu_power_cap_set()` validates `[min_mw, max_mw]`, updates offsets `+0x10 / +0x20 / +0x24 / +0x2c` in SuperSurface `0x01bcf0 + 0xa0 + i * 0x1e0` for every policy in `cap_pol_mask`, flushes FB (`0x70000`), and sends `BOARDOBJGRP_SET` (`Unit 0x18, classId 0x29`), rolling back on non-zero `flcnStatus`.
3. **Async `PERF DOMGRP` feedback:** When live INA3221/BA13HW power exceeds the policy cap, the PMU emits an async `FBQ_MSGQ` (`0x010200`) event (`unit = 0x13`, `size >= 0x28`, `eventType = 0`) carrying two `DOMGRP` limits (`w[7]` and `w[10]` as `gpc2clk` in 2× kHz; `0xffffffff` = uncapped).
4. **Host clamp:** `gp102.c` computes `cap_khz = min(w[7], w[10]) / 2` (or `0` when uncapped), stores `pmu->tdp_gpc_cap_khz`, and schedules `pmu->tdp_work` → `gp102_pmu_gpc_volt_apply()` under `gpc_lock`, clamping `GPCCLK` (floored at `607.5 MHz` / NDIV `48`), stepping `NVVDD` down to `max(vf_target_uv, mclk_min_uv)`, and recording `clamp_active / clamp_count / clamp_total_ns` for `debugfs/clk_status`.

---

## 4. Idle Power Stack (Clock Gating & `LPWR GR_RPPG`) `[Open/HW]` `[Boundary/Verified]`

### 4.1 Hardware Clock Gating (`NvPmEnableGating=1`, default on Pascal)
- **Pascal ELCG (`therm/gp100.c`):** `gp100_clkgate_engine_mask()` enumerates active `PTOP` engine IDs (`0..23`) from `device->top->device`. `gp100_clkgate_enable()` programs `0x020200 + i * 4` (`ENG_MANT`/`ENG_FILTER` `0xff00 → 0x4500`), sets `0x020288 = 0x1000` and `0x02028c = 0x1000`, and switches `ENG_CLK` `RUN → AUTO` (`0x00ff → 0x0045`); `gp100_clkgate_fini()` restores `0x0044` (`RUN`).
- **GP102 `FBPA_CG` (`fb/gp102.c`):** Writes `{ 0x9a0000, 1, 0x00000043 }` (broadcast FBPA clock gating).
- **GP104 static BLCG / SLCG tables:**
  - `therm/gp100.c` (`gp102_clkgate_sys_pack`, chipsets `0x132..0x138`): PBUS (`0x1c00/1c04`), PFIFO (`0x26a4/26ac`), THERM SLCG (`0x206b8 = 0x8`, errata bit 3 clear), XVE/XP3G (`0x884e8/884ec/8e000`), CE (`0x104200/104204`), and chiplet/PRI ring (`0x10c07c/10d07c/10e07c/10e17c/1200a8`).
  - `fb/gp102.c`: FBHUB + LTC BLCG/SLCG (`gp102_fb_clkgate_pack`).
  - `gr/gp104.c`: GR, XBAR, and PERF static BLCG/SLCG tables.

### 4.2 PMU `LPWR GR_RPPG` (`gp102_lpwr.c`, `NvLpwrGrRppg=1`)
Requires the R580 PMU (`os_ver = 0x02498436`). Enables GR HW PG FSM (`ENG_HOLDOFF`, `BIT(3)`) + SM SRAM retention (`GR_RPPG`, `BIT(9)`) with `idleCycles = 108,000` (`200 µs` @ 540 MHz) and `ppuCycles = 54,000` (`100 µs`).

**Strict `ALLOW`/`DISALLOW` parity & hold points:** `GR_RPPG` is allowed only when `lpwr_gr_ready && !lpwr_gr_user_disable && !lpwr_gr_p0_blocked && lpwr_gr_hold_cnt == 0`. On any `DISALLOW` with `wait_wakeup = true`, the host follows up with `STATS_GET` (`Unit 0x03, func 0x07`) in the same LPWR task queue as a synchronous wakeup barrier ensuring `ENG_HOLDOFF` has released. `GR_RPPG` is held disallowed across:
1. `GR` init/fini (`gr/gf100.c`: `gf100_gr_init()` / `gf100_gr_fini()`).
2. `FECS` golden-context generation (`gr/gf100.c`: `gf100_grctx_generate()`).
3. `FECS` ctxsw pause/resume (`gr/gf100.c`: `gf100_gr_fecs_stop_ctxsw()` / `start_ctxsw()`).
4. `P0` pstate (`pstate_idx == pstate_idx_p0` or `mclk >= 4000 MHz`).
5. `MCLK` `SEQ` transitions (`gp102_mclk.c`: `gp102_pmu_mclk_set()`).
6. `ACR_BOOTSTRAP_FALCON` (`gp102.c`: `FECS`/`GPCCS` reset).
7. PMU teardown (`gp102_pmu_fini()` → `gp102_pmu_lpwr_fini_locked()`).
8. Manual user disable (`echo 0 > /sys/kernel/debug/dri/<N>/lpwr`).

---

## 5. Control & Telemetry Interfaces

| Interface | Location | Values / Purpose |
|---|---|---|
| `NvClkMode` (`AC`/`DC`) | `nouveau.config=...` | `disabled` (default, boot clocks), `auto`, or `0x`-prefixed hex pstate (`0x07`, `0x0a`, `0x0f`; base-0 `kstrtol` — bare `0a`/`0f` without `0x` only work in `debugfs/pstate`, which also uses `none` for boot policy) |
| `NvPmEnableGating` | `nouveau.config=...` | `1` (default) / `0` — Pascal ELCG, `FBPA_CG`, GP104 static BLCG/SLCG |
| `NvLpwrGrRppg` | `nouveau.config=...` | `1` (default) / `0` — PMU `LPWR GR_RPPG` SM SRAM retention gating |
| `NvFanZeroRpmC` | `nouveau.config=...` | `0` (stock VBIOS) or `40..60` °C — opt-in PMU-native `FAN_STOP` ceiling (5 °C hysteresis) |
| `NvThermPolicyTimer` | `nouveau.config=...` | `0` (default) — experimental `THERM` func 2 timer (leave `0`; see [`quirks-and-findings.md`](quirks-and-findings.md)) |
| `pstate`, `activity`, `clk_status`, `fan_status`, `fan_zero_rpm`, `lpwr` | `/sys/kernel/debug/dri/<N>/` | Live pstate/DVFS control (`07`/`0a`/`0f`/`auto`/`none`), `PMU_IDLE` counters, VFE/TDP clamp status, `FAN` `GET_STATUS`, zero-RPM override, and `LPWR` stats (`1`/`0`/`reset`) |
| `gpu_busy_percent` | `/sys/bus/pci/devices/<bdf>/` | 50 ms-smoothed `GR | CE0..3` busy percentage (`0..100`) |
| `power1_cap{,_min,_max}`, `freq{1,2}_input`, `temp1_input` | `/sys/class/hwmon/hwmon*/` | Live TDP cap (**µW**), live core/memory clocks (Hz), 1/32 °C junction temperature (m°C) |
