# nouveau-gp104-reclock

Experimental Pascal (`GP104`) reclocking, DVFS, power/thermal management, and hardware telemetry patches for the open-source Linux **Nouveau** driver.

**Current reality:** Right now, the reclocking patches (`0012`–`0039`) **will not work for most Pascal GPUs**. They have only been tested on a single **GeForce GTX 1080 (`GP104-400-A1`, 8 GiB 10 Gbps Micron GDDR5X)** on **Debian 13 (`linux-source-6.12`)**. Expanding support to other Pascal cards — including other GTX 1080 board/VRAM variants, GTX 1070 / 1070 Ti, GTX 1080 Ti / Titan Xp, GTX 1060, and GTX 1050 / 1050 Ti — primarily depends on collecting **hardware reference captures from other GPUs running `nvidia.ko`**.

If you have a Pascal GPU on `nvidia.ko` and want to help make open-source Pascal reclocking work across more cards, see **[Contributing a Reference Capture](#1-contributing-a-pascal-reference-capture-nvidiako)** below — you do **not** need to build or load Nouveau to contribute a capture.

---

## Warning

DO NOT report bugs to upstream Nouveau / Mesa while running this module.

USE AT YOUR OWN RISK. This is an LLM-produced project, only tested on my personal 1080. In particular, the risk of this is significantly higher than regular kernel modules:

1. Installing the PMU is tricky, and if it errors, it can't be removed without a full computer reset.
2. Up-clocking the various onboard clocks could result in overheating, and misconfigured voltages can result in instability and errors.
3. The API surface is quite large, and all moving pieces need to be correct; these haven't yet been verified outside of my machine.

---

## 1. Contributing a Pascal Reference Capture (`nvidia.ko`)

**This is the highest-value contribution right now.** Even if your card is another GTX 1080 (different board partner, 11 Gbps GDDR5X, or different memory vendor), or any other Pascal SKU (**GTX 1070 / 1070 Ti**, **GTX 1080 Ti / Titan Xp**, **GTX 1060**, **GTX 1050 / 1050 Ti**, **Quadro / Tesla Pascal**), a single capture under `nvidia.ko` gives us the VBIOS tables, idle/load BAR0 register diffs, and decoded PMU `SEQ_RUN` memory-clock training scripts needed to generalize the driver.

`tools/collect-pascal-bundle.py` is read-only with respect to the GPU driver (no custom kernel modules or kprobes) and automatically redacts your GPU Serial Number and UUID.

### Prerequisites
1. **NVIDIA proprietary driver (`nvidia.ko`)** currently loaded on your Pascal GPU, with its userspace runtime libraries installed (`libEGL.so.1` + `libGLESv2.so.2` to trigger full **P0** clocks, plus `libcuda.so.1` for **P2**; minimal headless/CUDA-only installs missing NVIDIA's EGL/GLESv2 libraries will only reach P2).
2. **Kernel lockdown / Secure Boot off** (required for root PCI `resource0` and `/proc/kcore` read access):
   ```sh
   cat /sys/kernel/security/lockdown   # needs [none]
   ```
3. **Idle desktop** (~15–20 s with browsers/games closed so `nvidia.ko` settles to P8; multi-monitor or high-refresh setups may idle at P5, which still produces a useful `P5 ↔ P0` capture).
4. **Headless / TTY only:** if no X11/Wayland session is holding `/dev/nvidia0`, enable persistence mode first so `nvidia.ko` keeps the PMU initialized:
   ```sh
   sudo nvidia-smi -pm 1
   ```
5. **C compiler (`gcc`) to build `pmu-sampler` as your normal user** (`collect-pascal-bundle.py` will also auto-build it if missing):
   ```sh
   make -C tools
   ```

### Run the Capture (~40–50 s)

```sh
sudo python3 tools/collect-pascal-bundle.py
# On a multi-GPU system, pass the target PCI BDF explicitly:
sudo python3 tools/collect-pascal-bundle.py --bdf 0000:01:00.0
```

At the end of the run, check the printed **Outcome** block:
- **`Outcome: COMPLETE`** (every phase `ok`, with non-zero decoded `SEQ_RUN` MCLK transitions such as `405 -> 5006 MHz`).
- **`Idle P-State`** and **`Load P-State`** show distinct p-states (e.g. `P8` → `P0`, or `P5` → `P0`).
- Share the generated `pascal-bundle-<chip>-*.tar.gz` archive (for example by opening an issue on this repository). Partial bundles are still useful if a phase fails.

> **Lightweight / fallback modes:**
> - `--no-seq`: skip `pmu-sampler` (VBIOS + idle/P0 BAR0 register snapshots only, ~4 s).
> - `--no-drive`: idle-only snapshot (no workload driving or `pmu-sampler`).

---

## 2. Current Status, Scope & Known Caveats

The repository contains a **41-patch `nouveau.ko` series for Linux 6.12 LTS** (pinned and build-tested against **Debian 13 `linux-source-6.12` `6.12.121-1`** / **`linux-headers-6.12.121+deb13-amd64`**; no Linux 7.x rebase is included in this snapshot), split into three parts:

* **Part 1 — Monitoring & Core Fixes (`0001`–`0011`, no R580 firmware needed):**
  Read-only GP104 clock readback, `hwmon` fixes (`power1_max`, temp hysteresis, live core/memory clocks, PMU fan PWM & tach), Pascal `UFXP8.8` shunt encoding, `clk` error propagation, and per-client `fdinfo` memory/pending-channel diagnostics.
  - `fdinfo` counters (`nouveau-channel-pending-*` in `0011`) measure **pending channel time** (not hardware per-engine execution time), and no code path assigns the encoder category at this revision.
  - If applying Part 1 alone, note that the VBIOS `PWR_CHANNEL TOTAL_GPU` INA3221 rail filter is in `0033`, so verify power readings independently.

* **Part 2 — Experimental R580 Level-2 PMU, Reclocking, DVFS & Power Management (`0012`–`0039`, R580 firmware required):**
  - **Hardware gate:** Gated to **GP104 (`0x134`) with 10 Gbps GDDR5X (`<= 5100 MHz`)** — only verified on a single GeForce GTX 1080 (`GP104-400-A1`, Micron GDDR5X). Captured GDDR5X memory timing replay has **not** been validated on other boards or memory chips; non-GDDR5X GP104 cards (e.g. GDDR5 GTX 1070) no-op the GDDR5X `SEQ` MCLK path.
  - **Thermal safety:** VBIOS `FAN_COOLER` and `FAN_POLICY` tables (up to 8 coolers/policies) are parsed dynamically onto the Level-2 PMU. If PMU fan initialization fails or encounters an unsupported cooler/policy, **all GPC and MCLK boosts above boot clocks are refused**. The experimental `THERM` policy timer (`0031`) is disabled by default.
  - **Clock gating & LPWR (`0034`, `0037`, `0038`):** Pascal ELCG, GP104 static BLCG/SLCG, and PMU LPWR `GR_RPPG` are enabled in the full 41-patch series and remain experimental (`NvLpwrGrRppg=0` to disable `GR_RPPG`; runtime controls in `debugfs/lpwr`).
  - **Untested configurations:** Multi-monitor MCLK switching has not been tested (single-monitor DP at 60 Hz and 144 Hz is tested on the lab card). Mobile/Max-Q Pascal and GP102/GP106/GP107 reclocking are not enabled.

* **Part 3 — Pre-Turing `VM_BIND` Suspend/Resume & VRAM Restoration (`0040`–`0041`, no R580 firmware needed):**
  Fixes Mesa NVK/Zink tiled-texture corruption (`VRAM ↔ TT` per-VA PTE kind preservation) and lazy post-resume VRAM restoration for system-sleep evicted dual-domain BOs on pre-Turing (`Fermi`–`Volta`) GPUs. Applies cleanly either at the tail of the 41-patch series or standalone on stock Linux 6.12 (`nouveau.resume_vram_restore=0` disables placement restore while keeping layout conversion active; see [`docs/quirks-and-findings.md` §8](docs/quirks-and-findings.md#8-pre-turing-vm_bind-suspendresume-tiled-bo-layout--vram-restore-00400041-boundaryverified)).

### Lab GTX 1080 Reference Results (Nouveau + Mesa NVK)

Measured on the author's GeForce GTX 1080 (8 GiB 10 Gbps Micron GDDR5X, GP104-400-A1) on `2560x1440@60Hz` / `2560x1440@144Hz` DisplayPort scanout and headless NVK compute:

| P-State | Core (`GPCCLK`) | Memory (`MCLK`) | `NVVDD` | Board Power | Notes |
|---|---:|---:|---:|---:|---|
| **`07` (P8 idle)** | 139 MHz | 405 MHz | 625 mV | ~15.2–16.2 W | Idle / desktop power saving |
| **`0a` (P5 mid)** | 810 MHz | 810 MHz | 800 mV | ~27.4 W | Mid-clock state |
| **`0f` (P0 boost)** | **1733–1873 MHz** | **5005 MHz** (10 Gbps) | **<= 1068 mV** | ~65–180 W | Full NVK compute / boost (~2.9× stock Nouveau) |

---

## 3. Building & Testing `nouveau.ko` (Linux 6.12 LTS)

### 3.1 Extract the Versioned R580 Firmware Trio (for Part 2 Reclocking)

Download the official `NVIDIA-Linux-x86_64-580.178.04.run` installer from NVIDIA (no `nvidia.ko` installation required on the extraction machine; `python3` + `zstd` required on Python < 3.14):

```sh
sudo python3 tools/extract-gp104-pmu.py \
  NVIDIA-Linux-x86_64-580.178.04.run \
  -o /lib/firmware/nvidia/gp104

python3 tools/extract-gp104-pmu.py --check /lib/firmware/nvidia/gp104
```

This writes 8 non-conflicting versioned files (`acr/{bl,ucode_load}-580.bin`, `sec2/{desc,image,sig}-580.bin`, `pmu/{desc,image,sig}-580.bin`) into `/lib/firmware/nvidia/gp104/` and verifies their SHA-256 digests and PMU SuperSurface `os_ver`. Unpatched kernels continue loading stock `linux-firmware` cleanly, and the patched module falls back to stock firmware if `*-580.bin` is absent.

> **Warning:** Never overwrite unversioned `acr/` or `sec2/` blobs in `/lib/firmware/updates/`. Mixing R580 `acr`/`sec2` with an unpatched kernel wedges SEC2 until a full cold power cycle.

### 3.2 Build `nouveau.ko`

* **Standalone out-of-tree build (no root / no DKMS):**
  ```sh
  ./scripts/build-kmod.sh
  # Produces ./build/nouveau.ko
  ```
* **DKMS install (Linux 6.12 LTS):**
  Install `dkms`, `linux-headers-$(uname -r)`, and `linux-source-6.12` (on Debian/Ubuntu for offline builds), then run:
  ```sh
  sudo ./scripts/install-dkms.sh
  # Uninstall anytime:
  sudo ./scripts/install-dkms.sh --uninstall
  ```
  If your distro packs `nouveau` and `/lib/firmware/nvidia/gp104` into `initramfs`, refresh it once (`sudo update-initramfs -u`) and **reboot** (`sudo reboot`; live `rmmod nouveau` requires stopping display managers and unbinding `vtcon` + PCI HDA audio first — see [`docs/quirks-and-findings.md` §7](docs/quirks-and-findings.md#7-module-reload-snd_hda_intel--driver-switching-hazards-boundaryverified)).
* **Applying directly to a Linux 6.12 LTS kernel tree:**
  ```sh
  # Part 1 only (0001-0011: monitoring & fixes, no R580 firmware needed):
  git -C /path/to/linux am /path/to/nouveau-gp104-reclock/patches/6.12/00{01..11}-*.patch

  # Optional: Part 3 (0040-0041: pre-Turing VM_BIND S3 suspend/resume fixes, standalone-compatible):
  git -C /path/to/linux am /path/to/nouveau-gp104-reclock/patches/6.12/004{0,1}-*.patch

  # Or full 41-patch series (monitoring + experimental R580 reclocking/DVFS/LPWR + S3 fixes):
  git -C /path/to/linux am /path/to/nouveau-gp104-reclock/patches/6.12/*.patch
  ```

### 3.3 Runtime Controls

> **Boot clocks are active by default:** Loading the patched module with `*-580.bin` firmware initializes autonomous PMU fan control and telemetry, but **leaves clocks at VBIOS boot defaults** until you opt in via `debugfs/pstate`, [`tools/gp104-tui.py`](tools/README.md#3-live-nouveau-dashboard-gp104-tuipy), or `nouveau.config=NvClkMode=auto`.

* **Performance state / DVFS (`debugfs/pstate`, `NvClkMode`):**
  ```sh
  # Inspect available p-states and live clocks (`AC:` line):
  sudo cat /sys/kernel/debug/dri/0/pstate

  # Manual p-states (`07` = P8 idle, `0a` = P5, `0f` = P0), `auto` (DVFS), or `none` (boot policy):
  echo 0f   | sudo tee /sys/kernel/debug/dri/0/pstate
  echo auto | sudo tee /sys/kernel/debug/dri/0/pstate
  echo none | sudo tee /sys/kernel/debug/dri/0/pstate

  # Or launch the interactive curses dashboard / controller:
  sudo python3 tools/gp104-tui.py --bdf 0000:01:00.0
  ```
  *(If an integrated GPU is `dri/0`, use `/sys/kernel/debug/dri/1/pstate` or `/sys/kernel/debug/dri/0000:01:00.0/pstate`.)*
* **Fan & power cap (`hwmon` / `sensors`):**
  ```sh
  HWMON=$(echo /sys/bus/pci/devices/0000:01:00.0/hwmon/hwmon*)

  # Manual fan PWM override (1) at ~60% (153/255), or restore autonomous PMU curve (2):
  echo 1   | sudo tee "$HWMON/pwm1_enable"
  echo 153 | sudo tee "$HWMON/pwm1"
  echo 2   | sudo tee "$HWMON/pwm1_enable"

  # Set live TDP power cap in microwatts (e.g. 150 W = 150000000 uW; check power1_cap_min/max):
  echo 150000000 | sudo tee "$HWMON/power1_cap"
  ```
* **Module options (via `nouveau.config=...`):**
  - `NvClkMode=auto|disabled|0x07|0x0a|0x0f`: clock policy (`NvClkModeAC`/`NvClkModeDC` also supported). Note that `NvClkMode` parses numeric pstates with base-0 `kstrtol`, so hex pstates require a `0x` prefix (`0x0a`, `0x0f`), unlike `debugfs/pstate` (`0a`, `0f`, `none`).
  - `NvPmEnableGating=0|1`: toggle Pascal ELCG, `FBPA_CG`, and GP104 static BLCG/SLCG clock gating (default `1`).
  - `NvLpwrGrRppg=0|1`: toggle R580 PMU `LPWR` `GR_RPPG` (default `1`; runtime control in `debugfs/lpwr`).
  - `NvFanZeroRpmC=40..60`: opt-in PMU-native `FAN_STOP` ceiling (default `0`, stock VBIOS; runtime override in `debugfs/fan_zero_rpm`).
* **Top-level module parameters:**
  - `nouveau.resume_vram_restore=0|1`: toggle lazy post-sleep VRAM restoration for system-sleep evicted dual-domain BOs (default `1`; tiled `VRAM ↔ TT` layout conversion in `0040` stays active either way).

---

## 4. Patch Series Breakdown (`0001`–`0041`)

### Part 1 — Monitoring & Core Fixes (`0001`–`0011`, No R580 Firmware Needed)
1. **`0001` (`acr/gm200`):** Fix `gm200_acr_hsfw_ctor()` error path so failed firmware probes do not leave a `name == NULL` node on `acr->hsfw`.
2. **`0002` (`nouveau_hwmon`):** Register `HWMON_P_MAX` (fixing invisible `power1_max`) and scale `iccsense->power_w_max`/`power_w_crit` from VBIOS milliwatts to hwmon microwatts (`* 1000`).
3. **`0003` (`nouveau_hwmon`):** Report absolute temperature hysteresis values in `hwmon`.
4. **`0004` (`clk/base`):** Propagate RAM errors and serialize pstate work.
5. **`0005` (`clk/gp104`):** Add GP104 read-only clock subdev (live AVFS NAFLL `GPCCLK` + `MPLL` readback) and VBIOS `PERF` v0x50 / `vpstate` v0x20 parsers.
6. **`0006` (`therm/gp100`, `nouveau_hwmon`):** Expose PMU-managed fan PWM duty read-only (`0444`, `pwm1_enable = 2`) when `nvkm_pmu_fan_controlled()` is true.
7. **`0007` (`therm/gp100`):** Wire hardware tachometer for `fan1_input`.
8. **`0008` (`bios/iccsense`, `iccsense`):** Support Pascal `POWER_SENSE` v2.0 `UFXP8.8` shunt resistor encoding in microohms with 64-bit math.
9. **`0009` (`nouveau_hwmon`):** Expose live core and memory clock frequencies (`freq1_input`, `freq2_input`).
10. **`0010` (`nouveau_drm`):** Expose per-client memory residency via `fdinfo`.
11. **`0011` (`nouveau_drm`):** Expose per-client pending channel diagnostics via `fdinfo` (`nouveau-channel-pending-*`; pending time only, no encoder category assigned).

### Part 2 — Experimental R580 Level-2 PMU, Reclocking, DVFS & Power Management (`0012`–`0039`)
12. **`0012` (`pmu/gp102`):** R580 Level-2 LS PMU boot (`*-580.bin`), SuperSurface, FBQ `MSGQ` RPC transport, and ACR bootstrap.
13. **`0013` (`acr`/`sec2`):** Versioned R580 `acr/*-580.bin` & `sec2/*-580.bin` support, WPR zero-pad sizing, PMU-delegated `FECS`/`GPCCS` bootstrap, and R580 `SEC2` `UNLOAD` `RESET_PLM` wait.
14. **`0014` (`pmu/gp102`):** PMU `THERM_POLICY` and `FAN_COOLER`/`FAN_POLICY` setup.
15. **`0015` (`therm/gp100`):** Support manual `hwmon` fan PWM override (`pwm1_enable = 1` + `pwm1` / `pwm1_enable = 2` auto) via PMU `FAN_COOLER_SET`.
16. **`0016` (`therm/gp100`):** Expose VBIOS/HW thermal limits and suppress legacy host polling.
17. **`0017` (`pmu/gp102`):** PMU `VOLT` policy setup and `Unit 0x01` PMU-I2C RPC.
18. **`0018` (`volt/gp100`):** PMU-backed Pascal voltage subdev (`hwmon` `in0_input`/`in0_min`/`in0_max`).
19. **`0019` (`iccsense`):** Support Pascal PMU-I2C power telemetry on GP104 (`INA3221` on PLM-locked port 2).
20. **`0020` (`pmu/gp102`):** PMU `VFE`, `CLK`/`NAFLL`, and `PERF` boardobj setup.
21. **`0021` (`pmu/gp102`):** PMU `PMGR` boardobj and power-budget setup.
22. **`0022` (`pmu/gp102`):** Query evaluated `CLK_VF_POINT` boost curve for dynamic `NVVDD`.
23. **`0023` (`pmu/gp102`):** Vblank-synced GDDR5X `MCLK` `SEQ` engine and 10 Gbps profile.
24. **`0024` (`fb/ramgp102`):** VBIOS `M0209` 96-entry GDDR5X `PATRAM` programming and GDDR5X reclocking.
25. **`0025` (`clk/gp104`):** Wire pstate reclocking via `volt`, `ram`, and `pmu`.
26. **`0026` (`pmu/gp102`):** Expose `hwmon` `power1_cap` and closed-loop `PERF` `DOMGRP` TDP throttling.
27. **`0027` (`pmu/gp102`):** `PMU_IDLE` utilization telemetry, `gpu_busy_percent`, and debugfs.
28. **`0028`–`0030`, `0035` (`pmu/gp102`, `nouveau`):** Event-driven NAFLL/MCLK DVFS governor, per-channel two-stage `GPC_FIRST` 8 ms fast-attack (`4 ms` in `0029`, widened to `8 ms` in `0035`), recurring-repaint boost avoidance, and clock-normalized burst work channel classification.
29. **`0031`–`0032`, `0039` (`pmu/gp102`, `nouveau`):** GP104 `fan_status` debugfs (experimental `THERM` policy timer disabled by default), full 3-point VBIOS `FAN_POLICY` curve & mode, and opt-in PMU-native zero-RPM ceiling (`NvFanZeroRpmC`).
30. **`0033` (`iccsense`):** Filter `INA3221` rails via VBIOS `PWR_CHANNEL` `TOTAL_GPU`.
31. **`0034`, `0037` (`therm/gp100`, `nouveau`):** Enable Pascal ELCG, GP102 FBPA clock gating, and GP104 static BLCG/SLCG clock gating tables.
32. **`0036` (`therm/gp100`):** Expose 1/32 °C millidegree precision via `hwmon` `temp1_input`.
33. **`0038` (`pmu/gp102`):** Enable LPWR `GR_RPPG` and add `lpwr` debugfs control.

### Part 3 — Pre-Turing `VM_BIND` Suspend/Resume Fixes (`0040`–`0041`, No R580 Firmware Needed)
34. **`0040` (`nouveau_bo`/`uvmm`/`boa0b5`):** Preserve per-VA PTE kind across pre-Turing (`Fermi`–`Volta`) `VRAM ↔ TT` copy-engine moves (uniform and multi-VA sub-allocated slabs, alias deduplication, fence/remap error handling, blocking unsafe CPU `memcpy` fallback).
35. **`0041` (`nouveau_bo`/`drm`/`uvmm`):** Lazily restore system-sleep evicted dual-domain (`VRAM | GART`) BOs to VRAM on first post-resume UVMM validation (`EXEC`/`VM_BIND`), with 64-cycle abort expiry (`valid_gen_mask`) and `nouveau.resume_vram_restore=0` toggle.

---

## 5. Technical Documentation (`docs/`)

Detailed hardware, firmware, VBIOS, and ABI documentation lives in [`docs/`](docs/README.md):

* **[`docs/README.md`](docs/README.md)** — Architectural overview (why Pascal broke Kepler/Maxwell Nouveau), firmware-independent vs. R580-PMU split, end-to-end boot/reclock/teardown sequence, and research provenance.
* **[`docs/firmware-and-acr.md`](docs/firmware-and-acr.md)** — `PRIV_LEVEL_MASK` Level-2 requirements, `*-580.bin` container layout, ACR WPR padding, PMU-delegated `FECS`/`GPCCS` bootstrap, and clean `DETACH` / `SEC2 UNLOAD`.
* **[`docs/vbios-tables.md`](docs/vbios-tables.md)** — Pascal VBIOS table specifications (`PERF` v0x50, `VPSTATE` v0x20, `VFE` v3.0 IEEE-754 equations, `VOLT`, `BIT 'C'` AVFS, `FAN`, `PMGR` / `UFXP8.8`, `M0209` `PATRAM`).
* **[`docs/pmu-rpc-and-supersurface.md`](docs/pmu-rpc-and-supersurface.md)** — Queue-1 `MSGQ` RPC wire protocol, IRQ synchronization, GP104 R580 (`os_ver = 0x02498436`) SuperSurface memory map, and per-unit RPCs.
* **[`docs/supersurface-layouts.md`](docs/supersurface-layouts.md)** — Complete byte/dword layouts and field encodings for every `BOARDOBJGRP` (`SET` & `GET_STATUS`), `FBQ_MSGQ` async events, and `LPWR` RPCs.
* **[`docs/avfs-and-gddr5x.md`](docs/avfs-and-gddr5x.md)** — `NVVDD` VID PWM, AVFS NAFLL/ADC registers & `VR`/LUT droop protection, GDDR5X `MPLL` + `FBPA` shadow banks + `SEQ` link training, and vblank-synced display scanout.
* **[`docs/dvfs-and-power.md`](docs/dvfs-and-power.md)** — `PMU_IDLE` counters, event-driven DVFS governor (`GPC_FIRST`, repaint deferral, clock-normalized burst classifier), closed-loop `power1_cap` TDP throttling, and idle clock/power gating (ELCG, `FBPA_CG`, BLCG/SLCG, `LPWR GR_RPPG`).
* **[`docs/quirks-and-findings.md`](docs/quirks-and-findings.md)** — Hard-won dev & runtime findings: 48 °C fan cycling vs. R580 (`NvFanZeroRpmC`), `THERM_POLICY` `DTC_VF` halt, INA3221 rail double-counting, idle power breakdown, live Wayland vblank sync, reload/teardown hazards, and pre-Turing `VM_BIND` S3 suspend/resume tiled-BO layout & VRAM restoration (`0040`–`0041`).
* **[`docs/knowns-and-unknowns.md`](docs/knowns-and-unknowns.md)** — Candid ledger of general vs. empirical constants, ~15 undocumented GDDR5X `FBPA` registers, multi-monitor `IMP` limits, and cross-SKU Pascal roadmap.

---

## License

Packaging, scripts (`dkms.conf`, `scripts/`), helper tools (`tools/`), documentation (`README.md`, `docs/`), and original patch additions authored in this repository are licensed under the [MIT License](LICENSE). Patched upstream Linux `drivers/gpu/drm/nouveau` files retain their existing kernel/Nouveau SPDX license headers and copyright notices. No proprietary NVIDIA firmware binaries are distributed in this repository.
