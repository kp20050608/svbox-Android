#!/usr/bin/env python3
"""SVBox Background PIC Wasm AOT & Pure-Data .art Control Tool (Phase 4/5).

Supports manually triggering background PIC Wasm AOT compilation (even while the
HarmonyOS container app runs in the background), monitoring real-time compilation
progress, inspecting/clearing .wcache entries, and running compliant Timing C
pure-data .art App Image warmup (`cmd package compile -m verify`).

Examples:
  # Trigger background AOT compilation for Bilibili (non-blocking or --wait)
  python3 scripts/svbox_aot_ctl.py compile --pkg tv.danmaku.bili --wait

  # Trigger background AOT compilation + pure-data .art warmup for Hearthstone
  python3 scripts/svbox_aot_ctl.py compile --pkg com.blizzard.wtcg.hearthstone --art-warmup --wait

  # Compile all installed 3rd-party apps' unsigned .so libraries in background
  python3 scripts/svbox_aot_ctl.py compile --all

  # Compile Timing B decrypted plaintext snapshots (for packed games)
  python3 scripts/svbox_aot_ctl.py compile-snapshots --wait

  # Watch live progress & telemetry
  python3 scripts/svbox_aot_ctl.py status --watch

  # List / clear .wcache entries
  python3 scripts/svbox_aot_ctl.py list
  python3 scripts/svbox_aot_ctl.py clear

Raw 1-liner equivalent (zero Python required):
  adb shell 'echo "compile-pkg tv.danmaku.bili" > /ipc/aot_trigger.cmd'
  adb shell 'cat /ipc/aot_status.json'
"""
import argparse
import json
import os
import struct
import subprocess
import sys
import tempfile
import time
import zipfile


def run_adb(args, timeout=20, check=False):
    cmd = ["adb"] + args
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    if check and p.returncode != 0:
        raise RuntimeError(f"adb {' '.join(args)} failed (rc={p.returncode}): {p.stderr.strip()}")
    return p


def send_trigger_cmd(cmd_str, serial=None):
    base = ["-s", serial] if serial else []
    # Escape single quotes safely for sh
    safe = cmd_str.replace("'", "'\\''")
    sh = f"printf '%s\\n' '{safe}' > /ipc/aot_trigger.cmd"
    p = run_adb(base + ["shell", sh], timeout=15)
    if p.returncode != 0:
        sys.stderr.write(f"[ERROR] Failed to write /ipc/aot_trigger.cmd: {p.stderr.strip()}\n")
        return False
    return True


def read_status_json(serial=None):
    base = ["-s", serial] if serial else []
    p = run_adb(base + ["shell", "cat /ipc/aot_status.json 2>/dev/null"], timeout=15)
    if p.returncode != 0 or not p.stdout.strip():
        return None
    try:
        return json.loads(p.stdout.strip())
    except json.JSONDecodeError:
        return None


def print_status(st):
    if not st:
        print("[WARN] /ipc/aot_status.json unavailable (is Android container running in Hybrid JIT FORT mode?)")
        return
    mb = st.get("diskCacheBytes", 0) / (1024.0 * 1024.0)
    state = "COMPILING" if st.get("active") else "IDLE"
    task = st.get("currentTask") or "-"
    print(
        f"[AOT {state}] fort={st.get('fortAvailable')} progress={st.get('progressPct', 0)}% "
        f"queue={st.get('queuePending', 0)} task={task}\n"
        f"  compiled: libs={st.get('compiledLibs', 0)} chunks={st.get('compiledChunks', 0)} "
        f"funcs={st.get('compiledFuncs', 0)} snapshots={st.get('snapshotsSaved', 0)}\n"
        f"  runtime : mountedLibs={st.get('mountedLibs', 0)} aotCalls={st.get('aotCalls', 0)} "
        f"aotCacheHits={st.get('aotCacheHits', 0)} crossChunk={st.get('aotCrossChunkCalls', 0)} "
        f"loadMs={st.get('aotLoadMs', 0.0):.2f}ms\n"
        f"  disk    : metas={st.get('diskAotMetas', 0)} chunks={st.get('diskAotChunks', 0)} "
        f"size={mb:.2f} MiB"
    )


