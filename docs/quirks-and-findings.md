# Runtime Quirks, Traps, & Hardware Findings

This document collects the non-obvious runtime behaviors, firmware edge cases, and hardware measurements discovered during GP104 bring-up. None of these are obvious from register headers alone, and several would take days to rediscover from scratch.

---

## 1. Fan Cycling Near 48 °C, R580 Parity, & `NvFanZeroRpmC` `[Boundary/Verified]`

On Gigabyte GTX 1080 (`1458:3702`), the VBIOS `FAN_POLICY` v1.0 table sets `bFanStopEnable = 0` (`+0x44 = 0`) and anchors its RPM curve at `840 RPM @ 49 °C` with an `840 RPM/°C` slope below `49 °C`:
- Because sensor 0 retains **1/32 °C** fractional resolution (also exposed via `gp100_temp_get_mc()` in `hwmon` `temp1_input`, patch `0036`), the policy requests `~0 / 168 / 420 / 840 RPM` at filtered `48.0 / 48.2 / 48.5 / 49.0 °C`.
- The type-2 RPM-feedback cooler integrates PWM duty every `200 ms`:
  ```text
  Δduty ≈ (target_rpm - measured_rpm) / 3800 * (2949 / 65536)
  ```
- While the fan is stopped (`measured_rpm = 0`), even a tiny positive target (e.g. `240 RPM` at `~48.3 °C`) integrates duty upward until the PCB's **~31% PWM breakaway** triggers a hardware kick-start burst (**1224–1440 RPM**). The feedback loop then slams duty down past the PCB's **~26–27% cutoff**, stalling the fan and repeating every `~4–7 s`.
- **Confirmed identical on NVIDIA R580:** Matched `580.178.04` cooldown traces reproduced the exact same `30–31% → 1333–1420 RPM → 23.5–24.9%` cycling mechanism on this board. R580 only stops cycling sooner on a live desktop because its passive idle settles `~1–2 °C` cooler (`45.2–47.4 °C`, just below the `48.0 °C` curve onset).
- **Opt-in PMU-native workaround (`NvFanZeroRpmC=40..60`, patch `0039`):** Default `0` preserves stock VBIOS behavior. Setting `NvFanZeroRpmC=N` (or writing `40..60` to `debugfs/fan_zero_rpm`, persisted across S3 resume) enables the PMU's native `FAN_STOP` hysteresis in `FAN_POLICY` (`rec[17] = 0x00000101`, stop threshold `rec[18] = (N - 5) << 8`, start threshold `rec[19] = N << 8`, `rec[20..23] = 0`, `rec[24] = 0xff` temp-only), keeping the fan silent at 0 RPM below `N °C` while leaving the VBIOS curve above `N °C` untouched.

---

## 2. `THERM_POLICY` `DTC_VF` Halts the PMU Without `PERF` Group `0x21e8` `[Boundary/Verified]`

Enabling `Unit 0x14` (`THERM`) `func 0x02` (`THERM_POLICY_TIMER`) caused the PMU to silently stop responding on cooldown. Disassembling the extracted R580 PMU's `DTC_VF` handler (`0x8b58..0x8ba4`) showed why:
- When releasing thermal throttling below `83 °C`, `DTC_VF` dereferences `DMEM[0x2180 + 0xa8]` / `BOARDOBJGRP` `0x21e8` (a `PERF` limit group not yet populated by Nouveau).
- Finding it unpopulated, the firmware executes Falcon `exit` (`f8 02`), halting the PMU CPU.
- `THERM_POLICY` timer startup is therefore kept **off by default** behind `NvThermPolicyTimer=0` (patch `0031`). Autonomous `FAN_POLICY` (`Unit 0x12`) and `PMGR` TDP throttling (`Unit 0x18`) do not require `THERM` `func 0x02`.

---

## 3. `iccsense` INA3221 `rail 1` ~2 W Double-Counting `[Open/HW]` `[Boundary/Verified]`

Stock `nvkm_iccsense_oneinit()` summed every enabled INA3221 shunt channel unconditionally. On GTX 1080 (`1458:3702`), `rail 1` monitors downstream `NVVDD` alongside the 12 V board input rails, inflating `power1_input` by **~2 W** at idle (and more under load).

Patch `0033` (`nvkm_iccsense_total_gpu_rails()` in `nvkm/subdev/iccsense/base.c`) fixes this dynamically without hardcoding board IDs:
- Parses VBIOS `BIT 'P' + 0x3c` (`PWR_CHANNEL` v2.0) and `+0x2c` (`PWR_POLICY` v0x30 `tgp_idx`, falling back to channel type `0xf5`).
- Transitively walks positive-weight `PWR_CHRELATIONSHIP` entries (`pass = 0..3`) to build a `(dev, prov)` bitmask so `iccsense` only sums physical rails that actually contribute to `TOTAL_GPU`.

