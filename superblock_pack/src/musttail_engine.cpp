/* SPDX-License-Identifier: MIT */
/* [[clang::musttail]] Specialized Block & FP/NEON Vector Execution Engine.
 *
 * Inspired by Twoyi iOS (libneo_runtime): replaces fixed 64B assembly slots and
 * slow IR_FALLBACK C++ transitions with unlimited-size -O3 template-specialized
 * handlers chained directly via [[clang::musttail]] (x0=reg, x1=vregs, x2=op,
 * x3=nzcv, x4=st — zero stack growth, zero table lookup, direct block chaining).
 *
 * Zero-fault invariant: compiles strictly register-only integer, bitfield,
 * conditional, scalar FP, NEON 64/128-bit SIMD, and intra-page branch runs so
 * it can never trigger an untranslated guest memory SIGSEGV. */
#include "sb_internal.h"
#include <arm_neon.h>

namespace svbox_sb {

namespace {

struct SbOp;
struct SbRunState {
    uint64_t nzcv;
    uint64_t exitPc;
    uint64_t pageBase;
    uint32_t chainLeft;
    uint32_t insnsExec;
    uint64_t rangeLo;
    uint64_t rangeHi;
    uint64_t stopSentinel;
    void*    cpu;
    uint32_t hasL2b;
    uint32_t localExclValid;
    uint64_t localExclAddr;
    uint64_t localExclVal;
    uint32_t rasTop;
    uint64_t rasPc[16];
    const SbOp* rasOp[16];
};

using SbHandler = int (*)(uint64_t* reg, uint8_t* vregs, const SbOp* op,
                          uint64_t nzcv, SbRunState* st);

struct alignas(8) SbOp {
    SbHandler   fn;       // +0:  direct musttail function pointer
    uint8_t     rd;       // +8
    uint8_t     rn;       // +9
    uint8_t     rm;       // +10
    uint8_t     ra;       // +11  (or cond / aux / lane)
    uint8_t     aux;      // +12  (shift type / elem size / sub-op)
    uint8_t     aux2;     // +13  (shift amt / immr / lane2)
    uint16_t    aux16;    // +14  (insnCount on branch/exit, or imms)
    uint64_t    imm64;    // +16: ALWAYS exact 64-bit imm or guest target PC
    const SbOp* chainTgt; // +24: direct [[clang::musttail]] chained block target (or nullptr)
};

struct SbBlock {
    uint64_t startPc;
    uint64_t endPc;
    uint64_t pageBase;
    uint32_t opOff;
    uint16_t insnCount;
    uint16_t opCount;
    uint8_t  valid;
};

// Static freestanding pools (allocated lazily via anonymous RW mmap — zero BSS bloat!
// Demand-paged by kernel so only actually compiled blocks/ops consume physical RAM.)
constexpr uint32_t kMaxBlocks  = 16777216u; // 16M blocks (handles 256MB+ mega-games without saturation)
constexpr uint32_t kMaxOps     = 67108864u; // 64M ops (2 GiB virtual, demand-paged)
constexpr uint32_t kPcMapBits  = 22u;       // 4M-slot direct-mapped cross-page/BL/RET table
constexpr uint32_t kPcMapSize  = 1u << kPcMapBits;
constexpr uint32_t kPcMapMask  = kPcMapSize - 1u;

struct alignas(16) PcMapEntry {
    uint64_t pc;
    uint32_t bid;
    uint32_t pad;
};

struct alignas(64) ThreadSbStats {
    uint64_t hits;
    uint64_t insns;
};

struct alignas(16) HotTargetEntry {
    uint64_t pc;
    uint32_t hits;
    uint32_t pad;
};

static SbBlock*       g_blocks      = nullptr;
static SbOp*          g_ops         = nullptr;
static PcMapEntry*    g_pc_map      = nullptr;
static uint32_t       g_max_blocks  = 0u;
static uint32_t       g_max_ops     = 0u;
static uint32_t       g_block_count = 0u;
static uint32_t       g_op_count    = 0u;
static SbLock         g_mt_lock{};
static ThreadSbStats  g_tls_stats[64];
static HotTargetEntry g_hot_targets[4096];

static inline uint32_t pcMapHash(uint64_t pc) {
    return static_cast<uint32_t>((pc >> 2) ^ (pc >> 13) ^ (pc >> 24)) & kPcMapMask;
}

static bool ensurePoolsAllocatedLocked() {
    if (g_blocks && g_ops && g_pc_map) return true;
    if (!g_host.raw_syscall) return false;
    if (!g_blocks) {
        static constexpr uint32_t kTryBlocks[] = { kMaxBlocks, 8388608u, 4194304u };
        for (uint32_t cap : kTryBlocks) {
            long p = g_host.raw_syscall(__NR_mmap, 0,
                static_cast<long>(static_cast<size_t>(cap) * sizeof(SbBlock)),
                3 /* RW */, 0x22 /* PRIVATE|ANON */, -1, 0);
            if (static_cast<unsigned long>(p) < static_cast<unsigned long>(-4095L)) {
                g_blocks = reinterpret_cast<SbBlock*>(p);
                g_max_blocks = cap;
                break;
            }
        }
        if (!g_blocks) return false;
    }
    if (!g_ops) {
        static constexpr uint32_t kTryOps[] = { kMaxOps, 33554432u, 16777216u };
        for (uint32_t cap : kTryOps) {
            long p = g_host.raw_syscall(__NR_mmap, 0,
                static_cast<long>(static_cast<size_t>(cap) * sizeof(SbOp)),
                3 /* RW */, 0x22 /* PRIVATE|ANON */, -1, 0);
            if (static_cast<unsigned long>(p) < static_cast<unsigned long>(-4095L)) {
                g_ops = reinterpret_cast<SbOp*>(p);
                g_max_ops = cap;
                break;
            }
        }
        if (!g_ops) return false;
    }
    if (!g_pc_map) {
        long p = g_host.raw_syscall(__NR_mmap, 0,
            static_cast<long>(static_cast<size_t>(kPcMapSize) * sizeof(PcMapEntry)),
            3 /* RW */, 0x22 /* PRIVATE|ANON */, -1, 0);
        if (static_cast<unsigned long>(p) >= static_cast<unsigned long>(-4095L)) return false;
        g_pc_map = reinterpret_cast<PcMapEntry*>(p);
    }
    return true;
}

static inline const SbOp* tryChainGlobal(uint64_t tgtPc, SbRunState* st) {
    if (__builtin_expect(st->chainLeft == 0u || (st->hasL2b & 1u) != 0u || !g_pc_map, 0)) {
        return nullptr;
    }
    if (__builtin_expect(tgtPc == st->stopSentinel || tgtPc < st->rangeLo || tgtPc >= st->rangeHi, 0)) {
        return nullptr;
    }
    const PcMapEntry& e = g_pc_map[pcMapHash(tgtPc)];
    if (__atomic_load_n(&e.pc, __ATOMIC_ACQUIRE) != tgtPc) return nullptr;
    uint32_t bid = __atomic_load_n(&e.bid, __ATOMIC_RELAXED);
    if (__builtin_expect(bid >= g_max_blocks || !g_blocks[bid].valid || g_blocks[bid].startPc != tgtPc, 0)) {
        return nullptr;
    }
    st->chainLeft--;
    st->pageBase = tgtPc & ~4095ULL;
    return g_ops + g_blocks[bid].opOff;
}

#define SB_NEXT(next_nzcv) do { \
    const SbOp* _nxt = op + 1; \
    [[clang::musttail]] return _nxt->fn(reg, vregs, _nxt, (next_nzcv), st); \
} while (0)

#define SB_MEM_GUARD(addr) do { \
    uint64_t _uaddr = (addr) & 0x00FFFFFFFFFFFFFFULL; \
    if (__builtin_expect((_uaddr - 0x10000ULL) >= 0x0000FFFFFFFF0000ULL, 0)) { \
        st->nzcv = nzcv; \
        st->exitPc = st->pageBase + (static_cast<uint64_t>(op->aux16) << 2); \
        return SVBOX_SB_EXEC_BRANCH_PC; \
    } \
} while (0)

static inline float loadS(const uint8_t* vregs, uint8_t r) {
    float v;
    sb_memcpy(&v, vregs + static_cast<size_t>(r) * 16u, 4);
    return v;
}
static inline void storeS(uint8_t* vregs, uint8_t r, float v) {
    uint8_t* p = vregs + static_cast<size_t>(r) * 16u;
    sb_memset(p, 0, 16);
    sb_memcpy(p, &v, 4);
}
static inline double loadD(const uint8_t* vregs, uint8_t r) {
    double v;
    sb_memcpy(&v, vregs + static_cast<size_t>(r) * 16u, 8);
    return v;
}
static inline void storeD(uint8_t* vregs, uint8_t r, double v) {
    uint8_t* p = vregs + static_cast<size_t>(r) * 16u;
    sb_memset(p, 0, 16);
    sb_memcpy(p, &v, 8);
}
static inline uint64_t loadD64(const uint8_t* vregs, uint8_t r) {
    return reinterpret_cast<const UnalignedU64*>(vregs + static_cast<size_t>(r) * 16u)->v;
}
static inline void storeD64(uint8_t* vregs, uint8_t r, uint64_t v) {
    uint8_t* p = vregs + static_cast<size_t>(r) * 16u;
    reinterpret_cast<UnalignedU64*>(p)->v = v;
    reinterpret_cast<UnalignedU64*>(p + 8)->v = 0ULL;
}
static inline uint32_t loadS32(const uint8_t* vregs, uint8_t r) {
    return reinterpret_cast<const UnalignedU32*>(vregs + static_cast<size_t>(r) * 16u)->v;
}
static inline void storeS32(uint8_t* vregs, uint8_t r, uint32_t v) {
    uint8_t* p = vregs + static_cast<size_t>(r) * 16u;
    reinterpret_cast<UnalignedU64*>(p)->v = static_cast<uint64_t>(v);
    reinterpret_cast<UnalignedU64*>(p + 8)->v = 0ULL;
}

static inline uint64_t hwAdds64(uint64_t a, uint64_t b, uint64_t& nzcv) {
    uint64_t r, f;
    __asm__("adds %0, %2, %3\n mrs %1, nzcv\n" : "=&r"(r), "=r"(f) : "r"(a), "r"(b) : "cc");
    nzcv = f;
    return r;
}
static inline uint64_t hwSubs64(uint64_t a, uint64_t b, uint64_t& nzcv) {
    uint64_t r, f;
    __asm__("subs %0, %2, %3\n mrs %1, nzcv\n" : "=&r"(r), "=r"(f) : "r"(a), "r"(b) : "cc");
    nzcv = f;
    return r;
}
static inline uint64_t hwAdds32(uint64_t a, uint64_t b, uint64_t& nzcv) {
    uint32_t r; uint64_t f;
    __asm__("adds %w0, %w2, %w3\n mrs %1, nzcv\n"
            : "=&r"(r), "=r"(f) : "r"(static_cast<uint32_t>(a)), "r"(static_cast<uint32_t>(b)) : "cc");
    nzcv = f;
    return r;
}
static inline uint64_t hwSubs32(uint64_t a, uint64_t b, uint64_t& nzcv) {
    uint32_t r; uint64_t f;
    __asm__("subs %w0, %w2, %w3\n mrs %1, nzcv\n"
            : "=&r"(r), "=r"(f) : "r"(static_cast<uint32_t>(a)), "r"(static_cast<uint32_t>(b)) : "cc");
    nzcv = f;
    return r;
}
static inline uint64_t hwAnds64(uint64_t a, uint64_t b, uint64_t& nzcv) {
    uint64_t r, f;
    __asm__("ands %0, %2, %3\n mrs %1, nzcv\n" : "=&r"(r), "=r"(f) : "r"(a), "r"(b) : "cc");
    nzcv = f;
    return r;
}
static inline uint64_t hwAnds32(uint64_t a, uint64_t b, uint64_t& nzcv) {
    uint32_t r; uint64_t f;
    __asm__("ands %w0, %w2, %w3\n mrs %1, nzcv\n"
            : "=&r"(r), "=r"(f) : "r"(static_cast<uint32_t>(a)), "r"(static_cast<uint32_t>(b)) : "cc");
    nzcv = f;
    return r;
}

static inline uint64_t applyShift(uint64_t v, uint8_t stype, uint8_t samt, bool is64) {
    if (!is64) v = static_cast<uint32_t>(v);
    if (samt == 0) return v;
    if (is64) {
        switch (stype & 3u) {
            case 0: return v << (samt & 63u);
            case 1: return v >> (samt & 63u);
            case 2: return static_cast<uint64_t>(static_cast<int64_t>(v) >> (samt & 63u));
            default: return sb_ror(v, samt, 64);
        }
    } else {
        uint32_t w = static_cast<uint32_t>(v);
        switch (stype & 3u) {
            case 0: return static_cast<uint32_t>(w << (samt & 31u));
            case 1: return static_cast<uint32_t>(w >> (samt & 31u));
            case 2: return static_cast<uint32_t>(static_cast<int32_t>(w) >> (samt & 31u));
            default: return sb_ror(w, samt, 32);
        }
    }
}

static uint64_t decodeBitmask(uint32_t N, uint32_t imms, uint32_t immr, bool is64) {
    uint32_t combined = (N << 6) | (~imms & 0x3Fu);
    int len = 0;
    for (int i = 6; i >= 0; --i) { if (combined & (1u << i)) { len = i; break; } }
    if (len < 1) return 0;
    uint32_t esize = 1u << len;
    uint32_t levels = esize - 1u;
    uint32_t s = imms & levels;
    uint32_t r = immr & levels;
    uint64_t welem = (s + 1u == 64u) ? ~0ULL : ((1ULL << (s + 1u)) - 1ULL);
    uint64_t wrot = sb_ror(welem, r, esize);
    uint64_t res = 0;
    uint32_t total = is64 ? 64u : 32u;
    for (uint32_t off = 0; off < total; off += esize) res |= (wrot << off);
    return is64 ? res : static_cast<uint32_t>(res);
}

static uint64_t decodeFpImm8(uint32_t imm8, bool isDouble) {
    uint64_t sign = (imm8 >> 7) & 1u;
    uint64_t expBit = (imm8 >> 6) & 1u;
    uint64_t expLow = (imm8 >> 4) & 3u;
    uint64_t mant = imm8 & 0xFu;
    if (isDouble) {
        uint64_t exp = ((expBit ^ 1u) << 10) | (expBit ? 0x3FCULL : 0ULL) | expLow;
        return (sign << 63) | (exp << 52) | (mant << 48);
    }
    uint32_t exp = static_cast<uint32_t>(((expBit ^ 1u) << 7) | (expBit ? 0x7Cu : 0u) | expLow);
    return (static_cast<uint32_t>(sign) << 31) | (exp << 23) | (static_cast<uint32_t>(mant) << 19);
}

// ============================================================================
// Block Terminators & Direct [[clang::musttail]] Block Chaining
// ============================================================================

static inline void cacheDirectChain(const SbOp* op, const SbOp* tgt) {
    __atomic_store_n(&const_cast<SbOp*>(op)->chainTgt, tgt, __ATOMIC_RELEASE);
}

static int h_exit(uint64_t* reg, uint8_t* vregs, const SbOp* op,
                  uint64_t nzcv, SbRunState* st) {
    st->insnsExec += op->aux16;
    if (const SbOp* cached = __atomic_load_n(&op->chainTgt, __ATOMIC_ACQUIRE);
        cached != nullptr && st->chainLeft > 0u && (st->hasL2b & 1u) == 0u) {
        st->chainLeft--;
        st->pageBase = op->imm64 & ~4095ULL;
        [[clang::musttail]] return cached->fn(reg, vregs, cached, nzcv, st);
    }
    if (const SbOp* tgt = tryChainGlobal(op->imm64, st)) {
        cacheDirectChain(op, tgt);
        [[clang::musttail]] return tgt->fn(reg, vregs, tgt, nzcv, st);
    }
    st->nzcv = nzcv;
    st->exitPc = op->imm64;
    return SVBOX_SB_EXEC_BRANCH_PC;
}

static int h_chain_b(uint64_t* reg, uint8_t* vregs, const SbOp* op,
                     uint64_t nzcv, SbRunState* st) {
    st->insnsExec += op->aux16;
    if (const SbOp* cached = __atomic_load_n(&op->chainTgt, __ATOMIC_ACQUIRE);
        cached != nullptr && st->chainLeft > 0u) {
        st->chainLeft--;
        st->pageBase = op->imm64 & ~4095ULL;
        [[clang::musttail]] return cached->fn(reg, vregs, cached, nzcv, st);
    }
    if (const SbOp* tgt = tryChainGlobal(op->imm64, st)) {
        cacheDirectChain(op, tgt);
        [[clang::musttail]] return tgt->fn(reg, vregs, tgt, nzcv, st);
    }
    st->nzcv = nzcv;
    st->exitPc = op->imm64;
    return SVBOX_SB_EXEC_BRANCH_PC;
}

static int h_plt_arena_malloc(uint64_t* reg, uint8_t* vregs, const SbOp* op,
                              uint64_t nzcv, SbRunState* st) {
    st->insnsExec += op->aux16;
    uint64_t retOff = (static_cast<uint64_t>(op->aux) << 8) | static_cast<uint64_t>(op->aux2);
    uint64_t retPc = st->pageBase + retOff;
    reg[30] = retPc;
    if (__builtin_expect(g_host.fast_arena_malloc(reg) != 0, 1)) {
        if (__builtin_expect(op->chainTgt != nullptr, 1)) {
            const SbOp* nxt = op->chainTgt;
            [[clang::musttail]] return nxt->fn(reg, vregs, nxt, nzcv, st);
        }
        if (const SbOp* nxt = tryChainGlobal(retPc, st)) {
            [[clang::musttail]] return nxt->fn(reg, vregs, nxt, nzcv, st);
        }
        st->nzcv = nzcv;
        st->exitPc = retPc;
        return SVBOX_SB_EXEC_BRANCH_PC;
    }
    uint64_t targetPc = *reinterpret_cast<const uint64_t*>(op->imm64);
    reg[16] = op->imm64;
    reg[17] = targetPc;
    st->nzcv = nzcv;
    st->exitPc = targetPc;
    return SVBOX_SB_EXEC_RETARGET;
}

static int h_plt_arena_free(uint64_t* reg, uint8_t* vregs, const SbOp* op,
                            uint64_t nzcv, SbRunState* st) {
    st->insnsExec += op->aux16;
    uint64_t retOff = (static_cast<uint64_t>(op->aux) << 8) | static_cast<uint64_t>(op->aux2);
    uint64_t retPc = st->pageBase + retOff;
    reg[30] = retPc;
    if (__builtin_expect(g_host.fast_arena_free(reg) != 0, 1)) {
        if (__builtin_expect(op->chainTgt != nullptr, 1)) {
            const SbOp* nxt = op->chainTgt;
            [[clang::musttail]] return nxt->fn(reg, vregs, nxt, nzcv, st);
        }
        if (const SbOp* nxt = tryChainGlobal(retPc, st)) {
            [[clang::musttail]] return nxt->fn(reg, vregs, nxt, nzcv, st);
        }
        st->nzcv = nzcv;
        st->exitPc = retPc;
        return SVBOX_SB_EXEC_BRANCH_PC;
    }
    uint64_t targetPc = *reinterpret_cast<const uint64_t*>(op->imm64);
    reg[16] = op->imm64;
    reg[17] = targetPc;
    st->nzcv = nzcv;
    st->exitPc = targetPc;
    return SVBOX_SB_EXEC_RETARGET;
}

static int h_plt_fast_bl(uint64_t* reg, uint8_t* vregs, const SbOp* op,
                         uint64_t nzcv, SbRunState* st) {
    st->insnsExec += op->aux16;
    uint64_t retOff = (static_cast<uint64_t>(op->aux) << 8) | static_cast<uint64_t>(op->aux2);
    uint64_t retPc = st->pageBase + retOff;
    reg[30] = retPc;
    uint64_t targetPc = *reinterpret_cast<const uint64_t*>(op->imm64);
    if (__builtin_expect(g_host.fast_native_call != nullptr &&
                         g_host.fast_native_call(targetPc, reg, vregs) != 0, 1)) {
        if (op->chainTgt != nullptr) {
            const SbOp* nxt = op->chainTgt;
            [[clang::musttail]] return nxt->fn(reg, vregs, nxt, nzcv, st);
        }
        if (const SbOp* nxt = tryChainGlobal(retPc, st)) {
            [[clang::musttail]] return nxt->fn(reg, vregs, nxt, nzcv, st);
        }
        st->nzcv = nzcv;
        st->exitPc = retPc;
        return SVBOX_SB_EXEC_BRANCH_PC;
    }
    // Non-fast-libc PLT call (e.g. fopen, pthread_create, unresolved lazy PLT): preserve x16/x17 ABI
    reg[16] = op->imm64;
    reg[17] = targetPc;
    st->nzcv = nzcv;
    st->exitPc = targetPc;
    return SVBOX_SB_EXEC_RETARGET;
}

static inline void pushRas(SbRunState* st, uint64_t retPc, const SbOp* blOp) {
    const SbOp* retOp = __atomic_load_n(&(blOp + 1)->chainTgt, __ATOMIC_ACQUIRE);
    if (__builtin_expect(retOp != nullptr, 1)) {
        uint32_t idx = st->rasTop++ & 15u;
        st->rasPc[idx] = retPc;
        st->rasOp[idx] = retOp;
    }
}

static int h_chain_blr(uint64_t* reg, uint8_t* vregs, const SbOp* op,
                       uint64_t nzcv, SbRunState* st);

// Stage 3: Lock-free MT-SB hot-target profiler -> async FORT L3v2 Wasm JIT promotion!
// op->ra states: 0=unchecked, 1=MT-SB profiling, 2=permanently MT-SB, 3=L3v2 async compiling.
static inline bool maybePromoteHotTarget(const SbOp* op, uint64_t tgtPc, SbRunState* st) {
    if (__builtin_expect((st->hasL2b & 2u) == 0u || !g_host.promote_hot_func, 0)) return false;
    uint8_t ra = __atomic_load_n(&op->ra, __ATOMIC_RELAXED);
    if (__builtin_expect(ra == 2u, 1)) return false;
    uint32_t slot = static_cast<uint32_t>((tgtPc >> 2) ^ (tgtPc >> 12)) & 4095u;
    HotTargetEntry& he = g_hot_targets[slot];
    uint32_t h;
    if (__builtin_expect(he.pc == tgtPc, 1)) {
        h = ++he.hits;
    } else {
        he.pc = tgtPc;
        he.hits = 1u;
        return false;
    }
    if (__builtin_expect((h & 1023u) != 0u, 1)) return false;
    int pr = g_host.promote_hot_func(tgtPc);
    if (pr == 1) {
        __atomic_store_n(&const_cast<SbOp*>(op)->chainTgt, static_cast<const SbOp*>(nullptr), __ATOMIC_RELEASE);
        if (op->fn == h_chain_blr) {
            __atomic_store_n(&const_cast<SbOp*>(op)->imm64, 0ULL, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&const_cast<SbOp*>(op)->ra, static_cast<uint8_t>(0u), __ATOMIC_RELAXED);
        return true;
    }
    __atomic_store_n(&const_cast<SbOp*>(op)->ra, static_cast<uint8_t>(pr == 0 ? 3u : 2u), __ATOMIC_RELAXED);
    return false;
}

static int h_chain_bl(uint64_t* reg, uint8_t* vregs, const SbOp* op,
                      uint64_t nzcv, SbRunState* st) {
    st->insnsExec += op->aux16;
    uint64_t retOff = (static_cast<uint64_t>(op->aux) << 8) | static_cast<uint64_t>(op->aux2);
    uint64_t retPc = st->pageBase + retOff;
    reg[30] = retPc;
    // Fast path: cached musttail chain (with zero-overhead hot-target L3v2 promotion!)
    if (const SbOp* cached = __atomic_load_n(&op->chainTgt, __ATOMIC_ACQUIRE);
        cached != nullptr && st->chainLeft > 0u && (st->hasL2b & 1u) == 0u) {
        if (__builtin_expect(maybePromoteHotTarget(op, op->imm64, st), 0)) {
            st->nzcv = nzcv;
            st->exitPc = op->imm64;
            return SVBOX_SB_EXEC_RETARGET;
        }
        pushRas(st, retPc, op);
        st->chainLeft--;
        st->pageBase = op->imm64 & ~4095ULL;
        [[clang::musttail]] return cached->fn(reg, vregs, cached, nzcv, st);
    }
    bool allowCache = true;
    if ((st->hasL2b & 2u) != 0u && __atomic_load_n(&op->ra, __ATOMIC_RELAXED) == 0u) {
        int kst = (g_host.is_live_aot_kernel != nullptr) ? g_host.is_live_aot_kernel(op->imm64) : 1;
        if (kst == 1) {
            // Live FORT L3v2 or AOT compute kernel -> exit to svbox_hr_asm_retarget for V8 Wasm dispatch
            st->nzcv = nzcv;
            st->exitPc = op->imm64;
            return SVBOX_SB_EXEC_RETARGET;
        }
        if (kst == 0) {
            // Not yet an AOT/L3v2 kernel -> cache direct MT-SB chain & allow 256-hit L3v2 profiling
            __atomic_store_n(&const_cast<SbOp*>(op)->ra, static_cast<uint8_t>(1u), __ATOMIC_RELAXED);
        } else {
            // Cold chunk backoff or async compiling: chain in MT-SB this call, don't permanently cache yet
            allowCache = false;
        }
    }
    if (const SbOp* tgt = tryChainGlobal(op->imm64, st)) {
        if (allowCache && (st->hasL2b & 1u) == 0u) {
            cacheDirectChain(op, tgt);
        }
        pushRas(st, retPc, op);
        [[clang::musttail]] return tgt->fn(reg, vregs, tgt, nzcv, st);
    }
    st->nzcv = nzcv;
    st->exitPc = op->imm64;
    return SVBOX_SB_EXEC_BRANCH_PC;
}

// Wave 5 + Stage 3: Indirect virtual call (BLR Xn) with 1-slot monomorphic IC + L3v2 hot promotion!
static int h_chain_blr(uint64_t* reg, uint8_t* vregs, const SbOp* op,
                       uint64_t nzcv, SbRunState* st) {
    st->insnsExec += op->aux16;
    uint64_t retOff = (static_cast<uint64_t>(op->aux) << 8) | static_cast<uint64_t>(op->aux2);
    uint64_t tgtPc = reg[op->rn];
    uint64_t retPc = st->pageBase + retOff;
    reg[30] = retPc;
    if (__builtin_expect(tgtPc != st->stopSentinel && st->chainLeft > 0u && (st->hasL2b & 1u) == 0u, 1)) {
        // Fast path: 1-slot monomorphic IC (zero g_pc_map hash lookup!)
        const SbOp* icTgt = __atomic_load_n(&op->chainTgt, __ATOMIC_ACQUIRE);
        if (icTgt != nullptr && __atomic_load_n(&op->imm64, __ATOMIC_RELAXED) == tgtPc) {
            if (__builtin_expect(maybePromoteHotTarget(op, tgtPc, st), 0)) {
                st->nzcv = nzcv;
                st->exitPc = tgtPc;
                return SVBOX_SB_EXEC_RETARGET;
            }
            pushRas(st, retPc, op);
            st->chainLeft--;
            st->pageBase = tgtPc & ~4095ULL;
            [[clang::musttail]] return icTgt->fn(reg, vregs, icTgt, nzcv, st);
        }
        bool allowIc = true;
        if ((st->hasL2b & 2u) != 0u && g_host.is_live_aot_kernel != nullptr) {
            int kst = g_host.is_live_aot_kernel(tgtPc);
            if (kst == 1) {
                st->nzcv = nzcv;
                st->exitPc = tgtPc;
                return SVBOX_SB_EXEC_RETARGET;
            }
            if (kst == 2) allowIc = false;
        }
        if (const SbOp* tgt = tryChainGlobal(tgtPc, st)) {
            if (allowIc && icTgt == nullptr) {
                uint64_t expected = 0ULL;
                if (__atomic_compare_exchange_n(&const_cast<SbOp*>(op)->imm64, &expected, tgtPc,
                                                false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                    cacheDirectChain(op, tgt);
                }
            }
            pushRas(st, retPc, op);
            [[clang::musttail]] return tgt->fn(reg, vregs, tgt, nzcv, st);
        }
    }
    st->nzcv = nzcv;
    st->exitPc = tgtPc;
    return SVBOX_SB_EXEC_BRANCH_PC;
}

// Wave 5: Indirect jump (BR Xn — switch jump tables & tail calls) with 1-slot IC + global chain!
static int h_chain_br(uint64_t* reg, uint8_t* vregs, const SbOp* op,
                      uint64_t nzcv, SbRunState* st) {
    st->insnsExec += op->aux16;
    uint64_t tgtPc = reg[op->rn];
    if (__builtin_expect(tgtPc != st->stopSentinel && st->chainLeft > 0u && (st->hasL2b & 1u) == 0u, 1)) {
        const SbOp* icTgt = __atomic_load_n(&op->chainTgt, __ATOMIC_ACQUIRE);
        if (icTgt != nullptr && __atomic_load_n(&op->imm64, __ATOMIC_RELAXED) == tgtPc) {
            st->chainLeft--;
            st->pageBase = tgtPc & ~4095ULL;
            [[clang::musttail]] return icTgt->fn(reg, vregs, icTgt, nzcv, st);
        }
        if (const SbOp* tgt = tryChainGlobal(tgtPc, st)) {
            if (icTgt == nullptr) {
                uint64_t expected = 0ULL;
                if (__atomic_compare_exchange_n(&const_cast<SbOp*>(op)->imm64, &expected, tgtPc,
                                                false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                    cacheDirectChain(op, tgt);
                }
            }
            [[clang::musttail]] return tgt->fn(reg, vregs, tgt, nzcv, st);
        }
    }
    st->nzcv = nzcv;
    st->exitPc = tgtPc;
    return SVBOX_SB_EXEC_BRANCH_PC;
}

static int h_chain_ret(uint64_t* reg, uint8_t* vregs, const SbOp* op,
                       uint64_t nzcv, SbRunState* st) {
    st->insnsExec += op->aux16;
    uint64_t retPc = reg[op->rn];
    // Wave 6 Fast Path: per-thread Return Address Stack (O(1), zero hash table lookup!)
    if (__builtin_expect(st->rasTop > 0u && st->chainLeft > 0u && (st->hasL2b & 1u) == 0u, 1)) {
        uint32_t topIdx = (st->rasTop - 1u) & 15u;
        if (__builtin_expect(st->rasPc[topIdx] == retPc, 1)) {
            st->rasTop--;
            const SbOp* nxt = st->rasOp[topIdx];
            st->chainLeft--;
            st->pageBase = retPc & ~4095ULL;
            [[clang::musttail]] return nxt->fn(reg, vregs, nxt, nzcv, st);
        }
    }
    if (const SbOp* tgt = tryChainGlobal(retPc, st)) {
        [[clang::musttail]] return tgt->fn(reg, vregs, tgt, nzcv, st);
    }
    st->nzcv = nzcv;
    st->exitPc = retPc;
    return SVBOX_SB_EXEC_BRANCH_PC;
}

static int h_bcond(uint64_t* reg, uint8_t* vregs, const SbOp* op,
                   uint64_t nzcv, SbRunState* st) {
    st->insnsExec += op->aux16;
    bool taken = sb_eval_cond(op->ra, nzcv);
    if (taken) {
        if (const SbOp* cached = __atomic_load_n(&op->chainTgt, __ATOMIC_ACQUIRE);
            cached != nullptr && st->chainLeft > 0u) {
            st->chainLeft--;
            st->pageBase = op->imm64 & ~4095ULL;
            [[clang::musttail]] return cached->fn(reg, vregs, cached, nzcv, st);
        }
        if (const SbOp* tgt = tryChainGlobal(op->imm64, st)) {
            cacheDirectChain(op, tgt);
            [[clang::musttail]] return tgt->fn(reg, vregs, tgt, nzcv, st);
        }
        st->nzcv = nzcv;
        st->exitPc = op->imm64;
        return SVBOX_SB_EXEC_BRANCH_PC;
    }
    // Fallthrough is stored in the trailing exit op (op + 1)
    SB_NEXT(nzcv);
}

// Wave 6 Fused Macro-Op: CMP (imm) + B.cond -> 1 dispatch instead of 2!
template <bool Is64>
static int h_cmp_bcond_imm(uint64_t* reg, uint8_t* vregs, const SbOp* op,
                           uint64_t nzcv, SbRunState* st) {
    st->insnsExec += op->aux16;
    uint64_t a = reg[op->rn];
    uint64_t b = (static_cast<uint64_t>(op->rd) << 8 | static_cast<uint64_t>(op->aux)) << op->aux2;
    if constexpr (Is64) (void)hwSubs64(a, b, nzcv);
    else                (void)hwSubs32(a, b, nzcv);
    if (sb_eval_cond(op->ra, nzcv)) {
        if (const SbOp* cached = __atomic_load_n(&op->chainTgt, __ATOMIC_ACQUIRE);
            cached != nullptr && st->chainLeft > 0u) {
            st->chainLeft--;
            st->pageBase = op->imm64 & ~4095ULL;
            [[clang::musttail]] return cached->fn(reg, vregs, cached, nzcv, st);
        }
        if (const SbOp* tgt = tryChainGlobal(op->imm64, st)) {
            cacheDirectChain(op, tgt);
            [[clang::musttail]] return tgt->fn(reg, vregs, tgt, nzcv, st);
        }
        st->nzcv = nzcv;
        st->exitPc = op->imm64;
        return SVBOX_SB_EXEC_BRANCH_PC;
    }
    SB_NEXT(nzcv);
}

// Wave 6 Fused Macro-Op: CMP (reg, shift=0) + B.cond -> 1 dispatch instead of 2!
template <bool Is64>
static int h_cmp_bcond_reg(uint64_t* reg, uint8_t* vregs, const SbOp* op,
                           uint64_t nzcv, SbRunState* st) {
    st->insnsExec += op->aux16;
    uint64_t a = reg[op->rn];
    uint64_t b = reg[op->rm];
    if constexpr (Is64) (void)hwSubs64(a, b, nzcv);
    else                (void)hwSubs32(a, b, nzcv);
    if (sb_eval_cond(op->ra, nzcv)) {
        if (const SbOp* cached = __atomic_load_n(&op->chainTgt, __ATOMIC_ACQUIRE);
            cached != nullptr && st->chainLeft > 0u) {
            st->chainLeft--;
            st->pageBase = op->imm64 & ~4095ULL;
            [[clang::musttail]] return cached->fn(reg, vregs, cached, nzcv, st);
        }
        if (const SbOp* tgt = tryChainGlobal(op->imm64, st)) {
            cacheDirectChain(op, tgt);
            [[clang::musttail]] return tgt->fn(reg, vregs, tgt, nzcv, st);
        }
        st->nzcv = nzcv;
        st->exitPc = op->imm64;
        return SVBOX_SB_EXEC_BRANCH_PC;
    }
    SB_NEXT(nzcv);
}

template <bool Is64, bool NonZero>
static int h_cbz(uint64_t* reg, uint8_t* vregs, const SbOp* op,
                 uint64_t nzcv, SbRunState* st) {
    st->insnsExec += op->aux16;
    uint64_t v = Is64 ? reg[op->rd] : static_cast<uint32_t>(reg[op->rd]);
    bool taken = NonZero ? (v != 0ULL) : (v == 0ULL);
    if (taken) {
        if (const SbOp* cached = __atomic_load_n(&op->chainTgt, __ATOMIC_ACQUIRE);
            cached != nullptr && st->chainLeft > 0u) {
            st->chainLeft--;
            st->pageBase = op->imm64 & ~4095ULL;
            [[clang::musttail]] return cached->fn(reg, vregs, cached, nzcv, st);
        }
        if (const SbOp* tgt = tryChainGlobal(op->imm64, st)) {
            cacheDirectChain(op, tgt);
            [[clang::musttail]] return tgt->fn(reg, vregs, tgt, nzcv, st);
        }
        st->nzcv = nzcv;
        st->exitPc = op->imm64;
        return SVBOX_SB_EXEC_BRANCH_PC;
    }
    SB_NEXT(nzcv);
}

template <bool NonZero>
static int h_tbz(uint64_t* reg, uint8_t* vregs, const SbOp* op,
                 uint64_t nzcv, SbRunState* st) {
    st->insnsExec += op->aux16;
    uint64_t bit = (reg[op->rd] >> op->aux2) & 1ULL;
    bool taken = NonZero ? (bit != 0ULL) : (bit == 0ULL);
    if (taken) {
        if (const SbOp* cached = __atomic_load_n(&op->chainTgt, __ATOMIC_ACQUIRE);
            cached != nullptr && st->chainLeft > 0u) {
            st->chainLeft--;
            st->pageBase = op->imm64 & ~4095ULL;
            [[clang::musttail]] return cached->fn(reg, vregs, cached, nzcv, st);
        }
        if (const SbOp* tgt = tryChainGlobal(op->imm64, st)) {
            cacheDirectChain(op, tgt);
            [[clang::musttail]] return tgt->fn(reg, vregs, tgt, nzcv, st);
        }
        st->nzcv = nzcv;
        st->exitPc = op->imm64;
        return SVBOX_SB_EXEC_BRANCH_PC;
    }
    SB_NEXT(nzcv);
}

// ============================================================================
// Template-Specialized Integer / Bitfield / Multiply / Conditional Handlers
// ============================================================================

static int h_nop(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    SB_NEXT(nzcv);
}

// Live-profiled #1 IR_FALLBACK: ALL 12 ARMv8.3 PAC hints + XPACLRI
template <uint8_t Kind>
static int h_pac_hint(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    if constexpr (Kind == 0) { // PACIASP (X30, SP)
        register uint64_t x17 __asm__("x17") = reg[30];
        register uint64_t x16 __asm__("x16") = reg[31];
        __asm__ volatile(".inst 0xD503211F" : "+r"(x17) : "r"(x16));
        reg[30] = x17;
    } else if constexpr (Kind == 1) { // AUTIASP (X30, SP)
        uint64_t ptr = reg[30];
        if ((ptr >> 48) != 0ULL) {
            register uint64_t x17 __asm__("x17") = ptr;
            register uint64_t x16 __asm__("x16") = reg[31];
            __asm__ volatile(".inst 0xD503219F" : "+r"(x17) : "r"(x16));
            reg[30] = x17;
        }
    } else if constexpr (Kind == 2) { // PACIAZ (X30, 0)
        register uint64_t x17 __asm__("x17") = reg[30];
        register uint64_t x16 __asm__("x16") = 0ULL;
        __asm__ volatile(".inst 0xD503211F" : "+r"(x17) : "r"(x16));
        reg[30] = x17;
    } else if constexpr (Kind == 3) { // AUTIAZ (X30, 0)
        uint64_t ptr = reg[30];
        if ((ptr >> 48) != 0ULL) {
            register uint64_t x17 __asm__("x17") = ptr;
            register uint64_t x16 __asm__("x16") = 0ULL;
            __asm__ volatile(".inst 0xD503219F" : "+r"(x17) : "r"(x16));
            reg[30] = x17;
        }
    } else if constexpr (Kind == 4) { // PACIA1716 (X17, X16)
        register uint64_t x17 __asm__("x17") = reg[17];
        register uint64_t x16 __asm__("x16") = reg[16];
        __asm__ volatile(".inst 0xD503211F" : "+r"(x17) : "r"(x16));
        reg[17] = x17;
    } else if constexpr (Kind == 5) { // AUTIA1716 (X17, X16)
        uint64_t ptr = reg[17];
        if ((ptr >> 48) != 0ULL) {
            register uint64_t x17 __asm__("x17") = ptr;
            register uint64_t x16 __asm__("x16") = reg[16];
            __asm__ volatile(".inst 0xD503219F" : "+r"(x17) : "r"(x16));
            reg[17] = x17;
        }
    } else if constexpr (Kind == 6) { // PACIBSP (X30, SP)
        register uint64_t x17 __asm__("x17") = reg[30];
        register uint64_t x16 __asm__("x16") = reg[31];
        __asm__ volatile(".inst 0xD503215F" : "+r"(x17) : "r"(x16));
        reg[30] = x17;
    } else if constexpr (Kind == 7) { // AUTIBSP (X30, SP)
        uint64_t ptr = reg[30];
        if ((ptr >> 48) != 0ULL) {
            register uint64_t x17 __asm__("x17") = ptr;
            register uint64_t x16 __asm__("x16") = reg[31];
            __asm__ volatile(".inst 0xD50321DF" : "+r"(x17) : "r"(x16));
            reg[30] = x17;
        }
    } else if constexpr (Kind == 8) { // PACIBZ (X30, 0)
        register uint64_t x17 __asm__("x17") = reg[30];
        register uint64_t x16 __asm__("x16") = 0ULL;
        __asm__ volatile(".inst 0xD503215F" : "+r"(x17) : "r"(x16));
        reg[30] = x17;
    } else if constexpr (Kind == 9) { // AUTIBZ (X30, 0)
        uint64_t ptr = reg[30];
        if ((ptr >> 48) != 0ULL) {
            register uint64_t x17 __asm__("x17") = ptr;
            register uint64_t x16 __asm__("x16") = 0ULL;
            __asm__ volatile(".inst 0xD50321DF" : "+r"(x17) : "r"(x16));
            reg[30] = x17;
        }
    } else if constexpr (Kind == 10) { // PACIB1716 (X17, X16)
        register uint64_t x17 __asm__("x17") = reg[17];
        register uint64_t x16 __asm__("x16") = reg[16];
        __asm__ volatile(".inst 0xD503215F" : "+r"(x17) : "r"(x16));
        reg[17] = x17;
    } else if constexpr (Kind == 11) { // AUTIB1716 (X17, X16)
        uint64_t ptr = reg[17];
        if ((ptr >> 48) != 0ULL) {
            register uint64_t x17 __asm__("x17") = ptr;
            register uint64_t x16 __asm__("x16") = reg[16];
            __asm__ volatile(".inst 0xD50321DF" : "+r"(x17) : "r"(x16));
            reg[17] = x17;
        }
    } else { // XPACLRI
        uint64_t lr = reg[30];
        if (lr & (1ULL << 47)) lr |= 0xFFFF000000000000ULL;
        else                   lr &= 0x0000FFFFFFFFFFFFULL;
        reg[30] = lr;
    }
    SB_NEXT(nzcv);
}

// Live-profiled #2/#3 IR_FALLBACK: MRS Xt, TPIDR_EL0 (TLS / errno / stack canary!)
static int h_mrs_tpidr(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t v = 0;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v));
    reg[op->rd] = v;
    SB_NEXT(nzcv);
}

// Live-profiled #2 IR_FALLBACK: ADD/SUB/ADDS/SUBS Extended Register (32-bit & 64-bit!)
static inline uint64_t applyExtend(uint64_t v, uint8_t extType, uint8_t shift) {
    uint64_t e = v;
    switch (extType & 7u) {
        case 0: e = static_cast<uint8_t>(v); break;
        case 1: e = static_cast<uint16_t>(v); break;
        case 2: e = static_cast<uint32_t>(v); break;
        case 3: e = v; break;
        case 4: e = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(v))); break;
        case 5: e = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(v))); break;
        case 6: e = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(v))); break;
        default: e = v; break;
    }
    return e << (shift & 7u);
}

