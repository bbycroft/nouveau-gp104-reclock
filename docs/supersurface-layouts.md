# GP104 R580 SuperSurface & RPC Byte Layouts (`os_ver = 0x02498436`)

This companion to [`pmu-rpc-and-supersurface.md`](pmu-rpc-and-supersurface.md) provides the complete, code-verified byte/dword layouts and field encodings for every `BOARDOBJGRP` (`SET` and `GET_STATUS`), `FBQ_MSGQ` message, and `LPWR` RPC used on GP104 R580 (`580.178.04`).

**Conventions:**
- All multi-byte fields are **little-endian**.
- Unlisted offsets within each group's zeroed region are `0x00`.
- SuperSurface allocation size: `0x00280000` (2.5 MiB) in `NVKM_MEM_TARGET_INST` (`dmaIdx = 2`).

---

## 1. Common `BOARDOBJGRP` Header & Queue-1 RPC Framing

### 1.1 `BOARDOBJGRP` SuperSurface Header

| Offset | Type | Field | Encoding / Notes |
|---:|---|---|---|
| `+0x00` | `u32` | `magic` | `(classId << 16) \| (b1 << 8) \| type`:<br>• **E32:** `0x00<cls>ff01` (or `0x00ffff01` for sub-groups `PWR_CHRELATIONSHIP`, `PWR_POLICY_RELATIONSHIP`, `PWR_VIOLATION`; `0x00220101` for `THERM_DEVICE`, `0x00230102` for `THERM_CHANNEL`)<br>• **E255:** `0x00<cls>ff02` (`VFE_VAR` `0x0019ff02`, `CLK_PROG` `0x0002ff02`) or `0x00<cls>ff05` (`VFE_EQU` `0x001aff05`, `CLK_VF_POINT` / `CLK_VF_POINT_STATUS` `0x0005ff05`) |
| `+0x04` | `u32` | `objSlots` | Max active slot index + 1 (count; `I2C_DEVICE` uses `0x00020001`) |
| `+0x08` | `u32[N]` | `objMask` | **E32:** 1 dword (`+0x08`, bits `0..31`), followed by group header fields at `+0x0c..`.<br>**E255:** multi-dword bitmask at `+0x08`, `+0x0c`, `+0x10`, … (up to 8 dwords `+0x08..+0x24` for 255 bits; 96-entry groups populate `+0x08..+0x10`), followed by group header fields at `+0x28..`. |

### 1.2 Queue-1 FBQ CMDQ Slot (`o = 0x8200 + s * 0x800`, `s = 0..15`)

| Dword | Slot Off | Field | Encoding |
|---:|---:|---|---|
| `pkt[0]` | `o+0x00` | `slot` | `s` (`0..15`) |
| `pkt[1]` | `o+0x04` | `hint` | Payload/element size hint (bytes) |
| `pkt[2]` | `o+0x08` | `cmdHdr` | `0x00010c00 \| unit \| (((s + 1) & 0xff) << 24)` (`seq_id = (s + 1) & 0xff`) |
| `pkt[3]` | `o+0x0c` | `reserved` | `0` |
| `pkt[4]` | `o+0x10` | `rpcHdrOff` | `0x14` |
| `pkt[5]` | `o+0x14` | `rpcHdr` | `(func << 16) \| (unit << 8)` (`func = 0x00` for `BOARDOBJGRP_CMD`) |
| `pkt[6]` | `o+0x18` | `flags` / `rstat` | Request: `0x1b` (`BOARDOBJGRP`) or `0` (`LPWR`/`VOLT_SET`/`I2C`/`ACR`/`LOGGER`). Reply: `(rstat >> 8) & 0xff` = `flcnStatus` (`0` = `FLCN_OK`) |
| `pkt[7]` | `o+0x1c` | `reserved` | `0` |
| `pkt[8]` | `o+0x20` | `execTimeNs` | Request: `0`. Reply: non-zero execution time written by PMU |
| `pkt[9]` | `o+0x24` | `cmdClass` | For `BOARDOBJGRP` RPCs: `(cmdId << 8) \| classId` — `cmdId = 0x00` (`SET`), `cmdId = 0x01` (`GET_STATUS`, e.g. `0x0116`, `0x0117`, `0x0105`) |
| `pkt[10..11]` | `o+0x28..0x2c` | `arg1..arg2` | `0` for `BOARDOBJGRP` RPCs |

---

## 2. `FBQ_MSGQ` (`0x010200`) 64-Byte Slot Layout

16 slots × `0x40` bytes (`w[0..15]`). `MSGQ_HEAD` = `0x4c8` (PMU), `MSGQ_TAIL` = `0x4cc` (host, `(tail + 1) & 0xf`).
Common `w[0]` (`RM_FLCN_QUEUE_HDR`): `[7:0]` `unit`, `[15:8]` `size` (bytes), `[23:16]` `flags` (`0x04` = event), `[31:24]` `seq_id`.