---

## 4. P8 Idle Power Breakdown (`1458:3702`) `[Boundary/Verified]`

Measured at P8 (`139.2 MHz` GPC, `405 MHz` MCLK, `625 mV` NVVDD) on Gigabyte GTX 1080 (`10de:1b80`, `1458:3702`):

| Stage | P8 Idle Power | Delta / Cause |
|---|---:|---|
| Baseline R580 PMU bring-up (all INA rails summed) | `~19.2 W` | Includes ~2 W INA3221 `rail 1` double-count |
| + `iccsense` `TOTAL_GPU` rail filter (`0033`) | `~17.1 W` | `−2.1 W` (measurement fix) |
| + Pascal ELCG + GP102 `FBPA_CG` (`0034`) | **`15.2–16.2 W`** | `−1.6 to −1.9 W` (real silicon savings; live desktop settles `45–47 °C` / 0 RPM) |
| NVIDIA R580 `580.178.04` reference | `~11.1 W` | `~4 W` remaining gap (likely `MSCG`, PCIe `ASPM`/Gen1, or deeper `GCx` states) |

*(Static BLCG/SLCG (`0037`) and PMU `LPWR GR_RPPG` (`0038`) are wired on top of this baseline; see [`dvfs-and-power.md`](dvfs-and-power.md) §4.)*

---

## 5. Live Desktop DVFS Bounces & Repaint Classification `[Boundary/Verified]`

Early `auto` DVFS runs on a live KDE Plasma Wayland desktop showed `GPCCLK` bouncing from `139.2 MHz` to `607.5 MHz` at `2–9%` `gpu_busy` due to periodic 1–60 Hz compositor repaints tripping naive busy-edge fast-attack triggers.

Three changes eliminated those bounces completely (verified `30/30` desktop idle samples locked at `139.2 / 405 MHz, 625 mV`):
1. Widening the fast-attack `hrtimer` window from `4 ms` to **`8 ms`** (`GP102_DVFS_ATTACK_NS`).
2. **Clock-normalized per-channel burst classification** (`work_us = burst_us * avg_gpc_khz / 1e6`, patch `0035`) so light compositor channels (`ema < 1500`) skip fast-attack entirely instead of looking "longer" just because the GPU was at `139 MHz`.
3. **Recurring-repaint deferral** at the P8 floor (`0030`) and soft `dvfs_cool_ticks -= 2` backoff on mild blips so 1 Hz desktop repaints never stall `P5 → P8` cooldown.

---

## 6. Live Wayland Single Black Frame → VBlank MCLK Sync `[Boundary/Verified]`

Under headless or idle-head tests, `POLL_CONTINUE` (`0x15`) after the GDDR5X link-training trigger looked flicker-free. Under a **live KDE Plasma Wayland (`kwin_wayland`) desktop** running `glmark2-wayland`, however, unsynchronized `FB_STOP(1)` firing mid-scanout produced occasional **single black frames** on both upward and downward MCLK switches.

Patch `0023` resolved this on single-head DisplayPort without Pascal `IMP`/`OK_TO_SWITCH` watermarks:
1. Moved the `200 µs` `FBVDDQ` GPIO ramp *before* `FB_STOP(1)`, cutting P0 blackout from **`~480 µs` → `~280 µs`**.
2. Added host coarse scanline pre-sleep (`~1 ms` before `vblanks`).
3. Added PMU `SEQ_OP_POLL` (`0x15`) on `NV_PDISP_RG_STATUS(h)` (`0x61630c + h * 0x800`, bit 21 `VBLNK: 0 → 1`) leading edge right before `FB_STOP(1)`.
4. Verified on `2560×1440@59.95Hz` (`vblanke = 38`): `102` back-to-back `P8 ↔ P5 ↔ P0` transitions in `1,894 ms` (`18.6 ms`/switch), **`rg_underflows = 0`** (`0x616308` bit 4), completing with `10–25` scanlines (`113–281 µs`) of vblank margin.
5. For `>= 2` active heads, `auto` DVFS pins `MCLK` at `P0` (`5005 MHz`) while scaling `GPCCLK` + `NVVDD` independently.

---

## 7. Module Reload, `snd_hda_intel`, & Driver-Switching Hazards `[Boundary/Verified]`

