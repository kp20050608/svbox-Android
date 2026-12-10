#!/usr/bin/env python3
"""Offline pre-signing ARM64 ELF SVC #0 static trampoline patcher (0-WCM compliant).

Replaces standard Bionic syscall wrapper `svc #0` instructions (`mov x8,#NR; svc #0;
cmn x0,#4095`) with `b site_stub_k` (preserving guest x30 & sp untouched!).
Each per-site stub loads `x16 = site_va + 4` and branches to a single 24-byte shared
dispatcher in the same page-aligned RX cave:
  - When .bss `svbox_svc_hook_slot == 0`: executes native `svc #0; br x16` transparently.
  - When .bss `svbox_svc_hook_slot != 0`: tail-jumps into `libsvbox_payload.so`'s
    `offline_svc_entry` (0 SIGSYS, 0 mprotect, 0 RX memory writes, 100% 0-WCM!).

Layout guarantees:
  - Cave starts at `cave_va = align_up(rx_va + rx_fsz, 4096)` inside the existing
    inter-segment zero gap between PT_LOAD[RX] and PT_LOAD[RW] (0 bytes file growth,
    0 new PT_LOAD headers, 0 section shifts).
  - Entire cave (32B SVBXSVC1 header + 24B shared stub + per-site 8B/12B stubs) fits
    within ONE 4 KiB page so runtime discovery is a single O(1) 64-bit magic read at
    `rx_base + align_up(len, 4096) - 4096`.
  - Hook slot sits in kernel-zeroed anonymous .bss slack strictly beyond the file-backed
    .data tail page so linker64's partial-page memset never clobbers it.
"""
from __future__ import annotations

import hashlib
import struct
from pathlib import Path

SVBX_SVC_MAGIC = 0x5356425853564331  # "SVBXSVC1"
SVBX_SVC_VERSION = 1

PT_LOAD = 1
PF_X = 1
PF_W = 2
PF_R = 4

INSN_SVC_0 = 0xD4000001
INSN_CMN_X0_4095 = 0xB140041F  # cmn x0, #1, lsl #12

MAX_B_DELTA = 1 << 27   # +/-128 MiB
MAX_ADR_DELTA = 1 << 20 # +/-1 MiB

# Lifecycle / stack-switching / signal-return syscalls kept as raw `svc #0` for seccomp
SKIP_SYSCALL_NRS = {
    93,   # __NR_exit
    94,   # __NR_exit_group
    139,  # __NR_rt_sigreturn
    220,  # __NR_clone
    221,  # __NR_execve
    281,  # __NR_execveat
    435,  # __NR_clone3
}

# Verified Android 14 Bionic libc.so orig SHA-256[:16] targets
SVC_PATCH_TARGETS: dict[str, str] = {
    "45d481bf3013f50c": "bionic/libc.so",
    "9686c0ff0e07fcb3": "bionic/hwasan/libc.so",
}


def _align_up(v: int, a: int) -> int:
    return (v + a - 1) & ~(a - 1)


def _enc_b(pc: int, target: int) -> int:
    delta = target - pc
    if (delta & 3) != 0 or delta < -MAX_B_DELTA or delta >= MAX_B_DELTA:
        raise ValueError(f"B out of range: pc=0x{pc:x} target=0x{target:x}")
    return 0x14000000 | ((delta >> 2) & 0x03FFFFFF)


def _enc_adr(pc: int, target: int, rd: int) -> int:
    delta = target - pc
    if delta < -MAX_ADR_DELTA or delta >= MAX_ADR_DELTA:
        raise ValueError(f"ADR out of range: pc=0x{pc:x} target=0x{target:x}")
    immlo = delta & 3
    immhi = (delta >> 2) & 0x7FFFF
    return 0x10000000 | (immlo << 29) | (immhi << 5) | (rd & 31)


def _enc_adrp(pc: int, target: int, rd: int) -> int:
    imm = (target >> 12) - (pc >> 12)
    if imm < -(1 << 20) or imm >= (1 << 20):
        raise ValueError(f"ADRP out of range: pc=0x{pc:x} target=0x{target:x}")
    immlo = imm & 3
    immhi = (imm >> 2) & 0x7FFFF
    return 0x90000000 | (immlo << 29) | (immhi << 5) | (rd & 31)


def _enc_add_imm(rn: int, rd: int, imm12: int) -> int:
    if imm12 < 0 or imm12 >= 4096:
        raise ValueError(f"ADD imm12 invalid: {imm12}")
    return 0x91000000 | ((imm12 & 0xFFF) << 10) | ((rn & 31) << 5) | (rd & 31)


