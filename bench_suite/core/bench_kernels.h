/* SPDX-License-Identifier: MIT */
/* Shared apples-to-apples performance benchmark core for:
 *   1. HarmonyOS Native (1.00x baseline CLI: svbox_bench_ohos)
 *   2. Android APK (libsvbox_bench_jni.so: 桌易通 / PC Tier 1 / Phone 0-WCM +FORT / real Android)
 *
 * Covers system/I/O baseline, unsigned .so compute/SIMD/multi-thread/indirect-call engines,
 * 4 GiB zero-copy Arena (Fix #1 mmap(hint) + Fix #2 malloc slab + inline libc), and Vulkan probe. */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SvboxBenchEnvInfo {
    char os_name[64];
    char arch[32];
    char cpu_model[96];
    int  cpu_cores;
    int  hw_sha2;
    int  vk_supported;
    char vk_device[128];
    char vk_api_ver[32];
    uint64_t code_addr;
    uint64_t stack_addr;
    uint64_t malloc_addr;
    uint64_t mmap_addr;
    int  in_4g_arena;
} SvboxBenchEnvInfo;

typedef struct SvboxBenchResults {
    /* Group A: System / Base Hardware & Storage I/O */
    double   cpu_sha256_mbps;
    double   cpu_sha256_ms;
    uint32_t cpu_sha256_chk;
    int      cpu_hw_sha2;

    double   mem_bw_gbps;
    double   mem_bw_ms;

    double   io_seq_write_mbps;
    double   io_seq_write_ms;
    double   io_seq_read_mbps;
    double   io_seq_read_ms;
    double   io_small_files_ops;
    double   io_small_files_ms;

    /* Group B: Unsigned .so Execution Engine (FORT Wasm AOT PICv3 / MT-SB / 4-Worker / .eh_frame) */
    double   so_int_alu_ms;
    uint64_t so_int_alu_chk;

    double   so_fp_matrix_ms;
    uint64_t so_fp_matrix_chk;

    double   so_neon_f32_ms;
    uint64_t so_neon_f32_chk;

    double   so_neon_codec_ms;
    uint64_t so_neon_codec_chk;

    double   so_mt_1t_ms;
    double   so_mt_4t_ms;
    double   so_mt_scaling;
    uint64_t so_mt_4t_chk;

    double   so_indirect_blr_ms;
    uint64_t so_indirect_blr_chk;

    /* Group C: 4 GiB Zero-Copy Arena (Fix #1 mmap(hint) + Fix #2 malloc slab + inline libc) */
    double   arena_malloc_ops_ms;
    double   arena_malloc_walk_ms;
    uint64_t arena_malloc_chk;
    uint64_t arena_malloc_first_ptr;
    int      arena_malloc_in_4g;

    double   arena_mmap_walk_ms;
    uint64_t arena_mmap_chk;
    uint64_t arena_mmap_first_ptr;
    uint64_t arena_mmap_last_ptr;
    uint32_t arena_mmap_contig;
    uint32_t arena_mmap_chunks;
    int      arena_mmap_in_4g;

    double   arena_memcpy_gbps;
    double   arena_memcpy_ms;
} SvboxBenchResults;

/* Progress callback: (step_index_1based, total_steps, step_name, user_data) */
typedef void (*SvboxBenchProgressFn)(int step, int total, const char* name, void* user_data);

void svbox_bench_probe_env(SvboxBenchEnvInfo* out);
void svbox_bench_run_all(const char* io_dir, int warmup_runs,
                         SvboxBenchResults* out,
                         SvboxBenchProgressFn progress_cb, void* user_data);

/* Lightweight target for JNI call-overhead benchmark */
uint64_t svbox_bench_jni_ping(uint64_t x);

/* Serialize EnvInfo + Results (+ optional Android extras) into compact JSON buffer.
 * Returns number of bytes written (excluding NUL), or negative on error. */
int svbox_bench_format_json(char* buf, size_t cap,
                            const char* env_label,
                            int round_idx,
                            const SvboxBenchEnvInfo* env,
                            const SvboxBenchResults* res,
                            const char* extra_json_fields);

#ifdef __cplusplus
}
#endif