- **Clean `rmmod nouveau` order:** Unloading Nouveau while a display manager, `vtcon` fbcon, or the GPU's HDMI audio companion (`snd_hda_intel` audio-component refcount) holds the device will fail or hang. Stop the display manager, unbind `vtcon` consoles, and unbind the GPU's PCI function before `rmmod nouveau`.
- **SEC2 / ACR wedge requires cold power cycle:** If an unpatched kernel loads R580 `acr`/`sec2`, or if teardown fails before `CMDMGMT DETACH` + `SEC2 UNLOAD` unlocks `RESET_PLM`, WPR1 stays sealed across soft reboot until AC power is cycled.
- **Never retry unbind/reload on a faulted kernel (`TAINT_DIE`):** Always reboot after an oops or list corruption.
- **Never hot-load `nvidia-drm modeset=1` after unloading Nouveau (or vice versa):** Always reboot when switching between `nouveau.ko` and `nvidia.ko`.

---

## 8. Pre-Turing `VM_BIND` Suspend/Resume: Tiled-BO Layout & VRAM Restore (`0040`–`0041`) `[Boundary/Verified]`

Testing system S3 suspend/resume on GP104 with Mesa NVK / Zink exposed two firmware-independent pre-Turing (`Fermi`–`Volta`) Nouveau bugs that together corrupted live textures after wake and left evicted buffers stranded in system memory:

1. **Tiled-BO layout corruption across `VRAM ↔ TT` eviction (fixed in `0040`):**
   - Under `VM_BIND`, buffer objects have `bo->kind == 0` while their GPUVA PTEs carry tiled kinds (such as `0xfe` `GENERIC_16BX2` or `0x11`). On pre-Turing copy engines (`nve0_bo_move_copy`), the MMU/L2 uses different swizzle layouts for tiled kinds in VRAM vs. host/GART apertures. Stock Linux 6.12 mapped temporary copy VMAs with `bo->kind == 0`, producing 32-byte half-GOB swaps (**49.9% bad pixels** when sampled from GART after S3 eviction).
   - Patch `0040` examines active GPUVA mappings on `VRAM ↔ TT` moves and maps temporary copy VMAs with the resolved VA kind on **both** VRAM and TT sides so the MMU/L2 converts layouts cleanly. Uniform full-BO mappings require zero extra copies; mixed or partial sub-allocated slabs copy linearly first and then recopy deduplicated tiled ranges (rejecting conflicting overlapping kinds with `-EINVAL`). Fences are pre-allocated before queuing DMA, wait and `nouveau_uvmm_bo_map_all()` remap errors are checked/propagated, temporary VMAs are retained if DMA completion is unconfirmed, and incompatible CPU `memcpy` fallback is blocked whenever layout conversion or in-flight DMA is involved.
2. **Dual-domain BOs stranded in GART after wake (fixed in `0041`):**
   - During system suspend, `ttm_resource_manager_evict_all()` evicts VRAM BOs to GART (`TTM_PL_TT`). On resume, UVMM validation calls `nouveau_bo_placement_set(nvbo, nvbo->valid_domains, 0)`, which TTM treats as already satisfied by GART for dual-domain (`VRAM | GART`) BOs, leaving them in GART indefinitely.
   - Patch `0041` checks and unwinds on `ttm_resource_manager_evict_all()` failure, marks eligible dual-domain BOs moved `VRAM → TT` during system-sleep eviction (skipping runtime PM, ordinary pressure, pinned, imported, and single-domain BOs), and tracks per-cycle resume completion in a 64-cycle `valid_gen_mask` so arbitrary consecutive aborts expire while back-to-back successful sleeps preserve eligible marks. On first post-resume UVMM validation (`EXEC` or `VM_BIND`), `nouveau_bo_validate_for_uvmm()` requests VRAM once with GART fallback and consumes the mark on any completed attempt. Enabled by default; pass `nouveau.resume_vram_restore=0` to disable placement restoration while keeping `0040`'s tiled layout conversion active.
3. **Lab GTX 1080 verification (`6.12.121+deb13-amd64`, Mesa `26.1.6` Zink/NVK, `1024×1024` texture test):**
   - Verified **0 / 1,048,576 bad pixels** across control, single `deep` S3, and back-to-back `deep` + `s2idle` cycles (vs. 49.9% bad pixels unpatched on GART sampling), **100% VRAM residency recovery** (`84,680 KiB` restored on first redraw in ~33 ms), and settled post-resume P8 idle at `14.6–14.8 W` with zero GPU faults, remap errors, or display underflows.
