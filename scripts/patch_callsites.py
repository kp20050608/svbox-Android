#!/usr/bin/env python3
"""Offline pre-signing ARM64 ELF call-site static patcher v2 (0-WCM compliant).

Zero-bloat shared-stub architecture:
  Replaces each selected indirect call `BLR Xn` with a single `BL shared_stub_xN`
  (hardware sets `x30 = site_va + 4` in 1 cycle) and each verified tail jump
  `BR Xn` with `B shared_stub_xN` (preserving caller `x30`).

  Because stubs are deduplicated by target register `n in {0..17, 19..29}`
  (never touching ShadowCallStack register `x18`), an entire system library with
  100 or 20,000+ call sites needs at most 29 shared stubs (~692 bytes total),
  fitting comfortably inside existing 4 KiB RX page slack with:
    - 0 bytes file size growth
    - 0 new PT_LOAD headers
    - 0 section/dynamic offset shifts
    - 0 stack modifications (100% DWARF / .eh_frame / ART StackVisitor safe)

  Special handling for `BLR X30` (used by ART Nterp `NterpCommonInvoke*`,
  where `NterpCommonInvokeInterface*` passes hidden IMT method in `x17`):
    - Each `BLR X30` site is patched to `B site_x30_k` (16-byte trampoline:
      saves original target `x30 -> x16`, materializes exact `x30 = site_va + 4`,
      branches to a single 20-byte `shared_blr_x30_tail`).
    - `shared_blr_x30_tail` uses `x15` as scratch instead of `x17`, preserving
      `x17` untouched across both `hook == 0` and `hook != 0` paths.
"""
from __future__ import annotations

import json
import struct
from pathlib import Path
from typing import Any

SVBX_CSH_MAGIC = 0x5356425843534831  # "SVBXCSH1"
SVBX_CSH_VERSION = 1

PT_LOAD = 1
PF_X = 1
PF_W = 2
PF_R = 4

MAX_B_DELTA = 1 << 27  # +/-128 MiB ARM64 B/BL immediate range


def _align_up(v: int, a: int) -> int:
    return (v + a - 1) & ~(a - 1)


def _enc_b(pc: int, target: int) -> int:
    delta = target - pc
    if (delta & 3) != 0 or delta < -MAX_B_DELTA or delta >= MAX_B_DELTA:
        raise ValueError(f"B out of range: pc=0x{pc:x} target=0x{target:x} delta={delta}")
    return 0x14000000 | ((delta >> 2) & 0x03FFFFFF)


def _enc_bl(pc: int, target: int) -> int:
    delta = target - pc
    if (delta & 3) != 0 or delta < -MAX_B_DELTA or delta >= MAX_B_DELTA:
        raise ValueError(f"BL out of range: pc=0x{pc:x} target=0x{target:x} delta={delta}")
    return 0x94000000 | ((delta >> 2) & 0x03FFFFFF)


def _enc_adrp(pc: int, target: int, rd: int) -> int:
    imm = (target >> 12) - (pc >> 12)
    if imm < -(1 << 20) or imm >= (1 << 20):
        raise ValueError(f"ADRP out of range: pc=0x{pc:x} target=0x{target:x}")
    immlo = imm & 3
    immhi = (imm >> 2) & 0x7FFFF
    return 0x90000000 | (immlo << 29) | (immhi << 5) | (rd & 31)


def _enc_ldr_x_uoff(rn: int, rd: int, uoff: int) -> int:
    if (uoff & 7) != 0 or uoff < 0 or uoff >= 32768:
        raise ValueError(f"LDR X uoff invalid: {uoff}")
    return 0xF9400000 | ((uoff >> 3) << 10) | ((rn & 31) << 5) | (rd & 31)


def _enc_add_imm(rn: int, rd: int, imm12: int) -> int:
    if imm12 < 0 or imm12 >= 4096:
        raise ValueError(f"ADD imm12 invalid: {imm12}")
    return 0x91000000 | ((imm12 & 0xFFF) << 10) | ((rn & 31) << 5) | (rd & 31)