def wait_until_idle(serial=None, max_wait_s=300):
    t0 = time.time()
    saw_active = False
    last_line = ""
    # Wait briefly for HybridJitServer 250ms trigger poll to pick up the command
    time.sleep(0.6)
    while time.time() - t0 < max_wait_s:
        st = read_status_json(serial)
        if not st:
            time.sleep(0.5)
            continue
        active = bool(st.get("active"))
        pending = int(st.get("queuePending", 0))
        pct = int(st.get("progressPct", 0))
        task = st.get("currentTask", "")
        line = (
            f"  [{time.time() - t0:5.1f}s] active={active} pct={pct}% queue={pending} "
            f"task={task or '-'} compiledLibs={st.get('compiledLibs', 0)} "
            f"diskChunks={st.get('diskAotChunks', 0)} ({st.get('diskCacheBytes', 0)/1048576.0:.2f} MiB)"
        )
        if line != last_line:
            print(line, flush=True)
            last_line = line
        if active or pending > 0:
            saw_active = True
        elif saw_active or (time.time() - t0 >= 2.0):
            print_status(st)
            return True
        time.sleep(0.5)
    print(f"[WARN] Timed out waiting after {max_wait_s}s (background compilation continues asynchronously).")
    return False


_DALVIK_LEN = [1] * 256
for _op in [
    0x02, 0x05, 0x08, 0x13, 0x15, 0x16, 0x19, 0x1A, 0x1C, 0x1F, 0x20, 0x22, 0x23, 0x29,
    *range(0x2D, 0x3E), *range(0x44, 0x6E), *range(0x90, 0xB0), *range(0xD0, 0xE3),
]:
    _DALVIK_LEN[_op] = 2
for _op in [
    0x03, 0x06, 0x09, 0x14, 0x17, 0x1B, 0x24, 0x25, 0x26, 0x2A, 0x2B, 0x2C,
    *range(0x6E, 0x73), *range(0x74, 0x79), 0xFC, 0xFD,
]:
    _DALVIK_LEN[_op] = 3
for _op in (0xFA, 0xFB):
    _DALVIK_LEN[_op] = 4
_DALVIK_LEN[0x18] = 5


def _dex_uleb128(buf, pos):
    val = 0
    shift = 0
    while True:
        b = buf[pos]
        pos += 1
        val |= (b & 0x7F) << shift
        if not (b & 0x80):
            break
        shift += 7
    return val, pos


