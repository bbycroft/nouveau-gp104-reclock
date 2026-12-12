# GP104 (Pascal) Reclocking Technical Documentation

This directory documents the hardware architecture, VBIOS table formats, Level-2 Falcon security contracts, host ↔ PMU RPC ABI, AVFS clock/voltage control, and GDDR5X link-training sequences used to bring GeForce GTX 1080 (`GP104`, chipset `0x134`) from boot clocks to full P0 performance on the open-source Linux **Nouveau** + **Mesa NVK** stack.

It also explicitly catalogs **what is not yet known** (empirical constants, GTX 1080-specific GDDR5X register sequences, and cross-SKU gaps) so contributors and other driver authors know exactly which pieces are general across Pascal and which still require per-SKU validation.

---

> **Warning:** Experimental kernel patches tested on a single GTX 1080 (`GP104-400-A1`). Do **not** report bugs to upstream Nouveau or Mesa while running this module — see the full safety notice in [`../README.md#warning`](../README.md#warning).

---

## Document Index

| Document | Scope |
|---|---|
| **[`README.md`](README.md)** | Architectural overview (why Pascal broke Kepler/Maxwell Nouveau), firmware-independent vs. R580-PMU split, end-to-end lifecycle, and research provenance |
| **[`firmware-and-acr.md`](firmware-and-acr.md)** | The 3 GP104 PMU programs, `PRIV_LEVEL_MASK` Level-2 requirements, `*-580.bin` container formats, ACR WPR layout/padding, PMU-delegated `FECS`/`GPCCS` bootstrap, and clean `DETACH`/`SEC2 UNLOAD` teardown |
| **[`vbios-tables.md`](vbios-tables.md)** | Pascal VBIOS formats: UEFI ROM pointer relocation, `PERF` v0x50, `VPSTATE` v0x20, `VFE` v3.0 (IEEE-754 equations), `VOLT` v1.0, `CLK` (`BIT 'C'`), `FAN` v1.0, `PMGR` / `POWER_SENSE` v2.0 (`UFXP8.8`), and `M0209` `PATRAM` |
| **[`pmu-rpc-and-supersurface.md`](pmu-rpc-and-supersurface.md)** | Queue-1 16-slot `MSGQ` RPC wire protocol, IRQ synchronization, complete GP104 R580 (`os_ver = 0x02498436`) SuperSurface memory map, and per-unit RPC specifications |
| **[`supersurface-layouts.md`](supersurface-layouts.md)** | Complete byte/dword layouts and field encodings for every `BOARDOBJGRP` (`SET` & `GET_STATUS`), `FBQ_MSGQ` async events, and `LPWR` RPCs |
| **[`avfs-and-gddr5x.md`](avfs-and-gddr5x.md)** | `NVVDD` VID PWM (`0x020340`/`0x020344`), AVFS NAFLL + on-die ADC registers (`0x1e0200..0x136400`), `VR`/LUT droop protection, GDDR5X `MPLL` + `FBPA` shadow banks + `PATRAM`, PMU `SEQ` opcodes, and vblank-synced display scanout |
| **[`dvfs-and-power.md`](dvfs-and-power.md)** | `PMU_IDLE` counters, event-driven DVFS governor (`GPC_FIRST`, repaint deferral, clock-normalized burst classifier), closed-loop `power1_cap` TDP throttling, and idle clock/power gating (ELCG, `FBPA_CG`, BLCG/SLCG, `LPWR GR_RPPG`) |
| **[`quirks-and-findings.md`](quirks-and-findings.md)** | Hard-won dev & runtime findings: 48 °C fan cycling vs. R580 (`NvFanZeroRpmC`), `THERM_POLICY` `DTC_VF` halt, INA3221 rail double-counting, idle power breakdown, live Wayland vblank sync, reload/teardown hazards, and pre-Turing `VM_BIND` S3 suspend/resume tiled-BO layout & VRAM restoration (`0040`–`0041`) |
| **[`knowns-and-unknowns.md`](knowns-and-unknowns.md)** | Ledger of proven vs. empirical values, ~15 undocumented GDDR5X `FBPA` registers, SuperSurface constants, multi-monitor `IMP` limits, and GP102/GP106/GP107/GDDR5 roadmap |

---

## Firmware-Independent Pieces (No R580 PMU Required)

While active Pascal reclocking (`NVVDD`, AVFS `NAFLL`, GDDR5X `MCLK`, `PMGR` TDP, `LPWR GR_RPPG`) requires the extracted R580 Level-2 PMU firmware, **17 of the 41 patches** in `patches/6.12/` are completely firmware-independent and work on stock Nouveau with zero extracted NVIDIA blobs:

| Patches | Subsystem & Scope |
|---|---|
| `0001` | `acr/gm200`: fix `hsfw` leak on firmware load failure |
| `0002`, `0003`, `0009`, `0036` | `hwmon` & `therm/gp100`: `power1_max` visibility/units, absolute temperature hysteresis, live core/memory `freq{1,2}_input`, and 1/32 °C millidegree `temp1_input` (`gp100_temp_get_mc()`) |
| `0004`, `0005` | `clk` & `bios`: RAM error propagation / `nvkm_pstate_work` serialization, Pascal `PERF` v0x50 / `VPSTATE` v0x20 parsing, and GP104 read-only clocks |
| `0006`, `0007` | `therm/gp100`: read-only PMU-managed fan PWM duty (`0x10eb20`/`0x10eb24`) and hardware tachometer (`0x020350`) |
| `0008`, `0033` | `bios/iccsense` & `iccsense`: Pascal `POWER_SENSE` v2.0 `UFXP8.8` shunts and VBIOS `PWR_CHANNEL` `TOTAL_GPU` INA rail filtering |
| `0010`, `0011` | `drm`: `fdinfo` per-client VRAM/GTT residency and pending channel diagnostics |
| `0034`, `0037` | `therm/gp100`, `fb/gp102`, `gr/gp104`: Pascal ELCG (`PTOP` engine IDs), GP102 `FBPA_CG` (`0x9a0000 = 0x43`), and GP104 static BLCG/SLCG clock gating tables |
| `0040`, `0041` | `nouveau_bo`, `uvmm`, `boa0b5`, `drm`: pre-Turing (`Fermi`–`Volta`) `VM_BIND` per-VA PTE kind preservation across `VRAM ↔ TT` moves and lazy post-sleep VRAM restoration (`nouveau.resume_vram_restore`) |

*(Patches `0001`–`0011` and `0040`–`0041` each apply cleanly standalone via `git am` on stock Linux 6.12. Patches `0033`, `0034`, `0036`, and `0037` also execute without `*-580.bin` when running the full 41-patch series on stock firmware, or can be cherry-picked onto `0001`–`0011` with minor context adjustments; note that on GP104 specifically, `0033` only yields live `power1_input` readings when paired with `0019`'s Level-2 PMU I2C proxy for PLM-locked port 2.)*

---

## 1. Why Stock Nouveau Cannot Reclock Pascal

Prior to Turing (`TU102+`), NVIDIA GPUs do not have a GSP-RM processor managing clocks and power behind a high-level RPC interface. On Kepler (`GK104`) and Maxwell (`GM107`/`GM200`), Nouveau programs host-accessible PLLs, discrete VBIOS voltage-ID (`VID`) tables, and GDDR5 `0x10fxxx` `FBPA` registers directly from the CPU (or via Nouveau's own open-source Falcon microcode).

Pascal (`GP100`–`GP108`) broke every layer of that model simultaneously:

1. **No `gp10x/pmu/` in `linux-firmware`:** Upstream `linux-firmware` ships signed 2017 `acr/`, `gr/`, `sec2/`, and `nvdec/` blobs for Pascal, allowing KMS display and Vulkan (`NVK`) at VBIOS devinit clocks, but omits runtime `pmu/` firmware entirely.
2. **Hardware `PRIV_LEVEL_MASK` (`PLM`) enforcement:** On GP104, the physical `NVVDD` core voltage PWM (`0x020340`/`0x020344`), the physical fan PWM (`0x10eb10`/`0x10eb14`), and the `PMGR` I2C bus hosting the `INA3221` board power sensor carry `PRIV_LEVEL_MASK = 0xcf` — CPU (Level-0) and unsigned Falcon (Level-0) writes are **silently dropped in hardware**. Only a NVIDIA-signed Falcon binary running in **Level-2 Light Secure (LS)** mode out of ACR-sealed Write-Protected Region (`WPR`) memory can actuate them.
3. **AVFS Noise-Aware FLLs (`NAFLL`s) replace `GPCPLL`:** Kepler's `GPCPLL` (`0x137000`) does not exist on Pascal (reads `0xbadf5040`). Instead, each GPC (`0x1e0200 + g * 0x400`), `SYS` (`0x136e00`), and `XBAR` (`0x136400`) is driven by a closed-loop **AVFS NAFLL** paired with an on-die voltage-sense **ADC** and an 80-entry voltage-to-frequency Lookup Table (`LUT`) that reacts to sub-microsecond VRM voltage droop in hardware so shaders do not suffer timing-margin traps (`MP trap [STACK_ERROR]`).
4. **Continuous IEEE-754 `VFE` equations replace discrete `VMAP` tables:** `BIT 'P' + 0x0c` (`VOLTAGE`) is empty on Pascal, and `BIT 'P' + 0x20` (`VFE` v3.0) stores chained IEEE-754 `f32` quadratic/min-max/compare equations parameterized by die-fused `SPEEDO`/`IDDQ`, live junction temperature, and voltage (`Perf 3.0` / `Clk 3.0` / `Volt 3.0`).
5. **GDDR5X link training & banked `0x9a0xxx` `FBPA`:** Pascal moved `PFB_FBPA` from `0x10f000` to `0x9a0000` (broadcast) / `0x900000 + i * 0x4000` (unicast) / `0x980000 + i * 0x4000` (multicast). Reaching 10 Gbps (`5005 MHz` effective, `1251 MHz` `DRAMPLL`) requires loading 96 `M0209` `PATRAM` patterns into both subpartitions of each `FBPA`, initializing hidden shadow banks (`0x9a065c = 0x10 / 0x20`), and executing a tightly timed `FB_STOP` → self-refresh → `REFMPLL`/`DRAMPLL` → MRS → hardware link-training script out of PMU SRAM (`Unit 0x02` `SEQ`).
6. **New VBIOS table revisions:** `PERF` bumped to `v0x50` (reordered header fields, GPC removed from `PERF` subentries, MCLK moved to `sub[2]`), `VPSTATE` bumped to `v0x20` (`gpc2clk` 14-bit encoding), and `POWER_SENSE` bumped to `v0x20` (`UFXP8.8` fractional milliohm shunts).

---

## 2. End-to-End Lifecycle in `nouveau-gp104-reclock`

```mermaid
sequenceDiagram
    participant Host as Nouveau (CPU / Level-0)
    participant ACR as ACR HS + SEC2 (Level-2/3)
    participant PMU as R580 LS PMU (Level-2)
    participant HW as GP104 Silicon (NAFLL / VRM / GDDR5X / FAN)

    Note over Host,HW: 1. Driver Init (Cold Boot / modprobe)
    Host->>Host: gp102_pmu_r580_ready() checks all 8 *-580.bin + os_ver
    Host->>ACR: Build WPR1 (zero-padded PMU + SEC2 + FECS + GPCCS), run ucode_load-580
    ACR->>PMU: Verify AES-DM sigs, seal WPR1, prep PMU in Level-2 LS (SCTL=0x7021)
    Host->>ACR: Start SEC2 v2 RTOS, wait for initmsg
    Host->>PMU: gp102_pmu_boot_late(): write 0xffd0 args (dmaIdx=2), start @ 0x5e00
    Host->>PMU: Unit 0x0a ACR_INIT_WPR_REGION + Unit 0x04 LOGGER_INIT (dmaIdx=2)
    Host->>PMU: Parse VBIOS FAN/THERM -> Unit 0x14 THERM_LOAD + Unit 0x12 FAN_LOAD
    Host->>PMU: Init PMU_IDLE counters, LPWR GR_RPPG (opt-out), & DVFS workqueue
    PMU->>HW: Autonomous 200 ms thermal loop drives 0x10eb14 fan PWM

    Note over Host,HW: 2. Lazy First Reclock (VBIOS -> SuperSurface)
    Host->>HW: gp102_ram_patram_init() loads 96 M0209 PATRAM entries (both subp, deferred)
    Host->>PMU: Parse VBIOS VOLT -> RAIL / DEV / POL / VOLT_LOAD / RAIL2
    Host->>PMU: Parse VBIOS VFE + CLK + PERF -> ADC_LOAD / PERF_LOAD / NAFLL_LOAD
    PMU->>HW: Calibrate ADCs & program 80-entry VR LUTs across all active GPC/SYS/XBAR
    Host->>PMU: Query CLK_VF_POINT_STATUS (0x0b8c50) for per-die VFE curve
    Host->>PMU: Seed PERF_STATUS + parse VBIOS PMGR -> I2C / EQU / DEV / CH / POL / PMGR_LOAD

    Note over Host,HW: 3. P-State Switch (e.g. 07 -> 0f)
    Host->>PMU: VOLT_SET_VOLTAGE (VFE-derived NVVDD, e.g. ~931-1068 mV) -> 0x020344 PWM
    Host->>PMU: Clamp GPC to 607.5 MHz, init FBPA shadow banks once (at 405 MHz)
    Host->>PMU: Pre-sleep vblank, ramp FBVDDQ, Unit 0x02 SEQ_RUN (vblank POLL -> FB_STOP -> train -> FB_START)
    Host->>HW: Verify FBPA[i] 0x90x974 & 0xf == 0 across active FBPAs
    Host->>PMU: CLK_VF_CHANGE_INJECT (GPC up to ~1873 MHz, SYS/XBAR scaled in VR mode)

    Note over Host,HW: 4. Clean Teardown (rmmod / unbind / suspend)
    Host->>PMU: Disallow LPWR GR_RPPG, clamp NAFLLs to 607.5 MHz
    Host->>PMU: Step MCLK 5005 -> 810 -> 405 MHz, restore boot NVVDD
    Host->>PMU: Stop optional THERM timer -> PMGR_UNLOAD -> PERF_UNLOAD -> FAN_UNLOAD -> THERM_UNLOAD
    Host->>PMU: Unit 0x0f CMDMGMT DETACH (unlocks 0x10a3c4 bit 4)
    Host->>ACR: SEC2 v2 UNLOAD (unlocks 0x3c4 bit 4 + sleep) + acr/ucode_unload unseals WPR1
```

---

## 3. Methodology, Provenance, & Cleanliness Boundaries

All documentation and kernel code in this repository was produced for hardware interoperability with user-supplied GP104 GPUs and official redistributable Linux driver packages, without access to any proprietary source code, internal manuals, or NDA material.

### Primary Sources & Verification Methods

1. **Published Open NVIDIA Documentation & MIT/GPLv2 Headers (`[Open/HW]`):**
   - **[`NVIDIA/open-gpu-doc`](https://github.com/NVIDIA/open-gpu-doc):** Official public specifications for Pascal `PFB_FBPA` (`pascal/gp100-fbpa.txt`), BIOS BIT/DCB/clock tables (`BIOS-Information-Table/`, `DCB/`, `MemoryClockTable/`, `virtual-p-state-table/`), Falcon security (`Falcon-Security/`), and Turing `TU104` register manuals (`manuals/turing/tu104/{dev_pmgr,dev_display_head,dev_display_withoffset,dev_top}.ref.txt`).
   - **[`NVIDIA/open-gpu-kernel-modules`](https://github.com/NVIDIA/open-gpu-kernel-modules) & Linux-for-Tegra `nvgpu` (`GP106` / `GP10B`):** Published register headers (`dev_fbpa.h`, `dev_therm.h`, `dev_falcon_v4.h`, `dev_fbif_v4.h`, and L4T `nvgpu` `hw_{pwr,therm,trim,fbpa}_gp106.h` / `hw_{pwr,therm}_gp10b.h`), `BINDATA_STORAGE_PVT` firmware archive descriptors (`src/nvidia/src/kernel/core/bin_data_pvt.h`), and the `BOARDOBJ` / `BOARDOBJGRP`, `RM_PMU_SUPER_SURFACE`, `RM_PMU_RPC_*`, `Clk 3.0` (`NAFLL` / `ADC` / `CLK_PROG` / `VF_POINT`), `Volt 3.0`, `VFE 3.0`, `Perf 3.0`, `Fan 2.0`, and `PMGR` data models introduced in Maxwell/Pascal.
2. **Community Open-Source Drivers & Tools (`[Open/HW]`):**
   - **Upstream Linux `nouveau` (`nvkm`):** Especially `ramgk104.c` (whose GDDR5 `RAMCFG`/`RAMMAP`/`TIMING` bitfield formulas still match >80% of Pascal's `0x9a0xxx` `SEQ` register writes once relocated from `0x10f000` to `0x9a0000`), `acr/gm200.c` / `acr/gp102.c`, `sec2/gp102.c`, and `iccsense/base.c`.
   - **[`envytools`](https://github.com/envytools/envytools):** `rnndb` XML register databases, `nvbios`, and `envydis -m falcon -V fuc5`.
3. **Board VBIOS Inspection (`[Open/HW]`):**
   - Direct decoding of the PCIe Expansion ROM (`BAR0 + 0x300000`) cross-checked against known physical board parameters (`1607 / 1733 / 5005 MHz` clocks, `675 kHz` VRM PWM, `27 kHz` fan PWM, `TI INA3221` `0x5449`/`0x3220` IDs and `5/5/2 mΩ` shunt resistors, Micron 10 Gbps GDDR5X straps).
4. **Extracted Falcon Firmware Disassembly (`[Boundary/Verified]`):**
   - Disassembly of the extracted Falcon `fuc5` firmware images (`pmu/image-580.bin`, `sec2/image-580.bin`) using `envydis -m falcon -V fuc5` strictly for host ↔ firmware ABI and interoperability analysis (verifying `RM_PMU_SUPER_SURFACE` offsets, `BOARDOBJGRP` parsing, RPC function dispatch, `FAN_POLICY` / `DTC_VF` behavior, and `RESET_PLM` unlock conditions). Proprietary host kernel (`nv-kernel.o_binary`) and userspace driver binaries were **not** disassembled or inspected beyond locating and extracting the firmware blobs themselves.
5. **Host ↔ Hardware / Firmware Boundary Observation (`[Boundary/Verified]`):**
   - Linux kernel `mmiotrace` and host-side tracepoints observing BAR0/BAR2 MMIO traffic, Queue-1 `MSGQ` command/reply envelopes, `RM_PMU_SUPER_SURFACE` `BOARDOBJGRP` staging buffers, and `Unit 0x02` `SEQ` register-write scripts during idle, compute load, and driver teardown, paired with boundary inspection of Falcon status/error conditions (`SCTL`, `MAILBOX0`, `RESET_PLM`, `flcnStatus`) to diagnose hardware lockouts.
6. **Cold-Boot Hardware Verification on Nouveau + Mesa NVK (`[Boundary/Verified]`):**
   - Every register write, VBIOS parser, and PMU RPC documented here was validated from cold power-on under pure open-source `nouveau.ko` + Mesa `NVK` (zero `nvidia.ko` loaded since power-up), checking hardware lock bits, per-GPC ADC codes, per-FBPA training status (`0x90x974`), Vulkan compute throughput/bit-exactness, and live DisplayPort scanout (`60 Hz` and `144 Hz`).

### Confidence Tags Used in These Docs

* **`[Open/HW]`** — Documented in open specs/headers or directly readable from hardware/VBIOS registers.
* **`[Boundary/Verified]`** — Observed at the host ↔ PMU/MMIO boundary and verified on cold-boot GP104 silicon under Nouveau.
* **`[Empirical/GP104-400]`** — Proven on 10 Gbps Micron GDDR5X GeForce GTX 1080 (`GP104-400-A1`), but exact parametric formula for other Pascal SKUs is not yet confirmed.
* **`[Unknown]`** — Unresolved field, register bitfield, or untested hardware configuration (cataloged in [`knowns-and-unknowns.md`](knowns-and-unknowns.md)).
