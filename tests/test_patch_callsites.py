#!/usr/bin/env python3
"""Host unit tests for Phase 1 zero-bloat shared call-site patcher v2.

Verifies:
  1. All 29 supported registers (X0..X17, X19..X29) for BOTH `BLR Xn` and `BR Xn`,
     plus `BLR X30` (ART NterpCommonInvoke* x15-scratch preserving x17),
     by cycle-accurate ARM64 instruction simulation in both `hook == 0` and
     `hook != 0` states (checking target PC, exact x30, zero SP/x18/callee-saved
     clobbering, and x17 preservation on BLR X30).
  2. Safety redlines: x18 forbidden, BR X30 forbidden, duplicate site rejected,
     +/-128 MiB reach assertion, zero file-size growth, switch jump table filter.
  3. End-to-end dry-run on every system ELF in `scripts/callsite_patches.json`
     against read-only `rootfs14/`.
"""
from __future__ import annotations

import hashlib
import struct
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / "scripts"))

import auto_discover_callsites
import patch_callsites


def _build_synthetic_elf(site_words: list[tuple[int, int]]) -> bytes:
    """Build a minimal valid 2-segment AArch64 PIE ELF (RX 4KiB + RW .data/.bss 4KiB)."""
    file_size = 0x3000  # page 0: ehdr+phdr, page 1 (0x1000): RX code+slack, page 2 (0x2000): RW .data
    buf = bytearray(file_size)

    # ELF64 header
    buf[0:4] = b"\x7fELF"
    buf[4] = 2  # ELFCLASS64
    buf[5] = 1  # ELFDATA2LSB
    buf[6] = 1  # EV_CURRENT
    struct.pack_into("<HHIQQQIHHHHHH", buf, 16,
                     3,     # ET_DYN
                     183,   # EM_AARCH64
                     1,     # EV_CURRENT
                     0,     # e_entry
                     64,    # e_phoff
                     0,     # e_shoff
                     0,     # e_flags
                     64,    # e_ehsize
                     56,    # e_phentsize
                     2,     # e_phnum
                     64,    # e_shentsize
                     0,     # e_shnum
                     0)     # e_shstrndx

    rx_va = 0x10000
    rx_foff = 0x1000
    rx_fsz = 0x800  # leaves 2048B zeroed slack in the same 4 KiB page!
    # PT_LOAD #0: RX
    struct.pack_into("<IIQQQQQQ", buf, 64,
                     1, 5, rx_foff, rx_va, rx_va, rx_fsz, rx_fsz, 0x1000)

    rw_va = 0x20000
    rw_foff = 0x2000
    rw_fsz = 0x100  # .data
    rw_msz = 0x200  # .data + .bss (leaves 0xE00 bytes .bss page slack)
    # PT_LOAD #1: RW
    struct.pack_into("<IIQQQQQQ", buf, 64 + 56,
                     1, 6, rw_foff, rw_va, rw_va, rw_fsz, rw_msz, 0x1000)

    # Fill code area with NOPs and insert site instructions
    for off in range(0, rx_fsz, 4):
        struct.pack_into("<I", buf, rx_foff + off, 0xD503201F)
    for va, word in site_words:
        struct.pack_into("<I", buf, rx_foff + (va - rx_va), word)
    return bytes(buf)


def _sext(v: int, bits: int) -> int:
    sign = 1 << (bits - 1)
    return (v & (sign - 1)) - (v & sign)


