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
import subprocess
import sys
import time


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
        suffix = " force" if args.force else ""
        trig = f"compile-all{suffix}" if args.all else f"compile-pkg {args.pkg}{suffix}"
        if not send_trigger_cmd(trig, args.serial):
            sys.exit(1)
        print(f"[OK] Background AOT compilation triggered: '{trig}' (runs asynchronously even when app is in background)")
        if args.art_warmup and args.pkg:
            run_art_verify_warmup(args.pkg, args.serial)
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
