#!/usr/bin/env python3
"""Build, sign, and verify the Release .app (for AppGallery) and Release .hap for svbox-Android.

Reads signing material from local ignored `signing-release/` (never prints passwords).
Usage:
  python3 scripts/sign-release-app.py [--rebuild]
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


def read_app_meta():
    app_json = os.path.join(HAP_DIR, "AppScope", "app.json5")
    with open(app_json, "r", encoding="utf-8") as f:
        txt = f.read()
    bundle = re.search(r'"bundleName"\s*:\s*"([^"]+)"', txt)
    ver_name = re.search(r'"versionName"\s*:\s*"([^"]+)"', txt)
    ver_code = re.search(r'"versionCode"\s*:\s*(\d+)', txt)
    return (
        bundle.group(1) if bundle else "org.svbox.android",
        ver_name.group(1) if ver_name else "0.1.0",
        int(ver_code.group(1)) if ver_code else 1000000,
    )


def find_matching_release_profile(bundle_name: str):
    candidates = sorted(glob.glob(os.path.join(SIGNING_DIR, "*.p7b")))
    for path in candidates:
        with open(path, "rb") as f:
            raw = f.read()
        s = raw.find(b'{"version-code"')
        if s < 0:
            s = raw.find(b'{"version-name"')
        if s < 0:
            continue
        # Parse JSON prefix safely via JSONDecoder.raw_decode
        dec = json.JSONDecoder()
        try:
            obj, _ = dec.raw_decode(raw[s:].decode("utf-8", errors="ignore"))
        except Exception:
            continue
        bi = obj.get("bundle-info", {})
        if bi.get("bundle-name") == bundle_name and obj.get("type") == "release":
            return path, obj
    raise FileNotFoundError(
        f"No release .p7b matching bundle '{bundle_name}' found in {SIGNING_DIR}"
    )


def load_signing_material(bundle_name: str):
    cfg_path = os.path.join(SIGNING_DIR, "signing-config.json")
    if not os.path.exists(cfg_path):
        raise FileNotFoundError(f"Missing {cfg_path}")
    with open(cfg_path, "r", encoding="utf-8") as f:
        cfg = json.load(f)

    store_file = os.path.join(SIGNING_DIR, cfg["storeFile"])
    cert_file = os.path.join(SIGNING_DIR, cfg["certFile"])
    if not os.path.exists(store_file):
        raise FileNotFoundError(f"Missing keystore: {store_file}")
    if not os.path.exists(cert_file):
        raise FileNotFoundError(f"Missing release cert: {cert_file}")

    profile_file, profile_json = find_matching_release_profile(bundle_name)
    return {
        "storeFile": store_file,
        "certFile": cert_file,
        "profileFile": profile_file,
        "profileJson": profile_json,
        "keyAlias": cfg["keyAlias"],
        "signAlg": cfg.get("signAlg", "SHA256withECDSA"),
        "storePassword": cfg["storePassword"],
        "keyPassword": cfg["keyPassword"],
    }


def run_build_release():
    env = os.environ.copy()
    env["TMPDIR"] = "/tmp"
    env["DEVECO_SDK_HOME"] = os.path.join(CLT, "sdk")
    env["PATH"] = (
        f"{CLT}/node/bin:{CLT}/ohpm/bin:{CLT}/hvigor/bin:" + env.get("PATH", "")
    )

    print("==> Staging guest bundle assets...")
    subprocess.run(
        [sys.executable, os.path.join(REPO, "scripts", "stage_bundle_assets.py")],
        cwd=REPO,
        env=env,
        check=True,
    )

    print("==> Cleaning stale hvigor build outputs...")
    for stale in (
        os.path.join(HAP_DIR, "build"),
        os.path.join(HAP_DIR, "entry", "build", "default", "outputs"),
        os.path.join(HAP_DIR, "entry", "build", "default", "cache"),
        os.path.join(HAP_DIR, "entry", "build", "default", "intermediates", "package"),
        os.path.join(HAP_DIR, "entry", "build", "default", "intermediates", "stripped_native_libs"),
    ):
        if os.path.exists(stale):
            shutil.rmtree(stale)

    print("==> Running hvigorw assembleApp (release)...")
    subprocess.run(
        [
            "hvigorw",
            "assembleApp",
            "--mode",
            "project",
            "-p",
            "product=default",
            "-p",
            "buildMode=release",
            "--no-daemon",
        ],
        cwd=HAP_DIR,
        env=env,
        check=True,
    )


def sign_package(mat: dict, in_file: str, out_file: str, is_hap: bool):
    cmd = [
        SIGN_TOOL,
        "sign-app",
        "-mode",
        "localSign",
        "-keyAlias",
        mat["keyAlias"],
        "-keyPwd",
        mat["keyPassword"],
        "-appCertFile",
        mat["certFile"],
        "-profileFile",
        mat["profileFile"],
        "-profileSigned",
        "1",
        "-inForm",
        "zip",
        "-signAlg",
        mat["signAlg"],
        "-keystoreFile",
        mat["storeFile"],
        "-keystorePwd",
        mat["storePassword"],
        "-inFile",
        in_file,
        "-outFile",
        out_file,
    ]
    if is_hap:
        cmd += ["-signCode", "1", "-compatibleVersion", "23"]
    else:
        cmd += ["-signCode", "0"]
    print(f"==> Signing {os.path.basename(in_file)} -> {os.path.basename(out_file)}")
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        sys.stderr.write(res.stdout + "\n" + res.stderr + "\n")
        raise RuntimeError(f"hap-sign-tool sign-app failed for {in_file}")


def verify_package(signed_file: str):
    with tempfile.TemporaryDirectory(dir="/tmp") as td:
        cert_out = os.path.join(td, "chain.cer")
        prof_out = os.path.join(td, "profile.p7b")
        cmd = [
            SIGN_TOOL,
            "verify-app",
            "-inFile",
            signed_file,
            "-inForm",
            "zip",
            "-outCertChain",
            cert_out,
            "-outProfile",
            prof_out,
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            sys.stderr.write(res.stdout + "\n" + res.stderr + "\n")
            raise RuntimeError(f"hap-sign-tool verify-app failed for {signed_file}")
        print(f"    Verified signature OK: {os.path.basename(signed_file)}")


def audit_hap_contents(hap_path: str, expected_bundle: str):
    with zipfile.ZipFile(hap_path, "r") as zf:
        names = zf.namelist()
        hnp = [n for n in names if "hnp" in n.lower()]
        if hnp:
            raise RuntimeError(f"Unexpected HNP entries in Release HAP: {hnp}")
        mod = json.loads(zf.read("module.json").decode("utf-8"))
        app_info = mod.get("app", {})
        mod_info = mod.get("module", {})
        if app_info.get("bundleName") != expected_bundle:
            raise RuntimeError(f"bundleName mismatch: {app_info.get('bundleName')}")
        dev_types = mod_info.get("deviceTypes", [])
        if "phone" in dev_types or set(dev_types) != {"2in1", "tablet"}:
            raise RuntimeError(f"Unexpected deviceTypes for Release: {dev_types}")
        so = zf.read("libs/arm64-v8a/libentry.so")
        if b"host_bridge" not in so or b"extra_mounts.conf" not in so:
            raise RuntimeError("Release libentry.so missing host_bridge/extra_mounts.conf symbols!")
        perms = [p.get("name") for p in mod_info.get("requestPermissions", [])]
        print(f"    Audit OK: bundle={app_info.get('bundleName')} ver={app_info.get('versionName')}({app_info.get('versionCode')}) deviceTypes={dev_types} perms={len(perms)} HNP=0")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--rebuild", action="store_true", help="Clean and rebuild Release .app before signing")
    args = parser.parse_args()

    bundle_name, ver_name, ver_code = read_app_meta()
    mat = load_signing_material(bundle_name)
    acls = mat["profileJson"].get("acls", {}).get("allowed-acls", [])
    print(f"Loaded Release profile: {os.path.basename(mat['profileFile'])} (bundle={bundle_name}, ACLs={len(acls)})")

    unsigned_app = os.path.join(HAP_DIR, "build", "outputs", "default", "hap-default-unsigned.app")
    unsigned_hap = os.path.join(HAP_DIR, "entry", "build", "default", "outputs", "default", "entry-default-unsigned.hap")

    if args.rebuild or not (os.path.exists(unsigned_app) and os.path.exists(unsigned_hap)):
        run_build_release()

    if not os.path.exists(unsigned_app):
        raise FileNotFoundError(f"Unsigned Release .app not found: {unsigned_app}")
    if not os.path.exists(unsigned_hap):
        raise FileNotFoundError(f"Unsigned Release .hap not found: {unsigned_hap}")

    os.makedirs(OUT_DIR, exist_ok=True)
    signed_hap = os.path.join(OUT_DIR, f"svbox-Android-{ver_name}-{ver_code}-release-signed.hap")
    signed_app = os.path.join(OUT_DIR, f"svbox-Android-{ver_name}-{ver_code}-release-signed.app")

    audit_hap_contents(unsigned_hap, bundle_name)
    sign_package(mat, unsigned_hap, signed_hap, is_hap=True)
    verify_package(signed_hap)

    sign_package(mat, unsigned_app, signed_app, is_hap=False)
    verify_package(signed_app)

    print("\n=== RELEASE ARTIFACTS READY ===")
    print(f"  AGC Release .app : {signed_app} ({os.path.getsize(signed_app):,} bytes)")
    print(f"  Release .hap     : {signed_hap} ({os.path.getsize(signed_hap):,} bytes)")


if __name__ == "__main__":
    main()