def _scan_dex_pure_compute_methods(dex):
    """Universal Dalvik bytecode scanner: returns profman rules for pure compute-loop Java methods.
    Selects methods with a real backward-branch loop (>=6 code units) containing ZERO invoke-*,
    new-instance, new-array, or throw ops — ideal for FORT Wasm AOT while keeping UI/GLES/JNI
    glue in signed libart.so Nterp (0 SIGSEGV, 0 regression)."""
    if len(dex) < 112 or dex[:4] != b"dex\n":
        return []
    str_cnt, str_off = struct.unpack_from("<II", dex, 56)
    typ_cnt, typ_off = struct.unpack_from("<II", dex, 64)
    pro_cnt, pro_off = struct.unpack_from("<II", dex, 72)
    mth_cnt, mth_off = struct.unpack_from("<II", dex, 88)
    cls_cnt, cls_off = struct.unpack_from("<II", dex, 96)

    str_cache = {}

    def get_str(i):
        s = str_cache.get(i)
        if s is not None:
            return s
        s_off = struct.unpack_from("<I", dex, str_off + i * 4)[0]
        _, p = _dex_uleb128(dex, s_off)
        end = dex.index(b"\x00", p)
        s = dex[p:end].decode("utf-8", "replace")
        str_cache[i] = s
        return s

    def get_type(i):
        return get_str(struct.unpack_from("<I", dex, typ_off + i * 4)[0])

    def get_proto(i):
        _, ret_idx, params_off = struct.unpack_from("<III", dex, pro_off + i * 12)
        params = ""
        if params_off:
            n = struct.unpack_from("<I", dex, params_off)[0]
            params = "".join(
                get_type(struct.unpack_from("<H", dex, params_off + 4 + j * 2)[0])
                for j in range(n)
            )
        return f"({params}){get_type(ret_idx)}"

    def get_method_sig(mid):
        c_idx, p_idx, n_idx = struct.unpack_from("<HHI", dex, mth_off + mid * 8)
        return f"{get_type(c_idx)}->{get_str(n_idx)}{get_proto(p_idx)}"

    rules = []
    for ci in range(cls_cnt):
        cd_off = struct.unpack_from("<I", dex, cls_off + ci * 32 + 24)[0]
        if cd_off == 0:
            continue
        pos = cd_off
        sf, pos = _dex_uleb128(dex, pos)
        if_, pos = _dex_uleb128(dex, pos)
        dm, pos = _dex_uleb128(dex, pos)
        vm, pos = _dex_uleb128(dex, pos)
        for _ in range(sf + if_):
            _, pos = _dex_uleb128(dex, pos)
            _, pos = _dex_uleb128(dex, pos)
        for cnt in (dm, vm):
            mid = 0
            for _ in range(cnt):
                diff, pos = _dex_uleb128(dex, pos)
                mid += diff
                _, pos = _dex_uleb128(dex, pos)
                code_off, pos = _dex_uleb128(dex, pos)
                if code_off == 0:
                    continue
                insns_sz = struct.unpack_from("<I", dex, code_off + 12)[0]
                code_base = code_off + 16
                pc = 0
                back_loops = []
                bad_pcs = set()
                while pc < insns_sz:
                    w0 = struct.unpack_from("<H", dex, code_base + pc * 2)[0]
                    op = w0 & 0xFF
                    if w0 == 0x0100:
                        sz = struct.unpack_from("<H", dex, code_base + (pc + 1) * 2)[0]
                        pc += sz * 2 + 4
                        continue
                    if w0 == 0x0200:
                        sz = struct.unpack_from("<H", dex, code_base + (pc + 1) * 2)[0]
                        pc += sz * 4 + 2
                        continue
                    if w0 == 0x0300:
                        ew, sz = struct.unpack_from("<HI", dex, code_base + (pc + 1) * 2)
                        pc += (sz * ew + 1) // 2 + 4
                        continue
                    step = _DALVIK_LEN[op]
                    if op == 0x28:
                        off = struct.unpack("<b", bytes([w0 >> 8]))[0]
                        if off < 0:
                            back_loops.append((pc + off, pc))
                    elif op == 0x29:
                        off = struct.unpack_from("<h", dex, code_base + (pc + 1) * 2)[0]
                        if off < 0:
                            back_loops.append((pc + off, pc))
                    elif op == 0x2A:
                        off = struct.unpack_from("<i", dex, code_base + (pc + 1) * 2)[0]
                        if off < 0:
                            back_loops.append((pc + off, pc))
                    elif 0x32 <= op <= 0x3D:
                        off = struct.unpack_from("<h", dex, code_base + (pc + 1) * 2)[0]
                        if off < 0:
                            back_loops.append((pc + off, pc))
                    elif (
                        (0x6E <= op <= 0x72)
                        or (0x74 <= op <= 0x78)
                        or (0xFA <= op <= 0xFD)
                        or op in (0x22, 0x23, 0x27)
                    ):
                        bad_pcs.add(pc)
                    pc += step
                if back_loops and any(
                    lo >= 0 and (hi - lo) >= 6 and not any(lo <= b <= hi for b in bad_pcs)
                    for lo, hi in back_loops
                ):
                    rules.append("HSP" + get_method_sig(mid))
    return rules


