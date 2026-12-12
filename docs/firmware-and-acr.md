# Firmware Architecture, Level-2 ACR Boot, & Clean Lifecycle

This document covers the Falcon microcode architecture on GP104, why hardware privilege masks require a Level-2 Light Secure (`LS`) PMU, how [`tools/extract-gp104-pmu.py`](../tools/extract-gp104-pmu.py) extracts and formats the versioned `*-580.bin` firmware trio, and every ACR/SEC2/PMU boot and unload requirement discovered during bring-up.

---

## 1. The Three PMU Programs on Pascal (`0x10a000`) `[Open/HW]`

On desktop GP104, `linux-firmware` distributes 2017-vintage `acr/`, `gr/`, `sec2/`, and `nvdec/` binaries under `/lib/firmware/nvidia/gp104/`, but **no `pmu/` directory**. Across power-on and driver init, three completely separate Falcon `fuc5` programs run on `NV_PPWR` (`0x10a000`):

| Program | Storage Location | Size | Role |
|---|---|---:|---|
| **`DEVINIT`** (`BIT 'p'` type `0x04`) | On-board VBIOS ROM | ~16 KiB | Post-reset PLL and memory initialization; executed by Nouveau's `gm200_devinit_post()`. |
| **`PRE_OS`** (`BIT 'p'` type `0x01`) | On-board VBIOS ROM | ~4.2 KiB | Minimal pre-driver thermal/fan safety stub running while at the BIOS/bootloader screen. Does **not** implement the runtime clock/voltage ABI. |
| **Runtime PMU RTOS** | Bundled inside `nvidia.ko` (`.rodata` `BINDATA`) | 297,216 B (`0x48900`) | Full paged/overlay FreeRTOS/SafeRTOS image (64 KiB physical IMEM / 64 KiB physical DMEM, 99 IMEM overlays + 23 DMEM overlays) implementing `VOLT`, `CLK`/`NAFLL`, `PERF`/`VFE`, `SEQ`, `THERM`/`FAN`, `PMGR`, `LPWR`, `I2C`, and `ACR`. |

> **Note on Tegra `gp10b/pmu`:** Upstream `linux-firmware` does ship `nvidia/gp10b/pmu/` for the Tegra X2 integrated Pascal GPU, which belongs to the same `BOARDOBJGRP` family. However, Tegra uses the PMU itself as the ACR bootstrap RTOS with a 76-byte signature and DMEM-head command queues, whereas desktop GP102–GP108 use **SEC2** (`0x087000`) as the ACR RTOS, 192-byte `lsf_signature_v1` AES-DM signatures, and VRAM-backed 16-slot rings.

---

## 2. Why Level-2 Light Secure (`LS`) Mode Is Mandatory `[Boundary/Verified]`

The GP104 runtime PMU binary *can* be booted directly by the host CPU in **Level-0 Non-Secure (`NS`)** mode (`SCTL = 0x00000000`) alongside stock 2017 `linux-firmware` `acr`/`sec2`: in Level-0 mode it boots to `CPUCTL = 0x60` (`SLEEPING`), accepts Queue-1 RPCs, and can even write the AVFS `NAFLL` and `ADC` registers (`0x1e0200..0x1e16a4`), which are Level-0 writable.

However, Pascal enforces hardware **`PRIV_LEVEL_MASK` (`PLM`)** checks on the physical voltage, fan, and power-telemetry blocks:

| Hardware Function | BAR0 / CSB Registers | `PRIV_LEVEL_MASK` | Level-0 Host / NS PMU Behavior |
|---|---|---|---|
| **`NVVDD` Core Voltage PWM** | `0x020340` / `0x020344` (`CSB 0x1340`/`0x1344`, `pwmSource = 4`) | `0xcf` (Level-2+ write) | Reads succeed; **writes are silently dropped**, leaving `NVVDD` stuck at VBIOS boot voltage (~712.5 mV) and causing shader traps above ~1455 MHz. |
| **Physical Fan PWM** | `0x10eb10` / `0x10eb14` (`pwmSource = 10`) | `0xcf` (Level-2+ write) | Writes from host or from `Unit 0x02` `SEQ` fault `[PRIVRING]`; only Level-2 PMU tasks (`Unit 0x12` `FAN`) can actuate the fan. (`0x10eb20`/`0x10eb24` remain host-readable.) |
| **Board Power Sensor (`INA3221`)** | `DCB_I2C_PMGR` Port 2 (`0x00d0xx`) | Level-2+ write | Host `nvkm_i2c` bit-bang/HW probes fail (`invalid sensor id`), hiding `power1_input` unless proxied through Level-2 PMU `Unit 0x01` (`I2C`) or `Unit 0x18` (`PMGR`). |

