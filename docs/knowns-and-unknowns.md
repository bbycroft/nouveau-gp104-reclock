# Knowns, Empirical Constants, Unknowns, & Roadmap

A core goal of this documentation is separating **what is fully understood and derived from hardware/VBIOS** from **what currently relies on GP104-400 empirical captures or remains unimplemented**.

---

## 1. Summary Matrix: General vs. Empirical vs. Unknown

| Subsystem | What We Know & Parse Dynamically | What Remains Empirical / Unknown |
|---|---|---|
| **VBIOS `PERF` / `VPSTATE` / `ICCSENSE`** (`0005`, `0008`, `0019`, `0033`) | `PERF` v0x50, `VPSTATE` v0x20 (`gpc2clk / 2`), `POWER_SENSE` v2.0 `UFXP8.8` shunt encoding, and `PWR_CHANNEL` `TOTAL_GPU` INA rail filtering (`0033`) are general across Pascal (`GP102`–`GP108`). | Ladder subentries `se[1..3]` in `VPSTATE` v0x20 are passed to PMU `VPSTATE` (`0x1c0200`) verbatim; Nouveau host `clk` only uses `se[0]` (`gpc2clk`). |
| **ACR / SEC2 / PMU Boot & Teardown** (`0012`, `0013`) | WPR zero-padding, `dmaIdx = 2` non-WPR guard, `Unit 0x0a` `FECS`/`GPCCS` bootstrap (+ 607.5 MHz clamp & `GR_RPPG` hold), `CMDMGMT DETACH`, and `SEC2` `unload_plm` are general architectural mechanisms. | Extraction (`extract-gp104-pmu.py`) currently matches GP104 KDFs (`b6c231e9…` / `b1c231e9…`) and `os_ver = 0x02498436`. Other Pascal dies (`GP102`, `GP106`, `GP107`, `GP108`) have distinct KDFs and `sec2`/`pmu` `BINDATA` entries inside `nv-kernel.o_binary`. |
| **SuperSurface ABI (`os_ver = 0x02498436`)** | 25 `BOARDOBJGRP` `SET` offsets, 3 `GET_STATUS` offsets (`FAN_COOLER_STATUS`, `FAN_POLICY_STATUS`, `CLK_VF_POINT_STATUS`), plus `FBQ_MSGQ`, `I2C_RX_QUEUE`, `SEQ_LOAD`, and `LOGGER` (`0x010200..0x260000`) are verified against R580's GP104 PMU (`580.178.04`). | SuperSurface byte offsets are compiled into the PMU firmware binary (`RM_PMU_SUPER_SURFACE` struct). A major NVIDIA driver branch change that alters `os_ver` can shift offsets (guarded safely by `gp102_pmu_r580_ready()`). |
| **Core Voltage & AVFS (`VOLT`, `VFE`, `CLK`)** (`0017`, `0018`, `0020`, `0022`, `0025`) | VBIOS `VOLT_RAIL`/`DEV`/`POLICY`, `VFE` v3.0, and `BIT 'C'` tables drive hardware `VR`/LUT construction on the PMU; `gp102_pmu_vf_query_locked()` (`0022`) queries evaluated `CLK_VF_POINT_STATUS` (`0x0b8c50`, with 2 s thermal refresh in P0) for per-die `SPEEDO`/temp `NVVDD` (`~931–1068 mV`, boost up to `1860–1873 MHz`); `GPC`/`FBPA` counts come from fuses (`0x022430`/`0x02243c`). | Several `SuperSurface` descriptor fields use GP104-observed constants (listed in §2); `VFE_EQU` type `4` (`SCALAR`) is skipped. |
| **GDDR5X `MCLK` (`SEQ` + `PATRAM`)** (`0023`, `0024`) | Deferred `M0209` 96-entry `PATRAM` (`ramgp102.c`), ~45 of ~60 `SEQ` registers (`RAMCFG` overlay + `DCB_GPIO_FBVDDQ`), and host/PMU vblank leading-edge `POLL_CONTINUE` sync (`0023`) are VBIOS/register-driven. | ~15 Pascal/GDDR5X-specific `0x9a0xxx`/`0x984xxx` PHY/timing registers and `MPLL` coefficients (`405/810/5005 MHz`) in `gp102_pmu_seq_run()` are hardcoded from 10 Gbps Micron GDDR5X (`GP104-400`); GDDR5 (`GP104-200` GTX 1070, `GP106`, `GP107`) and 11 Gbps GDDR5X (`5505 MHz`) are not yet generated dynamically (listed in §3). |
| **Thermal & Fan (`THERM`, `FAN`)** (`0006`, `0007`, `0014`–`0016`, `0031`, `0032`, `0036`, `0039`) | Multi-cooler / full 3-point VBIOS `FAN_POLICY` v1.0 & `bUsePwm` parsing (`0032`), `BIT 'P' + 0x14` `THERM_DEVICE` validation, 1/32 °C `temp1_input` (`0036`), manual `hwmon` override (`pwm1_enable = 1/2`), on-demand `debugfs/fan_status` (`0031`), and opt-in PMU-native zero-RPM stop (`NvFanZeroRpmC=40..60`, 5 °C hysteresis, `0039`). | External I2C thermal sensors (`THERM_DEVICE type != 1`) and `FAN_POLICY type != 1` (e.g. `PID`) are safely rejected. `THERM_POLICY` timer (`func 0x02`, `NvThermPolicyTimer=1`) is disabled by default because `DTC_VF` executes Falcon `exit` when `PERF` limit group `0x21e8` is unpopulated. |
| **Power, Gating, & DVFS (`PMGR`, `LPWR`, `DVFS`)** (`0021`, `0026`–`0030`, `0034`, `0035`, `0037`, `0038`) | `INA3221` + `BA13HW` `PMGR` power monitoring, `hwmon` `power1_cap` + closed-loop async `PERF DOMGRP` TDP throttling (`0026`), opt-in event-driven NAFLL/MCLK DVFS (`NvClkMode=auto`, `PMU_IDLE`, `GPC_FIRST`, repaint deferral, clock-normalized burst classifier: `0027`–`0030`, `0035`), Pascal ELCG/`FBPA_CG`/GP104 static BLCG & SLCG (`0034`, `0037`, `NvPmEnableGating=0`), and PMU `LPWR GR_RPPG` (`0038`, `NvLpwrGrRppg=0`, `debugfs/lpwr`). | Idle power on the lab GTX 1080 is ~15.8–16.2 W vs. ~11.1 W on R580 (`~4 W` gap remaining, likely additional `LPWR`/PCIe/GCx states). Static BLCG/SLCG tables (`0037`) are GP104-specific. |
| **Pre-Turing `VM_BIND` Suspend/Resume (`0040`, `0041`)** | Firmware-independent across `Fermi`–`Volta`: preserves per-VA PTE kind on `VRAM ↔ TT` copy-engine moves (uniform & multi-VA slabs) and lazily restores system-sleep evicted dual-domain BOs to VRAM (`nouveau.resume_vram_restore=0` to disable placement restore); verified on GP104 across `deep` S3 and back-to-back `deep` + `s2idle`. | Adjacent compatible subrange coalescing, extended texture formats beyond `RGBA8`, and controlled constrained-VRAM / error-injection tests remain optional follow-ups. |

