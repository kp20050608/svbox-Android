#!/usr/bin/env python3
"""Build, pack, sign, and audit the unified multi-device Release .app for org.svbox.android.

Produces a single AppGallery Release .app containing disjoint device-targeted packages:
  1. entry-default.hap        : deviceTypes=["2in1", "tablet"], Tier 1 Native (WCM ACL)
  2. entry-phone.hap          : deviceTypes=["phone"], ZERO sensitive ACLs, Tier 1S Signed-HSP Native
  3. android14_core-phone.hsp : deviceTypes=["phone"], deliveryWithInstall=false, signed ARM64 ELFs

Usage:
  python3 scripts/build-unified-release-app.py [--skip-stage] [--skip-build]
"""
import argparse
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HAP_DIR = os.path.join(REPO, "hap")
SIGNING_DIR = os.path.join(REPO, "signing-release")
OUT_DIR = os.path.join(REPO, "release-out")
CLT = "/data/service/hnp/hmos-clt.org/hmos-clt_1.0.0"
SIGN_TOOL = os.path.join(CLT, "sdk/default/openharmony/toolchains/lib/hap-sign-tool")
PACK_TOOL = os.path.join(CLT, "sdk/default/openharmony/toolchains/lib/ohos_packing_tool")

PHONE_FORBIDDEN_PERMS = {
    "ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY",
    "ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY",
    "ohos.permission.READ_WRITE_DOWNLOAD_DIRECTORY",
    "ohos.permission.READ_WRITE_DOCUMENTS_DIRECTORY",
    "ohos.permission.READ_WRITE_DESKTOP_DIRECTORY",
    "ohos.permission.READ_PASTEBOARD",
    "ohos.permission.WRITE_IMAGEVIDEO",
}


def make_build_env(extra: dict | None = None) -> dict:
    env = os.environ.copy()
    # Explicitly strip any local-test override for clean release builds!
    for k in (
        "SVBOX_PHONE_LOCAL_PC_TEST",
        "SVBOX_PHONE_ADD_FORT",
        "SVBOX_ZERO_WCM_TEST",
        "SVBOX_PC_FORT_DEBUG",
        "SVBOX_HSP_DELIVERY_WITH_INSTALL",
    ):
        env.pop(k, None)
    env["TMPDIR"] = "/tmp"
    env["DEVECO_SDK_HOME"] = os.path.join(CLT, "sdk")
    env["PATH"] = f"{CLT}/node/bin:{CLT}/ohpm/bin:{CLT}/hvigor/bin:" + env.get("PATH", "")
    if extra:
        env.update(extra)
    return env


def read_app_meta():
    app_json = os.path.join(HAP_DIR, "AppScope", "app.json5")
    with open(app_json, "r", encoding="utf-8") as f:
        txt = f.read()
    bundle = re.search(r'"bundleName"\s*:\s*"([^"]+)"', txt)
    ver_name = re.search(r'"versionName"\s*:\s*"([^"]+)"', txt)
    ver_code = re.search(r'"versionCode"\s*:\s*(\d+)', txt)
    return (
        bundle.group(1) if bundle else "org.svbox.android",
        ver_name.group(1) if ver_name else "0.2.0",
        int(ver_code.group(1)) if ver_code else 1000200,
    )


def find_matching_release_profile(bundle_name: str):
    for path in sorted(glob.glob(os.path.join(SIGNING_DIR, "*.p7b"))):
        with open(path, "rb") as f:
            raw = f.read()
        s = raw.find(b'{"version-code"')
        if s < 0:
            s = raw.find(b'{"version-name"')
        if s < 0:
            continue
        dec = json.JSONDecoder()
        try:
            obj, _ = dec.raw_decode(raw[s:].decode("utf-8", errors="ignore"))
        except Exception:
            continue
        if obj.get("bundle-info", {}).get("bundle-name") == bundle_name and obj.get("type") == "release":
            return path, obj
    raise FileNotFoundError(f"No release .p7b matching bundle '{bundle_name}' in {SIGNING_DIR}")


def load_signing_material(bundle_name: str):
    cfg_path = os.path.join(SIGNING_DIR, "signing-config.json")
    with open(cfg_path, "r", encoding="utf-8") as f:
        cfg = json.load(f)
    profile_file, profile_json = find_matching_release_profile(bundle_name)
    cert_file = os.path.join(SIGNING_DIR, cfg["certFile"])
    if not os.path.exists(cert_file):
        for alt in ("发布证书.cer", "release.cer"):
            cand = os.path.join(SIGNING_DIR, alt)
            if os.path.exists(cand):
                cert_file = cand
                break
    return {
        "storeFile": os.path.join(SIGNING_DIR, cfg["storeFile"]),
        "certFile": cert_file,
        "profileFile": profile_file,
        "profileJson": profile_json,
        "keyAlias": cfg["keyAlias"],
        "signAlg": cfg.get("signAlg", "SHA256withECDSA"),
        "storePassword": cfg["storePassword"],
        "keyPassword": cfg["keyPassword"],
    }


