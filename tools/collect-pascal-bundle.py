#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Unified Pascal hardware baseline, VBIOS, and live SEQ/MCLK bundle collector.

Designed to be run under `nvidia.ko` (or `nouveau`) to gather everything needed
to extend Pascal reclocking beyond 10 Gbps GDDR5X GTX 1080 (e.g. GTX 1070 /
1070 Ti, 11 Gbps GTX 1080, GTX 1080 Ti / Titan Xp, GTX 1060, GTX 1050) in one
command and one `.tar.gz` file.

Default mode on `nvidia.ko`:
  1. Waits briefly for idle P8, reads VBIOS ROM + idle BAR0 snapshot.
  2. Builds `tools/pmu-sampler` if missing/stale (as the invoking non-root user
     when run via sudo), launches `pmu-sampler --dump-seq`, and logs live
     indented pstate/clock transitions.
  3. Drives zero-dependency CUDA (`libcuda.so.1` -> P2) and headless EGL/GLES2
     (`libEGL.so.1` + `libGLESv2.so.2` -> P0) bursts targeted to the exact
     `--bdf` PCI device in short-lived child processes, snapping the P0 BAR0
     state during load and waiting through cooldown (`P0 -> P5 -> P8`).
  4. Packages `vbios.rom`, `bar0-idle.json`, `bar0-load.json`, redacted
     `nvidia-smi-q.txt`, `seq-trace.txt`, and `summary.txt` into one tarball,
     recording the explicit outcome of every phase.

Lightweight / idle-only modes:
  --no-seq     Skip `pmu-sampler` SEQ trace (VBIOS + idle/P0 BAR0 only, ~4 s)
  --no-drive   Idle-only snapshot (no load driving, no `pmu-sampler`; VBIOS
               prefers read-only BAR0 PROM and only toggles sysfs `rom` enable
               as a fallback if PROM is unavailable)

Usage:
  sudo python3 tools/collect-pascal-bundle.py
  sudo python3 tools/collect-pascal-bundle.py --bdf 0000:01:00.0
  sudo python3 tools/collect-pascal-bundle.py --no-drive