- **Sync RPC reply (`unit == 0x0f`, `size == 0x18`, `(w[1] >> 16) & 0xff == 0x04`):** `w[5]` (`+0x14`) = completed CMDQ `seq_id`.
- **Async `PERF DOMGRP` TDP limits (`unit == 0x13`, `size >= 0x28`, `(w[5] & 0xff) == 0`):**
  - `w[4]` (`+0x10`): PMU timestamp
  - `w[5]` (`+0x14`): `eventType` (`bits[7:0] == 0`)
  - `w[6]` (`+0x18`): `domGrp[0].pstate`, `w[7]` (`+0x1c`): `domGrp[0].gpc2clk` (2× kHz; `0` / `0xffffffff` = uncapped)
  - `w[9]` (`+0x24`): `domGrp[1].pstate`, `w[10]` (`+0x28`): `domGrp[1].gpc2clk` (valid when `size >= 0x30`; effective GPC cap = `min(valid w[7], valid w[10]) / 2` kHz)
- **Async `LPWR` event (`unit == 0x03`, e.g. `DISALLOW_ACK`):** `w[1]` (`+0x04`) = LPWR msg header/ID, `w[4]` (`+0x10`) = payload word.

---

## 3. Thermal Groups (`Unit 0x14`)

### 3.1 `THERM_DEVICE` (`0x03c4b0`, Class `0x22`, hint `0x48`)
Header `0x10` B (`+0x00 = 0x00220101`, `+0x04 = 1`, `+0x08 = 1`), Entry `0x20` B (1 internal GPU sensor):
- Entry 0 (`+0x10`): `+0x00 = 1` (GPU internal), `+0x04 = 0x00010000`, `+0x08 = 0x00040000`, `+0x0c = 0xffff0000`, `+0x10 = 0x75f1ffff`, `+0x14 = 0x02a80001`.

### 3.2 `THERM_CHANNEL` (`0x0394b0`, Class `0x23`, hint `0x58`)
Header `0x30` B (`+0x00 = 0x00230102`, `+0x04 = 2`, `+0x08 = 3`), Entry `0x30` B (2 entries):
- Entry 0 (`+0x30`): `+0x00 = 1`, `+0x04 = 0x01000000`, `+0x08 = 0x00010000`, `+0x0c = 0xffffd800`, `+0x10 = 0x00008700`.
- Entry 1 (`+0x60`): `+0x00 = 1`, `+0x04 = 0x01000001`, `+0x08 = 0x00010000`, `+0x0c = 0xffff0000`, `+0x10 = 0x0000fff8`, `+0x1c = 1`, `+0x24 = 0x00000100`.

### 3.3 `THERM_POLICY` (`0x03cae0`, Class `0x24`, hint `0xb8`)
From VBIOS `BIT 'P' + 0x50` (`v0x10`, max 8 entries). Header `0x50` B, Entry `0x90` B:
- **Header:** `+0x00 = 0x0024ff01`, `+0x04 = slots`, `+0x08 = mask`, `+0x10 = 0xffff00ff | (gps_idx << 8)`, `+0x14 = 0x0000ff00`, `+0x18 = 1`, `+0x3c..+0x4c = 0x0000ff00` (5 dwords).
- **Entry (`DTC_VF`, VBIOS `type == 1` → PMU `4`; VBIOS `SFXP11.5` temps shifted `<< 3` to `SFXP24.8`):**
  - `+0x00 = 4`, `+0x04 = 0x00000100 | ch_idx`, `+0x08 = rated`, `+0x0c = lmin`, `+0x10 = lmax`, `+0x20 = period_ms * 1000`
  - `+0x4c = 0x00000101`, `+0x54 = 0x01030000`, `+0x58 = 0x0000ffff`, `+0x5c = 0x00040000 | ((rated - 8) & 0xffff)`
  - `+0x60 = rated + d_agg`, `+0x64 = rated + d_mod`, `+0x68 = rated + d_rel`, `+0x6c = rated + d_dis`
  - `+0x70 = 0x00ffff00`, `+0x74 = hold_ms`, `+0x78 = 4 + ((VBIOS[e+11] >> 7) & 1)`.

---

## 4. Fan Groups & Status (`Unit 0x12`)

### 4.1 `FAN_COOLER` (`0x010650`, Class `0x16`, hint `0x78`)
Header `0x10` B (`+0x00 = 0x0016ff01`, `+0x04 = slots`, `+0x08 = mask`), Entry `0x50` B (`rec[0..19]`, max 8 coolers):