def _enc_cbnz_x(rt: int, rel_insns: int) -> int:
    return 0xB5000000 | ((rel_insns & 0x7FFFF) << 5) | (rt & 31)


def _enc_mov_x(rd: int, rm: int) -> int:
    return 0xAA0003E0 | ((rm & 31) << 16) | (rd & 31)


def _enc_br(rn: int) -> int:
    return 0xD61F0000 | ((rn & 31) << 5)


def _normalize_site(raw_site: Any) -> tuple[int, int, str, int, str]:
    """Accept both dict sites (v1) and compact list sites [vaddr, expect, kind, reg, (desc)]."""
    if isinstance(raw_site, dict):
        vaddr = int(raw_site["vaddr"], 0) if isinstance(raw_site["vaddr"], str) else int(raw_site["vaddr"])
        expect = int(raw_site["expect"], 0) if isinstance(raw_site["expect"], str) else int(raw_site["expect"])
        kind = str(raw_site["kind"])
        reg = int(raw_site["reg"])
        desc = str(raw_site.get("desc", ""))
        return (vaddr, expect, kind, reg, desc)
    if isinstance(raw_site, (list, tuple)) and len(raw_site) >= 4:
        vaddr = int(raw_site[0], 0) if isinstance(raw_site[0], str) else int(raw_site[0])
        expect = int(raw_site[1], 0) if isinstance(raw_site[1], str) else int(raw_site[1])
        kind = str(raw_site[2])
        reg = int(raw_site[3])
        desc = str(raw_site[4]) if len(raw_site) >= 5 else ""
        return (vaddr, expect, kind, reg, desc)
    raise ValueError(f"Invalid site entry: {raw_site!r}")


def _shared_stub_size(reg: int) -> int:
    if reg == 16:
        return 20  # 5 insns
    if reg == 17:
        return 24  # 6 insns
    return 24      # 6 insns for n in {0..15, 19..29}


def _emit_shared_stub(stub_va: int, hook_slot_va: int, reg: int) -> list[int]:
    """Emit zero-stack shared stub for BLR Xn (entered via BL) and BR Xn (entered via B).

    Contract on entry:
      - xN holds raw target PC
      - x30 holds exact return address (site_va + 4 for BLR, caller LR for BR)
      - sp and x18 are untouched
    Contract on exit:
      - hook_slot == 0: tail-jumps to target PC via `br`, preserving x30 and sp
      - hook_slot != 0: tail-jumps to hook_slot (`svbox_callsite_dispatch`) with
        x16 = target PC and x30 = exact return address
    """
    if reg == 18 or reg < 0 or reg > 29:
        raise ValueError(f"Unsupported shared stub register: x{reg} (x18/x30/x31 forbidden)")
    slot_lo12 = hook_slot_va & 0xFFF
    if reg == 16:
        # x16 is already target_pc
        return [
            _enc_adrp(stub_va + 0, hook_slot_va, 17),
            _enc_ldr_x_uoff(17, 17, slot_lo12),
            _enc_cbnz_x(17, 2),       # -> +16: br x17
            _enc_br(16),              # hook == 0 -> br x16
            _enc_br(17),              # hook != 0 -> br x17 (x16=target, x30=ret)
        ]
    if reg == 17:
        # Preserve original x17 target into x16 first (zero stack usage; IP0/IP1 scratch per AAPCS64)
        return [
            _enc_mov_x(16, 17),
            _enc_adrp(stub_va + 4, hook_slot_va, 17),
            _enc_ldr_x_uoff(17, 17, slot_lo12),
            _enc_cbnz_x(17, 2),       # -> +20: br x17
            _enc_br(16),              # hook == 0 -> br x16 (orig x17)
            _enc_br(17),              # hook != 0 -> br x17 (x16=target, x30=ret)
        ]
    return [
        _enc_adrp(stub_va + 0, hook_slot_va, 17),
        _enc_ldr_x_uoff(17, 17, slot_lo12),
        _enc_cbnz_x(17, 2),           # -> +16: mov x16, xN
        _enc_br(reg),                 # hook == 0 -> br xN
        _enc_mov_x(16, reg),          # hook != 0 -> x16 = target
        _enc_br(17),                  # -> svbox_callsite_dispatch
    ]


