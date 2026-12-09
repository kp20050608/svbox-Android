#!/usr/bin/env python3
"""Build a pure-data OTA rules.sbpack file for libsvbox_superblocks.so.

Zero code-signing needed: deploy directly to
  /data/storage/el2/base/files/superblocks/rules.sbpack
on HarmonyOS for instant hot-update of RegisterNatives policies & tuning knobs.
"""
import argparse
import struct
import zlib

SVBOX_SB_OTA_MAGIC = 0x4B504253  # "SBPK"
SVBOX_SB_ABI_VERSION = 1

REC_REGNAT_DENY = 1
REC_REGNAT_ALLOW = 2
REC_TUNING_U32 = 3

TUNE_KEYS = {
    "enable_musttail": 1,
    "enable_loops": 2,
    "max_chain_blocks": 3,
    "min_block_insns": 4,
}


def pack_record(rtype: int, data: bytes) -> bytes:
    pad = (-len(data)) & 3
    return struct.pack("<HH", rtype, len(data)) + data + (b"\x00" * pad)


def build_pack(pack_version: int, deny_list, allow_list, tunings) -> bytes:
    recs = []
    for s in deny_list:
        recs.append(pack_record(REC_REGNAT_DENY, s.encode("utf-8")))
    for s in allow_list:
        recs.append(pack_record(REC_REGNAT_ALLOW, s.encode("utf-8")))
    for k, v in tunings:
        recs.append(pack_record(REC_TUNING_U32, struct.pack("<II", k, v)))
    payload = b"".join(recs)
    crc = zlib.crc32(payload) & 0xFFFFFFFF
    hdr = struct.pack(
        "<IHHIIIII",
        SVBOX_SB_OTA_MAGIC,
        SVBOX_SB_ABI_VERSION,
        0,
        pack_version,
        crc,
        len(recs),
        0,
        0,
    )
    # Header is 32 bytes (reserved[3] = 3 uint32s -> 4+2+2+4+4+4+12 = 32 bytes)
    hdr = struct.pack(
        "<IHHIIIIII",
        SVBOX_SB_OTA_MAGIC,
        SVBOX_SB_ABI_VERSION,
        0,
        pack_version,
        crc,
        len(recs),
        0,
        0,
        0,
    )
    assert len(hdr) == 32
    return hdr + payload


def main():
    ap = argparse.ArgumentParser(description="Build OTA rules.sbpack")
    ap.add_argument("-o", "--output", required=True, help="Output rules.sbpack path")
    ap.add_argument("--version", type=int, default=1, help="Monotonic pack version")
    ap.add_argument("--deny", action="append", default=[], help="RegisterNatives .so deny substring")
    ap.add_argument("--allow", action="append", default=[], help="RegisterNatives .so allow substring")
    ap.add_argument("--tune", action="append", default=[], help="Tuning key=val (e.g. max_chain_blocks=16)")
    args = ap.parse_args()

    tunings = []
    for item in args.tune:
        k, v = item.split("=", 1)
        if k not in TUNE_KEYS:
            raise SystemExit(f"Unknown tuning key: {k}. Valid: {list(TUNE_KEYS)}")
        tunings.append((TUNE_KEYS[k], int(v)))

    blob = build_pack(args.version, args.deny, args.allow, tunings)
    with open(args.output, "wb") as f:
        f.write(blob)
    print(f"Wrote {args.output}: {len(blob)} bytes, version={args.version}, records={len(args.deny)+len(args.allow)+len(tunings)}")


if __name__ == "__main__":
    main()
