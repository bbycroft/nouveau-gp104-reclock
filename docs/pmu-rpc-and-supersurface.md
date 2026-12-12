# R580 PMU Queue-1 RPC Protocol & SuperSurface ABI

On desktop GP104, the runtime PMU (`os_ver = 0x02498436`) does **not** use Tegra's DMEM-head command queues (`nvkm_falcon_cmdq`). Instead, host ↔ PMU communication runs over a **VRAM-backed 16-slot ring (`Queue 1`)** paired with a shared **`RM_PMU_SUPER_SURFACE`** staging region inside a single 2.5 MiB (`0x280000`) `NVKM_MEM_TARGET_INST` allocation (`dmaIdx = 2`).

---

## 1. Queue-1 Ring & Race-Free `MSGQ` Handshake `[Boundary/Verified]`

### 1.1 Ring Geometry
Each of the 4 command queues (`q = 0..3`) owns 16 fixed 2 KiB (`0x800`) slots in the instance allocation:
```text
slot_offset(q, s) = 0x0200 + (16 * q + s) * 0x0800     # s = 0..15
```
All host RPCs use **Queue 1** (`q = 1`), occupying offsets **`0x8200 .. 0xfa00`** (`0x8200 + s * 0x800`).

### 1.2 Submission & Reply Synchronization (`gp102_pmu_post`)
1. **Drain stale `MSGQ` & arm completion:** Under `pmu->lock`, `gp102_pmu_msgq_drain_locked()` walks any unread 64-byte entries in the 16-slot **FBQ `MSGQ` ring at SuperSurface `0x010200`**, advancing `MSGQ_TAIL` (`0x4cc`) per slot and dispatching async events (`unit = 0x13` `PERF DOMGRP` TDP limits, `unit = 0x03` `LPWR`). `gp102_pmu_post()` then calls `reinit_completion(&pmu->msg_done)` *before* ringing the doorbell.
2. **Write slot & flush BAR0:** Zero the slot header (`>= 16` dwords), write the RPC packet to `ring + 0x8200 + s * 0x800`, and flush VRAM writes with `NV_UFLUSH_FB_FLUSH` (`wr32(0x70000, 1); rd32(0x70000)`).
3. **Ring Queue-1 doorbell:** Write `(s + 1) & 0xf` to `CMDQ_HEAD(1)` (`0x4a4`).
4. **Interrupt-driven completion wait:** When the PMU finishes an RPC, it writes `bExec = 0x10`, `flcnStatus`, and `execTimeNs` (`slot + 0x20`) into the slot in VRAM, pushes a reply entry (`unit = 0x0f`, `size = 0x18`, `msg_id = 0x04`, matching `seq`) to FBQ `MSGQ`, advances `MSGQ_HEAD` (`0x4c8`), and raises Falcon `SWGEN0` (`bit 6 = 0x40`). `gp102_pmu_intr()` clears `SWGEN0`, calls `complete(&pmu->msg_done)`, and schedules `pmu->msg_work` (for async events); the waiter in `gp102_pmu_post()` wakes from `wait_for_completion_timeout(&pmu->msg_done, 200 ms)` and drains `MSGQ` via `gp102_pmu_msgq_drain_locked()` with zero polling churn (all 7 `PMGR` init RPCs complete in ~2.4 ms).
5. **Halt diagnostics:** If `NV_PFALCON_CPUCTL` (`0x100`) sets bit 4 (`HALTED`, `0x10`), `gp102_pmu_post()` dumps the 8-entry Falcon tracebuffer via `0x148`/`0x14c` and returns `-EIO`.

### 1.3 Slot Envelope & `RM_PMU_RPC_HEADER` Layout (LE Dwords at `slot + 0x00`)

