# AVFS NAFLL Scaling & GDDR5X Link Training

This document details the silicon-level registers and sequences behind GP104's three physical performance domains: **`NVVDD` core voltage**, **AVFS Noise-Aware FLLs (`GPC`, `SYS`, `XBAR`)**, and **10 Gbps GDDR5X `MCLK`**.

---

## 1. `NVVDD` Core Voltage PWM Hardware `[Boundary/Verified]`

Two easily confused PWM register blocks exist on GP104 (alongside a frequent `mmiotrace` red herring):

| Register(s) | PMU `pwmSource` | Base Clock | Actual Role on GP104 |
|---|---:|---:|---|
| **`0x020340` / `0x020344`** (`CSB 0x1340`/`0x1344`, `NV_THERM_VID0/1_PWM`) | **`4`** (`THERM_VID_PWM_0`) | `108 MHz` | **Physical `NVVDD` VRM control** routed via `GPIO[0]` (`0x00d610 = 0x0000605d`, `DCB_GPIO_VID_PWM` `out_hw = 0x5d`). `period = 0xa0` (`160` = `675 kHz`), `uV = 300,000 + 6,250 * (0x020344 & 0xfff)`. Level-2 write-protected; host-readable. |
| `0x10eb10` / `0x10eb14` (readback `0x10eb20`/`0x10eb24`) | `10` (`SCI_FAN_0`) | `27 MHz` | **Physical Fan PWM** (`period = 0x3e8` = `1000` @ `27 kHz`, active-low inverted on reference boards). Driven by PMU `Unit 0x12` (`FAN`). (`THERM_PWM` is `pwmSource = 3` at `0x0200d8`/`0x0200dc`.) |
| `0x00df00` / `0x00df04` | — | — | `NV_PMGR_MUTEX_ID_ACQUIRE` / `RELEASE` (appears near clock changes in `mmiotrace`, **not** a voltage register). |

Verifying `0x020344` against GP104's four independent on-die GPC voltage-sense ADCs (`0x1e0294 + g*0x400`) confirms exact **`10.0 mV/ADC-code`** hardware linearity across the entire operating range (`750 mV` → ADC `30`, `800 mV` → ADC `35`, `850 mV` → ADC `40`, `950 mV` → ADC `50`, `1062.5 mV` → ADC `61`).

---

## 2. AVFS Noise-Aware FLLs (`NAFLL`s) & On-Die `ADC`s `[Open/HW]` `[Boundary/Verified]`

### 2.1 Topology & BAR0 Base Addresses
Kepler's `GPCPLL` (`0x137000`) is absent on Pascal (`0xbadf5040`). Instead, GP104 provides per-domain AVFS NAFLLs (filtered dynamically by active GPC fuse mask `((1 << (0x022430 & 0x1f)) - 1) & ~0x021c1c`):

| Domain | NAFLL BAR0 Base | On-Die ADC BAR0 Base | Notes |
|---|---|---|---|
| `GPC0` .. `GPC5` | `0x1e0200 + g * 0x400` | `0x1e0290 + g * 0x400` | 4 active GPCs (`0..3`) on full GP104; up to 6 on GP100/GP102. |
| `SYS` (`SYS2CLK`) | `0x136e00` | `0x136e90` | Must scale with GPC/MCLK for full VRAM/PCIe bandwidth. |
| `XBAR` (`XBAR2CLK`) | `0x136400` | Shares `SYS` (`0x136e90`) | **Critical:** Leaving `SYS`/`XBAR` at `607 MHz` bottlenecks P0 VRAM writes to ~171 GB/s; scaling them to `1595 MHz` unlocks **290.6 GB/s** wall (**390.5 GB/s** GPU, **2.0× jump**). |
| `LTC` / `GPC_BCAST` | `0x132a00` | `0x132a90` | Broadcast / secondary ISINK ADC (`id = 0x0a`). |

### 2.2 Per-NAFLL Register Map (`base + offset`)