Therefore, full reclocking, fan control, and power telemetry strictly require ACR High-Secure (`HS`) microcode to verify the PMU's signature in sealed **Write-Protected Region 1 (`WPR1`)** and bootstrap the PMU in **Level-2 LS mode** (`NV_PFALCON_SCTL = 0x00007021`).

---

## 3. Extracting & Versioning the R580 Firmware Trio (`*-580.bin`) `[Boundary/Verified]`

### 3.1 Container Format Inside `nv-kernel.o_binary`

Inside the official `NVIDIA-Linux-x86_64-580.*.run` archive, `kernel/nvidia/nv-kernel.o_binary` stores embedded firmware blobs in `.rodata` indexed by an array of 24-byte `BINDATA_STORAGE_PVT` descriptors (relocated via `.rela.rodata`; struct layout published in `NVIDIA/open-gpu-kernel-modules` `src/nvidia/src/kernel/core/bin_data_pvt.h`):

```text
+0x00  u32  flags        # 0x0b = raw deflate (zlib wbits = -15), 0x02 = uncompressed
+0x04  u32  reserved
+0x08  u32  uncomp_sz    # Decompressed payload size in bytes
+0x0c  u32  comp_sz      # Stored size in .rodata
+0x10  u64  pData        # Relocated pointer into .rodata
```

[`tools/extract-gp104-pmu.py`](../tools/extract-gp104-pmu.py) locates and unpacks the matched GP104 R580 firmware trio without loading `nvidia.ko`:

1. **`pmu/{desc,image,sig}-580.bin`:**
   - `desc-580.bin` (940 B): `nvfw_ls_desc_v2` with `desc_size = 0x290`, `image_size = 0x48900`, `os_ver = 0x02498436` (`+0x0c`), bootloader at IMEM `0x5e00`, `app_start = 0x100`, `app_size = 0x49400`, resident code `0x3880`, resident data `0x31200 + 0x2a10`, and **99 IMEM overlay pairs** (`nvfw_ls_desc_v2` is required because of its extra `u32 secure_bootloader` field at `+0x50`, which shifts `bootloader_*` and `app_*` by `+4` bytes relative to `nvfw_ls_desc_v1`).
   - `image-580.bin` (297,216 B): `[0x00000..0x00100]` LS bootloader (`ENTRY = 0x5e00`), `[0x00100..0x31300]` Falcon `fuc5` code (`va = file_off - 0x100`), `[0x31300..0x48900]` resident + overlay DMEM (`dmem_off = file_off - 0x31300`).
   - `sig-580.bin` (192 B): `lsf_signature_v1` (`falcon_id = 0` PMU, `version = 2`, GP104 PMU KDF `b6c231e903b277d70e32a0698f4e8062` at `+0xb0`).
2. **`sec2/{desc,image,sig}-580.bin`:**
   - `desc-580.bin` (656 B): `nvfw_ls_desc_v1` (`bl_imem = 0xfd00`, 46 IMEM / 14 DMEM overlays), `image-580.bin` (194,560 B), `sig-580.bin` (192 B, `falcon_id = 7` SEC2, `version = 2`, GP104 SEC2 KDF `b1c231e903b277d70e32a0698f4e8062` at `+0xb0`).
3. **`acr/{bl,ucode_load}-580.bin`:**
   - Wrapped in standard Nouveau `nvfw_bin_hdr` (`0x10de` magic, 256-byte outer header + 256-byte `bl_desc` / `nvfw_hs_header` + payload; `dmem_size` in `hdr36 + 12` set to `len(ucode) - dmem_off` so `gm200_acr_hsfw_ctor` copies the full HS DMEM signature patch region).

### 3.2 Why Versioned `*-580.bin` Names Are Critical for System Safety

During bring-up, A/B testing across firmware vintages revealed strict cross-falcon compatibility constraints:

| Combination | Failure Mode | Root Cause |
|---|---|---|
| Stock 2017 `acr` + R580 `sec2` | HS timeout (`mbox 0x1`, `-ETIMEDOUT`) | 2017 ACR HS loader predates R580 SEC2 v2 layout. |
| Stock 2017 `sec2` (`sig-1.bin`) + R580 `pmu` | ACR fails with `mbox 0x17` (`ACR_ERROR_LS_SIG_DEPMAP_CHECK_FAIL`) | 2017 `sec2/sig-1.bin` encodes a dependency map requiring `PMU bin_version >= 4`, whereas R580's GP104 PMU has `bin_version = 2`. R580's `sec2/sig-580.bin` requires `>= 2` across `PMU`/`FECS`/`GPCCS`/`SEC2` (which stock 2017 `fecs`/`gpccs` also satisfy!). |
| R580 `acr`/`sec2` shadowing unversioned `/lib/firmware/updates/` on an **unpatched** kernel | SEC2 hangs (`-110`), surviving `rmmod` and soft reboot until **cold power cycle** | Unpatched Nouveau lacks WPR trailing zero-padding, R580 SEC2 `flcn_bl_dmem_desc_v2` / `v2` unit IDs, and `unload_plm` teardown handling. |