| Offset | Dword | Field | Description |
|---:|---:|---|---|
| `+0x00` | `pkt[0]` | `prev_seq` | Current slot index `s` (`0..15`) |
| `+0x04` | `pkt[1]` | `size_hint` | Total command + RPC size check (must be non-zero and `>=` handler expectation) |
| `+0x08` | `pkt[2]` | `cmd_hdr` | `(seq_id << 24) \| 0x00010c00 \| unit_id` (`0x0c` = RPC command type) |
| `+0x0c` | `pkt[3]` | `cmd_flags` | `0` |
| `+0x10` | `pkt[4]` | `rpc_off` | Byte offset to `RM_PMU_RPC_HEADER` (`0x14`) |
| `+0x14` | `pkt[5]` | `rpc_hdr0` | `(function << 16) \| (unit_id << 8) \| rpc_flags` |
| `+0x18` | `pkt[6]` | `rpc_status` | Request: `0x00` / `0x1b`. Reply: byte 0 = `bExec` (`0x10`), **byte 1 = `flcnStatus` (`0x00` = `FLCN_OK`)** |
| `+0x1c` | `pkt[7]` | `reserved` | `0` |
| `+0x20` | `pkt[8]` | **`execTimeNs`** | Written by PMU on completion: RPC execution duration in nanoseconds (non-zero signals slot writeback) |
| `+0x24..` | `pkt[9..]` | `rpc_body` | Function-specific request/reply payload (`BOARDOBJGRP` `classId` at `pkt[9]` when `function == 0x00`) |

---

## 2. GP104 R580 SuperSurface Memory Map (`os_ver = 0x02498436`) `[Boundary/Verified]`

When `rpc.function == 0x00` (`BOARDOBJGRP_CMD`), the PMU DMAs (`xdld` over `dmaIdx = 2`) the corresponding `BOARDOBJGRP` header and records from fixed offsets inside the same `ring` allocation. A mismatched `BOARDOBJGRP` header magic word or out-of-range field halts the PMU (`CPUCTL = 0x50`) or returns a non-zero `flcnStatus`. For exact per-record byte/dword layouts and field encodings, see [`supersurface-layouts.md`](supersurface-layouts.md).

