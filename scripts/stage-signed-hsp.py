#!/usr/bin/env python3
"""Stage read-only Android 14 ARM64 ELFs + SVBox guest HAL ELFs into the
HarmonyOS `android14_core` HSP module for official HAP/HSP code signing.

Strictly READ-ONLY on rootfs14/ (never modifies a single byte in rootfs14/).
Deduplicates ELFs by SHA-256 into `hap/android14_core/libs/arm64-v8a/libsva_<hash>.so`
and writes `<guest_path>\\t<so_name>` to
`hap/android14_core/src/main/resources/rawfile/signed_elf_manifest.tsv`.

Usage:
  python3 scripts/stage-signed-hsp.py [--profile runtime|full] [--clean]
"""
import argparse
import hashlib
import os
import shutil
import struct
import sys
import tarfile
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import patch_callsites
import patch_svc_trampolines

REPO = Path(__file__).resolve().parents[1]
CALLSITE_PATCHES_PATH = REPO / "scripts/callsite_patches.json"
ROOTFS = REPO / "rootfs14"
GUEST_TAR = REPO / "hap/entry/src/main/resources/rawfile/svbox_guest.tar.gz"
HSP_DIR = REPO / "hap/android14_core"
LIBS_DIR = HSP_DIR / "libs/arm64-v8a"
RAWFILE_DIR = HSP_DIR / "src/main/resources/rawfile"
MANIFEST_PATH = RAWFILE_DIR / "signed_elf_manifest.tsv"
ENTRY_MANIFEST_PATH = REPO / "hap/entry/src/main/resources/rawfile/signed_elf_manifest.tsv"

# Unused hardware-specific Mesa/SwiftShader/LLVM blobs (~137 MiB raw) skipped in
# default `runtime` profile (use `--profile full` to include every PIE ELF).
RUNTIME_SKIP_REL = {
    "/vendor/lib64/dri/libgallium_dri.so",
    "/vendor/lib64/dri/libgallium_drv_video.so",
    "/vendor/lib64/hw/vulkan.pastel.so",
    "/vendor/lib64/hw/vulkan.nouveau.so",
    "/vendor/lib64/hw/vulkan.radeon.so",
    "/vendor/lib64/hw/vulkan.lvp.so",
    "/vendor/lib64/hw/vulkan.freedreno.so",
    "/vendor/lib64/hw/vulkan.panfrost.so",
    "/vendor/lib64/hw/vulkan.broadcom.so",
    "/vendor/lib64/hw/vulkan.virtio.so",
    "/vendor/lib64/egl/libGLESv2_angle.so",
    "/vendor/bin/hw/android.hardware.bluetooth@1.1-service.sim",
    "/system/lib64/libLLVM_android.so",
}

# Exact guest mount paths for SVBox's injected 64-bit guest HAL/bridge ELFs
GUEST_TAR_MAP = {
    "bin/audio.primary.svbox.so": ["/vendor/lib64/hw/audio.primary.default.so"],
    "bin/svbox-sensors-service": ["/vendor/bin/hw/svbox-sensors-service"],
    "bin/libsvbox_wm_jni.so": ["/data/local/tmp/svbox_wm/libsvbox_wm_jni.so"],
    "gpu_guest/lib64/libandroidemu.so": ["/vendor/lib64/libandroidemu.so"],
    "gpu_guest/lib64/libOpenglCodecCommon.so": ["/vendor/lib64/libOpenglCodecCommon.so"],
    "gpu_guest/lib64/lib_renderControl_enc.so": ["/vendor/lib64/lib_renderControl_enc.so"],
    "gpu_guest/lib64/libGLESv1_enc.so": ["/vendor/lib64/libGLESv1_enc.so"],
    "gpu_guest/lib64/libGLESv2_enc.so": ["/vendor/lib64/libGLESv2_enc.so"],
    "gpu_guest/lib64/libvulkan_enc.so": ["/vendor/lib64/libvulkan_enc.so"],
    "gpu_guest/lib64/libOpenglSystemCommon.so": ["/vendor/lib64/libOpenglSystemCommon.so"],
    "gpu_guest/lib64/libGoldfishProfiler.so": ["/vendor/lib64/libGoldfishProfiler.so"],
    "gpu_guest/lib64/egl/libEGL_emulation.so": ["/vendor/lib64/egl/libEGL_emulation.so"],
    "gpu_guest/lib64/egl/libGLESv1_CM_emulation.so": ["/vendor/lib64/egl/libGLESv1_CM_emulation.so"],
    "gpu_guest/lib64/egl/libGLESv2_emulation.so": ["/vendor/lib64/egl/libGLESv2_emulation.so"],
    "gpu_guest/lib64/hw/gralloc.ranchu.so": ["/vendor/lib64/hw/gralloc.ranchu.so"],
    "gpu_guest/lib64/hw/hwcomposer.ranchu.so": ["/vendor/lib64/hw/hwcomposer.ranchu.so"],
    "gpu_guest/lib64/hw/vulkan.ranchu.so": ["/vendor/lib64/hw/vulkan.ranchu.so"],
}


