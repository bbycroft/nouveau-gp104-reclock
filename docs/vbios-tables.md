# Pascal VBIOS Tables (Clocks, VFE, Voltage, Fan, PMGR, & GDDR5X)

Pascal introduced new VBIOS table versions (`PERF` v0x50, `VPSTATE` v0x20, `VFE` v3.0, `POWER_SENSE` v2.0 `UFXP8.8`, `PWR_POLICY` v3.0) and several new `BIT 'P'` and `BIT 'C'` subtables (`VOLT_RAIL`/`DEV`/`POLICY`, `CLK_DOMAIN`/`PROG`/`NAFLL`/`ADC`/`FREQ_CONTROLLER`, `FAN_COOLER`/`FAN_POLICY`) that were either absent or rejected by upstream `nvkm` and `envytools`.

All layouts below are cross-checked against upstream `nvbios` conventions and live hardware behavior on GP104 (`[Open/HW]` + `[Boundary/Verified]`).

---

## 1. Expansion ROM Layout & Directories `[Open/HW]`

### 1.1 UEFI Pointer Relocation
Pascal hybrid VGA + UEFI ROMs (`BAR0 + 0x300000`) store the `BIT` directory inside the legacy x86 VGA PCI image (`code_type = 0x00`), followed by a UEFI GOP PCI image (`code_type = 0xe0`, e.g. `0x11000` bytes starting at `0xf200`), followed by extended data tables.

All 32-bit table pointers in `BIT 'P'` and `BIT 'C'` are stored *as if the UEFI image were spliced out*:
```text
if raw_ptr >= vga_image_size:
    rom_offset = raw_ptr + uefi_image_size
else:
    rom_offset = raw_ptr
```
Nouveau's `nvbios_addr()` handles this automatically when shadowing the ROM at boot; standalone offline ROM scripts must apply the same relocation.

### 1.2 `BIT 'P'` v2 Directory (Power / Perf / Thermal / Voltage)

| `BIT 'P'` Offset | Table Name | Version on GP104 | Consumer in Patch Series |
|---:|---|---:|---|
| `+0x00` | `PERFORMANCE` (`PERF`) | `0x50` | `bios/perf.c` (`0005`), `gp102_pmu_build_perf_groups()` (`0020`) |
| `+0x04` | `MEMORY TIMINGS MAP` (`RAMMAP`) | `0x11` | `bios/rammap.c`, `gp102_pmu_overlay_ramcfg_timings()` (`0023`) |
| `+0x08` | `MEMORY TIMINGS` (`TIMING`) | `0x20` | `bios/timing.c`, `gp102_pmu_overlay_ramcfg_timings()` (`0023`) |
| `+0x0c` | `VOLTAGE` (legacy VID table) | `0` (absent) | Replaced by `+0x68/+0x6c/+0x70` |
| `+0x14` | `THERMAL DEVICES` | `0x10` | `gp102_pmu_parse_fan_bios()` (`0014`, validates internal GPU sensor) |
| `+0x20` | `VFE` (Voltage-Frequency Equations) | `0x30` | `gp102_pmu_parse_volt_bios()` (`0017`), `gp102_pmu_build_vfe_groups()` (`0020`) |
| `+0x28` | `POWER SENSE` (`PWR_DEVICE`) | `0x20` | `bios/iccsense.c` (`0008`), `gp102_pmu_build_pmgr_groups()` (`0021`) |
| `+0x2c` | `POWER BUDGET` (`PWR_POLICY`) | `0x30` | `bios/power_budget.c`, `gp102_pmu_build_pmgr_groups()` (`0021`), `iccsense/base.c` (`0033`) |
| `+0x38` | `VPSTATE` (Virtual P-States) | `0x20` | `bios/vpstate.c` (`0005`), `gp102_pmu_build_perf_groups()` (`0020`) |
| `+0x3c` | `PWR_CHANNEL` & `CHRELATIONSHIP` | `0x20` | `gp102_pmu_build_pmgr_groups()` (`0021`), `iccsense/base.c` (`0033`) |
| `+0x40` | `PWR_EQUATION` | `0x10` | `gp102_pmu_build_pmgr_groups()` (`0021`) |
| `+0x50` | `THERMAL_POLICY` | `0x10` | `gp102_pmu_build_therm_policy()` (`0014`) |
| `+0x58` | `FAN_COOLER` | `0x10` | `therm/gp100.c` (`0007`), `gp102_pmu_parse_fan_bios()` (`0014`) |
| `+0x5c` | `FAN_POLICY` | `0x10` | `gp102_pmu_parse_fan_bios()` (`0014`, 3-point curve in `0032`) |
| `+0x68` | `VOLT_RAIL` | `0x10` | `gp102_pmu_parse_volt_bios()` (`0017`) |
| `+0x6c` | `VOLT_DEVICE` | `0x10` | `gp102_pmu_parse_volt_bios()` (`0017`) |
| `+0x70` | `VOLT_POLICY` | `0x10` | `gp102_pmu_parse_volt_bios()` (`0017`) |

