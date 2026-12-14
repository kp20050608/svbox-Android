#!/usr/bin/env python3
"""Build, audit, and pack a side-by-side local 2in1 test build of the 0-ACL Phone app.

Differences from production entry-phone + android14_core-phone:
  1. bundleName = org.svbox.android.phonetest (coexists with org.svbox.android on PC)
  2. App/Ability label = "SVBox 手机测试" / "SVBox Phone Test"
  3. deviceTypes = ["phone", "2in1"] (adds 2in1 so it installs natively on HAD-W32)
  4. android14_core deliveryWithInstall = true (installed alongside entry)
  5. Everything else (ZERO sensitive ACLs, no WCM, no FORT, -DSVBOX_PHONE_TARGET=1,
     1376 signed ARM64 ELFs in android14_core HSP) is 100% identical to commercial Phone.

Usage:
  python3 scripts/build-phone-local-2in1.py [--build-mode release|debug]
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import tempfile
import zipfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HAP_DIR = os.path.join(REPO, "hap")
OUT_DIR = os.path.join(REPO, "release-out")
CLT = "/data/service/hnp/hmos-clt.org/hmos-clt_1.0.0"
PACK_TOOL = os.path.join(CLT, "sdk/default/openharmony/toolchains/lib/ohos_packing_tool")

EXPECTED_BUNDLE = "org.svbox.android.phonetest"
PHONE_FORBIDDEN_PERMS = {
    "ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY",
    "ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY",
    "ohos.permission.READ_WRITE_DOWNLOAD_DIRECTORY",
    "ohos.permission.READ_WRITE_DOCUMENTS_DIRECTORY",
    "ohos.permission.READ_WRITE_DESKTOP_DIRECTORY",
    "ohos.permission.READ_PASTEBOARD",
    "ohos.permission.WRITE_IMAGEVIDEO",
}


def read_version():
    app_json = os.path.join(HAP_DIR, "AppScope", "app.json5")
    with open(app_json, "r", encoding="utf-8") as f:
        txt = f.read()
    ver_name = re.search(r'"versionName"\s*:\s*"([^"]+)"', txt)
    ver_code = re.search(r'"versionCode"\s*:\s*(\d+)', txt)
    return (
        ver_name.group(1) if ver_name else "0.2.0",
        int(ver_code.group(1)) if ver_code else 1000200,
    )


def build_env():
    env = os.environ.copy()
    env["TMPDIR"] = "/tmp"
    env["DEVECO_SDK_HOME"] = os.path.join(CLT, "sdk")
    env["PATH"] = f"{CLT}/node/bin:{CLT}/ohpm/bin:{CLT}/hvigor/bin:" + env.get("PATH", "")
    return env


def run(cmd, cwd=None, env=None):
    subprocess.run(cmd, cwd=cwd, env=env, check=True)


def extract_module_json(pkg_path: str) -> dict:
    with zipfile.ZipFile(pkg_path, "r") as zf:
        return json.loads(zf.read("module.json").decode("utf-8"))


def build_pack_info(pkgs: list[tuple[str, str]]) -> dict:
    first = extract_module_json(pkgs[0][1])
    app = first["app"]
    summary_modules = []
    packages = []
    for pkg_name, pkg_path in pkgs:
        mj = extract_module_json(pkg_path)
        mod = mj["module"]
        ext = ".hsp" if mod.get("type") == "shared" else ".hap"
        summary_modules.append({
            "mainAbility": mod.get("mainElement", ""),
            "deviceType": mod.get("deviceTypes", []),
            "abilities": [
                {"name": ab["name"], "label": ab.get("label", "")}
                for ab in mod.get("abilities", [])
            ],
            "extensionAbilities": [
                {"name": ea["name"], "forms": []}
                for ea in mod.get("extensionAbilities", [])
            ],
            "distro": {
                "moduleType": mod.get("type", "entry"),
                "installationFree": mod.get("installationFree", False),
                "deliveryWithInstall": mod.get("deliveryWithInstall", True),
                "moduleName": mod.get("name", ""),
            },
            "apiVersion": {
                "compatible": app.get("minAPIVersion", 60100023),
                "releaseType": app.get("apiReleaseType", "Release"),
                "target": app.get("targetAPIVersion", 60200026),
            },
        })
        packages.append({
            "deviceType": mod.get("deviceTypes", []),
            "moduleType": mod.get("type", "entry"),
            "deliveryWithInstall": mod.get("deliveryWithInstall", True),
            "name": pkg_name,
        })
    return {
        "summary": {
            "app": {
                "bundleName": app["bundleName"],
                "bundleType": app.get("bundleType", "app"),
                "version": {
                    "code": app["versionCode"],
                    "name": app["versionName"],
                },
            },
            "modules": summary_modules,
        },
        "packages": packages,
    }


def audit_packages(hap_path: str, hsp_path: str, with_fort: bool = False, with_wcm: bool = False) -> None:
    tag = "+FORT+WCM(local-AB)" if (with_fort and with_wcm) else ("+WCM(local-AB)" if with_wcm else ("+FORT" if with_fort else "0-ACL"))
    print(f"\n==> Auditing phoneLocal {tag} 2in1 packages...")
    with zipfile.ZipFile(hap_path, "r") as zf:
        names = zf.namelist()
        assert not [n for n in names if "hnp" in n.lower()], "Unexpected HNP in entry HAP"
        mj = json.loads(zf.read("module.json").decode("utf-8"))
        app, mod = mj["app"], mj["module"]
        assert app["bundleName"] == EXPECTED_BUNDLE, f"bundleName={app['bundleName']}"
        assert mod["deviceTypes"] == ["phone", "2in1"], f"deviceTypes={mod['deviceTypes']}"
        perms = [p["name"] for p in mod.get("requestPermissions", [])]
        forbidden = set(PHONE_FORBIDDEN_PERMS)
        if with_fort:
            forbidden.discard("ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY")
            assert "ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY" in perms, "Missing FORT perm"
        if with_wcm:
            forbidden.discard("ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY")
            assert "ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY" in perms, "Missing WCM perm"
        leaked = sorted(set(perms) & forbidden)
        assert not leaked, f"Sensitive perms leaked: {leaked}"
        exts = [e.get("type") for e in mod.get("extensionAbilities", [])]
        assert "statusBarView" not in exts, "PC statusBarView leaked into phoneLocal"
        so = zf.read("libs/arm64-v8a/libentry.so")
        assert b"Phone HAP build target" in so, "Missing SVBOX_PHONE_TARGET marker in libentry.so"
        assert "libs/arm64-v8a/libsvbox_hybrid_bridge.so" in names, "Missing libsvbox_hybrid_bridge.so"
        assert "resources/rawfile/wasm_libs/libsvbox_wasm_codec.wasm" in names, "Missing L2-B wasm codec"
        print(
            f"    [PASS] entry-phoneLocal.hap: bundle={app['bundleName']} "
            f"deviceTypes={mod['deviceTypes']} perms={perms} "
            f"{tag} "
            f"size={os.path.getsize(hap_path):,}B"
        )

    with zipfile.ZipFile(hsp_path, "r") as zf:
        names = zf.namelist()
        mj = json.loads(zf.read("module.json").decode("utf-8"))
        app, mod = mj["app"], mj["module"]
        assert app["bundleName"] == EXPECTED_BUNDLE, f"HSP bundleName={app['bundleName']}"
        assert mod["deviceTypes"] == ["phone", "2in1"], f"HSP deviceTypes={mod['deviceTypes']}"
        assert mod.get("deliveryWithInstall") is True, "HSP must be deliveryWithInstall=true for local install"
        so_count = sum(1 for n in names if n.startswith("libs/arm64-v8a/libsva_") and n.endswith(".so"))
        assert so_count > 1000, f"Too few signed ELFs in HSP: {so_count}"
        print(
            f"    [PASS] android14_core-phoneLocal.hsp: bundle={app['bundleName']} "
            f"deviceTypes={mod['deviceTypes']} deliveryWithInstall=True signedELFs={so_count} "
            f"size={os.path.getsize(hsp_path):,}B"
        )


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--build-mode", choices=["release", "debug"], default="release")
    ap.add_argument("--skip-build", action="store_true", help="Reuse already-built phoneLocal HAP/HSP")
    ap.add_argument("--skip-hsp", action="store_true", help="Skip rebuilding android14_core HSP when unchanged")
    ap.add_argument("--with-fort", action="store_true", help="Opt-in local FORT ACL test build (0-WCM + FORT)")
    ap.add_argument("--with-wcm", action="store_true", help="Opt-in local 2in1 WCM A/B switcher build (adds WCM toggle for testing)")
    args = ap.parse_args()

    ver_name, ver_code = read_version()
    env = build_env()
    if args.with_fort:
        env["SVBOX_PHONE_ADD_FORT"] = "1"
    if args.with_wcm:
        env["SVBOX_PHONE_ADD_WCM"] = "1"

    if not args.skip_build:
        stale_dirs = [os.path.join(HAP_DIR, "entry", "build", "phoneLocal", "outputs")]
        if not args.skip_hsp:
            stale_dirs.append(os.path.join(HAP_DIR, "android14_core", "build", "phoneLocal", "outputs"))
        for stale in stale_dirs:
            if os.path.exists(stale):
                shutil.rmtree(stale)

        print(f"==> [1/2] Building entry@phone (product=phoneLocal, buildMode={args.build_mode})...")
        run(
            [
                "hvigorw", "assembleHap", "--mode", "module",
                "-p", "module=entry@phone",
                "-p", "product=phoneLocal",
                "-p", f"buildMode={args.build_mode}",
                "--no-daemon",
            ],
            cwd=HAP_DIR,
            env=env,
        )

        if not args.skip_hsp:
            print(f"==> [2/2] Building android14_core@phone (product=phoneLocal, buildMode={args.build_mode})...")
            run(
                [
                    "hvigorw", "assembleHsp", "--mode", "module",
                    "-p", "module=android14_core@phone",
                    "-p", "product=phoneLocal",
                    "-p", f"buildMode={args.build_mode}",
                    "--no-daemon",
                ],
                cwd=HAP_DIR,
                env=env,
            )

    built_hap = os.path.join(HAP_DIR, "entry", "build", "phoneLocal", "outputs", "phone", "entry-phone-unsigned.hap")
    built_hsp = os.path.join(HAP_DIR, "android14_core", "build", "phoneLocal", "outputs", "phone", "android14_core-phone-unsigned.hsp")
    if not os.path.isfile(built_hap):
        raise FileNotFoundError(f"Missing built HAP: {built_hap}")
    if not os.path.isfile(built_hsp):
        raise FileNotFoundError(f"Missing built HSP: {built_hsp}")

    audit_packages(built_hap, built_hsp, with_fort=args.with_fort, with_wcm=args.with_wcm)

    local_out_dir = os.path.join(OUT_DIR, f"v{ver_name}", "local-2in1")
    os.makedirs(local_out_dir, exist_ok=True)
    suffix = ("-fort" if args.with_fort else "") + ("-wcm" if args.with_wcm else "")
    out_hap = os.path.join(local_out_dir, f"svbox-Android-phoneLocal{suffix}-entry-{ver_name}-{ver_code}-{args.build_mode}-unsigned.hap")
    out_hsp = os.path.join(local_out_dir, f"svbox-Android-phoneLocal{suffix}-android14-core-{ver_name}-{ver_code}-{args.build_mode}-unsigned.hsp")
    out_app = os.path.join(local_out_dir, f"svbox-Android-phoneLocal{suffix}-{ver_name}-{ver_code}-{args.build_mode}-unsigned.app")
    shutil.copy2(built_hap, out_hap)
    shutil.copy2(built_hsp, out_hsp)

    with tempfile.TemporaryDirectory(dir="/tmp", prefix="svbox_phone_local_") as td:
        s_hap = os.path.join(td, "entry-phone.hap")
        s_hsp = os.path.join(td, "android14_core-phone.hsp")
        shutil.copy2(out_hap, s_hap)
        shutil.copy2(out_hsp, s_hsp)
        pack_info_path = os.path.join(td, "pack.info")
        with open(pack_info_path, "w", encoding="utf-8") as f:
            json.dump(build_pack_info([("entry-phone", out_hap), ("android14_core-phone", out_hsp)]), f, indent="\t")
        run([
            PACK_TOOL,
            "pack",
            "--mode", "app",
            "--hap-path", s_hap,
            "--hsp-path", s_hsp,
            "--pack-info-path", pack_info_path,
            "--out-path", out_app,
            "--force", "true",
        ], env=env)

    print("\n=== PHONE LOCAL 2IN1 TEST PACKAGES READY ===")
    print(f"  Bundle : {EXPECTED_BUNDLE} (SVBox 手机测试 / 0 sensitive ACL)")
    print(f"  HAP    : {out_hap} ({os.path.getsize(out_hap):,} bytes)")
    print(f"  HSP    : {out_hsp} ({os.path.getsize(out_hsp):,} bytes)")
    print(f"  APP    : {out_app} ({os.path.getsize(out_app):,} bytes)")


if __name__ == "__main__":
    main()