"""
from __future__ import annotations

import argparse
import ctypes
import datetime
import glob
import hashlib
import json
import mmap
import os
import platform
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
from pathlib import Path

PASCAL_CHIPS = {
    0x130: "GP100",
    0x132: "GP102",
    0x134: "GP104",
    0x136: "GP106",
    0x137: "GP107",
    0x138: "GP108",
}

# Read-only BAR0 registers relevant to Pascal clocks, AVFS, voltage, fan, and FBPA.
STATIC_REGS: dict[str, int] = {
    "PMC_BOOT_0": 0x000000,
    "PTOP_SCAL_NUM_GPCS": 0x022430,
    "PTOP_SCAL_NUM_FBPS": 0x022438,
    "PTOP_SCAL_NUM_FBPAS": 0x02243C,
    "FUSE_STATUS_OPT_GPC": 0x021C1C,
    "FUSE_STATUS_OPT_FBIO": 0x021C14,
    "PEXTDEV_BOOT_0": 0x101000,
    "THERM_VID0_PWM": 0x020340,
    "THERM_VID1_PWM": 0x020344,
    "THERM_TEMP": 0x020460,
    "THERM_FAN_PWM_PERIOD": 0x10EB20,
    "THERM_FAN_PWM_DUTY": 0x10EB24,
    "PMGR_GPIO_OUTPUT_CNTL_0": 0x00D610,
    "PMGR_GPIO_OUTPUT_CNTL_10": 0x00D638,
    "FBHUB_0x100778": 0x100778,
    "LTCG_0x17E298": 0x17E298,
    "PDISP_IHUB_CURS_POOL_CONFIG": 0x62C000,
    # MPLL / MCLK mux (note: DRAMPLL has no +0x10 SSD0 register on Pascal)
    "DRAMPLL_CFG": 0x132000,
    "DRAMPLL_COEF": 0x132004,
    "DRAMPLL_CFG2": 0x132008,
    "DRAMPLL_SSD1": 0x132014,
    "REFMPLL_CFG": 0x132020,
    "REFMPLL_COEF": 0x132024,
    "REFMPLL_CFG2": 0x132028,
    "REFMPLL_CFG3": 0x13202C,
    "REFMPLL_SSD0": 0x132030,
    "REFMPLL_SSD1": 0x132034,
    "MCLK_DIV": 0x137320,
    "MCLK_PLL_LOCK": 0x137390,
    "MCLK_SWITCH_EC": 0x1373EC,
    "MCLK_SWITCH_F0": 0x1373F0,
    "MCLK_SWITCH_F4": 0x1373F4,
    # Broadcast FBPA registers (Pascal 0x9a0xxx)
    "FBPA_0x9A0000": 0x9A0000,
    "FBPA_0x9A0090": 0x9A0090,
    "FBPA_0x9A0160": 0x9A0160,
    "FBPA_0x9A0200": 0x9A0200,
    "FBPA_0x9A0210": 0x9A0210,
    "FBPA_0x9A0248": 0x9A0248,
    "FBPA_0x9A024C": 0x9A024C,
    "FBPA_0x9A0280": 0x9A0280,
    "FBPA_0x9A0288": 0x9A0288,
    "FBPA_0x9A0300_MR0": 0x9A0300,
    "FBPA_0x9A0330_MR1": 0x9A0330,
    "FBPA_0x9A0338_MR3": 0x9A0338,
    "FBPA_0x9A0340_MR5": 0x9A0340,
    "FBPA_0x9A0348_MR7": 0x9A0348,
    "FBPA_0x9A0354_MR8": 0x9A0354,
    "FBPA_0x9A0390": 0x9A0390,
    "FBPA_0x9A0394": 0x9A0394,
    "FBPA_0x9A0508": 0x9A0508,
    "FBPA_0x9A0584": 0x9A0584,
    "FBPA_0x9A0590": 0x9A0590,
    "FBPA_0x9A0610": 0x9A0610,
    "FBPA_0x9A0614": 0x9A0614,
    "FBPA_0x9A065C": 0x9A065C,
    "FBPA_0x9A0670": 0x9A0670,
    "FBPA_0x9A067C": 0x9A067C,
    "FBPA_0x9A0684": 0x9A0684,
    "FBPA_0x9A0688": 0x9A0688,
    "FBPA_0x9A0694": 0x9A0694,
    "FBPA_0x9A0698": 0x9A0698,
    "FBPA_0x9A069C": 0x9A069C,
    "FBPA_0x9A06A0": 0x9A06A0,
    "FBPA_0x9A06A4": 0x9A06A4,
    "FBPA_0x9A06A8": 0x9A06A8,
    "FBPA_0x9A06AC": 0x9A06AC,
    "FBPA_0x9A0708": 0x9A0708,
    "FBPA_0x9A070C": 0x9A070C,
    "FBPA_0x9A0800": 0x9A0800,
    "FBPA_0x9A0808": 0x9A0808,
    "FBPA_0x9A0824": 0x9A0824,
    "FBPA_0x9A082C": 0x9A082C,
    "FBPA_0x9A0830": 0x9A0830,
    "FBPA_0x9A08D0": 0x9A08D0,
    "FBPA_0x9A08E0": 0x9A08E0,
    "FBPA_0x9A0910": 0x9A0910,
    "FBPA_0x9A0914": 0x9A0914,
    "FBPA_0x9A0960": 0x9A0960,
    "FBPA_0x9A0964": 0x9A0964,
    "FBPA_0x9A0978": 0x9A0978,
    "FBPA_0x9A0B04": 0x9A0B04,
    "FBPA_0x9A0B08": 0x9A0B08,
    "FBPA_0x9A0B14": 0x9A0B14,
    "FBPA_0x9A0B18": 0x9A0B18,
    "FBPA_0x9A0D34": 0x9A0D34,
    "FBPA_0x9A0D40": 0x9A0D40,
    "FBPA_0x9A1F30": 0x9A1F30,
    "FBPA_0x9A1F34": 0x9A1F34,
    "FBPA_0x9A1F38": 0x9A1F38,
}

# Extended FBPA timing range 0x9a0290..0x9a02f0
for _off in range(0x9A0290, 0x9A02F4, 4):
    STATIC_REGS[f"FBPA_{_off:#08x}".upper()] = _off

# Banked FBPA deskew/delay registers 0x9a0d70..0x9a0dac (active bank under 0x9a08e0)
for _off in range(0x9A0D70, 0x9A0DB0, 4):
    STATIC_REGS[f"FBPA_{_off:#08x}".upper()] = _off


# ---------------------------------------------------------------------------
# Zero-dependency CUDA (P2) & headless EGL/GLES2 (P0) load drivers (BDF-targeted)
# ---------------------------------------------------------------------------

def run_cuda_burst(duration_s: float, bdf: str) -> tuple[bool, str]:
    try:
        cuda = ctypes.CDLL("libcuda.so.1")
    except OSError as e:
        return False, f"libcuda.so.1 unavailable ({e})"

    if cuda.cuInit(0) != 0:
        return False, "cuInit(0) failed"

    cuda.cuDeviceGetByPCIBusId.argtypes = [ctypes.POINTER(ctypes.c_int), ctypes.c_char_p]
    cuda.cuDeviceGetByPCIBusId.restype = ctypes.c_int
    dev = ctypes.c_int(0)
    rc = cuda.cuDeviceGetByPCIBusId(ctypes.byref(dev), bdf.encode("ascii"))
    if rc != 0:
        return False, f"cuDeviceGetByPCIBusId({bdf}) failed (rc={rc})"

    ctx = ctypes.c_void_p()
    if cuda.cuCtxCreate_v2(ctypes.byref(ctx), 0, dev) != 0:
        return False, "cuCtxCreate_v2 failed"

    nbytes = 64 * 1024 * 1024
    p1 = ctypes.c_uint64(0)
    p2 = ctypes.c_uint64(0)
    rc1 = cuda.cuMemAlloc_v2(ctypes.byref(p1), ctypes.c_size_t(nbytes))
    rc2 = cuda.cuMemAlloc_v2(ctypes.byref(p2), ctypes.c_size_t(nbytes))
    if rc1 != 0 or rc2 != 0:
        cuda.cuCtxDestroy_v2(ctx)
        return False, "cuMemAlloc_v2 failed"

    cuda.cuMemsetD32_v2(p1, ctypes.c_uint32(0x12345678), ctypes.c_size_t(nbytes // 4))
    t0 = time.monotonic()
    iters = 0
    while time.monotonic() - t0 < duration_s:
        cuda.cuMemcpyDtoD_v2(p2, p1, ctypes.c_size_t(nbytes))
        cuda.cuCtxSynchronize()
        iters += 1

    cuda.cuMemFree_v2(p1)
    cuda.cuMemFree_v2(p2)
    cuda.cuCtxDestroy_v2(ctx)
    return True, f"dev={dev.value} ({iters} x 64 MiB copies)"


def _drm_node_to_bdf(drm_path: str) -> str:
    base = Path(drm_path).name
    sys_dev = Path("/sys/class/drm") / base / "device"
    try:
        return sys_dev.resolve().name.lower()
    except OSError:
        return ""


def run_egl_gles_burst(duration_s: float, bdf: str) -> tuple[bool, str]:
    try:
        egl = ctypes.CDLL("libEGL.so.1")
        gles = ctypes.CDLL("libGLESv2.so.2")
    except OSError as e:
        return False, f"libEGL/libGLESv2 unavailable ({e})"

    egl.eglGetProcAddress.restype = ctypes.c_void_p
    egl.eglGetProcAddress.argtypes = [ctypes.c_char_p]

    query_devs_fn = egl.eglGetProcAddress(b"eglQueryDevicesEXT")
    get_plat_dpy_fn = egl.eglGetProcAddress(b"eglGetPlatformDisplayEXT")
    query_dev_str_fn = egl.eglGetProcAddress(b"eglQueryDeviceStringEXT")
    query_dev_attr_fn = egl.eglGetProcAddress(b"eglQueryDeviceAttribEXT")
    if not query_devs_fn or not get_plat_dpy_fn:
        return False, "EGL_EXT_device_enumeration / platform_device unavailable"

    QUERY_DEVS = ctypes.CFUNCTYPE(
        ctypes.c_uint, ctypes.c_int, ctypes.POINTER(ctypes.c_void_p), ctypes.POINTER(ctypes.c_int)
    )(query_devs_fn)
    GET_PLAT_DPY = ctypes.CFUNCTYPE(
        ctypes.c_void_p, ctypes.c_uint, ctypes.c_void_p, ctypes.POINTER(ctypes.c_int)
    )(get_plat_dpy_fn)
    QUERY_DEV_STR = (
        ctypes.CFUNCTYPE(ctypes.c_char_p, ctypes.c_void_p, ctypes.c_int)(query_dev_str_fn)
        if query_dev_str_fn
        else None
    )
    QUERY_DEV_ATTR = (
        ctypes.CFUNCTYPE(ctypes.c_uint, ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(ctypes.c_ssize_t))(query_dev_attr_fn)
        if query_dev_attr_fn
        else None
    )

    devs = (ctypes.c_void_p * 16)()
    num = ctypes.c_int(0)
    if not QUERY_DEVS(16, devs, ctypes.byref(num)) or num.value == 0:
        return False, "No EGL devices found"

    # Optional CUDA device index matching target BDF (fallback when DRM node string is absent)
    target_cuda_dev: int | None = None
    try:
        cuda = ctypes.CDLL("libcuda.so.1")
        if cuda.cuInit(0) == 0:
            cuda.cuDeviceGetByPCIBusId.argtypes = [ctypes.POINTER(ctypes.c_int), ctypes.c_char_p]
            cuda.cuDeviceGetByPCIBusId.restype = ctypes.c_int
            cdev = ctypes.c_int(0)
            if cuda.cuDeviceGetByPCIBusId(ctypes.byref(cdev), bdf.encode("ascii")) == 0:
                target_cuda_dev = cdev.value
    except OSError:
        pass

    EGL_PLATFORM_DEVICE_EXT = 0x313F
    EGL_DRM_DEVICE_FILE_EXT = 0x3233
    EGL_DRM_RENDER_NODE_FILE_EXT = 0x3377
    EGL_CUDA_DEVICE_NV = 0x323A
    EGL_SURFACE_TYPE = 0x3033
    EGL_PBUFFER_BIT = 0x0001
    EGL_RENDERABLE_TYPE = 0x3040
    EGL_OPENGL_ES2_BIT = 0x0004
    EGL_NONE = 0x3038
    EGL_OPENGL_ES_API = 0x30A0
    EGL_CONTEXT_CLIENT_VERSION = 0x3098
    EGL_VENDOR = 0x3053
    EGL_WIDTH = 0x3057
    EGL_HEIGHT = 0x3056

    egl.eglInitialize.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int)]
    egl.eglInitialize.restype = ctypes.c_uint
    egl.eglQueryString.argtypes = [ctypes.c_void_p, ctypes.c_int]
    egl.eglQueryString.restype = ctypes.c_char_p
    egl.eglChooseConfig.argtypes = [
        ctypes.c_void_p, ctypes.POINTER(ctypes.c_int),
        ctypes.POINTER(ctypes.c_void_p), ctypes.c_int, ctypes.POINTER(ctypes.c_int),
    ]
    egl.eglChooseConfig.restype = ctypes.c_uint
    egl.eglBindAPI.argtypes = [ctypes.c_uint]
    egl.eglBindAPI.restype = ctypes.c_uint
    egl.eglCreateContext.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(ctypes.c_int)]
    egl.eglCreateContext.restype = ctypes.c_void_p
    egl.eglCreatePbufferSurface.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(ctypes.c_int)]
    egl.eglCreatePbufferSurface.restype = ctypes.c_void_p
    egl.eglMakeCurrent.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p]
    egl.eglMakeCurrent.restype = ctypes.c_uint
    egl.eglTerminate.argtypes = [ctypes.c_void_p]
    egl.eglTerminate.restype = ctypes.c_uint

    target_bdf = bdf.lower()
    chosen_dpy = None
    match_via = ""

    for i in range(num.value):
        matched = False
        if QUERY_DEV_STR:
            for attr in (EGL_DRM_DEVICE_FILE_EXT, EGL_DRM_RENDER_NODE_FILE_EXT):
                raw = QUERY_DEV_STR(devs[i], attr)
                if raw:
                    drm_file = raw.decode(errors="replace")
                    if _drm_node_to_bdf(drm_file) == target_bdf:
                        matched = True
                        match_via = f"drm={drm_file}"
                        break
        if not matched and QUERY_DEV_ATTR and target_cuda_dev is not None:
            val = ctypes.c_ssize_t(-1)
            if QUERY_DEV_ATTR(devs[i], EGL_CUDA_DEVICE_NV, ctypes.byref(val)) and val.value == target_cuda_dev:
                matched = True
                match_via = f"cuda_dev={val.value}"
        if not matched:
            continue

        dpy = GET_PLAT_DPY(EGL_PLATFORM_DEVICE_EXT, devs[i], None)
        if not dpy:
            continue
        maj, mn = ctypes.c_int(), ctypes.c_int()
        if not egl.eglInitialize(dpy, ctypes.byref(maj), ctypes.byref(mn)):
            continue
        vendor = (egl.eglQueryString(dpy, EGL_VENDOR) or b"").decode(errors="replace")
        if "NVIDIA" in vendor.upper():
            chosen_dpy = dpy
            match_via = f"egl_dev={i} ({match_via}, EGL {maj.value}.{mn.value})"
            break
        egl.eglTerminate(dpy)

    if not chosen_dpy:
        return False, f"No NVIDIA EGL device matched PCI BDF {bdf}"

    cfg_attr = (ctypes.c_int * 5)(EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE)
    cfg = ctypes.c_void_p()
    ncfg = ctypes.c_int(0)
    if not egl.eglChooseConfig(chosen_dpy, cfg_attr, ctypes.byref(cfg), 1, ctypes.byref(ncfg)) or ncfg.value == 0:
        egl.eglTerminate(chosen_dpy)
        return False, "eglChooseConfig failed"

    egl.eglBindAPI(EGL_OPENGL_ES_API)
    ctx_attr = (ctypes.c_int * 3)(EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE)
    ctx = egl.eglCreateContext(chosen_dpy, cfg, None, ctx_attr)
    pbuf_attr = (ctypes.c_int * 5)(EGL_WIDTH, 1920, EGL_HEIGHT, 1080, EGL_NONE)
    surf = egl.eglCreatePbufferSurface(chosen_dpy, cfg, pbuf_attr)
    if not ctx or not surf or not egl.eglMakeCurrent(chosen_dpy, surf, surf, ctx):
        egl.eglTerminate(chosen_dpy)
        return False, "eglMakeCurrent failed"

    GL_VERTEX_SHADER = 0x8B31
    GL_FRAGMENT_SHADER = 0x8B30
    GL_FLOAT = 0x1406
    GL_TRIANGLE_STRIP = 0x0005

    vs_src = b"attribute vec2 p; varying vec2 uv; void main(){ uv = p; gl_Position = vec4(p, 0.0, 1.0); }\n"
    fs_src = (
        b"precision highp float; varying vec2 uv; uniform float u_t;\n"
        b"void main(){\n"
        b"  vec4 a = vec4(uv, u_t, 1.0);\n"
        b"  for(int i=0;i<256;i++){ a = sin(a * 1.013 + vec4(0.1,0.2,0.3,0.4)) + a * 0.99; }\n"
        b"  gl_FragColor = a;\n"
        b"}\n"
    )

    def compile_shader(stype: int, src: bytes) -> int:
        sh = gles.glCreateShader(stype)
        buf = ctypes.c_char_p(src)
        gles.glShaderSource(sh, 1, ctypes.byref(buf), None)
        gles.glCompileShader(sh)
        return sh

    prog = gles.glCreateProgram()
    gles.glAttachShader(prog, compile_shader(GL_VERTEX_SHADER, vs_src))
    gles.glAttachShader(prog, compile_shader(GL_FRAGMENT_SHADER, fs_src))
    gles.glLinkProgram(prog)
    gles.glUseProgram(prog)

    gles.glViewport(0, 0, 1920, 1080)
    verts = (ctypes.c_float * 8)(-1.0, -1.0, 1.0, -1.0, -1.0, 1.0, 1.0, 1.0)
    gles.glEnableVertexAttribArray(0)
    gles.glVertexAttribPointer(0, 2, GL_FLOAT, 0, 0, verts)
    u_t = gles.glGetUniformLocation(prog, b"u_t")
    gles.glUniform1f.argtypes = [ctypes.c_int, ctypes.c_float]

    t0 = time.monotonic()
    frames = 0
    while time.monotonic() - t0 < duration_s:
        gles.glUniform1f(u_t, ctypes.c_float(frames * 0.01))
        gles.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4)
        gles.glFinish()
        frames += 1

    egl.eglMakeCurrent(chosen_dpy, None, None, None)
    egl.eglTerminate(chosen_dpy)
    return True, f"{match_via}, {frames} frames"


# ---------------------------------------------------------------------------
# PCI / BAR0 / VBIOS / display / Nouveau & nvidia-smi helpers
# ---------------------------------------------------------------------------

def read_text(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace").strip()
    except OSError:
        return ""


def find_nvidia_gpus() -> list[str]:
    devs: list[str] = []
    pci_root = Path("/sys/bus/pci/devices")
    if not pci_root.is_dir():
        return devs
    for d in sorted(pci_root.iterdir()):
        if read_text(d / "vendor") != "0x10de":
            continue
        cls = read_text(d / "class")
        if cls.startswith(("0x0300", "0x0302")):  # VGA / 3D controller
            devs.append(d.name)
    return devs


class Bar0Reader:
    def __init__(self, bdf: str):
        res0 = Path("/sys/bus/pci/devices") / bdf / "resource0"
        try:
            self.fd = os.open(str(res0), os.O_RDONLY | os.O_SYNC)
        except PermissionError as exc:
            raise RuntimeError(
                f"Cannot open {res0} ({exc}). If Secure Boot / kernel lockdown is enabled, "
                "Linux blocks /sys/bus/pci/.../resource0 access even as root."
            ) from exc
        size = os.fstat(self.fd).st_size
        if size < 0x1000000:
            os.close(self.fd)
            raise RuntimeError(f"{res0}: unexpected BAR0 size {size:#x}")
        try:
            self.mm = mmap.mmap(self.fd, 0x1000000, mmap.MAP_SHARED, mmap.PROT_READ)
        except PermissionError as exc:
            os.close(self.fd)
            raise RuntimeError(
                f"Cannot mmap {res0} ({exc}). Secure Boot / kernel lockdown blocks raw BAR0 mmap."
            ) from exc

    def rd32(self, off: int) -> int:
        return struct.unpack_from("<I", self.mm, off)[0]

    def read_bytes(self, off: int, length: int) -> bytes:
        return self.mm[off : off + length]

    def close(self) -> None:
        self.mm.close()
        os.close(self.fd)


def detect_active_heads(bar0: Bar0Reader) -> list[str]:
    heads: list[str] = []
    for h in range(4):
        rg = bar0.rd32(0x61630C + h * 0x800)
        if (rg & 0x0000C008) == 0x00008000:
            vtotal = bar0.rd32(0x640414 + h * 0x300) & 0xFFFF
            vblanks = bar0.rd32(0x640420 + h * 0x300) & 0xFFFF
            heads.append(f"head{h}(vblanks={vblanks}, vtotal={vtotal})")
    return heads


def snapshot_bar0(bar0: Bar0Reader) -> tuple[dict[str, str], int, int]:
    snap: dict[str, str] = {}
    for name, off in STATIC_REGS.items():
        snap[f"{off:#08x} {name}"] = f"{bar0.rd32(off):#010x}"

    num_gpcs = min(max(bar0.rd32(0x022430) & 0x1F, 1), 6)
    opt_gpc = bar0.rd32(0x021C1C)  # FUSE_STATUS_OPT_GPC (matches pmu-sampler & gp102.c)
    gpc_mask = ((1 << num_gpcs) - 1) & ~opt_gpc
    if not gpc_mask:
        gpc_mask = 1

    num_fbpas = min(max(bar0.rd32(0x02243C) & 0x1F, 1), 16)
    opt_fbio = bar0.rd32(0x021C14)
    fbpa_mask = ((1 << num_fbpas) - 1) & ~opt_fbio

    snap["DERIVED_GPC_MASK"] = f"{gpc_mask:#x}"
    snap["DERIVED_FBPA_MASK"] = f"{fbpa_mask:#x}"

    naflls: list[tuple[str, int, bool]] = []
    for g in range(6):
        if gpc_mask & (1 << g):
            naflls.append((f"GPC{g}", 0x1E0200 + g * 0x400, True))
    naflls.append(("SYS", 0x136E00, True))
    naflls.append(("XBAR", 0x136400, False))
    naflls.append(("LTC_BCAST", 0x132A00, True))

    for label, base, has_adc in naflls:
        for roff, rname in ((0x04, "COEFF"), (0x50, "DEBUG2"), (0x54, "LUT_CFG"), (0x58, "SW_FREQ_REQ")):
            snap[f"{base + roff:#08x} NAFLL_{label}_{rname}"] = f"{bar0.rd32(base + roff):#010x}"
        if has_adc:
            for roff, rname in ((0x90, "ADC_CTRL"), (0x94, "ADC_MON"), (0xA4, "ADC_CAL")):
                snap[f"{base + roff:#08x} NAFLL_{label}_{rname}"] = f"{bar0.rd32(base + roff):#010x}"

    for i in range(16):
        if fbpa_mask & (1 << i):
            for roff, rname in ((0x50, "CAL_050"), (0x974, "TRAIN_STAT")):
                addr = 0x900000 + i * 0x4000 + roff
                snap[f"{addr:#08x} FBPA{i}_{rname}"] = f"{bar0.rd32(addr):#010x}"

    return snap, gpc_mask, fbpa_mask


def read_vbios(bdf: str, bar0: Bar0Reader) -> tuple[bytes, str]:
    prom = bar0.read_bytes(0x300000, 0x80000)
    if prom[:2] == b"\x55\xaa":
        if all(b in (0x00, 0xFF) for b in prom[0x40000:0x40100]):
            prom = prom[:0x40000]
        return prom, "bar0-prom"

    rom_path = Path("/sys/bus/pci/devices") / bdf / "rom"
    if rom_path.exists():
        try:
            rom_path.write_text("1", encoding="utf-8")
            try:
                data = rom_path.read_bytes()
            finally:
                try:
                    rom_path.write_text("0", encoding="utf-8")
                except OSError:
                    pass
            if len(data) >= 0x10000 and data[:2] == b"\x55\xaa":
                return data, "sysfs-rom"
        except OSError:
            pass

    return b"", "unavailable"


def summarize_vbios(rom: bytes) -> list[str]:
    lines: list[str] = []
    if not rom:
        return ["VBIOS: unavailable"]
    lines.append(f"VBIOS size:   {len(rom)} bytes ({len(rom) // 1024} KiB)")
    lines.append(f"VBIOS SHA256: {hashlib.sha256(rom).hexdigest()}")

    # Match Nouveau's nvbios_image() + nvbios_npdeTp() + nvbios_base() relocation
    image0_size = 0
    imaged_addr = 0
    off = 0
    img_idx = 0
    while off + 0x1A <= len(rom):
        sig = struct.unpack_from("<H", rom, off)[0]
        if sig not in (0xAA55, 0x77BB, 0x4E56):
            break
        pcir_off = struct.unpack_from("<H", rom, off + 0x18)[0]
        pcir = off + pcir_off
        if pcir + 0x16 > len(rom) or rom[pcir : pcir + 4] not in (b"PCIR", b"NPDS"):
            break
        pcir_hdr_len = struct.unpack_from("<H", rom, pcir + 0x0A)[0]
        img_len = struct.unpack_from("<H", rom, pcir + 0x10)[0] * 512
        code_type = rom[pcir + 0x14]
        last = rom[pcir + 0x15] & 0x80

        npde_used = False
        if code_type != 0x70 and pcir_hdr_len > 0:
            npde = (pcir + pcir_hdr_len + 0x0F) & ~0x0F
            if npde + 0x0C <= len(rom) and rom[npde : npde + 4] == b"NPDE":
                img_len = struct.unpack_from("<H", rom, npde + 0x08)[0] * 512
                last = rom[npde + 0x0A] & 0x80
                npde_used = True

        lines.append(
            f"  ROM image[{img_idx}] @ {off:#x}: code_type={code_type:#04x} len={img_len:#x}"
            f"{' (NPDE)' if npde_used else ''}{' [last]' if last else ''}"
        )
        if img_idx == 0:
            image0_size = img_len
        elif code_type == 0xE0 and imaged_addr == 0:
            imaged_addr = off

        img_idx += 1
        if last or img_len == 0:
            break
        off += img_len

    def reloc(ptr: int) -> int:
        if imaged_addr and ptr >= image0_size:
            return ptr - image0_size + imaged_addr
        return ptr

    if imaged_addr:
        lines.append(f"  Relocation: image0_size={image0_size:#x}, imaged_addr(0xe0)={imaged_addr:#x}")

    bit = rom.find(b"\xff\xb8BIT")
    if bit < 0:
        lines.append("  BIT signature not found")
        return lines

    _ver, hlen, tsz, tcnt = struct.unpack_from("<HBBB", rom, bit + 6)
    toks: dict[str, tuple[int, int, int]] = {}
    for i in range(tcnt):
        tid, tv, sz, toff = struct.unpack_from("<BBHH", rom, bit + hlen + i * tsz)
        toks[chr(tid)] = (tv, sz, toff)
    lines.append(f"  BIT tokens: {' '.join(sorted(toks))}")

    if "P" in toks:
        pv, psz, poff = toks["P"]
        lines.append(f"  BIT 'P' v{pv} (len={psz:#x}):")
        p_tables = [
            ("PERF", 0x00), ("RAMMAP", 0x04), ("TIMING", 0x08), ("THERM_DEV", 0x14),
            ("VFE", 0x20), ("POWER_SENSE", 0x28), ("POWER_BUDGET", 0x2C),
            ("VPSTATE", 0x38), ("PWR_CH", 0x3C), ("PWR_EQU", 0x40),
            ("FAN_COOLER", 0x58), ("FAN_POLICY", 0x5C),
            ("VOLT_RAIL", 0x68), ("VOLT_DEV", 0x6C), ("VOLT_POL", 0x70),
        ]
        for name, toff in p_tables:
            if toff + 4 > psz:
                continue
            raw = struct.unpack_from("<I", rom, poff + toff)[0]
            if not raw:
                continue
            adj = reloc(raw)
            if adj + 4 <= len(rom):
                hdr = rom[adj : adj + 4]
                lines.append(
                    f"    P+{toff:#04x} {name:12s} @ {adj:#07x}: ver={hdr[0]:#04x} hdr={hdr[1]} b2={hdr[2]} b3={hdr[3]}"
                )

    if "V" in toks:
        vv, vsz, voff = toks["V"]
        if vsz >= 4:
            vf_off, vr_off = struct.unpack_from("<HH", rom, voff)
            lines.append(f"  BIT 'V' v{vv}: VFIELD @ {vf_off:#x}, VFIELD_REG @ {vr_off:#x}")

    return lines


def collect_nouveau_info(bdf: str) -> list[str]:
    lines: list[str] = []
    bid_path = Path("/sys/module/nouveau/notes/.note.gnu.build-id")
    if bid_path.is_file():
        raw = bid_path.read_bytes()
        if len(raw) >= 20:
            lines.append(f"  Live Build ID: {raw[-20:].hex()}")

    pci_dir = Path("/sys/bus/pci/devices") / bdf
    hwmons = sorted(glob.glob(str(pci_dir / "hwmon" / "hwmon*")))
    if hwmons:
        hdir = Path(hwmons[0])
        for fname in ("temp1_input", "fan1_input", "pwm1", "in0_input", "power1_input", "freq1_input", "freq2_input"):
            val = read_text(hdir / fname)
            if val:
                lines.append(f"  hwmon/{fname}: {val}")

    dbg_dir = Path("/sys/kernel/debug/dri") / bdf
    if not dbg_dir.is_dir():
        cards = sorted(glob.glob(str(pci_dir / "drm" / "card[0-9]*")))
        if cards:
            idx = Path(cards[0]).name.removeprefix("card")
            cand = Path("/sys/kernel/debug/dri") / idx
            if cand.is_dir():
                dbg_dir = cand
    for fname in ("pstate", "clk_status"):
        fp = dbg_dir / fname
        if fp.is_file():
            txt = read_text(fp)
            if txt:
                lines.append(f"  debugfs/{fname}:")
                for ln in txt.splitlines()[:16]:
                    lines.append(f"    {ln}")
    return lines


def query_nvidia_pstate_tuple(driver: str, bdf: str) -> tuple[str, str, str] | None:
    if driver != "nvidia":
        return None
    smi = shutil.which("nvidia-smi")
    if not smi:
        return None
    try:
        out = subprocess.check_output(
            [smi, "-i", bdf, "--query-gpu=pstate,clocks.gr,clocks.mem", "--format=csv,noheader"],
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=5,
        ).strip()
        parts = [p.strip() for p in out.split(",")]
        if len(parts) == 3:
            return parts[0], parts[1], parts[2]
        return None
    except (OSError, subprocess.SubprocessError):
        return None


def fmt_pstate(tup: tuple[str, str, str] | None) -> str:
    return f"{tup[0]} (core {tup[1]}, mem {tup[2]})" if tup else ""


def wait_for_idle_pstate(driver: str, bdf: str, max_wait_s: float) -> tuple[str, str, str] | None:
    tup = query_nvidia_pstate_tuple(driver, bdf)
    if not tup or max_wait_s <= 0:
        return tup
    if tup[0] == "P8":
        return tup
    print(f"[pascal-bundle] Currently at {fmt_pstate(tup)}; waiting up to {max_wait_s:.0f}s to settle to P8...", flush=True)
    deadline = time.monotonic() + max_wait_s
    last = tup
    while time.monotonic() < deadline:
        time.sleep(1.0)
        cur = query_nvidia_pstate_tuple(driver, bdf) or last
        if cur[0] != last[0] or cur[2] != last[2]:
            print(f"    pstate: {last[0]} -> {fmt_pstate(cur)}", flush=True)
            last = cur
        if cur[0] == "P8":
            return cur
    print(f"[pascal-bundle] Proceeding from {fmt_pstate(last)} (multi-monitor/high-Hz setups often idle at P5)", flush=True)
    return last


def start_pstate_watcher(driver: str, bdf: str, t0: float, stop_ev: threading.Event) -> threading.Thread:
    def _watch() -> None:
        last_ps = None
        last_mem = None
        while not stop_ev.is_set():
            tup = query_nvidia_pstate_tuple(driver, bdf)
            if tup:
                ps, gr, mem = tup
                dt = time.monotonic() - t0
                if last_ps is None:
                    print(f"    [+{dt:5.1f}s] pstate: {ps} (core {gr}, mem {mem})", flush=True)
                    last_ps, last_mem = ps, mem
                elif ps != last_ps or mem != last_mem:
                    print(f"    [+{dt:5.1f}s] pstate: {last_ps} -> {ps} (core {gr}, mem {mem})", flush=True)
                    last_ps, last_mem = ps, mem
            stop_ev.wait(0.4)

    th = threading.Thread(target=_watch, daemon=True)
    th.start()
    return th


def collect_nvidia_smi(driver: str, bdf: str) -> str:
    if driver != "nvidia":
        return f"(skipped nvidia-smi: active driver is '{driver}')\n"
    smi = shutil.which("nvidia-smi")
    if not smi:
        return "(nvidia-smi not installed)\n"
    try:
        out = subprocess.check_output([smi, "-i", bdf, "-q"], stderr=subprocess.STDOUT, text=True, timeout=10)
    except (OSError, subprocess.SubprocessError) as exc:
        return f"(nvidia-smi -i {bdf} -q failed: {exc})\n"
    out = re.sub(r"(Serial Number\s*:\s*).*", r"\1<redacted>", out)
    out = re.sub(r"(GPU UUID\s*:\s*).*", r"\1<redacted>", out)
    return out


def diff_snapshots(idle: dict[str, str], load: dict[str, str]) -> list[str]:
    lines: list[str] = []
    for key in sorted(idle):
        if key in load and idle[key] != load[key]:
            lines.append(f"  {key:36s}: {idle[key]} -> {load[key]}")
    return lines


def parse_seq_transitions(seq_bytes: bytes) -> tuple[int, list[str]]:
    if not seq_bytes:
        return 0, []
    text = seq_bytes.decode("utf-8", errors="replace")
    transitions: list[str] = []
    cur_dwords = 0
    for ln in text.splitlines():
        m_hdr = re.match(r"^SEQ_RUN #\d+.*\((\d+) dwords\)", ln)
        if m_hdr:
            cur_dwords = int(m_hdr.group(1))
            continue
        m_mclk = re.match(r"^\s+MCLK\s*:\s*(\d+\s*->\s*\d+\s*MHz)", ln)
        if m_mclk and cur_dwords > 0:
            transitions.append(f"{m_mclk.group(1)} ({cur_dwords} dw)")
            cur_dwords = 0
    return len(transitions), transitions


def ensure_pmu_sampler() -> tuple[Path | None, str]:
    tools_dir = Path(__file__).resolve().parent
    sampler = tools_dir / "pmu-sampler"
    src = tools_dir / "pmu-sampler.c"
    hdr = tools_dir / "gp104_shm_marker.h"

    needs_build = not sampler.is_file()
    if not needs_build and src.is_file():
        s_mtime = sampler.stat().st_mtime
        if src.stat().st_mtime > s_mtime or (hdr.is_file() and hdr.stat().st_mtime > s_mtime):
            needs_build = True

    if not needs_build:
        return sampler, "up-to-date"

    if not src.is_file():
        return None, f"missing {src}"

    print(f"[pascal-bundle] Building {sampler}...", flush=True)
    build_cmd = ["make", "-C", str(tools_dir), "sampler"]
    sudo_user = os.environ.get("SUDO_USER")
    if os.geteuid() == 0 and sudo_user and sudo_user != "root" and shutil.which("sudo"):
        build_cmd = ["sudo", "-u", sudo_user, *build_cmd]
    res = subprocess.run(build_cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if res.returncode == 0 and sampler.is_file():
        return sampler, "built"
    err = (res.stdout or "").strip().splitlines()[-1:] or ["make failed"]
    return None, f"build failed ({err[0]})"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bdf", help="PCI BDF of the Pascal GPU (e.g. 0000:01:00.0); auto-detected if omitted")
    ap.add_argument("-o", "--out", type=Path, help="Output .tar.gz path (auto-named in current directory if omitted)")
    ap.add_argument("--no-seq", action="store_true", help="Skip pmu-sampler SEQ trace (VBIOS + idle/P0 BAR0 only)")
    ap.add_argument("--no-drive", "--no-prompt", dest="no_drive", action="store_true",
                    help="Idle-only snapshot (no load driving, no pmu-sampler)")
    ap.add_argument("--cooldown", type=float, default=30.0,
                    help="Post-burst cooldown seconds for SEQ capture (default: 30)")
    ap.add_argument("--settle-timeout", type=float, default=20.0,
                    help="Max seconds to wait for P8 idle before capture (default: 20)")
    ap.add_argument("--no-wait", action="store_true", help="Skip waiting for P8 idle before capture")
    # Standalone / internal child-process load driver mode (no root required)
    ap.add_argument("--drive-only", choices=("all", "cuda", "egl"),
                    help="Run only the standalone GPU load driver (no root required)")
    ap.add_argument("--burst-sec", type=float, default=2.0, help="Burst duration for --drive-only (default: 2.0)")
    args = ap.parse_args()

    if args.drive_only:
        bdf = args.bdf or (find_nvidia_gpus()[0] if find_nvidia_gpus() else "")
        if not bdf:
            print("ERROR: No NVIDIA GPU found (pass --bdf)", file=sys.stderr)
            return 1
        ok = True
        if args.drive_only in ("cuda", "all"):
            c_ok, c_msg = run_cuda_burst(args.burst_sec, bdf)
            print(f"[cuda] {'ok' if c_ok else 'FAILED'}: {c_msg}", file=sys.stdout if c_ok else sys.stderr)
            ok = c_ok and ok
        if args.drive_only == "all":
            time.sleep(2.5)
        if args.drive_only in ("egl", "all"):
            e_ok, e_msg = run_egl_gles_burst(args.burst_sec, bdf)
            print(f"[egl] {'ok' if e_ok else 'FAILED'}: {e_msg}", file=sys.stdout if e_ok else sys.stderr)
            ok = e_ok and ok
        return 0 if ok else 1

    if os.geteuid() != 0:
        print("ERROR: Please run as root (sudo python3 tools/collect-pascal-bundle.py)", file=sys.stderr)
        return 1

    lockdown = Path("/sys/kernel/security/lockdown")
    if lockdown.is_file():
        ld_txt = lockdown.read_text(errors="replace").strip()
        if "[none]" not in ld_txt:
            print(f"WARNING: kernel lockdown is active ({ld_txt}); BAR0/kcore reads may fail", file=sys.stderr)

    bdf = args.bdf
    if not bdf:
        gpus = find_nvidia_gpus()
        if not gpus:
            print("ERROR: No NVIDIA PCI display/3D devices found under /sys/bus/pci/devices", file=sys.stderr)
            return 1
        bdf = gpus[0]
        if len(gpus) > 1:
            print(f"Found multiple NVIDIA GPUs ({', '.join(gpus)}); using {bdf} (pass --bdf to choose another)")

    dev_dir = Path("/sys/bus/pci/devices") / bdf
    if not dev_dir.is_dir():
        print(f"ERROR: PCI device {bdf} not found", file=sys.stderr)
        return 1

    mode_str = "no-drive" if args.no_drive else ("no-seq" if args.no_seq else "full")
    self_script = str(Path(__file__).resolve())
    seq_trace_bytes = b""
    seq_summary_lines: list[str] = []
    phases: dict[str, str] = {
        "idle_snapshot": "pending",
        "pmu_sampler": "skipped",
        "cuda_p2": "skipped",
        "egl_p0": "skipped",
        "load_snapshot": "skipped",
    }
    had_failure = False

    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)
        bar0 = Bar0Reader(bdf)
        try:
            boot0 = bar0.rd32(0x000000)
            chip_id = (boot0 >> 20) & 0x1FF
            chip_name = PASCAL_CHIPS.get(chip_id)
            if not chip_name:
                print(
                    f"ERROR: {bdf} PMC_BOOT_0={boot0:#010x} (chipset {chip_id:#x}) is not a Pascal GPU (0x130..0x138)",
                    file=sys.stderr,
                )
                return 1

            pci_dev = read_text(dev_dir / "device")
            sub_ven = read_text(dev_dir / "subsystem_vendor")
            sub_dev = read_text(dev_dir / "subsystem_device")
            driver = (dev_dir / "driver").resolve().name if (dev_dir / "driver").is_symlink() else "none"
            nv_ver = read_text(Path("/proc/driver/nvidia/version"))
            awake_heads = detect_active_heads(bar0)

            print(
                f"[pascal-bundle] Detected {chip_name} ({chip_id:#x}, PCI {pci_dev} subsys {sub_ven}:{sub_dev}) "
                f"on {bdf} (driver: {driver}, mode: {mode_str})",
                flush=True,
            )
            vbios, vbios_src = read_vbios(bdf, bar0)
            vbios_sha = hashlib.sha256(vbios).hexdigest() if vbios else "unavailable"
            print(f"[pascal-bundle] VBIOS: {len(vbios)} bytes ({vbios_src}, sha256={vbios_sha[:16]}...)", flush=True)

            if not args.no_drive and not args.no_wait and driver == "nvidia":
                wait_for_idle_pstate(driver, bdf, args.settle_timeout)

            idle_pstate = fmt_pstate(query_nvidia_pstate_tuple(driver, bdf))
            idle_snap, gpc_mask, fbpa_mask = snapshot_bar0(bar0)
            phases["idle_snapshot"] = f"ok ({idle_pstate or 'BAR0 only'})"
            if idle_pstate:
                print(f"    idle: {idle_pstate}", flush=True)

            load_snap: dict[str, str] | None = None
            load_pstate = ""

            if args.no_drive:
                for k in ("pmu_sampler", "cuda_p2", "egl_p0", "load_snapshot"):
                    phases[k] = "skipped (--no-drive)"
            elif driver != "nvidia":
                for k in ("pmu_sampler", "cuda_p2", "egl_p0", "load_snapshot"):
                    phases[k] = f"skipped (driven capture requires nvidia.ko, active driver is '{driver}')"
            else:
                sampler: Path | None = None
                if args.no_seq:
                    phases["pmu_sampler"] = "skipped (--no-seq)"
                    phases["cuda_p2"] = "skipped (--no-seq)"
                else:
                    sampler, s_reason = ensure_pmu_sampler()
                    if sampler is None:
                        phases["pmu_sampler"] = f"FAILED ({s_reason})"
                        had_failure = True
                        print(f"[pascal-bundle] WARNING: pmu-sampler unavailable: {s_reason}", file=sys.stderr)

                seq_file = tmp_path / "seq-trace.txt"
                if sampler is not None:
                    total_s = int(1.5 + 2.0 + 2.5 + 3.5 + args.cooldown)
                    print(
                        f"[pascal-bundle] Capturing live SEQ/MCLK trace ({total_s}s: CUDA P2 -> EGL P0 -> cooldown)...",
                        flush=True,
                    )
                    t0 = time.monotonic()
                    stop_watch = threading.Event()
                    watcher = start_pstate_watcher(driver, bdf, t0, stop_watch)
                    sproc = subprocess.Popen(
                        [str(sampler), "-b", bdf, "-d", str(total_s), "-H", "1000", "--dump-seq", str(seq_file)],
                        stdout=subprocess.PIPE,
                        stderr=subprocess.STDOUT,
                        text=True,
                    )
                    try:
                        time.sleep(1.0)
                        # 1) CUDA burst targeted to --bdf -> P2
                        cres = subprocess.run(
                            [sys.executable, self_script, "--drive-only", "cuda", "--bdf", bdf, "--burst-sec", "2.0"],
                            stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT,
                            text=True,
                        )
                        c_detail = (cres.stdout or "").strip().splitlines()[-1:] or [""]
                        if cres.returncode == 0:
                            phases["cuda_p2"] = f"ok ({c_detail[0]})"
                        else:
                            phases["cuda_p2"] = f"FAILED (rc={cres.returncode}: {c_detail[0]})"
                            had_failure = True
                            print(f"[pascal-bundle] WARNING: CUDA P2 burst failed: {c_detail[0]}", file=sys.stderr)

                        time.sleep(2.5)

                        # 2) Headless EGL/GLES2 burst targeted to --bdf -> P0 (snap BAR0 only if alive)
                        eproc = subprocess.Popen(
                            [sys.executable, self_script, "--drive-only", "egl", "--bdf", bdf, "--burst-sec", "3.5"],
                            stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT,
                            text=True,
                        )
                        time.sleep(1.5)
                        if eproc.poll() is None:
                            load_pstate = fmt_pstate(query_nvidia_pstate_tuple(driver, bdf))
                            load_snap, _, _ = snapshot_bar0(bar0)
                            phases["load_snapshot"] = f"ok ({load_pstate or 'BAR0 only'})"
                        eout, _ = eproc.communicate(timeout=15)
                        e_detail = (eout or "").strip().splitlines()[-1:] or [""]
                        if eproc.returncode == 0:
                            phases["egl_p0"] = f"ok ({e_detail[0]})"
                        else:
                            phases["egl_p0"] = f"FAILED (rc={eproc.returncode}: {e_detail[0]})"
                            had_failure = True
                            if load_snap is None:
                                phases["load_snapshot"] = "skipped (EGL burst failed before snapshot)"
                            print(f"[pascal-bundle] WARNING: EGL P0 burst failed: {e_detail[0]}", file=sys.stderr)

                        print(f"[pascal-bundle] Cooling down (~{args.cooldown:.0f}s) for P0 -> P5 -> P8 SEQ scripts...", flush=True)
                        sout, _ = sproc.communicate(timeout=total_s + 20)
                    except KeyboardInterrupt:
                        sproc.terminate()
                        sout, _ = sproc.communicate(timeout=5)
                        phases["pmu_sampler"] = "interrupted (SIGINT)"
                        had_failure = True
                    except subprocess.TimeoutExpired:
                        sproc.kill()
                        sout, _ = sproc.communicate()
                        phases["pmu_sampler"] = "FAILED (timeout)"
                        had_failure = True
                    finally:
                        stop_watch.set()
                        watcher.join(timeout=2)

                    seq_summary_lines = [
                        ln.replace(str(seq_file), "seq-trace.txt")
                        for ln in sout.splitlines()
                        if ln.startswith("#")
                    ]
                    if seq_file.is_file():
                        seq_trace_bytes = seq_file.read_bytes()
                    n_dec, tr_list = parse_seq_transitions(seq_trace_bytes)
                    if sproc.returncode != 0:
                        phases["pmu_sampler"] = f"FAILED (rc={sproc.returncode})"
                        had_failure = True
                    elif n_dec == 0:
                        phases["pmu_sampler"] = "WARNING (0 decoded SEQ_RUN scripts captured)"
                        had_failure = True
                    else:
                        phases["pmu_sampler"] = f"ok ({n_dec} decoded SEQ_RUN scripts: {', '.join(tr_list)})"
                else:
                    # --no-seq (or sampler failed): still drive brief EGL burst for P0 BAR0 snapshot
                    print("[pascal-bundle] Driving brief headless 3D burst for P0 snapshot...", flush=True)
                    eproc = subprocess.Popen(
                        [sys.executable, self_script, "--drive-only", "egl", "--bdf", bdf, "--burst-sec", "3.5"],
                        stdout=subprocess.PIPE,
                        stderr=subprocess.STDOUT,
                        text=True,
                    )
                    time.sleep(1.5)
                    if eproc.poll() is None:
                        load_pstate = fmt_pstate(query_nvidia_pstate_tuple(driver, bdf))
                        load_snap, _, _ = snapshot_bar0(bar0)
                        phases["load_snapshot"] = f"ok ({load_pstate or 'BAR0 only'})"
                        if load_pstate:
                            arrow = f"{idle_pstate.split()[0]} -> " if idle_pstate else ""
                            print(f"    load: {arrow}{load_pstate}", flush=True)
                    eout, _ = eproc.communicate(timeout=15)
                    e_detail = (eout or "").strip().splitlines()[-1:] or [""]
                    if eproc.returncode == 0:
                        phases["egl_p0"] = f"ok ({e_detail[0]})"
                    else:
                        phases["egl_p0"] = f"FAILED (rc={eproc.returncode}: {e_detail[0]})"
                        had_failure = True
                        if load_snap is None:
                            phases["load_snapshot"] = "skipped (EGL burst failed before snapshot)"
                        print(f"[pascal-bundle] WARNING: EGL P0 burst failed: {e_detail[0]}", file=sys.stderr)
        finally:
            bar0.close()

        ts = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
        out_path = args.out or Path(
            f"pascal-bundle-{chip_name.lower()}-{pci_dev[2:]}-{sub_ven[2:]}_{sub_dev[2:]}-{ts}.tar.gz"
        )

        outcome_label = "PARTIAL / DEGRADED (see phase details)" if had_failure else "COMPLETE"
        summary = [
            f"Outcome:      {outcome_label} (requested mode: {mode_str})",
            f"Kernel:       {platform.release()}",
            f"Chipset:      {chip_name} ({chip_id:#x}, PMC_BOOT_0={boot0:#010x})",
            f"PCI BDF:      {bdf}",
            f"PCI ID:       10de:{pci_dev[2:]} (subsys {sub_ven[2:]}:{sub_dev[2:]})",
            f"Active Masks: GPC={gpc_mask:#x} FBPA={fbpa_mask:#x}",
            f"Display:      {', '.join(awake_heads) if awake_heads else 'headless (0 awake heads)'}",
            f"Driver:       {driver}",
            f"NVIDIA Ver:   {nv_ver or '(not loaded)'}",
            f"VBIOS Source: {vbios_src} ({len(vbios)} bytes, sha256={vbios_sha})",
            f"Idle P-State: {idle_pstate or '(unavailable)'}",
            f"Load P-State: {load_pstate or '(not captured)'}",
            "",
            "=== Capture Phases ===",
            *(f"  {k:15s}: {v}" for k, v in phases.items()),
        ]
        if driver == "nouveau":
            nv_info = collect_nouveau_info(bdf)
            if nv_info:
                summary.extend(["", "=== Nouveau Telemetry & Provenance ===", *nv_info])
        if seq_summary_lines:
            summary.extend(["", "=== PMU SEQ Capture Summary ===", *seq_summary_lines])
        summary.extend(["", "=== VBIOS Summary ===", *summarize_vbios(vbios)])
        if load_snap is not None:
            diffs = diff_snapshots(idle_snap, load_snap)
            summary.extend(["", f"=== Idle -> Load BAR0 Diff ({len(diffs)} changed registers) ==="])
            summary.extend(diffs or ["  (no registers changed between snapshots)"])

        tdir = tmp_path / out_path.name.removesuffix(".tar.gz")
        tdir.mkdir()
        (tdir / "summary.txt").write_text("\n".join(summary) + "\n", encoding="utf-8")
        (tdir / "bar0-idle.json").write_text(json.dumps(idle_snap, indent=2) + "\n", encoding="utf-8")
        if load_snap is not None:
            (tdir / "bar0-load.json").write_text(json.dumps(load_snap, indent=2) + "\n", encoding="utf-8")
        if vbios:
            (tdir / "vbios.rom").write_bytes(vbios)
        if seq_trace_bytes:
            (tdir / "seq-trace.txt").write_bytes(seq_trace_bytes)
        (tdir / "nvidia-smi-q.txt").write_text(collect_nvidia_smi(driver, bdf), encoding="utf-8")

        with tarfile.open(out_path, "w:gz") as tf:
            tf.add(tdir, arcname=tdir.name)

    print(f"\n[pascal-bundle] Wrote {out_path} ({out_path.stat().st_size} bytes)")
    print(f"[pascal-bundle] Outcome: {outcome_label}")
    for k, v in phases.items():
        print(f"  {k:15s}: {v}")
    return 2 if had_failure else 0


if __name__ == "__main__":
    sys.exit(main())