### 1.3 `BIT 'C'` v2 Directory (Clocks / PLLs / AVFS)

| `BIT 'C'` Offset | Table Name | Version on GP104 | Consumer in Patch Series |
|---:|---|---:|---|
| `+0x00` | `PLL_LIMITS` | `0x40` | `bios/pll.c` |
| `+0x08` | `CLK_DOMAIN` | `0x10` | `gp102_pmu_build_clk_groups()` (`0020`) |
| `+0x0c` | `CLK_PROG` | `0x10` | `gp102_pmu_build_clk_groups()` (`0020`) |
| `+0x10` | `CLK_NAFLL_DEVICE` | `0x10` | `gp102_pmu_build_clk_groups()` (`0020`) |
| `+0x14` | `CLK_ADC_DEVICE` | `0x10` | `gp102_pmu_build_clk_groups()` (`0020`) |
| `+0x18` | `CLK_FREQ_CONTROLLER` | `0x10` | `gp102_pmu_build_clk_groups()` (`0020`) |

---

## 2. `PERF` v0x50 & `VPSTATE` v0x20 (Patch `0005`) `[Open/HW]`

### 2.1 `PERF` v0x50 (`BIT 'P' + 0x00`)
Header (10 bytes): `ver = 0x50`, `hdr = 10`, `bsz = 3` (`+2`). **Bytes `+3..+5` are reordered relative to v0x40:**

| Header Byte | `PERF` v0x40 | `PERF` v0x50 | GP104 GTX 1080 Example |
|---:|---|---|---|
| `+2` | base entry size | base entry size (`bsz`) | `3` |
| `+3` | subentry size | **entry count (`cnt`)** | `4` (slots `0x07`, `0x0a`, `0xff` skip, `0x0f`) |
| `+4` | subentry count | **subentry size (`ssz`)** | `6` |
| `+5` | entry count | **subentry count (`snr`)** | `9` |

Each entry consists of a 3-byte mode header (`+0` `pstate_id` where `0xff` = empty; `+2` `volt_idx`) followed by `9 × 6`-byte clock domain subentries (`nom`, `min`, `max` as three 16-bit LE words where `val = word & 0x3fff` and `flags = word >> 14`):
- **Critical difference vs. Kepler:** `GPC` is **not** a `PERF` subentry on Pascal. Instead, the 9 subentries correspond to the 9 `CLK_DOMAIN` entries (`0: GPC2CLK` floor/boot placeholder, `1: XBAR2CLK`, **`2: MCLK`**, `3: SYS2CLK`, `4: HUB2CLK`, `5: NVDCLK`, `6: PWRCLK`, `7: DISPCLK`, **`8: PCIEGENCLK`**).
- For **`sub[2]` (`MCLK`)**: `word0` is effective MHz (`405`, `810`, `5005`) and `word2` is the `DRAMPLL` clock (`word0 / 4`, e.g. `1251 MHz` for `5005 MHz` GDDR5X).

### 2.2 `VPSTATE` v0x20 (`BIT 'P' + 0x38`)
Header (16 bytes):
- `+0` `ver = 0x20`, `+1` `hlen = 16`, `+2` `elen = 1`, `+3` `ecount = 15`, `+4` `csz = 4` (bytes per clock subentry), `+5` `ccnt = 10` (clock domain subentries; reordered relative to `v0x10`).
- Named entry indices: `+6` `base_id` (`0` → 1607 MHz), `+7` `boost_id` (`2` → 1733 MHz), `+8` `tdp_id` (`1` → 1607 MHz), `+9` `imp_id` (`3`).
- Entry layout (`1 + 10 * 4 = 41` bytes): `+0` is `pstate_id` (`0xff` = unused); subentry 0 word 0 encodes 14-bit **`gpc2clk`**:
  ```text
  gpc2clk_mhz = u16_le(entry + elen) & 0x3fff
  gpc_mhz     = gpc2clk_mhz / 2     # e.g. 3214 / 2 = 1607 MHz, 3467 / 2 = 1733 MHz
  ```
  *(Note: `envytools` previously guessed `u16(sub + 2) * 4`, which was off by 2 MHz.)*