To make dual-booting or rolling back to an unpatched distro kernel completely safe:
- All 8 extracted files live side-by-side in `/lib/firmware/nvidia/gp104/{acr,sec2,pmu}/*-580.bin`.
- `gp102_pmu_r580_ready()` (`pmu/gp102.c`, patches `0012`/`0013`) verifies that **all 8** `*-580.bin` files exist *and* that `pmu/desc-580.bin` reports `os_ver == 0x02498436` before ACR, SEC2, or PMU selects version `580`. If any file is missing, all three subsystems cleanly fall back to stock `ver = 0/1` `linux-firmware`.

---

## 4. Five Level-2 ACR / SEC2 / PMU Boot Discoveries `[Boundary/Verified]`

### 4.1 WPR Image Trailing Zero-Padding (`mbox 0xb` Fix)
In R580's overlay-heavy LS images, `lsfw->ucode_size + lsfw->data_size` in the descriptor exceeds `lsfw->img.size` on disk:
- **PMU:** `img.size = 0x48900`, `ucode_size + data_size = 0x31300 + 0x18200 = 0x49500` (`+0xc00` zero bytes).
- **SEC2:** `img.size = 0x2f800`, `ucode_size + data_size = 0x36100` (`+0x6900` zero bytes).

ACR's High-Secure AES-DM signature check hashes the full `ucode_size + data_size` span in WPR. Stock `gp102_acr_wpr_layout()` advanced the WPR cursor by `wpr += lsfw->img.size`, placing the next structure (`bld`) inside the hashed region and causing `mbox 0xb` (`ACR_ERROR_LS_SIG_VERIF_FAIL`). Advancing by `max(lsfw->img.size, lsfw->ucode_size + lsfw->data_size)` leaves the trailing bytes zeroed in WPR so all 4 falcon signatures pass (`mbox 0x0`).

### 4.2 SEC2 Bootloader Descriptor (`flcn_bl_dmem_desc_v2` vs. Legacy `loader_config_v1`)
In `nvkm/engine/sec2/gp102.c`, `gp102_sec2_fwif[]` maps R580 (`ver = 580`) to `gp102_sec2_acr_1`, which populates `struct flcn_bl_dmem_desc_v2` via `gp102_sec2_acr_bld_write_1()` (matching the `nvfw_ls_desc_v1` R580 SEC2 bootloader). On the legacy `ver = 0` (`gp102_sec2_acr_0`) fallback path, `gp102_sec2_acr_bld_write()` also clamps `loader_config_v1.code_size_total` to `min(app_size, img.size - app_start_offset)` so packed overlay images never over-DMA past `img.size`.

### 4.3 Direct ACR Bootstrap & Non-WPR `dmaIdx = 2` Boot Args (`0xffd0`)
In `gp102_acr_wpr_build()`, `.lazy_bootstrap` is cleared for `NVKM_ACR_LSF_PMU` (`gp102_pmu_acr` sets `.flags = 0x4`, while `gp102_pmu_acr_bld_write()` sets `.argc = 1, .argv = 0xffd0` in `flcn_bl_dmem_desc_v2`) so ACR HS loads and locks the PMU into Level-2 LS (`SCTL = 0x00007021`, `BOOTVEC = 0x5e00`).

After SEC2 RTOS posts its `initmsg`, `gp102_pmu_boot_late()` allocates the 2.5 MiB (`0x280000`) host ring/SuperSurface in `NVKM_MEM_TARGET_INST`, programs `FBIF_TRANSCFG(0..4) = {4, 0, 4, 5, 6}`, writes the 12-dword `nv_pmu_args` at DMEM `0xffd0`, and starts the PMU:

