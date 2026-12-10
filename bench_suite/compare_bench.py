#!/usr/bin/env python3
"""Compare multiple svbox-bench-v1 JSON reports side-by-side (HarmonyOS Native vs ZhuoYiTong vs PC Tier 1 vs Phone FORT).

Usage:
  python3 compare_bench.py --baseline ohos_native.json zhuoyitong.json pc_native.json phone_cold.json phone_warm.json [--out report.md]
"""
import argparse
import json
import os
import sys

METRICS = [
    ("A. 系统 / 内存 / 存储 I/O", None, None, None, None),
    ("CPU SHA-256 (128M)", "metrics", "cpu_sha256_mbps", "MB/s", True),
    ("内存带宽 (1024M)", "metrics", "mem_bw_gbps", "GB/s", True),
    ("顺序写+fsync (32M)", "metrics", "io_seq_write_mbps", "MB/s", True),
    ("顺序读 (32M)", "metrics", "io_seq_read_mbps", "MB/s", True),
    ("高频小文件 (100)", "metrics", "io_small_files_ops", "ops/s", True),

    ("B. 未签名 .so 执行加速 (FORT Wasm AOT / MT-SB / 4核 / BLR)", None, None, None, None),
    ("整数密集计算 (4M)", "metrics", "so_int_alu_ms", "ms", False),
    ("FP32 4x4 矩阵 (2M)", "metrics", "so_fp_matrix_ms", "ms", False),
    ("NEON FP32 向量", "metrics", "so_neon_f32_ms", "ms", False),
    ("NEON 音视频 SAD", "metrics", "so_neon_codec_ms", "ms", False),
    ("4核并行计算 (4T)", "metrics", "so_mt_4t_ms", "ms", False),
    ("4核扩展加速比", "metrics", "so_mt_scaling", "x", True),
    ("虚函数表 BLR (1M)", "metrics", "so_indirect_blr_ms", "ms", False),

    ("C. 4 GiB 零拷贝 Arena (Fix #1 + Fix #2 + 内联 libc)", None, None, None, None),
    ("Arena malloc/free", "metrics", "arena_malloc_ops_ms", "ms", False),
    ("malloc 指针追逐", "metrics", "arena_malloc_walk_ms", "ms", False),
    ("mmap(hint) 堆扫描", "metrics", "arena_mmap_walk_ms", "ms", False),
    ("Arena memcpy (512M)", "metrics", "arena_memcpy_gbps", "GB/s", True),

    ("D. Android ART / JNI / SQLite / GPU", None, None, None, None),
    ("ART Java 计算 (20M)", "android", "art_java_ms", "ms", False),
    ("JNI 桥接 (200K次)", "android", "jni_200k_ms", "ms", False),
    ("SQLite 200 事务", "android", "sqlite_tx_per_sec", "tx/s", True),
    ("GLES 填充率", "android", "gles_fill_mpix_s", "MPix/s", True),
    ("GLES DrawCall", "android", "gles_draws_k_s", "k/s", True),
]

CHK_KEYS = [
    "sha256", "int_alu", "fp_matrix", "neon_f32", "neon_codec",
    "mt_4t", "indirect_blr", "arena_malloc", "arena_mmap",
]


def load_report(path):
    with open(path, "r", encoding="utf-8") as f:
        data = json.load(f)
    name = data.get("label") or os.path.splitext(os.path.basename(path))[0]
    rnd = data.get("round", 1)
    data["_col"] = f"{name} (R{rnd})" if rnd > 1 else name
    return data


def get_val(rep, sec, key):
    sub = rep.get(sec)
    if not isinstance(sub, dict):
        return None
    v = sub.get(key)
    if v is None or v == 0 or (isinstance(v, (int, float)) and v < 0):
        return None
    return float(v)