---

## 2. Empirical Constants Inside the SuperSurface Builders `[Empirical/GP104-400]`

While VBIOS payloads supply the curve coefficients, limits, and topology, several `RM_PMU_SUPER_SURFACE` header/routing fields across `pmu/gp102{,_clk,_power,_therm}.c` currently use GP104-verified constants whose VBIOS source (or RM synthesis rule) is only partially known:

1. **`VOLT_RAIL` (`gp102_pmu_write_objs` in `gp102.c` @ `0x1e5770`):**
   - `obj_rail[15] = 0x0000019f` (`leakagePwrEquIdx = 0` + flags) and `obj_rail[23] = 0x00000157` (`dynamicPwrEquIdx`). Boards with multiple rails (`LOGIC` + `SRAM`) or different `PWR_EQUATION` indices may encode these in extended `VOLT_RAIL` bytes (`resz > 11`).
2. **`VFE_EQU` (`gp102_pmu_build_vfe_groups` in `gp102_clk.c` @ `0x15a2a0`):**
   - Fuse register lookup (`BIT 'V'` `VFIELD`/`VFIELD_REG`) and `maskDependentVars` (`so + 0x0c`) are now 100% VBIOS-driven. `VFE_EQU` type `4` (`SCALAR`) is currently skipped (unused on reference GP104 ROMs).