def _enc_ldr_x_uoff(rn: int, rd: int, uoff: int) -> int:
    if (uoff & 7) != 0 or uoff < 0 or uoff >= 32768:
        raise ValueError(f"LDR X uoff invalid: {uoff}")
    return 0xF9400000 | ((uoff >> 3) << 10) | ((rn & 31) << 5) | (rd & 31)


def _enc_cbnz_x(rt: int, rel_insns: int) -> int:
    return 0xB5000000 | ((rel_insns & 0x7FFFF) << 5) | (rt & 31)


def _enc_br(rn: int) -> int:
    return 0xD61F0000 | ((rn & 31) << 5)


def _extract_movz_x8_imm(insn: int) -> int | None:
    """Match `mov w8, #imm16` or `mov x8, #imm16` (MOVZ with hw==0, rd==8)."""
    if (insn & 0x7FE0001F) == 0x52800008:
        return (insn >> 5) & 0xFFFF
    return None


def patch_svc_elf_bytes(data: bytes, name: str = "libc.so") -> tuple[bytes, int]:
    """Patch verified standard `svc #0` syscall wrappers in an ARM64 ELF64 binary.

    Returns (patched_bytes, patched_site_count).
    """
    buf = bytearray(data)
    if len(buf) < 64 or buf[:4] != b"\x7fELF" or buf[4] != 2 or buf[5] != 1:
        raise ValueError(f"{name}: not a 64-bit LE ELF")
    _e_type, e_machine = struct.unpack_from("<HH", buf, 16)
    if e_machine != 183:
        raise ValueError(f"{name}: not AArch64 ELF")

    e_phoff = struct.unpack_from("<Q", buf, 32)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", buf, 54)
    if e_phentsize != 56:
        raise ValueError(f"{name}: unexpected e_phentsize={e_phentsize}")

    loads: list[tuple[int, int, int, int, int, int, int]] = []
    for i in range(e_phnum):
        off = e_phoff + i * 56
        p_type, p_flags, p_offset, p_vaddr, _p_paddr, p_filesz, p_memsz, _p_align = (
            struct.unpack_from("<IIQQQQQQ", buf, off)
        )
        if p_type == PT_LOAD:
            loads.append((i, off, p_flags, p_offset, p_vaddr, p_filesz, p_memsz))

    rx_seg = None
    rx_idx = -1
    rw_seg = None
    for idx, seg in enumerate(loads):
        _, _, flags, _, _, _, _ = seg
        if (flags & PF_X) and (flags & PF_R) and not (flags & PF_W):
            rx_seg = seg
            rx_idx = idx
        if (flags & PF_W) and (flags & PF_R):
            rw_seg = seg  # last RW PT_LOAD (contains .bss)

    if rx_seg is None or rw_seg is None:
        raise ValueError(f"{name}: missing RX or RW PT_LOAD")

    _, rx_ph_off, _, rx_foff, rx_va, rx_fsz, rx_msz = rx_seg
    _, rw_ph_off, _, _rw_foff, rw_va, rw_fsz, rw_msz = rw_seg

    # Collect all verified standard Bionic syscall wrapper `svc #0` sites
    sites: list[tuple[int, int, int]] = []  # (site_va, site_foff, syscall_nr)
    for rel in range(4, rx_fsz - 7, 4):
        foff = rx_foff + rel
        w = struct.unpack_from("<I", buf, foff)[0]
        if w != INSN_SVC_0:
            continue
        prev_w = struct.unpack_from("<I", buf, foff - 4)[0]
        next_w = struct.unpack_from("<I", buf, foff + 4)[0]
        nr = _extract_movz_x8_imm(prev_w)
        if nr is None or next_w != INSN_CMN_X0_4095:
            continue
        if nr in SKIP_SYSCALL_NRS:
            continue
        sites.append((rx_va + rel, foff, nr))

    if not sites:
        return bytes(buf), 0

    # Place cave on the next 4 KiB aligned page immediately after RX p_filesz
    cave_va = _align_up(rx_va + rx_fsz, 4096)
    cave_foff = rx_foff + (cave_va - rx_va)

    # Check whether every site fits in +/-1 MiB ADR range from cave_va
    stub_stride = 8
    for site_va, _, _ in sites:
        if abs((site_va + 4) - (cave_va + 4096)) >= MAX_ADR_DELTA:
            stub_stride = 12
            break

    total_cave = _align_up(32 + 24 + len(sites) * stub_stride, 16)
    if total_cave > 4096:
        raise ValueError(f"{name}: SVC cave {total_cave}B exceeds 1 page (4096B)")

    cave_end_va = cave_va + total_cave
    cave_end_foff = rx_foff + (cave_end_va - rx_va)

    if rx_idx + 1 < len(loads):
        next_foff = loads[rx_idx + 1][3]
        next_va = loads[rx_idx + 1][4]
        if cave_end_foff > next_foff or cave_end_va > next_va:
            raise ValueError(
                f"{name}: SVC cave overflows next segment "
                f"(foff 0x{cave_end_foff:x} > 0x{next_foff:x} or va 0x{cave_end_va:x} > 0x{next_va:x})"
            )
    if cave_end_foff > len(buf):
        raise ValueError(f"{name}: SVC cave past EOF")
    if any(b != 0 for b in buf[cave_foff:cave_end_foff]):
        raise ValueError(f"{name}: RX gap [0x{cave_foff:x}..0x{cave_end_foff:x}) is non-zero")

    # Place 16-byte aligned hook_slot strictly inside anonymous .bss tail page slack
    hook_slot_va = _align_up(rw_va + rw_msz, 16)
    rw_data_page_end = _align_up(rw_va + rw_fsz, 4096)
    rw_bss_page_end = _align_up(rw_va + rw_msz, 4096)
    if hook_slot_va < rw_data_page_end:
        raise ValueError(f"{name}: hook_slot 0x{hook_slot_va:x} overlaps file-backed .data page")
    if hook_slot_va + 16 > rw_bss_page_end:
        raise ValueError(f"{name}: hook_slot overflows .bss page slack")

    # 1. Write 32-byte SVBXSVC1 header at cave_va
    hook_slot_rel = hook_slot_va - cave_va
    struct.pack_into(
        "<QQqQ",
        buf,
        cave_foff,
        SVBX_SVC_MAGIC,
        SVBX_SVC_VERSION,
        hook_slot_rel,
        len(sites),
    )

    # 2. Write 24-byte shared_svc_dispatch at cave_va + 32
    shared_va = cave_va + 32
    shared_foff = cave_foff + 32
    shared_insns = [
        _enc_adrp(shared_va + 0, hook_slot_va, 17),
        _enc_ldr_x_uoff(17, 17, hook_slot_va & 0xFFF),
        _enc_cbnz_x(17, 3),   # +8 + 12 = +20 -> br x17
        INSN_SVC_0,           # +12: hook == 0 -> native svc #0
        _enc_br(16),          # +16: return to site_va + 4
        _enc_br(17),          # +20: hook != 0 -> offline_svc_entry
    ]
    for i, insn in enumerate(shared_insns):
        struct.pack_into("<I", buf, shared_foff + i * 4, insn)

    # 3. Write per-site stubs and patch each `svc #0` -> `b site_stub_k`
    cur_va = cave_va + 56
    for site_va, site_foff, _nr in sites:
        stub_va = cur_va
        stub_foff = rx_foff + (stub_va - rx_va)
        next_pc = site_va + 4
        if stub_stride == 8:
            insns = [
                _enc_adr(stub_va + 0, next_pc, 16),
                _enc_b(stub_va + 4, shared_va),
            ]
        else:
            insns = [
                _enc_adrp(stub_va + 0, next_pc, 16),
                _enc_add_imm(16, 16, next_pc & 0xFFF),
                _enc_b(stub_va + 8, shared_va),
            ]
        for i, insn in enumerate(insns):
            struct.pack_into("<I", buf, stub_foff + i * 4, insn)
        struct.pack_into("<I", buf, site_foff, _enc_b(site_va, stub_va))
        cur_va += stub_stride

    # 4. Extend RX PT_LOAD p_filesz/p_memsz to cover cave, and RW PT_LOAD p_memsz to cover hook_slot
    new_rx_sz = cave_end_va - rx_va
    struct.pack_into("<QQ", buf, rx_ph_off + 32, new_rx_sz, max(rx_msz, new_rx_sz))
    new_rw_msz = (hook_slot_va + 16) - rw_va
    struct.pack_into("<Q", buf, rw_ph_off + 40, new_rw_msz)

    return bytes(buf), len(sites)


if __name__ == "__main__":
    import sys

    if len(sys.argv) < 2:
        raise SystemExit("Usage: patch_svc_trampolines.py <input.so> [output.so]")
    src = Path(sys.argv[1])
    raw = src.read_bytes()
    orig_h = hashlib.sha256(raw).hexdigest()[:16]
    patched, cnt = patch_svc_elf_bytes(raw, src.name)
    new_h = hashlib.sha256(patched).hexdigest()[:16]
    print(f"Patched {src.name}: {orig_h} -> {new_h} ({cnt} SVC sites, size={len(patched)}B)")
    if len(sys.argv) >= 3:
        Path(sys.argv[2]).write_bytes(patched)
