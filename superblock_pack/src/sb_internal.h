/* SPDX-License-Identifier: MIT */
/* Freestanding internal declarations for libsvbox_superblocks.so */
#pragma once

#include "superblock_abi.h"
#include <asm/unistd.h>

namespace svbox_sb {

constexpr uint32_t kFlagN = 1u << 31;
constexpr uint32_t kFlagZ = 1u << 30;
constexpr uint32_t kFlagC = 1u << 29;
constexpr uint32_t kFlagV = 1u << 28;

/* Descriptor ID bit partitioning inside IrInsn.imm for IR_EXT_SUPERBLOCK:
 *   bit 63 == 0: Whole-loop native kernel descriptor index (loop_kernels.cpp)
 *   bit 63 == 1: [[clang::musttail]] compiled block index (musttail_engine.cpp) */
constexpr uint64_t kExtKindMusttailBit = 1ULL << 63;

extern SvboxSbHostApiV1 g_host;
extern SvboxSbStatsV1   g_stats;

struct TuningConfig {
    uint32_t enable_musttail;
    uint32_t enable_loops;
    uint32_t max_chain_blocks;
    uint32_t min_block_insns;
};
extern TuningConfig g_tuning;

struct __attribute__((packed)) UnalignedU16 { uint16_t v; };
struct __attribute__((packed)) UnalignedU32 { uint32_t v; };
struct __attribute__((packed)) UnalignedU64 { uint64_t v; };

constexpr uint64_t kSbSyncSigMask =
    (1ULL << 3) | (1ULL << 4) | (1ULL << 5) |
    (1ULL << 6) | (1ULL << 7) | (1ULL << 8) |
    (1ULL << 10) | (1ULL << 18) | (1ULL << 30);
constexpr uint64_t kSbAsyncBlockMask = ~kSbSyncSigMask;

struct SbLock {
    int state;
    uint8_t need_restore;
    uint64_t saved_mask;
};

inline void sb_lock(SbLock* lk) {
    uint64_t blockMask = kSbAsyncBlockMask;
    uint64_t oldMask = 0;
    uint8_t restore = 0;
    if (g_host.raw_syscall) {
        if (g_host.raw_syscall(__NR_rt_sigprocmask, 0 /* SIG_BLOCK */,
                               reinterpret_cast<long>(&blockMask),
                               reinterpret_cast<long>(&oldMask), 8, 0, 0) == 0) {
            if ((oldMask & blockMask) != blockMask) restore = 1;
        }
    }
    int expected = 0;
    if (!__atomic_compare_exchange_n(&lk->state, &expected, 1, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        bool acquired = false;
        for (int spin = 0; spin < 64; ++spin) {
            if (__atomic_load_n(&lk->state, __ATOMIC_RELAXED) == 0) {
                expected = 0;
                if (__atomic_compare_exchange_n(&lk->state, &expected, 1, false,
                                                 __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                    acquired = true;
                    break;
                }
            }
            __asm__ volatile("yield" ::: "memory");
        }
        if (!acquired) {
            while (__atomic_exchange_n(&lk->state, 2, __ATOMIC_ACQUIRE) != 0) {
                if (g_host.raw_syscall) {
                    g_host.raw_syscall(__NR_futex, reinterpret_cast<long>(&lk->state),
                                       128 /* FUTEX_WAIT_PRIVATE */, 2, 0, 0, 0);
                } else {
                    __asm__ volatile("yield" ::: "memory");
                }
            }
        }
    }
    lk->saved_mask = oldMask;
    lk->need_restore = restore;
}

inline void sb_unlock(SbLock* lk) {
    uint64_t oldMask = lk->saved_mask;
    uint8_t restore = lk->need_restore;
    int prev = __atomic_exchange_n(&lk->state, 0, __ATOMIC_RELEASE);
    if (prev == 2 && g_host.raw_syscall) {
        g_host.raw_syscall(__NR_futex, reinterpret_cast<long>(&lk->state),
                           129 /* FUTEX_WAKE_PRIVATE */, 1, 0, 0, 0);
    }
    if (restore && g_host.raw_syscall) {
        g_host.raw_syscall(__NR_rt_sigprocmask, 2 /* SIG_SETMASK */,
                           reinterpret_cast<long>(&oldMask), 0, 8, 0, 0);
    }
}

inline void sb_memcpy(void* dst, const void* src, size_t n) {
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    while (n >= 8u) {
        reinterpret_cast<UnalignedU64*>(d)->v = reinterpret_cast<const UnalignedU64*>(s)->v;
        d += 8u; s += 8u; n -= 8u;
    }
    if (n >= 4u) {
        reinterpret_cast<UnalignedU32*>(d)->v = reinterpret_cast<const UnalignedU32*>(s)->v;
        d += 4u; s += 4u; n -= 4u;
    }
    if (n >= 2u) {
        reinterpret_cast<UnalignedU16*>(d)->v = reinterpret_cast<const UnalignedU16*>(s)->v;
        d += 2u; s += 2u; n -= 2u;
    }
    if (n) *d = *s;
}

inline void sb_memset(void* dst, int v, size_t n) {
    auto* d = static_cast<uint8_t*>(dst);
    uint64_t b = static_cast<uint8_t>(v);
    uint64_t w = b * 0x0101010101010101ULL;
    while (n >= 8u) {
        reinterpret_cast<UnalignedU64*>(d)->v = w;
        d += 8u; n -= 8u;
    }
    if (n >= 4u) {
        reinterpret_cast<UnalignedU32*>(d)->v = static_cast<uint32_t>(w);
        d += 4u; n -= 4u;
    }
    if (n >= 2u) {
        reinterpret_cast<UnalignedU16*>(d)->v = static_cast<uint16_t>(w);
        d += 2u; n -= 2u;
    }
    if (n) *d = static_cast<uint8_t>(b);
}

inline size_t sb_strlen(const char* s) {
    size_t n = 0;
    while (s && s[n]) ++n;
    return n;
}

inline bool sb_contains_ci(const char* haystack, const char* needle) {
    if (!haystack || !needle || !needle[0]) return false;
    for (size_t i = 0; haystack[i]; ++i) {
        size_t j = 0;
        while (needle[j] && haystack[i + j]) {
            char a = haystack[i + j];
            char b = needle[j];
            if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + ('a' - 'A'));
            if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + ('a' - 'A'));
            if (a != b) break;
            ++j;
        }
        if (!needle[j]) return true;
    }
    return false;
}

inline uint32_t sb_bits(uint32_t v, int hi, int lo) {
    return (v >> lo) & ((1u << (hi - lo + 1)) - 1u);
}

inline int64_t sb_sext(uint64_t v, int width) {
    uint64_t sb = 1ULL << (width - 1);
    uint64_t m = (width == 64) ? ~0ULL : ((1ULL << width) - 1ULL);
    v &= m;
    return static_cast<int64_t>((v ^ sb) - sb);
}

inline uint64_t sb_ror(uint64_t v, unsigned s, unsigned w) {
    if (w == 64u) {
        s &= 63u;
        return s ? ((v >> s) | (v << (64u - s))) : v;
    }
    uint64_t m = (1ULL << w) - 1ULL;
    v &= m;
    s &= (w - 1u);
    return s ? (((v >> s) | (v << (w - s))) & m) : v;
}

inline bool sb_eval_cond(uint32_t cond, uint64_t nzcv) {
    bool N = (nzcv & kFlagN) != 0;
    bool Z = (nzcv & kFlagZ) != 0;
    bool C = (nzcv & kFlagC) != 0;
    bool V = (nzcv & kFlagV) != 0;
    bool r = false;
    switch (cond & 0xEu) {
        case 0x0u: r = Z; break;
        case 0x2u: r = C; break;
        case 0x4u: r = N; break;
        case 0x6u: r = V; break;
        case 0x8u: r = C && !Z; break;
        case 0xAu: r = (N == V); break;
        case 0xCu: r = !Z && (N == V); break;
        case 0xEu: return true;
    }
    return (cond & 1u) ? !r : r;
}

/* Sub-module entry points */
void otaInitDefaults();
int  otaReloadRules(const char* rulesPath);
int  otaShouldSkipRegisterNatives(const char* soPath);

void loopKernelsOptimizePage(SvboxSbIrInsn* insns, uint32_t count, uint64_t pageVa);
int  loopKernelsExec(SvboxSbExecCtx* ctx, uint32_t descId);
void loopKernelsInvalidateRange(uint64_t lo, uint64_t hi);

void musttailOptimizePage(SvboxSbIrInsn* insns, uint32_t count,
                          uint64_t pageVa, uint64_t rangeLo, uint64_t rangeHi);
int  musttailExecBlock(SvboxSbExecCtx* ctx, uint32_t blockId);
void musttailInvalidateRange(uint64_t lo, uint64_t hi);
void musttailCollectStats(uint64_t* hitsOut, uint64_t* insnsOut);

} // namespace svbox_sb