def _emit_blr_x30_shared_tail(tail_va: int, hook_slot_va: int) -> list[int]:
    """Shared 20-byte tail for `BLR X30` sites (e.g. ART NterpCommonInvoke*).

    Uses x15 as scratch so x17 (ART IMT conflict hidden ArtMethod*) is preserved!
    Entry: x16 = original target PC (from x30), x30 = exact site_va + 4.
    """
    slot_lo12 = hook_slot_va & 0xFFF
    return [
        _enc_adrp(tail_va + 0, hook_slot_va, 15),
        _enc_ldr_x_uoff(15, 15, slot_lo12),
        _enc_cbnz_x(15, 2),           # -> +16: br x15
        _enc_br(16),                  # hook == 0 -> br x16 (x17 intact!)
        _enc_br(15),                  # hook != 0 -> br x15 (x16=target, x30=ret, x17 intact!)
    ]


def _emit_blr_x30_tramp(tramp_va: int, next_pc: int, tail_va: int) -> list[int]:
    """16-byte per-site trampoline for `BLR X30` (entered via `B tramp_va`)."""
    return [
        _enc_mov_x(16, 30),
        _enc_adrp(tramp_va + 4, next_pc, 30),
        _enc_add_imm(30, 30, next_pc & 0xFFF),
        _enc_b(tramp_va + 12, tail_va),
    ]


def estimate_cave_bytes(sites: list[Any]) -> int:
    """Return exact aligned cave byte count needed in RX slack for the given sites."""
    parsed = [_normalize_site(s) for s in sites]
    std_regs: set[int] = set()
    x30_blr_count = 0
    for _, _, kind, reg, _ in parsed:
        if reg == 18 or reg < 0 or reg > 30:
            raise ValueError(f"Forbidden callsite register x{reg}")
        if kind == "blr" and reg == 30:
            x30_blr_count += 1
        elif kind in ("blr", "br"):
            if reg == 30:
                raise ValueError("BR X30 is not supported (would be RET)")
            std_regs.add(reg)
        else:
            raise ValueError(f"Unsupported site kind: {kind}")

    total = 32  # SvboxCallsiteHeader
    for r in sorted(std_regs):
        total += _shared_stub_size(r)
    if x30_blr_count > 0:
        total += 20 + x30_blr_count * 16
    return _align_up(total, 16)


def load_patch_manifest(path: Path) -> dict[str, dict[str, Any]]:
    raw = json.loads(path.read_text(encoding="utf-8"))
    by_hash: dict[str, dict[str, Any]] = {}
    for tgt in raw.get("targets", []):
        by_hash[tgt["orig_sha256_16"].lower()] = tgt
    return by_hash