| Entry Off | Dword | Field | Encoding |
|---:|---:|---|---|
| `+0x00` | `rec[0]` | `type` | `1` = `ACTIVE_PWM`, `2` = `ACTIVE_PWM_TACH_CORR` |
| `+0x04` | `rec[1]` | `tachCfg` | `(tach_rate << 24) \| BIT(16)` if tach present, else `0` |
| `+0x08` | `rec[2]` | `tachPin` | `u32` GPIO pin |
| `+0x0c`/`+0x10` | `rec[3..4]` | `rpmMin`/`rpmMax` | `u32` RPM bounds |
| `+0x14`/`+0x18` | `rec[5..6]` | `pwmMin`/`pwmMax` | `UFXP16.16`: `round(pct * 65536 / 100)` (`<= 0x10000`) |
| `+0x1c` | `rec[7]` | `rawPeriod` | `round(clk_hz / pwm_hz)` (`108 MHz` for `pwmSource` 4/5, `27 MHz` otherwise; fallback `0x3e8`) |
| `+0x20..+0x28` | `rec[8..10]` | `maxFan*` | `rec[8] = 0x60` if max-fan override present; `rec[9] = maxFanPwm` (`UFXP16.16`); `rec[10] = (max_ms * 1000000ULL) >> 10` |
| `+0x2c` | `rec[11]` | `pwmSim` | `UFXP16.16` manual override duty (`0` in auto) |
| `+0x30` | `rec[12]` | `pwmSource` | `1`=PMGR_PWM1, `2`=PMGR_PWM0, `3`=THERM_PWM, `4`=THERM_VID_PWM_0, `5`=THERM_VID_PWM_1, `10`=SCI_FAN_0 |
| `+0x34` | `rec[13]` | `flags` | `BIT(0)` = `pwm_inv`, `BIT(8)` = `bPwmSimActive` |
| `+0x38` | `rec[14]` | `propGain` | `u16` (`type == 2` only) |

### 4.2 `FAN_POLICY` (`0x011060`, Class `0x17`, hint `0x98`)
Header `0x10` B (`+0x00 = 0x0017ff01`, `+0x04 = slots`, `+0x08 = mask`, `+0x0c = 1`), Entry `0x70` B (`rec[0..27]`, max 8 policies):

| Entry Off | Dword | Field | Encoding |
|---:|---:|---|---|
| `+0x00` | `rec[0]` | `type` | `1` (`IIR_TJ_FIXED_DUAL_SLOPE_PWM`) |
| `+0x04` | `rec[1]` | `coolerRef` | `0x0000ff00 \| (cooler_idx << 16)` |
| `+0x08` | `rec[2]` | `sampleMs` | `sample_ms ?: 200` |
| `+0x0c` | `rec[3]` | `modeFlags` | `(use_pwm & 1) << 8` (`0` = RPM, `1` = PWM) |
| `+0x10..+0x1c` | `rec[4..7]` | `gain*/filtPwr` | `u16` IIR `gainMin`, `gainMax`, `gainSt`, `filtPwr` |
| `+0x20`/`+0x24`/`+0x28` | `rec[8..10]` | `tHyst`/`tDelta`/`tjMid` | `SFXP24.8` (`VBIOS SFXP11.5 << 3`) |
| `+0x2c`/`+0x30` | `rec[11..12]` | `pwmMid`/`rpmMid` | `UFXP16.16` `pwm1` / `u16` `rpm1` |
| `+0x34`/`+0x38` | `rec[13..14]` | `pwmSlope01`/`rpmSlope01` | `(round((pwm1_fxp - pwm0_fxp) * 32 / (tj1 - tj0)) & 0xffff) << 8` / `round((rpm1 - rpm0) * 8192 / (tj1 - tj0))` |
| `+0x3c`/`+0x40` | `rec[15..16]` | `pwmSlope12`/`rpmSlope12` | Same formula for segment `1 → 2` |
| `+0x44` | `rec[17]` | `fanStopFlags` | Stock: `0`. With `NvFanZeroRpmC`: `0x00000101` (`bFanStopSupported=1`, `bFanStopEnable=1`) |
| `+0x48`/`+0x4c` | `rec[18..19]` | `fanStopLower`/`Upper` | Stock: `0`. With `NvFanZeroRpmC`: `(N - 5) << 8` / `N << 8` (`SFXP24.8`, `N ∈ [40..60]`) |
| `+0x50..+0x5c` | `rec[20..23]` | `fanStopPwr/Hold` | `0` |
| `+0x60` | `rec[24]` | `fanStopI2cPwrChIdx` | Stock: `VBIOS[e+49]` (default `0xff`). With `NvFanZeroRpmC`: `0xff` (temp-only) |