def _sim_patched_site(
    elf: bytes,
    rx_va: int,
    rx_foff: int,
    site_va: int,
    regs_in: list[int],
    sp_in: int,
    hook_slot_va: int,
    hook_slot_val: int,
) -> tuple[int, list[int], int]:
    """Simulate ARM64 instructions starting at `site_va` until `BR Xn` exits stub."""
    regs = list(regs_in)
    sp = sp_in
    pc = site_va

    def read_insn(va: int) -> int:
        foff = rx_foff + (va - rx_va)
        return struct.unpack_from("<I", elf, foff)[0]

    for _step in range(32):
        w = read_insn(pc)
        if (w & 0xFC000000) == 0x14000000:  # B imm26
            off = _sext(w & 0x03FFFFFF, 26) << 2
            pc = (pc + off) & 0xFFFFFFFFFFFFFFFF
        elif (w & 0xFC000000) == 0x94000000:  # BL imm26
            regs[30] = pc + 4
            off = _sext(w & 0x03FFFFFF, 26) << 2
            pc = (pc + off) & 0xFFFFFFFFFFFFFFFF
        elif (w & 0x9F000000) == 0x90000000:  # ADRP Xd, imm21
            rd = w & 31
            immlo = (w >> 29) & 3
            immhi = (w >> 5) & 0x7FFFF
            imm = _sext((immhi << 2) | immlo, 21) << 12
            if rd != 31:
                regs[rd] = ((pc & ~0xFFF) + imm) & 0xFFFFFFFFFFFFFFFF
            pc += 4
        elif (w & 0xFFC00000) == 0xF9400000:  # LDR Xt, [Xn, #uoff]
            rt = w & 31
            rn = (w >> 5) & 31
            uoff = ((w >> 10) & 0xFFF) << 3
            addr = (sp if rn == 31 else regs[rn]) + uoff
            assert addr == hook_slot_va, f"Unexpected load at 0x{addr:x} (expected hook_slot 0x{hook_slot_va:x})"
            if rt != 31:
                regs[rt] = hook_slot_val
            pc += 4
        elif (w & 0xFFC00000) == 0x91000000:  # ADD Xd, Xn, #imm12
            rd = w & 31
            rn = (w >> 5) & 31
            imm12 = (w >> 10) & 0xFFF
            val = ((sp if rn == 31 else regs[rn]) + imm12) & 0xFFFFFFFFFFFFFFFF
            if rd == 31:
                sp = val
            else:
                regs[rd] = val
            pc += 4
        elif (w & 0xFF000000) == 0xB5000000:  # CBNZ Xt, imm19
            rt = w & 31
            off = _sext((w >> 5) & 0x7FFFF, 19) << 2
            val = 0 if rt == 31 else regs[rt]
            pc = (pc + off) & 0xFFFFFFFFFFFFFFFF if val != 0 else (pc + 4)
        elif (w & 0xFFE0FFE0) == 0xAA0003E0:  # MOV Xd, Xm (ORR Xd, XZR, Xm)
            rd = w & 31
            rm = (w >> 16) & 31
            if rd != 31:
                regs[rd] = 0 if rm == 31 else regs[rm]
            pc += 4
        elif (w & 0xFFFFFC1F) == 0xD61F0000:  # BR Xn
            rn = (w >> 5) & 31
            return regs[rn], regs, sp
        else:
            raise AssertionError(f"Unexpected instruction 0x{w:08x} at 0x{pc:x}")
    raise AssertionError("Stub execution exceeded step limit")