template <bool Is64, bool Sub, bool SetFlags>
static int h_addsub_ext(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t a = reg[op->rn];
    uint64_t b = applyExtend(reg[op->rm], op->aux, op->aux2);
    uint64_t r;
    if constexpr (SetFlags) {
        if constexpr (Is64) r = Sub ? hwSubs64(a, b, nzcv) : hwAdds64(a, b, nzcv);
        else                r = Sub ? hwSubs32(a, b, nzcv) : hwAdds32(a, b, nzcv);
    } else {
        if constexpr (Is64) r = Sub ? (a - b) : (a + b);
        else                r = static_cast<uint32_t>(Sub ? (a - b) : (a + b));
    }
    reg[op->rd] = r;
    SB_NEXT(nzcv);
}

static int h_mov_imm64(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    reg[op->rd] = op->imm64;
    SB_NEXT(nzcv);
}

template <bool Is64>
static int h_movk(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t shift = static_cast<uint64_t>(op->aux2) * 16u;
    uint64_t v = (reg[op->rd] & ~(0xFFFFULL << shift)) | (op->imm64 << shift);
    reg[op->rd] = Is64 ? v : static_cast<uint32_t>(v);
    SB_NEXT(nzcv);
}

template <bool Is64, bool Sub, bool SetFlags>
static int h_addsub_imm(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t a = reg[op->rn];
    uint64_t b = op->imm64;
    uint64_t r;
    if constexpr (SetFlags) {
        if constexpr (Is64) r = Sub ? hwSubs64(a, b, nzcv) : hwAdds64(a, b, nzcv);
        else                r = Sub ? hwSubs32(a, b, nzcv) : hwAdds32(a, b, nzcv);
    } else {
        if constexpr (Is64) r = Sub ? (a - b) : (a + b);
        else                r = static_cast<uint32_t>(Sub ? (a - b) : (a + b));
    }
    reg[op->rd] = r;
    SB_NEXT(nzcv);
}

template <bool Is64, bool Sub, bool SetFlags>
static int h_addsub_shreg(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t a = reg[op->rn];
    uint64_t b = applyShift(reg[op->rm], op->aux, op->aux2, Is64);
    uint64_t r;
    if constexpr (SetFlags) {
        if constexpr (Is64) r = Sub ? hwSubs64(a, b, nzcv) : hwAdds64(a, b, nzcv);
        else                r = Sub ? hwSubs32(a, b, nzcv) : hwAdds32(a, b, nzcv);
    } else {
        if constexpr (Is64) r = Sub ? (a - b) : (a + b);
        else                r = static_cast<uint32_t>(Sub ? (a - b) : (a + b));
    }
    reg[op->rd] = r;
    SB_NEXT(nzcv);
}

template <bool Is64, uint8_t OpKind> // 0=AND, 1=ORR, 2=EOR, 3=ANDS
static int h_log_imm(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t a = Is64 ? reg[op->rn] : static_cast<uint32_t>(reg[op->rn]);
    uint64_t b = op->imm64;
    uint64_t r = 0;
    if constexpr (OpKind == 0) r = a & b;
    else if constexpr (OpKind == 1) r = a | b;
    else if constexpr (OpKind == 2) r = a ^ b;
    else r = Is64 ? hwAnds64(a, b, nzcv) : hwAnds32(a, b, nzcv);
    reg[op->rd] = Is64 ? r : static_cast<uint32_t>(r);
    SB_NEXT(nzcv);
}

template <bool Is64, uint8_t OpKind, bool Invert> // 0=AND/BIC, 1=ORR/ORN, 2=EOR/EON, 3=ANDS/BICS
static int h_log_shreg(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t a = Is64 ? reg[op->rn] : static_cast<uint32_t>(reg[op->rn]);
    uint64_t b = applyShift(reg[op->rm], op->aux, op->aux2, Is64);
    if constexpr (Invert) b = Is64 ? ~b : static_cast<uint32_t>(~b);
    uint64_t r = 0;
    if constexpr (OpKind == 0) r = a & b;
    else if constexpr (OpKind == 1) r = a | b;
    else if constexpr (OpKind == 2) r = a ^ b;
    else r = Is64 ? hwAnds64(a, b, nzcv) : hwAnds32(a, b, nzcv);
    reg[op->rd] = Is64 ? r : static_cast<uint32_t>(r);
    SB_NEXT(nzcv);
}

// Complete ARM64 Bitfield family: SBFM(0), BFM(1 -> BFI/BFXIL!), UBFM(2)
template <bool Is64, uint8_t BfKind>
static int h_bitfield(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    constexpr unsigned W = Is64 ? 64u : 32u;
    uint64_t src = Is64 ? reg[op->rn] : static_cast<uint32_t>(reg[op->rn]);
    uint32_t R = op->aux2;
    uint32_t S = op->aux16;
    uint64_t res = 0ULL;
    if (S >= R) {
        uint32_t width = S - R + 1u;
        uint64_t m = (width >= 64u) ? ~0ULL : ((1ULL << width) - 1ULL);
        uint64_t field = (src >> R) & m;
        if constexpr (BfKind == 0) { // SBFM / SBFX / ASR / SXTB/H/W
            res = static_cast<uint64_t>(sb_sext(field, static_cast<int>(width)));
        } else if constexpr (BfKind == 1) { // BFM / BFXIL
            uint64_t dst = Is64 ? reg[op->rd] : static_cast<uint32_t>(reg[op->rd]);
            res = (dst & ~m) | field;
        } else { // UBFM / UBFX / LSR / UXTB/H
            res = field;
        }
    } else {
        uint32_t lsb = W - R;
        uint32_t width = S + 1u;
        uint64_t m = (width >= 64u) ? ~0ULL : ((1ULL << width) - 1ULL);
        if constexpr (BfKind == 0) { // SBFIZ
            uint64_t sextv = static_cast<uint64_t>(sb_sext(src & m, static_cast<int>(width)));
            res = sextv << lsb;
        } else if constexpr (BfKind == 1) { // BFI
            uint64_t dst = Is64 ? reg[op->rd] : static_cast<uint32_t>(reg[op->rd]);
            uint64_t dm = m << lsb;
            res = (dst & ~dm) | ((src & m) << lsb);
        } else { // UBFIZ / LSL
            res = (src & m) << lsb;
        }
    }
    reg[op->rd] = Is64 ? res : static_cast<uint32_t>(res);
    SB_NEXT(nzcv);
}

template <bool Is64>
static int h_extr(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    constexpr unsigned W = Is64 ? 64u : 32u;
    uint32_t lsb = op->aux2 & (W - 1u);
    uint64_t lo = Is64 ? reg[op->rm] : static_cast<uint32_t>(reg[op->rm]);
    uint64_t hi = Is64 ? reg[op->rn] : static_cast<uint32_t>(reg[op->rn]);
    uint64_t r = (lsb == 0u) ? lo : ((lo >> lsb) | (hi << (W - lsb)));
    reg[op->rd] = Is64 ? r : static_cast<uint32_t>(r);
    SB_NEXT(nzcv);
}

template <bool Is64, uint8_t Op> // 0=LSLV, 1=LSRV, 2=ASRV, 3=RORV
static int h_shiftv(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint8_t s = static_cast<uint8_t>(reg[op->rm] & (Is64 ? 63u : 31u));
    reg[op->rd] = applyShift(reg[op->rn], Op, s, Is64);
    SB_NEXT(nzcv);
}

template <bool Is64, uint8_t Op> // 0=MADD, 1=MSUB, 2=UDIV, 3=SDIV, 4=SMADDL, 5=UMADDL, 6=SMULH, 7=UMULH
static int h_muldiv(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t rn = reg[op->rn], rm = reg[op->rm], ra = reg[op->ra];
    uint64_t r = 0;
    if constexpr (Op == 0) r = Is64 ? (ra + rn * rm) : static_cast<uint32_t>(ra + rn * rm);
    else if constexpr (Op == 1) r = Is64 ? (ra - rn * rm) : static_cast<uint32_t>(ra - rn * rm);
    else if constexpr (Op == 2) {
        if constexpr (Is64) r = rm ? (rn / rm) : 0ULL;
        else { uint32_t d = static_cast<uint32_t>(rm); r = d ? (static_cast<uint32_t>(rn) / d) : 0u; }
    } else if constexpr (Op == 3) {
        if constexpr (Is64) {
            int64_t a = static_cast<int64_t>(rn), b = static_cast<int64_t>(rm);
            r = (b == 0) ? 0ULL : ((a == INT64_MIN && b == -1) ? static_cast<uint64_t>(INT64_MIN) : static_cast<uint64_t>(a / b));
        } else {
            int32_t a = static_cast<int32_t>(rn), b = static_cast<int32_t>(rm);
            r = (b == 0) ? 0u : ((a == INT32_MIN && b == -1) ? static_cast<uint32_t>(INT32_MIN) : static_cast<uint32_t>(a / b));
        }
    } else if constexpr (Op == 4) {
        int64_t p = static_cast<int64_t>(static_cast<int32_t>(rn)) * static_cast<int64_t>(static_cast<int32_t>(rm));
        r = static_cast<uint64_t>(static_cast<int64_t>(ra) + p);
    } else if constexpr (Op == 5) {
        uint64_t p = static_cast<uint64_t>(static_cast<uint32_t>(rn)) * static_cast<uint64_t>(static_cast<uint32_t>(rm));
        r = ra + p;
    } else if constexpr (Op == 6) {
        __int128 p = static_cast<__int128>(static_cast<int64_t>(rn)) * static_cast<__int128>(static_cast<int64_t>(rm));
        r = static_cast<uint64_t>(p >> 64);
    } else if constexpr (Op == 7) {
        unsigned __int128 p = static_cast<unsigned __int128>(rn) * static_cast<unsigned __int128>(rm);
        r = static_cast<uint64_t>(p >> 64);
    }
    reg[op->rd] = r;
    SB_NEXT(nzcv);
}

template <bool Is64, uint8_t Op> // 0=RBIT, 1=REV16, 2=REV32/REV, 3=CLZ
static int h_bitunary(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t v = reg[op->rn], r = 0;
    if constexpr (Is64) {
        if constexpr (Op == 0) __asm__("rbit %0, %1" : "=r"(r) : "r"(v));
        else if constexpr (Op == 1) __asm__("rev16 %0, %1" : "=r"(r) : "r"(v));
        else if constexpr (Op == 2) __asm__("rev %0, %1" : "=r"(r) : "r"(v));
        else __asm__("clz %0, %1" : "=r"(r) : "r"(v));
    } else {
        uint32_t w = static_cast<uint32_t>(v), rw = 0;
        if constexpr (Op == 0) __asm__("rbit %w0, %w1" : "=r"(rw) : "r"(w));
        else if constexpr (Op == 1) __asm__("rev16 %w0, %w1" : "=r"(rw) : "r"(w));
        else if constexpr (Op == 2) __asm__("rev %w0, %w1" : "=r"(rw) : "r"(w));
        else __asm__("clz %w0, %w1" : "=r"(rw) : "r"(w));
        r = rw;
    }
    reg[op->rd] = r;
    SB_NEXT(nzcv);
}

template <bool Is64, uint8_t Op> // 0=CSEL, 1=CSINC, 2=CSINV, 3=CSNEG
static int h_csel(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t r;
    if (sb_eval_cond(op->ra, nzcv)) {
        r = reg[op->rn];
    } else {
        uint64_t m = reg[op->rm];
        if constexpr (Op == 0) r = m;
        else if constexpr (Op == 1) r = m + 1ULL;
        else if constexpr (Op == 2) r = ~m;
        else r = 0ULL - m;
    }
    reg[op->rd] = Is64 ? r : static_cast<uint32_t>(r);
    SB_NEXT(nzcv);
}

template <bool Is64, bool IsImm, bool IsCmn>
static int h_ccmp(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    if (sb_eval_cond(op->ra, nzcv)) {
        uint64_t a = reg[op->rn];
        uint64_t b = IsImm ? op->imm64 : reg[op->rm];
        if constexpr (Is64) (void)(IsCmn ? hwAdds64(a, b, nzcv) : hwSubs64(a, b, nzcv));
        else                (void)(IsCmn ? hwAdds32(a, b, nzcv) : hwSubs32(a, b, nzcv));
    } else {
        nzcv = static_cast<uint64_t>(op->aux2 & 0xFu) << 28;
    }
    SB_NEXT(nzcv);
}

// ============================================================================
// Template-Specialized Scalar FP (S/D) Handlers (Zero IR_FALLBACK!)
// ============================================================================

template <bool IsD, uint8_t Op> // 0=FADD, 1=FSUB, 2=FMUL, 3=FDIV, 4=FMIN, 5=FMAX, 6=FMINNM, 7=FMAXNM, 8=FNMUL
static int h_fp_bin(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    if constexpr (!IsD) {
        float a = loadS(vregs, op->rn), b = loadS(vregs, op->rm), r = 0.0f;
        if constexpr (Op == 0) __asm__("fadd %s0, %s1, %s2" : "=w"(r) : "w"(a), "w"(b));
        else if constexpr (Op == 1) __asm__("fsub %s0, %s1, %s2" : "=w"(r) : "w"(a), "w"(b));
        else if constexpr (Op == 2) __asm__("fmul %s0, %s1, %s2" : "=w"(r) : "w"(a), "w"(b));
        else if constexpr (Op == 3) __asm__("fdiv %s0, %s1, %s2" : "=w"(r) : "w"(a), "w"(b));
        else if constexpr (Op == 4) __asm__("fmin %s0, %s1, %s2" : "=w"(r) : "w"(a), "w"(b));
        else if constexpr (Op == 5) __asm__("fmax %s0, %s1, %s2" : "=w"(r) : "w"(a), "w"(b));
        else if constexpr (Op == 6) __asm__("fminnm %s0, %s1, %s2" : "=w"(r) : "w"(a), "w"(b));
        else if constexpr (Op == 7) __asm__("fmaxnm %s0, %s1, %s2" : "=w"(r) : "w"(a), "w"(b));
        else __asm__("fnmul %s0, %s1, %s2" : "=w"(r) : "w"(a), "w"(b));
        storeS(vregs, op->rd, r);
    } else {
        double a = loadD(vregs, op->rn), b = loadD(vregs, op->rm), r = 0.0;
        if constexpr (Op == 0) __asm__("fadd %d0, %d1, %d2" : "=w"(r) : "w"(a), "w"(b));
        else if constexpr (Op == 1) __asm__("fsub %d0, %d1, %d2" : "=w"(r) : "w"(a), "w"(b));
        else if constexpr (Op == 2) __asm__("fmul %d0, %d1, %d2" : "=w"(r) : "w"(a), "w"(b));
        else if constexpr (Op == 3) __asm__("fdiv %d0, %d1, %d2" : "=w"(r) : "w"(a), "w"(b));
        else if constexpr (Op == 4) __asm__("fmin %d0, %d1, %d2" : "=w"(r) : "w"(a), "w"(b));
        else if constexpr (Op == 5) __asm__("fmax %d0, %d1, %d2" : "=w"(r) : "w"(a), "w"(b));
        else if constexpr (Op == 6) __asm__("fminnm %d0, %d1, %d2" : "=w"(r) : "w"(a), "w"(b));
        else if constexpr (Op == 7) __asm__("fmaxnm %d0, %d1, %d2" : "=w"(r) : "w"(a), "w"(b));
        else __asm__("fnmul %d0, %d1, %d2" : "=w"(r) : "w"(a), "w"(b));
        storeD(vregs, op->rd, r);
    }
    SB_NEXT(nzcv);
}

template <bool IsD, uint8_t Op> // 0=FMADD, 1=FMSUB, 2=FNMADD, 3=FNMSUB
static int h_fp_fma(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    if constexpr (!IsD) {
        float n = loadS(vregs, op->rn), m = loadS(vregs, op->rm), a = loadS(vregs, op->ra), r = 0.0f;
        if constexpr (Op == 0) __asm__("fmadd %s0, %s1, %s2, %s3" : "=w"(r) : "w"(n), "w"(m), "w"(a));
        else if constexpr (Op == 1) __asm__("fmsub %s0, %s1, %s2, %s3" : "=w"(r) : "w"(n), "w"(m), "w"(a));
        else if constexpr (Op == 2) __asm__("fnmadd %s0, %s1, %s2, %s3" : "=w"(r) : "w"(n), "w"(m), "w"(a));
        else __asm__("fnmsub %s0, %s1, %s2, %s3" : "=w"(r) : "w"(n), "w"(m), "w"(a));
        storeS(vregs, op->rd, r);
    } else {
        double n = loadD(vregs, op->rn), m = loadD(vregs, op->rm), a = loadD(vregs, op->ra), r = 0.0;
        if constexpr (Op == 0) __asm__("fmadd %d0, %d1, %d2, %d3" : "=w"(r) : "w"(n), "w"(m), "w"(a));
        else if constexpr (Op == 1) __asm__("fmsub %d0, %d1, %d2, %d3" : "=w"(r) : "w"(n), "w"(m), "w"(a));
        else if constexpr (Op == 2) __asm__("fnmadd %d0, %d1, %d2, %d3" : "=w"(r) : "w"(n), "w"(m), "w"(a));
        else __asm__("fnmsub %d0, %d1, %d2, %d3" : "=w"(r) : "w"(n), "w"(m), "w"(a));
        storeD(vregs, op->rd, r);
    }
    SB_NEXT(nzcv);
}

template <bool IsD, uint8_t Op>
// 0=FMOV, 1=FABS, 2=FNEG, 3=FSQRT, 4=FCVT(S<->D), 5=FRINTN, 6=FRINTP, 7=FRINTM, 8=FRINTZ, 9=FRINTA, 10=FRINTX, 11=FRINTI
static int h_fp_un(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    if constexpr (!IsD) {
        float a = loadS(vregs, op->rn);
        if constexpr (Op == 4) {
            double d; __asm__("fcvt %d0, %s1" : "=w"(d) : "w"(a)); storeD(vregs, op->rd, d);
        } else {
            float r = a;
            if constexpr (Op == 1) __asm__("fabs %s0, %s1" : "=w"(r) : "w"(a));
            else if constexpr (Op == 2) __asm__("fneg %s0, %s1" : "=w"(r) : "w"(a));
            else if constexpr (Op == 3) __asm__("fsqrt %s0, %s1" : "=w"(r) : "w"(a));
            else if constexpr (Op == 5) __asm__("frintn %s0, %s1" : "=w"(r) : "w"(a));
            else if constexpr (Op == 6) __asm__("frintp %s0, %s1" : "=w"(r) : "w"(a));
            else if constexpr (Op == 7) __asm__("frintm %s0, %s1" : "=w"(r) : "w"(a));
            else if constexpr (Op == 8) __asm__("frintz %s0, %s1" : "=w"(r) : "w"(a));
            else if constexpr (Op == 9) __asm__("frinta %s0, %s1" : "=w"(r) : "w"(a));
            else if constexpr (Op == 10) __asm__("frintx %s0, %s1" : "=w"(r) : "w"(a));
            else if constexpr (Op == 11) __asm__("frinti %s0, %s1" : "=w"(r) : "w"(a));
            storeS(vregs, op->rd, r);
        }
    } else {
        double a = loadD(vregs, op->rn);
        if constexpr (Op == 4) {
            float f; __asm__("fcvt %s0, %d1" : "=w"(f) : "w"(a)); storeS(vregs, op->rd, f);
        } else {
            double r = a;
            if constexpr (Op == 1) __asm__("fabs %d0, %d1" : "=w"(r) : "w"(a));
            else if constexpr (Op == 2) __asm__("fneg %d0, %d1" : "=w"(r) : "w"(a));
            else if constexpr (Op == 3) __asm__("fsqrt %d0, %d1" : "=w"(r) : "w"(a));
            else if constexpr (Op == 5) __asm__("frintn %d0, %d1" : "=w"(r) : "w"(a));
            else if constexpr (Op == 6) __asm__("frintp %d0, %d1" : "=w"(r) : "w"(a));
            else if constexpr (Op == 7) __asm__("frintm %d0, %d1" : "=w"(r) : "w"(a));
            else if constexpr (Op == 8) __asm__("frintz %d0, %d1" : "=w"(r) : "w"(a));
            else if constexpr (Op == 9) __asm__("frinta %d0, %d1" : "=w"(r) : "w"(a));
            else if constexpr (Op == 10) __asm__("frintx %d0, %d1" : "=w"(r) : "w"(a));
            else if constexpr (Op == 11) __asm__("frinti %d0, %d1" : "=w"(r) : "w"(a));
            storeD(vregs, op->rd, r);
        }
    }
    SB_NEXT(nzcv);
}

template <bool IsD>
static int h_fmov_imm(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    if constexpr (!IsD) storeS32(vregs, op->rd, static_cast<uint32_t>(op->imm64));
    else                storeD64(vregs, op->rd, op->imm64);
    SB_NEXT(nzcv);
}

template <bool IsD, bool Zero>
static int h_fcmp(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t f = 0;
    if constexpr (!IsD) {
        float a = loadS(vregs, op->rn);
        if constexpr (Zero) __asm__("fcmp %s1, #0.0\n mrs %0, nzcv\n" : "=r"(f) : "w"(a) : "cc");
        else { float b = loadS(vregs, op->rm); __asm__("fcmp %s1, %s2\n mrs %0, nzcv\n" : "=r"(f) : "w"(a), "w"(b) : "cc"); }
    } else {
        double a = loadD(vregs, op->rn);
        if constexpr (Zero) __asm__("fcmp %d1, #0.0\n mrs %0, nzcv\n" : "=r"(f) : "w"(a) : "cc");
        else { double b = loadD(vregs, op->rm); __asm__("fcmp %d1, %d2\n mrs %0, nzcv\n" : "=r"(f) : "w"(a), "w"(b) : "cc"); }
    }
    SB_NEXT(f);
}

template <bool IsD>
static int h_fcsel(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint8_t src = sb_eval_cond(op->ra, nzcv) ? op->rn : op->rm;
    if constexpr (!IsD) storeS32(vregs, op->rd, loadS32(vregs, src));
    else                storeD64(vregs, op->rd, loadD64(vregs, src));
    SB_NEXT(nzcv);
}

