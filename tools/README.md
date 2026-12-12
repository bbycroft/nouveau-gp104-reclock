# Pascal Nouveau Reclocking Tools

Portable utilities for Pascal hardware reference captures under `nvidia.ko`, R580 firmware extraction, and live Nouveau monitoring/control.

## 1. Contributing a stock-driver capture (`collect-pascal-bundle.py` + `pmu-sampler`)

If you have a Pascal card running `nvidia.ko`, this collects the VBIOS ROM, idle and P0 BAR0 register snapshots, redacted `nvidia-smi -q`, and live decoded `SEQ_RUN` MCLK programming scripts into one `pascal-bundle-<chip>-*.tar.gz` archive (GPU Serial Number and UUID are automatically redacted).

```sh
make -C tools
sudo python3 tools/collect-pascal-bundle.py
# Multi-GPU systems:
sudo python3 tools/collect-pascal-bundle.py --bdf 0000:01:00.0
```

- Requires kernel lockdown disabled (`cat /sys/kernel/security/lockdown` → `[none]`), `gcc` (to compile `pmu-sampler`), and NVIDIA's EGL/GLESv2 + CUDA runtime libraries (`libEGL.so.1` + `libGLESv2.so.2` to trigger full **P0** clocks; `libcuda.so.1` alone clamps to **P2** on Pascal).
- On headless/TTY systems without an active X11/Wayland session on the GPU, run `sudo nvidia-smi -pm 1` first so `nvidia.ko` keeps the PMU initialized.
- Lightweight fallback modes: `--no-seq` (VBIOS + BAR0 snapshots only, strictly read-only BAR0 mapping, ~4 s) and `--no-drive` (idle-only snapshot).

Standalone `pmu-sampler` usage (under `nvidia.ko` or `nouveau`):
```sh
make -C tools
sudo tools/pmu-sampler -b 0000:01:00.0 -d 35 --dump-seq seq-trace.txt -o trace.jsonl
```

## 2. R580 firmware extraction (`extract-gp104-pmu.py`)

Extracts the matched R580 (`580.178.04`) ACR, SEC2, and PMU firmware files under non-conflicting `*-580.bin` names from an official NVIDIA `.run` installer without installing `nvidia.ko` or touching stock unversioned firmware:

```sh
sudo python3 tools/extract-gp104-pmu.py NVIDIA-Linux-x86_64-580.178.04.run \
  -o /lib/firmware/nvidia/gp104

python3 tools/extract-gp104-pmu.py --check /lib/firmware/nvidia/gp104
```

## 3. Live Nouveau dashboard (`gp104-tui.py`)

Zero-dependency curses dashboard for patched Nouveau clocks, voltage, power, fan (including `zero_rpm_max_c`), `GR|CE0-3`/`FB` activity, `LPWR GR_RPPG` state, and interactive pstate / `auto` DVFS / `power1_cap` control (`a` = auto, `1`–`3` or arrows = manual pstates, `+/-` = 10 W power-cap steps, `b` = boot/`none` policy, `q` = quit):

```sh
sudo python3 tools/gp104-tui.py --bdf 0000:01:00.0
```