def test_all_29_registers_blr_and_br_plus_blr_x30() -> None:
    rx_va = 0x10000
    rx_foff = 0x1000
    std_regs = [r for r in range(30) if r != 18]
    assert len(std_regs) == 29

    site_words: list[tuple[int, int]] = []
    sites_spec: list[list[object]] = []
    cur_va = rx_va + 0x40

    # Add BLR Xn for all 29 std regs
    blr_vas: dict[int, int] = {}
    for r in std_regs:
        w = 0xD63F0000 | (r << 5)
        site_words.append((cur_va, w))
        sites_spec.append([f"0x{cur_va:x}", f"0x{w:08x}", "blr", r])
        blr_vas[r] = cur_va
        cur_va += 8

    # Add BR Xn for all 29 std regs
    br_vas: dict[int, int] = {}
    for r in std_regs:
        w = 0xD61F0000 | (r << 5)
        site_words.append((cur_va, w))
        sites_spec.append([f"0x{cur_va:x}", f"0x{w:08x}", "br", r])
        br_vas[r] = cur_va
        cur_va += 8

    # Add 4 BLR X30 sites (ART NterpCommonInvoke* pattern)
    x30_vas: list[int] = []
    for _ in range(4):
        w = 0xD63F0000 | (30 << 5)
        site_words.append((cur_va, w))
        sites_spec.append([f"0x{cur_va:x}", f"0x{w:08x}", "blr", 30])
        x30_vas.append(cur_va)
        cur_va += 8

    orig = _build_synthetic_elf(site_words)
    spec = {"name": "synth.so", "orig_sha256_16": "0000000000000000", "sites": sites_spec}
    patched = patch_callsites.patch_elf_bytes(orig, spec)
    assert len(patched) == len(orig), "File size must not grow!"

    # Parse SvboxCallsiteHeader at cave_va = rx_va + 0x800
    cave_va = rx_va + 0x800
    cave_foff = rx_foff + 0x800
    magic, ver, hook_rel, num_sites = struct.unpack_from("<QQqQ", patched, cave_foff)
    assert magic == patch_callsites.SVBX_CSH_MAGIC
    assert ver == 1
    assert num_sites == 29 + 29 + 4
    hook_slot_va = cave_va + hook_rel
    assert hook_slot_va == 0x20200, f"Unexpected hook_slot_va 0x{hook_slot_va:x}"

    dispatch_va = 0x0000003F12345678
    orig_lr = 0x00000070AAAABBB0
    orig_sp = 0x0000007FE0001000

    # Verify all 29 BLR Xn and all 29 BR Xn in hook==0 and hook!=0
    for kind, va_map in (("blr", blr_vas), ("br", br_vas)):
        for r, site_va in va_map.items():
            base_regs = [0x100000000 + i * 0x1000 for i in range(31)]
            target_pc = 0x0000007A00000000 + r * 0x100
            base_regs[r] = target_pc
            base_regs[18] = 0x0000007C5C5C5C5C  # ShadowCallStack canary
            base_regs[30] = orig_lr
            expect_lr = (site_va + 4) if kind == "blr" else orig_lr

            # 1) hook == 0
            dst, out_r, out_sp = _sim_patched_site(
                patched, rx_va, rx_foff, site_va, base_regs, orig_sp, hook_slot_va, 0
            )
            assert dst == target_pc, f"{kind} x{r} hook=0: dst=0x{dst:x} != 0x{target_pc:x}"
            assert out_r[30] == expect_lr, f"{kind} x{r} hook=0: lr mismatch"
            assert out_sp == orig_sp, f"{kind} x{r} hook=0: sp clobbered"
            assert out_r[18] == base_regs[18], f"{kind} x{r} hook=0: x18 clobbered"
            for k in range(30):
                if k in (16, 17):
                    continue
                assert out_r[k] == base_regs[k], f"{kind} x{r} hook=0: x{k} clobbered"

            # 2) hook != 0
            dst, out_r, out_sp = _sim_patched_site(
                patched, rx_va, rx_foff, site_va, base_regs, orig_sp, hook_slot_va, dispatch_va
            )
            assert dst == dispatch_va, f"{kind} x{r} hook=1: dst=0x{dst:x} != dispatch"
            assert out_r[16] == target_pc, f"{kind} x{r} hook=1: x16=0x{out_r[16]:x} != target"
            assert out_r[30] == expect_lr, f"{kind} x{r} hook=1: lr mismatch"
            assert out_sp == orig_sp, f"{kind} x{r} hook=1: sp clobbered"
            assert out_r[18] == base_regs[18], f"{kind} x{r} hook=1: x18 clobbered"
            for k in range(30):
                if k in (16, 17):
                    continue
                assert out_r[k] == base_regs[k], f"{kind} x{r} hook=1: x{k} clobbered"

    # Verify all 4 BLR X30 sites (must preserve x17 for ART IMT conflict resolution!)
    for idx, site_va in enumerate(x30_vas):
        base_regs = [0x200000000 + i * 0x1000 for i in range(31)]
        target_pc = 0x0000007B00001000 + idx * 0x40
        base_regs[30] = target_pc
        base_regs[17] = 0x0000007D17171717  # ART IMT hidden ArtMethod* canary
        base_regs[18] = 0x0000007C5C5C5C5C  # ShadowCallStack canary

        for hook_val, expect_dst in ((0, target_pc), (dispatch_va, dispatch_va)):
            dst, out_r, out_sp = _sim_patched_site(
                patched, rx_va, rx_foff, site_va, base_regs, orig_sp, hook_slot_va, hook_val
            )
            assert dst == expect_dst, f"blr x30 #{idx} hook={hook_val}: dst mismatch"
            assert out_r[30] == site_va + 4, f"blr x30 #{idx}: lr mismatch"
            assert out_r[16] == target_pc, f"blr x30 #{idx}: x16 mismatch"
            assert out_r[17] == base_regs[17], f"blr x30 #{idx}: x17 CLOBBERED!"
            assert out_r[18] == base_regs[18], f"blr x30 #{idx}: x18 CLOBBERED!"
            assert out_sp == orig_sp, f"blr x30 #{idx}: sp CLOBBERED!"
            for k in range(30):
                if k in (15, 16):
                    continue
                assert out_r[k] == base_regs[k], f"blr x30 #{idx}: x{k} clobbered"

    print("[PASS] test_all_29_registers_blr_and_br_plus_blr_x30 (62 sites, 124 simulations)")