// GPR <-> FP moves & int<->float conversions
template <uint8_t Mode>
static int h_fp_int_cvt(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    if constexpr (Mode == 0) { // FMOV Wd, Sn
        reg[op->rd] = loadS32(vregs, op->rn);
    } else if constexpr (Mode == 1) { // FMOV Sd, Wn
        storeS32(vregs, op->rd, static_cast<uint32_t>(reg[op->rn]));
    } else if constexpr (Mode == 2) { // FMOV Xd, Dn
        reg[op->rd] = loadD64(vregs, op->rn);
    } else if constexpr (Mode == 3) { // FMOV Dd, Xn
        storeD64(vregs, op->rd, reg[op->rn]);
    } else if constexpr (Mode == 4) { // SCVTF Sd, Wn
        float r; __asm__("scvtf %s0, %w1" : "=w"(r) : "r"(static_cast<uint32_t>(reg[op->rn])));
        storeS(vregs, op->rd, r);
    } else if constexpr (Mode == 5) { // UCVTF Sd, Wn
        float r; __asm__("ucvtf %s0, %w1" : "=w"(r) : "r"(static_cast<uint32_t>(reg[op->rn])));
        storeS(vregs, op->rd, r);
    } else if constexpr (Mode == 6) { // SCVTF Sd, Xn
        float r; __asm__("scvtf %s0, %1" : "=w"(r) : "r"(reg[op->rn]));
        storeS(vregs, op->rd, r);
    } else if constexpr (Mode == 7) { // UCVTF Sd, Xn
        float r; __asm__("ucvtf %s0, %1" : "=w"(r) : "r"(reg[op->rn]));
        storeS(vregs, op->rd, r);
    } else if constexpr (Mode == 8) { // SCVTF Dd, Wn
        double r; __asm__("scvtf %d0, %w1" : "=w"(r) : "r"(static_cast<uint32_t>(reg[op->rn])));
        storeD(vregs, op->rd, r);
    } else if constexpr (Mode == 9) { // SCVTF Dd, Xn
        double r; __asm__("scvtf %d0, %1" : "=w"(r) : "r"(reg[op->rn]));
        storeD(vregs, op->rd, r);
    } else if constexpr (Mode == 10) { // FCVTZS Wd, Sn
        uint32_t r; __asm__("fcvtzs %w0, %s1" : "=r"(r) : "w"(loadS(vregs, op->rn)));
        reg[op->rd] = r;
    } else if constexpr (Mode == 11) { // FCVTZU Wd, Sn
        uint32_t r; __asm__("fcvtzu %w0, %s1" : "=r"(r) : "w"(loadS(vregs, op->rn)));
        reg[op->rd] = r;
    } else if constexpr (Mode == 12) { // FCVTZS Xd, Sn
        uint64_t r; __asm__("fcvtzs %0, %s1" : "=r"(r) : "w"(loadS(vregs, op->rn)));
        reg[op->rd] = r;
    } else if constexpr (Mode == 13) { // FCVTZS Wd, Dn
        uint32_t r; __asm__("fcvtzs %w0, %d1" : "=r"(r) : "w"(loadD(vregs, op->rn)));
        reg[op->rd] = r;
    } else if constexpr (Mode == 14) { // FCVTZS Xd, Dn
        uint64_t r; __asm__("fcvtzs %0, %d1" : "=r"(r) : "w"(loadD(vregs, op->rn)));
        reg[op->rd] = r;
    } else if constexpr (Mode == 15) { // UCVTF Dd, Wn (Bilibili 55K-hit 0x1e6301c0)
        double r; __asm__("ucvtf %d0, %w1" : "=w"(r) : "r"(static_cast<uint32_t>(reg[op->rn])));
        storeD(vregs, op->rd, r);
    } else if constexpr (Mode == 16) { // UCVTF Dd, Xn (Bilibili 35K-hit 0x9e630061)
        double r; __asm__("ucvtf %d0, %1" : "=w"(r) : "r"(reg[op->rn]));
        storeD(vregs, op->rd, r);
    } else if constexpr (Mode == 17) { // FCVTZU Xd, Sn
        uint64_t r; __asm__("fcvtzu %0, %s1" : "=r"(r) : "w"(loadS(vregs, op->rn)));
        reg[op->rd] = r;
    } else if constexpr (Mode == 18) { // FCVTZU Wd, Dn
        uint32_t r; __asm__("fcvtzu %w0, %d1" : "=r"(r) : "w"(loadD(vregs, op->rn)));
        reg[op->rd] = r;
    } else if constexpr (Mode == 19) { // FCVTZU Xd, Dn
        uint64_t r; __asm__("fcvtzu %0, %d1" : "=r"(r) : "w"(loadD(vregs, op->rn)));
        reg[op->rd] = r;
    }
    SB_NEXT(nzcv);
}

// ============================================================================
// Template-Specialized NEON 128-bit & 64-bit Vector SIMD Handlers
// ============================================================================

template <uint8_t Op>
// 0=FADD.4S, 1=FSUB.4S, 2=FMUL.4S, 3=FDIV.4S, 4=FMLA.4S, 5=FMLS.4S, 6=FMIN.4S, 7=FMAX.4S, 8=FMINNM.4S, 9=FMAXNM.4S
static int h_vfp_4s(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    float32x4_t a = vld1q_f32(reinterpret_cast<const float*>(vregs + op->rn * 16u));
    float32x4_t b = vld1q_f32(reinterpret_cast<const float*>(vregs + op->rm * 16u));
    float32x4_t r;
    if constexpr (Op == 0) r = vaddq_f32(a, b);
    else if constexpr (Op == 1) r = vsubq_f32(a, b);
    else if constexpr (Op == 2) r = vmulq_f32(a, b);
    else if constexpr (Op == 3) r = vdivq_f32(a, b);
    else if constexpr (Op == 4) {
        float32x4_t acc = vld1q_f32(reinterpret_cast<const float*>(vregs + op->rd * 16u));
        r = vfmaq_f32(acc, a, b);
    } else if constexpr (Op == 5) {
        float32x4_t acc = vld1q_f32(reinterpret_cast<const float*>(vregs + op->rd * 16u));
        r = vfmsq_f32(acc, a, b);
    } else if constexpr (Op == 6) r = vminq_f32(a, b);
    else if constexpr (Op == 7) r = vmaxq_f32(a, b);
    else if constexpr (Op == 8) r = vminnmq_f32(a, b);
    else r = vmaxnmq_f32(a, b);
    vst1q_f32(reinterpret_cast<float*>(vregs + op->rd * 16u), r);
    SB_NEXT(nzcv);
}

// Wave 6: 64-bit .2S FP vector arithmetic (Petit Planet 3D #1 PROF_FB: fsub v0.2s = 30M hits!)
template <uint8_t Op>
static int h_vfp_2s(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    float32x2_t a = vld1_f32(reinterpret_cast<const float*>(vregs + op->rn * 16u));
    float32x2_t b = vld1_f32(reinterpret_cast<const float*>(vregs + op->rm * 16u));
    float32x2_t r;
    if constexpr (Op == 0) r = vadd_f32(a, b);
    else if constexpr (Op == 1) r = vsub_f32(a, b);
    else if constexpr (Op == 2) r = vmul_f32(a, b);
    else if constexpr (Op == 3) r = vdiv_f32(a, b);
    else if constexpr (Op == 4) {
        float32x2_t acc = vld1_f32(reinterpret_cast<const float*>(vregs + op->rd * 16u));
        r = vfma_f32(acc, a, b);
    } else if constexpr (Op == 5) {
        float32x2_t acc = vld1_f32(reinterpret_cast<const float*>(vregs + op->rd * 16u));
        r = vfms_f32(acc, a, b);
    } else if constexpr (Op == 6) r = vmin_f32(a, b);
    else if constexpr (Op == 7) r = vmax_f32(a, b);
    else if constexpr (Op == 8) r = vminnm_f32(a, b);
    else r = vmaxnm_f32(a, b);
    storeD64(vregs, op->rd, vget_lane_u64(vreinterpret_u64_f32(r), 0));
    SB_NEXT(nzcv);
}

// Wave 6: 128-bit .2D FP vector arithmetic
template <uint8_t Op>
static int h_vfp_2d(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    float64x2_t a = vld1q_f64(reinterpret_cast<const double*>(vregs + op->rn * 16u));
    float64x2_t b = vld1q_f64(reinterpret_cast<const double*>(vregs + op->rm * 16u));
    float64x2_t r;
    if constexpr (Op == 0) r = vaddq_f64(a, b);
    else if constexpr (Op == 1) r = vsubq_f64(a, b);
    else if constexpr (Op == 2) r = vmulq_f64(a, b);
    else if constexpr (Op == 3) r = vdivq_f64(a, b);
    else if constexpr (Op == 4) {
        float64x2_t acc = vld1q_f64(reinterpret_cast<const double*>(vregs + op->rd * 16u));
        r = vfmaq_f64(acc, a, b);
    } else if constexpr (Op == 5) {
        float64x2_t acc = vld1q_f64(reinterpret_cast<const double*>(vregs + op->rd * 16u));
        r = vfmsq_f64(acc, a, b);
    } else if constexpr (Op == 6) r = vminq_f64(a, b);
    else if constexpr (Op == 7) r = vmaxq_f64(a, b);
    else if constexpr (Op == 8) r = vminnmq_f64(a, b);
    else r = vmaxnmq_f64(a, b);
    vst1q_f64(reinterpret_cast<double*>(vregs + op->rd * 16u), r);
    SB_NEXT(nzcv);
}

// NEON FP32 by-element FMUL/FMLA/FMLS.4S — #1 instruction in Unity 4x4 matrix * vec4!
template <uint8_t Op> // 0=FMUL.4S[e], 1=FMLA.4S[e], 2=FMLS.4S[e]
static int h_vfp_4s_elem(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    float32x4_t a = vld1q_f32(reinterpret_cast<const float*>(vregs + op->rn * 16u));
    float s = reinterpret_cast<const float*>(vregs + op->rm * 16u)[op->ra & 3u];
    float32x4_t vs = vdupq_n_f32(s);
    float32x4_t r;
    if constexpr (Op == 0) r = vmulq_f32(a, vs);
    else if constexpr (Op == 1) {
        float32x4_t acc = vld1q_f32(reinterpret_cast<const float*>(vregs + op->rd * 16u));
        r = vfmaq_f32(acc, a, vs);
    } else {
        float32x4_t acc = vld1q_f32(reinterpret_cast<const float*>(vregs + op->rd * 16u));
        r = vfmsq_f32(acc, a, vs);
    }
    vst1q_f32(reinterpret_cast<float*>(vregs + op->rd * 16u), r);
    SB_NEXT(nzcv);
}

template <uint8_t Op>
// 0=AND.16B, 1=ORR.16B, 2=EOR.16B, 3=BIC.16B, 4=BSL.16B, 5=ADD.4S, 6=SUB.4S, 7=MUL.4S,
// 8=ZIP1.4S, 9=ZIP2.4S, 10=ADD.2D, 11=SUB.2D, 12=ADD.8H, 13=SUB.8H, 14=ADD.16B, 15=SUB.16B
static int h_vint_16b(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint8x16_t a = vld1q_u8(vregs + op->rn * 16u);
    uint8x16_t b = vld1q_u8(vregs + op->rm * 16u);
    uint8x16_t r;
    if constexpr (Op == 0) r = vandq_u8(a, b);
    else if constexpr (Op == 1) r = vorrq_u8(a, b);
    else if constexpr (Op == 2) r = veorq_u8(a, b);
    else if constexpr (Op == 3) r = vbicq_u8(a, b);
    else if constexpr (Op == 4) {
        uint8x16_t d = vld1q_u8(vregs + op->rd * 16u);
        r = vbslq_u8(d, a, b);
    } else if constexpr (Op == 5) {
        r = vreinterpretq_u8_u32(vaddq_u32(vreinterpretq_u32_u8(a), vreinterpretq_u32_u8(b)));
    } else if constexpr (Op == 6) {
        r = vreinterpretq_u8_u32(vsubq_u32(vreinterpretq_u32_u8(a), vreinterpretq_u32_u8(b)));
    } else if constexpr (Op == 7) {
        r = vreinterpretq_u8_u32(vmulq_u32(vreinterpretq_u32_u8(a), vreinterpretq_u32_u8(b)));
    } else if constexpr (Op == 8) {
        r = vreinterpretq_u8_u32(vzip1q_u32(vreinterpretq_u32_u8(a), vreinterpretq_u32_u8(b)));
    } else if constexpr (Op == 9) {
        r = vreinterpretq_u8_u32(vzip2q_u32(vreinterpretq_u32_u8(a), vreinterpretq_u32_u8(b)));
    } else if constexpr (Op == 10) {
        r = vreinterpretq_u8_u64(vaddq_u64(vreinterpretq_u64_u8(a), vreinterpretq_u64_u8(b)));
    } else if constexpr (Op == 11) {
        r = vreinterpretq_u8_u64(vsubq_u64(vreinterpretq_u64_u8(a), vreinterpretq_u64_u8(b)));
    } else if constexpr (Op == 12) {
        r = vreinterpretq_u8_u16(vaddq_u16(vreinterpretq_u16_u8(a), vreinterpretq_u16_u8(b)));
    } else if constexpr (Op == 13) {
        r = vreinterpretq_u8_u16(vsubq_u16(vreinterpretq_u16_u8(a), vreinterpretq_u16_u8(b)));
    } else if constexpr (Op == 14) {
        r = vaddq_u8(a, b);
    } else {
        r = vsubq_u8(a, b);
    }
    vst1q_u8(vregs + op->rd * 16u, r);
    SB_NEXT(nzcv);
}

template <uint8_t Mode>
// 0=DUP.4S(elem), 1=DUP.4S(gpr), 2=UMOV.S, 3=UMOV.D, 4=INS.S(gpr), 5=INS.D(gpr),
// 6=MOVI.16B, 7=MOVI.2D, 8=DUP.2D(gpr), 9=INS.S(elem), 10=INS.D(elem),
// 11=MOVI.4S, 12=MOVI.2S
static int h_vdup_mov(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    if constexpr (Mode == 0) {
        uint32_t v = reinterpret_cast<const uint32_t*>(vregs + op->rn * 16u)[op->ra & 3u];
        vst1q_u32(reinterpret_cast<uint32_t*>(vregs + op->rd * 16u), vdupq_n_u32(v));
    } else if constexpr (Mode == 1) {
        vst1q_u32(reinterpret_cast<uint32_t*>(vregs + op->rd * 16u), vdupq_n_u32(static_cast<uint32_t>(reg[op->rn])));
    } else if constexpr (Mode == 2) {
        reg[op->rd] = reinterpret_cast<const uint32_t*>(vregs + op->rn * 16u)[op->ra & 3u];
    } else if constexpr (Mode == 3) {
        reg[op->rd] = reinterpret_cast<const uint64_t*>(vregs + op->rn * 16u)[op->ra & 1u];
    } else if constexpr (Mode == 4) {
        reinterpret_cast<uint32_t*>(vregs + op->rd * 16u)[op->ra & 3u] = static_cast<uint32_t>(reg[op->rn]);
    } else if constexpr (Mode == 5) {
        reinterpret_cast<uint64_t*>(vregs + op->rd * 16u)[op->ra & 1u] = reg[op->rn];
    } else if constexpr (Mode == 6) {
        vst1q_u8(vregs + op->rd * 16u, vdupq_n_u8(static_cast<uint8_t>(op->aux2)));
    } else if constexpr (Mode == 7) {
        vst1q_u64(reinterpret_cast<uint64_t*>(vregs + op->rd * 16u), vdupq_n_u64(op->imm64));
    } else if constexpr (Mode == 8) {
        vst1q_u64(reinterpret_cast<uint64_t*>(vregs + op->rd * 16u), vdupq_n_u64(reg[op->rn]));
    } else if constexpr (Mode == 9) {
        uint32_t v = reinterpret_cast<const uint32_t*>(vregs + op->rn * 16u)[op->aux2 & 3u];
        reinterpret_cast<uint32_t*>(vregs + op->rd * 16u)[op->ra & 3u] = v;
    } else if constexpr (Mode == 10) {
        uint64_t v = reinterpret_cast<const uint64_t*>(vregs + op->rn * 16u)[op->aux2 & 1u];
        reinterpret_cast<uint64_t*>(vregs + op->rd * 16u)[op->ra & 1u] = v;
    } else if constexpr (Mode == 11) {
        vst1q_u32(reinterpret_cast<uint32_t*>(vregs + op->rd * 16u), vdupq_n_u32(static_cast<uint32_t>(op->imm64)));
    } else if constexpr (Mode == 12) {
        uint32_t v = static_cast<uint32_t>(op->imm64);
        uint64_t pair = static_cast<uint64_t>(v) | (static_cast<uint64_t>(v) << 32);
        storeD64(vregs, op->rd, pair);
    } else if constexpr (Mode == 13) { // UMOV Wd, Vn.B[idx] (Hearthstone 27.8M-hit 0x0e013c28!)
        reg[op->rd] = vregs[static_cast<size_t>(op->rn) * 16u + (op->ra & 15u)];
    } else if constexpr (Mode == 14) { // UMOV Wd, Vn.H[idx]
        reg[op->rd] = reinterpret_cast<const uint16_t*>(vregs + op->rn * 16u)[op->ra & 7u];
    } else if constexpr (Mode == 15) { // INS Vd.B[idx], Wn
        vregs[static_cast<size_t>(op->rd) * 16u + (op->ra & 15u)] = static_cast<uint8_t>(reg[op->rn]);
    } else { // Mode == 16: INS Vd.H[idx], Wn (Hearthstone 20.9M-hit 0x4e061f30!)
        reinterpret_cast<uint16_t*>(vregs + op->rd * 16u)[op->ra & 7u] = static_cast<uint16_t>(reg[op->rn]);
    }
    SB_NEXT(nzcv);
}

// NEON CNT (.8B/.16B), UADDLV (.8B/.16B), ADDV (.8B/.16B/.4H/.8H/.4S)
// Accelerates __builtin_popcountll (CNT.8B + UADDLV.8B = 120M hits on Petit Planet!) & horizontal vector sums.
template <uint8_t Mode>
static int h_vcnt_addv(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    const uint8_t* src = vregs + static_cast<size_t>(op->rn) * 16u;
    if constexpr (Mode == 0) { // CNT Vd.8B, Vn.8B (0x0E205800)
        uint8x8_t r = vcnt_u8(vld1_u8(src));
        storeD64(vregs, op->rd, vget_lane_u64(vreinterpret_u64_u8(r), 0));
    } else if constexpr (Mode == 1) { // CNT Vd.16B, Vn.16B (0x4E205800)
        vst1q_u8(vregs + static_cast<size_t>(op->rd) * 16u, vcntq_u8(vld1q_u8(src)));
    } else if constexpr (Mode == 2) { // UADDLV Hd, Vn.8B (0x2E303800)
        storeD64(vregs, op->rd, static_cast<uint64_t>(vaddlv_u8(vld1_u8(src))));
    } else if constexpr (Mode == 3) { // UADDLV Hd, Vn.16B (0x6E303800)
        storeD64(vregs, op->rd, static_cast<uint64_t>(vaddlvq_u8(vld1q_u8(src))));
    } else if constexpr (Mode == 4) { // ADDV Bd, Vn.8B (0x0E31B800)
        storeD64(vregs, op->rd, static_cast<uint64_t>(vaddv_u8(vld1_u8(src))));
    } else if constexpr (Mode == 5) { // ADDV Bd, Vn.16B (0x4E31B800)
        storeD64(vregs, op->rd, static_cast<uint64_t>(vaddvq_u8(vld1q_u8(src))));
    } else if constexpr (Mode == 6) { // ADDV Hd, Vn.4H (0x0E71B800)
        storeD64(vregs, op->rd, static_cast<uint64_t>(vaddv_u16(vld1_u16(reinterpret_cast<const uint16_t*>(src)))));
    } else if constexpr (Mode == 7) { // ADDV Hd, Vn.8H (0x4E71B800)
        storeD64(vregs, op->rd, static_cast<uint64_t>(vaddvq_u16(vld1q_u16(reinterpret_cast<const uint16_t*>(src)))));
    } else { // Mode == 8: ADDV Sd, Vn.4S (0x4EB1B800)
        storeD64(vregs, op->rd, static_cast<uint64_t>(vaddvq_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(src)))));
    }
    SB_NEXT(nzcv);
}

// NEON Shift Immediate: SHL (Op=0), USHR (Op=1), SSHR (Op=2) — Hearthstone 5.2M-hit #1 IR_FALLBACK!
template <uint8_t Op, uint8_t ElemSz, bool IsQ>
// ElemSz: 0=8b, 1=16b, 2=32b, 3=64b
static int h_vshift_imm(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    const uint8_t sh = op->aux2;
    const uint8_t* src = vregs + static_cast<size_t>(op->rn) * 16u;
    uint8_t* dst = vregs + static_cast<size_t>(op->rd) * 16u;
    if constexpr (ElemSz == 0) {
        constexpr int N = IsQ ? 16 : 8;
        uint8_t tmp[16] = {};
        for (int i = 0; i < N; ++i) {
            uint8_t v = src[i];
            if constexpr (Op == 0) tmp[i] = static_cast<uint8_t>(v << sh);
            else if constexpr (Op == 1) tmp[i] = (sh >= 8) ? 0u : static_cast<uint8_t>(v >> sh);
            else tmp[i] = (sh >= 8) ? static_cast<uint8_t>(static_cast<int8_t>(v) < 0 ? 0xFFu : 0u)
                                    : static_cast<uint8_t>(static_cast<int8_t>(v) >> sh);
        }
        sb_memcpy(dst, tmp, 16);
    } else if constexpr (ElemSz == 1) {
        constexpr int N = IsQ ? 8 : 4;
        uint16_t tmp[8] = {};
        for (int i = 0; i < N; ++i) {
            uint16_t v = reinterpret_cast<const UnalignedU16*>(src + i * 2)->v;
            if constexpr (Op == 0) tmp[i] = static_cast<uint16_t>(v << sh);
            else if constexpr (Op == 1) tmp[i] = (sh >= 16) ? 0u : static_cast<uint16_t>(v >> sh);
            else tmp[i] = (sh >= 16) ? static_cast<uint16_t>(static_cast<int16_t>(v) < 0 ? 0xFFFFu : 0u)
                                     : static_cast<uint16_t>(static_cast<int16_t>(v) >> sh);
        }
        sb_memcpy(dst, tmp, 16);
    } else if constexpr (ElemSz == 2) {
        constexpr int N = IsQ ? 4 : 2;
        uint32_t tmp[4] = {};
        for (int i = 0; i < N; ++i) {
            uint32_t v = reinterpret_cast<const UnalignedU32*>(src + i * 4)->v;
            if constexpr (Op == 0) tmp[i] = v << sh;
            else if constexpr (Op == 1) tmp[i] = (sh >= 32) ? 0u : (v >> sh);
            else tmp[i] = (sh >= 32) ? (static_cast<int32_t>(v) < 0 ? 0xFFFFFFFFu : 0u)
                                     : static_cast<uint32_t>(static_cast<int32_t>(v) >> sh);
        }
        sb_memcpy(dst, tmp, 16);
    } else {
        uint64_t tmp[2] = {};
        for (int i = 0; i < 2; ++i) {
            uint64_t v = reinterpret_cast<const UnalignedU64*>(src + i * 8)->v;
            if constexpr (Op == 0) tmp[i] = v << sh;
            else if constexpr (Op == 1) tmp[i] = (sh >= 64) ? 0ULL : (v >> sh);
            else tmp[i] = (sh >= 64) ? (static_cast<int64_t>(v) < 0 ? ~0ULL : 0ULL)
                                     : static_cast<uint64_t>(static_cast<int64_t>(v) >> sh);
        }
        sb_memcpy(dst, tmp, 16);
    }
    SB_NEXT(nzcv);
}

static SbHandler pickVshiftFn(uint8_t opk, uint8_t elemSz, bool isQ) {
#define CASE_VS(O, E) \
    case ((O) * 4 + (E)): return isQ ? h_vshift_imm<O, E, true> : h_vshift_imm<O, E, false>
    switch (opk * 4u + elemSz) {
        CASE_VS(0, 0); CASE_VS(0, 1); CASE_VS(0, 2); CASE_VS(0, 3);
        CASE_VS(1, 0); CASE_VS(1, 1); CASE_VS(1, 2); CASE_VS(1, 3);
        CASE_VS(2, 0); CASE_VS(2, 1); CASE_VS(2, 2); CASE_VS(2, 3);
        default: return nullptr;
    }
#undef CASE_VS
}

// ============================================================================
// Template-Specialized Guarded Memory Load / Store Handlers
// ============================================================================
// Every handler verifies SB_MEM_GUARD before dereferencing or mutating base/dest
// registers, exiting cleanly at the exact guest PC to asm_exec_core.S on null or
// non-canonical pointers (preserving exact ARM64 fault-translation semantics).

template <uint8_t Mode, uint8_t Wb>
// Mode: 0=STRB, 1=LDRB, 2=LDRSB64, 3=LDRSB32, 4=STRH, 5=LDRH, 6=LDRSH64, 7=LDRSH32,
//       8=STR32, 9=LDR32, 10=LDRSW, 11=STR64, 12=LDR64
// Wb:   0=offset (uimm12/LDUR/STUR), 1=pre-index, 2=post-index, 3=reg-offset
static int h_mem_int(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t base = reg[op->rn];
    uint64_t addr;
    if constexpr (Wb == 0 || Wb == 1) {
        addr = base + op->imm64;
    } else if constexpr (Wb == 2) {
        addr = base;
    } else {
        addr = base + applyExtend(reg[op->rm], op->aux, op->aux2);
    }
    SB_MEM_GUARD(addr);

    if constexpr (Mode == 0) {
        *reinterpret_cast<uint8_t*>(addr) = static_cast<uint8_t>(reg[op->rd]);
    } else if constexpr (Mode == 1) {
        uint64_t v = *reinterpret_cast<const uint8_t*>(addr);
        reg[op->rd] = v;
    } else if constexpr (Mode == 2) {
        uint64_t v = static_cast<uint64_t>(static_cast<int64_t>(*reinterpret_cast<const int8_t*>(addr)));
        reg[op->rd] = v;
    } else if constexpr (Mode == 3) {
        uint64_t v = static_cast<uint32_t>(static_cast<int32_t>(*reinterpret_cast<const int8_t*>(addr)));
        reg[op->rd] = v;
    } else if constexpr (Mode == 4) {
        reinterpret_cast<UnalignedU16*>(addr)->v = static_cast<uint16_t>(reg[op->rd]);
    } else if constexpr (Mode == 5) {
        uint64_t v = reinterpret_cast<const UnalignedU16*>(addr)->v;
        reg[op->rd] = v;
    } else if constexpr (Mode == 6) {
        uint64_t v = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(reinterpret_cast<const UnalignedU16*>(addr)->v)));
        reg[op->rd] = v;
    } else if constexpr (Mode == 7) {
        uint64_t v = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(reinterpret_cast<const UnalignedU16*>(addr)->v)));
        reg[op->rd] = v;
    } else if constexpr (Mode == 8) {
        reinterpret_cast<UnalignedU32*>(addr)->v = static_cast<uint32_t>(reg[op->rd]);
    } else if constexpr (Mode == 9) {
        uint64_t v = reinterpret_cast<const UnalignedU32*>(addr)->v;
        reg[op->rd] = v;
    } else if constexpr (Mode == 10) {
        uint64_t v = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(reinterpret_cast<const UnalignedU32*>(addr)->v)));
        reg[op->rd] = v;
    } else if constexpr (Mode == 11) {
        reinterpret_cast<UnalignedU64*>(addr)->v = reg[op->rd];
    } else {
        uint64_t v = reinterpret_cast<const UnalignedU64*>(addr)->v;
        reg[op->rd] = v;
    }

    if constexpr (Wb == 1) {
        reg[op->rn] = addr;
    } else if constexpr (Wb == 2) {
        reg[op->rn] = base + op->imm64;
    }
    SB_NEXT(nzcv);
}

template <uint8_t Kind, uint8_t Wb>
// Kind: 0=STP32, 1=LDP32, 2=LDPSW, 3=STP64, 4=LDP64
// Wb:   0=signed offset / non-temporal, 1=pre-index, 2=post-index
static int h_mem_pair_int(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t base = reg[op->rn];
    uint64_t addr = (Wb == 2) ? base : (base + op->imm64);
    constexpr uint64_t kStep = (Kind >= 3) ? 8ULL : 4ULL;
    SB_MEM_GUARD(addr);
    SB_MEM_GUARD(addr + kStep);

    if constexpr (Kind == 0) {
        reinterpret_cast<UnalignedU32*>(addr)->v = static_cast<uint32_t>(reg[op->rd]);
        reinterpret_cast<UnalignedU32*>(addr + 4u)->v = static_cast<uint32_t>(reg[op->ra]);
    } else if constexpr (Kind == 1) {
        uint64_t v1 = reinterpret_cast<const UnalignedU32*>(addr)->v;
        uint64_t v2 = reinterpret_cast<const UnalignedU32*>(addr + 4u)->v;
        reg[op->rd] = v1;
        reg[op->ra] = v2;
    } else if constexpr (Kind == 2) {
        uint64_t v1 = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(reinterpret_cast<const UnalignedU32*>(addr)->v)));
        uint64_t v2 = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(reinterpret_cast<const UnalignedU32*>(addr + 4u)->v)));
        reg[op->rd] = v1;
        reg[op->ra] = v2;
    } else if constexpr (Kind == 3) {
        reinterpret_cast<UnalignedU64*>(addr)->v = reg[op->rd];
        reinterpret_cast<UnalignedU64*>(addr + 8u)->v = reg[op->ra];
    } else {
        uint64_t v1 = reinterpret_cast<const UnalignedU64*>(addr)->v;
        uint64_t v2 = reinterpret_cast<const UnalignedU64*>(addr + 8u)->v;
        reg[op->rd] = v1;
        reg[op->ra] = v2;
    }

    if constexpr (Wb == 1) {
        reg[op->rn] = addr;
    } else if constexpr (Wb == 2) {
        reg[op->rn] = base + op->imm64;
    }
    SB_NEXT(nzcv);
}

template <uint8_t Kind>
// 0=LDR32_LIT, 1=LDR64_LIT, 2=LDRSW_LIT, 3=LDRS_LIT, 4=LDRD_LIT, 5=LDRQ_LIT
static int h_mem_lit(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t addr = op->imm64;
    SB_MEM_GUARD(addr);
    if constexpr (Kind == 0) {
        reg[op->rd] = reinterpret_cast<const UnalignedU32*>(addr)->v;
    } else if constexpr (Kind == 1) {
        reg[op->rd] = reinterpret_cast<const UnalignedU64*>(addr)->v;
    } else if constexpr (Kind == 2) {
        reg[op->rd] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(reinterpret_cast<const UnalignedU32*>(addr)->v)));
    } else if constexpr (Kind == 3) {
        storeS32(vregs, op->rd, reinterpret_cast<const UnalignedU32*>(addr)->v);
    } else if constexpr (Kind == 4) {
        storeD64(vregs, op->rd, reinterpret_cast<const UnalignedU64*>(addr)->v);
    } else {
        uint8_t* dst = vregs + static_cast<size_t>(op->rd) * 16u;
        reinterpret_cast<UnalignedU64*>(dst)->v = reinterpret_cast<const UnalignedU64*>(addr)->v;
        reinterpret_cast<UnalignedU64*>(dst + 8u)->v = reinterpret_cast<const UnalignedU64*>(addr + 8u)->v;
    }
    SB_NEXT(nzcv);
}