| Offset in `ring` | Unit | `classId` | Group Name | Header Magic | Hdr / Entry Size | Source in `pmu/gp102*.c` |
|---:|---:|---:|---|---:|---|---|
| `0x008200` | — | — | Queue-1 RPC Ring (`16 × 2 KiB`) | — | `0x800` × 16 | `gp102_pmu_post()` (`gp102.c`) |
| `0x010200` | — | — | `FBQ_MSGQ` Reply / Async Ring (`16 × 64 B`) | — | `0x40` × 16 | `gp102_pmu_msgq_drain_locked()` (`gp102.c`) |
| `0x010650` | `0x12` | `0x16` | `FAN_COOLER` | `0x0016ff01` | `0x10` + `N × 0x50` | VBIOS `BIT 'P' + 0x58` + DCB GPIO (`gp102_therm.c`) |
| `0x011060` | `0x12` | `0x17` | `FAN_POLICY` | `0x0017ff01` | `0x10` + `N × 0x70` | VBIOS `BIT 'P' + 0x5c` (`gp102_therm.c`) |
| `0x012280` | `0x12` | `0x16` | `FAN_COOLER_STATUS` (`GET_STATUS`) | `0x0016ff01` | `0x10` + `N × 0x30` | `gp102_pmu_fan_status_locked()` (`gp102_therm.c`) |
| `0x012890` | `0x12` | `0x17` | `FAN_POLICY_STATUS` (`GET_STATUS`) | `0x0017ff01` | `0x10` + `N × 0x30` | `gp102_pmu_fan_status_locked()` (`gp102_therm.c`) |
| `0x0132b0` | `0x18` | `0x27` | `PWR_DEVICE` (`INA3221` + `BA13HW`) | `0x0027ff01` | `0x20` + `N × 0x3f0` | VBIOS `BIT 'P' + 0x28` (`gp102_power.c`) |
| `0x01b0d0` | `0x18` | `0x26` | `PWR_EQUATION` (`DTCS12` + `BA1X`) | `0x0026ff01` | `0x10` + `32 × 0x30` | VBIOS `BIT 'P' + 0x40` (`gp102_power.c`) |
| `0x01b6e0` | `0x18` | `0x2a` | `I2C_DEVICE` (`INA3221`) | `0x002aff01` | `0x10` + `1 × 0x10` | VBIOS `EXTDEV` + `DCB_I2C` (`gp102_power.c`) |
| `0x01b8f0` | `0x01` | — | `I2C_RX_QUEUE` Data Buffer | — | Up to `256 B` | Read by `gp102_pmu_i2c_rd16()` (`gp102_power.c`) |
| `0x01bcf0` | `0x18` | `0x29` | `PWR_POLICY` (`TOTAL_GPU` / `HW_THRESH`) | `0x0029ff01` | `0xa0` + `24 × 0x1e0` | VBIOS `BIT 'P' + 0x2c` (`gp102_power.c`) |
| `0x01f990` | `0x18` | (sub) | `PWR_POLICY_RELATIONSHIP` | `0x00ffff01` | `0x10` + `16 × 0x30` | VBIOS `BIT 'P' + 0x2c` (`gp102_power.c`) |
| `0x01ffa0` | `0x18` | (sub) | `PWR_VIOLATION` | `0x00ffff01` | `0x10` + `1 × 0x30` | Companion to `PWR_POLICY` (`gp102_power.c`) |
| `0x0203b0` | `0x18` | `0x28` | `PWR_CHANNEL` | `0x0028ff01` | `0x30` + `32 × 0x150` | VBIOS `BIT 'P' + 0x3c` (`gp102_power.c`) |
| `0x022de0` | `0x18` | (sub) | `PWR_CHRELATIONSHIP` | `0x00ffff01` | `0x10` + `32 × 0x40` | VBIOS `BIT 'P' + 0x3c` (`gp102_power.c`) |
| `0x0394b0` | `0x14` | `0x23` | `THERM_CHANNEL` | `0x00230102` | `0x30` + `2 × 0x30` | Internal GPU sensor channel (`gp102_therm.c`) |
| `0x03c4b0` | `0x14` | `0x22` | `THERM_DEVICE` | `0x00220101` | `0x10` + `1 × 0x20` | Internal GPU die sensor (`gp102_therm.c`) |
| `0x03cae0` | `0x14` | `0x24` | `THERM_POLICY` | `0x0024ff01` | `0x50` + `N × 0x90` | VBIOS `BIT 'P' + 0x50` (`gp102_therm.c`) |
| `0x079500` | `0x0d` | `0x03` | `CLK_ADC_DEVICE` | `0x00030301` | `0x30` + `N × 0x40` | VBIOS `BIT 'C' + 0x14` + `0x1e02a4` (`gp102_clk.c`) |
| `0x079d30` | `0x0d` | `0x01` | `CLK_DOMAIN` | `0x0001ff01` | `0x70` + `9 × 0x190` | VBIOS `BIT 'C' + 0x08` (`gp102_clk.c`) |
| `0x07cfa0` | `0x0d` | `0x06` | `CLK_FREQ_CONTROLLER` | `0x0006ff01` | `0x20` + `N × 0xe0` | VBIOS `BIT 'C' + 0x18` (`gp102_clk.c`) |
| `0x07ebc0` | `0x0d` | `0x04` | `CLK_NAFLL_DEVICE` | `0x00040101` | `0x30` + `N × 0x40` | VBIOS `BIT 'C' + 0x10` (`gp102_clk.c`) |
| `0x07f3f0` | `0x0d` | `0x02` | `CLK_PROG` | `0x0002ff02` | `0x30` + `N × 0xb0` | VBIOS `BIT 'C' + 0x0c` (`gp102_clk.c`) |
| `0x08a370` | `0x0d` | `0x05` | `CLK_VF_POINT` | `0x0005ff05` | `0x110` + `96 × 0x20` | 80 `VOLT_PRI` (`450..1240 mV`) + MCLK/DISP (`gp102_clk.c`) |
| `0x0b8c50` | `0x0d` | `0x05` | `CLK_VF_POINT_STATUS` (`GET_STATUS`) | `0x0005ff05` | `0x110` + `N × 0xa0` | `gp102_pmu_vf_query_locked()` (`gp102_clk.c`) |
| `0x15a2a0` | `0x13` | `0x1a` | `VFE_EQU` | `0x001aff05` | `0x110` + `96 × 0x90` | VBIOS `BIT 'P' + 0x20` (`gp102_clk.c`) |
| `0x1a23b0` | `0x13` | `0x19` | `VFE_VAR` | `0x0019ff02` | `0x30` + `N × 0x1e0` | VBIOS `BIT 'P' + 0x20` (`gp102_clk.c`) |
| `0x1c0200` | `0x13` | `0x1b` | `VPSTATE` | `0x001b0302` | `0x40` + `N × 0x110` | VBIOS `BIT 'P' + 0x38` (`gp102_clk.c`) |
| `0x1d1130` | `0x13` | `0x1c` | `PSTATE` | `0x001c0401` | `0x10` + `N × 0x420` | VBIOS `BIT 'P' + 0x00` (`gp102_clk.c`) |
| `0x1e4b50` | `0x0e` | `0x13` | `VOLT_DEVICE` | `0x0013ff01` | `0x10` + `1 × 0x40` | VBIOS `BIT 'P' + 0x6c` + DCB `0x81` (`gp102.c`) |
| `0x1e5360` | `0x0e` | `0x14` | `VOLT_POLICY` | `0x0014ff01` | `0x10` + `1 × 0x20` | VBIOS `BIT 'P' + 0x70` (`gp102.c`) |
| `0x1e5770` | `0x0e` | `0x12` | `VOLT_RAIL` | `0x0012ff01` | `0x20` + `1 × 0x50` | VBIOS `BIT 'P' + 0x68` (`gp102.c`) |
| `0x206f60` | `0x02` | — | `SEQ_LOAD` Script Buffer | — | Up to `1,792 B` (`448 × u32`, PMU DMEM `0x9c00..0xa300`) | `gp102_pmu_seq_run()` (`gp102_mclk.c`) |
| `0x260000` | `0x04` | — | `LOGGER` Scratch Buffer (`2 × 8 KiB`) | — | `16 KiB` (`0x4000`) | `gp102_pmu_boot_late()` (`gp102.c`) |