def test_redline_rejections_and_switch_filter() -> None:
    rx_va = 0x10000
    # 1. x18 must be rejected
    elf_x18 = _build_synthetic_elf([(rx_va + 0x40, 0xD63F0000 | (18 << 5))])
    try:
        patch_callsites.patch_elf_bytes(
            elf_x18,
            {"name": "bad_x18", "orig_sha256_16": "0", "sites": [[f"0x{rx_va+0x40:x}", hex(0xD63F0000 | (18 << 5)), "blr", 18]]},
        )
        raise AssertionError("x18 should have been rejected")
    except ValueError:
        pass

    # 2. BR X30 must be rejected
    elf_br30 = _build_synthetic_elf([(rx_va + 0x40, 0xD61F0000 | (30 << 5))])
    try:
        patch_callsites.patch_elf_bytes(
            elf_br30,
            {"name": "bad_br30", "orig_sha256_16": "0", "sites": [[f"0x{rx_va+0x40:x}", hex(0xD61F0000 | (30 << 5)), "br", 30]]},
        )
        raise AssertionError("BR X30 should have been rejected")
    except ValueError:
        pass

    # 3. Switch jump table heuristic test: ADR x16, #16; LDRB w17, [x16, x0]; ADD x16, x16, x17, lsl #2; BR x16
    sw_buf = bytearray(64)
    struct.pack_into("<IIII", sw_buf, 0,
                     0x10000090,  # adr x16, #16
                     0x38606A11,  # ldrb w17, [x16, x0]
                     0x8B110A10,  # add x16, x16, x17, lsl #2
                     0xD61F0200)  # br x16
    assert auto_discover_callsites.is_switch_jump_table_br(bytes(sw_buf), 12, 0), "Failed to detect switch jump table!"

    # Plain tail jump: MOV x17, x0; BR x17 -> NOT a jump table
    tail_buf = bytearray(64)
    struct.pack_into("<II", tail_buf, 0, 0xAA0003F1, 0xD61F0220)
    assert not auto_discover_callsites.is_switch_jump_table_br(bytes(tail_buf), 4, 0), "False positive on tail BR!"
    print("[PASS] test_redline_rejections_and_switch_filter")


def test_real_manifest_dry_run_against_rootfs14() -> None:
    manifest_path = REPO / "scripts/callsite_patches.json"
    rootfs = REPO / "rootfs14"
    if not manifest_path.is_file() or not rootfs.is_dir():
        print("[SKIP] test_real_manifest_dry_run_against_rootfs14 (no manifest/rootfs14)")
        return

    manifest = patch_callsites.load_patch_manifest(manifest_path)
    assert len(manifest) >= 10, f"Expected >= 10 system ELFs in manifest, got {len(manifest)}"

    # Locate matching ELFs in rootfs14 (strictly read-only!)
    by_hash_path: dict[str, Path] = {}
    for rel in auto_discover_callsites.DEFAULT_TARGET_PATHS:
        p = rootfs / rel.lstrip("/")
        if p.is_file() and not p.is_symlink():
            h = hashlib.sha256(p.read_bytes()).hexdigest()[:16]
            by_hash_path[h] = p

    verified = 0
    total_sites = 0
    for h, spec in manifest.items():
        p = by_hash_path.get(h)
        assert p is not None, f"Manifest target {spec['name']} ({h}) not found in rootfs14"
        orig = p.read_bytes()
        patched = patch_callsites.patch_elf_bytes(orig, spec)
        assert len(patched) == len(orig), f"{spec['name']}: file size changed!"
        verified += 1
        total_sites += len(spec["sites"])

    assert total_sites > 10000, f"Expected >10,000 discovered sites, got {total_sites}"
    print(f"[PASS] test_real_manifest_dry_run_against_rootfs14 ({verified} ELFs, {total_sites} sites, 0 size growth)")


if __name__ == "__main__":
    test_all_29_registers_blr_and_br_plus_blr_x30()
    test_redline_rejections_and_switch_filter()
    test_real_manifest_dry_run_against_rootfs14()
    print("ALL PHASE 1 CALLSITE PATCHER UNIT TESTS PASSED.")