---

## 3. `VFE` v3.0 & `VOLT` v1.0 Tables (Patches `0017`, `0020`) `[Boundary/Verified]`

### 3.1 `VFE` v3.0 (`BIT 'P' + 0x20`)
7-byte header: `ver = 0x30`, `+1` `hdr = 7`, `+2` `var_esz = 25`, `+3` `var_cnt`, `+4` `equ_esz = 24`, `+5` `equ_cnt`, `+6` `poll_ms` (`200 ms`).

1. **`VFE_VAR` (`var_cnt × 25 B` immediately after header):**
   - `+0`: `u8 type` (`2` = `SINGLE_VOLTAGE`, `3` = `SINGLE_SENSED_TEMP`, `4` = `SINGLE_SENSED_FUSE`, `5` = `DERIVED_PRODUCT`, `6` = `DERIVED_SUM`).
   - `+1..+4` / `+5..+8`: IEEE-754 `f32` `outRangeMin` / `outRangeMax`.
   - For `SINGLE_SENSED_FUSE` (`type = 4`): `+9` `vfield_id`, `+10` `vfield_ver`, `+13..+16` `default_val`, `+17..+20` `hw_correction_scale`. Both `vfield_id` and `vfield_ver` resolve dynamically through **`BIT 'V'`** (`+0` `u16 vfield_off`, `+2` `u16 vfield_reg_off`):
     - `VFIELD` (`ver = 0x10`, 3-byte header `{ver, esz, cnt}`, 3-byte entries `{field_id, u16 cfg}`): `lo = cfg & 0x1f`, `hi = (cfg >> 5) & 0x1f`, `reg_idx = cfg >> 10`.
     - `VFIELD_REG` (`ver = 0x10`, 3-byte header `{ver, esz, cnt}`, 13-byte entries): `BAR0_addr = u32_le(entry + 1)` (on GP104: `0x07` → `0x0214a8 [11:0]`, `0x08` → `0x0214a0 [2:0]`, `0x09` → `0x0212d4 [11:0]`, `0x0a` → `0x0214a4 [2:0]`, `0x0b` → `0x0212ac [31:0]`).
   - For `DERIVED_PRODUCT`/`SUM` (`type = 5, 6`): `+9` `varIdx0`, `+10` `varIdx1` (which also determine `maskDependentVars` at SuperSurface `so + 0x0c`).

2. **`VFE_EQU` (`equ_cnt × 24 B` immediately after `VFE_VAR`):**
   - `+0`: `u8 type` (`1` = `QUADRATIC`, `2` = `MINMAX`, `3` = `COMPARE`, `4` = `SCALAR`).
   - `+1`: `u8 varIdx`, `+2`: `u8 equIdxNext` (`0xff` = end of summed chain).
   - `+3..+6` / `+7..+10`: IEEE-754 `f32` `outRangeMin` / `outRangeMax`.
   - `+11..+22`: Type-specific payload:
     - `QUADRATIC` (`1`): `c0, c1, c2` as three IEEE-754 `f32`s (`c0 + c1*x + c2*x^2`).
     - `MINMAX` (`2`): `+11` `equIdx0`, `+12` `equIdx1`, `+13` `bMax` (`bit 0`).
     - `COMPARE` (`3`): `+11..+14` `f32 criteria`, `+15` `equIdxTrue`, `+16` `equIdxFalse`, `+17` `func` (`bits 2:0`).
   - `+23`: `u8 outputType` (`1` = MHz, `2` = µV).

### 3.2 `VOLT_DEVICE` (`P+0x6c`), `VOLT_RAIL` (`P+0x68`), `VOLT_POLICY` (`P+0x70`)
- **`VOLT_DEVICE` v1.0** (`hdr = 4`, `esz = 24`):
  - `+0`: `type` (`0x02` = `PWM`), `+2..3`: `switchDelayUs` (`128 µs`), `+4..6`: 24-bit `pwmFreqHz` (`675,000 Hz` → `rawPeriod = 108,000,000 / 675,000 = 160`).
  - `+8..11`: `u32 voltageMinuV` (`300,000`), `+12..15`: `u32 voltageMaxuV` (`1,300,000`), `+16..18`: 24-bit `voltageBaseuV` (`300,000`), `+20..23`: `s32 voltageOffsetScaleuV` (`1,000,000` → `step = scale / period = 6,250 µV`).
  - **PWM Hardware Source:** Resolved via `dcb_gpio_match(..., DCB_GPIO_VID_PWM = 0x81)`: byte `+2` `out_hw = 0x5d` maps to `RM_PMU_PMGR_PWM_SOURCE_THERM_VID_PWM_0 = 4` (`0x020340`/`0x020344`).