def fmt_cell(val, unit, base_val, higher_is_better, is_baseline):
    if val is None:
        return "—"
    if unit in ("ops/s", "MB/s", "MPix/s"):
        s = f"{val:,.1f} {unit}"
    elif unit == "x":
        s = f"{val:.2f}×"
    else:
        s = f"{val:.2f} {unit}"
    if is_baseline:
        return f"**{s}** (`100%`)"
    if base_val is not None and base_val > 0 and unit != "x":
        pct = (val / base_val * 100.0) if higher_is_better else (base_val / val * 100.0)
        return f"{s} (**`{pct:.1f}%`**)"
    return s


def generate_markdown(reports):
    base = reports[0]
    lines = []
    lines.append("# SVBoxBench 跨平台横向性能对比报告\n")
    lines.append(f"> 基线 (`100%`): **{base['_col']}**\n")

    # Environment fingerprint table
    lines.append("## 1. 运行环境指纹\n")
    hdr = "| 项目 | " + " | ".join(r["_col"] for r in reports) + " |"
    sep = "| --- | " + " | ".join("---" for _ in reports) + " |"
    lines.extend([hdr, sep])

    def env_row(title, fn):
        lines.append("| " + title + " | " + " | ".join(fn(r) for r in reports) + " |")

    env_row("系统 / 内核", lambda r: r.get("env", {}).get("os", "—"))
    env_row("CPU / 核数", lambda r: f"{r.get('env', {}).get('cpu', '—')} ({r.get('env', {}).get('cores', '?')}C)")
    env_row("4 GiB Arena (Fix #1/#2)", lambda r: (
        f"malloc={'✅' if r.get('metrics', {}).get('arena_malloc_in_4g') else '❌'} "
        f"mmap={'✅' if r.get('metrics', {}).get('arena_mmap_in_4g') else '❌'} "
        f"(连续 {r.get('metrics', {}).get('arena_mmap_contig', 0)}/{max(0, r.get('metrics', {}).get('arena_mmap_chunks', 1)-1)})"
    ))
    env_row("Vulkan GPU", lambda r: (
        f"{r['env']['vk_device']} (v{r['env']['vk_api']})"
        if r.get("env", {}).get("vk_supported") else "不支持"
    ))
    env_row("EGL / GLES Renderer", lambda r: r.get("android", {}).get("gles_renderer", "— (CLI)"))

    base_chks = base.get("checksums", {})
    def chk_cell(r):
        chks = r.get("checksums", {})
        ok = sum(1 for k in CHK_KEYS if chks.get(k) and chks.get(k) == base_chks.get(k))
        return f"{ok}/{len(CHK_KEYS)} {'✅' if ok == len(CHK_KEYS) else '⚠️'}"
    env_row("校验和逐位比对", chk_cell)

    lines.append("\n## 2. 全项性能对比\n")
    hdr2 = "| 测试项 | " + " | ".join(r["_col"] for r in reports) + " |"
    sep2 = "| --- | " + " | ".join("---:" for _ in reports) + " |"
    lines.extend([hdr2, sep2])

    for title, sec, key, unit, hib in METRICS:
        if sec is None:
            lines.append(f"| **{title}** | " + " | ".join("" for _ in reports) + " |")
            continue
        bval = get_val(base, sec, key)
        cells = [
            fmt_cell(get_val(r, sec, key), unit, bval, hib, i == 0)
            for i, r in enumerate(reports)
        ]
        lines.append(f"| {title} | " + " | ".join(cells) + " |")

    return "\n".join(lines) + "\n"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--baseline", required=True, help="Baseline JSON (e.g. HarmonyOS native)")
    ap.add_argument("reports", nargs="*", help="Other environment JSON reports")
    ap.add_argument("--out", help="Optional output Markdown file")
    args = ap.parse_args()

    all_paths = [args.baseline] + args.reports
    reports = [load_report(p) for p in all_paths]
    md = generate_markdown(reports)
    if args.out:
        with open(args.out, "w", encoding="utf-8") as f:
            f.write(md)
        print(f"Wrote {args.out}")
    else:
        sys.stdout.write(md)


if __name__ == "__main__":
    main()