def patch_elf_bytes(data: bytes, target_spec: dict[str, Any]) -> bytes:
    """Apply shared-stub call-site patches to an in-memory ARM64 ELF64 binary."""
    buf = bytearray(data)
    if len(buf) < 64 or buf[:4] != b"\x7fELF" or buf[4] != 2 or buf[5] != 1:
        raise ValueError("Not a 64-bit little-endian ELF")
    _e_type, e_machine = struct.unpack_from("<HH", buf, 16)
    if e_machine != 183:
        raise ValueError(f"Not AArch64 ELF (e_machine={e_machine})")

    e_phoff = struct.unpack_from("<Q", buf, 32)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", buf, 54)
    if e_phentsize != 56:
        raise ValueError(f"Unexpected e_phentsize={e_phentsize}")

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
        raise ValueError("Missing RX or RW PT_LOAD segment")

    _, rx_ph_off, _, rx_foff, rx_va, rx_fsz, rx_msz = rx_seg
    _, rw_ph_off, _, _rw_foff, rw_va, rw_fsz, rw_msz = rw_seg

    raw_sites = target_spec["sites"]
    if not raw_sites:
        return bytes(buf)
    sites = [_normalize_site(s) for s in raw_sites]

    # Collect required shared stub registers & x30 BLR sites
    std_regs: set[int] = set()
    x30_blr_sites: list[tuple[int, int, str, int, str]] = []
    for s in sites:
        site_va, _expect, kind, reg, _desc = s
        if reg == 18 or reg < 0 or reg > 30:
            raise ValueError(f"{target_spec['name']}: forbidden register x{reg} at 0x{site_va:x}")
        if kind == "blr" and reg == 30:
            x30_blr_sites.append(s)
        elif kind in ("blr", "br"):
            if reg == 30:
                raise ValueError(f"{target_spec['name']}: BR X30 unsupported at 0x{site_va:x}")
            std_regs.add(reg)
        else:
            raise ValueError(f"Unsupported site kind: {kind}")

    # Cave placement at end of RX PT_LOAD (inside existing 4 KiB page slack)
    cave_va = _align_up(rx_va + rx_fsz, 16)
    cave_foff = rx_foff + (cave_va - rx_va)
    rx_page_end_va = _align_up(rx_va + rx_fsz, 4096)

    stub_bytes = estimate_cave_bytes(raw_sites)
    cave_end_va = _align_up(cave_va + stub_bytes, 16)
    cave_end_foff = rx_foff + (cave_end_va - rx_va)

    if cave_end_va > rx_page_end_va:
        raise ValueError(
            f"{target_spec['name']}: cave overflows RX page slack "
            f"(need 0x{cave_end_va - cave_va:x}, avail 0x{rx_page_end_va - cave_va:x})"
        )
    if rx_idx + 1 < len(loads):
        next_foff = loads[rx_idx + 1][3]
        if cave_end_foff > next_foff:
            raise ValueError(
                f"{target_spec['name']}: cave overflows into next segment file offset "
                f"(0x{cave_end_foff:x} > 0x{next_foff:x})"
            )
    if cave_end_foff > len(buf):
        raise ValueError(f"{target_spec['name']}: cave past EOF")
    if any(b != 0 for b in buf[cave_foff:cave_end_foff]):
        raise ValueError(f"{target_spec['name']}: RX page slack at 0x{cave_foff:x} is non-zero!")

    # Hook slot placement at end of last RW (.bss) PT_LOAD (inside existing 4 KiB page slack)
    hook_slot_va = _align_up(rw_va + rw_msz, 16)
    rw_page_end_va = _align_up(rw_va + rw_msz, 4096)
    if hook_slot_va + 16 > rw_page_end_va:
        raise ValueError(
            f"{target_spec['name']}: hook_slot overflows RW .bss page slack "
            f"(0x{hook_slot_va:x} + 16 > 0x{rw_page_end_va:x})"
        )
    if hook_slot_va < rw_va + rw_fsz:
        raise ValueError(f"{target_spec['name']}: hook_slot overlaps initialized .data")

    # Emit 32-byte SvboxCallsiteHeader at cave_va
    hook_slot_rel = hook_slot_va - cave_va
    struct.pack_into(
        "<QQqQ",
        buf,
        cave_foff,
        SVBX_CSH_MAGIC,
        SVBX_CSH_VERSION,
        hook_slot_rel,
        len(sites),
    )

    cur_va = cave_va + 32

    # 1. Emit deduplicated shared stubs for each active register (X0..X17, X19..X29)
    stub_va_by_reg: dict[int, int] = {}
    for reg in sorted(std_regs):
        stub_va = cur_va
        insns = _emit_shared_stub(stub_va, hook_slot_va, reg)
        stub_foff = rx_foff + (stub_va - rx_va)
        for k, w in enumerate(insns):
            struct.pack_into("<I", buf, stub_foff + k * 4, w)
        stub_va_by_reg[reg] = stub_va
        cur_va += len(insns) * 4

    # 2. Emit shared x15-scratch tail for BLR X30 sites (if any)
    x30_tail_va = 0
    if x30_blr_sites:
        x30_tail_va = cur_va
        tail_insns = _emit_blr_x30_shared_tail(x30_tail_va, hook_slot_va)
        tail_foff = rx_foff + (x30_tail_va - rx_va)
        for k, w in enumerate(tail_insns):
            struct.pack_into("<I", buf, tail_foff + k * 4, w)
        cur_va += len(tail_insns) * 4

    # 3. Patch every call site (with strict +/-128 MiB reach assertion)
    seen_sites: set[int] = set()
    for site_va, expect_word, kind, reg, desc in sites:
        if site_va in seen_sites:
            raise ValueError(f"{target_spec['name']}: duplicate site 0x{site_va:x}")
        seen_sites.add(site_va)
        if site_va < rx_va or site_va + 4 > rx_va + rx_fsz:
            raise ValueError(f"{target_spec['name']}: site 0x{site_va:x} outside RX segment")
        site_foff = rx_foff + (site_va - rx_va)
        actual_word = struct.unpack_from("<I", buf, site_foff)[0]
        if actual_word != expect_word:
            raise ValueError(
                f"{target_spec['name']} @ 0x{site_va:x} ({desc}): "
                f"instruction mismatch got 0x{actual_word:08x}, expected 0x{expect_word:08x}"
            )

        if kind == "blr" and reg == 30:
            tramp_va = cur_va
            tramp_foff = rx_foff + (tramp_va - rx_va)
            tramp_insns = _emit_blr_x30_tramp(tramp_va, site_va + 4, x30_tail_va)
            for k, w in enumerate(tramp_insns):
                struct.pack_into("<I", buf, tramp_foff + k * 4, w)
            cur_va += len(tramp_insns) * 4
            assert abs(tramp_va - site_va) < MAX_B_DELTA
            struct.pack_into("<I", buf, site_foff, _enc_b(site_va, tramp_va))
        elif kind == "blr":
            target_stub = stub_va_by_reg[reg]
            assert abs(target_stub - site_va) < MAX_B_DELTA
            struct.pack_into("<I", buf, site_foff, _enc_bl(site_va, target_stub))
        else:  # kind == "br"
            target_stub = stub_va_by_reg[reg]
            assert abs(target_stub - site_va) < MAX_B_DELTA
            struct.pack_into("<I", buf, site_foff, _enc_b(site_va, target_stub))

    assert _align_up(cur_va, 16) == cave_end_va, (
        f"cave size accounting mismatch: 0x{cur_va:x} vs 0x{cave_end_va:x}"
    )

    # Expand RX p_filesz and p_memsz within the same 4 KiB page
    new_rx_sz = cave_end_va - rx_va
    struct.pack_into("<QQ", buf, rx_ph_off + 32, new_rx_sz, max(rx_msz, new_rx_sz))
    # Expand RW p_memsz within the same 4 KiB page so hook_slot is inside PT_LOAD
    new_rw_msz = (hook_slot_va + 16) - rw_va
    struct.pack_into("<Q", buf, rw_ph_off + 40, new_rw_msz)

    return bytes(buf)


if __name__ == "__main__":
    manifest = load_patch_manifest(Path(__file__).resolve().parent / "callsite_patches.json")
    total_sites = sum(len(spec["sites"]) for spec in manifest.values())
    print(f"Loaded {len(manifest)} callsite patch targets ({total_sites} total sites):")
    for h, spec in manifest.items():
        cave_b = estimate_cave_bytes(spec["sites"])
        print(f"  {spec['name']:36s} ({h}): {len(spec['sites']):5d} sites, cave={cave_b:4d}B")