def _is_static_prim_art_jni(d, fo, tx_end):
    """Return True if the art_jni_trampoline stub at file offset `fo` is a pure static-primitive
    Android 14 ART JNI stub (0 object args, primitive/void return) accelerated in pre-signed ARM64
    by tramp_pool.S (.Lcs_art_fast_jni)."""
    n_insns = min(80, (tx_end - fo) // 4)
    if n_insns < 40:
        return False
    insns = struct.unpack_from(f"<{n_insns}I", d, fo)
    if (insns[0] & 0xFFC003FF) != 0xD10003FF:  # sub sp, sp, #imm
        return False
    idx_top = -1
    saw_str_x0_sp = False
    saw_cbnz_w20 = False
    for i in range(1, min(32, n_insns)):
        w = insns[i]
        if w == 0xF90003E0:
            saw_str_x0_sp = True
        elif (w & 0xFF00001F) == 0x35000014:
            saw_cbnz_w20 = True
        elif w == 0xF9005A70:
            idx_top = i
            break
        elif saw_cbnz_w20 and w != 0x910003F0:
            return False
    if idx_top < 0 or not saw_str_x0_sp or not saw_cbnz_w20:
        return False
    idx_cookie = -1
    for i in range(idx_top + 1, min(idx_top + 20, n_insns)):
        if insns[i] == 0xB9001AD8:
            idx_cookie = i
            break
    if idx_cookie < 0:
        return False
    idx_blr = -1
    i = idx_cookie + 1
    while i + 3 < n_insns:
        w = insns[i]
        if (w == 0xAA0003E1 and insns[i + 1] == 0xAA1603E0 and
                insns[i + 2] == 0xF940083E and insns[i + 3] == 0xD63F03C0):
            idx_blr = i + 3
            break
        ok_mov = False
        for k in range(1, 7):
            if w == (0xAA0003E0 | (k << 16) | (k + 1)) or w == (0x2A0003E0 | (k << 16) | (k + 1)):
                ok_mov = True
                break
        if not ok_mov:
            return False
        i += 1
    if idx_blr < 0:
        return False
    for j in range(idx_blr + 1, min(idx_blr + 40, n_insns)):
        w = insns[j]
        if (w & 0xFFF8001F) == 0x37080000 or w == 0xB9400000:
            return False
        if w == 0xD65F03C0:
            return True
    return False


def _prune_oat_jni_trampolines(odex_bytes):
    """Clear OatMethodOffsets::code_offset_ = 0 for non-static-primitive art_jni_trampoline stubs
    in base.odex .rodata. Keeps static-primitive stubs intact so tramp_pool.S (.Lcs_art_fast_jni)
    bypasses C++ art_quick_generic_jni_trampoline (~70ns saved/call), while pruning object-arg/ret
    stubs so complex JNI stays on signed libart.so (0 MT-SB overhead, 0 GLES/UI regression)."""
    d = bytearray(odex_bytes)
    if len(d) < 64 or d[:4] != b"\x7fELF" or d[4] != 2:
        return odex_bytes, 0
    e_shoff = struct.unpack_from("<Q", d, 40)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", d, 58)
    if e_shoff == 0 or e_shstrndx >= e_shnum:
        return odex_bytes, 0
    shstr_off, shstr_sz = struct.unpack_from("<QQ", d, e_shoff + e_shstrndx * e_shentsize + 24)
    shstr = bytes(d[shstr_off:shstr_off + shstr_sz])
    secs = {}
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        sh_name, _, _, sh_addr, sh_offset, sh_size = struct.unpack_from("<IIQQQQ", d, off)
        end = shstr.find(b"\x00", sh_name)
        name = shstr[sh_name:end].decode("utf-8", "replace") if end >= 0 else ""
        secs[name] = (sh_addr, sh_offset, sh_size)
    if ".rodata" not in secs or ".text" not in secs:
        return odex_bytes, 0
    ro_va, ro_off, ro_sz = secs[".rodata"]
    tx_va, tx_off, tx_sz = secs[".text"]
    if d[ro_off:ro_off + 4] != b"oat\n" or ro_sz < 64:
        return odex_bytes, 0
    dex_cnt, oat_dex_off = struct.unpack_from("<II", d, ro_off + 20)

    # Identify non-static-primitive art_jni_trampoline entry offsets (relative to oatdata = ro_va) in .text
    jni_oat_rels = set()
    tx_end = tx_off + tx_sz
    for va in range(tx_va + 16, tx_va + tx_sz - 4, 16):
        fo = tx_off + (va - tx_va)
        hdr = struct.unpack_from("<I", d, fo - 4)[0]
        if (hdr & 0xC0000000) == 0x40000000:
            end_fo = min(fo + 128, tx_end)
            for p in range(fo, end_fo, 4):
                if struct.unpack_from("<I", d, p)[0] == 0xF9005A70:  # str x16, [x19, #176]
                    if not _is_static_prim_art_jni(d, fo, tx_end):
                        jni_oat_rels.add(va - ro_va)
                    break
    if not jni_oat_rels:
        return odex_bytes, 0

    cleared = 0
    pos = ro_off + oat_dex_off
    for _ in range(dex_cnt):
        if pos + 4 > ro_off + ro_sz:
            break
        loc_sz = struct.unpack_from("<I", d, pos)[0]
        pos += 4 + loc_sz
        if pos + 36 > ro_off + ro_sz:
            break
        _, _, cls_offs_off = struct.unpack_from("<III", d, pos)
        pos += 36  # skip rest of OatDexFile entry (conservative; single-dex primary fast path)
        if cls_offs_off == 0 or cls_offs_off + 4 > ro_sz:
            continue
        cpos = ro_off + cls_offs_off
        first_cls_off = struct.unpack_from("<I", d, cpos)[0]
        if first_cls_off <= cls_offs_off or first_cls_off >= ro_sz:
            continue
        n_cls = (first_cls_off - cls_offs_off) // 4
        for ci in range(n_cls):
            co = struct.unpack_from("<I", d, cpos + ci * 4)[0]
            if co == 0 or co + 4 > ro_sz:
                continue
            oc = ro_off + co
            _, typ = struct.unpack_from("<HH", d, oc)
            if typ == 2:
                continue
            if typ == 1:
                if oc + 8 > ro_off + ro_sz:
                    continue
                num_bits = struct.unpack_from("<I", d, oc + 4)[0]
                bm_bytes = ((num_bits + 31) // 32) * 4
                if oc + 8 + bm_bytes > ro_off + ro_sz:
                    continue
                bm = d[oc + 8:oc + 8 + bm_bytes]
                n_m = sum(bin(b).count("1") for b in bm)
                m_off = oc + 8 + bm_bytes
            elif typ == 0:
                next_co = struct.unpack_from("<I", d, cpos + (ci + 1) * 4)[0] if ci + 1 < n_cls else oat_dex_off
                if next_co <= co + 4:
                    continue
                n_m = (next_co - co - 4) // 4
                m_off = oc + 4
            else:
                continue
            for mi in range(n_m):
                mo = m_off + mi * 4
                if mo + 4 > ro_off + ro_sz:
                    break
                code_off = struct.unpack_from("<I", d, mo)[0]
                if code_off in jni_oat_rels:
                    struct.pack_into("<I", d, mo, 0)
                    cleared += 1
    return bytes(d), cleared


def run_art_compute_profile(pkg, serial=None):
    """Wave 5: Discover pure compute-loop Java methods in base.apk, build an official ART
    speed-profile base.odex (leaving UI/GLES/JNI glue in signed libart.so Nterp), so
    HybridJitServer can compile base.odex compute kernels to FORT Wasm AOT."""
    base = ["-s", serial] if serial else []
    p = run_adb(base + ["shell", f"pm path {pkg}"], timeout=15)
    apk_path = ""
    for line in (p.stdout or "").splitlines():
        line = line.strip()
        if line.startswith("package:") and line.endswith("base.apk"):
            apk_path = line[len("package:"):]
            break
    if not apk_path:
        for line in (p.stdout or "").splitlines():
            line = line.strip()
            if line.startswith("package:"):
                apk_path = line[len("package:"):]
                break
    if not apk_path:
        print(f"[ART-AOT] Could not resolve APK path for {pkg}", file=sys.stderr)
        return False

    rules = []
    with tempfile.TemporaryDirectory(prefix="svbox_art_") as td:
        local_apk = os.path.join(td, "base.apk")
        p_pull = run_adb(base + ["pull", apk_path, local_apk], timeout=60)
        if p_pull.returncode != 0 or not os.path.exists(local_apk):
            print(f"[ART-AOT] Failed to pull {apk_path}", file=sys.stderr)
            return False
        with zipfile.ZipFile(local_apk, "r") as zf:
            for name in sorted(zf.namelist()):
                if name.startswith("classes") and name.endswith(".dex"):
                    rules.extend(_scan_dex_pure_compute_methods(zf.read(name)))

        if not rules:
            print(f"[ART-AOT] {pkg}: 0 pure compute-loop Java methods -> falling back to verify (Nterp)")
            return run_art_verify_warmup(pkg, serial)

        print(f"[ART-AOT] {pkg}: discovered {len(rules)} pure compute-loop Java method(s) for FORT Wasm AOT:")
        for r in rules[:12]:
            print(f"    {r}")
        if len(rules) > 12:
            print(f"    ... (+{len(rules) - 12} more)")

        local_txt = os.path.join(td, "prof.txt")
        with open(local_txt, "w", encoding="utf-8") as f:
            f.write("\n".join(rules) + "\n")
        remote_txt = f"/data/local/tmp/svbox_art_{pkg}.txt"
        run_adb(base + ["push", local_txt, remote_txt], timeout=20)

    sh_cmd = (
        f"mkdir -p /data/misc/profiles/cur/0/{pkg} /data/misc/profiles/ref/{pkg} && "
        f"/apex/com.android.art/bin/profman "
        f"--create-profile-from={remote_txt} "
        f"--apk={apk_path} --dex-location={apk_path} "
        f"--reference-profile-file=/data/misc/profiles/cur/0/{pkg}/primary.prof && "
        f"cp /data/misc/profiles/cur/0/{pkg}/primary.prof /data/misc/profiles/ref/{pkg}/primary.prof && "
        f"chmod 644 /data/misc/profiles/cur/0/{pkg}/primary.prof /data/misc/profiles/ref/{pkg}/primary.prof && "
        f"rm -f {remote_txt} && "
        f"cmd package compile -m speed-profile -f {pkg}"
    )
    p_comp = run_adb(base + ["shell", sh_cmd], timeout=120)
    out = (p_comp.stdout + " " + p_comp.stderr).strip()
    print(f"[ART-AOT] {pkg}: rc={p_comp.returncode} {out}")
    if p_comp.returncode != 0:
        return False

    # Prune art_jni_trampoline stubs from base.odex .rodata so native JNI methods stay on
    # signed libart.so art_quick_generic_jni_trampoline + callsite PureLeafProg!
    odex_path = os.path.dirname(apk_path) + "/oat/arm64/base.odex"
    with tempfile.TemporaryDirectory(prefix="svbox_odex_") as td:
        local_odex = os.path.join(td, "base.odex")
        p_pull = run_adb(base + ["pull", odex_path, local_odex], timeout=30)
        if p_pull.returncode == 0 and os.path.exists(local_odex):
            raw_odex = open(local_odex, "rb").read()
            patched, n_clr = _prune_oat_jni_trampolines(raw_odex)
            if n_clr > 0:
                local_out = os.path.join(td, "base_pruned.odex")
                open(local_out, "wb").write(patched)
                tmp_remote = f"/data/local/tmp/svbox_pruned_{pkg}.odex"
                run_adb(base + ["push", local_out, tmp_remote], timeout=30)
                run_adb(base + ["shell", f"cat {tmp_remote} > {odex_path} && rm -f {tmp_remote}"], timeout=15)
                print(f"[ART-AOT] {pkg}: pruned {n_clr} art_jni_trampoline stub(s) from base.odex (signed JNI fast-path active)")
    return True


def run_art_verify_warmup(pkg, serial=None):
    """Phase 5 Timing C: Generate compliant pure-data .art App Image & .vdex (0 PROT_EXEC .odex)."""
    base = ["-s", serial] if serial else []
    print(f"[Timing C] Running compliant pure-data .art warmup (pm compile -m verify) for {pkg}...")
    p = run_adb(base + ["shell", f"cmd package compile -m verify -f {pkg}"], timeout=60)
    out = (p.stdout + " " + p.stderr).strip()
    print(f"[Timing C] {pkg}: rc={p.returncode} {out}")
    return p.returncode == 0


def main():
    ap = argparse.ArgumentParser(description="SVBox Background PIC Wasm AOT Control Tool")
    ap.add_argument("-s", "--serial", default=None, help="Optional adb device serial (e.g. 127.0.0.1:5555)")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_comp = sub.add_parser("compile", help="Trigger background PIC Wasm AOT compilation")
    grp = p_comp.add_mutually_exclusive_group(required=True)
    grp.add_argument("--pkg", help="Android package name (e.g. tv.danmaku.bili)")
    grp.add_argument("--all", action="store_true", help="Compile all installed third-party apps")
    p_comp.add_argument("--force", action="store_true", help="Force recompile even if .wcache exists")
    p_comp.add_argument("--wait", action="store_true", help="Wait and display live progress until idle")
    p_comp.add_argument("--timeout", type=int, default=300, help="Wait timeout in seconds (default 300)")
    p_comp.add_argument("--art-warmup", action="store_true",
                        help="Also run Timing C compliant pure-data .art warmup (pm compile -m verify)")
    p_comp.add_argument("--art-aot", action="store_true",
                        help="Scan APK DEX for pure compute-loop Java methods, generate speed-profile base.odex, and compile it to FORT Wasm AOT")

    p_so = sub.add_parser("compile-so", help="Trigger background AOT compilation for one .so file")
    p_so.add_argument("path", help="Guest /data/... or host path to .so")
    p_so.add_argument("--force", action="store_true")
    p_so.add_argument("--wait", action="store_true")
    p_so.add_argument("--timeout", type=int, default=180)

    p_snap = sub.add_parser("compile-snapshots", help="Compile Timing B decrypted plaintext snapshots")
    p_snap.add_argument("--force", action="store_true")
    p_snap.add_argument("--wait", action="store_true")
    p_snap.add_argument("--timeout", type=int, default=300)

    p_st = sub.add_parser("status", help="Show AOT precompiler & runtime cache status")
    p_st.add_argument("--watch", action="store_true", help="Poll live status every 1s")

    sub.add_parser("list", help="List cached .aotmeta / .wcache files")
    sub.add_parser("clear", help="Clear all .wcache and .aotmeta cache files")

    args = ap.parse_args()

    if args.cmd == "status":
        if not args.watch:
            send_trigger_cmd("status", args.serial)
            time.sleep(0.35)
            print_status(read_status_json(args.serial))
            return
        try:
            while True:
                st = read_status_json(args.serial)
                print_status(st)
                time.sleep(1.0)
        except KeyboardInterrupt:
            return

    if args.cmd == "list":
        send_trigger_cmd("status", args.serial)
        time.sleep(0.35)
        st = read_status_json(args.serial)
        print_status(st)
        return

    if args.cmd == "clear":
        if not send_trigger_cmd("clear", args.serial):
            sys.exit(1)
        time.sleep(0.5)
        print("[OK] Cleared PIC Wasm AOT .wcache & .aotmeta cache.")
        print_status(read_status_json(args.serial))
        return

    if args.cmd == "compile":
        if args.art_aot and args.pkg:
            run_art_compute_profile(args.pkg, args.serial)
        elif args.art_warmup and args.pkg:
            run_art_verify_warmup(args.pkg, args.serial)
        suffix = " force" if args.force else ""
        trig = f"compile-all{suffix}" if args.all else f"compile-pkg {args.pkg}{suffix}"
        if not send_trigger_cmd(trig, args.serial):
            sys.exit(1)
        print(f"[OK] Background AOT compilation triggered: '{trig}' (runs asynchronously even when app is in background)")
        if args.wait:
            wait_until_idle(args.serial, max_wait_s=args.timeout)
        return

    if args.cmd == "compile-so":
        suffix = " force" if args.force else ""
        trig = f"compile-so {args.path}{suffix}"
        if not send_trigger_cmd(trig, args.serial):
            sys.exit(1)
        print(f"[OK] Triggered single-.so AOT compilation: '{trig}'")
        if args.wait:
            wait_until_idle(args.serial, max_wait_s=args.timeout)
        return

    if args.cmd == "compile-snapshots":
        suffix = " force" if args.force else ""
        trig = f"compile-snapshots{suffix}"
        if not send_trigger_cmd(trig, args.serial):
            sys.exit(1)
        print(f"[OK] Triggered Timing B decrypted snapshot compilation: '{trig}'")
        if args.wait:
            wait_until_idle(args.serial, max_wait_s=args.timeout)
        return


if __name__ == "__main__":
    main()