### 4.3 `FAN_COOLER_STATUS` (`0x012280`) & `FAN_POLICY_STATUS` (`0x012890`)
Both use `GET_STATUS` (`pkt[9] = 0x0116` / `0x0117`, hint `0x58`), Header `0x10` B, Entry `0x30` B:
- **`FAN_COOLER_STATUS` entry:** `+0x00` `type`, `+0x0c` `rpm`, `+0x10` `applied_q16` (`UFXP16.16`), `+0x14` `requested_q16` (`UFXP16.16`), `+0x1c` `feedback_rpm` (`type==2`), `+0x20` `target_rpm` (`type==2`).
- **`FAN_POLICY_STATUS` entry:** `+0x00` `type`, `+0x1c` `request_rpm`, `+0x20` `input_q8` (`SFXP24.8` filtered Tj), `+0x28` `stop_active` (`bits[7:0]`).

---

## 5. Voltage Groups (`Unit 0x0e`)

- **`VOLT_RAIL` (`0x1e5770`, Class `0x12`, hint `0x78`, `0x100` B written):**
  `+0x00 = 0x0012ff01`, `+0x04 = 1`, `+0x08 = 1`, `+0x10 = 1`, `+0x20 = 2` (`LOGIC`), `+0x28 = (ov_idx << 16) | alt_rel_idx`, `+0x2c = ((margin_idx == 0xff ? 0xffff : margin_idx) << 16) | vmin_idx`, `+0x30 = 0xffff0000 | dev_idx_def`, `+0x38 = 1`, `+0x3c = 0x0000019f` (`leakagePwrEquIdx`), `+0x5c = 0x00000157` (`dynamicPwrEquIdx`), `+0x64 = 0xffff0000`, `+0x68 = 0x0000ffff`.
- **`VOLT_DEVICE` (`0x1e4b50`, Class `0x13`, hint `0x78`, `0x10` B hdr + `0x40` B entry):**
  Header `+0x00 = 0x0013ff01`, `+0x04 = 1`, `+0x08 = 1`. Entry (`+0x10`): `+0x00 = 3` (`PWM`), `+0x08 = switch_us` (`128`), `+0x0c = min_uv` (`300000`), `+0x10 = max_uv` (`1300000`), `+0x14 = step_uv` (`6250`), `+0x1c = period` (`160`), `+0x20 = base_uv` (`300000`), `+0x24 = scale_uv` (`1000000`), `+0x28 = pwm_source` (`4`), `+0x2c = 0xff`, `+0x30 = 0xffffffff`.
- **`VOLT_POLICY` (`0x1e5360`, Class `0x14`, hint `0x48`, `0x10` B hdr + entry):**
  Header `+0x00 = 0x0014ff01`, `+0x04 = 1`, `+0x08 = 1`. Entry (`+0x10`): `+0x00 = policy_type ?: 1` (`SINGLE_RAIL`), `+0x04 = policy_rail_idx` (`0`).

---

## 6. VFE, AVFS Clocks, & PERF Groups (`Units 0x13 & 0x0d`)

### 6.1 `VFE_VAR` (`0x1a23b0`, Unit `0x13`, Class `0x19`, hint `0x208`)
Header `0x30` B (`+0x00 = 0x0019ff02`, `+0x04 = vcnt`, `+0x08 = (1U << vcnt) - 1`, `+0x28 = poll_ms`), Entry `0x1e0` B:
- Common: `+0x00 = pmu_type`, `+0x04 = outRangeMin` (`f32`), `+0x08 = outRangeMax` (`f32`).
- **`SINGLE_SENSED_FUSE` (VBIOS `4` → PMU `7`):** `+0x0c = dep_vars[i]`, `+0x2c..+0x34 = var_equ[i][0..2]` (if `i < 3`), `+0x148 = def_val` (`VBIOS[e+13]`), `+0x14c = 0x01000100`, `+0x154 = hw_corr` (`VBIOS[e+17]`), `+0x15c = (vfield_ver << 8) | vfield_id`, `+0x160 = 1`, `+0x164 = 1`, `+0x168 = (hi << 8) | lo`, `+0x16c = fuse_reg`, `+0x1a0 = 1`, `+0x1a4 = 1`, `+0x1a8 = ver_bits`, `+0x1ac = ver_reg`.
- **`SINGLE_SENSED_TEMP` (VBIOS `3` → PMU `8`):** `+0x0c = dep_vars[i]`, `+0x2c..+0x34 = var_equ[1][0..2]`, `+0x140 = 0x0500` (`5.0 °C`), `+0x144 = 0x0500`, `+0x14c = 0x9600` (`150.0 °C`).
- **`SINGLE_VOLTAGE` (VBIOS `2` → PMU `9`):** `+0x0c = dep_vars[i]`, `+0x2c..+0x34 = var_equ[2][0..2]`.
- **`DERIVED_PRODUCT` / `DERIVED_SUM` (VBIOS `5`/`6` → PMU `2`/`3`):** `+0x130 = (var_d1 << 8) | var_d0`.