| `args[i]` (`0xffd0 + 4*i`) | Value | Meaning & Why It Matters |
|---|---:|---|
| `args[0]` | `0x202fbf00` (then `0x002fbf00` post-init) | `540,000,000` Hz `PWRCLK` tick frequency so the RTOS configures `GPTMR` / task delays accurately. |
| `args[7..8]` | `lower_32_bits(ring)`, `upper_32_bits(ring)` | 64-bit physical/instance base of the Queue-1 + SuperSurface allocation. |
| **`args[9]`** | **`0x40000000`** (`dmaIdx = 2`) | **Critical:** In LS mode, ACR sets `NV_PPWR_FBIF_REGIONCFG` (`0x10ae6c`) = `0x1`, marking `dmaIdx = 0` as sealed `WPR1`. The PMU's non-WPR DMA guard (`dmaIsSuspended`) rejects `dmaIdx = 0` with `flcnStatus = 0x23`. Using `dmaIdx = 2` (`TRANSCFG(2) = 4`, `REGIONCFG(2) = 0`) routes SuperSurface and `LOGGER` (`ring + 0x260000`) DMAs cleanly outside WPR1. |
| `args[10]` | `0x00000004` | Surface size/alignment descriptor flags. |

### 4.4 PMU-Delegated `FECS`/`GPCCS` Bootstrap & The P0 GPC Clamp
Unlike stock 2017 `sec2/image-1.bin`, R580's `sec2/image-580.bin` uses `v2` unit numbering (`NV_SEC2_UNIT_V2_UNLOAD = 0x05`) and **removes the ACR task from SEC2**. Instead, falcon bootstrapping lives on the **R580 PMU** under **`Unit 0x0a` (`RM_PMU_UNIT_ACR`)**:
1. `gp102_pmu_boot_late()` sends `Unit 0x0a, func 0x00` (`ACR_INIT_WPR_REGION`, `wprRegionId = 1, wprOffset = 0`).
2. `gp102_sec2_acr_bootstrap_falcon()` delegates `FECS` (`falcon_id = 2`) and `GPCCS` (`falcon_id = 3`) resets to `gp102_pmu_acr_bootstrap()`, which sends `Unit 0x0a, func 0x02` (`ACR_BOOTSTRAP_FALCON`, `bReset = 1`).

> **Hardware hazard solved (`gp102_pmu_acr_bootstrap`):** Nouveau lazily tears down and re-bootstraps `GR` (`FECS`/`GPCCS`) whenever the active graphics/compute channel count drops to 0 and a new client starts. Resetting `FECS`/`GPCCS` while `GPC0..3` NAFLLs are boosted to P0 (`1733 MHz`) faults the PMU (`0x8402f25a`), and `LPWR` `GR_RPPG` must also stay awake across `GR` bootstrap. Temporarily holding `GR_RPPG` disallowed and clamping active NAFLLs (`+0x58 = 0x3020030d`, `607.5 MHz`) across `ACR_BOOTSTRAP_FALCON`, then restoring `+0x58` and re-allowing `GR_RPPG` immediately afterward, makes 0-channel → P0 transitions completely transparent.

### 4.5 Clean Teardown (`rmmod` / Unbind / Suspend) Without Power-Cycling
At Level-2 boot, both the R580 PMU and R580 SEC2 lock their own `FALCON_RESET_PRIV_LEVEL_MASK` (`+0x3c4 = 0x67`, clearing bit 4) so Level-0 host writes to `FALCON_ENGINE` (`+0x3c0`) are ignored. Without an orderly detach, `acr/ucode_unload.bin` fails with `mbox 0xcafebeef` and leaves WPR1 permanently sealed until AC power is cycled.

Two symmetric steps in patches `0012` and `0013` (extended for `THERM` timer / `LPWR` in `0031`/`0038`) make hot `rmmod nouveau && modprobe nouveau` work cleanly in ~0.5 s directly from Full P0:
1. **PMU (`gp102_pmu_fini`):** Disallows `LPWR` `GR_RPPG` (`gp102_pmu_lpwr_fini_locked()`) → steps NAFLLs to `607.5 MHz` → steps GDDR5X `5005 → 810 → 405 MHz` → restores boot `NVVDD` → stops the optional `THERM` timer if enabled → unloads `PMGR`, `PERF`, `FAN`, and `THERM` → sends **`Unit 0x0f` (`CMDMGMT`) `func 0x01` (`DETACH`)**, which sets `0x10a3c4` bit 4 (`0x67 → 0x77`) in ~11 µs so `gm200_flcn_disable()` can reset `NV_PPWR`.
2. **SEC2 (`nvkm_sec2_fini` with `unload_plm = true`):** R580 SEC2's `UNLOAD` handler (`unit 0x05`) unlocks SEC2 `0x3c4` bit 4 and executes `sleep` (`CPUCTL` bit 5 = `0x20`) rather than `exit` (`CPUCTL` bit 4 = `0x10`). Polling `(0x3c4 & 0x10) && (0x100 & 0x20)` eliminates a 2-second timeout `WARN_ON` before `acr/ucode_unload.bin` unseals WPR1.