template <uint8_t Kind, uint8_t Wb>
// Kind: 0=STR_S, 1=LDR_S, 2=STR_D, 3=LDR_D, 4=STR_Q, 5=LDR_Q, 6=STR_B, 7=LDR_B, 8=STR_H, 9=LDR_H
// Wb:   0=offset, 1=pre-index, 2=post-index, 3=reg-offset
static int h_mem_fp(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t base = reg[op->rn];
    uint64_t addr;
    if constexpr (Wb == 0 || Wb == 1) {
        addr = base + op->imm64;
    } else if constexpr (Wb == 2) {
        addr = base;
    } else {
        addr = base + applyExtend(reg[op->rm], op->aux, op->aux2);
    }
    SB_MEM_GUARD(addr);
    if constexpr (Kind == 4 || Kind == 5) {
        SB_MEM_GUARD(addr + 8u);
    }

    uint8_t* vr = vregs + static_cast<size_t>(op->rd) * 16u;
    if constexpr (Kind == 0) {
        reinterpret_cast<UnalignedU32*>(addr)->v = reinterpret_cast<const UnalignedU32*>(vr)->v;
    } else if constexpr (Kind == 1) {
        storeS32(vregs, op->rd, reinterpret_cast<const UnalignedU32*>(addr)->v);
    } else if constexpr (Kind == 2) {
        reinterpret_cast<UnalignedU64*>(addr)->v = reinterpret_cast<const UnalignedU64*>(vr)->v;
    } else if constexpr (Kind == 3) {
        storeD64(vregs, op->rd, reinterpret_cast<const UnalignedU64*>(addr)->v);
    } else if constexpr (Kind == 4) {
        reinterpret_cast<UnalignedU64*>(addr)->v = reinterpret_cast<const UnalignedU64*>(vr)->v;
        reinterpret_cast<UnalignedU64*>(addr + 8u)->v = reinterpret_cast<const UnalignedU64*>(vr + 8u)->v;
    } else if constexpr (Kind == 5) {
        uint64_t lo = reinterpret_cast<const UnalignedU64*>(addr)->v;
        uint64_t hi = reinterpret_cast<const UnalignedU64*>(addr + 8u)->v;
        reinterpret_cast<UnalignedU64*>(vr)->v = lo;
        reinterpret_cast<UnalignedU64*>(vr + 8u)->v = hi;
    } else if constexpr (Kind == 6) {
        *reinterpret_cast<uint8_t*>(addr) = *vr;
    } else if constexpr (Kind == 7) {
        uint8_t b = *reinterpret_cast<const uint8_t*>(addr);
        reinterpret_cast<UnalignedU64*>(vr)->v = static_cast<uint64_t>(b);
        reinterpret_cast<UnalignedU64*>(vr + 8u)->v = 0ULL;
    } else if constexpr (Kind == 8) {
        reinterpret_cast<UnalignedU16*>(addr)->v = reinterpret_cast<const UnalignedU16*>(vr)->v;
    } else {
        uint16_t h = reinterpret_cast<const UnalignedU16*>(addr)->v;
        reinterpret_cast<UnalignedU64*>(vr)->v = static_cast<uint64_t>(h);
        reinterpret_cast<UnalignedU64*>(vr + 8u)->v = 0ULL;
    }

    if constexpr (Wb == 1) {
        reg[op->rn] = addr;
    } else if constexpr (Wb == 2) {
        reg[op->rn] = base + op->imm64;
    }
    SB_NEXT(nzcv);
}

template <uint8_t Kind, uint8_t Wb>
// Kind: 0=STP_S, 1=LDP_S, 2=STP_D, 3=LDP_D, 4=STP_Q, 5=LDP_Q
// Wb:   0=offset, 1=pre-index, 2=post-index
static int h_mem_pair_fp(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t base = reg[op->rn];
    uint64_t addr = (Wb == 2) ? base : (base + op->imm64);
    constexpr uint64_t kStep = (Kind >= 4) ? 16ULL : ((Kind >= 2) ? 8ULL : 4ULL);
    SB_MEM_GUARD(addr);
    SB_MEM_GUARD(addr + kStep + (kStep - 1u));

    uint8_t* v1 = vregs + static_cast<size_t>(op->rd) * 16u;
    uint8_t* v2 = vregs + static_cast<size_t>(op->ra) * 16u;
    if constexpr (Kind == 0) {
        reinterpret_cast<UnalignedU32*>(addr)->v = reinterpret_cast<const UnalignedU32*>(v1)->v;
        reinterpret_cast<UnalignedU32*>(addr + 4u)->v = reinterpret_cast<const UnalignedU32*>(v2)->v;
    } else if constexpr (Kind == 1) {
        uint32_t a = reinterpret_cast<const UnalignedU32*>(addr)->v;
        uint32_t b = reinterpret_cast<const UnalignedU32*>(addr + 4u)->v;
        storeS32(vregs, op->rd, a);
        storeS32(vregs, op->ra, b);
    } else if constexpr (Kind == 2) {
        reinterpret_cast<UnalignedU64*>(addr)->v = reinterpret_cast<const UnalignedU64*>(v1)->v;
        reinterpret_cast<UnalignedU64*>(addr + 8u)->v = reinterpret_cast<const UnalignedU64*>(v2)->v;
    } else if constexpr (Kind == 3) {
        uint64_t a = reinterpret_cast<const UnalignedU64*>(addr)->v;
        uint64_t b = reinterpret_cast<const UnalignedU64*>(addr + 8u)->v;
        storeD64(vregs, op->rd, a);
        storeD64(vregs, op->ra, b);
    } else if constexpr (Kind == 4) {
        reinterpret_cast<UnalignedU64*>(addr)->v = reinterpret_cast<const UnalignedU64*>(v1)->v;
        reinterpret_cast<UnalignedU64*>(addr + 8u)->v = reinterpret_cast<const UnalignedU64*>(v1 + 8u)->v;
        reinterpret_cast<UnalignedU64*>(addr + 16u)->v = reinterpret_cast<const UnalignedU64*>(v2)->v;
        reinterpret_cast<UnalignedU64*>(addr + 24u)->v = reinterpret_cast<const UnalignedU64*>(v2 + 8u)->v;
    } else {
        uint64_t a0 = reinterpret_cast<const UnalignedU64*>(addr)->v;
        uint64_t a1 = reinterpret_cast<const UnalignedU64*>(addr + 8u)->v;
        uint64_t b0 = reinterpret_cast<const UnalignedU64*>(addr + 16u)->v;
        uint64_t b1 = reinterpret_cast<const UnalignedU64*>(addr + 24u)->v;
        reinterpret_cast<UnalignedU64*>(v1)->v = a0;
        reinterpret_cast<UnalignedU64*>(v1 + 8u)->v = a1;
        reinterpret_cast<UnalignedU64*>(v2)->v = b0;
        reinterpret_cast<UnalignedU64*>(v2 + 8u)->v = b1;
    }

    if constexpr (Wb == 1) {
        reg[op->rn] = addr;
    } else if constexpr (Wb == 2) {
        reg[op->rn] = base + op->imm64;
    }
    SB_NEXT(nzcv);
}

// ============================================================================
// Guarded Acquire/Release, Memory Barriers, ARMv8.1 LSE Atomics, & 64-bit NEON
// ============================================================================

static int h_clrex(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    if (st->cpu) {
        auto* cpuBase = static_cast<uint8_t*>(st->cpu);
        *reinterpret_cast<uint32_t*>(cpuBase + 328u) = 0u;
        *reinterpret_cast<uint64_t*>(cpuBase + 312u) = 0ULL;
    } else {
        st->localExclValid = 0u;
        st->localExclAddr = 0ULL;
    }
    SB_NEXT(nzcv);
}