### 6.2 `VFE_EQU` (`0x15a2a0`, Unit `0x13`, Class `0x1a`, hint `0x138`)
Header `0x110` B (`+0x00 = 0x001aff05`, `+0x04 = active_equ`, `+0x08..+0x10 = equ_mask[0..2]`), Entry `0x90` B (max 96):
- Common: `+0x00 = pmu_type` (`3`=QUADRATIC, `2`=MINMAX, `1`=COMPARE), `+0x04 = ((nxt == 0xff ? 0xffff : nxt) << 16) | vidx`, `+0x08 = unit`, `+0x0c = outRangeMin` (`f32`), `+0x10 = outRangeMax` (`f32`).
- `QUADRATIC` (`3`): `+0x18..+0x20 = coeffs[0..2]` (`f32`).
- `MINMAX` (`2`): `+0x18 = (eq0 << 16) | bmax`, `+0x1c = eq1`.
- `COMPARE` (`1`): `+0x18 = (eq_t << 16) | func`, `+0x1c = eq_f`, `+0x20 = criteria` (`f32`).

### 6.3 `CLK_DOMAIN` (`0x079d30`, Unit `0x0d`, Class `0x01`, hint `0x1b8`)
Header `0x70` B (`+0x00 = 0x0001ff01`, `+0x04 = 9`, `+0x08 = 0x1ff`, `+0x0c = 0x19f`, `+0x14 = VBIOS_u16[cd+5]`, `+0x18 = 0xffff0000`, `+0x1c = 0x01000031`, `+0x20 = 1`, `+0x24 = 1`, `+0x50 = 0xffff0200`, `+0x54..+0x5c = 0xffffffff`), Entry `0x190` B (9 domains: `0:GPC2CLK`, `1:XBAR2CLK`, `2:MCLK`, `3:SYS2CLK`, `4:HUB2CLK`, `5:NVDCLK`, `6:PWRCLK`, `7:DISPCLK`, `8:PCIEGENCLK`):
- `+0x00 = stype` (`3`=FIXED, `5`=MASTER, `6`=SLAVE), `+0x04 = api_dom`, `+0x08 = dom_mask`, `+0x0c = 0x101` (`i∈{0,1,3}`) / `0x200` (`i∈{4,7}`).
- Fixed (`mode == 0`): `+0x14 = dmin_max & 0xffff`.
- Programmable (`mode != 0`): `+0x18 = 1`, `+0x1c = (p1 << 8) | p0`, `+0x24 = 0x0002b750` (`i==0`), `+0x28 = dmin_max` (`i∈{0,2}`), `+0x54` (master: `0x101` for `i==0`, `0xff03`/`0xff06` else; slave: `0x202` for `i==1`, `0x404` for `i==3`, `0xff05`/`0xff00` else), `+0x58 = (dmin_max & 0xff) << 8` (non-XBAR/SYS slaves), `+0x5c = 0x0a` (`i==0`) / `0x100` (`i==2`) / `0x10` (`i==7`).

### 6.4 `CLK_PROG` (`0x07f3f0`, Unit `0x0d`, Class `0x02`, hint `0x0d8`)
Header `0x30` B (`+0x00 = 0x0002ff02`, `+0x04 = cc`, `+0x08 = (1U << cc) - 1`, `+0x28 = (cvcnt << 8) | cscnt`), Entry `0xb0` B:
- `+0x00 = pmu_type` (`3` for `ptype==0`, `4` for `ptype==1`, else `1`), `+0x04 = src << 16`, `+0x08 = fmax | (src == 0 ? sdata << 16 : 0)`, `+0x0c = (gain << 24) | (vfe_eq << 16) | flg`.
- GPC entries: `+0x10 = 0x004f0000` (`vfPointIdx 0..79`), `+0x50 = 500000`, `+0x54 = 0x30`, `+0x58 = 0x75`, `+0x5c = (sdom1 << 24) | (srat0 << 16) | (sdom0 << 8)`, `+0x60 = 0xff00ff00 | srat1`.
- MCLK/DISP entries (`vp = 80..95`): `+0x10 = (vp << 16) | vp`, `+0x5c = 0x60000000 | (sdom << 16)`, `+0x60 = 0x88ff0000 | sval`, `+0x64 = 0xf4ff0000`, `+0x68 = 0x88ff0000`.
- Other domains: `+0x10 = 0xffffffff`, `+0x5c = 0xff00ff00`, `+0x60 = 0xff00ff00`.