- **`VOLT_RAIL` v1.0** (`hdr = 5`, `esz = 11`):
  - `+4` `relLimitVfeEquIdx` (e.g. `0` → `1,068,750 µV` max reliability limit), `+5` `altRelLimitVfeEquIdx` (`1` → `1,093,750 µV`), `+6` `ovLimitVfeEquIdx` (`3` → `1,200,000 µV`), `+7` `voltDevIdxDefault` (`0`), `+9` `vminLimitVfeEquIdx` (`4` → `625,000 µV`), `+10` `voltMarginLimitVfeEquIdx` (`0xff` if unused).
- **`VOLT_POLICY` v1.0** (`hdr = 5`, `esz = 9`): `+0` `type` (`1` = `SINGLE_RAIL`), `+1` `railIdx` (`0`).

---

## 4. `BIT 'C'` AVFS Clock Tables (Patch `0020`) `[Boundary/Verified]`

- **`CLK_DOMAIN` v1.0 (`BIT 'C' + 0x08`, `esz >= 9`):** 9 entries (`GPC2CLK`, `XBAR2CLK`, `MCLK`, `SYS2CLK`, `HUB2CLK`, `NVDCLK`, `PWRCLK`, `DISPCLK`, `PCIEGENCLK`). `+0` `mode` (`0` = fixed, `1` = master programmable, `2` = slave programmable), `+1` `progIdxFirst`, `+2` `progIdxLast`, `+3..6` `freqDeltaMin/Max` or `masterDomainIdx`.
- **`CLK_PROG` v1.0 (`BIT 'C' + 0x0c`):** Header (`+1` `hdr`, `+2` `base_sz`, `+3` `cnt`, `+4` `slave_sz`, `+5` `slave_cnt`, `+6` `vf_sz`, `+7` `vf_cnt`). Each entry defines `ptype = flags & 0xf`, `source = (flags >> 4) & 3` (`0` = PLL, `1` = ONE_SOURCE, `2` = NAFLL), `+1..2` `freqMaxMHz`, slave domain ratio entries `(domIdx, ratio)`, and the `VFE_EQU` curve index (`e + base_sz + slave_sz * slave_cnt`).
- **`CLK_NAFLL_DEVICE` v1.0 (`BIT 'C' + 0x10`):** Maps each NAFLL (`id`: `3..8` = `GPC0..5`, `0` = `SYS`, `2` = `XBAR`) to its `clkDomain`, reference `inputFreqMHz` (`405 MHz`), `mdiv` (`16`), logic/SRAM ADC indices (`+9`, `+10`), and `dvcoMinFreqVFEIdx` (`+13..14`).
- **`CLK_ADC_DEVICE` v1.0 (`BIT 'C' + 0x14`):** Lists on-die ADCs (`id`: `3..8` = `GPC0..5` at `0x1e02a4 + g*0x400`, `0x0a` = `SYS_ISINK`/`LTC` at `0x132aa4`, `0` = `SYS` at `0x136ea4`).

---

## 5. `FAN_COOLER` & `FAN_POLICY` v1.0 (`BIT 'P' + 0x58 / +0x5c`) `[Boundary/Verified]`

- **`FAN_COOLER` v1.0 (`esz >= 20`, up to 8 coolers supported):**
  - `+0` `type` (`1` = `ACTIVE_PWM`, `2` = `ACTIVE_PWM_TACH_CORR`), `+2` `pwmMinPct`, `+3` `pwmMaxPct`, `+4` `tachGpioFunc`, `+5` `tachRate` (pulses/rev), `+10` `pwmGpioFunc`, `+11..13` 24-bit `pwmFreqHz` (`27,000 Hz` → `rawPeriod = 27,000,000 / 27,000 = 1000` for `THERM_PWM`/`PMGR`; `108 MHz` base for `VID_PWM`), `+14..15` `rpmMin`, `+16..17` `rpmMax`, `+18..19` `propGain`, `+20..21` `maxFanMinHoldMs`, `+23` `maxFanPwmPct`.
  - PWM percentages convert to `UFXP16.16` (`pct * 65536 / 100`). `bPwmInverted` comes from the DCB GPIO entry (`gpio.log[0] & 1`).