---

## 3. Per-Unit RPC Reference & Ordering Invariants `[Boundary/Verified]`

### 3.1 Boot & Infrastructure (`Units 0x0a, 0x04, 0x0f, 0x01`)
- **`Unit 0x0a` (`ACR`):**
  - `func 0x00` (`INIT_WPR_REGION`): `pkt[9] = 1` (`wprRegionId`), `pkt[10] = 0` (`wprOffset`). Sent once in `boot_late`.
  - `func 0x02` (`BOOTSTRAP_FALCON`): `pkt[9] = falcon_id` (`2` = `FECS`, `3` = `GPCCS`), `pkt[10] = 1` (`bReset`). Must clamp NAFLLs to `<= 607.5 MHz` across this RPC.
- **`Unit 0x04` (`LOGGER`):**
  - `func 0x00` (`INIT`): Configures a 16 KiB non-WPR buffer (`ring + 0x260000`, `pkt[12] = 0x40004000` → `dmaIdx = 2`, two 8 KiB segments). **Required** before `PERF`/`PMGR` load so internal telemetry logging does not attempt DMA to `dmaIdx = 0` (`WPR1`).
- **`Unit 0x0f` (`CMDMGMT`):**
  - `func 0x01` (`DETACH`): Unlocks `NV_PPWR_RESET_PLM` (`0x10a3c4` bit 4) on module unload/suspend. Note that `DETACH` may return without a normal `MSGQ` pulse once halted/detached, so `gp102_pmu_post()` accepts `0x10a3c4 & BIT(4)` as completion.
- **`Unit 0x01` (`I2C`):**
  - `func 0x01` (`RX_QUEUE`): `pkt[9] = (size << 16) | (addr7 << 1)`, `pkt[10] = ((port & 0x1f) << 12) | 0x2f` (hardware I2C, 7-bit address, 1-byte register index, `S + RS + P`), `pkt[11] = reg`, `pkt[12] = 0` (`segment`). Reads big-endian register bytes into SuperSurface `0x01b8f0` (used by `iccsense` patch `0019` to read `INA3221` shunt/bus voltages on PLM-locked port 2).