| Offset | Name | Bitfields & Behavior |
|---:|---|---|
| `+0x04` | `NAFLL_COEFF` | Bits `[7:0]` = `MDIV` (`16` = `0x10` on GP104; reference input = `405 MHz`, so `1X_MHz = ndiv * 405 / 32` = **`12.65625 MHz` per `NDIV` step**). |
| `+0x40` | `LUT_WRITE_ADDR` | LUT RAM write pointer (`5` temperature strides × `40` dwords = `80` packed 16-bit entries per stride, `V(idx) = 450 + 10 * idx` mV). Auto-increments on `+0x44` writes. |
| `+0x44` | `LUT_WRITE_DATA` | Two packed 16-bit LUT entries per dword: `(vfgain & 0xf) \| ((ndiv & 0x1ff) << 4)`. |
| `+0x50` | `LUT_DEBUG2` | **Live hardware readout** in `VR` mode: `live_ndiv = (val >> 8) & 0x1ff`, `live_vfgain = (val >> 4) & 0xf`. |
| `+0x54` | `LUT_CFG` | `0x000a1000` (`bit 12 = 1` enables LUT, bits `[2:0]` select active temperature stride). |
| `+0x58` | `LUT_SW_FREQ_REQ` | **Mode & ceiling control:**<br>• **`0x10200004 \| (ndiv_cap << 4)` (`VR` / LUT mode, `bit 0 = 0`):** Hardware continuously indexes the 80-entry LUT using the live 7-bit ADC code (`lut_idx = adc_code`), capping at `ndiv_cap`.<br>• **`0x3020000d \| (ndiv << 4)` (`SW_OVERRIDE` fixed-frequency mode):** Ignores ADC droop; safe **only** at `<= 607.5 MHz` (`ndiv <= 48`). |
| `+0x90` | `ADC_CTRL` | `0x012000c2` (`bit 0 = 0` exits IDDQ, `bit 1 = 1` enables sampling, `bit 24 = 1` latches `+0xa4` calibration). |
| `+0x94` | `ADC_MONITOR` | Live 7-bit sensed voltage code: `(val >> 2) & 0x7f` (`mV ≈ 450 + 10 * code`). |
| `+0xa4` | `ADC_CAL` | Fused/programmed `[11:0]` `gain` (`1024 = 1.0×` → `10,000 µV/code`; cold-boot reset `0x200` is uncalibrated default) and `[25:16]` signed 10-bit `offset` (`625 µV/LSB`). `gp102_clk.c` prefers factory ADC calibration fuses (`0x02164c` / `0x021650..0x02166c`) and falls back to `+0xa4` if fuses are absent. |

### 2.3 Why Hardware `VR`/LUT Mode Is Essential Above ~1450 MHz
When a heavy Vulkan compute shader (`busy.spv`) launches on all 20 SMs, `dI/dt` transient load droop briefly dips on-die `NVVDD` before the external VRM inductor catches up.
- In **`SW_OVERRIDE` (`0x3020000d`)**, the NAFLL holds `1595–1734 MHz` rigidly through the voltage dip, causing immediate shader timing violations (`GR: MP trap [STACK_ERROR]`).
- In **`VR` / LUT mode (`0x10200004`, programmed by `PERF_LOAD` + `CLK_LOAD_NAFLL` + `CLK_VF_CHANGE_INJECT`)**, each GPC's NAFLL stretches its clock period within nanoseconds whenever its local ADC code dips by 1–2 bins, eliminating `MP trap` crashes completely up to full `1733.9 MHz` (`ndiv = 137`) P0 boost.

---

## 3. GDDR5X MCLK & PMU `SEQ` Link Training (`Unit 0x02`) `[Boundary/Verified]`

### 3.1 `MPLL` & Clock Mux States across P-States
GP104 clocks memory from two cascaded PLLs selected by `0x1373f4` (`MCLK_SWITCH`):
- **Low/Mid (`P8` `405 MHz`, `P5` `810 MHz`):** `0x1373f4 & 0xf == 1` selects **`REFMPLL` (`0x132020`)** directly while `DRAMPLL` (`0x132000`) is powered down / in IDDQ (`0x98010000` / `0x98030002`).
- **High-Speed GDDR5X (`P2` `4513 MHz`, `P0` `5005 MHz`):** `0x1373f4 & 0xf == 2` feeds `REFMPLL` into **`DRAMPLL` (`0x132000`)** (`1251 MHz` PLL = `5005 MHz` WCK / 10 Gbps data rate; lock bits in `0x137390`: bit 16 = `REFMPLL`, bit 0 = `DRAMPLL`).

| P-State | Effective `MCLK` | `0x1373f4` (Mux) | `0x132024` (`REFMPLL`) | `0x132000` / `0x132004` (`DRAMPLL`) | Required `NVVDD` |
|---|---:|---:|---:|---|---:|
| **`07` (`P8`)** | `405 MHz` | `0x00001111` | `0x00043b01` (`P=4, N=59, M=1`) | `0x98010000` (off) | `625.0 mV` |
| **`0a` (`P5`)** | `810 MHz` | `0x00001111` | `0x00023b01` (`P=2, N=59, M=1`) | `0x98030002` (IDDQ) | `800.0 mV` |
| **`0f` (`P0`)** | **`5005 MHz`** (10 Gbps) | `0x00000012` | `0x00053301` (`P=5, N=51, M=1`) | `0x98010001` / `0x00011201` (`N=18`) | `1062.5 mV` (max; dynamic via VFE) |

### 3.2 `Unit 0x02` (`SEQ_LOAD`) Bytecode Opcodes
Host CPU MMIO cannot switch `MCLK` safely because pausing memory (`FB_STOP`) stalls any instruction/data fetch that touches VRAM. Instead, `gp102_pmu_seq_run()` writes a 32-bit bytecode script to SuperSurface **`0x206f60`**; the PMU DMAs the entire script into PMU SRAM (`DMEM 0x9c00`) *before* pausing FB and executes it deterministically:

| Header Word | Mnemonic | Payload Dwords | Semantics |
|---:|---|---:|---|
| `0x00020000` | `LOAD_ACC` | `imm32` | `acc = imm32` |
| `0x00020001` | `LOAD_ADDR` | `reg_addr` | `addr = reg_addr` |
| `0x00020013` | `WAIT_NS` | `delay_ns` | Hardware Falcon timer delay (`ns`) |
| `0x00030015` | `POLL_CONTINUE` | `mask`, `timeout_ns` | Poll `(rd32(addr) & mask) == acc` up to `timeout_ns` |
| `0x00020016` | `EXIT` | `0` | End of `SEQ` script |
| `0x00030020` | `FB_STOP` / `START` | `stop_bool`, `flags` | `1, 0` = assert `FB_STOP_REQ` & wait `FB_STOP_ACK`; `0, 0` = release `FB_STOP` |
| `((1+2*N)<<16)\|0x21` | `WR_BURST(N)` | `N × (reg, val)` | Write `N` BAR0 `(address, value)` pairs back-to-back |

### 3.3 Five Cold-Boot GDDR5X Requirements Discovered on GP104
1. **One-time `FBPA` Shadow-Bank Initialization (`0x9a065c` & `0x9a08e0` via `0x984xxx`):**
   Before the first `5005 MHz` switch, `FBPA` shadow banks `0x9a08e0 = 0x10`, `0x9a065c = 0x10` (P5), and **`0x9a065c = 0x20` (P0: `0x98467c = 0xffff0000`, `0x984708 = 0x00030550`, `0x9a070c = 0x00005353`, unicast `0x90x6a0/a4 = 0x03030303`, `0x9846a8/ac = 0x03030303`)** must be initialized **while still at un-trained `405 MHz` (`0x9a065c == 0`)**. Without Bank 2 populated, `0x9a065c = 0x22` inside the P0 `SEQ` script switches onto zeroed silicon and all 4 FBPAs fail link training (`0x90x974 = 0xa`). Conversely, touching `0x9a065c` from the host while running at `810 MHz` immediately corrupts the active `810 MHz` PHY.
2. **96-Entry `M0209` `PATRAM` on Both Subpartitions (`ramgp102.c`):**
   Both `0x9a0968`/`20`/`18` (subpartition 0) and `0x9a096c`/`24`/`1c` (subpartition 1) must be loaded before the first GDDR5X transition (`gp102_ram_init()` defers upload until the first eligible `gp102_ram_prog()` so boot-clock/unsupported boards never touch FBPA `PATRAM`; see [`vbios-tables.md`](vbios-tables.md#62-m0209-gddr5x-link-training-patram-patch-0024)).
3. **Never Broadcast `0x9a0050`:**
   Each FBPA (`0x900050 + i * 0x4000`) holds a unique per-partition factory calibration byte in `[7:0]` (e.g. `0xfd`, `0xec`, `0xf8`, `0xed`); broadcasting `0x9a0050` clobbers `FBPA1..3` and causes training failure.
4. **Kepler `0x10f000` → Pascal `0x9a0000` Formula Parity (`gp102_pmu_overlay_ramcfg_timings`):**
   Over 45 of the ~60 `SEQ` registers map 1:1 to Nouveau's Kepler `ramgk104.c` formulas once shifted from `0x10f000` to `0x9a0000`. `gp102_pmu_overlay_ramcfg_timings()` dynamically overlays VBIOS `RAMCFG` `timing[0..6, 8, 9, 10]`, `0x9a024c`, `0x9a0610/614`, `0x100778`, `0x9a065c`, `0x9a0694..69c`, `0x9a0978`, `0x9a0910/914`, and `DCB_GPIO_FBVDDQ` (`0x00d638`) for the board's exact memory strap.
5. **Vblank-Synced Display Scanout via `POLL_CONTINUE` (`0x15`) & Trained `405 → 5005 → 810` Hop:**
   - When a single head is active, the host pre-sleeps toward vblank (`gp102_pmu_vblank_presleep()`), ramps `FBVDDQ` before `FB_STOP` (with a `200 µs` settle), and emits a `POLL_CONTINUE` (`0x15`) on `NV_PDISP_RG_STATUS(h)` (`0x61630c + h * 0x800`, bit 21) to enter `FB_STOP` on the leading vblank edge. Replacing fixed worst-case sleeps after the `0x9a0910`/`0x9a0914` link-training trigger (`0xa40e0000` P0, `0x980a0000` P5, `0x880a0000` P8) with hardware **`POLL_CONTINUE` (`0x15`, mask `0x80000000 == 0`)** resumes `FB_START` the microsecond training completes (~280 µs blackout, verified `rg_underflows = 0` via `0x616308` on `2560x1440@60Hz` and `2560x1440@144Hz` single-head DP).
   - Because the `810 MHz` (`P5`) script is structured as a down-switch from a trained PHY, `405 → 810 MHz` steps cleanly via `405 → 5005 → 810 MHz` (raising `NVVDD` across the hop if needed, with a `2–3 ms` inter-hop pause when a display is active or `10–12 ms` headless) and verifies `0x90x974 & 0xf == 0` on every active FBPA after each transition.