- **`FAN_POLICY` v1.0 (`esz >= 50`, `type = 1` `IIR_TJ_FIXED_DUAL_SLOPE_PWM`, full 3-point curve in patch `0032`):**
  - `+2` `coolerIdx`, `+3..4` `samplingPeriodMs` (`200 ms`), `+5..12` IIR filter gains/power, `+13..14` `tDelta`, `+15..16` `tHyst`, `+17` `pwm0`, `+18` `pwm1`, `+19` `pwm2`, `+20` `use_pwm` (`& 1`: `1` = PWM mode, `0` = RPM mode), `+21..22` `tj0` (`SFXP11.5` °C → `<< 3` for `SFXP24.8`), `+23..24` `rpm0`, `+25..26` `tj1`, `+27..28` `rpm1`, `+29..30` `tj2`, `+31..32` `rpm2`, `+49` `fanStopI2cPowerChannelIdx` (`0xff` = none).

---

## 6. `PMGR` / `POWER_SENSE` v2.0 & `M0209` `PATRAM` `[Open/HW]` `[Boundary/Verified]`

### 6.1 `POWER_SENSE` v2.0 `UFXP8.8` Shunt Encoding (`BIT 'P' + 0x28`, Patch `0008`)
In `POWER_SENSE` v2.0 (`esz >= 0x15`), **bit 0 of `entry + 0x02`** selects fractional **`UFXP8.8` milliohms** across the full 16-bit resistor word (`uohm = (raw_u16 * 1000) >> 8`), rather than the pre-Pascal `u8 mohm + u8 flags` layout. For example, on GTX 1080 Founders/reference boards, the three `INA3221` rails encode `0x0500` (`5.0 mΩ`), `0x0500` (`5.0 mΩ`), and `0x0200` (`2.0 mΩ`), alongside two `dt == 0x02` (`BA13HW`) on-die block-activity power sensors.

Companion `PMGR` tables parsed in `gp102_pmu_build_pmgr_groups()` (and `iccsense/base.c` in patch `0033` to filter `INA3221` rails to `TOTAL_GPU` contributors):
- **`PWR_EQUATION` (`P+0x40`, v1.0):** `0x05` `LEAKAGE_DTCS12` and `0x03` `BA1X_SCALE` (`constF = round(ba2mW * utilsClkMHz * 10^6 / (gpc2ClkMHz * refVolt_mV^2))`).
- **`PWR_CHANNEL` (`P+0x3c`, v2.0):** Physical sensor channels (`type = 0x01`) and summed/weighted relationship channels (`type = 0x02`, `WEIGHT` `s16` relationships).
- **`POWER_BUDGET` / `PWR_POLICY` (`P+0x2c`, v3.0):** `0x01` `TOTAL_GPU` (e.g. `180 W` rated / `200 W` max TDP), `0x04` `PROP_LIMIT`, `0x05` `WORKLOAD_SINGLE_1X`, and `0x0a`/`0x2a` `HW_THRESHOLD` policies.

### 6.2 `M0209` GDDR5X Link-Training `PATRAM` (Patch `0024`)
Upstream `nvkm` already includes a parser for `BIT 'M'` subtable `M0209` (`subdev/bios/M0209.c`), but `ramgp100.c`/`ramgp102.c` never programmed it into hardware. On GDDR5X boards:
- `M0209` entry `1` holds 96 32-bit `DQ` pattern indices; when `m1e.v02_07 == 2`, each index is remapped through `M0209` entry `m1e.v03` (`M0209[7]`).
- `M0209` entry `3` holds 96 4-bit metadata nibbles, duplicated into both nibbles (`meta = (m & 0xf) | ((m & 0xf) << 4)`).
- All 96 `(dq, meta)` pairs must be written to **both** subpartition 0 (`0x9a0968` addr, `0x9a0920` bank0/bank1 meta, `0x9a0918` DQ) and subpartition 1 (`0x9a096c`, `0x9a0924`, `0x9a091c`). Without subpartition 1 `PATRAM` loaded, GDDR5X 10 Gbps link training fails immediately on cold boot.