### 6.5 `CLK_VF_POINT` (`0x08a370`, Class `0x05`, hint `0x138`) & `CLK_VF_POINT_STATUS` (`0x0b8c50`)
- **`CLK_VF_POINT` (`SET`, `pkt[9] = 0x0005`):** Header `0x110` B (`+0x00 = 0x0005ff05`, `+0x04 = vf_cnt`, `+0x08..+0x10 = mask`), Entry `0x20` B:
  - `VOLT_PRI` (`0..79`): `+0x00 = 3`, `+0x08 = 450000 + i * 10000` (`sourceVoltageuV`).
  - `FREQ` (`80..vf_cnt-1`): `+0x00 = 2`, `+0x04 = fmax << 16`.
- **`CLK_VF_POINT_STATUS` (`GET_STATUS`, `pkt[9] = 0x0105`, hint `0x138`):** Same `0x110` B request header; Entry `0xa0` B:
  - `+0x0c` (`u16` in `[15:0]`): evaluated `freqMHz` (GPC2CLK `fkhz = fmhz * 500`; MCLK `fkhz = fmhz * 1000`)
  - `+0x10` (`u32`): evaluated `voltageuV` (`450,000..1,300,000` µV).

### 6.6 `CLK_ADC_DEVICE` (`0x079500`), `CLK_NAFLL_DEVICE` (`0x07ebc0`), `CLK_FREQ_CONTROLLER` (`0x07cfa0`)
- **`CLK_ADC_DEVICE` (Class `0x03`, hint `0x068`, `0x30` B hdr + `0x40` B entry):**
  Header `+0x00 = 0x00030301`, `+0x04 = cnt`, `+0x08 = mask`, `+0x0c = 0x101`, `+0x10 = mask`. Entry: `+0x00 = t`, `+0x04 = 0x01000000 | id`, `+0x08 = nmask`, `+0x18 = slope` (µV/code), `+0x1c = intercept` (µV).
- **`CLK_NAFLL_DEVICE` (Class `0x04`, hint `0x068`, `0x30` B hdr + `0x40` B entry):**
  Header `+0x00 = 0x00040101`, `+0x04 = cnt`, `+0x08 = mask`, `+0x0c = 0x31`, `+0x10 = 10000` (step µV), `+0x14 = 450000` (min µV), `+0x18 = 80` (LUT entries), `+0x1c = mask`, `+0x20 = 0x30`. Entry: `+0x00 = t`, `+0x04 = id` (`u8`), `+0x05 = 0x10`, `+0x06..+0x07 = VBIOS[e+5..6]`, `+0x0a = VBIOS_u16[e+11]`, `+0x0c = 1` (`u16`), `+0x10 = dom_mask`, `+0x14 = 0x000a0001`, `+0x1c = (VBIOS_u16[e+13] << 16) | 1`, `+0x20 = 0x01000000 | (VBIOS[e+10] << 16) | VBIOS[e+9]`, `+0x24 = 1`, `+0x28 = domain_nafll_mask` (first entry per domain).
- **`CLK_FREQ_CONTROLLER` (Class `0x06`, hint `0x108`, `0x20` B hdr + `0xe0` B entry):**
  Header `+0x00 = 0x0006ff01`, `+0x04 = cnt`, `+0x08 = mask`, `+0x0c = VBIOS_u16[fc+4]`. Entry: `+0x00 = t`, `+0x04 = (VBIOS[e+3] << 16) | (VBIOS[e+2] << 8)`, `+0x08 = dom_mask`, `+0x0c = VBIOS_u16[e+26]`, `+0x38 = 0x00ff0100`, `+0x3c = 0x00ff0000`.

### 6.7 `PSTATE` (`0x1d1130`) & `VPSTATE` (`0x1c0200`)
- **`PSTATE` (Unit `0x13`, Class `0x1c`, hint `0x448`, `0x10` B hdr + `0x420` B entry):**
  Header `+0x00 = 0x001c0401`, `+0x04 = max_slots`, `+0x08 = pmask`, `+0x0c = 0x00010000 | ccnt`. Entry: `+0x00 = 3`, `+0x04 = i`, `+0x08 = (pnum == 0x0f) ? 0x400 : 0x80`, `+0x0c = BIT(0x0f - pnum)`, `+0x14 + c * 12 = { nom*mult, min*mult, max*mult }` (`mult = 1` for `c == 8` PCIEGEN, `1000` else).