### 3.2 Thermal & Fan Control (`Units 0x14 & 0x12`)
Initialized eagerly in `gp102_pmu_boot_late()` so autonomous cooling is active immediately:
1. **`Unit 0x14` (`THERM`):** `func 0x06` (`THERM_INIT`, `pkt[9] = 8`) → `func 0x03` (`THERM_HWFS`, `pkt[9] = 0x0004186e`) → `func 0x00` `classId 0x22` (`THERM_DEVICE`) → `func 0x00` `classId 0x23` (`THERM_CHANNEL`) → `func 0x00` `classId 0x24` (`THERM_POLICY`) → `func 0x0a` (`THERM_SLCT`, `1`) → `func 0x04` (`THERM_LOAD`, `1` = load / `0` = unload). `func 0x02` starts/stops the `THERM_POLICY` timer (disabled by default behind `NvThermPolicyTimer=1`, patch `0031`).
2. **`Unit 0x12` (`FAN`):** `func 0x00` `classId 0x16` (`FAN_COOLER`) → `func 0x00` `classId 0x17` (`FAN_POLICY`) → `func 0x01` (`FAN_LOAD`, `1` = load / `0` = unload). Live fan state is queried on demand via `func 0x00` `GET_STATUS` (`pkt[9] = 0x0116` / `0x0117`, SuperSurface `0x012280` / `0x012890`, patch `0031`), and opt-in PMU-native zero-RPM stop (`NvFanZeroRpmC=40..60`, patch `0039`) re-sends `FAN_POLICY` with `rec[17..24]` populated.
3. **Manual `hwmon` Fan Override (Patch `0015`):** Re-sends `FAN_COOLER` (`Unit 0x12, func 0x00, classId 0x16`) with `rec[11] = pwmSim` (`pct * 65536 / 100` in `UFXP16.16`) and **`rec[13] |= BIT(8)` (`bPwmSimActive = 1`)** across all active coolers. Clearing `bPwmSimActive` (`pwm1_enable = 2`) hands control seamlessly back to the PMU's 200 ms `FAN_POLICY` loop.

### 3.3 Core Voltage (`Unit 0x0e` `VOLT`)
1. **Initialization (`gp102_pmu_volt_init_locked`):**
   - `BOARDOBJGRP_SET` (`func 0x00`): `0x12` (`VOLT_RAIL`) → `0x13` (`VOLT_DEVICE`) → `0x14` (`VOLT_POLICY`) → `func 0x03` (`VOLT_LOAD`) → **second `0x12` (`VOLT_RAIL`) `SET`** → `func 0x04` (`VOLT_RAIL_GET_VOLTAGE`).
   - **Why the second `VOLT_RAIL` `SET` is mandatory:** The first `VOLT_RAIL` constructs the rail object before `VOLT_LOAD`, while the second `VOLT_RAIL` after `VOLT_LOAD` triggers `voltRailDynamicUpdate` inside the PMU to evaluate initial `VFE` limits (`relLimit`, `vminLimit`) so `VOLT_SET_VOLTAGE` does not clamp to `0 µV`.
2. **Changing Voltage (`func 0x02` `VOLT_SET_VOLTAGE`):**
   - `pkt[9] = 1` (`clientID = PERF_CORE_VF_SEQ`), `pkt[10] = 1` (`numRails`), `pkt[11] = 0` (`railIdx`), `pkt[12] = uv` (`voltageuV`), `pkt[13] = uv` (`voltageMinNoiseUnawareuV`).