3. **`CLK_DOMAIN` & `CLK_PROG` (`gp102_pmu_build_clk_groups` in `gp102_clk.c` @ `0x079d30` / `0x07f3f0`):**
   - `GPC` `CLK_PROG` entries use GP104's 80-point primary voltage LUT (`0x004f0000`, `450..1240 mV` in `10 mV` steps) and `maxFreqStepKHz = 500000` (`so + 0x50`).
   - Only `CLK_ADC` IDs `3..8` (`GPC0..5`), `0x0a` (`SYS_ISINK`), and `0` (`SYS`) are mapped; GP100/GP102 boards with dedicated `LTC` or `SRAM` ADCs may list additional IDs in `BIT 'C' + 0x14`.
4. **`PMGR` `PWR_VIOLATION` (`gp102_pmu_build_pmgr_groups` in `gp102_power.c` @ `0x01ffa0`):**
   - Populated with a single default violation entry (`0x011b0000`, `0x00000100`, `0x061a8000`) rather than parsed from `POWER_BUDGET` header violation tables.

---

## 3. Undocumented GDDR5X `FBPA` & `LTCG` Registers (`[Unknown]` Formulas)

Out of ~60 distinct BAR0 addresses written during a `405 ↔ 810 ↔ 5005 MHz` `SEQ` transition, ~45 match Kepler `ramgk104.c` (`0x10fxxx` → `0x9a0xxx`). The following **~15 registers** are specific to Pascal / GDDR5X and currently replay GP104-400 (10 Gbps Micron GDDR5X) values rather than computing bitfields from VBIOS `TIMING` v2.0 bytes `+0x14..+0x3f` or `RAMMAP` subentries:

| BAR0 Register(s) | P8 (`405`) | P5 (`810`) | P0 (`5005`) | Observed Role / Notes |
|---|---:|---:|---:|---|
| `0x984d70..0x984dac` (`0x9a08e0 = 0 / 0x10`) | `0` / `0x22222222` | — | `0` / `0x44444444` | One-time `FBPA_MC[1]` banked deskew/delay init |
| `0x98467c`, `0x984708`, `0x9a070c`, `0x90x6a0..ac` (`0x9a065c = 0x10 / 0x20`) | — | `0xfff10000`, `0x30002`, `0x4848`, `0x12121212` | `0xffff0000`, `0x30550`, `0x5353`, `0x03030303` | One-time `FBPA` shadow bank 1 (P5) & bank 2 (P0) PHY/ODT config |
| `0x9a02b0..0x9a02f0` (excl. `2cc`, `2e8`) | unchanged | unchanged | `0x2008a033` .. `0x00065400` | Extended GDDR5X high-speed DRAM timing bank (`TIMING` v2.0 tail bytes?) |
| `0x9a0390` / `0x9a0394` | — | `0x0000092a` | `0x2a80052a→52b` / `0x00003041` | GDDR5X command/WCK framing |
| `0x9a0508` / `0x9a0590` | — | `0x8000000a` / `0x0b000f08` | `0x80000001` / `0x0b020f08` | Subpartition arbiter / turnaround |
| `0x9a0684` / `0x9a0688` | — | — | `0x5f5f2324` / `0x5f5f2323` | High-speed GDDR5X read/write FIFO pointers |
| `0x9a08d0` | — | `0x00330033` | `0x000f000f` | FBIO pad termination / VREF |
| `0x9a0b14` / `0x9a0b18` | `0x5555fefe` | `0x5555fefe` | `0x3333ffff` | Extended FBIO subpartition drive masks |
| `0x9a0d34` / `0x9a0d40` | `0` | `0` / `0x0001e000` | `0` / `0x0001e020` | GDDR5X QDR/EDR mode control (requires `300 ns` settle after `0x9a0d34 = 0`) |
| `0x9a1f30`, `0x9a1f34`, `0x9a1f38` | `0x10000` | `0x002c1603`, `0x10000` | `0x002c1803`, `0x10000` | Pascal FBPA training / calibration latch |
| `0x17e298` (`NV_PLTCG`) | `0x00000000` | `0x00000000` | `0x15511554` | L2 cache (`LTC`) slice credit/bandwidth tuning for 10 Gbps GDDR5X |

Because of these registers and the `5005 MHz` (`N=51, P=5` / `N=18`) `MPLL` words, `gp102_pmu_mclk_set()` (`gp102_mclk.c`) intentionally refuses to run unless `gp102_pmu_gddr5x_profile_valid()` and `gp102_pmu_mclk_match_rung(khz)` both pass: **`chipset == 0x134`, `crystal == 27000`, `ram->type == NVKM_RAM_TYPE_GDDR5X`, `fbpa_mask == 0x0f`, VBIOS `FBVDDQ` GPIO (`func 0x2e`), VBIOS P0 `max_mclk` in `4950000..5050000` kHz, valid `RAMMAP`/`TIMING` v0x20 for the board's strap at `405/810/5005 MHz`, and an exact rung match (`405`/`810`/`5005 MHz`)**.