- **`VPSTATE` (Unit `0x13`, Class `0x1b`, hint `0x138`, `0x40` B hdr + `0x110` B entry):**
  Header `+0x00 = 0x001b0302`, `+0x04 = max_vslots`, `+0x08 = vmask`, `+0x28 = idx_tdp | (idx_base << 8) | (idx_boost << 16) | (idx_base << 24)`, `+0x2c = 0xffffffff`, `+0x30 = 0xffff00ff | (idx_base << 8)`, `+0x34 = 0x00ffffff | (idx_imp << 24)`, `+0x38 = ccnt`. Entry: `+0x00 = 3`, `+0x04 = pstateIdx << 16`, `+0x08 = cmask`, `+0x0c + c * 8 = { f0 | (f1 << 16), f1 | (f0 << 16) }`.

---

## 7. PMGR Power Groups (`Unit 0x18`)

- **`I2C_DEVICE` (`0x01b6e0`, Class `0x2a`, hint `0x038`, `0x10` B hdr + `0x10` B entry):**
  Header `+0x00 = 0x002aff01`, `+0x04 = 0x00020001`, `+0x08 = 1`. Entry 0: `+0x00 = 0x4e` (`INA3221`), `+0x04 = extdev.addr << 16`, `+0x08 = 0x00000c28`, `+0x0c = i2c_port`.
- **`PWR_EQUATION` (`0x01b0d0`, Class `0x26`, hint `0x058`, `0x10` B hdr + `0x30` B entry):**
  Header `+0x00 = 0x0026ff01`, `+0x04 = slots`, `+0x08 = mask`. `LEAKAGE_DTCS12` (`4`): `+0x04 = VBIOS_u16[eo+1] << 16`, `+0x08 = VBIOS_u16[eo+3]`, `+0x0c..+0x1c = VBIOS_u32[eo+5..24]`. `BA1X_SCALE` (`2`): `+0x04 = const_f`, `+0x08 = max_uv`.
- **`PWR_DEVICE` (`0x0132b0`, Class `0x27`, hint `0x418`, `0x20` B hdr + `0x3f0` B entry):**
  Header `+0x00 = 0x0027ff01`, `+0x04 = ecnt`, `+0x08 = mask`, `+0x0c = 1`, `+0x10 = utils_mhz * 1000`. `INA3221` (`0x4e`): `+0x04 = 0x1000`, `+0x0c = 0x10000 | i2c_idx`, `+0x10 = 0x10000 | r0`, `+0x14 = 0x10000 | r1`, `+0x18 = (cfg << 16) | r2`, `+0x1c = msk`, `+0x20 = 2`, `+0x24 = 0x1000`. `BA13HW` (`0x07`): `+0x04 = 0x1000`, `+0x0c = 1 | (win << 8) | (eq_idx << 16)`, `+0x14 = 0xb0000000 | cfg`, `+0x20 = 0x1000`.
- **`PWR_CHANNEL` (`0x0203b0`, Class `0x28`, hint `0x178`, `0x30` B hdr + `0x150` B entry) & `PWR_CHRELATIONSHIP` (`0x022de0`, `0x10` B hdr + `0x40` B entry):**
  `PWR_CHANNEL` header `+0x00 = 0x0028ff01`, `+0x04 = slots`, `+0x08 = mask`, `+0x0c = 2`, `+0x10 = 0x640000`, `+0x14 = 1`, `+0x18 = phys_mask`, `+0x1c = mask`, `+0x20 = 0xffffffff`, `+0x24 = 0xff`. Entry: `+0x00 = 3` (sensor) / `1` (sum), `+0x04 = pwrRail`, `+0x0c = VBIOS_u32[eo+6]`, `+0x18 = 0x1000`, `+0x1c = VBIOS_u32[eo+10]`, `+0x20 = ch_dep[i]`, `+0x30 = VBIOS[eo+14] | (VBIOS[eo+15] << 8)`. `PWR_CHRELATIONSHIP`: header `0x00ffff01`; entry `+0x00 = 0`, `+0x04 = chIdx`, `+0x08 = (s32)(s16)weight`.
