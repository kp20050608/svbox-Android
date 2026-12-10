/* SPDX-License-Identifier: MIT */
/* HarmonyOS Native (1.00x baseline) CLI runner sharing 100% identical bench_kernels.c */
#include "../core/bench_kernels.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void cli_progress(int step, int total, const char* name, void* ud) {
    int quiet = *(int*)ud;
    if (!quiet) {
        fprintf(stderr, "[%2d/%2d] %s...\n", step, total, name);
        fflush(stderr);
    }
}

int main(int argc, char** argv) {
    const char* label = "harmonyos_native";
    const char* io_dir = "/tmp";
    const char* out_path = NULL;
    int warmup = 2;
    int round_idx = 1;
    int quiet = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--label") == 0 && i + 1 < argc) {
            label = argv[++i];
        } else if (strcmp(argv[i], "--io-dir") == 0 && i + 1 < argc) {
            io_dir = argv[++i];
        } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (strcmp(argv[i], "--warmup") == 0 && i + 1 < argc) {
            warmup = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--round") == 0 && i + 1 < argc) {
            round_idx = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--quiet") == 0) {
            quiet = 1;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            fprintf(stderr,
                    "Usage: %s [--label NAME] [--io-dir DIR] [--out FILE.json] [--warmup N] [--round R] [--quiet]\n",
                    argv[0]);
            return 0;
        }
    }

    SvboxBenchEnvInfo env;
    SvboxBenchResults res;
    svbox_bench_probe_env(&env);
    if (!quiet) {
        fprintf(stderr, "SVBoxBench Native | label=%s | os=%s | cpu=%s | cores=%d | hw_sha2=%d | vk=%s (%s) | arena4g=%d\n",
                label, env.os_name, env.cpu_model, env.cpu_cores, env.hw_sha2,
                env.vk_supported ? env.vk_device : "none", env.vk_api_ver, env.in_4g_arena);
    }
    svbox_bench_run_all(io_dir, warmup, &res, cli_progress, &quiet);

    char json[16384];
    int n = svbox_bench_format_json(json, sizeof(json), label, round_idx, &env, &res, NULL);
    if (n < 0) {
        fprintf(stderr, "ERROR: JSON buffer overflow\n");
        return 1;
    }

    if (out_path) {
        FILE* f = fopen(out_path, "wb");
        if (!f) {
            perror("fopen --out");
            return 2;
        }
        fwrite(json, 1, (size_t)n, f);
        fputc('\n', f);
        fclose(f);
        if (!quiet) fprintf(stderr, "Saved report: %s\n", out_path);
    } else {
        fwrite(json, 1, (size_t)n, stdout);
        fputc('\n', stdout);
    }
    return 0;
}