---

## 4. Display Multi-Monitor & `IMP` Watermark Gaps `[Unknown]`

- **Single-monitor DisplayPort (`2560x1440@60Hz` and `2560x1440@143.91Hz`):** `0023` added host coarse scanline pre-sleep, pre-`FB_STOP` `FBVDDQ` ramp, and PMU `POLL_CONTINUE` (`0x15`) on `NV_PDISP_RG_STATUS(h)` (`0x61630c + h * 0x800`, bit 21) leading vblank edge, cutting blackout from ~480 µs to ~280 µs with `rg_underflows = 0` on single-head DP.
- **Why `WAIT_SIGNAL` (`OK_TO_SWITCH`) is not used:** `Unit 0x02` `SEQ` supports opcode `0x14` (`WAIT_VBLANK` / `OK_TO_SWITCH` on `0x61630c + head * 0x800`), which stalls `FB_STOP` until the display engine signals sufficient Isochronous Memory Pool (`IMP`) FIFO margin. Because upstream Nouveau's `dispnv50` does not calculate or arm Pascal `IMP`/`DMI` `OK_TO_SWITCH` watermarks, waiting on `type = 2` (`OK_TO_SWITCH`) times out.
- **Multi-monitor setups:** Untested on hardware. With two or more asynchronous high-resolution heads scanning out simultaneously, their vertical blanking intervals rarely overlap and aggregate ISO drain doubles; `auto` DVFS (`0028`) therefore pins `MCLK` at `P0` (`5005 MHz`) whenever `>= 2` heads are active while scaling `GPCCLK` + `NVVDD` independently.

---

## 5. Future Directions & Cross-SKU Generalization

1. **Closing the Remaining Idle Power Gap & `THERM_POLICY` Timer:**
   - Idle power on the lab GTX 1080 is ~15.8–16.2 W (down from ~19.2 W after `iccsense` rail filtering, ELCG/`FBPA_CG`, BLCG/SLCG, and `LPWR GR_RPPG`) versus ~11.1 W on R580. Additional `LPWR` states (e.g. `MSCG`, PCIe `ASPM`/Gen1 link-speed switching, or deeper `GCx` gating) and populating `PERF` limit group `0x21e8` (required before `THERM_POLICY` `DTC_VF` timer `func 0x02` can be enabled safely) remain open.
2. **Expanding Beyond GTX 1080 (`GP104-400`):**
   - To collect the VBIOS ROM, idle/P0 BAR0 register diffs, and decoded `SEQ_RUN` scripts needed from other Pascal cards under `nvidia.ko` (no custom kernel modules or kprobes, redacts serial/UUID; `pmu-sampler` briefly positions Falcon DMEM read port 3 / `PRAMIN` at idle startup before downgrading sysmem-SuperSurface BAR0 access to `O_RDONLY`, while `--no-seq` / `--no-drive` never map BAR0 writable), run `sudo python3 tools/collect-pascal-bundle.py` ([`tools/collect-pascal-bundle.py`](../tools/collect-pascal-bundle.py)).
   - **GTX 1070 / 1070 Ti (`GP104` with 8 Gbps GDDR5):** Same `0x134` silicon, same R580 `gp104` firmware trio, and same AVFS `NAFLL`/`VOLT`/`FAN`/`PMGR` stack! Only needs a GDDR5 `MCLK` `SEQ` path (much closer to `ramgk104.c` than GDDR5X).
   - **GTX 1080 11 Gbps (`5505 MHz` GDDR5X) & GTX 1080 Ti / Titan Xp (`GP102`, `0x132`):** Requires extracting GP102's R580 firmware trio (for `0x132`), computing `MPLL` coefficients dynamically from `bios/pll.c` (`nvbios_pll_parse`), and diffing `SEQ` / SuperSurface captures from 1–2 cards to parameterize the remaining ~15 GDDR5X registers.
   - **GTX 1060 (`GP106`, `0x136`) & GTX 1050 / 1050 Ti (`GP107`, `0x137`):** Requires adding per-chip KDFs + SuperSurface offset tables to `extract-gp104-pmu.py` and `pmu/gp102*.c` plus GDDR5 `SEQ` support.
