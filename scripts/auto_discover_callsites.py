#!/usr/bin/env python3
"""Automatic offline ARM64 call-site discovery tool for SVBox 0-WCM (Phase 1).

Strictly READ-ONLY on rootfs14/. Scans high-frequency Android system ELFs and
generates `scripts/callsite_patches.json` for `patch_callsites.py` v2:
  - Scans `.text` exclusively (excludes `.plt` and ELF `$d` data literals).
  - Covers all indirect calls `BLR Xn` (excluding `x18` ShadowCallStack & `x31`).
  - Supports `BLR X30` (ART NterpCommonInvoke*) via x15-scratch shared tail.
  - NEVER blindly scans `BR Xn` (prevents corrupting compiler switch jump tables);
    only includes explicitly verified cross-library tail calls plus optional
    `--segv-log` confirmed `O:` tail-call sites that pass switch-table filtering.
  - Dry-runs `patch_callsites.patch_elf_bytes()` on every discovered target to
    guarantee 100% slack fit, +/-128 MiB BL reach, and zero errors before writing.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
import sys
from pathlib import Path
from typing import Any

REPO = Path(__file__).resolve().parents[1]
ROOTFS = REPO / "rootfs14"
DEFAULT_OUT = REPO / "scripts/callsite_patches.json"

sys.path.insert(0, str(Path(__file__).resolve().parent))
import patch_callsites

# Curated high-frequency bridge system ELFs in rootfs14 (read-only paths).
# Order defines priority; duplicates by SHA-256 are automatically deduplicated.
DEFAULT_TARGET_PATHS = [
    "/system/apex/com.android.art/lib64/libart.so",
    "/system/apex/com.android.runtime/lib64/bionic/libc.so",
    "/system/apex/com.android.runtime/bin/linker64",
    "/system/lib64/libc++.so",
    "/system/apex/com.android.vndk.current/lib64/libc++.so",
    "/system/lib64/libandroid_runtime.so",
    "/system/lib64/libutils.so",
    "/system/apex/com.android.vndk.current/lib64/libutils.so",
    "/system/lib64/libbinder.so",
    "/system/apex/com.android.vndk.current/lib64/libbinder.so",
    "/system/lib64/libbinder_ndk.so",
    "/system/lib64/libaaudio_internal.so",
    "/system/lib64/libaudioclient.so",
    "/system/lib64/libEGL.so",
    "/system/lib64/libGLESv2.so",
    "/system/lib64/libvulkan.so",
    "/system/lib64/libwebviewchromium_plat_support.so",
    "/system/lib64/libandroid.so",
    "/system/lib64/libmediandk.so",
    "/system/lib64/libhwui.so",
    "/system/lib64/libgui.so",
    "/system/lib64/libinput.so",
    "/system/lib64/libui.so",
    "/system/apex/com.android.vndk.current/lib64/libui.so",
    "/system/apex/com.android.art/lib64/libnativehelper.so",
    "/system/lib64/libcamera2ndk.so",
]

# High-frequency internal-only BLR sites that NEVER call unsigned code and should
# remain unpatched to avoid even 2ns overhead on hot allocation paths.
SKIP_BLR_BY_HASH: dict[str, set[int]] = {
    "adf4da23e3093b1d": {  # libart.so
        0x201A24,  # nterp_op_new_instance -> Thread::pAllocObjectResolved (always libart.so)
        0x201AAC,  # nterp_op_new_array    -> Thread::pAllocArrayResolved  (always libart.so)
    },
}

# Verified cross-library tail-jump (BR Xn) sites (strictly non-jump-table).
VERIFIED_BR_BY_HASH: dict[str, list[tuple[int, int, str]]] = {
    "adf4da23e3093b1d": [  # libart.so
        (0x20F6A0, 17, "art_jni_dlsym_lookup_stub tail jump"),
    ],
}


def parse_sections(data: bytes) -> dict[str, tuple[int, int, int, int, int]]:
    """Return {name: (sh_addr, sh_off, sh_size, sh_flags, sh_link)}."""
    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 58)
    if not e_shoff or not e_shnum or e_shstrndx >= e_shnum:
        return {}
    shstr_off = struct.unpack_from("<Q", data, e_shoff + e_shstrndx * e_shentsize + 24)[0]
    secs: dict[str, tuple[int, int, int, int, int]] = {}
    for i in range(e_shnum):
        o = e_shoff + i * e_shentsize
        sh_name, _sh_type, sh_flags, sh_addr, sh_off, sh_size, sh_link = (
            struct.unpack_from("<IIQQQQI", data, o)
        )
        end = data.find(b"\0", shstr_off + sh_name)
        name = data[shstr_off + sh_name : end].decode("utf-8", "replace")
        secs[name] = (sh_addr, sh_off, sh_size, sh_flags, sh_link)
    return secs


def parse_data_literal_ranges(
    data: bytes, secs: dict[str, tuple[int, int, int, int, int]], text_lo: int, text_hi: int
) -> list[tuple[int, int]]:
    """Extract AArch64 `$d` data-in-text ranges from `.symtab` mapping symbols if present."""
    if ".symtab" not in secs or ".strtab" not in secs:
        return []
    _, sym_off, sym_sz, _, _ = secs[".symtab"]
    _, str_off, _, _, _ = secs[".strtab"]
    markers: list[tuple[int, bool]] = []  # (addr, is_data)
    for o in range(0, sym_sz, 24):
        st_name, _st_info, _st_other, _st_shndx, st_val, _st_size = (
            struct.unpack_from("<IBBHQQ", data, sym_off + o)
        )
        if st_val < text_lo or st_val >= text_hi:
            continue
        end = data.find(b"\0", str_off + st_name)
        name = data[str_off + st_name : end].decode("utf-8", "replace")
        if name == "$d" or name.startswith("$d."):
            markers.append((st_val, True))
        elif name == "$x" or name.startswith("$x."):
            markers.append((st_val, False))
    if not markers:
        return []
    markers.sort(key=lambda x: x[0])
    ranges: list[tuple[int, int]] = []
    for idx, (addr, is_data) in enumerate(markers):
        if is_data:
            end_addr = markers[idx + 1][0] if idx + 1 < len(markers) else text_hi
            if end_addr > addr:
                ranges.append((addr, end_addr))
    return ranges


def in_ranges(addr: int, ranges: list[tuple[int, int]]) -> bool:
    lo, hi = 0, len(ranges) - 1
    while lo <= hi:
        m = (lo + hi) // 2
        if ranges[m][0] <= addr < ranges[m][1]:
            return True
        if addr < ranges[m][0]:
            hi = m - 1
        else:
            lo = m + 1
    return False


def is_switch_jump_table_br(data: bytes, foff: int, text_foff: int) -> bool:
    """Detect compiler-generated intra-function switch jump table before `BR Xn`.

    Typical LLVM AArch64 switch pattern within 6 preceding instructions:
      ADR/ADRP Xbase, table
      LDRB/LDRH/LDRSW/LDR Xoff, [Xbase, Xidx, ...]
      ADD Xtarget, Xbase/Xpc, Xoff, ...
      BR Xtarget
    """
    saw_adr = False
    saw_table_ldr = False
    saw_add_to_reg = False
    w_br = struct.unpack_from("<I", data, foff)[0]
    br_reg = (w_br >> 5) & 31
    for back in range(1, 7):
        pos = foff - back * 4
        if pos < text_foff:
            break
        w = struct.unpack_from("<I", data, pos)[0]
        # ADR / ADRP
        if (w & 0x1F000000) == 0x10000000:
            saw_adr = True
        # LDRB/LDRH/LDR/LDRSB/LDRSH/LDRSW register-offset load
        if (w & 0x3B200C00) == 0x38600800:
            saw_table_ldr = True
        # ADD (shifted/extended register) targeting br_reg
        if (w & 0x7F200000) == 0x0B000000 and (w & 31) == br_reg:
            saw_add_to_reg = True
    return saw_adr and (saw_table_ldr or saw_add_to_reg)


def parse_segv_log_extra_br(log_path: Path) -> dict[str, set[int]]:
    """Parse `PROF_SEGV_SRC` lines with `O:<libname>` to extract confirmed cross-lib BR offsets."""
    res: dict[str, set[int]] = {}
    pat = re.compile(r"PROF_SEGV_SRC\s+O:([^\s]+)\s+a=0x([0-9a-fA-F]+)")
    for line in log_path.read_text(encoding="utf-8", errors="replace").splitlines():
        m = pat.search(line)
        if m:
            lib = Path(m.group(1)).name
            off = int(m.group(2), 16)
            res.setdefault(lib, set()).add(off)
    return res


def discover_elf_sites(
    path: Path, extra_br_offs: set[int] | None = None
) -> dict[str, Any] | None:
    data = path.read_bytes()
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2:
        return None
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    if e_machine != 183 or e_type != 3:
        return None

    orig_h = hashlib.sha256(data).hexdigest()[:16]
    secs = parse_sections(data)
    if ".text" not in secs:
        return None

    text_va, text_foff, text_sz, _, _ = secs[".text"]
    text_end = text_va + text_sz
    data_ranges = parse_data_literal_ranges(data, secs, text_va, text_end)
    skip_set = SKIP_BLR_BY_HASH.get(orig_h, set())

    sites: list[list[Any]] = []
    seen_va: set[int] = set()

    # 1. Discover all BLR Xn inside .text (excluding .plt, $d data ranges, x18, x31, skip_set)
    for off in range(0, text_sz, 4):
        w = struct.unpack_from("<I", data, text_foff + off)[0]
        if (w & 0xFFFFFC1F) != 0xD63F0000:
            continue
        rn = (w >> 5) & 31
        if rn == 18 or rn == 31:
            continue
        va = text_va + off
        if va in skip_set or in_ranges(va, data_ranges):
            continue
        sites.append([f"0x{va:x}", f"0x{w:08x}", "blr", rn])
        seen_va.add(va)

    # 2. Add explicitly verified cross-library BR Xn tail-call sites
    for va, exp_reg, desc in VERIFIED_BR_BY_HASH.get(orig_h, []):
        if va < text_va or va + 4 > text_end or va in seen_va:
            continue
        foff = text_foff + (va - text_va)
        w = struct.unpack_from("<I", data, foff)[0]
        if (w & 0xFFFFFC1F) != 0xD61F0000 or ((w >> 5) & 31) != exp_reg:
            raise ValueError(f"{path.name} @ 0x{va:x}: verified BR mismatch (0x{w:08x})")
        if is_switch_jump_table_br(data, foff, text_foff):
            raise ValueError(f"{path.name} @ 0x{va:x}: looks like switch jump table!")
        sites.append([f"0x{va:x}", f"0x{w:08x}", "br", exp_reg, desc])
        seen_va.add(va)

    # 3. Optionally merge PROF_SEGV_SRC confirmed O: BR sites (strictly filtered)
    if extra_br_offs:
        for va in sorted(extra_br_offs):
            if va < text_va or va + 4 > text_end or va in seen_va:
                continue
            foff = text_foff + (va - text_va)
            w = struct.unpack_from("<I", data, foff)[0]
            if (w & 0xFFFFFC1F) != 0xD61F0000:
                continue
            rn = (w >> 5) & 31
            if rn in (18, 30, 31) or is_switch_jump_table_br(data, foff, text_foff):
                continue
            sites.append([f"0x{va:x}", f"0x{w:08x}", "br", rn, "segv-log verified tail BR"])
            seen_va.add(va)

    if not sites:
        return None

    sites.sort(key=lambda s: int(s[0], 16))
    spec = {
        "name": path.name,
        "orig_sha256_16": orig_h,
        "sites": sites,
    }

    # Dry-run patcher to guarantee slack fit & +/-128 MiB reach
    try:
        patch_callsites.patch_elf_bytes(data, spec)
    except ValueError as e:
        # Fallback: drop BLR X30 if tight slack, otherwise skip with warning
        no_x30 = [s for s in sites if not (s[2] == "blr" and s[3] == 30)]
        if len(no_x30) != len(sites) and no_x30:
            spec["sites"] = no_x30
            try:
                patch_callsites.patch_elf_bytes(data, spec)
                print(f"  [warn] {path.name} ({orig_h}): dropped BLR X30 to fit slack ({e})")
                return spec
            except ValueError as e2:
                print(f"  [skip] {path.name} ({orig_h}): {e2}")
                return None
        print(f"  [skip] {path.name} ({orig_h}): {e}")
        return None

    return spec


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--rootfs", type=Path, default=ROOTFS)
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT)
    ap.add_argument("--segv-log", type=Path, default=None, help="Optional PROF_SEGV_SRC log to merge O: BR sites")
    ap.add_argument("--dry-run", action="store_true", help="Print summary without overwriting manifest")
    args = ap.parse_args()

    extra_br = parse_segv_log_extra_br(args.segv_log) if args.segv_log else {}

    seen_hashes: set[str] = set()
    targets: list[dict[str, Any]] = []
    total_sites = 0

    for rel in DEFAULT_TARGET_PATHS:
        p = args.rootfs / rel.lstrip("/")
        if not p.is_file() or p.is_symlink():
            continue
        h = hashlib.sha256(p.read_bytes()).hexdigest()[:16]
        if h in seen_hashes:
            continue
        seen_hashes.add(h)
        spec = discover_elf_sites(p, extra_br.get(p.name))
        if spec is None:
            continue
        cave_b = patch_callsites.estimate_cave_bytes(spec["sites"])
        blr_cnt = sum(1 for s in spec["sites"] if s[2] == "blr")
        br_cnt = sum(1 for s in spec["sites"] if s[2] == "br")
        x30_cnt = sum(1 for s in spec["sites"] if s[2] == "blr" and s[3] == 30)
        print(
            f"  [ok] {spec['name']:36s} {h}  "
            f"blr={blr_cnt:5d} (x30={x30_cnt:2d}) br={br_cnt:2d}  cave={cave_b:4d}B"
        )
        targets.append(spec)
        total_sites += len(spec["sites"])

    manifest = {
        "version": 2,
        "description": (
            "Auto-discovered zero-bloat shared-stub ARM64 call-site static patch manifest "
            "(Phase 1, 0-WCM, strictly read-only on rootfs14/)."
        ),
        "targets": targets,
    }

    print(f"\nDiscovered {len(targets)} system ELFs, {total_sites} total call sites.")
    if not args.dry_run:
        args.out.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        print(f"Wrote {args.out}")


if __name__ == "__main__":
    main()