def sign_package(mat: dict, in_file: str, out_file: str, is_hap_or_hsp: bool, compat_ver: int = 23):
    cmd = [
        SIGN_TOOL,
        "sign-app",
        "-mode", "localSign",
        "-keyAlias", mat["keyAlias"],
        "-keyPwd", mat["keyPassword"],
        "-appCertFile", mat["certFile"],
        "-profileFile", mat["profileFile"],
        "-profileSigned", "1",
        "-inForm", "zip",
        "-signAlg", mat["signAlg"],
        "-keystoreFile", mat["storeFile"],
        "-keystorePwd", mat["storePassword"],
        "-inFile", in_file,
        "-outFile", out_file,
    ]
    if is_hap_or_hsp:
        cmd += ["-signCode", "1", "-compatibleVersion", str(compat_ver)]
    else:
        cmd += ["-signCode", "0"]
    print(f"==> Signing {os.path.basename(in_file)} -> {os.path.basename(out_file)}")
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        sys.stderr.write(res.stdout + "\n" + res.stderr + "\n")
        raise RuntimeError(f"hap-sign-tool sign-app failed for {in_file}")


def verify_package(signed_file: str):
    with tempfile.TemporaryDirectory(dir="/tmp") as td:
        cmd = [
            SIGN_TOOL,
            "verify-app",
            "-inFile", signed_file,
            "-inForm", "zip",
            "-outCertChain", os.path.join(td, "chain.cer"),
            "-outProfile", os.path.join(td, "profile.p7b"),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            sys.stderr.write(res.stdout + "\n" + res.stderr + "\n")
            raise RuntimeError(f"hap-sign-tool verify-app failed for {signed_file}")
        print(f"    Verified signature OK: {os.path.basename(signed_file)}")


def read_module_json(pkg_path: str) -> dict:
    with zipfile.ZipFile(pkg_path, "r") as zf:
        return json.loads(zf.read("module.json").decode("utf-8"))


def build_module_summary(mod_json: dict) -> dict:
    app = mod_json["app"]
    mod = mod_json["module"]
    entry = {
        "deviceType": mod.get("deviceTypes", []),
        "distro": {
            "moduleType": mod.get("type", "entry"),
            "installationFree": bool(mod.get("installationFree", False)),
            "deliveryWithInstall": bool(mod.get("deliveryWithInstall", True)),
            "moduleName": mod.get("name", ""),
        },
        "apiVersion": {
            "compatible": int(app.get("minAPIVersion", 60100023)) % 1000,
            "releaseType": app.get("apiReleaseType", "Release"),
            "target": int(app.get("targetAPIVersion", 26)) % 1000,
        },
    }
    if mod.get("mainElement"):
        entry["mainAbility"] = mod["mainElement"]
    if mod.get("abilities"):
        entry["abilities"] = [
            {"name": a["name"], "label": a.get("label", "")}
            for a in mod["abilities"]
        ]
    if mod.get("extensionAbilities"):
        entry["extensionAbilities"] = [{"name": e["name"]} for e in mod["extensionAbilities"]]
    return entry


def build_pack_info(pkgs: list[tuple[str, str]]) -> dict:
    """pkgs: list of (package_stem_name, path_to_hap_or_hsp)"""
    first_mod = read_module_json(pkgs[0][1])
    app = first_mod["app"]
    modules = []
    packages = []
    for pkg_name, pkg_path in pkgs:
        mj = read_module_json(pkg_path)
        modules.append(build_module_summary(mj))
        mod = mj["module"]
        packages.append({
            "deviceType": mod.get("deviceTypes", []),
            "moduleType": mod.get("type", "entry"),
            "deliveryWithInstall": bool(mod.get("deliveryWithInstall", True)),
            "name": pkg_name,
        })
    return {
        "summary": {
            "app": {
                "bundleName": app["bundleName"],
                "bundleType": app.get("bundleType", "app"),
                "version": {
                    "code": int(app["versionCode"]),
                    "name": app["versionName"],
                },
            },
            "modules": modules,
        },
        "packages": packages,
    }


def audit_all(
    default_hap: str,
    phone_hap: str,
    phone_hsp: str,
    unified_app: str,
    expected_bundle: str,
    expected_ver_name: str,
    expected_ver_code: int,
    with_fort: bool = False,
):
    print("\n==> Running Comprehensive Multi-Device Release Audit...")

    # 1. entry-default.hap
    with zipfile.ZipFile(default_hap, "r") as zf:
        names = zf.namelist()
        if any("hnp" in n.lower() for n in names):
            raise RuntimeError("entry-default.hap contains HNP entries")
        mj = json.loads(zf.read("module.json").decode("utf-8"))
        app, mod = mj["app"], mj["module"]
        assert app["bundleName"] == expected_bundle, app["bundleName"]
        assert app["versionName"] == expected_ver_name, app["versionName"]
        assert int(app["versionCode"]) == expected_ver_code, app["versionCode"]
        assert int(app["minAPIVersion"]) % 1000 == 23, f"expected minAPI=23, got {app['minAPIVersion']}"
        assert set(mod["deviceTypes"]) == {"2in1", "tablet"}, mod["deviceTypes"]
        perms = [p["name"] for p in mod.get("requestPermissions", [])]
        assert "ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY" in perms
        assert "ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY" not in perms
        print(f"    [PASS] entry-default.hap: deviceTypes={mod['deviceTypes']} minAPI={app['minAPIVersion']}(23) perms={len(perms)} HNP=0 size={os.path.getsize(default_hap):,}B")

    # 2. entry-phone.hap (0-WCM; optional FORT ACL when with_fort=True)
    with zipfile.ZipFile(phone_hap, "r") as zf:
        names = zf.namelist()
        if any("hnp" in n.lower() for n in names):
            raise RuntimeError("entry-phone.hap contains HNP entries")
        mj = json.loads(zf.read("module.json").decode("utf-8"))
        app, mod = mj["app"], mj["module"]
        assert app["bundleName"] == expected_bundle
        assert app["versionName"] == expected_ver_name
        assert int(app["versionCode"]) == expected_ver_code
        assert int(app["minAPIVersion"]) % 1000 == 23, f"expected minAPI=23, got {app['minAPIVersion']}"
        assert mod["deviceTypes"] == ["phone"], mod["deviceTypes"]
        perms = [p["name"] for p in mod.get("requestPermissions", [])]
        forbidden = set(PHONE_FORBIDDEN_PERMS)
        if with_fort:
            forbidden.discard("ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY")
            if "ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY" not in perms:
                raise RuntimeError("entry-phone.hap missing requested FORT ACL")
        leaked = sorted(set(perms) & forbidden)
        if leaked:
            raise RuntimeError(f"Sensitive ACLs leaked into entry-phone.hap: {leaked}")
        exts = [e.get("type") for e in mod.get("extensionAbilities", [])]
        if "statusBarView" in exts:
            raise RuntimeError("statusBarView leaked into entry-phone.hap")
        so = zf.read("libs/arm64-v8a/libentry.so")
        for marker in (b"tier1s_signed_hsp", b"Phone HAP build target", b"svbox-touchscreen"):
            if marker not in so:
                raise RuntimeError(f"entry-phone libentry.so missing {marker!r}")
        acl_tag = "FORT=YES(0-WCM)" if with_fort else "ZERO_SENSITIVE_ACL=YES"
        print(f"    [PASS] entry-phone.hap  : deviceTypes={mod['deviceTypes']} minAPI={app['minAPIVersion']}(23) perms={perms} {acl_tag} HNP=0 size={os.path.getsize(phone_hap):,}B")

    # 3. android14_core-phone.hsp
    with zipfile.ZipFile(phone_hsp, "r") as zf:
        names = zf.namelist()
        mj = json.loads(zf.read("module.json").decode("utf-8"))
        app, mod = mj["app"], mj["module"]
        assert app["bundleName"] == expected_bundle
        assert app["versionName"] == expected_ver_name
        assert int(app["versionCode"]) == expected_ver_code
        assert int(app["minAPIVersion"]) % 1000 == 23
        assert mod["deviceTypes"] == ["phone"], mod["deviceTypes"]
        assert mod["type"] == "shared", mod["type"]
        assert mod.get("deliveryWithInstall") is False, f"Expected deliveryWithInstall=False, got {mod.get('deliveryWithInstall')}"
        so_count = sum(1 for n in names if n.startswith("libs/arm64-v8a/libsva_") and n.endswith(".so"))
        assert so_count > 1000, f"Too few signed ELFs in android14_core HSP: {so_count}"
        assert "resources/rawfile/signed_elf_manifest.tsv" in names
        print(f"    [PASS] android14_core   : deviceTypes={mod['deviceTypes']} deliveryWithInstall=false signedELFs={so_count} size={os.path.getsize(phone_hsp):,}B")

    # 4. Unified .app structure & disjointness
    with zipfile.ZipFile(unified_app, "r") as zf:
        names = set(zf.namelist())
        expected_entries = {"entry-default.hap", "entry-phone.hap", "android14_core-phone.hsp", "pack.info"}
        missing = expected_entries - names
        if missing:
            raise RuntimeError(f"Unified .app missing expected entries: {missing} (has {sorted(names)})")
        pi = json.loads(zf.read("pack.info").decode("utf-8"))
        entry_devs = []
        for p in pi["packages"]:
            if p["moduleType"] == "entry":
                entry_devs.append((p["name"], set(p["deviceType"])))
        assert len(entry_devs) == 2
        overlap = entry_devs[0][1] & entry_devs[1][1]
        if overlap:
            raise RuntimeError(f"Overlapping deviceTypes between entry HAPs: {overlap}")
        print(f"    [PASS] unified .app     : entries={sorted(names)} disjoint_entry_devices={entry_devs} size={os.path.getsize(unified_app):,}B")

    # 5. svbox purity check
    svbox_repo = os.path.join(os.path.dirname(REPO), "svbox")
    if os.path.isdir(svbox_repo):
        diff = subprocess.run(["git", "-C", svbox_repo, "diff"], capture_output=True, text=True).stdout
        hits = [
            line for line in diff.splitlines()
            if line.startswith("+") and not line.startswith("+++")
            and re.search(r"android|harmony|ohos|gms|gsf", line, re.I)
        ]
        if hits:
            raise RuntimeError(f"svbox repo purity violation: {hits[:5]}")
        print("    [PASS] svbox purity     : 0 Android/HarmonyOS references in git diff")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--skip-stage", action="store_true", help="Skip staging guest bundle & HSP ELFs")
    ap.add_argument("--skip-build", action="store_true", help="Reuse already-built unsigned HAP/HSPs")
    ap.add_argument("--skip-hsp", action="store_true", help="Skip rebuilding android14_core HSP when already built")
    ap.add_argument("--with-fort", action="store_true", help="Declare ALLOW_EXECUTABLE_FORT_MEMORY on entry@phone")
    args = ap.parse_args()

    bundle_name, ver_name, ver_code = read_app_meta()
    env = make_build_env({"SVBOX_PHONE_ADD_FORT": "1"} if args.with_fort else None)

    if not args.skip_stage:
        print("==> Staging guest bundle assets & signed HSP ELFs...")
        subprocess.run([sys.executable, os.path.join(REPO, "scripts", "stage_bundle_assets.py")], cwd=REPO, env=env, check=True)
        subprocess.run([sys.executable, os.path.join(REPO, "scripts", "stage-signed-hsp.py")], cwd=REPO, env=env, check=True)

    if not args.skip_build:
        stale_dirs = [
            os.path.join(HAP_DIR, "entry", "build", "default", "outputs"),
            os.path.join(HAP_DIR, "entry", "build", "phone", "outputs"),
        ]
        if not args.skip_hsp:
            stale_dirs.append(os.path.join(HAP_DIR, "android14_core", "build", "phone", "outputs"))
        for stale in stale_dirs:
            if os.path.exists(stale):
                shutil.rmtree(stale)

        print("==> [1/3] Building entry@default (PC/Tablet Release HAP)...")
        subprocess.run(
            ["hvigorw", "assembleHap", "--mode", "module", "-p", "module=entry@default", "-p", "product=default", "-p", "buildMode=release", "--no-daemon"],
            cwd=HAP_DIR, env=env, check=True,
        )

        phone_desc = "Phone +FORT (0-WCM) Release HAP" if args.with_fort else "Phone 0-ACL Release HAP"
        print(f"==> [2/3] Building entry@phone ({phone_desc})...")
        subprocess.run(
            ["hvigorw", "assembleHap", "--mode", "module", "-p", "module=entry@phone", "-p", "product=phone", "-p", "buildMode=release", "--no-daemon"],
            cwd=HAP_DIR, env=env, check=True,
        )

        if not args.skip_hsp:
            print("==> [3/3] Building android14_core@phone (Phone Signed-ELF Release HSP)...")
            subprocess.run(
                ["hvigorw", "assembleHsp", "--mode", "module", "-p", "module=android14_core@phone", "-p", "product=phone", "-p", "buildMode=release", "--no-daemon"],
                cwd=HAP_DIR, env=env, check=True,
            )

    default_hap = os.path.join(HAP_DIR, "entry", "build", "default", "outputs", "default", "entry-default-unsigned.hap")
    phone_hap = os.path.join(HAP_DIR, "entry", "build", "phone", "outputs", "phone", "entry-phone-unsigned.hap")
    phone_hsp = os.path.join(HAP_DIR, "android14_core", "build", "phone", "outputs", "phone", "android14_core-phone-unsigned.hsp")

    for p in (default_hap, phone_hap, phone_hsp):
        if not os.path.isfile(p):
            raise FileNotFoundError(f"Missing built package: {p}")

    ver_out_dir = os.path.join(OUT_DIR, f"v{ver_name}")
    os.makedirs(ver_out_dir, exist_ok=True)
    fort_tag = "-fort" if args.with_fort else ""
    unsigned_app = os.path.join(ver_out_dir, f"svbox-Android-unified{fort_tag}-{ver_name}-{ver_code}-release-unsigned.app")

    with tempfile.TemporaryDirectory(dir="/tmp", prefix="svbox_pack_") as td:
        # Copy with exact target names so ohos_packing_tool preserves entry names matching pack.info
        staged_default = os.path.join(td, "entry-default.hap")
        staged_phone = os.path.join(td, "entry-phone.hap")
        staged_hsp = os.path.join(td, "android14_core-phone.hsp")
        shutil.copy2(default_hap, staged_default)
        shutil.copy2(phone_hap, staged_phone)
        shutil.copy2(phone_hsp, staged_hsp)

        pack_info = build_pack_info([
            ("entry-default", default_hap),
            ("entry-phone", phone_hap),
            ("android14_core-phone", phone_hsp),
        ])
        pack_info_path = os.path.join(td, "pack.info")
        with open(pack_info_path, "w", encoding="utf-8") as f:
            json.dump(pack_info, f, indent="\t")

        print(f"==> Packing unified .app via ohos_packing_tool -> {os.path.basename(unsigned_app)}")
        cmd = [
            PACK_TOOL,
            "pack",
            "--mode", "app",
            "--hap-path", f"{staged_default},{staged_phone}",
            "--hsp-path", staged_hsp,
            "--pack-info-path", pack_info_path,
            "--out-path", unsigned_app,
            "--force", "true",
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            sys.stderr.write(res.stdout + "\n" + res.stderr + "\n")
            raise RuntimeError("ohos_packing_tool --mode app failed")

    audit_all(default_hap, phone_hap, phone_hsp, unsigned_app, bundle_name, ver_name, ver_code, with_fort=args.with_fort)

    mat = load_signing_material(bundle_name)
    signed_default_hap = os.path.join(ver_out_dir, f"svbox-Android-pc-tablet-{ver_name}-{ver_code}-release-signed.hap")
    signed_phone_hap = os.path.join(ver_out_dir, f"svbox-Android-phone{fort_tag}-{ver_name}-{ver_code}-release-signed.hap")
    signed_phone_hsp = os.path.join(ver_out_dir, f"svbox-Android-android14-core-{ver_name}-{ver_code}-release-signed.hsp")
    signed_app = os.path.join(ver_out_dir, f"svbox-Android-unified{fort_tag}-{ver_name}-{ver_code}-release-signed.app")

    # Also copy unsigned phone HAP for cloud-test/debug re-signing convenience
    unsigned_phone_hap_out = os.path.join(ver_out_dir, f"svbox-Android-phone{fort_tag}-{ver_name}-{ver_code}-release-unsigned.hap")
    shutil.copy2(phone_hap, unsigned_phone_hap_out)

    sign_package(mat, default_hap, signed_default_hap, is_hap_or_hsp=True, compat_ver=23)
    verify_package(signed_default_hap)

    sign_package(mat, phone_hap, signed_phone_hap, is_hap_or_hsp=True, compat_ver=23)
    verify_package(signed_phone_hap)

    sign_package(mat, phone_hsp, signed_phone_hsp, is_hap_or_hsp=True, compat_ver=23)
    verify_package(signed_phone_hsp)

    sign_package(mat, unsigned_app, signed_app, is_hap_or_hsp=False, compat_ver=23)
    verify_package(signed_app)
    if os.path.isfile(unsigned_app):
        os.remove(unsigned_app)

    print("\n=== UNIFIED MULTI-DEVICE RELEASE 0.2.0 READY ===")
    for label, path in [
        ("AGC Unified .app   ", signed_app),
        ("PC/Tablet .hap     ", signed_default_hap),
        ("Phone 0-ACL .hap   ", signed_phone_hap),
        ("Phone Signed .hsp  ", signed_phone_hsp),
    ]:
        print(f"  {label}: {path} ({os.path.getsize(path):,} bytes)")


if __name__ == "__main__":
    main()
