/* SPDX-License-Identifier: MIT */
/* Freestanding entry point & C ABI v1 export for libsvbox_superblocks.so */
#include "sb_internal.h"

// Compiler-rt memset/memcpy fallbacks for freestanding -nostdlib builds
extern "C" __attribute__((visibility("hidden"))) void* memcpy(void* dst, const void* src, size_t n) {
    svbox_sb::sb_memcpy(dst, src, n);
    return dst;
}
extern "C" __attribute__((visibility("hidden"))) void* memset(void* dst, int v, size_t n) {
    svbox_sb::sb_memset(dst, v, n);
    return dst;
}
extern "C" __attribute__((visibility("hidden"))) void* memmove(void* dst, const void* src, size_t n) {
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    if (d < s) {
        for (size_t i = 0; i < n; ++i) d[i] = s[i];
    } else if (d > s) {
        for (size_t i = n; i > 0; --i) d[i - 1] = s[i - 1];
    }
    return dst;
}

namespace svbox_sb {

SvboxSbHostApiV1 g_host{};
SvboxSbStatsV1   g_stats{};
TuningConfig     g_tuning = { 1u, 1u, 256u, 3u };

static void packOptimizePage(SvboxSbIrInsn* insns, uint32_t count,
                             uint64_t pageVa, uint64_t rangeLo, uint64_t rangeHi) {
    if (!insns || count == 0) return;
    if (g_tuning.enable_loops) {
        loopKernelsOptimizePage(insns, count, pageVa);
    }
    if (g_tuning.enable_musttail) {
        musttailOptimizePage(insns, count, pageVa, rangeLo, rangeHi);
    }
}

static int packExecExtSuperblock(SvboxSbExecCtx* ctx, const SvboxSbIrInsn* ins) {
    if (!ctx || !ins) return SVBOX_SB_EXEC_FALLBACK;
    uint64_t tag = static_cast<uint64_t>(ins->imm);
    if ((tag & kExtKindMusttailBit) != 0ULL) {
        return musttailExecBlock(ctx, static_cast<uint32_t>(tag & 0xFFFFFFFFULL));
    }
    return loopKernelsExec(ctx, static_cast<uint32_t>(tag & 0xFFFFFFFFULL));
}

static void packInvalidateRange(uint64_t lo, uint64_t hi) {
    loopKernelsInvalidateRange(lo, hi);
    musttailInvalidateRange(lo, hi);
}

static int packShouldSkipRegisterNatives(const char* soPath) {
    return otaShouldSkipRegisterNatives(soPath);
}

static int packReloadOtaRules(const char* rulesPath) {
    return otaReloadRules(rulesPath);
}

static void packGetStats(SvboxSbStatsV1* out) {
    if (!out || out->struct_size < sizeof(SvboxSbStatsV1)) return;
    out->ota_pack_version      = g_stats.ota_pack_version;
    out->loop_kernels_matched  = __atomic_load_n(&g_stats.loop_kernels_matched, __ATOMIC_RELAXED);
    out->loop_kernel_hits      = __atomic_load_n(&g_stats.loop_kernel_hits, __ATOMIC_RELAXED);
    out->musttail_blocks_built = __atomic_load_n(&g_stats.musttail_blocks_built, __ATOMIC_RELAXED);
    uint64_t mtHits = 0ULL, mtInsns = 0ULL;
    musttailCollectStats(&mtHits, &mtInsns);
    out->musttail_block_hits   = mtHits;
    out->musttail_insns_exec   = mtInsns;
    out->regnat_denied_count   = __atomic_load_n(&g_stats.regnat_denied_count, __ATOMIC_RELAXED);
    out->regnat_allowed_count  = __atomic_load_n(&g_stats.regnat_allowed_count, __ATOMIC_RELAXED);
    out->ota_rules_loaded      = g_stats.ota_rules_loaded;
}

static const SvboxSuperblockPackV1 g_pack_v1 = {
    SVBOX_SB_ABI_VERSION,
    static_cast<uint32_t>(sizeof(SvboxSuperblockPackV1)),
    2026120701u, /* pack_version */
    SVBOX_SB_CAP_LOOP_KERNELS | SVBOX_SB_CAP_MUSTTAIL_BLOCKS |
        SVBOX_SB_CAP_OTA_RULES | SVBOX_SB_CAP_REGNAT_POLICY,
    "svbox-superblocks-v1-musttail",
    packOptimizePage,
    packExecExtSuperblock,
    packInvalidateRange,
    packShouldSkipRegisterNatives,
    packReloadOtaRules,
    packGetStats,
};

} // namespace svbox_sb

extern "C" __attribute__((visibility("default")))
const SvboxSuperblockPackV1* _start_superblocks(const SvboxSbHostApiV1* host) {
    if (!host || host->abi_version != SVBOX_SB_ABI_VERSION ||
        host->struct_size < sizeof(SvboxSbHostApiV1)) {
        return nullptr;
    }
    svbox_sb::g_host = *host;
    svbox_sb::g_stats.struct_size = sizeof(SvboxSbStatsV1);
    svbox_sb::otaInitDefaults();
    if (host->ota_rules_path && host->ota_rules_path[0]) {
        (void)svbox_sb::otaReloadRules(host->ota_rules_path);
    }
    return &svbox_sb::g_pack_v1;
}