def is_arm64_pie_elf(data: bytes) -> bool:
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2:
        return False
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    return e_machine == 183 and e_type == 3


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--profile", choices=["runtime", "full"], default="runtime")
    ap.add_argument("--clean", action="store_true", help="Remove staged .so files and manifest")
    args = ap.parse_args()

    if args.clean:
        if LIBS_DIR.exists():
            shutil.rmtree(LIBS_DIR)
        if MANIFEST_PATH.exists():
            MANIFEST_PATH.unlink()
        print("Cleaned android14_core staged libraries and manifest.")
        return

    if not ROOTFS.is_dir():
        raise SystemExit(f"Missing rootfs14 at {ROOTFS}")

    LIBS_DIR.mkdir(parents=True, exist_ok=True)
    RAWFILE_DIR.mkdir(parents=True, exist_ok=True)

    guest_to_so: dict[str, str] = {}
    slice_entries: list[tuple[str, str, int, int]] = []
    written_so: dict[str, int] = {}
    orig_hash_aliases: dict[str, str] = {}
    callsite_manifest = (
        patch_callsites.load_patch_manifest(CALLSITE_PATCHES_PATH)
        if CALLSITE_PATCHES_PATH.is_file()
        else {}
    )
    patched_callsite_count = 0

    def stage_blob(data: bytes) -> str:
        nonlocal patched_callsite_count
        orig_h = hashlib.sha256(data).hexdigest()[:16]
        patched_any = False
        if orig_h in callsite_manifest:
            spec = callsite_manifest[orig_h]
            data = patch_callsites.patch_elf_bytes(data, spec)
            patched_any = True
            if orig_h not in orig_hash_aliases:
                patched_callsite_count += 1
                print(
                    f"  [callsite-patch] {spec['name']}: {orig_h} "
                    f"({len(spec['sites'])} sites, 0-WCM offline pre-sign)"
                )
        if orig_h in patch_svc_trampolines.SVC_PATCH_TARGETS:
            tname = patch_svc_trampolines.SVC_PATCH_TARGETS[orig_h]
            data, svc_cnt = patch_svc_trampolines.patch_svc_elf_bytes(data, tname)
            patched_any = True
            if orig_h not in orig_hash_aliases:
                print(
                    f"  [svc-patch] {tname}: {orig_h} "
                    f"({svc_cnt} SVC sites, 0-WCM offline pre-sign)"
                )
        if patched_any:
            h = hashlib.sha256(data).hexdigest()[:16]
            so_name = f"libsva_{h}.so"
            if orig_h not in orig_hash_aliases:
                orig_hash_aliases[orig_h] = so_name
        else:
            h = orig_h
            so_name = f"libsva_{h}.so"
        if so_name not in written_so:
            out_p = LIBS_DIR / so_name
            if not out_p.is_file() or out_p.stat().st_size != len(data):
                out_p.write_bytes(data)
                os.chmod(out_p, 0o755)
            written_so[so_name] = len(data)
        return so_name

    def stage_bytes(guest_paths: list[str], data: bytes) -> None:
        so_name = stage_blob(data)
        for gp in guest_paths:
            guest_to_so[gp] = so_name

    # 1. Stage SVBox injected 64-bit guest HAL/bridge ELFs first (they override rootfs)
    injected_count = 0
    if GUEST_TAR.is_file():
        with tarfile.open(GUEST_TAR, "r:gz") as tf:
            for member_name, guest_paths in GUEST_TAR_MAP.items():
                try:
                    m = tf.getmember(member_name)
                except KeyError:
                    continue
                data = tf.extractfile(m).read()
                if is_arm64_pie_elf(data):
                    stage_bytes(guest_paths, data)
                    injected_count += 1

    # 2. Stage rootfs14 ARM64 PIE ELFs (strictly READ-ONLY)
    rootfs_count = 0
    skipped = 0
    for dp, _, fns in os.walk(ROOTFS):
        for fn in fns:
            p = Path(dp) / fn
            if p.is_symlink() or not p.is_file():
                continue
            rel = "/" + p.relative_to(ROOTFS).as_posix()
            if args.profile == "runtime" and rel in RUNTIME_SKIP_REL:
                skipped += 1
                continue
            with p.open("rb") as f:
                hdr = f.read(64)
            if not is_arm64_pie_elf(hdr):
                continue
            data = p.read_bytes()
            aliases = [rel]
            # Android 14 binds /system/apex/<name> -> /apex/<name>
            if rel.startswith("/system/apex/"):
                aliases.append("/apex/" + rel[len("/system/apex/"):])
            # Also handle /system/vendor -> /vendor and /system/product -> /product
            if rel.startswith("/system/product/"):
                aliases.append("/product/" + rel[len("/system/product/"):])
            if rel.startswith("/system/system_ext/"):
                aliases.append("/system_ext/" + rel[len("/system/system_ext/"):])
            # Do not overwrite SVBox-injected overrides
            final_aliases = [a for a in aliases if a not in guest_to_so]
            if final_aliases:
                stage_bytes(final_aliases, data)
                rootfs_count += 1

    # 2b. Stage uncompressed page-aligned ARM64 PIE .so slices embedded inside
    #     system/APEX APKs (extractNativeLibs=false, e.g. TetheringNext,
    #     NetworkStack, MediaProvider, ExtServices, WebView) so zero-WCM Phone
    #     dlopen("*.apk!/lib/arm64-v8a/*.so") maps signed HSP ELFs directly.
    apk_slice_count = 0
    for dp, _, fns in os.walk(ROOTFS):
        for fn in fns:
            if not fn.endswith(".apk"):
                continue
            p = Path(dp) / fn
            if p.is_symlink() or not p.is_file():
                continue
            rel = "/" + p.relative_to(ROOTFS).as_posix()
            try:
                with zipfile.ZipFile(p) as zf, p.open("rb") as raw_f:
                    for info in zf.infolist():
                        if info.compress_type != 0 or not info.filename.endswith(".so"):
                            continue
                        if "arm64" not in info.filename:
                            continue
                        raw_f.seek(info.header_offset + 26)
                        fn_len, ex_len = struct.unpack("<HH", raw_f.read(4))
                        data_off = info.header_offset + 30 + fn_len + ex_len
                        if (data_off % 4096) != 0 or info.file_size < 64:
                            continue
                        raw_f.seek(data_off)
                        hdr = raw_f.read(64)
                        if not is_arm64_pie_elf(hdr):
                            continue
                        raw_f.seek(data_off)
                        data = raw_f.read(info.file_size)
                        so_name = stage_blob(data)
                        aliases = [rel]
                        if rel.startswith("/system/apex/"):
                            aliases.append("/apex/" + rel[len("/system/apex/"):])
                        if rel.startswith("/system/product/"):
                            aliases.append("/product/" + rel[len("/system/product/"):])
                        if rel.startswith("/system/system_ext/"):
                            aliases.append("/system_ext/" + rel[len("/system/system_ext/"):])
                        for a in aliases:
                            slice_entries.append((a, so_name, data_off, info.file_size))
                        apk_slice_count += 1
            except zipfile.BadZipFile:
                continue

    # 2c. Stage clean NDK-built third-party libraries (e.g. official NDK libc++_shared.so
    #     variants) into L1 #sha256: exact match pool (zero ABI collision risk).
    third_party_dir = REPO / "third_party_signed_libs"
    third_party_count = 0
    if third_party_dir.is_dir():
        for p in sorted(third_party_dir.glob("*.so")):
            if not p.is_file():
                continue
            data = p.read_bytes()
            if is_arm64_pie_elf(data):
                stage_blob(data)
                third_party_count += 1

    # 3. Also record symlink aliases in rootfs14 whose resolved target is a staged
    #    signed ELF (0 extra .so files; covers tar-dereferenced rootfs copies such as
    #    /system/bin/getprop -> toolbox, /system/bin/grep -> toybox, /apex/*/lib64/*).
    symlink_aliases = 0
    for dp, _, fns in os.walk(ROOTFS):
        for fn in fns:
            p = Path(dp) / fn
            if not p.is_symlink():
                continue
            rel = "/" + p.relative_to(ROOTFS).as_posix()
            so_name = None
            cur = str(p)
            seen: set[str] = set()
            while os.path.islink(cur):
                if cur in seen:
                    cur = ""
                    break
                seen.add(cur)
                tgt = os.readlink(cur)
                if tgt.startswith("/"):
                    if tgt in guest_to_so:
                        so_name = guest_to_so[tgt]
                        cur = ""
                        break
                    cur = os.path.join(str(ROOTFS), tgt.lstrip("/"))
                else:
                    cur = os.path.normpath(os.path.join(os.path.dirname(cur), tgt))
            if not so_name and cur and os.path.isfile(cur):
                try:
                    trel = "/" + Path(cur).relative_to(ROOTFS).as_posix()
                    so_name = guest_to_so.get(trel)
                except ValueError:
                    pass
            if not so_name:
                continue
            cand_aliases = [rel]
            if rel.startswith("/system/apex/"):
                cand_aliases.append("/apex/" + rel[len("/system/apex/"):])
            if rel.startswith("/system/product/"):
                cand_aliases.append("/product/" + rel[len("/system/product/"):])
            if rel.startswith("/system/system_ext/"):
                cand_aliases.append("/system_ext/" + rel[len("/system/system_ext/"):])
            for a in cand_aliases:
                if a not in guest_to_so:
                    guest_to_so[a] = so_name
                    symlink_aliases += 1

    # Remove any stale libsva_*.so no longer referenced
    for old in LIBS_DIR.glob("libsva_*.so"):
        if old.name not in written_so:
            old.unlink()

    # Write deterministic manifest TSV:
    #   Whole file: <guest_path>\t<so_name>\n
    #   Byte slice: <guest_path>\t<so_name>\t<start_hex>\t<len_hex>\n
    #   L1 SHA-256: #sha256:<16hex>\t<so_name>\n
    #   L2-A SONAME: #soname:<basename>\t<so_name>\n
    lines = [f"{gp}\t{guest_to_so[gp]}\n" for gp in sorted(guest_to_so.keys())]
    for gp, so_name, s_off, s_len in sorted(set(slice_entries)):
        lines.append(f"{gp}\t{so_name}\t0x{s_off:x}\t0x{s_len:x}\n")

    # L1: Exact content SHA-256 passthrough for all staged shared libraries (0 extra HSP bytes)
    l1_hash_count = 0
    emitted_l1: set[str] = set()
    for so_name in sorted(written_so.keys()):
        if so_name.startswith("libsva_") and so_name.endswith(".so"):
            hex16 = so_name[len("libsva_"):-len(".so")]
            if len(hex16) == 16 and hex16 not in emitted_l1:
                lines.append(f"#sha256:{hex16}\t{so_name}\n")
                emitted_l1.add(hex16)
                l1_hash_count += 1
    for orig_h, patched_so in sorted(orig_hash_aliases.items()):
        if orig_h not in emitted_l1:
            lines.append(f"#sha256:{orig_h}\t{patched_so}\n")
            emitted_l1.add(orig_h)
            l1_hash_count += 1

    # L2-A: Curated ABI-stable open-source C libraries backed by already-signed system/APEX ELFs.
    # STRICT RULE: Only include AOSP libraries whose DT_NEEDED is 100% inside public.libraries.txt
    # (never libraries with private DT_NEEDED like libc++.so or libandroidicu.so, which fail under
    # Android 14 classloader-namespace). NDK-built third-party libs (libc++_shared.so, etc.) are
    # staged via third_party_signed_libs/ under exact L1 #sha256:.
    CURATED_SONAME_MAP = [
        # Compression (DT_NEEDED: libc/libm/libdl only)
        ("libz.so", "/system/lib64/libz.so"),
        ("libz.so.1", "/system/lib64/libz.so"),
        ("liblzma.so", "/system/lib64/liblzma.so"),
        ("liblzma.so.5", "/system/lib64/liblzma.so"),
        # XML / Regex (DT_NEEDED: libc/libm/libdl only)
        ("libexpat.so", "/system/lib64/libexpat.so"),
        ("libexpat.so.1", "/system/lib64/libexpat.so"),
        ("libpcre2.so", "/system/lib64/libpcre2.so"),
        ("libpcre2-8.so", "/system/lib64/libpcre2.so"),
        ("libpcre2-8.so.0", "/system/lib64/libpcre2.so"),
        # Public APEX ICU C API
        ("libicu.so", "/apex/com.android.i18n/lib64/libicu.so"),
    ]
    l2a_soname_count = 0
    for soname, sys_path in CURATED_SONAME_MAP:
        so_name = guest_to_so.get(sys_path)
        if so_name:
            lines.append(f"#soname:{soname}\t{so_name}\n")
            l2a_soname_count += 1

    manifest_text = "".join(lines)
    MANIFEST_PATH.write_text(manifest_text, encoding="utf-8")
    ENTRY_MANIFEST_PATH.parent.mkdir(parents=True, exist_ok=True)
    ENTRY_MANIFEST_PATH.write_text(manifest_text, encoding="utf-8")

    total_bytes = sum(written_so.values())
    print(
        f"Staged android14_core HSP ({args.profile}): "
        f"unique_so={len(written_so)} ({total_bytes / 1024 / 1024:.1f} MiB raw), "
        f"manifest_entries={len(lines)} (rootfs={rootfs_count}, injected={injected_count}, "
        f"apk_slices={apk_slice_count}, symlinks={symlink_aliases}, "
        f"l1_sha256={l1_hash_count}, l2a_soname={l2a_soname_count}, skipped={skipped})"
    )


if __name__ == "__main__":
    main()