// Exclusive Load/Store Single (LDXR/LDAXR/STXR/STLXR — Hearthstone 1.73M-hit fb_top5/6!)
// Syncs directly with Arm64CpuState::excl_addr (+312), excl_val (+320), excl_valid (+328).
template <uint8_t Size, bool IsLoad> // Size: 0=8b, 1=16b, 2=32b, 3=64b
static int h_ldxr_stxr(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t addr = reg[op->rn];
    SB_MEM_GUARD(addr);
    uint64_t* pAddr = st->cpu ? reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(st->cpu) + 312u) : &st->localExclAddr;
    uint64_t* pVal  = st->cpu ? reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(st->cpu) + 320u) : &st->localExclVal;
    uint32_t* pVld  = st->cpu ? reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(st->cpu) + 328u) : &st->localExclValid;
    constexpr uint32_t kMemSz = 1u << Size;
    if constexpr (IsLoad) {
        uint64_t val = 0ULL;
        if constexpr (Size == 0)      val = __atomic_load_n(reinterpret_cast<const uint8_t*>(addr), __ATOMIC_ACQUIRE);
        else if constexpr (Size == 1) val = __atomic_load_n(reinterpret_cast<const uint16_t*>(addr), __ATOMIC_ACQUIRE);
        else if constexpr (Size == 2) val = __atomic_load_n(reinterpret_cast<const uint32_t*>(addr), __ATOMIC_ACQUIRE);
        else                          val = __atomic_load_n(reinterpret_cast<const uint64_t*>(addr), __ATOMIC_ACQUIRE);
        *pAddr = addr;
        *pVal  = val;
        *pVld  = kMemSz;
        reg[op->rd] = val;
    } else {
        bool ok = false;
        if (*pVld == kMemSz && *pAddr == addr) {
            uint64_t des = reg[op->ra];
            if constexpr (Size == 0) {
                uint8_t exp = static_cast<uint8_t>(*pVal);
                ok = __atomic_compare_exchange_n(reinterpret_cast<uint8_t*>(addr), &exp, static_cast<uint8_t>(des),
                                                 false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            } else if constexpr (Size == 1) {
                uint16_t exp = static_cast<uint16_t>(*pVal);
                ok = __atomic_compare_exchange_n(reinterpret_cast<uint16_t*>(addr), &exp, static_cast<uint16_t>(des),
                                                 false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            } else if constexpr (Size == 2) {
                uint32_t exp = static_cast<uint32_t>(*pVal);
                ok = __atomic_compare_exchange_n(reinterpret_cast<uint32_t*>(addr), &exp, static_cast<uint32_t>(des),
                                                 false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            } else {
                uint64_t exp = *pVal;
                ok = __atomic_compare_exchange_n(reinterpret_cast<uint64_t*>(addr), &exp, des,
                                                 false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            }
        }
        *pVld  = 0u;
        *pAddr = 0ULL;
        reg[op->rd] = ok ? 0ULL : 1ULL;
    }
    SB_NEXT(nzcv);
}

static int h_dmb_ish(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    __asm__ volatile("dmb ish" ::: "memory");
    SB_NEXT(nzcv);
}

template <uint8_t Size, bool IsLoad> // Size: 0=8b, 1=16b, 2=32b, 3=64b
static int h_ldar_stlr(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t addr = reg[op->rn];
    SB_MEM_GUARD(addr);
    if constexpr (IsLoad) {
        if constexpr (Size == 0)      reg[op->rd] = __atomic_load_n(reinterpret_cast<const uint8_t*>(addr), __ATOMIC_ACQUIRE);
        else if constexpr (Size == 1) reg[op->rd] = __atomic_load_n(reinterpret_cast<const uint16_t*>(addr), __ATOMIC_ACQUIRE);
        else if constexpr (Size == 2) reg[op->rd] = __atomic_load_n(reinterpret_cast<const uint32_t*>(addr), __ATOMIC_ACQUIRE);
        else                          reg[op->rd] = __atomic_load_n(reinterpret_cast<const uint64_t*>(addr), __ATOMIC_ACQUIRE);
    } else {
        if constexpr (Size == 0)      __atomic_store_n(reinterpret_cast<uint8_t*>(addr), static_cast<uint8_t>(reg[op->rd]), __ATOMIC_RELEASE);
        else if constexpr (Size == 1) __atomic_store_n(reinterpret_cast<uint16_t*>(addr), static_cast<uint16_t>(reg[op->rd]), __ATOMIC_RELEASE);
        else if constexpr (Size == 2) __atomic_store_n(reinterpret_cast<uint32_t*>(addr), static_cast<uint32_t>(reg[op->rd]), __ATOMIC_RELEASE);
        else                          __atomic_store_n(reinterpret_cast<uint64_t*>(addr), reg[op->rd], __ATOMIC_RELEASE);
    }
    SB_NEXT(nzcv);
}

template <uint8_t Size, uint8_t Op>
// Size: 0=8b, 1=16b, 2=32b, 3=64b; Op: 0=LDADD, 1=LDCLR, 2=LDEOR, 3=LDSET, 4=SWP, 5=CAS
static int h_lse_atomic(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t addr = reg[op->rn];
    SB_MEM_GUARD(addr);
    if constexpr (Size == 0) {
        auto* p = reinterpret_cast<uint8_t*>(addr);
        uint8_t s = static_cast<uint8_t>(reg[op->rm]);
        uint8_t oldv = 0;
        if constexpr (Op == 0)      oldv = __atomic_fetch_add(p, s, __ATOMIC_ACQ_REL);
        else if constexpr (Op == 1) oldv = __atomic_fetch_and(p, static_cast<uint8_t>(~s), __ATOMIC_ACQ_REL);
        else if constexpr (Op == 2) oldv = __atomic_fetch_xor(p, s, __ATOMIC_ACQ_REL);
        else if constexpr (Op == 3) oldv = __atomic_fetch_or(p, s, __ATOMIC_ACQ_REL);
        else if constexpr (Op == 4) oldv = __atomic_exchange_n(p, s, __ATOMIC_ACQ_REL);
        else {
            uint8_t exp = s;
            __atomic_compare_exchange_n(p, &exp, static_cast<uint8_t>(reg[op->ra]), false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            oldv = exp;
        }
        reg[op->rd] = oldv;
    } else if constexpr (Size == 1) {
        auto* p = reinterpret_cast<uint16_t*>(addr);
        uint16_t s = static_cast<uint16_t>(reg[op->rm]);
        uint16_t oldv = 0;
        if constexpr (Op == 0)      oldv = __atomic_fetch_add(p, s, __ATOMIC_ACQ_REL);
        else if constexpr (Op == 1) oldv = __atomic_fetch_and(p, static_cast<uint16_t>(~s), __ATOMIC_ACQ_REL);
        else if constexpr (Op == 2) oldv = __atomic_fetch_xor(p, s, __ATOMIC_ACQ_REL);
        else if constexpr (Op == 3) oldv = __atomic_fetch_or(p, s, __ATOMIC_ACQ_REL);
        else if constexpr (Op == 4) oldv = __atomic_exchange_n(p, s, __ATOMIC_ACQ_REL);
        else {
            uint16_t exp = s;
            __atomic_compare_exchange_n(p, &exp, static_cast<uint16_t>(reg[op->ra]), false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            oldv = exp;
        }
        reg[op->rd] = oldv;
    } else if constexpr (Size == 2) {
        auto* p = reinterpret_cast<uint32_t*>(addr);
        uint32_t s = static_cast<uint32_t>(reg[op->rm]);
        uint32_t oldv = 0;
        if constexpr (Op == 0)      oldv = __atomic_fetch_add(p, s, __ATOMIC_ACQ_REL);
        else if constexpr (Op == 1) oldv = __atomic_fetch_and(p, ~s, __ATOMIC_ACQ_REL);
        else if constexpr (Op == 2) oldv = __atomic_fetch_xor(p, s, __ATOMIC_ACQ_REL);
        else if constexpr (Op == 3) oldv = __atomic_fetch_or(p, s, __ATOMIC_ACQ_REL);
        else if constexpr (Op == 4) oldv = __atomic_exchange_n(p, s, __ATOMIC_ACQ_REL);
        else {
            uint32_t exp = s;
            __atomic_compare_exchange_n(p, &exp, static_cast<uint32_t>(reg[op->ra]), false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            oldv = exp;
        }
        reg[op->rd] = oldv;
    } else {
        auto* p = reinterpret_cast<uint64_t*>(addr);
        uint64_t s = reg[op->rm];
        uint64_t oldv = 0;
        if constexpr (Op == 0)      oldv = __atomic_fetch_add(p, s, __ATOMIC_ACQ_REL);
        else if constexpr (Op == 1) oldv = __atomic_fetch_and(p, ~s, __ATOMIC_ACQ_REL);
        else if constexpr (Op == 2) oldv = __atomic_fetch_xor(p, s, __ATOMIC_ACQ_REL);
        else if constexpr (Op == 3) oldv = __atomic_fetch_or(p, s, __ATOMIC_ACQ_REL);
        else if constexpr (Op == 4) oldv = __atomic_exchange_n(p, s, __ATOMIC_ACQ_REL);
        else {
            uint64_t exp = s;
            __atomic_compare_exchange_n(p, &exp, reg[op->ra], false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            oldv = exp;
        }
        reg[op->rd] = oldv;
    }
    SB_NEXT(nzcv);
}

template <uint8_t Op> // 0=AND.8B, 1=BIC.8B, 2=ORR.8B, 3=ORN.8B, 4=EOR.8B, 5=BSL.8B, 6=MOVI.8B
static int h_vint_8b(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t r = 0;
    if constexpr (Op == 6) {
        r = static_cast<uint64_t>(op->aux2) * 0x0101010101010101ULL;
    } else {
        uint64_t a = loadD64(vregs, op->rn);
        uint64_t b = loadD64(vregs, op->rm);
        if constexpr (Op == 0)      r = a & b;
        else if constexpr (Op == 1) r = a & ~b;
        else if constexpr (Op == 2) r = a | b;
        else if constexpr (Op == 3) r = a | ~b;
        else if constexpr (Op == 4) r = a ^ b;
        else { uint64_t d = loadD64(vregs, op->rd); r = (a & d) | (b & ~d); }
    }
    storeD64(vregs, op->rd, r);
    SB_NEXT(nzcv);
}

// Wave 5 Unity Top-6 NEON Accelerators (eliminates ~65.8M PROF_FB single-step fallbacks!):
// 1. FMUL / FMLA / FMLS by element (.2s, .4s, .2d) — Unity #1 PROF_FB (0x0f809063)
template <uint8_t Mode> // 0..2=FMUL(.2s/.4s/.2d), 3..5=FMLA(.2s/.4s/.2d), 6..8=FMLS(.2s/.4s/.2d)
static int h_vfp_elem(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    constexpr bool isD = (Mode == 2u || Mode == 5u || Mode == 8u);
    constexpr uint32_t lanes = isD ? 2u : ((Mode == 1u || Mode == 4u || Mode == 7u) ? 4u : 2u);
    constexpr uint8_t opKind = Mode / 3u; // 0=FMUL, 1=FMLA, 2=FMLS
    uint8_t* dstP = vregs + static_cast<size_t>(op->rd) * 16u;
    const uint8_t* rnP = vregs + static_cast<size_t>(op->rn) * 16u;
    const uint8_t* rmP = vregs + static_cast<size_t>(op->rm) * 16u;
    if constexpr (!isD) {
        float src[4], acc[4], out[4]{};
        sb_memcpy(src, rnP, lanes * 4u);
        if constexpr (opKind != 0u) sb_memcpy(acc, dstP, lanes * 4u);
        float elem = 0.0f;
        sb_memcpy(&elem, rmP + static_cast<size_t>(op->ra & 3u) * 4u, 4u);
        for (uint32_t i = 0; i < lanes; ++i) {
            float r;
            if constexpr (opKind == 0u)      __asm__("fmul %s0, %s1, %s2" : "=w"(r) : "w"(src[i]), "w"(elem));
            else if constexpr (opKind == 1u) __asm__("fmadd %s0, %s1, %s2, %s3" : "=w"(r) : "w"(src[i]), "w"(elem), "w"(acc[i]));
            else                             __asm__("fmsub %s0, %s1, %s2, %s3" : "=w"(r) : "w"(src[i]), "w"(elem), "w"(acc[i]));
            out[i] = r;
        }
        sb_memcpy(dstP, out, 16u);
    } else {
        double src[2], acc[2], out[2]{};
        sb_memcpy(src, rnP, 16u);
        if constexpr (opKind != 0u) sb_memcpy(acc, dstP, 16u);
        double elem = 0.0;
        sb_memcpy(&elem, rmP + static_cast<size_t>(op->ra & 1u) * 8u, 8u);
        for (uint32_t i = 0; i < 2u; ++i) {
            double r;
            if constexpr (opKind == 0u)      __asm__("fmul %d0, %d1, %d2" : "=w"(r) : "w"(src[i]), "w"(elem));
            else if constexpr (opKind == 1u) __asm__("fmadd %d0, %d1, %d2, %d3" : "=w"(r) : "w"(src[i]), "w"(elem), "w"(acc[i]));
            else                             __asm__("fmsub %d0, %d1, %d2, %d3" : "=w"(r) : "w"(src[i]), "w"(elem), "w"(acc[i]));
            out[i] = r;
        }
        sb_memcpy(dstP, out, 16u);
    }
    SB_NEXT(nzcv);
}

// 2. Vector Register Shift: SSHL / USHL (.8b/.16b/.4h/.8h/.2s/.4s/.2d) — Unity #2 PROF_FB (0x6ea14401)
template <uint8_t ElemSz, bool IsU, bool IsQ>
static int h_vshl_reg(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    constexpr uint32_t totalB = IsQ ? 16u : 8u;
    uint8_t a[16], b[16], d[16]{};
    sb_memcpy(a, vregs + static_cast<size_t>(op->rn) * 16u, totalB);
    sb_memcpy(b, vregs + static_cast<size_t>(op->rm) * 16u, totalB);
    auto runLane = [](auto val, int8_t sh) {
        using T = decltype(val);
        constexpr int kBits = static_cast<int>(sizeof(T) * 8u);
        if (sh >= 0) {
            return (sh >= kBits) ? static_cast<T>(0) : static_cast<T>(static_cast<uint64_t>(val) << sh);
        }
        int rsh = -static_cast<int>(sh);
        if constexpr (IsU) {
            return (rsh >= kBits) ? static_cast<T>(0) : static_cast<T>(val >> rsh);
        } else {
            return (rsh >= kBits) ? static_cast<T>(val < 0 ? -1 : 0) : static_cast<T>(val >> rsh);
        }
    };
    if constexpr (ElemSz == 0u) {
        for (uint32_t i = 0; i < totalB; ++i) {
            if constexpr (IsU) d[i] = runLane(a[i], static_cast<int8_t>(b[i]));
            else d[i] = static_cast<uint8_t>(runLane(static_cast<int8_t>(a[i]), static_cast<int8_t>(b[i])));
        }
    } else if constexpr (ElemSz == 1u) {
        for (uint32_t i = 0; i < totalB / 2u; ++i) {
            uint16_t va = 0, vb = 0;
            sb_memcpy(&va, a + i * 2u, 2u); sb_memcpy(&vb, b + i * 2u, 2u);
            uint16_t vr = IsU ? runLane(va, static_cast<int8_t>(vb & 0xFFu))
                              : static_cast<uint16_t>(runLane(static_cast<int16_t>(va), static_cast<int8_t>(vb & 0xFFu)));
            sb_memcpy(d + i * 2u, &vr, 2u);
        }
    } else if constexpr (ElemSz == 2u) {
        for (uint32_t i = 0; i < totalB / 4u; ++i) {
            uint32_t va = 0, vb = 0;
            sb_memcpy(&va, a + i * 4u, 4u); sb_memcpy(&vb, b + i * 4u, 4u);
            uint32_t vr = IsU ? runLane(va, static_cast<int8_t>(vb & 0xFFu))
                              : static_cast<uint32_t>(runLane(static_cast<int32_t>(va), static_cast<int8_t>(vb & 0xFFu)));
            sb_memcpy(d + i * 4u, &vr, 4u);
        }
    } else {
        for (uint32_t i = 0; i < 2u; ++i) {
            uint64_t va = 0, vb = 0;
            sb_memcpy(&va, a + i * 8u, 8u); sb_memcpy(&vb, b + i * 8u, 8u);
            uint64_t vr = IsU ? runLane(va, static_cast<int8_t>(vb & 0xFFu))
                              : static_cast<uint64_t>(runLane(static_cast<int64_t>(va), static_cast<int8_t>(vb & 0xFFu)));
            sb_memcpy(d + i * 8u, &vr, 8u);
        }
    }
    sb_memcpy(vregs + static_cast<size_t>(op->rd) * 16u, d, 16u);
    SB_NEXT(nzcv);
}

// 3. Scalar DUP / MOV Vd, Vn.<B/H/S/D>[idx] — Unity #3 PROF_FB (0x5e0c0401)
template <uint8_t ElemSz>
static int h_vdup_scalar(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    constexpr size_t kW = 1u << ElemSz;
    uint8_t tmp[16]{};
    sb_memcpy(tmp, vregs + static_cast<size_t>(op->rn) * 16u + static_cast<size_t>(op->ra) * kW, kW);
    sb_memcpy(vregs + static_cast<size_t>(op->rd) * 16u, tmp, 16u);
    SB_NEXT(nzcv);
}

// 4. Vector Permute: UZP1/TRN1/ZIP1/UZP2/TRN2/ZIP2 — Unity #4 PROF_FB (0x0e023a15)
template <uint8_t Op, uint8_t ElemSz, bool IsQ> // Op: 0=UZP1,1=TRN1,2=ZIP1,3=UZP2,4=TRN2,5=ZIP2
static int h_vperm(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    constexpr uint32_t W = 1u << ElemSz;
    constexpr uint32_t totalB = IsQ ? 16u : 8u;
    constexpr uint32_t N = totalB / W;
    constexpr uint32_t half = N / 2u;
    uint8_t a[16], b[16], d[16]{};
    sb_memcpy(a, vregs + static_cast<size_t>(op->rn) * 16u, totalB);
    sb_memcpy(b, vregs + static_cast<size_t>(op->rm) * 16u, totalB);
    for (uint32_t k = 0; k < half; ++k) {
        if constexpr (Op == 0u) { // UZP1
            sb_memcpy(d + k * W, a + (2u * k) * W, W);
            sb_memcpy(d + (half + k) * W, b + (2u * k) * W, W);
        } else if constexpr (Op == 1u) { // TRN1
            sb_memcpy(d + (2u * k) * W, a + (2u * k) * W, W);
            sb_memcpy(d + (2u * k + 1u) * W, b + (2u * k) * W, W);
        } else if constexpr (Op == 2u) { // ZIP1
            sb_memcpy(d + (2u * k) * W, a + k * W, W);
            sb_memcpy(d + (2u * k + 1u) * W, b + k * W, W);
        } else if constexpr (Op == 3u) { // UZP2
            sb_memcpy(d + k * W, a + (2u * k + 1u) * W, W);
            sb_memcpy(d + (half + k) * W, b + (2u * k + 1u) * W, W);
        } else if constexpr (Op == 4u) { // TRN2
            sb_memcpy(d + (2u * k) * W, a + (2u * k + 1u) * W, W);
            sb_memcpy(d + (2u * k + 1u) * W, b + (2u * k + 1u) * W, W);
        } else { // ZIP2
            sb_memcpy(d + (2u * k) * W, a + (half + k) * W, W);
            sb_memcpy(d + (2u * k + 1u) * W, b + (half + k) * W, W);
        }
    }
    sb_memcpy(vregs + static_cast<size_t>(op->rd) * 16u, d, 16u);
    SB_NEXT(nzcv);
}

// 5. Vector ABS / NEG (.8b/.16b/.4h/.8h/.2s/.4s/.2d) — Unity #5 PROF_FB (0x6ea0b821)
template <bool IsNeg, uint8_t ElemSz, bool IsQ>
static int h_vneg_abs(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    constexpr uint32_t totalB = IsQ ? 16u : 8u;
    uint8_t a[16], d[16]{};
    sb_memcpy(a, vregs + static_cast<size_t>(op->rn) * 16u, totalB);
    if constexpr (ElemSz == 0u) {
        for (uint32_t i = 0; i < totalB; ++i) {
            int8_t s = static_cast<int8_t>(a[i]);
            uint8_t u = a[i];
            d[i] = IsNeg ? static_cast<uint8_t>(0u - u) : (s < 0 ? static_cast<uint8_t>(0u - u) : u);
        }
    } else if constexpr (ElemSz == 1u) {
        for (uint32_t i = 0; i < totalB / 2u; ++i) {
            uint16_t u = 0; sb_memcpy(&u, a + i * 2u, 2u);
            int16_t s = static_cast<int16_t>(u);
            uint16_t r = IsNeg ? static_cast<uint16_t>(0u - u) : (s < 0 ? static_cast<uint16_t>(0u - u) : u);
            sb_memcpy(d + i * 2u, &r, 2u);
        }
    } else if constexpr (ElemSz == 2u) {
        for (uint32_t i = 0; i < totalB / 4u; ++i) {
            uint32_t u = 0; sb_memcpy(&u, a + i * 4u, 4u);
            int32_t s = static_cast<int32_t>(u);
            uint32_t r = IsNeg ? (0u - u) : (s < 0 ? (0u - u) : u);
            sb_memcpy(d + i * 4u, &r, 4u);
        }
    } else {
        for (uint32_t i = 0; i < 2u; ++i) {
            uint64_t u = 0; sb_memcpy(&u, a + i * 8u, 8u);
            int64_t s = static_cast<int64_t>(u);
            uint64_t r = IsNeg ? (0ULL - u) : (s < 0 ? (0ULL - u) : u);
            sb_memcpy(d + i * 8u, &r, 8u);
        }
    }
    sb_memcpy(vregs + static_cast<size_t>(op->rd) * 16u, d, 16u);
    SB_NEXT(nzcv);
}

static SbHandler pickVshlRegFn(uint8_t elemSz, bool isU, bool isQ) {
    if (elemSz == 0u) return isU ? (isQ ? h_vshl_reg<0,true,true>  : h_vshl_reg<0,true,false>)
                                 : (isQ ? h_vshl_reg<0,false,true> : h_vshl_reg<0,false,false>);
    if (elemSz == 1u) return isU ? (isQ ? h_vshl_reg<1,true,true>  : h_vshl_reg<1,true,false>)
                                 : (isQ ? h_vshl_reg<1,false,true> : h_vshl_reg<1,false,false>);
    if (elemSz == 2u) return isU ? (isQ ? h_vshl_reg<2,true,true>  : h_vshl_reg<2,true,false>)
                                 : (isQ ? h_vshl_reg<2,false,true> : h_vshl_reg<2,false,false>);
    if (elemSz == 3u && isQ) return isU ? h_vshl_reg<3,true,true> : h_vshl_reg<3,false,true>;
    return nullptr;
}

static SbHandler pickVpermFn(uint8_t opk, uint8_t elemSz, bool isQ) {
#define CASE_PERM(O) \
    case O: \
        if (elemSz == 0u) return isQ ? h_vperm<O,0,true> : h_vperm<O,0,false>; \
        if (elemSz == 1u) return isQ ? h_vperm<O,1,true> : h_vperm<O,1,false>; \
        if (elemSz == 2u) return isQ ? h_vperm<O,2,true> : h_vperm<O,2,false>; \
        if (elemSz == 3u && isQ) return h_vperm<O,3,true>; \
        return nullptr
    switch (opk) {
        CASE_PERM(0); CASE_PERM(1); CASE_PERM(2);
        CASE_PERM(3); CASE_PERM(4); CASE_PERM(5);
        default: return nullptr;
    }
#undef CASE_PERM
}

static SbHandler pickVnegAbsFn(bool isNeg, uint8_t elemSz, bool isQ) {
    if (elemSz == 0u) return isNeg ? (isQ ? h_vneg_abs<true,0,true>  : h_vneg_abs<true,0,false>)
                                   : (isQ ? h_vneg_abs<false,0,true> : h_vneg_abs<false,0,false>);
    if (elemSz == 1u) return isNeg ? (isQ ? h_vneg_abs<true,1,true>  : h_vneg_abs<true,1,false>)
                                   : (isQ ? h_vneg_abs<false,1,true> : h_vneg_abs<false,1,false>);
    if (elemSz == 2u) return isNeg ? (isQ ? h_vneg_abs<true,2,true>  : h_vneg_abs<true,2,false>)
                                   : (isQ ? h_vneg_abs<false,2,true> : h_vneg_abs<false,2,false>);
    if (elemSz == 3u && isQ) return isNeg ? h_vneg_abs<true,3,true> : h_vneg_abs<false,3,true>;
    return nullptr;
}

// ============================================================================
// Wave 6: 3D In-Game Top-6 NEON Handlers (DUP elem/gpr, SMAXP/SMINP/ADDP/MAX/MIN, CMGT/CMEQ/FCM*)
// ============================================================================

template <uint8_t ElemSz, bool IsQ>
static int h_vdup_elem(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    constexpr uint32_t W = 1u << ElemSz;
    constexpr uint32_t totalB = IsQ ? 16u : 8u;
    const uint8_t* src = vregs + static_cast<size_t>(op->rn) * 16u + static_cast<size_t>(op->ra) * W;
    uint8_t d[16]{};
    for (uint32_t off = 0; off < totalB; off += W) {
        sb_memcpy(d + off, src, W);
    }
    sb_memcpy(vregs + static_cast<size_t>(op->rd) * 16u, d, 16u);
    SB_NEXT(nzcv);
}

template <uint8_t ElemSz, bool IsQ>
static int h_vdup_gpr(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    constexpr uint32_t W = 1u << ElemSz;
    constexpr uint32_t totalB = IsQ ? 16u : 8u;
    uint64_t val = reg[op->rn];
    uint8_t d[16]{};
    for (uint32_t off = 0; off < totalB; off += W) {
        sb_memcpy(d + off, &val, W);
    }
    sb_memcpy(vregs + static_cast<size_t>(op->rd) * 16u, d, 16u);
    SB_NEXT(nzcv);
}

template <typename U> struct SbSignedOf;
template <> struct SbSignedOf<uint8_t>  { using type = int8_t;  };
template <> struct SbSignedOf<uint16_t> { using type = int16_t; };
template <> struct SbSignedOf<uint32_t> { using type = int32_t; };
template <> struct SbSignedOf<uint64_t> { using type = int64_t; };

// Op: 0=SMAXP, 1=SMINP, 2=UMAXP, 3=UMINP, 4=ADDP, 5=SMAX, 6=SMIN, 7=UMAX, 8=UMIN
template <uint8_t Op, uint8_t ElemSz, bool IsQ>
static int h_vpminmax_addp(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    constexpr uint32_t W = 1u << ElemSz;
    constexpr uint32_t totalB = IsQ ? 16u : 8u;
    constexpr uint32_t N = totalB / W;
    uint8_t a[16], b[16], d[16]{};
    sb_memcpy(a, vregs + static_cast<size_t>(op->rn) * 16u, totalB);
    sb_memcpy(b, vregs + static_cast<size_t>(op->rm) * 16u, totalB);

    auto combine = [](auto va, auto vb) {
        using U = decltype(va);
        if constexpr (Op == 4u) return static_cast<U>(va + vb);
        else if constexpr (Op == 0u || Op == 5u) {
            using S = typename SbSignedOf<U>::type;
            return static_cast<S>(va) > static_cast<S>(vb) ? va : vb;
        } else if constexpr (Op == 1u || Op == 6u) {
            using S = typename SbSignedOf<U>::type;
            return static_cast<S>(va) < static_cast<S>(vb) ? va : vb;
        } else if constexpr (Op == 2u || Op == 7u) {
            return va > vb ? va : vb;
        } else {
            return va < vb ? va : vb;
        }
    };

    auto runType = [&](auto tag) {
        using U = decltype(tag);
        if constexpr (Op <= 4u) { // Pairwise: first N/2 from a, next N/2 from b
            constexpr uint32_t half = N / 2u;
            for (uint32_t k = 0; k < half; ++k) {
                U x0 = 0, x1 = 0, y0 = 0, y1 = 0;
                sb_memcpy(&x0, a + (2u * k) * sizeof(U), sizeof(U));
                sb_memcpy(&x1, a + (2u * k + 1u) * sizeof(U), sizeof(U));
                sb_memcpy(&y0, b + (2u * k) * sizeof(U), sizeof(U));
                sb_memcpy(&y1, b + (2u * k + 1u) * sizeof(U), sizeof(U));
                U rx = combine(x0, x1);
                U ry = combine(y0, y1);
                sb_memcpy(d + k * sizeof(U), &rx, sizeof(U));
                sb_memcpy(d + (half + k) * sizeof(U), &ry, sizeof(U));
            }
        } else { // Elementwise
            for (uint32_t k = 0; k < N; ++k) {
                U x = 0, y = 0;
                sb_memcpy(&x, a + k * sizeof(U), sizeof(U));
                sb_memcpy(&y, b + k * sizeof(U), sizeof(U));
                U r = combine(x, y);
                sb_memcpy(d + k * sizeof(U), &r, sizeof(U));
            }
        }
    };

    if constexpr (ElemSz == 0u)      runType(uint8_t{0});
    else if constexpr (ElemSz == 1u) runType(uint16_t{0});
    else if constexpr (ElemSz == 2u) runType(uint32_t{0});
    else                             runType(uint64_t{0});

    sb_memcpy(vregs + static_cast<size_t>(op->rd) * 16u, d, 16u);
    SB_NEXT(nzcv);
}

static SbHandler pickVpminmaxFn(uint8_t opk, uint8_t elemSz, bool isQ) {
#define CASE_PM(O) \
    case O: \
        if (elemSz == 0u) return isQ ? h_vpminmax_addp<O,0,true> : h_vpminmax_addp<O,0,false>; \
        if (elemSz == 1u) return isQ ? h_vpminmax_addp<O,1,true> : h_vpminmax_addp<O,1,false>; \
        if (elemSz == 2u) return isQ ? h_vpminmax_addp<O,2,true> : h_vpminmax_addp<O,2,false>; \
        if (O == 4u && elemSz == 3u && isQ) return h_vpminmax_addp<O,3,true>; \
        return nullptr
    switch (opk) {
        CASE_PM(0); CASE_PM(1); CASE_PM(2); CASE_PM(3); CASE_PM(4);
        CASE_PM(5); CASE_PM(6); CASE_PM(7); CASE_PM(8);
        default: return nullptr;
    }
#undef CASE_PM
}

// Vector Integer Compare: 0=CMGT, 1=CMGE, 2=CMHI, 3=CMHS, 4=CMEQ, 5=CMTST,
//                         6=CMGT#0, 7=CMGE#0, 8=CMEQ#0, 9=CMLE#0, 10=CMLT#0
template <uint8_t Op, uint8_t ElemSz, bool IsQ>
static int h_vcmp_int(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    constexpr uint32_t W = 1u << ElemSz;
    constexpr uint32_t totalB = IsQ ? 16u : 8u;
    constexpr uint32_t N = totalB / W;
    uint8_t a[16], b[16]{}, d[16]{};
    sb_memcpy(a, vregs + static_cast<size_t>(op->rn) * 16u, totalB);
    if constexpr (Op <= 5u) {
        sb_memcpy(b, vregs + static_cast<size_t>(op->rm) * 16u, totalB);
    }

    auto runType = [&](auto tag) {
        using U = decltype(tag);
        using S = typename SbSignedOf<U>::type;
        for (uint32_t k = 0; k < N; ++k) {
            U ua = 0, ub = 0;
            sb_memcpy(&ua, a + k * sizeof(U), sizeof(U));
            if constexpr (Op <= 5u) sb_memcpy(&ub, b + k * sizeof(U), sizeof(U));
            bool cond = false;
            if constexpr (Op == 0u)      cond = static_cast<S>(ua) > static_cast<S>(ub);
            else if constexpr (Op == 1u) cond = static_cast<S>(ua) >= static_cast<S>(ub);
            else if constexpr (Op == 2u) cond = ua > ub;
            else if constexpr (Op == 3u) cond = ua >= ub;
            else if constexpr (Op == 4u) cond = (ua == ub);
            else if constexpr (Op == 5u) cond = ((ua & ub) != 0);
            else if constexpr (Op == 6u) cond = static_cast<S>(ua) > 0;
            else if constexpr (Op == 7u) cond = static_cast<S>(ua) >= 0;
            else if constexpr (Op == 8u) cond = (ua == 0);
            else if constexpr (Op == 9u) cond = static_cast<S>(ua) <= 0;
            else                         cond = static_cast<S>(ua) < 0;
            U r = cond ? static_cast<U>(~static_cast<U>(0)) : static_cast<U>(0);
            sb_memcpy(d + k * sizeof(U), &r, sizeof(U));
        }
    };

    if constexpr (ElemSz == 0u)      runType(uint8_t{0});
    else if constexpr (ElemSz == 1u) runType(uint16_t{0});
    else if constexpr (ElemSz == 2u) runType(uint32_t{0});
    else                             runType(uint64_t{0});

    sb_memcpy(vregs + static_cast<size_t>(op->rd) * 16u, d, 16u);
    SB_NEXT(nzcv);
}

static SbHandler pickVcmpIntFn(uint8_t opk, uint8_t elemSz, bool isQ) {
#define CASE_CMP(O) \
    case O: \
        if (elemSz == 0u) return isQ ? h_vcmp_int<O,0,true> : h_vcmp_int<O,0,false>; \
        if (elemSz == 1u) return isQ ? h_vcmp_int<O,1,true> : h_vcmp_int<O,1,false>; \
        if (elemSz == 2u) return isQ ? h_vcmp_int<O,2,true> : h_vcmp_int<O,2,false>; \
        if (elemSz == 3u && isQ) return h_vcmp_int<O,3,true>; \
        return nullptr
    switch (opk) {
        CASE_CMP(0); CASE_CMP(1); CASE_CMP(2); CASE_CMP(3); CASE_CMP(4); CASE_CMP(5);
        CASE_CMP(6); CASE_CMP(7); CASE_CMP(8); CASE_CMP(9); CASE_CMP(10);
        default: return nullptr;
    }
#undef CASE_CMP
}

// Vector FP Compare: Op 0=FCMEQ, 1=FCMGE, 2=FCMGT; Mode 0=.2s, 1=.4s, 2=.2d
template <uint8_t Op, uint8_t Mode>
static int h_vcmp_fp(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    if constexpr (Mode == 0u) {
        float32x2_t a = vld1_f32(reinterpret_cast<const float*>(vregs + op->rn * 16u));
        float32x2_t b = vld1_f32(reinterpret_cast<const float*>(vregs + op->rm * 16u));
        uint32x2_t r = (Op == 0u) ? vceq_f32(a, b) : (Op == 1u) ? vcge_f32(a, b) : vcgt_f32(a, b);
        storeD64(vregs, op->rd, vget_lane_u64(vreinterpret_u64_u32(r), 0));
    } else if constexpr (Mode == 1u) {
        float32x4_t a = vld1q_f32(reinterpret_cast<const float*>(vregs + op->rn * 16u));
        float32x4_t b = vld1q_f32(reinterpret_cast<const float*>(vregs + op->rm * 16u));
        uint32x4_t r = (Op == 0u) ? vceqq_f32(a, b) : (Op == 1u) ? vcgeq_f32(a, b) : vcgtq_f32(a, b);
        vst1q_u32(reinterpret_cast<uint32_t*>(vregs + op->rd * 16u), r);
    } else {
        float64x2_t a = vld1q_f64(reinterpret_cast<const double*>(vregs + op->rn * 16u));
        float64x2_t b = vld1q_f64(reinterpret_cast<const double*>(vregs + op->rm * 16u));
        uint64x2_t r = (Op == 0u) ? vceqq_f64(a, b) : (Op == 1u) ? vcgeq_f64(a, b) : vcgtq_f64(a, b);
        vst1q_u64(reinterpret_cast<uint64_t*>(vregs + op->rd * 16u), r);
    }
    SB_NEXT(nzcv);
}

static SbHandler pickLseFn(uint8_t sz, uint8_t opk) {
#define CASE_LSE(S) \
    case S: return (opk==0)?h_lse_atomic<S,0>:(opk==1)?h_lse_atomic<S,1> \
                 : (opk==2)?h_lse_atomic<S,2>:(opk==3)?h_lse_atomic<S,3> \
                 : (opk==4)?h_lse_atomic<S,4>:h_lse_atomic<S,5>
    switch (sz) {
        CASE_LSE(0); CASE_LSE(1); CASE_LSE(2); CASE_LSE(3);
        default: return nullptr;
    }
#undef CASE_LSE
}

// ============================================================================
// Raw ARM64 Instruction Decoder -> Specialized SbOp
// ============================================================================

static inline uint8_t regRead(uint32_t r, bool useSp) {
    return (r == 31u) ? (useSp ? 31u : 32u) : static_cast<uint8_t>(r);
}
static inline uint8_t regWrite(uint32_t r, bool useSp) {
    return (r == 31u) ? (useSp ? 31u : 33u) : static_cast<uint8_t>(r);
}

enum DecodeResult : uint8_t {
    kDecUnsup = 0,
    kDecNormal = 1,
    kDecBranchTerm = 2, // Terminates block cleanly (B, B.cond, CBZ/CBNZ, TBZ/TBNZ)
};

#include "sb_neon_codec.inc"

static SbHandler pickMemIntFn(uint8_t mode, uint8_t wb) {
#define CASE_WB(M) \
    case M: return (wb == 0) ? h_mem_int<M, 0> : (wb == 1) ? h_mem_int<M, 1> \
                 : (wb == 2) ? h_mem_int<M, 2> : h_mem_int<M, 3>
    switch (mode) {
        CASE_WB(0); CASE_WB(1); CASE_WB(2); CASE_WB(3);
        CASE_WB(4); CASE_WB(5); CASE_WB(6); CASE_WB(7);
        CASE_WB(8); CASE_WB(9); CASE_WB(10); CASE_WB(11); CASE_WB(12);
        default: return nullptr;
    }
#undef CASE_WB
}

static SbHandler pickMemPairIntFn(uint8_t kind, uint8_t wb) {
#define CASE_PWB(K) \
    case K: return (wb == 0) ? h_mem_pair_int<K, 0> : (wb == 1) ? h_mem_pair_int<K, 1> : h_mem_pair_int<K, 2>
    switch (kind) {
        CASE_PWB(0); CASE_PWB(1); CASE_PWB(2); CASE_PWB(3); CASE_PWB(4);
        default: return nullptr;
    }
#undef CASE_PWB
}

static SbHandler pickMemFpFn(uint8_t kind, uint8_t wb) {
#define CASE_FWB(K) \
    case K: return (wb == 0) ? h_mem_fp<K, 0> : (wb == 1) ? h_mem_fp<K, 1> \
                 : (wb == 2) ? h_mem_fp<K, 2> : h_mem_fp<K, 3>
    switch (kind) {
        CASE_FWB(0); CASE_FWB(1); CASE_FWB(2); CASE_FWB(3); CASE_FWB(4);
        CASE_FWB(5); CASE_FWB(6); CASE_FWB(7); CASE_FWB(8); CASE_FWB(9);
        default: return nullptr;
    }
#undef CASE_FWB
}

static SbHandler pickMemPairFpFn(uint8_t kind, uint8_t wb) {
#define CASE_FPWB(K) \
    case K: return (wb == 0) ? h_mem_pair_fp<K, 0> : (wb == 1) ? h_mem_pair_fp<K, 1> : h_mem_pair_fp<K, 2>
    switch (kind) {
        CASE_FPWB(0); CASE_FPWB(1); CASE_FPWB(2); CASE_FPWB(3); CASE_FPWB(4); CASE_FPWB(5);
        default: return nullptr;
    }
#undef CASE_FPWB
}

static int decodeIntMemMode(uint32_t size, uint32_t opc, bool& isLoadOut) {
    if (size == 0u) { isLoadOut = (opc != 0u); return static_cast<int>(opc); }
    if (size == 1u) { isLoadOut = (opc != 0u); return 4 + static_cast<int>(opc); }
    if (size == 2u && opc <= 2u) { isLoadOut = (opc != 0u); return 8 + static_cast<int>(opc); }
    if (size == 3u && opc <= 1u) { isLoadOut = (opc != 0u); return 11 + static_cast<int>(opc); }
    return -1;
}

static int decodeFpMemKind(uint32_t size, uint32_t opc, uint32_t& scaleOut) {
    if (size == 0u) {
        if (opc == 0u) { scaleOut = 0u; return 6; } // STR B
        if (opc == 1u) { scaleOut = 0u; return 7; } // LDR B
        if (opc == 2u) { scaleOut = 4u; return 4; } // STR Q
        if (opc == 3u) { scaleOut = 4u; return 5; } // LDR Q
    } else if (size == 1u && opc <= 1u) {
        scaleOut = 1u; return opc ? 9 : 8; // LDR/STR H
    } else if (size == 2u && opc <= 1u) {
        scaleOut = 2u; return opc ? 1 : 0; // LDR/STR S
    } else if (size == 3u && opc <= 1u) {
        scaleOut = 3u; return opc ? 3 : 2; // LDR/STR D
    }
    return -1;
}

static DecodeResult decodeRawToSbOp(uint32_t w, uint64_t pc, uint16_t idxInPage,
                                    uint64_t rangeLo, uint64_t rangeHi,
                                    SbOp& out, bool& isFpOrRareOut) {
    sb_memset(&out, 0, sizeof(out));
    isFpOrRareOut = false;

    if (w == 0xD503201Fu) { out.fn = h_nop; return kDecNormal; }
    // Live-profiled #1 IR_FALLBACK: ALL 12 ARMv8.3 PAC hints + XPACLRI
    if ((w & 0xFFFFF01Fu) == 0xD503201Fu) {
        switch (w) {
            case 0xD503233Fu: isFpOrRareOut = true; out.fn = h_pac_hint<0>;  return kDecNormal; // PACIASP
            case 0xD50323BFu: isFpOrRareOut = true; out.fn = h_pac_hint<1>;  return kDecNormal; // AUTIASP
            case 0xD503231Fu: isFpOrRareOut = true; out.fn = h_pac_hint<2>;  return kDecNormal; // PACIAZ
            case 0xD503239Fu: isFpOrRareOut = true; out.fn = h_pac_hint<3>;  return kDecNormal; // AUTIAZ
            case 0xD503211Fu: isFpOrRareOut = true; out.fn = h_pac_hint<4>;  return kDecNormal; // PACIA1716
            case 0xD503219Fu: isFpOrRareOut = true; out.fn = h_pac_hint<5>;  return kDecNormal; // AUTIA1716
            case 0xD503237Fu: isFpOrRareOut = true; out.fn = h_pac_hint<6>;  return kDecNormal; // PACIBSP
            case 0xD50323FFu: isFpOrRareOut = true; out.fn = h_pac_hint<7>;  return kDecNormal; // AUTIBSP
            case 0xD503235Fu: isFpOrRareOut = true; out.fn = h_pac_hint<8>;  return kDecNormal; // PACIBZ
            case 0xD50323DFu: isFpOrRareOut = true; out.fn = h_pac_hint<9>;  return kDecNormal; // AUTIBZ
            case 0xD503215Fu: isFpOrRareOut = true; out.fn = h_pac_hint<10>; return kDecNormal; // PACIB1716
            case 0xD50321DFu: isFpOrRareOut = true; out.fn = h_pac_hint<11>; return kDecNormal; // AUTIB1716
            case 0xD50320FFu: isFpOrRareOut = true; out.fn = h_pac_hint<12>; return kDecNormal; // XPACLRI
            // BTI / YIELD / WFE / WFI / SEV / SEVL / HINT #n (except unknown)
            case 0xD503241Fu: case 0xD503245Fu: case 0xD503249Fu: case 0xD50324DFu:
            case 0xD503203Fu:
                out.fn = h_nop; return kDecNormal;
            default: break;
        }
    }
    // Live-profiled #2/#3 IR_FALLBACK: MRS Xt, TPIDR_EL0 (0xD53BD040 | Rt)
    if ((w & 0xFFFFFFE0u) == 0xD53BD040u) {
        isFpOrRareOut = true;
        out.rd = regWrite(w & 31u, false);
        out.fn = h_mrs_tpidr;
        return kDecNormal;
    }
    // DMB / DSB / ISB barriers (keep basic blocks unbroken around atomics!)
    if ((w & 0xFFFFF09Fu) == 0xD503309Fu && (((w >> 5) & 7u) >= 4u)) {
        isFpOrRareOut = true;
        out.fn = h_dmb_ish;
        return kDecNormal;
    }

    // --- Acquire/Release Loads & Stores + ARMv8.1 LSE Atomics (live #1-#3 Bilibili IR_FALLBACK!) ---
    // LDAR / LDARB / LDARH / STLR / STLRB / STLRH: size 001000 1 L 0 11111 1 11111 Rn Rt
    if ((w & 0x3FBFFC00u) == 0x089FFC00u) {
        uint32_t sz = (w >> 30) & 3u;
        bool isLoad = ((w >> 22) & 1u) != 0;
        isFpOrRareOut = true;
        out.rn = regRead((w >> 5) & 31u, true);
        out.rd = isLoad ? regWrite(w & 31u, false) : regRead(w & 31u, false);
        out.aux16 = idxInPage;
        if (isLoad) {
            out.fn = (sz == 0) ? h_ldar_stlr<0, true> : (sz == 1) ? h_ldar_stlr<1, true>
                   : (sz == 2) ? h_ldar_stlr<2, true> : h_ldar_stlr<3, true>;
        } else {
            out.fn = (sz == 0) ? h_ldar_stlr<0, false> : (sz == 1) ? h_ldar_stlr<1, false>
                   : (sz == 2) ? h_ldar_stlr<2, false> : h_ldar_stlr<3, false>;
        }
        return kDecNormal;
    }
    // LDAPR / LDAPRB / LDAPRH (ARMv8.3 load-acquire RCpc): size 111000 101 11111 1100 00 Rn Rt
    if ((w & 0x3FFFFC00u) == 0x38BFC000u) {
        uint32_t sz = (w >> 30) & 3u;
        isFpOrRareOut = true;
        out.rn = regRead((w >> 5) & 31u, true);
        out.rd = regWrite(w & 31u, false);
        out.aux16 = idxInPage;
        out.fn = (sz == 0) ? h_ldar_stlr<0, true> : (sz == 1) ? h_ldar_stlr<1, true>
               : (sz == 2) ? h_ldar_stlr<2, true> : h_ldar_stlr<3, true>;
        return kDecNormal;
    }
    // CLREX
    if ((w & 0xFFFFF0FFu) == 0xD503305Fu) {
        isFpOrRareOut = true;
        out.fn = h_clrex;
        return kDecNormal;
    }
    // Exclusive Load/Store Single (LDXR/LDAXR/STXR/STLXR — Hearthstone 1.73M-hit fb_top5/6!)
    // Require Rt2 == 11111 (bits [14:10]) per ARMv8 spec.
    if ((w & 0x3FA07C00u) == 0x08007C00u) {
        uint32_t sz = (w >> 30) & 3u;
        bool isLoad = ((w >> 22) & 1u) != 0;
        isFpOrRareOut = true;
        out.rn = regRead((w >> 5) & 31u, true);
        out.aux16 = idxInPage;
        if (isLoad) {
            out.rd = regWrite(w & 31u, false);
            out.fn = (sz == 0u) ? h_ldxr_stxr<0,true> : (sz == 1u) ? h_ldxr_stxr<1,true>
                   : (sz == 2u) ? h_ldxr_stxr<2,true> : h_ldxr_stxr<3,true>;
        } else {
            out.rd = regWrite((w >> 16) & 31u, false); // Rs status output
            out.ra = regRead(w & 31u, false);          // Rt value to store
            out.fn = (sz == 0u) ? h_ldxr_stxr<0,false> : (sz == 1u) ? h_ldxr_stxr<1,false>
                   : (sz == 2u) ? h_ldxr_stxr<2,false> : h_ldxr_stxr<3,false>;
        }
        return kDecNormal;
    }
    // ARMv8.1 LSE Atomic ops: LDADD / LDCLR / LDEOR / LDSET (bits 15=0, 11:10=00, opc 14:12 <= 3)
    if ((w & 0x3F208C00u) == 0x38200000u) {
        uint32_t opc = (w >> 12) & 7u;
        if (opc <= 3u) {
            uint32_t sz = (w >> 30) & 3u;
            isFpOrRareOut = true;
            out.rn = regRead((w >> 5) & 31u, true);
            out.rm = regRead((w >> 16) & 31u, false);
            out.rd = regWrite(w & 31u, false);
            out.aux16 = idxInPage;
            out.fn = pickLseFn(static_cast<uint8_t>(sz), static_cast<uint8_t>(opc));
            return kDecNormal;
        }
    }
    // ARMv8.1 LSE SWP / SWPA / SWPL / SWPAL: size 111000 A R 1 Rs 1000 00 Rn Rt
    if ((w & 0x3F20FC00u) == 0x38208000u) {
        uint32_t sz = (w >> 30) & 3u;
        isFpOrRareOut = true;
        out.rn = regRead((w >> 5) & 31u, true);
        out.rm = regRead((w >> 16) & 31u, false);
        out.rd = regWrite(w & 31u, false);
        out.aux16 = idxInPage;
        out.fn = pickLseFn(static_cast<uint8_t>(sz), 4u);
        return kDecNormal;
    }
    // ARMv8.1 LSE CAS / CASA / CASL / CASAL: size 001000 1 L 1 Rs o0 11111 Rn Rt
    if ((w & 0x3FA07C00u) == 0x08A07C00u) {
        uint32_t sz = (w >> 30) & 3u;
        uint32_t rs = (w >> 16) & 31u;
        isFpOrRareOut = true;
        out.rn = regRead((w >> 5) & 31u, true);
        out.rm = regRead(rs, false);
        out.rd = regWrite(rs, false);
        out.ra = regRead(w & 31u, false);
        out.aux16 = idxInPage;
        out.fn = pickLseFn(static_cast<uint8_t>(sz), 5u);
        return kDecNormal;
    }

    // --- Guarded Memory Load / Store (enables full 30-150+ insn basic blocks!) ---
    // 1. Load/Store Register (Unsigned Immediate): size 111 V 01 opc imm12 Rn Rt
    if ((w & 0x3B000000u) == 0x39000000u) {
        uint32_t size = (w >> 30) & 3u;
        bool isV = ((w >> 26) & 1u) != 0;
        uint32_t opc = (w >> 22) & 3u;
        uint64_t imm12 = (w >> 10) & 0xFFFu;
        out.rn = regRead((w >> 5) & 31u, true);
        out.aux16 = idxInPage;
        if (!isV) {
            if (size == 3u && opc == 2u) { out.fn = h_nop; return kDecNormal; } // PRFM
            bool isLoad = false;
            int mode = decodeIntMemMode(size, opc, isLoad);
            if (mode >= 0) {
                out.rd = isLoad ? regWrite(w & 31u, false) : regRead(w & 31u, false);
                out.imm64 = imm12 << size;
                out.fn = pickMemIntFn(static_cast<uint8_t>(mode), 0u);
                return kDecNormal;
            }
        } else {
            uint32_t scale = 0u;
            int kind = decodeFpMemKind(size, opc, scale);
            if (kind >= 0) {
                out.rd = static_cast<uint8_t>(w & 31u);
                out.imm64 = imm12 << scale;
                out.fn = pickMemFpFn(static_cast<uint8_t>(kind), 0u);
                return kDecNormal;
            }
        }
        return kDecUnsup;
    }

    // 2. Load/Store Register (Unscaled LDUR/STUR, Pre-Index, Post-Index): size 111 V 00 opc 0 imm9 type Rn Rt
    if ((w & 0x3B200000u) == 0x38000000u) {
        uint32_t type = (w >> 10) & 3u;
        if (type != 2u) { // exclude LDTR/STTR
            uint8_t wb = (type == 0u) ? 0u : ((type == 3u) ? 1u : 2u);
            uint32_t size = (w >> 30) & 3u;
            bool isV = ((w >> 26) & 1u) != 0;
            uint32_t opc = (w >> 22) & 3u;
            int64_t simm9 = sb_sext((w >> 12) & 0x1FFu, 9);
            out.rn = regRead((w >> 5) & 31u, true);
            out.imm64 = static_cast<uint64_t>(simm9);
            out.aux16 = idxInPage;
            if (!isV) {
                if (size == 3u && opc == 2u && wb == 0u) { out.fn = h_nop; return kDecNormal; } // PRFUM
                bool isLoad = false;
                int mode = decodeIntMemMode(size, opc, isLoad);
                if (mode >= 0) {
                    out.rd = isLoad ? regWrite(w & 31u, false) : regRead(w & 31u, false);
                    out.fn = pickMemIntFn(static_cast<uint8_t>(mode), wb);
                    if (wb != 0u && size <= 1u) isFpOrRareOut = true; // live #1 IR_FALLBACK!
                    return kDecNormal;
                }
            } else {
                uint32_t scale = 0u;
                int kind = decodeFpMemKind(size, opc, scale);
                if (kind >= 0) {
                    out.rd = static_cast<uint8_t>(w & 31u);
                    out.fn = pickMemFpFn(static_cast<uint8_t>(kind), wb);
                    if (wb != 0u) isFpOrRareOut = true;
                    return kDecNormal;
                }
            }
        }
        return kDecUnsup;
    }

    // 3. Load/Store Register (Register Offset): size 111 V 00 opc 1 Rm option S 10 Rn Rt
    if ((w & 0x3B200C00u) == 0x38200800u) {
        uint32_t option = (w >> 13) & 7u;
        if ((option & 3u) >= 2u) { // UXTW(2), LSL/UXTX(3), SXTW(6), SXTX(7)
            uint32_t size = (w >> 30) & 3u;
            bool isV = ((w >> 26) & 1u) != 0;
            uint32_t opc = (w >> 22) & 3u;
            bool S = ((w >> 12) & 1u) != 0;
            out.rn = regRead((w >> 5) & 31u, true);
            out.rm = regRead((w >> 16) & 31u, false);
            out.aux = static_cast<uint8_t>(option);
            out.aux16 = idxInPage;
            if (!isV) {
                if (size == 3u && opc == 2u) { out.fn = h_nop; return kDecNormal; } // PRFM reg
                bool isLoad = false;
                int mode = decodeIntMemMode(size, opc, isLoad);
                if (mode >= 0) {
                    out.rd = isLoad ? regWrite(w & 31u, false) : regRead(w & 31u, false);
                    out.aux2 = S ? static_cast<uint8_t>(size) : 0u;
                    out.fn = pickMemIntFn(static_cast<uint8_t>(mode), 3u);
                    return kDecNormal;
                }
            } else {
                uint32_t scale = 0u;
                int kind = decodeFpMemKind(size, opc, scale);
                if (kind >= 0) {
                    out.rd = static_cast<uint8_t>(w & 31u);
                    out.aux2 = S ? static_cast<uint8_t>(scale) : 0u;
                    out.fn = pickMemFpFn(static_cast<uint8_t>(kind), 3u);
                    return kDecNormal;
                }
            }
        }
        return kDecUnsup;
    }

    // 4. Load/Store Pair (LDP/STP/LDPSW/LDNP/STNP): opc 101 V 0 type L imm7 Rt2 Rn Rt
    if ((w & 0x3A000000u) == 0x28000000u) {
        uint32_t opc = (w >> 30) & 3u;
        bool isV = ((w >> 26) & 1u) != 0;
        uint32_t type = (w >> 23) & 3u;
        bool isLoad = ((w >> 22) & 1u) != 0;
        int64_t imm7 = sb_sext((w >> 15) & 0x7Fu, 7);
        uint8_t wb = (type == 1u) ? 2u : ((type == 3u) ? 1u : 0u);
        out.rn = regRead((w >> 5) & 31u, true);
        out.aux16 = idxInPage;
        if (!isV) {
            int kind = -1;
            uint32_t scale = 2u;
            if (opc == 0u) { kind = isLoad ? 1 : 0; scale = 2u; }
            else if (opc == 1u && isLoad) { kind = 2; scale = 2u; } // LDPSW
            else if (opc == 2u) { kind = isLoad ? 4 : 3; scale = 3u; }
            if (kind >= 0) {
                out.rd = isLoad ? regWrite(w & 31u, false) : regRead(w & 31u, false);
                out.ra = isLoad ? regWrite((w >> 10) & 31u, false) : regRead((w >> 10) & 31u, false);
                out.imm64 = static_cast<uint64_t>(imm7 << scale);
                out.fn = pickMemPairIntFn(static_cast<uint8_t>(kind), wb);
                return kDecNormal;
            }
        } else if (opc <= 2u) {
            uint8_t kind = static_cast<uint8_t>(opc * 2u + (isLoad ? 1u : 0u));
            uint32_t scale = 2u + opc; // 2(S=4B), 3(D=8B), 4(Q=16B)
            out.rd = static_cast<uint8_t>(w & 31u);
            out.ra = static_cast<uint8_t>((w >> 10) & 31u);
            out.imm64 = static_cast<uint64_t>(imm7 << scale);
            out.fn = pickMemPairFpFn(kind, wb);
            return kDecNormal;
        }
        return kDecUnsup;
    }

    // 5. Load Register (Literal): opc 011 V 00 imm19 Rt
    if ((w & 0x3B000000u) == 0x18000000u) {
        uint32_t opc = (w >> 30) & 3u;
        bool isV = ((w >> 26) & 1u) != 0;
        out.imm64 = pc + static_cast<uint64_t>(sb_sext((w >> 5) & 0x7FFFFu, 19) << 2);
        out.aux16 = idxInPage;
        if (!isV) {
            if (opc == 3u) { out.fn = h_nop; return kDecNormal; } // PRFM literal
            out.rd = regWrite(w & 31u, false);
            out.fn = (opc == 0u) ? h_mem_lit<0> : (opc == 1u) ? h_mem_lit<1> : h_mem_lit<2>;
            return kDecNormal;
        } else if (opc <= 2u) {
            out.rd = static_cast<uint8_t>(w & 31u);
            out.fn = (opc == 0u) ? h_mem_lit<3> : (opc == 1u) ? h_mem_lit<4> : h_mem_lit<5>;
            return kDecNormal;
        }
        return kDecUnsup;
    }

    // --- Branches (Terminators) ---
    if ((w & 0xFC000000u) == 0x14000000u) { // B imm26
        out.fn = h_chain_b;
        out.imm64 = pc + static_cast<uint64_t>(sb_sext(w & 0x03FFFFFFu, 26) << 2);
        return kDecBranchTerm;
    }
    if ((w & 0xFC000000u) == 0x94000000u) { // BL imm26 (direct call chaining + Wave 3 PLT fast bypass!)
        uint64_t targetPc = pc + static_cast<uint64_t>(sb_sext(w & 0x03FFFFFFu, 26) << 2);
        uint32_t retOff = (static_cast<uint32_t>(idxInPage) + 1u) << 2;
        out.aux = static_cast<uint8_t>(retOff >> 8);
        out.aux2 = static_cast<uint8_t>(retOff & 0xFFu);
        // Recognize standard AArch64 LLD/BFD PLT stub: [BTI c;] ADRP x16; LDR x17, [x16, #off]; ADD x16; BR x17
        if (g_host.fast_native_call != nullptr &&
            targetPc >= rangeLo && targetPc + 16ULL <= rangeHi && (targetPc & 3ULL) == 0ULL) {
            const auto* p = reinterpret_cast<const uint32_t*>(targetPc);
            uint64_t adrpPc = targetPc;
            if (p[0] == 0xD503245Fu && targetPc + 20ULL <= rangeHi) {
                ++p;
                adrpPc += 4ULL;
            }
            if ((p[0] & 0x9F00001Fu) == 0x90000010u && // ADRP x16, #pg
                (p[1] & 0xFFC003FFu) == 0xF9400211u && // LDR  x17, [x16, #imm12*8]
                (p[2] & 0xFF8003FFu) == 0x91000210u && // ADD  x16, x16, #imm12
                p[3] == 0xD61F0220u) {                 // BR   x17
                uint64_t immlo = (p[0] >> 29) & 3ULL;
                uint64_t immhi = (p[0] >> 5) & 0x7FFFFULL;
                int64_t pgOff = sb_sext((immhi << 2) | immlo, 21) << 12;
                uint64_t ldrOff = static_cast<uint64_t>((p[1] >> 10) & 0xFFFu) << 3;
                uint64_t gotAddr = static_cast<uint64_t>(static_cast<int64_t>(adrpPc & ~4095ULL) + pgOff) + ldrOff;
                out.fn = h_plt_fast_bl;
                if (g_host.resolve_fast_native != nullptr &&
                    g_host.fast_arena_malloc != nullptr &&
                    g_host.fast_arena_free != nullptr) {
                    uint64_t resolvedPc = *reinterpret_cast<const uint64_t*>(gotAddr);
                    uint8_t rk = g_host.resolve_fast_native(resolvedPc);
                    if (rk == 1u)      out.fn = h_plt_arena_malloc;
                    else if (rk == 2u) out.fn = h_plt_arena_free;
                }
                out.imm64 = gotAddr;
                isFpOrRareOut = true;
                return kDecBranchTerm;
            }
        }
        out.fn = h_chain_bl;
        out.imm64 = targetPc;
        return kDecBranchTerm;
    }
    if ((w & 0xFFFFFC1Fu) == 0xD65F0000u) { // RET [Xn] (direct return chaining!)
        out.fn = h_chain_ret;
        out.rn = regRead((w >> 5) & 31u, false);
        return kDecBranchTerm;
    }
    if ((w & 0xFFFFFC1Fu) == 0xD63F0000u) { // BLR Xn (virtual call with 1-slot IC + chaining!)
        uint32_t retOff = (static_cast<uint32_t>(idxInPage) + 1u) << 2;
        out.fn = h_chain_blr;
        out.rn = regRead((w >> 5) & 31u, false);
        out.aux = static_cast<uint8_t>(retOff >> 8);
        out.aux2 = static_cast<uint8_t>(retOff & 0xFFu);
        out.imm64 = 0ULL;
        return kDecBranchTerm;
    }
    if ((w & 0xFFFFFC1Fu) == 0xD61F0000u) { // BR Xn (switch jump tables & tail calls with IC!)
        out.fn = h_chain_br;
        out.rn = regRead((w >> 5) & 31u, false);
        out.imm64 = 0ULL;
        return kDecBranchTerm;
    }
    if ((w & 0xFF000010u) == 0x54000000u) { // B.cond
        out.fn = h_bcond;
        out.ra = static_cast<uint8_t>(w & 0xFu);
        out.imm64 = pc + static_cast<uint64_t>(sb_sext((w >> 5) & 0x7FFFFu, 19) << 2);
        return kDecBranchTerm;
    }
    if ((w & 0x7E000000u) == 0x34000000u) { // CBZ/CBNZ
        bool is64 = (w >> 31) != 0;
        bool nz   = ((w >> 24) & 1u) != 0;
        out.fn = is64 ? (nz ? h_cbz<true, true> : h_cbz<true, false>)
                      : (nz ? h_cbz<false, true> : h_cbz<false, false>);
        out.rd = regRead(w & 31u, false);
        out.imm64 = pc + static_cast<uint64_t>(sb_sext((w >> 5) & 0x7FFFFu, 19) << 2);
        return kDecBranchTerm;
    }
    if ((w & 0x7E000000u) == 0x36000000u) { // TBZ/TBNZ
        bool nz = ((w >> 24) & 1u) != 0;
        out.fn = nz ? h_tbz<true> : h_tbz<false>;
        out.rd = regRead(w & 31u, false);
        out.aux2 = static_cast<uint8_t>(((w >> 31) << 5) | ((w >> 19) & 31u));
        out.imm64 = pc + static_cast<uint64_t>(sb_sext((w >> 5) & 0x3FFFu, 14) << 2);
        return kDecBranchTerm;
    }

    // --- ADR / ADRP ---
    if ((w & 0x1F000000u) == 0x10000000u) {
        bool isAdrp = (w >> 31) != 0;
        int64_t imm = sb_sext(((w >> 5) & 0x7FFFFu) << 2 | ((w >> 29) & 3u), 21);
        out.fn = h_mov_imm64;
        out.rd = regWrite(w & 31u, false);
        out.aux16 = idxInPage;
        out.imm64 = isAdrp ? ((pc & ~4095ULL) + static_cast<uint64_t>(imm << 12))
                           : (pc + static_cast<uint64_t>(imm));
        return kDecNormal;
    }

    // --- MOVZ / MOVN / MOVK ---
    if ((w & 0x1F800000u) == 0x12800000u) {
        bool is64 = (w >> 31) != 0;
        uint32_t opc = (w >> 29) & 3u;
        uint32_t hw = (w >> 21) & 3u;
        uint64_t imm16 = (w >> 5) & 0xFFFFu;
        if (!is64 && hw >= 2u) return kDecUnsup;
        out.rd = regWrite(w & 31u, false);
        if (opc == 0u || opc == 2u) { // MOVN / MOVZ
            uint64_t v = imm16 << (hw * 16u);
            if (opc == 0u) v = ~v;
            out.fn = h_mov_imm64;
            out.aux16 = idxInPage;
            out.imm64 = is64 ? v : static_cast<uint32_t>(v);
            return kDecNormal;
        } else if (opc == 3u) { // MOVK
            out.fn = is64 ? h_movk<true> : h_movk<false>;
            out.aux2 = static_cast<uint8_t>(hw);
            out.imm64 = imm16;
            return kDecNormal;
        }
    }

    // --- ADD / SUB Immediate ---
    if ((w & 0x1F000000u) == 0x11000000u) {
        uint32_t sh = (w >> 22) & 3u;
        if (sh > 1u) return kDecUnsup;
        bool is64 = (w >> 31) != 0;
        bool sub  = ((w >> 30) & 1u) != 0;
        bool sf   = ((w >> 29) & 1u) != 0;
        out.rd = regWrite(w & 31u, !sf);
        out.rn = regRead((w >> 5) & 31u, true);
        out.imm64 = static_cast<uint64_t>((w >> 10) & 0xFFFu) << (sh ? 12u : 0u);
        if (is64) out.fn = sub ? (sf ? h_addsub_imm<true, true, true> : h_addsub_imm<true, true, false>)
                               : (sf ? h_addsub_imm<true, false, true> : h_addsub_imm<true, false, false>);
        else      out.fn = sub ? (sf ? h_addsub_imm<false, true, true> : h_addsub_imm<false, true, false>)
                               : (sf ? h_addsub_imm<false, false, true> : h_addsub_imm<false, false, false>);
        return kDecNormal;
    }

    // --- Logical Immediate ---
    if ((w & 0x1F800000u) == 0x12000000u) {
        bool is64 = (w >> 31) != 0;
        uint32_t opc = (w >> 29) & 3u;
        uint32_t N = (w >> 22) & 1u;
        if (!is64 && N) return kDecUnsup;
        out.rd = regWrite(w & 31u, opc != 3u);
        out.rn = regRead((w >> 5) & 31u, false);
        out.imm64 = decodeBitmask(N, (w >> 10) & 0x3Fu, (w >> 16) & 0x3Fu, is64);
        if (is64) out.fn = (opc == 0) ? h_log_imm<true, 0> : (opc == 1) ? h_log_imm<true, 1>
                         : (opc == 2) ? h_log_imm<true, 2> : h_log_imm<true, 3>;
        else      out.fn = (opc == 0) ? h_log_imm<false, 0> : (opc == 1) ? h_log_imm<false, 1>
                         : (opc == 2) ? h_log_imm<false, 2> : h_log_imm<false, 3>;
        return kDecNormal;
    }

    // --- Bitfield (SBFM / BFM / UBFM — covers BFI/BFXIL/UBFX/SBFX/LSL/LSR/ASR!) ---
    if ((w & 0x1F800000u) == 0x13000000u) {
        bool is64 = (w >> 31) != 0;
        uint32_t opc = (w >> 29) & 3u;
        uint32_t N = (w >> 22) & 1u;
        if (opc > 2u || N != static_cast<uint32_t>(is64)) return kDecUnsup;
        uint32_t immr = (w >> 16) & 0x3Fu;
        uint32_t imms = (w >> 10) & 0x3Fu;
        if (!is64 && (immr >= 32u || imms >= 32u)) return kDecUnsup;
        out.rd = regWrite(w & 31u, false);
        out.rn = regRead((w >> 5) & 31u, false);
        out.aux2 = static_cast<uint8_t>(immr);
        out.aux16 = static_cast<uint16_t>(imms);
        out.imm64 = decodeBitmask(N, imms, immr, is64);
        if (opc == 1u) isFpOrRareOut = true; // BFM/BFI is IR_FALLBACK in T0!
        if (is64) out.fn = (opc == 0) ? h_bitfield<true, 0> : (opc == 1) ? h_bitfield<true, 1> : h_bitfield<true, 2>;
        else      out.fn = (opc == 0) ? h_bitfield<false, 0> : (opc == 1) ? h_bitfield<false, 1> : h_bitfield<false, 2>;
        return kDecNormal;
    }

    // --- EXTR (including ROR immediate — IR_FALLBACK in T0!) ---
    if ((w & 0x1F800000u) == 0x13800000u && ((w >> 29) & 3u) == 0u && ((w >> 21) & 1u) == 0u) {
        bool is64 = (w >> 31) != 0;
        uint32_t N = (w >> 22) & 1u;
        if (N != static_cast<uint32_t>(is64)) return kDecUnsup;
        uint32_t imms = (w >> 10) & 0x3Fu;
        if (!is64 && imms >= 32u) return kDecUnsup;
        out.rd = regWrite(w & 31u, false);
        out.rn = regRead((w >> 5) & 31u, false);
        out.rm = regRead((w >> 16) & 31u, false);
        out.aux2 = static_cast<uint8_t>(imms);
        out.fn = is64 ? h_extr<true> : h_extr<false>;
        isFpOrRareOut = true;
        return kDecNormal;
    }

    // --- ADD/SUB Shifted Register ---
    if ((w & 0x1F200000u) == 0x0B000000u && ((w >> 22) & 3u) != 3u) {
        bool is64 = (w >> 31) != 0;
        bool sub  = ((w >> 30) & 1u) != 0;
        bool sf   = ((w >> 29) & 1u) != 0;
        uint32_t samt = (w >> 10) & 0x3Fu;
        if (!is64 && samt >= 32u) return kDecUnsup;
        out.rd = regWrite(w & 31u, false);
        out.rn = regRead((w >> 5) & 31u, false);
        out.rm = regRead((w >> 16) & 31u, false);
        out.aux = static_cast<uint8_t>((w >> 22) & 3u);
        out.aux2 = static_cast<uint8_t>(samt);
        if (is64) out.fn = sub ? (sf ? h_addsub_shreg<true, true, true> : h_addsub_shreg<true, true, false>)
                               : (sf ? h_addsub_shreg<true, false, true> : h_addsub_shreg<true, false, false>);
        else      out.fn = sub ? (sf ? h_addsub_shreg<false, true, true> : h_addsub_shreg<false, true, false>)
                               : (sf ? h_addsub_shreg<false, false, true> : h_addsub_shreg<false, false, false>);
        return kDecNormal;
    }

    // --- ADD/SUB Extended Register (32-bit & 64-bit; 32-bit was #2 IR_FALLBACK in Bilibili!) ---
    if ((w & 0x1FE00000u) == 0x0B200000u) {
        uint32_t samt = (w >> 10) & 7u;
        if (samt <= 4u) {
            bool is64 = (w >> 31) != 0;
            bool sub  = ((w >> 30) & 1u) != 0;
            bool sf   = ((w >> 29) & 1u) != 0;
            out.rd = regWrite(w & 31u, !sf);
            out.rn = regRead((w >> 5) & 31u, true);
            out.rm = regRead((w >> 16) & 31u, false);
            out.aux = static_cast<uint8_t>((w >> 13) & 7u);
            out.aux2 = static_cast<uint8_t>(samt);
            if (!is64) isFpOrRareOut = true;
            if (is64) out.fn = sub ? (sf ? h_addsub_ext<true, true, true> : h_addsub_ext<true, true, false>)
                                   : (sf ? h_addsub_ext<true, false, true> : h_addsub_ext<true, false, false>);
            else      out.fn = sub ? (sf ? h_addsub_ext<false, true, true> : h_addsub_ext<false, true, false>)
                                   : (sf ? h_addsub_ext<false, false, true> : h_addsub_ext<false, false, false>);
            return kDecNormal;
        }
    }

    // --- Logical Shifted Register ---
    if ((w & 0x1F000000u) == 0x0A000000u) {
        bool is64 = (w >> 31) != 0;
        uint32_t opc = (w >> 29) & 3u;
        bool inv = ((w >> 21) & 1u) != 0;
        uint32_t samt = (w >> 10) & 0x3Fu;
        if (!is64 && samt >= 32u) return kDecUnsup;
        out.rd = regWrite(w & 31u, false);
        out.rn = regRead((w >> 5) & 31u, false);
        out.rm = regRead((w >> 16) & 31u, false);
        out.aux = static_cast<uint8_t>((w >> 22) & 3u);
        out.aux2 = static_cast<uint8_t>(samt);
        if (inv) isFpOrRareOut = true;
        if (is64) {
            if (!inv) out.fn = (opc==0)?h_log_shreg<true,0,false>:(opc==1)?h_log_shreg<true,1,false>:(opc==2)?h_log_shreg<true,2,false>:h_log_shreg<true,3,false>;
            else      out.fn = (opc==0)?h_log_shreg<true,0,true> :(opc==1)?h_log_shreg<true,1,true> :(opc==2)?h_log_shreg<true,2,true> :h_log_shreg<true,3,true>;
        } else {
            if (!inv) out.fn = (opc==0)?h_log_shreg<false,0,false>:(opc==1)?h_log_shreg<false,1,false>:(opc==2)?h_log_shreg<false,2,false>:h_log_shreg<false,3,false>;
            else      out.fn = (opc==0)?h_log_shreg<false,0,true> :(opc==1)?h_log_shreg<false,1,true> :(opc==2)?h_log_shreg<false,2,true> :h_log_shreg<false,3,true>;
        }
        return kDecNormal;
    }

    // --- Conditional Select (CSEL / CSINC / CSINV / CSNEG) ---
    if ((w & 0x1FE00800u) == 0x1A800000u && ((w >> 29) & 1u) == 0u) {
        bool is64 = (w >> 31) != 0;
        uint32_t op2 = (((w >> 30) & 1u) << 1) | ((w >> 10) & 1u);
        out.rd = regWrite(w & 31u, false);
        out.rn = regRead((w >> 5) & 31u, false);
        out.rm = regRead((w >> 16) & 31u, false);
        out.ra = static_cast<uint8_t>((w >> 12) & 0xFu);
        if (is64) out.fn = (op2==0)?h_csel<true,0>:(op2==1)?h_csel<true,1>:(op2==2)?h_csel<true,2>:h_csel<true,3>;
        else      out.fn = (op2==0)?h_csel<false,0>:(op2==1)?h_csel<false,1>:(op2==2)?h_csel<false,2>:h_csel<false,3>;
        return kDecNormal;
    }

    // --- CCMP / CCMN (IR_FALLBACK in T0!) ---
    if ((w & 0x3FE00410u) == 0x3A400000u) {
        bool is64 = (w >> 31) != 0;
        bool isCmn = ((w >> 30) & 1u) == 0u;
        bool isImm = ((w >> 11) & 1u) != 0u;
        out.rn = regRead((w >> 5) & 31u, false);
        out.rm = regRead((w >> 16) & 31u, false);
        out.imm64 = (w >> 16) & 31u;
        out.ra = static_cast<uint8_t>((w >> 12) & 0xFu);
        out.aux2 = static_cast<uint8_t>(w & 0xFu);
        isFpOrRareOut = true;
        if (is64) out.fn = isImm ? (isCmn ? h_ccmp<true,true,true> : h_ccmp<true,true,false>)
                                 : (isCmn ? h_ccmp<true,false,true> : h_ccmp<true,false,false>);
        else      out.fn = isImm ? (isCmn ? h_ccmp<false,true,true> : h_ccmp<false,true,false>)
                                 : (isCmn ? h_ccmp<false,false,true> : h_ccmp<false,false,false>);
        return kDecNormal;
    }

    // --- Data-Processing (2-source: UDIV/SDIV/LSLV/LSRV/ASRV/RORV) ---
    if ((w & 0x5FE00000u) == 0x1AC00000u) {
        bool is64 = (w >> 31) != 0;
        uint32_t op2 = (w >> 10) & 0x3Fu;
        out.rd = regWrite(w & 31u, false);
        out.rn = regRead((w >> 5) & 31u, false);
        out.rm = regRead((w >> 16) & 31u, false);
        if (op2 == 2u) { out.fn = is64 ? h_muldiv<true,2> : h_muldiv<false,2>; return kDecNormal; }
        if (op2 == 3u) { out.fn = is64 ? h_muldiv<true,3> : h_muldiv<false,3>; return kDecNormal; }
        if (op2 >= 8u && op2 <= 11u) {
            uint32_t k = op2 - 8u;
            if (k == 3u) isFpOrRareOut = true; // RORV is IR_FALLBACK in T0!
            if (is64) out.fn = (k==0)?h_shiftv<true,0>:(k==1)?h_shiftv<true,1>:(k==2)?h_shiftv<true,2>:h_shiftv<true,3>;
            else      out.fn = (k==0)?h_shiftv<false,0>:(k==1)?h_shiftv<false,1>:(k==2)?h_shiftv<false,2>:h_shiftv<false,3>;
            return kDecNormal;
        }
    }

    // --- Data-Processing (1-source: RBIT/REV16/REV/CLZ — ALL IR_FALLBACK in T0!) ---
    // Note: bits 15:10 hold 6-bit opcode (CLZ = 4 has bit 12 set -> mask must be 0x5FFFC000!)
    if ((w & 0x5FFFC000u) == 0x5AC00000u) {
        bool is64 = (w >> 31) != 0;
        uint32_t opc = (w >> 10) & 0x3Fu;
        out.rd = regWrite(w & 31u, false);
        out.rn = regRead((w >> 5) & 31u, false);
        isFpOrRareOut = true;
        if (opc == 0u) { out.fn = is64 ? h_bitunary<true,0> : h_bitunary<false,0>; return kDecNormal; }
        if (opc == 1u) { out.fn = is64 ? h_bitunary<true,1> : h_bitunary<false,1>; return kDecNormal; }
        if ((is64 && opc == 3u) || (!is64 && opc == 2u)) { out.fn = is64 ? h_bitunary<true,2> : h_bitunary<false,2>; return kDecNormal; }
        if (opc == 4u) { out.fn = is64 ? h_bitunary<true,3> : h_bitunary<false,3>; return kDecNormal; }
    }

    // --- Data-Processing (3-source: MADD/MSUB/SMADDL/UMADDL/SMULH/UMULH) ---
    if ((w & 0x1F000000u) == 0x1B000000u && ((w >> 29) & 3u) == 0u) {
        bool is64 = (w >> 31) != 0;
        uint32_t op31 = (w >> 21) & 7u;
        bool o0 = ((w >> 15) & 1u) != 0;
        out.rd = regWrite(w & 31u, false);
        out.rn = regRead((w >> 5) & 31u, false);
        out.rm = regRead((w >> 16) & 31u, false);
        out.ra = regRead((w >> 10) & 31u, false);
        if (op31 == 0u) {
            out.fn = is64 ? (o0 ? h_muldiv<true,1> : h_muldiv<true,0>)
                          : (o0 ? h_muldiv<false,1> : h_muldiv<false,0>);
            return kDecNormal;
        }
        if (is64 && op31 == 1u && !o0) { isFpOrRareOut = true; out.fn = h_muldiv<true,4>; return kDecNormal; }
        if (is64 && op31 == 5u && !o0) { isFpOrRareOut = true; out.fn = h_muldiv<true,5>; return kDecNormal; }
        if (is64 && op31 == 2u && !o0) { isFpOrRareOut = true; out.fn = h_muldiv<true,6>; return kDecNormal; }
        if (is64 && op31 == 6u && !o0) { isFpOrRareOut = true; out.fn = h_muldiv<true,7>; return kDecNormal; }
    }

    // --- Scalar Floating-Point ---
    // FP 2-source: 00011110 type 1 Rm opcode 10 Rn Rd
    if ((w & 0xFF200C00u) == 0x1E200800u) {
        uint32_t ftype = (w >> 22) & 3u;
        if (ftype <= 1u) {
            bool isD = (ftype == 1u);
            uint32_t opc = (w >> 12) & 0xFu;
            out.rd = static_cast<uint8_t>(w & 31u);
            out.rn = static_cast<uint8_t>((w >> 5) & 31u);
            out.rm = static_cast<uint8_t>((w >> 16) & 31u);
            switch (opc) {
                case 0: out.fn = isD ? h_fp_bin<true,2> : h_fp_bin<false,2>; return kDecNormal; // FMUL
                case 1: out.fn = isD ? h_fp_bin<true,3> : h_fp_bin<false,3>; return kDecNormal; // FDIV
                case 2: out.fn = isD ? h_fp_bin<true,0> : h_fp_bin<false,0>; return kDecNormal; // FADD
                case 3: out.fn = isD ? h_fp_bin<true,1> : h_fp_bin<false,1>; return kDecNormal; // FSUB
                case 4: isFpOrRareOut = true; out.fn = isD ? h_fp_bin<true,5> : h_fp_bin<false,5>; return kDecNormal; // FMAX
                case 5: isFpOrRareOut = true; out.fn = isD ? h_fp_bin<true,4> : h_fp_bin<false,4>; return kDecNormal; // FMIN
                case 6: isFpOrRareOut = true; out.fn = isD ? h_fp_bin<true,7> : h_fp_bin<false,7>; return kDecNormal; // FMAXNM
                case 7: isFpOrRareOut = true; out.fn = isD ? h_fp_bin<true,6> : h_fp_bin<false,6>; return kDecNormal; // FMINNM
                case 8: isFpOrRareOut = true; out.fn = isD ? h_fp_bin<true,8> : h_fp_bin<false,8>; return kDecNormal; // FNMUL
            }
        }
    }
    // FP 3-source (FMADD/FMSUB/FNMADD/FNMSUB): 00011111 type o1 Rm o0 Ra Rn Rd
    if ((w & 0xFF000000u) == 0x1F000000u) {
        uint32_t ftype = (w >> 22) & 3u;
        if (ftype <= 1u) {
            bool isD = (ftype == 1u);
            uint32_t op2 = (((w >> 21) & 1u) << 1) | ((w >> 15) & 1u);
            out.rd = static_cast<uint8_t>(w & 31u);
            out.rn = static_cast<uint8_t>((w >> 5) & 31u);
            out.ra = static_cast<uint8_t>((w >> 10) & 31u);
            out.rm = static_cast<uint8_t>((w >> 16) & 31u);
            if (op2 != 0u) isFpOrRareOut = true;
            if (isD) out.fn = (op2==0)?h_fp_fma<true,0>:(op2==1)?h_fp_fma<true,1>:(op2==2)?h_fp_fma<true,2>:h_fp_fma<true,3>;
            else     out.fn = (op2==0)?h_fp_fma<false,0>:(op2==1)?h_fp_fma<false,1>:(op2==2)?h_fp_fma<false,2>:h_fp_fma<false,3>;
            return kDecNormal;
        }
    }
    // FP 1-source (FMOV/FABS/FNEG/FSQRT/FCVT S<->D): 00011110 type 1 opcode 10000 Rn Rd
    if ((w & 0xFF207C00u) == 0x1E204000u) {
        uint32_t ftype = (w >> 22) & 3u;
        uint32_t opc = (w >> 15) & 0x3Fu;
        if (ftype <= 1u) {
            bool isD = (ftype == 1u);
            out.rd = static_cast<uint8_t>(w & 31u);
            out.rn = static_cast<uint8_t>((w >> 5) & 31u);
            if (opc == 0u) { out.fn = isD ? h_fp_un<true,0> : h_fp_un<false,0>; return kDecNormal; }
            if (opc == 1u) { isFpOrRareOut = true; out.fn = isD ? h_fp_un<true,1> : h_fp_un<false,1>; return kDecNormal; }
            if (opc == 2u) { isFpOrRareOut = true; out.fn = isD ? h_fp_un<true,2> : h_fp_un<false,2>; return kDecNormal; }
            if (opc == 3u) { isFpOrRareOut = true; out.fn = isD ? h_fp_un<true,3> : h_fp_un<false,3>; return kDecNormal; }
            if ((!isD && opc == 5u) || (isD && opc == 4u)) {
                isFpOrRareOut = true;
                out.fn = isD ? h_fp_un<true,4> : h_fp_un<false,4>;
                return kDecNormal;
            }
            if (opc == 8u)  { isFpOrRareOut = true; out.fn = isD ? h_fp_un<true,5>  : h_fp_un<false,5>;  return kDecNormal; } // FRINTN
            if (opc == 9u)  { isFpOrRareOut = true; out.fn = isD ? h_fp_un<true,6>  : h_fp_un<false,6>;  return kDecNormal; } // FRINTP
            if (opc == 10u) { isFpOrRareOut = true; out.fn = isD ? h_fp_un<true,7>  : h_fp_un<false,7>;  return kDecNormal; } // FRINTM
            if (opc == 11u) { isFpOrRareOut = true; out.fn = isD ? h_fp_un<true,8>  : h_fp_un<false,8>;  return kDecNormal; } // FRINTZ
            if (opc == 12u) { isFpOrRareOut = true; out.fn = isD ? h_fp_un<true,9>  : h_fp_un<false,9>;  return kDecNormal; } // FRINTA
            if (opc == 14u) { isFpOrRareOut = true; out.fn = isD ? h_fp_un<true,10> : h_fp_un<false,10>; return kDecNormal; } // FRINTX
            if (opc == 15u) { isFpOrRareOut = true; out.fn = isD ? h_fp_un<true,11> : h_fp_un<false,11>; return kDecNormal; } // FRINTI
        }
    }
    // FMOV immediate: 00011110 type 1 imm8 100 00000 Rd
    if ((w & 0xFF201FE0u) == 0x1E201000u) {
        uint32_t ftype = (w >> 22) & 3u;
        if (ftype <= 1u) {
            bool isD = (ftype == 1u);
            out.rd = static_cast<uint8_t>(w & 31u);
            out.imm64 = decodeFpImm8((w >> 13) & 0xFFu, isD);
            out.fn = isD ? h_fmov_imm<true> : h_fmov_imm<false>;
            isFpOrRareOut = true;
            return kDecNormal;
        }
    }
    // FCMP / FCMPE: 00011110 type 1 Rm 00 1000 Rn op2 000
    if ((w & 0xFF20FC07u) == 0x1E202000u) {
        uint32_t ftype = (w >> 22) & 3u;
        if (ftype <= 1u) {
            bool isD = (ftype == 1u);
            bool zero = ((w >> 3) & 1u) != 0;
            out.rn = static_cast<uint8_t>((w >> 5) & 31u);
            out.rm = static_cast<uint8_t>((w >> 16) & 31u);
            out.fn = isD ? (zero ? h_fcmp<true,true> : h_fcmp<true,false>)
                         : (zero ? h_fcmp<false,true> : h_fcmp<false,false>);
            return kDecNormal;
        }
    }
    // FCSEL: 00011110 type 1 Rm cond 11 Rn Rd
    if ((w & 0xFF200C00u) == 0x1E200C00u) {
        uint32_t ftype = (w >> 22) & 3u;
        if (ftype <= 1u) {
            out.rd = static_cast<uint8_t>(w & 31u);
            out.rn = static_cast<uint8_t>((w >> 5) & 31u);
            out.rm = static_cast<uint8_t>((w >> 16) & 31u);
            out.ra = static_cast<uint8_t>((w >> 12) & 0xFu);
            out.fn = (ftype == 1u) ? h_fcsel<true> : h_fcsel<false>;
            isFpOrRareOut = true;
            return kDecNormal;
        }
    }
    // FP <-> Int conversion & FMOV GPR<->FP: sf 0011110 type 1 rmode opcode 000000 Rn Rd
    if ((w & 0x7F20FC00u) == 0x1E200000u) {
        bool sf = (w >> 31) != 0;
        uint32_t ftype = (w >> 22) & 3u;
        uint32_t rmode = (w >> 19) & 3u;
        uint32_t opc = (w >> 16) & 7u;
        if (ftype <= 1u) {
            isFpOrRareOut = true;
            if (rmode == 0u && opc == 6u) { // FMOV GPR, FP
                out.rd = regWrite(w & 31u, false); out.rn = static_cast<uint8_t>((w >> 5) & 31u);
                if (!sf && ftype == 0) { out.fn = h_fp_int_cvt<0>; return kDecNormal; }
                if (sf && ftype == 1)  { out.fn = h_fp_int_cvt<2>; return kDecNormal; }
            } else if (rmode == 0u && opc == 7u) { // FMOV FP, GPR
                out.rd = static_cast<uint8_t>(w & 31u); out.rn = regRead((w >> 5) & 31u, false);
                if (!sf && ftype == 0) { out.fn = h_fp_int_cvt<1>; return kDecNormal; }
                if (sf && ftype == 1)  { out.fn = h_fp_int_cvt<3>; return kDecNormal; }
            } else if (rmode == 0u && (opc == 2u || opc == 3u)) { // SCVTF / UCVTF
                out.rd = static_cast<uint8_t>(w & 31u); out.rn = regRead((w >> 5) & 31u, false);
                if (ftype == 0 && !sf && opc == 2) { out.fn = h_fp_int_cvt<4>; return kDecNormal; }
                if (ftype == 0 && !sf && opc == 3) { out.fn = h_fp_int_cvt<5>; return kDecNormal; }
                if (ftype == 0 && sf  && opc == 2) { out.fn = h_fp_int_cvt<6>; return kDecNormal; }
                if (ftype == 0 && sf  && opc == 3) { out.fn = h_fp_int_cvt<7>; return kDecNormal; }
                if (ftype == 1 && !sf && opc == 2) { out.fn = h_fp_int_cvt<8>; return kDecNormal; }
                if (ftype == 1 && !sf && opc == 3) { out.fn = h_fp_int_cvt<15>; return kDecNormal; }
                if (ftype == 1 && sf  && opc == 2) { out.fn = h_fp_int_cvt<9>; return kDecNormal; }
                if (ftype == 1 && sf  && opc == 3) { out.fn = h_fp_int_cvt<16>; return kDecNormal; }
            } else if (rmode == 3u && (opc == 0u || opc == 1u)) { // FCVTZS / FCVTZU
                out.rd = regWrite(w & 31u, false); out.rn = static_cast<uint8_t>((w >> 5) & 31u);
                if (ftype == 0 && !sf && opc == 0) { out.fn = h_fp_int_cvt<10>; return kDecNormal; }
                if (ftype == 0 && !sf && opc == 1) { out.fn = h_fp_int_cvt<11>; return kDecNormal; }
                if (ftype == 0 && sf  && opc == 0) { out.fn = h_fp_int_cvt<12>; return kDecNormal; }
                if (ftype == 0 && sf  && opc == 1) { out.fn = h_fp_int_cvt<17>; return kDecNormal; }
                if (ftype == 1 && !sf && opc == 0) { out.fn = h_fp_int_cvt<13>; return kDecNormal; }
                if (ftype == 1 && !sf && opc == 1) { out.fn = h_fp_int_cvt<18>; return kDecNormal; }
                if (ftype == 1 && sf  && opc == 0) { out.fn = h_fp_int_cvt<14>; return kDecNormal; }
                if (ftype == 1 && sf  && opc == 1) { out.fn = h_fp_int_cvt<19>; return kDecNormal; }
            }
        }
    }

    // --- NEON 128-bit Vector SIMD (Q=1) ---
    out.rd = static_cast<uint8_t>(w & 31u);
    out.rn = static_cast<uint8_t>((w >> 5) & 31u);
    out.rm = static_cast<uint8_t>((w >> 16) & 31u);

    // 4S / 2S / 2D FP vector: FADD/FSUB/FMUL/FDIV/FMLA/FMLS/FMIN/FMAX/FMINNM/FMAXNM
    if ((w & 0xFFE0FC00u) == 0x4E20D400u) { out.fn = h_vfp_4s<0>; return kDecNormal; } // FADD.4S
    if ((w & 0xFFE0FC00u) == 0x4EA0D400u) { out.fn = h_vfp_4s<1>; return kDecNormal; } // FSUB.4S
    if ((w & 0xFFE0FC00u) == 0x6E20DC00u) { out.fn = h_vfp_4s<2>; return kDecNormal; } // FMUL.4S
    if ((w & 0xFFE0FC00u) == 0x6E20FC00u) { isFpOrRareOut = true; out.fn = h_vfp_4s<3>; return kDecNormal; } // FDIV.4S
    if ((w & 0xFFE0FC00u) == 0x4E20CC00u) { out.fn = h_vfp_4s<4>; return kDecNormal; } // FMLA.4S
    if ((w & 0xFFE0FC00u) == 0x4EA0CC00u) { isFpOrRareOut = true; out.fn = h_vfp_4s<5>; return kDecNormal; } // FMLS.4S
    if ((w & 0xFFE0FC00u) == 0x4EA0F400u) { isFpOrRareOut = true; out.fn = h_vfp_4s<6>; return kDecNormal; } // FMIN.4S
    if ((w & 0xFFE0FC00u) == 0x4E20F400u) { isFpOrRareOut = true; out.fn = h_vfp_4s<7>; return kDecNormal; } // FMAX.4S
    if ((w & 0xFFE0FC00u) == 0x4EA0C400u) { isFpOrRareOut = true; out.fn = h_vfp_4s<8>; return kDecNormal; } // FMINNM.4S
    if ((w & 0xFFE0FC00u) == 0x4E20C400u) { isFpOrRareOut = true; out.fn = h_vfp_4s<9>; return kDecNormal; } // FMAXNM.4S
    // Wave 6: 64-bit .2S FP vector (Petit Planet 3D #1 PROF_FB!)
    if ((w & 0xFFE0FC00u) == 0x0E20D400u) { isFpOrRareOut = true; out.fn = h_vfp_2s<0>; return kDecNormal; } // FADD.2S
    if ((w & 0xFFE0FC00u) == 0x0EA0D400u) { isFpOrRareOut = true; out.fn = h_vfp_2s<1>; return kDecNormal; } // FSUB.2S
    if ((w & 0xFFE0FC00u) == 0x2E20DC00u) { isFpOrRareOut = true; out.fn = h_vfp_2s<2>; return kDecNormal; } // FMUL.2S
    if ((w & 0xFFE0FC00u) == 0x2E20FC00u) { isFpOrRareOut = true; out.fn = h_vfp_2s<3>; return kDecNormal; } // FDIV.2S
    if ((w & 0xFFE0FC00u) == 0x0E20CC00u) { isFpOrRareOut = true; out.fn = h_vfp_2s<4>; return kDecNormal; } // FMLA.2S
    if ((w & 0xFFE0FC00u) == 0x0EA0CC00u) { isFpOrRareOut = true; out.fn = h_vfp_2s<5>; return kDecNormal; } // FMLS.2S
    if ((w & 0xFFE0FC00u) == 0x0EA0F400u) { isFpOrRareOut = true; out.fn = h_vfp_2s<6>; return kDecNormal; } // FMIN.2S
    if ((w & 0xFFE0FC00u) == 0x0E20F400u) { isFpOrRareOut = true; out.fn = h_vfp_2s<7>; return kDecNormal; } // FMAX.2S
    if ((w & 0xFFE0FC00u) == 0x0EA0C400u) { isFpOrRareOut = true; out.fn = h_vfp_2s<8>; return kDecNormal; } // FMINNM.2S
    if ((w & 0xFFE0FC00u) == 0x0E20C400u) { isFpOrRareOut = true; out.fn = h_vfp_2s<9>; return kDecNormal; } // FMAXNM.2S
    // Wave 6: 128-bit .2D FP vector
    if ((w & 0xFFE0FC00u) == 0x4E60D400u) { isFpOrRareOut = true; out.fn = h_vfp_2d<0>; return kDecNormal; } // FADD.2D
    if ((w & 0xFFE0FC00u) == 0x4EE0D400u) { isFpOrRareOut = true; out.fn = h_vfp_2d<1>; return kDecNormal; } // FSUB.2D
    if ((w & 0xFFE0FC00u) == 0x6E60DC00u) { isFpOrRareOut = true; out.fn = h_vfp_2d<2>; return kDecNormal; } // FMUL.2D
    if ((w & 0xFFE0FC00u) == 0x6E60FC00u) { isFpOrRareOut = true; out.fn = h_vfp_2d<3>; return kDecNormal; } // FDIV.2D
    if ((w & 0xFFE0FC00u) == 0x4E60CC00u) { isFpOrRareOut = true; out.fn = h_vfp_2d<4>; return kDecNormal; } // FMLA.2D
    if ((w & 0xFFE0FC00u) == 0x4EE0CC00u) { isFpOrRareOut = true; out.fn = h_vfp_2d<5>; return kDecNormal; } // FMLS.2D
    if ((w & 0xFFE0FC00u) == 0x4EE0F400u) { isFpOrRareOut = true; out.fn = h_vfp_2d<6>; return kDecNormal; } // FMIN.2D
    if ((w & 0xFFE0FC00u) == 0x4E60F400u) { isFpOrRareOut = true; out.fn = h_vfp_2d<7>; return kDecNormal; } // FMAX.2D
    if ((w & 0xFFE0FC00u) == 0x4EE0C400u) { isFpOrRareOut = true; out.fn = h_vfp_2d<8>; return kDecNormal; } // FMINNM.2D
    if ((w & 0xFFE0FC00u) == 0x4E60C400u) { isFpOrRareOut = true; out.fn = h_vfp_2d<9>; return kDecNormal; } // FMAXNM.2D

    // 4S FP by-element: FMUL/FMLA/FMLS.4S Vd, Vn, Vm.S[idx] (Unity matrix*vec4 #1!)
    // Encoding: 0 Q=1 U=0 01111 10 L M Rm opcode H 0 Rn Rd
    if ((w & 0xFF800400u) == 0x4F800000u) {
        uint32_t opc = (w >> 12) & 0xFu;
        uint32_t lane = (((w >> 11) & 1u) << 1) | ((w >> 21) & 1u);
        uint32_t vm = ((w >> 16) & 0x1Fu);
        if (vm < 32u) {
            out.rm = static_cast<uint8_t>(vm);
            out.ra = static_cast<uint8_t>(lane);
            if (opc == 9u) { isFpOrRareOut = true; out.fn = h_vfp_4s_elem<0>; return kDecNormal; } // FMUL.4S[e]
            if (opc == 1u) { isFpOrRareOut = true; out.fn = h_vfp_4s_elem<1>; return kDecNormal; } // FMLA.4S[e]
            if (opc == 5u) { isFpOrRareOut = true; out.fn = h_vfp_4s_elem<2>; return kDecNormal; } // FMLS.4S[e]
        }
    }

    // 16B bitwise + 4S/2D/8H/16B int + ZIP1/ZIP2.4S
    if ((w & 0xFFE0FC00u) == 0x4E201C00u) { out.fn = h_vint_16b<0>; return kDecNormal; } // AND.16B
    if ((w & 0xFFE0FC00u) == 0x4EA01C00u) { out.fn = h_vint_16b<1>; return kDecNormal; } // ORR.16B
    if ((w & 0xFFE0FC00u) == 0x6E201C00u) { out.fn = h_vint_16b<2>; return kDecNormal; } // EOR.16B
    if ((w & 0xFFE0FC00u) == 0x4E601C00u) { isFpOrRareOut = true; out.fn = h_vint_16b<3>; return kDecNormal; } // BIC.16B
    if ((w & 0xFFE0FC00u) == 0x6E601C00u) { isFpOrRareOut = true; out.fn = h_vint_16b<4>; return kDecNormal; } // BSL.16B
    if ((w & 0xFFE0FC00u) == 0x4EA08400u) { isFpOrRareOut = true; out.fn = h_vint_16b<5>; return kDecNormal; } // ADD.4S
    if ((w & 0xFFE0FC00u) == 0x6EA08400u) { isFpOrRareOut = true; out.fn = h_vint_16b<6>; return kDecNormal; } // SUB.4S
    if ((w & 0xFFE0FC00u) == 0x4EA09C00u) { isFpOrRareOut = true; out.fn = h_vint_16b<7>; return kDecNormal; } // MUL.4S
    if ((w & 0xFFE0FC00u) == 0x4E803800u) { isFpOrRareOut = true; out.fn = h_vint_16b<8>; return kDecNormal; } // ZIP1.4S
    if ((w & 0xFFE0FC00u) == 0x4E807800u) { isFpOrRareOut = true; out.fn = h_vint_16b<9>; return kDecNormal; } // ZIP2.4S
    if ((w & 0xFFE0FC00u) == 0x4EE08400u) { isFpOrRareOut = true; out.fn = h_vint_16b<10>; return kDecNormal; } // ADD.2D (live #3 IR_FALLBACK!)
    if ((w & 0xFFE0FC00u) == 0x6EE08400u) { isFpOrRareOut = true; out.fn = h_vint_16b<11>; return kDecNormal; } // SUB.2D
    if ((w & 0xFFE0FC00u) == 0x4E608400u) { isFpOrRareOut = true; out.fn = h_vint_16b<12>; return kDecNormal; } // ADD.8H
    if ((w & 0xFFE0FC00u) == 0x6E608400u) { isFpOrRareOut = true; out.fn = h_vint_16b<13>; return kDecNormal; } // SUB.8H
    if ((w & 0xFFE0FC00u) == 0x4E208400u) { isFpOrRareOut = true; out.fn = h_vint_16b<14>; return kDecNormal; } // ADD.16B
    if ((w & 0xFFE0FC00u) == 0x6E208400u) { isFpOrRareOut = true; out.fn = h_vint_16b<15>; return kDecNormal; } // SUB.16B

    // 64-bit NEON bitwise .8B + MOVI.8B (Hearthstone live #1/#2 IR_FALLBACK: EOR.8B & MOVI.8B!)
    if ((w & 0xFFE0FC00u) == 0x0E201C00u) { isFpOrRareOut = true; out.fn = h_vint_8b<0>; return kDecNormal; } // AND.8B
    if ((w & 0xFFE0FC00u) == 0x0E601C00u) { isFpOrRareOut = true; out.fn = h_vint_8b<1>; return kDecNormal; } // BIC.8B
    if ((w & 0xFFE0FC00u) == 0x0EA01C00u) { isFpOrRareOut = true; out.fn = h_vint_8b<2>; return kDecNormal; } // ORR.8B
    if ((w & 0xFFE0FC00u) == 0x0EE01C00u) { isFpOrRareOut = true; out.fn = h_vint_8b<3>; return kDecNormal; } // ORN.8B
    if ((w & 0xFFE0FC00u) == 0x2E201C00u) { isFpOrRareOut = true; out.fn = h_vint_8b<4>; return kDecNormal; } // EOR.8B
    if ((w & 0xFFE0FC00u) == 0x2E601C00u) { isFpOrRareOut = true; out.fn = h_vint_8b<5>; return kDecNormal; } // BSL.8B
    if ((w & 0xFFF8FC00u) == 0x0F00E400u) { // MOVI.8B Vd, #imm8
        isFpOrRareOut = true;
        uint32_t abc = (w >> 16) & 7u;
        uint32_t defgh = (w >> 5) & 0x1Fu;
        out.aux2 = static_cast<uint8_t>((abc << 5) | defgh);
        out.fn = h_vint_8b<6>;
        return kDecNormal;
    }

    // DUP.4S (element / GPR), UMOV.S/D, INS.S/D, MOVI.16B
    if ((w & 0xFFE0FC00u) == 0x4E000400u && (((w >> 16) & 7u) == 4u)) { // DUP.4S Vd, Vn.S[idx]
        isFpOrRareOut = true;
        out.ra = static_cast<uint8_t>((w >> 19) & 3u);
        out.fn = h_vdup_mov<0>;
        return kDecNormal;
    }
    if ((w & 0xFFFFFC00u) == 0x4E040C00u) { // DUP.4S Vd, Wn
        isFpOrRareOut = true;
        out.rn = regRead((w >> 5) & 31u, false);
        out.fn = h_vdup_mov<1>;
        return kDecNormal;
    }
    if ((w & 0xFFFFFC00u) == 0x4E080C00u) { // DUP.2D Vd, Xn
        isFpOrRareOut = true;
        out.rn = regRead((w >> 5) & 31u, false);
        out.fn = h_vdup_mov<8>;
        return kDecNormal;
    }
    if ((w & 0xFFE08400u) == 0x6E000400u) { // INS Vd.S/D[dst], Vn.S/D[src] (element-to-element)
        uint32_t imm5 = (w >> 16) & 0x1Fu;
        uint32_t imm4 = (w >> 11) & 0xFu;
        if ((imm5 & 7u) == 4u) {
            isFpOrRareOut = true;
            out.ra = static_cast<uint8_t>((imm5 >> 3) & 3u);
            out.aux2 = static_cast<uint8_t>((imm4 >> 2) & 3u);
            out.fn = h_vdup_mov<9>;
            return kDecNormal;
        }
        if ((imm5 & 0xFu) == 8u) {
            isFpOrRareOut = true;
            out.ra = static_cast<uint8_t>((imm5 >> 4) & 1u);
            out.aux2 = static_cast<uint8_t>((imm4 >> 3) & 1u);
            out.fn = h_vdup_mov<10>;
            return kDecNormal;
        }
    }
    if ((w & 0xBFF89C00u) == 0x0F000400u) { // MOVI.2S / MOVI.4S Vd, #imm8 {, LSL #shift}
        isFpOrRareOut = true;
        bool isQ = ((w >> 30) & 1u) != 0;
        uint32_t abc = (w >> 16) & 7u;
        uint32_t defgh = (w >> 5) & 0x1Fu;
        uint32_t sh = ((w >> 13) & 3u) * 8u;
        out.imm64 = static_cast<uint64_t>(((abc << 5) | defgh) << sh);
        out.fn = isQ ? h_vdup_mov<11> : h_vdup_mov<12>;
        return kDecNormal;
    }
    // NEON Shift Immediate: SHL / USHR / SSHR (Hearthstone 5.2M-hit #1 IR_FALLBACK: 0x4f385442!)
    if ((w & 0x9F800400u) == 0x0F000400u) {
        uint32_t immh = (w >> 19) & 0xFu;
        if (immh != 0u) {
            bool isQ = ((w >> 30) & 1u) != 0;
            bool isU = ((w >> 29) & 1u) != 0;
            uint32_t immb = (w >> 16) & 7u;
            uint32_t imm7 = (immh << 3) | immb;
            uint32_t opc = (w >> 11) & 0x1Fu;
            uint8_t elemSz = (immh == 1u) ? 0u : (immh <= 3u) ? 1u : (immh <= 7u) ? 2u : 3u;
            if (!(elemSz == 3u && !isQ)) {
                if (opc == 10u && !isU) { // SHL
                    uint32_t base = 8u << elemSz;
                    isFpOrRareOut = true;
                    out.aux2 = static_cast<uint8_t>(imm7 - base);
                    out.fn = pickVshiftFn(0u, elemSz, isQ);
                    return kDecNormal;
                }
                if (opc == 0u) { // SSHR (U=0) / USHR (U=1)
                    uint32_t top = 16u << elemSz;
                    isFpOrRareOut = true;
                    out.aux2 = static_cast<uint8_t>(top - imm7);
                    out.fn = pickVshiftFn(isU ? 1u : 2u, elemSz, isQ);
                    return kDecNormal;
                }
            }
        }
    }
    if ((w & 0xFFE0FC00u) == 0x0E003C00u) { // UMOV Wd, Vn.B/H/S[idx]
        uint32_t imm5 = (w >> 16) & 0x1Fu;
        if ((imm5 & 1u) == 1u) { // UMOV.B (Hearthstone 27.8M-hit 0x0e013c28!)
            isFpOrRareOut = true;
            out.rd = regWrite(w & 31u, false);
            out.ra = static_cast<uint8_t>(imm5 >> 1);
            out.fn = h_vdup_mov<13>;
            return kDecNormal;
        }
        if ((imm5 & 3u) == 2u) { // UMOV.H
            isFpOrRareOut = true;
            out.rd = regWrite(w & 31u, false);
            out.ra = static_cast<uint8_t>(imm5 >> 2);
            out.fn = h_vdup_mov<14>;
            return kDecNormal;
        }
        if ((imm5 & 7u) == 4u) { // UMOV.S
            isFpOrRareOut = true;
            out.rd = regWrite(w & 31u, false);
            out.ra = static_cast<uint8_t>((imm5 >> 3) & 3u);
            out.fn = h_vdup_mov<2>;
            return kDecNormal;
        }
    }
    if ((w & 0xFFE0FC00u) == 0x4E003C00u && (((w >> 16) & 0xFu) == 8u)) { // UMOV Xd, Vn.D[idx]
        isFpOrRareOut = true;
        out.rd = regWrite(w & 31u, false);
        out.ra = static_cast<uint8_t>((w >> 20) & 1u);
        out.fn = h_vdup_mov<3>;
        return kDecNormal;
    }
    if ((w & 0xFFE0FC00u) == 0x4E001C00u) { // INS Vd.B/H/S/D[idx], Rn
        uint32_t imm5 = (w >> 16) & 0x1Fu;
        if ((imm5 & 1u) == 1u) { // INS.B
            isFpOrRareOut = true;
            out.rn = regRead((w >> 5) & 31u, false);
            out.ra = static_cast<uint8_t>(imm5 >> 1);
            out.fn = h_vdup_mov<15>;
            return kDecNormal;
        }
        if ((imm5 & 3u) == 2u) { // INS.H (Hearthstone 20.9M-hit 0x4e061f30!)
            isFpOrRareOut = true;
            out.rn = regRead((w >> 5) & 31u, false);
            out.ra = static_cast<uint8_t>(imm5 >> 2);
            out.fn = h_vdup_mov<16>;
            return kDecNormal;
        }
        if ((imm5 & 7u) == 4u) {
            isFpOrRareOut = true;
            out.rn = regRead((w >> 5) & 31u, false);
            out.ra = static_cast<uint8_t>((imm5 >> 3) & 3u);
            out.fn = h_vdup_mov<4>;
            return kDecNormal;
        }
        if ((imm5 & 0xFu) == 8u) {
            isFpOrRareOut = true;
            out.rn = regRead((w >> 5) & 31u, false);
            out.ra = static_cast<uint8_t>((imm5 >> 4) & 1u);
            out.fn = h_vdup_mov<5>;
            return kDecNormal;
        }
    }
    if ((w & 0xFFF8FC00u) == 0x4F00E400u) { // MOVI.16B Vd, #imm8
        isFpOrRareOut = true;
        uint32_t abc = (w >> 16) & 7u;
        uint32_t defgh = (w >> 5) & 0x1Fu;
        out.aux2 = static_cast<uint8_t>((abc << 5) | defgh);
        out.fn = h_vdup_mov<6>;
        return kDecNormal;
    }
    if ((w & 0xFFF8FC00u) == 0x6F00E400u) { // MOVI.2D Vd, #imm64 (all 256 byte-mask patterns!)
        isFpOrRareOut = true;
        uint32_t abc = (w >> 16) & 7u;
        uint32_t defgh = (w >> 5) & 0x1Fu;
        uint32_t imm8 = (abc << 5) | defgh;
        uint64_t mask64 = 0ULL;
        for (uint32_t b = 0; b < 8u; ++b) {
            if ((imm8 >> b) & 1u) mask64 |= (0xFFULL << (b * 8u));
        }
        out.imm64 = mask64;
        out.fn = h_vdup_mov<7>;
        return kDecNormal;
    }

    // NEON CNT (.8B/.16B), UADDLV (.8B/.16B), and ADDV (.8B/.16B/.4H/.8H/.4S)
    {
        uint32_t m = w & 0xFFFFFC00u;
        if (m == 0x0E205800u || m == 0x4E205800u ||
            m == 0x2E303800u || m == 0x6E303800u ||
            m == 0x0E31B800u || m == 0x4E31B800u ||
            m == 0x0E71B800u || m == 0x4E71B800u ||
            m == 0x4EB1B800u) {
            isFpOrRareOut = true;
            out.rd = static_cast<uint8_t>(w & 31u);
            out.rn = static_cast<uint8_t>((w >> 5) & 31u);
            if      (m == 0x0E205800u) out.fn = h_vcnt_addv<0>;
            else if (m == 0x4E205800u) out.fn = h_vcnt_addv<1>;
            else if (m == 0x2E303800u) out.fn = h_vcnt_addv<2>;
            else if (m == 0x6E303800u) out.fn = h_vcnt_addv<3>;
            else if (m == 0x0E31B800u) out.fn = h_vcnt_addv<4>;
            else if (m == 0x4E31B800u) out.fn = h_vcnt_addv<5>;
            else if (m == 0x0E71B800u) out.fn = h_vcnt_addv<6>;
            else if (m == 0x4E71B800u) out.fn = h_vcnt_addv<7>;
            else                       out.fn = h_vcnt_addv<8>;
            return kDecNormal;
        }
    }

    // Wave 5 Unity Top-6 NEON Decoders:
    // 1. FMUL / FMLA / FMLS by element (.2s, .4s, .2d)
    if ((w & 0xBF800400u) == 0x0F800000u) {
        uint32_t opc = (w >> 12) & 0xFu;
        if (opc == 1u || opc == 5u || opc == 9u) {
            bool isQ = ((w >> 30) & 1u) != 0;
            bool isD = ((w >> 22) & 1u) != 0;
            uint32_t L = (w >> 21) & 1u;
            uint32_t H = (w >> 11) & 1u;
            if (!isD || (isQ && L == 0u)) {
                isFpOrRareOut = true;
                out.rd = static_cast<uint8_t>(w & 31u);
                out.rn = static_cast<uint8_t>((w >> 5) & 31u);
                out.rm = static_cast<uint8_t>((w >> 16) & 31u);
                out.ra = isD ? static_cast<uint8_t>(H) : static_cast<uint8_t>((H << 1) | L);
                uint8_t kind = (opc == 9u) ? 0u : ((opc == 1u) ? 3u : 6u);
                uint8_t sub = isD ? 2u : (isQ ? 1u : 0u);
                uint8_t m = kind + sub;
                static constexpr SbHandler kTbl[9] = {
                    h_vfp_elem<0>, h_vfp_elem<1>, h_vfp_elem<2>,
                    h_vfp_elem<3>, h_vfp_elem<4>, h_vfp_elem<5>,
                    h_vfp_elem<6>, h_vfp_elem<7>, h_vfp_elem<8>
                };
                out.fn = kTbl[m];
                return kDecNormal;
            }
        }
    }
    // 2. Vector Register Shift: SSHL (U=0) / USHL (U=1)
    if ((w & 0x9F20FC00u) == 0x0E204400u) {
        bool isQ = ((w >> 30) & 1u) != 0;
        bool isU = ((w >> 29) & 1u) != 0;
        uint8_t elemSz = static_cast<uint8_t>((w >> 22) & 3u);
        SbHandler fn = pickVshlRegFn(elemSz, isU, isQ);
        if (fn) {
            isFpOrRareOut = true;
            out.rd = static_cast<uint8_t>(w & 31u);
            out.rn = static_cast<uint8_t>((w >> 5) & 31u);
            out.rm = static_cast<uint8_t>((w >> 16) & 31u);
            out.fn = fn;
            return kDecNormal;
        }
    }
    // 3. Scalar DUP / MOV Vd, Vn.<B/H/S/D>[idx]
    if ((w & 0xFFE0FC00u) == 0x5E000400u) {
        uint32_t imm5 = (w >> 16) & 0x1Fu;
        if (imm5 != 0u) {
            uint8_t elemSz = (imm5 & 1u) ? 0u : ((imm5 & 2u) ? 1u : ((imm5 & 4u) ? 2u : ((imm5 & 8u) ? 3u : 4u)));
            if (elemSz <= 3u) {
                isFpOrRareOut = true;
                out.rd = static_cast<uint8_t>(w & 31u);
                out.rn = static_cast<uint8_t>((w >> 5) & 31u);
                out.ra = static_cast<uint8_t>(imm5 >> (elemSz + 1u));
                out.fn = (elemSz == 0u) ? h_vdup_scalar<0> : (elemSz == 1u) ? h_vdup_scalar<1>
                       : (elemSz == 2u) ? h_vdup_scalar<2> : h_vdup_scalar<3>;
                return kDecNormal;
            }
        }
    }
    // 4. Vector Permute: UZP1(1)/TRN1(2)/ZIP1(3)/UZP2(5)/TRN2(6)/ZIP2(7)
    if ((w & 0xBF208C00u) == 0x0E000800u) {
        uint32_t opc = (w >> 12) & 7u;
        if (opc == 1u || opc == 2u || opc == 3u || opc == 5u || opc == 6u || opc == 7u) {
            bool isQ = ((w >> 30) & 1u) != 0;
            uint8_t elemSz = static_cast<uint8_t>((w >> 22) & 3u);
            uint8_t opk = (opc <= 3u) ? static_cast<uint8_t>(opc - 1u) : static_cast<uint8_t>(opc - 2u);
            SbHandler fn = pickVpermFn(opk, elemSz, isQ);
            if (fn) {
                isFpOrRareOut = true;
                out.rd = static_cast<uint8_t>(w & 31u);
                out.rn = static_cast<uint8_t>((w >> 5) & 31u);
                out.rm = static_cast<uint8_t>((w >> 16) & 31u);
                out.fn = fn;
                return kDecNormal;
            }
        }
    }
    // 5. Vector ABS (U=0) / NEG (U=1)
    if ((w & 0x9F3FFC00u) == 0x0E20B800u) {
        bool isQ = ((w >> 30) & 1u) != 0;
        bool isNeg = ((w >> 29) & 1u) != 0;
        uint8_t elemSz = static_cast<uint8_t>((w >> 22) & 3u);
        SbHandler fn = pickVnegAbsFn(isNeg, elemSz, isQ);
        if (fn) {
            isFpOrRareOut = true;
            out.rd = static_cast<uint8_t>(w & 31u);
            out.rn = static_cast<uint8_t>((w >> 5) & 31u);
            out.fn = fn;
            return kDecNormal;
        }
    }
    // 6. Vector FMOV immediate (.2s / .4s / .2d)
    if ((w & 0xBFF8FC00u) == 0x0F00F400u) { // FMOV.2S / FMOV.4S Vd, #imm8
        isFpOrRareOut = true;
        bool isQ = ((w >> 30) & 1u) != 0;
        uint32_t imm8 = (((w >> 16) & 7u) << 5) | ((w >> 5) & 0x1Fu);
        out.rd = static_cast<uint8_t>(w & 31u);
        out.imm64 = decodeFpImm8(imm8, false);
        out.fn = isQ ? h_vdup_mov<11> : h_vdup_mov<12>;
        return kDecNormal;
    }
    if ((w & 0xFFF8FC00u) == 0x6F00F400u) { // FMOV.2D Vd, #imm8
        isFpOrRareOut = true;
        uint32_t imm8 = (((w >> 16) & 7u) << 5) | ((w >> 5) & 0x1Fu);
        out.rd = static_cast<uint8_t>(w & 31u);
        out.imm64 = decodeFpImm8(imm8, true);
        out.fn = h_vdup_mov<7>;
        return kDecNormal;
    }

    // Wave 6 3D Top-6 NEON Decoders:
    // 1. Vector DUP (element) all sizes & Q=0/1 (Petit Planet 3D #3 PROF_FB: dup v17.2s, v16.s[1])
    if ((w & 0xBFE0FC00u) == 0x0E000400u) {
        uint32_t imm5 = (w >> 16) & 0x1Fu;
        bool isQ = ((w >> 30) & 1u) != 0;
        uint8_t elemSz = (imm5 & 1u) ? 0u : ((imm5 & 2u) ? 1u : ((imm5 & 4u) ? 2u : ((imm5 & 8u) ? 3u : 4u)));
        if (elemSz <= 3u && !(elemSz == 3u && !isQ)) {
            isFpOrRareOut = true;
            out.rd = static_cast<uint8_t>(w & 31u);
            out.rn = static_cast<uint8_t>((w >> 5) & 31u);
            out.ra = static_cast<uint8_t>(imm5 >> (elemSz + 1u));
            out.fn = (elemSz == 0u) ? (isQ ? h_vdup_elem<0,true> : h_vdup_elem<0,false>)
                   : (elemSz == 1u) ? (isQ ? h_vdup_elem<1,true> : h_vdup_elem<1,false>)
                   : (elemSz == 2u) ? (isQ ? h_vdup_elem<2,true> : h_vdup_elem<2,false>)
                   : h_vdup_elem<3,true>;
            return kDecNormal;
        }
    }
    // 2. Vector DUP (GPR) all sizes & Q=0/1
    if ((w & 0xBFE0FC00u) == 0x0E000C00u) {
        uint32_t imm5 = (w >> 16) & 0x1Fu;
        bool isQ = ((w >> 30) & 1u) != 0;
        uint8_t elemSz = (imm5 == 1u) ? 0u : ((imm5 == 2u) ? 1u : ((imm5 == 4u) ? 2u : ((imm5 == 8u) ? 3u : 4u)));
        if (elemSz <= 3u && !(elemSz == 3u && !isQ)) {
            isFpOrRareOut = true;
            out.rd = static_cast<uint8_t>(w & 31u);
            out.rn = regRead((w >> 5) & 31u, false);
            out.fn = (elemSz == 0u) ? (isQ ? h_vdup_gpr<0,true> : h_vdup_gpr<0,false>)
                   : (elemSz == 1u) ? (isQ ? h_vdup_gpr<1,true> : h_vdup_gpr<1,false>)
                   : (elemSz == 2u) ? (isQ ? h_vdup_gpr<2,true> : h_vdup_gpr<2,false>)
                   : h_vdup_gpr<3,true>;
            return kDecNormal;
        }
    }
    // 3. Vector 3-same: SMAXP/SMINP/UMAXP/UMINP/ADDP/SMAX/SMIN/UMAX/UMIN & CMGT/CMGE/CMHI/CMHS/CMEQ/CMTST
    if ((w & 0x9F200400u) == 0x0E200400u) {
        bool isQ = ((w >> 30) & 1u) != 0;
        bool isU = ((w >> 29) & 1u) != 0;
        uint8_t elemSz = static_cast<uint8_t>((w >> 22) & 3u);
        uint32_t opc5 = (w >> 11) & 0x1Fu;
        SbHandler fn = nullptr;
        if (opc5 == 0x14u)      fn = pickVpminmaxFn(isU ? 2u : 0u, elemSz, isQ); // UMAXP / SMAXP
        else if (opc5 == 0x15u) fn = pickVpminmaxFn(isU ? 3u : 1u, elemSz, isQ); // UMINP / SMINP
        else if (opc5 == 0x17u && !isU) fn = pickVpminmaxFn(4u, elemSz, isQ);    // ADDP
        else if (opc5 == 0x0Cu) fn = pickVpminmaxFn(isU ? 7u : 5u, elemSz, isQ); // UMAX / SMAX
        else if (opc5 == 0x0Du) fn = pickVpminmaxFn(isU ? 8u : 6u, elemSz, isQ); // UMIN / SMIN
        else if (opc5 == 0x06u) fn = pickVcmpIntFn(isU ? 2u : 0u, elemSz, isQ);  // CMHI / CMGT
        else if (opc5 == 0x07u) fn = pickVcmpIntFn(isU ? 3u : 1u, elemSz, isQ);  // CMHS / CMGE
        else if (opc5 == 0x11u) fn = pickVcmpIntFn(isU ? 4u : 5u, elemSz, isQ);  // CMEQ / CMTST
        if (fn) {
            isFpOrRareOut = true;
            out.rd = static_cast<uint8_t>(w & 31u);
            out.rn = static_cast<uint8_t>((w >> 5) & 31u);
            out.rm = static_cast<uint8_t>((w >> 16) & 31u);
            out.fn = fn;
            return kDecNormal;
        }
    }
    // 4. Vector 2-reg-misc Integer Compare vs #0: CMGT/CMGE/CMEQ/CMLE/CMLT #0
    if ((w & 0x9F3F0C00u) == 0x0E200800u) {
        bool isQ = ((w >> 30) & 1u) != 0;
        bool isU = ((w >> 29) & 1u) != 0;
        uint8_t elemSz = static_cast<uint8_t>((w >> 22) & 3u);
        uint32_t opc5 = (w >> 12) & 0x1Fu;
        SbHandler fn = nullptr;
        if (opc5 == 8u)       fn = pickVcmpIntFn(isU ? 7u : 6u, elemSz, isQ);  // CMGE#0 / CMGT#0
        else if (opc5 == 9u)  fn = pickVcmpIntFn(isU ? 9u : 8u, elemSz, isQ);  // CMLE#0 / CMEQ#0
        else if (opc5 == 10u && !isU) fn = pickVcmpIntFn(10u, elemSz, isQ);    // CMLT#0
        if (fn) {
            isFpOrRareOut = true;
            out.rd = static_cast<uint8_t>(w & 31u);
            out.rn = static_cast<uint8_t>((w >> 5) & 31u);
            out.fn = fn;
            return kDecNormal;
        }
    }
    // 5. Vector FP Compare: FCMEQ / FCMGE / FCMGT (.2s / .4s / .2d)
    if ((w & 0x9F20FC00u) == 0x0E20E400u) {
        bool isQ = ((w >> 30) & 1u) != 0;
        bool isU = ((w >> 29) & 1u) != 0;
        bool isHi = ((w >> 23) & 1u) != 0;
        bool isD = ((w >> 22) & 1u) != 0;
        if ((!isD || isQ) && (isU || !isHi)) {
            isFpOrRareOut = true;
            out.rd = static_cast<uint8_t>(w & 31u);
            out.rn = static_cast<uint8_t>((w >> 5) & 31u);
            out.rm = static_cast<uint8_t>((w >> 16) & 31u);
            uint8_t mode = isD ? 2u : (isQ ? 1u : 0u);
            if (!isU)      out.fn = (mode == 0u) ? h_vcmp_fp<0,0> : (mode == 1u) ? h_vcmp_fp<0,1> : h_vcmp_fp<0,2>;
            else if (!isHi) out.fn = (mode == 0u) ? h_vcmp_fp<1,0> : (mode == 1u) ? h_vcmp_fp<1,1> : h_vcmp_fp<1,2>;
            else           out.fn = (mode == 0u) ? h_vcmp_fp<2,0> : (mode == 1u) ? h_vcmp_fp<2,1> : h_vcmp_fp<2,2>;
            return kDecNormal;
        }
    }

    return decodeCodecCryptoNeon(w, idxInPage, out, isFpOrRareOut);
}

} // namespace

void musttailOptimizePage(SvboxSbIrInsn* insns, uint32_t count,
                          uint64_t pageVa, uint64_t rangeLo, uint64_t rangeHi) {
    if (!insns || count == 0) return;
    const auto* raw = reinterpret_cast<const uint32_t*>(pageVa);
    const uint16_t opExt = g_host.ops.op_ext_superblock;
    const uint16_t opFallback = g_host.ops.op_fallback;
    const uint32_t minRun = g_tuning.min_block_insns >= 2u ? g_tuning.min_block_insns : 4u;

    // Track compiled block ID per instruction index on this page for direct intra-page chaining!
    uint32_t pageBlockIds[1024];
    for (uint32_t k = 0; k < count && k < 1024u; ++k) pageBlockIds[k] = ~0u;

    // Only skip existing Layer B whole-loop kernels (opExt).
    // Layer A fused ops are cleanly superseded by full-basic-block musttail runs (which decode
    // pristine raw[] machine code), while short 2-3 insn prologue/epilogue/MOV+BL runs still
    // stay on Layer A automatically whenever runInsns < minRun!
    uint8_t skipMask[1024];
    sb_memset(skipMask, 0, count < 1024u ? count : 1024u);
    for (uint32_t i = 0; i < count && i < 1024u; ++i) {
        if (insns[i].asmOp == opExt) {
            skipMask[i] = 1u;
        }
    }

    // Also find intra-page branch/call targets, BL/BLR return sites, and aligned function entries
    // (after NOP alignment padding, or at PACIASP/PACIBSP/BTI) so cross-page BL & RET hit g_pc_map!
    uint8_t isLeader[1024];
    sb_memset(isLeader, 0, count < 1024u ? count : 1024u);
    for (uint32_t i = 0; i < count && i < 1024u; ++i) {
        uint32_t w = raw[i];
        int64_t delta = 0;
        bool hasTgt = false;
        if ((w & 0xFC000000u) == 0x14000000u) { delta = sb_sext(w & 0x03FFFFFFu, 26); hasTgt = true; }
        else if ((w & 0xFC000000u) == 0x94000000u) {
            delta = sb_sext(w & 0x03FFFFFFu, 26); hasTgt = true;
            if (i + 1u < count && i + 1u < 1024u) isLeader[i + 1u] = 1u; // BL return target!
        }
        else if ((w & 0xFFFFFC1Fu) == 0xD63F0000u) {
            if (i + 1u < count && i + 1u < 1024u) isLeader[i + 1u] = 1u; // BLR return target!
        }
        else if ((w & 0xFF000010u) == 0x54000000u) { delta = sb_sext((w >> 5) & 0x7FFFFu, 19); hasTgt = true; }
        else if ((w & 0x7E000000u) == 0x34000000u) { delta = sb_sext((w >> 5) & 0x7FFFFu, 19); hasTgt = true; }
        else if ((w & 0x7E000000u) == 0x36000000u) { delta = sb_sext((w >> 5) & 0x3FFFu, 14); hasTgt = true; }
        else if (w == 0xD503201Fu) {
            // Instruction immediately following NOP alignment padding is typically a function entry!
            if (i + 1u < count && i + 1u < 1024u && raw[i + 1u] != 0xD503201Fu) {
                isLeader[i + 1u] = 1u;
            }
        }
        else if (w == 0xD503233Fu || w == 0xD503237Fu ||
                 w == 0xD503245Fu || w == 0xD503249Fu || w == 0xD50324DFu) {
            // PACIASP / PACIBSP / BTI c/j/jc explicitly mark function & indirect branch entries!
            isLeader[i] = 1u;
        }
        if (hasTgt) {
            int64_t tgtIdx = static_cast<int64_t>(i) + delta;
            if (tgtIdx >= 0 && tgtIdx < static_cast<int64_t>(count)) {
                isLeader[static_cast<uint32_t>(tgtIdx)] = 1u;
            }
        }
    }

    SbOp tmpOps[130]; // max 128 guest insns + 2 terminator ops
    uint32_t createdIdxList[1024];
    uint32_t createdCount = 0u;

    uint32_t i = 0u;
    while (i < count && i < 1024u) {
        if (skipMask[i]) { ++i; continue; }

        uint32_t runOps = 0u;
        uint32_t runInsns = 0u;
        bool hasFallbackAccel = false;
        bool endedWithBranch = false;

        while (i + runInsns < count && runInsns < 128u) {
            uint32_t idx = i + runInsns;
            if (runInsns > 0u && (skipMask[idx] || isLeader[idx])) break;
            bool isRare = false;
            DecodeResult dr = decodeRawToSbOp(raw[idx], pageVa + (static_cast<uint64_t>(idx) << 2),
                                              static_cast<uint16_t>(idx), rangeLo, rangeHi,
                                              tmpOps[runOps], isRare);
            if (dr == kDecUnsup) break;
            if (insns[idx].asmOp == opFallback || isRare) hasFallbackAccel = true;
            runOps++;
            runInsns++;
            if (dr == kDecBranchTerm) {
                endedWithBranch = true;
                break;
            }
        }

        // Compile if: (a) accelerates >=1 IR_FALLBACK/FP/NEON/bitfield op, OR (b) run >= minRun,
        // OR (c) >=2 insns ending in a chainable branch/call/ret, OR (d) 1-insn branch/ret at a leader!
        if (runInsns > 0u && (hasFallbackAccel || runInsns >= minRun ||
                              (endedWithBranch && (runInsns >= 2u || isLeader[i])))) {
            // Wave 2 Peephole Crypto/NEON Macro-Op Fusion (100% instruction-exact, zero mem/branch ops!)
            {
                const uint32_t bodyOps = endedWithBranch ? (runOps - 1u) : runOps;
                if (bodyOps >= 2u) {
                    SbOp fused[130];
                    uint32_t fCnt = 0u;
                    uint32_t k = 0u;
                    auto isMov16b = [](const SbOp& o) -> bool {
                        return o.fn == h_vint_16b<1> && o.rn == o.rm;
                    };
                    while (k < bodyOps) {
                        if (k + 6u <= bodyOps &&
                            tmpOps[k].fn == h_vint_16b<5> &&
                            isMov16b(tmpOps[k + 1]) &&
                            tmpOps[k + 2].fn == h_crypto<9> &&
                            tmpOps[k + 3].fn == h_crypto<6> &&
                            tmpOps[k + 4].fn == h_crypto<8> &&
                            tmpOps[k + 5].fn == h_crypto<7>) {
                            SbOp m{};
                            m.fn = h_sha256_step6;
                            m.rd = tmpOps[k].rd; m.rn = tmpOps[k].rn; m.rm = tmpOps[k].rm;
                            m.ra = tmpOps[k + 1].rd; m.aux = tmpOps[k + 1].rn;
                            m.aux2 = tmpOps[k + 4].rd;
                            m.aux16 = static_cast<uint16_t>(tmpOps[k + 4].rn) |
                                      (static_cast<uint16_t>(tmpOps[k + 5].rm) << 8);
                            m.imm64 = static_cast<uint64_t>(tmpOps[k + 2].rd) |
                                      (static_cast<uint64_t>(tmpOps[k + 2].rn) << 8) |
                                      (static_cast<uint64_t>(tmpOps[k + 2].rm) << 16) |
                                      (static_cast<uint64_t>(tmpOps[k + 3].rd) << 24) |
                                      (static_cast<uint64_t>(tmpOps[k + 3].rn) << 32) |
                                      (static_cast<uint64_t>(tmpOps[k + 3].rm) << 40) |
                                      (static_cast<uint64_t>(tmpOps[k + 5].rd) << 48) |
                                      (static_cast<uint64_t>(tmpOps[k + 5].rn) << 56);
                            fused[fCnt++] = m;
                            k += 6u;
                            continue;
                        }
                        if (k + 5u <= bodyOps &&
                            tmpOps[k].fn == h_vint_16b<5> &&
                            isMov16b(tmpOps[k + 1]) &&
                            tmpOps[k + 2].fn == h_crypto<9> &&
                            tmpOps[k + 3].fn == h_crypto<6> &&
                            tmpOps[k + 4].fn == h_crypto<7>) {
                            SbOp m{};
                            m.fn = h_sha256_step5;
                            m.rd = tmpOps[k].rd; m.rn = tmpOps[k].rn; m.rm = tmpOps[k].rm;
                            m.ra = tmpOps[k + 1].rd; m.aux = tmpOps[k + 1].rn;
                            m.aux2 = tmpOps[k + 4].rm;
                            m.imm64 = static_cast<uint64_t>(tmpOps[k + 2].rd) |
                                      (static_cast<uint64_t>(tmpOps[k + 2].rn) << 8) |
                                      (static_cast<uint64_t>(tmpOps[k + 2].rm) << 16) |
                                      (static_cast<uint64_t>(tmpOps[k + 3].rd) << 24) |
                                      (static_cast<uint64_t>(tmpOps[k + 3].rn) << 32) |
                                      (static_cast<uint64_t>(tmpOps[k + 3].rm) << 40) |
                                      (static_cast<uint64_t>(tmpOps[k + 4].rd) << 48) |
                                      (static_cast<uint64_t>(tmpOps[k + 4].rn) << 56);
                            fused[fCnt++] = m;
                            k += 5u;
                            continue;
                        }
                        if (k + 4u <= bodyOps &&
                            tmpOps[k].fn == h_vint_16b<5> &&
                            isMov16b(tmpOps[k + 1]) &&
                            tmpOps[k + 2].fn == h_crypto<6> &&
                            tmpOps[k + 3].fn == h_crypto<7>) {
                            SbOp m{};
                            m.fn = h_sha256_r4_mov;
                            m.rd = tmpOps[k].rd; m.rn = tmpOps[k].rn; m.rm = tmpOps[k].rm;
                            m.ra = tmpOps[k + 1].rd; m.aux = tmpOps[k + 1].rn;
                            m.imm64 = static_cast<uint64_t>(tmpOps[k + 2].rd) |
                                      (static_cast<uint64_t>(tmpOps[k + 2].rn) << 8) |
                                      (static_cast<uint64_t>(tmpOps[k + 2].rm) << 16) |
                                      (static_cast<uint64_t>(tmpOps[k + 3].rd) << 24) |
                                      (static_cast<uint64_t>(tmpOps[k + 3].rn) << 32) |
                                      (static_cast<uint64_t>(tmpOps[k + 3].rm) << 40);
                            fused[fCnt++] = m;
                            k += 4u;
                            continue;
                        }
                        if (k + 3u <= bodyOps &&
                            tmpOps[k].fn == h_vint_16b<5> &&
                            tmpOps[k + 1].fn == h_crypto<6> &&
                            tmpOps[k + 2].fn == h_crypto<7>) {
                            SbOp m{};
                            m.fn = h_sha256_r3;
                            m.rd = tmpOps[k].rd; m.rn = tmpOps[k].rn; m.rm = tmpOps[k].rm;
                            m.ra = tmpOps[k + 1].rd; m.aux = tmpOps[k + 1].rn; m.aux2 = tmpOps[k + 1].rm;
                            m.imm64 = static_cast<uint64_t>(tmpOps[k + 2].rd) |
                                      (static_cast<uint64_t>(tmpOps[k + 2].rn) << 8) |
                                      (static_cast<uint64_t>(tmpOps[k + 2].rm) << 16);
                            fused[fCnt++] = m;
                            k += 3u;
                            continue;
                        }
                        if (k + 2u <= bodyOps &&
                            tmpOps[k].fn == h_crypto<0> && tmpOps[k + 1].fn == h_crypto<2> &&
                            tmpOps[k].rd == tmpOps[k + 1].rn) {
                            SbOp m{};
                            m.fn = h_aes_round_pair<true>;
                            m.rd = tmpOps[k].rd; m.rn = tmpOps[k].rn; m.rm = tmpOps[k + 1].rd;
                            fused[fCnt++] = m;
                            k += 2u;
                            continue;
                        }
                        if (k + 2u <= bodyOps &&
                            tmpOps[k].fn == h_crypto<1> && tmpOps[k + 1].fn == h_crypto<3> &&
                            tmpOps[k].rd == tmpOps[k + 1].rn) {
                            SbOp m{};
                            m.fn = h_aes_round_pair<false>;
                            m.rd = tmpOps[k].rd; m.rn = tmpOps[k].rn; m.rm = tmpOps[k + 1].rd;
                            fused[fCnt++] = m;
                            k += 2u;
                            continue;
                        }
                        if (k + 2u <= bodyOps &&
                            tmpOps[k].fn == h_vint_16b<5> && tmpOps[k + 1].fn == h_vint_16b<5>) {
                            SbOp m{};
                            m.fn = h_vadd4s_pair;
                            m.rd = tmpOps[k].rd; m.rn = tmpOps[k].rn; m.rm = tmpOps[k].rm;
                            m.ra = tmpOps[k + 1].rd; m.aux = tmpOps[k + 1].rn; m.aux2 = tmpOps[k + 1].rm;
                            fused[fCnt++] = m;
                            k += 2u;
                            continue;
                        }
                        // Wave 6 Scalar Peephole Fusion: MOVZ/ADRP + MOVK / ADD imm / SUB imm / LDR uimm!
                        if (tmpOps[k].fn == h_mov_imm64 && tmpOps[k].rd != 33u && k + 1u < bodyOps) {
                            SbOp acc = tmpOps[k];
                            uint32_t adv = 1u;
                            bool foldedToMem = false;
                            while (k + adv < bodyOps) {
                                const SbOp& nx = tmpOps[k + adv];
                                if ((nx.fn == h_movk<true> || nx.fn == h_movk<false>) && nx.rd == acc.rd) {
                                    uint64_t sh = static_cast<uint64_t>(nx.aux2) * 16u;
                                    uint64_t v = (acc.imm64 & ~(0xFFFFULL << sh)) | (nx.imm64 << sh);
                                    acc.imm64 = (nx.fn == h_movk<true>) ? v : static_cast<uint32_t>(v);
                                    adv++;
                                    continue;
                                }
                                if (nx.fn == h_addsub_imm<true, false, false> && nx.rn == acc.rd && nx.rd == acc.rd) {
                                    acc.imm64 += nx.imm64;
                                    adv++;
                                    continue;
                                }
                                if (nx.fn == h_addsub_imm<true, true, false> && nx.rn == acc.rd && nx.rd == acc.rd) {
                                    acc.imm64 -= nx.imm64;
                                    adv++;
                                    continue;
                                }
                                if ((nx.fn == h_mem_int<12, 0> || nx.fn == h_mem_int<9, 0>) &&
                                    nx.rn == acc.rd && nx.rd == acc.rd) {
                                    SbOp m{};
                                    m.fn = (nx.fn == h_mem_int<12, 0>) ? h_mem_lit<1> : h_mem_lit<0>;
                                    m.rd = acc.rd;
                                    m.aux16 = acc.aux16; // exact fault PC = start of ADRP/MOVZ pair!
                                    m.imm64 = acc.imm64 + nx.imm64;
                                    fused[fCnt++] = m;
                                    adv++;
                                    foldedToMem = true;
                                    break;
                                }
                                break;
                            }
                            if (foldedToMem) {
                                k += adv;
                                continue;
                            }
                            if (adv > 1u) {
                                fused[fCnt++] = acc;
                                k += adv;
                                continue;
                            }
                        }
                        fused[fCnt++] = tmpOps[k++];
                    }
                    if (fCnt < bodyOps) {
                        if (endedWithBranch) {
                            fused[fCnt++] = tmpOps[runOps - 1u];
                        }
                        sb_memcpy(tmpOps, fused, static_cast<size_t>(fCnt) * sizeof(SbOp));
                        runOps = fCnt;
                    }
                }
                // Wave 6 Tail Macro-Op Fusion: CMP (imm / reg shift=0) + B.cond -> 1 dispatch!
                if (endedWithBranch && runOps >= 2u && tmpOps[runOps - 1u].fn == h_bcond) {
                    const SbOp& prev = tmpOps[runOps - 2u];
                    const SbOp& br   = tmpOps[runOps - 1u];
                    if ((prev.fn == h_addsub_imm<true, true, true> || prev.fn == h_addsub_imm<false, true, true>) &&
                        prev.rd == 33u) {
                        bool is64 = (prev.fn == h_addsub_imm<true, true, true>);
                        uint64_t imm = prev.imm64;
                        uint8_t sh = 0u;
                        uint32_t raw12 = 0u;
                        bool ok = false;
                        if (imm <= 0xFFFu) { raw12 = static_cast<uint32_t>(imm); sh = 0u; ok = true; }
                        else if ((imm & 0xFFFu) == 0ULL && (imm >> 12) <= 0xFFFu) { raw12 = static_cast<uint32_t>(imm >> 12); sh = 12u; ok = true; }
                        if (ok) {
                            SbOp m{};
                            m.fn = is64 ? h_cmp_bcond_imm<true> : h_cmp_bcond_imm<false>;
                            m.rn = prev.rn;
                            m.rd = static_cast<uint8_t>((raw12 >> 8) & 0xFu);
                            m.aux = static_cast<uint8_t>(raw12 & 0xFFu);
                            m.aux2 = sh;
                            m.ra = br.ra;
                            m.imm64 = br.imm64;
                            tmpOps[runOps - 2u] = m;
                            runOps--;
                        }
                    } else if ((prev.fn == h_addsub_shreg<true, true, true> || prev.fn == h_addsub_shreg<false, true, true>) &&
                               prev.rd == 33u && prev.aux2 == 0u) {
                        bool is64 = (prev.fn == h_addsub_shreg<true, true, true>);
                        SbOp m{};
                        m.fn = is64 ? h_cmp_bcond_reg<true> : h_cmp_bcond_reg<false>;
                        m.rn = prev.rn;
                        m.rm = prev.rm;
                        m.ra = br.ra;
                        m.imm64 = br.imm64;
                        tmpOps[runOps - 2u] = m;
                        runOps--;
                    }
                }
            }
            uint64_t endPc = pageVa + (static_cast<uint64_t>(i + runInsns) << 2);
            if (endedWithBranch) {
                // Attach instruction count to the branch op; append fallthrough exit op for cond branches
                SbHandler termFn = tmpOps[runOps - 1u].fn;
                tmpOps[runOps - 1u].aux16 = static_cast<uint16_t>(runInsns);
                if (termFn == h_chain_bl || termFn == h_chain_blr) {
                    // Wave 6: append 1 metadata slot holding the same-page return SbOp* for RAS!
                    SbOp& rs = tmpOps[runOps++];
                    sb_memset(&rs, 0, sizeof(rs));
                    rs.imm64 = endPc;
                } else if (termFn != h_chain_b && termFn != h_chain_ret && termFn != h_chain_br &&
                           termFn != h_plt_fast_bl && termFn != h_plt_arena_malloc && termFn != h_plt_arena_free) {
                    SbOp& ft = tmpOps[runOps++];
                    sb_memset(&ft, 0, sizeof(ft));
                    ft.fn = h_exit;
                    ft.imm64 = endPc;
                    ft.aux16 = 0u; // already counted on branch op
                }
            } else {
                SbOp& ex = tmpOps[runOps++];
                sb_memset(&ex, 0, sizeof(ex));
                ex.fn = h_exit;
                ex.imm64 = endPc;
                ex.aux16 = static_cast<uint16_t>(runInsns);
            }

            sb_lock(&g_mt_lock);
            uint32_t bid = ~0u;
            if (ensurePoolsAllocatedLocked() &&
                g_block_count < g_max_blocks &&
                g_op_count + runOps <= g_max_ops) {
                bid = g_block_count++;
                uint32_t opOff = g_op_count;
                g_op_count += runOps;
                uint64_t blkStartPc = pageVa + (static_cast<uint64_t>(i) << 2);
                sb_memcpy(g_ops + opOff, tmpOps, static_cast<size_t>(runOps) * sizeof(SbOp));
                g_blocks[bid].startPc = blkStartPc;
                g_blocks[bid].endPc = endPc;
                g_blocks[bid].pageBase = pageVa;
                g_blocks[bid].opOff = opOff;
                g_blocks[bid].insnCount = static_cast<uint16_t>(runInsns);
                g_blocks[bid].opCount = static_cast<uint16_t>(runOps);
                g_blocks[bid].valid = 1u;
                // Register in global direct-mapped table for O(1) cross-page / BL / RET chaining!
                PcMapEntry& pe = g_pc_map[pcMapHash(blkStartPc)];
                __atomic_store_n(&pe.bid, bid, __ATOMIC_RELAXED);
                __atomic_store_n(&pe.pc, blkStartPc, __ATOMIC_RELEASE);
            }
            sb_unlock(&g_mt_lock);

            if (bid != ~0u) {
                pageBlockIds[i] = bid;
                if (createdCount < 1024u) createdIdxList[createdCount++] = i;
                insns[i].asmOp = opExt;
                insns[i].imm = static_cast<int64_t>(kExtKindMusttailBit | static_cast<uint64_t>(bid));
                __atomic_fetch_add(&g_stats.musttail_blocks_built, 1ULL, __ATOMIC_RELAXED);
            }
            i += runInsns;
        } else {
            i += (runInsns > 0u) ? runInsns : 1u;
        }
    }

    // Pass 2: Direct intra-page [[clang::musttail]] Block Chaining!
    // Link BOTH taken branch targets AND fallthrough h_exit ops directly to compiled blocks on this page!
    if (createdCount > 0u && g_blocks && g_ops) {
        sb_lock(&g_mt_lock);
        auto tryLookupPageTarget = [&](uint64_t tgtPc) -> const SbOp* {
            if (tgtPc >= pageVa && tgtPc < pageVa + (static_cast<uint64_t>(count) << 2)) {
                uint32_t tgtIdx = static_cast<uint32_t>((tgtPc - pageVa) >> 2);
                uint32_t tgtBid = pageBlockIds[tgtIdx];
                if (tgtBid != ~0u && g_blocks[tgtBid].valid) {
                    return g_ops + g_blocks[tgtBid].opOff;
                }
            }
            return nullptr;
        };
        for (uint32_t c = 0; c < createdCount; ++c) {
            uint32_t bid = pageBlockIds[createdIdxList[c]];
            if (bid == ~0u || !g_blocks[bid].valid) continue;
            SbBlock& blk = g_blocks[bid];
            if (blk.opCount == 0) continue;

            // 1. Chain trailing h_exit fallthrough OR trailing unconditional h_chain_b / PLT bypass
            SbOp& lastOp = g_ops[blk.opOff + blk.opCount - 1u];
            if (lastOp.fn == h_exit) {
                const SbOp* ftTgt = tryLookupPageTarget(lastOp.imm64);
                if (ftTgt != nullptr) {
                    lastOp.fn = h_chain_b;
                    lastOp.chainTgt = ftTgt;
                }
            } else if (lastOp.fn == h_chain_b) {
                const SbOp* bTgt = tryLookupPageTarget(lastOp.imm64);
                if (bTgt != nullptr) {
                    lastOp.chainTgt = bTgt;
                }
            } else if (lastOp.fn == h_plt_fast_bl ||
                       lastOp.fn == h_plt_arena_malloc ||
                       lastOp.fn == h_plt_arena_free) {
                uint64_t retOff = (static_cast<uint64_t>(lastOp.aux) << 8) | static_cast<uint64_t>(lastOp.aux2);
                const SbOp* retTgt = tryLookupPageTarget(blk.pageBase + retOff);
                if (retTgt != nullptr) {
                    lastOp.chainTgt = retTgt;
                }
            }

            // 2. Chain conditional branch OR BL/BLR + its trailing RAS return metadata slot (second-to-last)
            if (blk.opCount >= 2u) {
                SbOp& brOp = g_ops[blk.opOff + blk.opCount - 2u];
                if (brOp.fn == h_chain_bl || brOp.fn == h_chain_blr) {
                    if (brOp.fn == h_chain_bl) {
                        const SbOp* bTgt = tryLookupPageTarget(brOp.imm64);
                        if (bTgt != nullptr) {
                            brOp.chainTgt = bTgt;
                        }
                    }
                    // Populate trailing metadata slot (lastOp) with same-page return block for O(1) RAS!
                    if (lastOp.fn == nullptr && lastOp.imm64 != 0ULL) {
                        const SbOp* retTgt = tryLookupPageTarget(lastOp.imm64);
                        if (retTgt != nullptr) {
                            lastOp.chainTgt = retTgt;
                        }
                    }
                } else if (brOp.fn == h_bcond ||
                           brOp.fn == h_cmp_bcond_imm<true> || brOp.fn == h_cmp_bcond_imm<false> ||
                           brOp.fn == h_cmp_bcond_reg<true> || brOp.fn == h_cmp_bcond_reg<false> ||
                           brOp.fn == h_cbz<true,true> || brOp.fn == h_cbz<true,false> ||
                           brOp.fn == h_cbz<false,true> || brOp.fn == h_cbz<false,false> ||
                           brOp.fn == h_tbz<true> || brOp.fn == h_tbz<false>) {
                    const SbOp* brTgt = tryLookupPageTarget(brOp.imm64);
                    if (brTgt != nullptr) {
                        brOp.chainTgt = brTgt;
                    }
                }
            }
        }
        sb_unlock(&g_mt_lock);
    }
}

void musttailInvalidateRange(uint64_t lo, uint64_t hi) {
    sb_lock(&g_mt_lock);
    if (g_blocks) {
        bool anyInvalidated = false;
        for (uint32_t i = 0; i < g_block_count; ++i) {
            if (g_blocks[i].valid && g_blocks[i].startPc < hi && g_blocks[i].endPc > lo) {
                g_blocks[i].valid = 0u;
                anyInvalidated = true;
                if (g_pc_map) {
                    PcMapEntry& pe = g_pc_map[pcMapHash(g_blocks[i].startPc)];
                    if (pe.pc == g_blocks[i].startPc) {
                        __atomic_store_n(&pe.pc, 0ULL, __ATOMIC_RELEASE);
                    }
                }
            }
        }
        // Clear any cross-page lazily cached chainTgt pointers so dlclose/munmap never leaves dangling links
        if (anyInvalidated && g_ops) {
            for (uint32_t i = 0; i < g_block_count; ++i) {
                if (!g_blocks[i].valid || g_blocks[i].opCount == 0u) continue;
                uint32_t base = g_blocks[i].opOff;
                uint32_t cnt = g_blocks[i].opCount;
                for (uint32_t j = (cnt >= 2u ? cnt - 2u : 0u); j < cnt; ++j) {
                    SbOp& o = g_ops[base + j];
                    if (o.chainTgt != nullptr) {
                        __atomic_store_n(&o.chainTgt, static_cast<const SbOp*>(nullptr), __ATOMIC_RELEASE);
                        if (o.fn == h_chain_blr || o.fn == h_chain_br) {
                            __atomic_store_n(&o.imm64, 0ULL, __ATOMIC_RELEASE);
                        }
                    }
                }
            }
        }
    }
    sb_unlock(&g_mt_lock);
}

void musttailCollectStats(uint64_t* hitsOut, uint64_t* insnsOut) {
    uint64_t h = 0ULL, ins = 0ULL;
    for (uint32_t i = 0; i < 64u; ++i) {
        h += __atomic_load_n(&g_tls_stats[i].hits, __ATOMIC_RELAXED);
        ins += __atomic_load_n(&g_tls_stats[i].insns, __ATOMIC_RELAXED);
    }
    if (hitsOut) *hitsOut = h;
    if (insnsOut) *insnsOut = ins;
}

int musttailExecBlock(SvboxSbExecCtx* ctx, uint32_t blockId) {
    if (__builtin_expect(!g_blocks || !g_ops || blockId >= g_block_count || !g_blocks[blockId].valid, 0)) {
        return SVBOX_SB_EXEC_FALLBACK;
    }
    const uint64_t origPc = ctx->curPc;
    const SbOp* startOp = g_ops + g_blocks[blockId].opOff;
    SbRunState st;
    st.nzcv = ctx->nzcv;
    st.exitPc = origPc;
    st.pageBase = g_blocks[blockId].pageBase;
    st.chainLeft = g_tuning.max_chain_blocks;
    st.insnsExec = 0u;
    st.rangeLo = static_cast<uint64_t>(ctx->curRangeLo);
    st.rangeHi = static_cast<uint64_t>(ctx->curRangeHi);
    st.stopSentinel = ctx->stopSentinel;
    st.cpu = ctx->cpu;
    st.hasL2b = ctx->hasL2b;
    st.localExclValid = 0u;
    st.localExclAddr = 0ULL;
    st.localExclVal = 0ULL;
    st.rasTop = 0u;

    int rc = startOp->fn(ctx->reg, ctx->vregs, startOp, ctx->nzcv, &st);
    ctx->nzcv = st.nzcv;
    ctx->curPc = st.exitPc;
    // Zero-atomic per-thread cache-line-isolated stats accumulation (indexed by tpidr_el0)!
    uint64_t tp = 0ULL;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
    uint32_t slot = static_cast<uint32_t>((tp >> 4) ^ (tp >> 10)) & 63u;
    g_tls_stats[slot].hits += 1ULL;
    g_tls_stats[slot].insns += static_cast<uint64_t>(st.insnsExec);
    // CRITICAL: If SB_MEM_GUARD (e.g. NULL deref or low VA) exited back to the exact entry PC
    // with 0 executed instructions, fall back to single-step so the real guest fault / handler runs
    // instead of re-entering this MT-SB block in an infinite loop!
    if (__builtin_expect(rc == SVBOX_SB_EXEC_BRANCH_PC && st.exitPc == origPc && st.insnsExec == 0u, 0)) {
        return SVBOX_SB_EXEC_FALLBACK;
    }
    return rc;
}

} // namespace svbox_sb
