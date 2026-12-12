#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Extract the versioned GP104 R580 firmware trio (acr, sec2, pmu *-580.bin)
from an official NVIDIA Linux R580 .run installer (or unpacked nv-kernel.o_binary).

No nvidia.ko installation, DKMS hooks, or live GTX 1080 hardware required.

Usage:
  # Extract all 8 *-580.bin files into /lib/firmware/nvidia/gp104/{acr,sec2,pmu}/:
  sudo python3 tools/extract-gp104-pmu.py NVIDIA-Linux-x86_64-580.178.04.run -o /lib/firmware/nvidia/gp104

  # Verify an installed /lib/firmware/nvidia/gp104 directory:
  python3 tools/extract-gp104-pmu.py --check /lib/firmware/nvidia/gp104
"""
from __future__ import annotations

import argparse
import hashlib
import io
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import zlib
from pathlib import Path

# GP104 LS lsf_signature_v1 KDFs (16 bytes at sig+0xb0..0xc0)
GP104_PMU_KDF = bytes.fromhex("b6c231e903b277d70e32a0698f4e8062")
GP104_SEC2_KDF = bytes.fromhex("b1c231e903b277d70e32a0698f4e8062")
GP104_PMU_R580_OS_VER = 0x02498436

# Known-good R580 (580.178.04) SHA-256 digests for GP104 versioned firmware trio
EXPECTED_R580_TRIO: dict[str, tuple[int, str]] = {
    "acr/bl-580.bin": (1280, "01326cc997716bebb0eab9fe1f463fffa0ee586079e4ca0e5bb096ab6fcfedab"),
    "acr/ucode_load-580.bin": (17664, "ddb2735c8081bd6bb9da2840ef5f5393f40929a0cf94830271a88f9c725d9f2e"),
    "sec2/desc-580.bin": (656, "671429aebb50b2e4b01e8677528b4db1a86edaa3d8a5af0a74b7ab1af5d75d30"),
    "sec2/image-580.bin": (194560, "f5019ffad4b49659628c1dcd5ed0b12ea47851b457aeb4976c0e806f936831d1"),
    "sec2/sig-580.bin": (192, "8403cfdb08fdc589fa671a12483709803a74fac25470decdd9667c42f6de35a8"),
    "pmu/desc-580.bin": (940, "02f2af6553e42fa4cdb07613799cff5a3abd62056bf59685806f910e68b6733a"),
    "pmu/image-580.bin": (297216, "9441cb1b8db3c30bafdc5666907354ec865b588897fcc94829d10f476eb781f8"),
    "pmu/sig-580.bin": (192, "5f61eef8f1749300e248e7d5aa196d7abfc106d38ee00f3a4a924c9cb32211b5"),
}


def read_nv_kernel_binary(path: Path) -> bytes:
    """Return nv-kernel.o_binary bytes from either a raw .o_binary or a .run archive."""
    with path.open("rb") as f:
        magic4 = f.read(4)
    if magic4 == b"\x7fELF":
        return path.read_bytes()

    # NVIDIA makeself .run archive: find `skip=<N>` line count, seek to line N.
    with path.open("rb") as f:
        head = f.read(262144)
    m = re.search(rb"skip=(\d+)", head)
    if not m:
        raise RuntimeError(f"{path}: not an ELF object or NVIDIA makeself .run")
    skip = int(m.group(1))
    pos = 0
    for _ in range(skip - 1):
        pos = head.index(b"\n", pos) + 1

    payload_magic = head[pos : pos + 6]
    if payload_magic[:4] == b"\x28\xb5\x2f\xfd":
        return _extract_from_tar_zst(path, pos)
    if payload_magic == b"\xfd7zXZ\x00":
        import lzma

        with path.open("rb") as f:
            f.seek(pos)
            with lzma.open(f) as xz:
                return _read_member_from_tar(xz)
    raise RuntimeError(f"Unsupported .run archive compression (magic={payload_magic.hex()})")


def _read_member_from_tar(stream) -> bytes:
    with tarfile.open(fileobj=stream, mode="r|") as tf:
        for member in tf:
            if member.name.endswith("nv-kernel.o_binary"):
                src = tf.extractfile(member)
                if src is None:
                    break
                return src.read()
    raise RuntimeError("nv-kernel.o_binary not found in .run archive")


def _extract_from_tar_zst(path: Path, offset: int) -> bytes:
    try:
        from compression import zstd  # Python 3.14+

        with path.open("rb") as f:
            f.seek(offset)
            with zstd.open(f, "rb") as zs:
                return _read_member_from_tar(zs)
    except ImportError:
        pass

    zstd_bin = shutil.which("zstd")
    if not zstd_bin:
        raise RuntimeError("Python < 3.14 requires `zstd` CLI on PATH to unpack .run")
    proc = subprocess.Popen(
        [zstd_bin, "-dc"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
    )
    assert proc.stdin and proc.stdout
    with path.open("rb") as f:
        f.seek(offset)
        # Stream in a helper thread so tarfile can read concurrently
        import threading

        def feeder():
            try:
                while chunk := f.read(4 * 1024 * 1024):
                    proc.stdin.write(chunk)
            except BrokenPipeError:
                pass
            finally:
                proc.stdin.close()

        t = threading.Thread(target=feeder, daemon=True)
        t.start()
        try:
            return _read_member_from_tar(proc.stdout)
        finally:
            proc.terminate()
            t.join(timeout=2)


def parse_bindata_entries(blob: bytes):
    """Yield (rodata_struct_off, flags, uncomp_sz, comp_sz, target_file_off)
    for BINDATA_STORAGE_PVT structs in .rodata.

    Layout (24 bytes):
      +0x00 u32 flags       (0x0b = raw deflate, 0x02 = uncompressed)
      +0x04 u32 unk
      +0x08 u32 uncomp_sz
      +0x0c u32 comp_sz
      +0x10 u64 pData       (relocated via .rela.rodata into .rodata)
    """
    e_shoff = struct.unpack_from("<Q", blob, 40)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", blob, 58)
    shstr_off = struct.unpack_from("<Q", blob, e_shoff + e_shstrndx * e_shentsize + 24)[0]

    secs: dict[str, tuple[int, int, int]] = {}
    for i in range(e_shnum):
        sh = e_shoff + i * e_shentsize
        name_off, _sh_type, _flags, _addr, sh_off, sh_size = struct.unpack_from("<IIQQQQ", blob, sh)
        name = blob[shstr_off + name_off : blob.index(b"\x00", shstr_off + name_off)].decode()
        secs[name] = (i, sh_off, sh_size)

    ro_idx, ro_off, ro_sz = secs[".rodata"]
    _, rela_off, rela_sz = secs[".rela.rodata"]
    _, sym_off, _ = secs[".symtab"]

    entries: dict[int, tuple[int, int, int, int]] = {}
    for off in range(rela_off, rela_off + rela_sz, 24):
        r_offset, r_info, r_addend = struct.unpack_from("<QQq", blob, off)
        r_sym = r_info >> 32
        st_shndx = struct.unpack_from("<H", blob, sym_off + r_sym * 24 + 6)[0]
        if st_shndx != ro_idx or r_offset < 16 or r_offset + 8 > ro_sz:
            continue
        st_val = struct.unpack_from("<Q", blob, sym_off + r_sym * 24 + 8)[0]
        struct_off = r_offset - 16
        flags, _unk, uncomp_sz, comp_sz = struct.unpack_from("<IIII", blob, ro_off + struct_off)
        if flags in (0x02, 0x0A, 0x0B) and 0 < comp_sz <= uncomp_sz < 0x1000000:
            entries[struct_off] = (flags, uncomp_sz, comp_sz, ro_off + st_val + r_addend)
    return entries


def extract_gp104_pmu(blob: bytes) -> tuple[bytes, bytes, bytes]:
    entries = parse_bindata_entries(blob)

    # 1. Find desc.bin (nvfw_ls_desc_v2 with bl_imem=0x5e00, bl_entry=0x5e00, nb_imem_ovl>64)
    #    followed immediately (+24 B) by its paired image.bin.
    desc_bytes = None
    image_bytes = None
    for s_off, (flags, uncomp_sz, comp_sz, tgt) in entries.items():
        if flags != 0x0B or not (700 <= uncomp_sz <= 1200):
            continue
        try:
            cand = zlib.decompress(blob[tgt : tgt + comp_sz], -zlib.MAX_WBITS)
        except zlib.error:
            continue
        if len(cand) != uncomp_sz or len(cand) < 144:
            continue
        desc_size, img_size = struct.unpack_from("<II", cand, 0)
        bl_imem, bl_entry = struct.unpack_from("<II", cand, 92)
        app_start, app_size = struct.unpack_from("<II", cand, 100)
        nb_imem_ovl = struct.unpack_from("<I", cand, 136)[0]
        if desc_size != 0x290 or bl_imem != 0x5E00 or bl_entry != 0x5E00 or nb_imem_ovl <= 64:
            continue

        nxt = entries.get(s_off + 24)
        if not nxt:
            continue
        n_flags, n_uncomp, n_comp, n_tgt = nxt
        if n_flags != 0x0B or n_uncomp != app_start + app_size:
            continue
        img_full = zlib.decompress(blob[n_tgt : n_tgt + n_comp], -zlib.MAX_WBITS)
        if img_full[:4] != b"\xd0\x00\x5e\x00":
            continue
        desc_bytes = cand
        image_bytes = img_full[:img_size]
        break

    if desc_bytes is None or image_bytes is None:
        raise RuntimeError("Could not locate GP104 PMU desc.bin/image.bin pair in nv-kernel.o_binary")

    # 2. Find matching 192-byte lsf_signature_v1 (falcon_id=0 PMU, GP104 KDF)
    sig_bytes = None
    for _s_off, (flags, uncomp_sz, comp_sz, tgt) in entries.items():
        if flags != 0x02 or uncomp_sz != 192 or comp_sz != 192:
            continue
        cand = blob[tgt : tgt + 192]
        b_prd, b_dbg, falcon_id, supp_ver, ver = struct.unpack_from("<IIIII", cand, 0x40)
        if b_prd == 1 and b_dbg == 1 and falcon_id == 0 and supp_ver == 1 and ver == 2:
            if cand[0xB0:0xC0] == GP104_PMU_KDF:
                sig_bytes = cand
                break

    if sig_bytes is None:
        raise RuntimeError("Could not locate GP104 PMU sig.bin (falcon_id=0) in nv-kernel.o_binary")

    return desc_bytes, image_bytes, sig_bytes


def _decompress_bindata(blob: bytes, entry: tuple[int, int, int, int]) -> bytes:
    _flags, uncomp_sz, comp_sz, tgt = entry
    raw = blob[tgt : tgt + comp_sz]
    return zlib.decompress(raw, -zlib.MAX_WBITS) if comp_sz < uncomp_sz else raw


def extract_gp104_sec2(blob: bytes, entries: dict[int, tuple[int, int, int, int]]) -> tuple[bytes, bytes, bytes]:
    for s_off, (flags, uncomp_sz, comp_sz, tgt) in entries.items():
        if flags != 0x0B or uncomp_sz != 656:
            continue
        try:
            desc = _decompress_bindata(blob, (flags, uncomp_sz, comp_sz, tgt))
        except zlib.error:
            continue
        desc_size, img_size = struct.unpack_from("<II", desc, 0)
        bl_imem, bl_entry = struct.unpack_from("<II", desc, 0x58)
        nb_imem_ovl = struct.unpack_from("<I", desc, 0x84)[0]
        if desc_size != 0x290 or bl_imem != 0xFD00 or bl_entry != 0xFD00 or nb_imem_ovl != 0x2E:
            continue
        prev_e = entries.get(s_off - 24)
        next_e = entries.get(s_off + 24)
        if not prev_e or not next_e or next_e[1] != 192:
            continue
        sig = _decompress_bindata(blob, next_e)
        b_prd, b_dbg, falcon_id, supp_ver, ver = struct.unpack_from("<IIIII", sig, 0x40)
        if not (b_prd == 1 and b_dbg == 1 and falcon_id == 7 and supp_ver == 1 and ver == 2):
            continue
        if sig[0xB0:0xC0] != GP104_SEC2_KDF:
            continue
        img_full = _decompress_bindata(blob, prev_e)
        return desc, img_full[:img_size], sig

    raise RuntimeError("Could not locate GP104 SEC2 desc/image/sig triple in nv-kernel.o_binary")


def _wrap_nvfw_bin(hdr_block: bytes, payload: bytes) -> bytes:
    bin_hdr = struct.pack("<IIIIII", 0x10DE, 1, 0x200 + len(payload), 0x100, 0x200, len(payload))
    return bin_hdr.ljust(0x100, b"\x00") + hdr_block.ljust(0x100, b"\x00") + payload


def extract_gp104_acr(blob: bytes, entries: dict[int, tuple[int, int, int, int]]) -> tuple[bytes, bytes]:
    bl_wrapped = None
    load_wrapped = None

    for s_off, e in entries.items():
        # 1. ACR bootloader (768 B GP102/GP104 SEC2 BL + 24 B bl_desc starting with 0x000000fd)
        if bl_wrapped is None and e[1] == 768:
            nxt = entries.get(s_off + 24)
            if nxt and nxt[1] == 24:
                try:
                    bl_desc = _decompress_bindata(blob, nxt)
                    if struct.unpack_from("<I", bl_desc, 0)[0] == 0xFD:
                        bl_payload = _decompress_bindata(blob, e)
                        if bl_payload[0x14:0x1A] == bytes.fromhex("989e09989d0a"):
                            bl_wrapped = _wrap_nvfw_bin(bl_desc, bl_payload)
                except zlib.error:
                    pass

        # 2. ACR HS ucode_load (17152 B payload + 36 B hdr + 16 B sig_prod + 16 B sig_dbg + 4 B loc + 4 B sig)
        if load_wrapped is None and e[1] == 17152:
            e_hdr = entries.get(s_off + 24)
            e_prd = entries.get(s_off + 48)
            e_dbg = entries.get(s_off + 72)
            e_loc = entries.get(s_off + 96)
            e_psig = entries.get(s_off + 120)
            if not (e_hdr and e_prd and e_dbg and e_loc and e_psig):
                continue
            if (e_hdr[1], e_prd[1], e_dbg[1], e_loc[1], e_psig[1]) != (36, 16, 16, 4, 4):
                continue
            try:
                ucode = _decompress_bindata(blob, e)
                hdr36 = bytearray(_decompress_bindata(blob, e_hdr))
                sig_prd = _decompress_bindata(blob, e_prd)
                sig_dbg = _decompress_bindata(blob, e_dbg)
                patch_loc = _decompress_bindata(blob, e_loc)
                patch_sig = _decompress_bindata(blob, e_psig)
            except zlib.error:
                continue
            loc_val = struct.unpack_from("<I", patch_loc, 0)[0]
            if loc_val != 0x3A20:
                continue
            # Match nvfw_hs_header + full dmem_size (len(ucode) - dmem_off)
            dmem_off = struct.unpack_from("<I", hdr36, 8)[0]
            struct.pack_into("<I", hdr36, 12, len(ucode) - dmem_off)
            hs_hdr = (
                struct.pack("<IIIIIIII", 0x120, 16, 0x130, 16, 0x140, 0x144, 0x148, 36)
                + sig_dbg
                + sig_prd
                + patch_loc
                + patch_sig
                + bytes(hdr36)
            )
            load_wrapped = _wrap_nvfw_bin(hs_hdr, ucode)

    if bl_wrapped is None or load_wrapped is None:
        raise RuntimeError("Could not locate GP104 ACR bl/ucode_load in nv-kernel.o_binary")
    return bl_wrapped, load_wrapped


def check_firmware_dir(fw_dir: Path) -> int:
    """Verify an installed /lib/firmware/nvidia/gp104 directory against R580 digests."""
    ok = True
    for rel, (exp_len, exp_sha) in EXPECTED_R580_TRIO.items():
        fp = fw_dir / rel
        if not fp.is_file():
            print(f"MISSING  {fp}", file=sys.stderr)
            ok = False
            continue
        data = fp.read_bytes()
        digest = hashlib.sha256(data).hexdigest()
        if len(data) != exp_len or digest != exp_sha:
            print(
                f"MISMATCH {fp}: got {len(data)}B sha256={digest[:16]}..., "
                f"expected {exp_len}B sha256={exp_sha[:16]}...",
                file=sys.stderr,
            )
            ok = False
        else:
            print(f"OK       {fp} ({len(data)} bytes, sha256={digest[:16]}...)")

    desc_fp = fw_dir / "pmu" / "desc-580.bin"
    if desc_fp.is_file() and desc_fp.stat().st_size >= 16:
        os_ver = struct.unpack_from("<I", desc_fp.read_bytes(), 12)[0]
        if os_ver != GP104_PMU_R580_OS_VER:
            print(
                f"MISMATCH {desc_fp}: os_ver={os_ver:#010x} != expected {GP104_PMU_R580_OS_VER:#010x}",
                file=sys.stderr,
            )
            ok = False
    return 0 if ok else 1


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument(
        "input",
        nargs="?",
        type=Path,
        help="NVIDIA-Linux-x86_64-580.*.run or nv-kernel.o_binary (omit when using --check)",
    )
    ap.add_argument(
        "-o",
        "--out-dir",
        type=Path,
        help="Output directory (e.g. /lib/firmware/nvidia/gp104 for full trio, or .../pmu with --pmu-only)",
    )
    ap.add_argument(
        "--pmu-only",
        action="store_true",
        help="Extract only legacy unversioned pmu/{desc,image,sig}.bin into --out-dir",
    )
    ap.add_argument(
        "--check",
        type=Path,
        metavar="FW_DIR",
        help="Verify existing *-580.bin firmware trio in FW_DIR (e.g. /lib/firmware/nvidia/gp104)",
    )
    args = ap.parse_args()

    if args.check is not None:
        return check_firmware_dir(args.check)
    if args.input is None or args.out_dir is None:
        ap.error("input and -o/--out-dir are required unless --check is specified")

    blob = read_nv_kernel_binary(args.input)
    entries = parse_bindata_entries(blob)
    pmu_desc, pmu_img, pmu_sig = extract_gp104_pmu(blob)
    os_ver = struct.unpack_from("<I", pmu_desc, 12)[0]
    if os_ver != GP104_PMU_R580_OS_VER:
        raise RuntimeError(
            f"Unsupported GP104 PMU shared-memory ABI os_ver={os_ver:#010x} "
            f"(expected R580 {GP104_PMU_R580_OS_VER:#010x})"
        )

    if args.pmu_only:
        outputs = [
            ("pmu/desc-580.bin", args.out_dir / "desc.bin", pmu_desc),
            ("pmu/image-580.bin", args.out_dir / "image.bin", pmu_img),
            ("pmu/sig-580.bin", args.out_dir / "sig.bin", pmu_sig),
        ]
    else:
        acr_bl, acr_load = extract_gp104_acr(blob, entries)
        sec2_desc, sec2_img, sec2_sig = extract_gp104_sec2(blob, entries)
        outputs = [
            ("acr/bl-580.bin", args.out_dir / "acr" / "bl-580.bin", acr_bl),
            ("acr/ucode_load-580.bin", args.out_dir / "acr" / "ucode_load-580.bin", acr_load),
            ("sec2/desc-580.bin", args.out_dir / "sec2" / "desc-580.bin", sec2_desc),
            ("sec2/image-580.bin", args.out_dir / "sec2" / "image-580.bin", sec2_img),
            ("sec2/sig-580.bin", args.out_dir / "sec2" / "sig-580.bin", sec2_sig),
            ("pmu/desc-580.bin", args.out_dir / "pmu" / "desc-580.bin", pmu_desc),
            ("pmu/image-580.bin", args.out_dir / "pmu" / "image-580.bin", pmu_img),
            ("pmu/sig-580.bin", args.out_dir / "pmu" / "sig-580.bin", pmu_sig),
        ]

    for key, out, data in outputs:
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_bytes(data)
        digest = hashlib.sha256(data).hexdigest()
        exp_len, exp_sha = EXPECTED_R580_TRIO[key]
        status = "verified" if (len(data) == exp_len and digest == exp_sha) else "WARNING: hash differs from 580.178.04"
        print(f"wrote {out} ({len(data)} bytes, sha256={digest}, {status})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