### 3.4 AVFS Clocks, VFE, & PMGR (`Units 0x13, 0x0d, 0x18`)
1. **AVFS Bring-up (`gp102_pmu_vfe_clk_init_locked`):**
   - `Unit 0x13, func 0x00`: `0x19` (`VFE_VAR`) → `0x1a` (`VFE_EQU`).
   - `Unit 0x0d, func 0x00`: `0x01` (`CLK_DOMAIN`) → `0x02` (`CLK_PROG`) → `0x05` (`CLK_VF_POINT`) → `0x03` (`CLK_ADC`) → `0x04` (`CLK_NAFLL`) → `0x06` (`CLK_FREQ_CTRL`).
   - `Unit 0x13, func 0x00`: `0x1c` (`PSTATE`) → `0x1b` (`VPSTATE`).
   - Hardware arming: `Unit 0x0d, func 0x0a` (`CLK_LOAD`, `feature = 2` ADC, `actionMask = 0x18`) → `Unit 0x13, func 0x02` (`PERF_LOAD`, `bLoad = 1` — evaluates `VFE` curves into `CLK_VF_POINT`s!) → `Unit 0x0d, func 0x0a` (`CLK_LOAD`, `feature = 1` NAFLL, `actionMask = 0x01` — programs all 6 hardware `VR` LUTs!).
2. **Frequency Injection (`Unit 0x0d, func 0x0b` `CLK_VF_CHANGE_INJECT`):**
   - `pkt[9] = 3` (`numDomains`), followed by 3 × 3-dword `(clkDomainMask, freq2xKHz, regimeId=0)` tuples:
     - `(0x1000, gpc_khz * 2, 0)` (`GPC2CLK`)
     - `(0x8000, sys_khz * 2, 0)` (`SYS2CLK`)
     - `(0x4000, xbar_khz * 2, 0)` (`XBAR2CLK`)
   - `pkt[46] = 1` (`numRails = 1`, `voltageuV = 0` = use current rail voltage).
   - **Important:** `CLK_VF_CHANGE_INJECT` programs the NAFLLs in hardware `VR`/LUT mode (`0x10200004 | (ndiv << 4)`) and **does not step the VRM rail itself** — always raise `NVVDD` via `VOLT_SET_VOLTAGE` *before* injecting higher clocks, and lower `NVVDD` *after* injecting lower clocks.
3. **PMGR Power & TDP Monitoring (`gp102_pmu_pmgr_init_locked`):**
   - **Prerequisite:** Send `Unit 0x13, func 0x0a` (`PERF_STATUS`) with non-zero initial frequencies (`pkt[9] = pstate_idx`, `pkt[10 + 3*i] = domain_khz`) *before* `PMGR_LOAD` so `PWR_POLICY` VF lookups never divide by or look up `0 kHz`.
   - `Unit 0x18, func 0x00`: `0x2a` (`I2C_DEVICE`) → `0x26` (`PWR_EQUATION`) → `0x27` (`PWR_DEVICE`) → `0x28` (`PWR_CHANNEL`) → `0x29` (`PWR_POLICY`) → `func 0x02` (`PMGR_LOAD`; unloaded via `func 0x03` `PMGR_UNLOAD`).

### 3.5 Sequencer & Low-Power Gating (`Units 0x02, 0x03, 0x06`)
- **`Unit 0x02` (`SEQ`, `gp102_mclk.c`, patch `0023`):** `func 0x00` (`SEQ_LOAD`/`RUN`) DMAs up to `448 × u32` (`0x700` B) of sequencer bytecode from SuperSurface `0x206f60` into PMU DMEM `0x9c00` and executes it atomically across `FB_STOP`.
- **`Unit 0x06` (`LPWR_LOADIN`) & `Unit 0x03` (`LPWR`, `gp102_lpwr.c`, patch `0038`):** Initializes PMU `GR_RPPG` SM SRAM retention gating via `Unit 0x06` (`0x00` `PRE_INIT`, `0x19` `RPPG_CTRL_INIT`, `0x13` `PG_CTRL_INIT`) and controls/inspects it at runtime via `Unit 0x03` (`0x04` `ALLOW`, `0x05` `DISALLOW`, `0x06` `THRESHOLD_UPD`, `0x07` `STATS_GET`, `0x08` `STATS_RESET`, `0x09` `SFM_UPDATE`). Controlled by `NvLpwrGrRppg` (default `1`) and `debugfs/lpwr`.