- **`PWR_POLICY` (`0x01bcf0`, Class `0x29`, hint `0x208`, `0xa0` B hdr + `0x1e0` B entry), `PWR_POLICY_RELATIONSHIP` (`0x01f990`, `0x10` B + `0x30` B), `PWR_VIOLATION` (`0x01ffa0`, `0x10` B + `0x30` B):**
  `PWR_POLICY` header `+0x00 = 0x0029ff01`, `+0x04 = slots`, `+0x08 = mask`, `+0x0c = 0x00010130`, `+0x10 = low_mult | 0xff00 | (tgp_idx << 16) | 0xff000000`, `+0x14 = 0xffff00ff | (edpp_idx << 16)`, `+0x18..+0x20 = 0xffffffff`, `+0x24 = base_period | (min_period << 16)`, `+0x28..+0x34 = hw_thresh/hw_pmgr/hw_lim/domgrp masks`, `+0x4c = 0xff`, `+0x58 = 0x1000`, `+0x88 = 0xff`.
  Entry common: `+0x00 = pmu_type` (`0`=TOTAL_GPU, `3`=PROP_LIMIT, `4`=WORKLOAD_SINGLE_1X, `0xb`=HW_THRESHOLD), `+0x04 = ch | (unit << 8) | (smult << 16) | (1U << 24)`, `+0x08 = lmin`, `+0x0c = lmax`, **`+0x10/+0x20/+0x24/+0x2c = lcur`** (updated live by `power1_cap`), `+0x14/+0x18/+0x6c/+0x78 = 0xffffffff`, `+0x1c/+0x68 = 0x100`, `+0x28/+0x74 = 0xfe`.
  `TOTAL_GPU` (`0`): `+0xb4 = VBIOS_u32[eo+35]`, `+0xb8 = VBIOS_u16[eo+39]`, `+0xf0/+0x10c = 0x100`, `+0x110 = rfirst | (rlast << 16)`, `+0x114 = 0x10000000`, `+0x118/+0x138/+0x13c/+0x184/+0x188 = 0x1000`.
  `PROP_LIMIT` (`3`): `+0xc8 = 0x100 | (VBIOS[eo+16] << 16)`. `WORKLOAD_SINGLE_1X` (`4`): `+0xcc = 0xff0000ff`. `HW_THRESHOLD` (`0xb`): `+0xc8 = (cls == 0x2a)`, `+0xd0 = 0x00ff0000`, `+0xd4 = 0x08000100`, `+0xd8 = 0x1000`, `+0xe4 = 0x194`, `+0xe8 = 0xffff0000 | ch`.
  `PWR_POLICY_RELATIONSHIP` entry: `+0x00 = 0`, `+0x04 = policyIdx`, `+0x08 = weight`. `PWR_VIOLATION` entry 0: `+0x04 = 0x011b0000`, `+0x08 = 0x100`, `+0x0c = 0x061a8000`.

---

## 8. `LPWR_LOADIN` (`Unit 0x06`) & `LPWR` (`Unit 0x03`) RPC Layouts

Feature mask: `0x00000208` (`BIT(3)` `ENG_HOLDOFF` | `BIT(9)` `GR_RPPG`); `ctrlId = 0` (`GR`). Output words `out[i]` are read at `pkt[9 + i]` (`slot + 0x24 + i * 4`).

| Unit | Func | Name | Hint | `pkt[9..]` Payload |
|---:|---:|---|---:|---|
| `0x06` | `0x00` | `PRE_INIT` | `0x3c` | `pkt[9] = BIT(0)` (`grpCtrlMask[0]`), `pkt[10..12] = 0`, `pkt[13] = 0` (`archSfSupportMask`), `pkt[14] = 100` (`basePeriodMs`) |
| `0x06` | `0x19` | `RPPG_CTRL_INIT` | `0x2c` | `pkt[9]` out `statsDmemOffset`, `pkt[10] = 0` (`ctrlId`) |
| `0x06` | `0x13` | `PG_CTRL_INIT` | `0x3c` | In: `pkt[13] = 0x208` (`supportMask`), `pkt[14] = 0` (`ctrlId`). Out: `out[1] = holdoff`, `out[3]&0xff = hw_eng`, `out[4] = supportedMask` |
| `0x03` | `0x04` | `ALLOW` | `0x28` | `pkt[9] = 0` (`ctrlId`) |
| `0x03` | `0x05` | `DISALLOW` | `0x28` | `pkt[9] = 0` (`ctrlId`; emits async `unit = 0x03` `DISALLOW_ACK`) |
| `0x03` | `0x06` | `THRESHOLD_UPD` | `0x38` | `pkt[9] = 0` (`ctrlId`), `pkt[10] = 108000` (`idleCycles`, 200 µs), `pkt[11] = 54000` (`ppuCycles`, 100 µs) |
| `0x03` | `0x07` | `STATS_GET` | `0x68` | In: `pkt[25] = 0` (`ctrlId`). Out `raw[0..15]` (`pkt[9..24]`): `0`=entry, `1`=exit, `2`=abort, `4/5`=last entry/exit µs, `6/7`=avg, `8/9`=max, `10`=sleep_us, `11`=nonsleep_us, `14`=disallow_mask |
| `0x03` | `0x08` | `STATS_RESET` | `0x28` | `pkt[9] = 0` (`ctrlId`) |
| `0x03` | `0x09` | `SFM_UPDATE` | `0x2c` | `pkt[9] = 0x208` (`enabledMask`), `pkt[10] = 0` (`ctrlId`) |
