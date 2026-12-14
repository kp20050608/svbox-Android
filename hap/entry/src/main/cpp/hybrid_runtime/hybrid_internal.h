/* SPDX-License-Identifier: MIT */
/* Shared freestanding declarations for libsvbox_hybrid_bridge.so (hybrid_runtime/).
 * Strictly zero-libc, -ffreestanding, -fPIE, -ffixed-x18. */
#pragma once

#include <asm/unistd.h>
#include <elf.h>
#include <stddef.h>
#include <stdint.h>

#include "hybrid_exec.h"
#include "hybrid_rpc_proto.h"
#include "superblock_abi.h"
#include "arm64_jit_core/arm64_fp_simd.h"

extern "C" void svbox_bridge_call_native_fast(
    uint64_t target_pc, uint64_t* regs34, uint8_t (*vregs)[16]);
extern "C" void svbox_bridge_call_native_fast_spill2(
    uint64_t target_pc, uint64_t* regs34, uint8_t (*vregs)[16]);

namespace svbox_hr {

constexpr uint32_t kFlagN = 1u << 31;
constexpr uint32_t kFlagZ = 1u << 30;
constexpr uint32_t kFlagC = 1u << 29;
constexpr uint32_t kFlagV = 1u << 28;
// Canonical 38-bit user-space sentinel (bits [63:39] == 0 for ARMv8.3 PAC/FPAC safety).
constexpr uint64_t kBsearchRetSentinel = 0x0000003F50000010ULL;

extern const svbox_hybrid_host_api* g_api;

struct __attribute__((packed)) UnalignedU16 { uint16_t v; };
struct __attribute__((packed)) UnalignedU32 { uint32_t v; };
struct __attribute__((packed)) UnalignedU64 { uint64_t v; };
using FastU16 = UnalignedU16;
using FastU32 = UnalignedU32;
using FastU64 = UnalignedU64;

constexpr uint64_t kHrSyncSigMask =
    (1ULL << 3) | (1ULL << 4) | (1ULL << 5) |
    (1ULL << 6) | (1ULL << 7) | (1ULL << 8) |
    (1ULL << 10) | (1ULL << 18) | (1ULL << 30);
constexpr uint64_t kHrAsyncBlockMask = ~kHrSyncSigMask;

struct HrLock {
    int state;            // 0 = unlocked, 1 = locked, 2 = locked with waiters
    uint8_t need_restore; // 1 if caller's sigmask must be restored on unlock
    uint64_t saved_mask;  // caller's previous sigmask (owned while locked)
};

inline void lock_acquire(HrLock* lk) {
    // Block async signals (e.g. Boehm GC SIGPWR/SIGXCPU, ART signals) before taking
    // any runtime lock so a thread can never be suspended or re-enter a signal handler
    // while holding a lock.
    uint64_t blockMask = kHrAsyncBlockMask;
    uint64_t oldMask = 0;
    uint8_t restore = 0;
    if (g_api && g_api->raw_syscall) {
        if (g_api->raw_syscall(__NR_rt_sigprocmask, 0 /* SIG_BLOCK */,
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
                if (g_api && g_api->raw_syscall) {
                    g_api->raw_syscall(__NR_futex, reinterpret_cast<long>(&lk->state),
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

inline void lock_release(HrLock* lk) {
    uint64_t oldMask = lk->saved_mask;
    uint8_t restore = lk->need_restore;
    int prev = __atomic_exchange_n(&lk->state, 0, __ATOMIC_RELEASE);
    if (prev == 2 && g_api && g_api->raw_syscall) {
        g_api->raw_syscall(__NR_futex, reinterpret_cast<long>(&lk->state),
                           129 /* FUTEX_WAKE_PRIVATE */, 1, 0, 0, 0);
    }
    if (restore && g_api && g_api->raw_syscall) {
        g_api->raw_syscall(__NR_rt_sigprocmask, 2 /* SIG_SETMASK */,
                           reinterpret_cast<long>(&oldMask), 0, 8, 0, 0);
    }
}

inline void b_memcpy(void* dst, const void* src, size_t n) {
    auto* d = static_cast<uint8_t*>(dst);
    auto* s = static_cast<const uint8_t*>(src);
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

inline void b_memset(void* dst, int v, size_t n) {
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

inline size_t b_strlen(const char* s) {
    size_t n = 0;
    while (s && s[n]) ++n;
    return n;
}

inline bool b_streq(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (*a++ != *b++) return false;
    }
    return *a == '\0' && *b == '\0';
}

inline uint32_t bits(uint32_t v, int hi, int lo) {
    return (v >> lo) & ((1u << (hi - lo + 1)) - 1u);
}

inline int64_t sext(uint64_t v, int width) {
    uint64_t sb = 1ULL << (width - 1);
    uint64_t m = (width == 64) ? ~0ULL : ((1ULL << width) - 1ULL);
    v &= m;
    return static_cast<int64_t>((v ^ sb) - sb);
}

inline uint64_t ror_u(uint64_t v, unsigned s, unsigned w) {
    if (w == 64u) {
        s &= 63u;
        return s ? ((v >> s) | (v << (64u - s))) : v;
    }
    uint64_t mask = (1ULL << w) - 1ULL;
    v &= mask;
    s &= (w - 1u);
    return s ? (((v >> s) | (v << (w - s))) & mask) : v;
}

inline bool evalCond(uint32_t cond, uint32_t nzcv) {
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

inline uint64_t applyShift(uint64_t v, uint32_t stype, uint32_t samt, bool is64) {
    if (!is64) v = static_cast<uint32_t>(v);
    if (samt == 0) return v;
    if (is64) {
        switch (stype) {
            case 0: return v << (samt & 63u);
            case 1: return v >> (samt & 63u);
            case 2: return static_cast<uint64_t>(static_cast<int64_t>(v) >> (samt & 63u));
            default: return ror_u(v, samt, 64);
        }
    } else {
        uint32_t v32 = static_cast<uint32_t>(v);
        switch (stype) {
            case 0: return static_cast<uint32_t>(v32 << (samt & 31u));
            case 1: return static_cast<uint32_t>(v32 >> (samt & 31u));
            case 2: return static_cast<uint32_t>(static_cast<int32_t>(v32) >> (samt & 31u));
            default: return ror_u(v32, samt, 32);
        }
    }
}

inline uint64_t applyExtend(uint64_t v, uint32_t extType, uint32_t shift) {
    uint64_t e = v;
    switch (extType & 7u) {
        case 0: e = static_cast<uint8_t>(v); break;
        case 1: e = static_cast<uint16_t>(v); break;
        case 2: e = static_cast<uint32_t>(v); break;
        case 3: e = v; break;
        case 4: e = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(v))); break;
        case 5: e = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(v))); break;
        case 6: e = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(v))); break;
        case 7: e = v; break;
    }
    return e << (shift & 7u);
}

inline uint64_t decodeBitmask(uint32_t N, uint32_t imms, uint32_t immr, bool is64) {
    uint32_t combined = (N << 6) | (~imms & 0x3Fu);
    int len = 0;
    for (int i = 6; i >= 0; --i) {
        if (combined & (1u << i)) { len = i; break; }
    }
    if (len < 1) return 0;
    uint32_t esize = 1u << len;
    uint32_t levels = esize - 1u;
    uint32_t s = imms & levels;
    uint32_t r = immr & levels;
    uint64_t welem = (s + 1u == 64u) ? ~0ULL : ((1ULL << (s + 1u)) - 1ULL);
    uint64_t wrot = ror_u(welem, r, esize);
    uint64_t res = 0;
    uint32_t total = is64 ? 64u : 32u;
    for (uint32_t off = 0; off < total; off += esize) {
        res |= (wrot << off);
    }
    return is64 ? res : static_cast<uint32_t>(res);
}

inline uint64_t hwAdds64(uint64_t a, uint64_t b, uint32_t& nzcv) {
    uint64_t res, f;
    __asm__("adds %0, %2, %3\n mrs %1, nzcv\n" : "=&r"(res), "=r"(f) : "r"(a), "r"(b) : "cc");
    nzcv = static_cast<uint32_t>(f);
    return res;
}

inline uint64_t hwSubs64(uint64_t a, uint64_t b, uint32_t& nzcv) {
    uint64_t res, f;
    __asm__("subs %0, %2, %3\n mrs %1, nzcv\n" : "=&r"(res), "=r"(f) : "r"(a), "r"(b) : "cc");
    nzcv = static_cast<uint32_t>(f);
    return res;
}

inline uint64_t hwAdds32(uint64_t a, uint64_t b, uint32_t& nzcv) {
    uint32_t res;
    uint64_t f;
    __asm__("adds %w0, %w2, %w3\n mrs %1, nzcv\n"
            : "=&r"(res), "=r"(f)
            : "r"(static_cast<uint32_t>(a)), "r"(static_cast<uint32_t>(b)) : "cc");
    nzcv = static_cast<uint32_t>(f);
    return res;
}

inline uint64_t hwSubs32(uint64_t a, uint64_t b, uint32_t& nzcv) {
    uint32_t res;
    uint64_t f;
    __asm__("subs %w0, %w2, %w3\n mrs %1, nzcv\n"
            : "=&r"(res), "=r"(f)
            : "r"(static_cast<uint32_t>(a)), "r"(static_cast<uint32_t>(b)) : "cc");
    nzcv = static_cast<uint32_t>(f);
    return res;
}

inline bool inUnsignedRanges(uint64_t pc, hybrid_exec_range* out = nullptr) {
    return g_api && g_api->find_range && g_api->find_range(static_cast<uintptr_t>(pc), out) != 0;
}

struct AsyncSigGuard {
    uint64_t origMask;
    bool unblocked;

    static constexpr uint64_t kSyncMask =
        (1ULL << 3) | (1ULL << 4) | (1ULL << 5) |
        (1ULL << 6) | (1ULL << 7) | (1ULL << 10) | (1ULL << 30);

    inline void ensureUnblocked() {
        if (!unblocked && g_api && g_api->raw_syscall) {
            g_api->raw_syscall(__NR_rt_sigprocmask, 2 /* SIG_SETMASK */,
                               reinterpret_cast<long>(&origMask), 0, 8, 0, 0);
            unblocked = true;
        }
    }

    inline void reblockAndSave(uint8_t* uc) {
        if (unblocked && g_api && g_api->raw_syscall) {
            uint64_t curMask = origMask;
            uint64_t blockMask = ~kSyncMask;
            g_api->raw_syscall(__NR_rt_sigprocmask, 2 /* SIG_SETMASK */,
                               reinterpret_cast<long>(&blockMask),
                               reinterpret_cast<long>(&curMask), 8, 0, 0);
            curMask &= ~((1ULL << 10) | (1ULL << 30));
            b_memcpy(uc + 40, &curMask, 8);
            unblocked = false;
        }
    }
};

// ============================================================================
// Native Fast-Path Classification (P0-1 + Phase 1 Relocation Table)
// ============================================================================
enum NativeFastKind : uint8_t {
    kNfNone = 0,
    kNfCallNoSpill = 1,
    kNfCallSpill2 = 2,
    kNfMemcpy = 3,
    kNfMemmove = 4,
    kNfMemset = 5,
    kNfMemcmp = 6,
    kNfMemchr = 7,
    kNfMemrchr = 8,
    kNfStrlen = 9,
    kNfStrnlen = 10,
    kNfStrcmp = 11,
    kNfStrncmp = 12,
    kNfStrchr = 13,
    kNfStrrchr = 14,
    kNfStrcpy = 15,
    kNfStrncpy = 16,
    kNfBsearch = 17,
    kNfSpecial = 18,    // RegisterNatives, pthread_create, pthread_once, pthread_key_create, atexit
    kNfCallLibart = 19, // libart.so JNI calls (fast-call on re-entrant BridgeStack + RegisterNatives detection)
    kNfCallReentrant = 20, // Signed system libs that may invoke unsigned callbacks or trigger SIGSEGV (BridgeStack-only!)
    kNfMustExitBr = 21, // Non-local stack jumps / process clones (setjmp/longjmp/fork/unwind): MUST exit via BR with authentic guest LR!
    // 4 GiB Shared-Arena Allocator fast-paths (zero Scudo 0x10_... out-of-arena escape!)
    kNfArenaMalloc = 22,
    kNfArenaFree = 23,
    kNfArenaCalloc = 24,
    kNfArenaRealloc = 25,
    kNfArenaPosixMemalign = 26,
    kNfArenaMemalign = 27,      // aligned_alloc / memalign
    kNfArenaUsableSize = 28,
    kNfArenaCppNew = 29,        // libc++_shared.so operator new (_Znwm / _Znam)
};

uint8_t lookupNativeFast(uintptr_t targetPc);
void ensureLibcFastResolved();
void refreshLibcFastTable();
uintptr_t getLibcSyscallAddr();
void execInBridgeLibc(uint8_t kind, uint64_t* reg);
bool isUnsignedPureLeaf(uint64_t fnPc, const hybrid_exec_range& rng);
bool isAddrInLibart(uintptr_t addr);

// 4 GiB Shared-Arena Allocator (arena_alloc.cpp)
void arenaRegisterLibcFn(const char* name, uintptr_t addr);
uintptr_t arenaGetLibcFreeAddr();
uintptr_t arenaGetLibcReallocAddr();
uintptr_t arenaGetLibcUsableSizeAddr();
bool arenaOwnsPtr(const void* p);
bool arenaExecLibcAlloc(uint8_t kind, uint64_t* reg);
void arenaGetStats(uint64_t* allocsOut, uint64_t* freesOut, uint64_t* mappedBytesOut);
void hybridLinkerPatchLibCppAllocGot(uintptr_t base);
extern "C" void svbox_hr_free_hook(void* p);
extern "C" void* svbox_hr_realloc_hook(void* p, size_t newSz);
extern "C" size_t svbox_hr_malloc_usable_size_hook(const void* p);

static inline bool hrStrContains(const char* haystack, const char* needle) {
    if (!haystack || !needle || !needle[0]) return false;
    for (size_t i = 0; haystack[i]; ++i) {
        size_t j = 0;
        while (needle[j] && haystack[i + j] == needle[j]) ++j;
        if (!needle[j]) return true;
    }
    return false;
}

// ART compiled managed code (.odex/.oat/JIT) invoking libart.so art_quick_* entrypoints
// requires authentic guest LR (inside the OAT/JIT code) on the hardware stack for ART
// StackVisitor / StackMap lookups and GC/deopt stack walks.
static inline bool isArtManagedCallerForLr(const char* lrPath, uintptr_t targetPc) {
    if (lrPath && lrPath[0]) {
        if (hrStrContains(lrPath, ".odex") ||
            hrStrContains(lrPath, ".oat") ||
            hrStrContains(lrPath, "/oat/") ||
            hrStrContains(lrPath, "dalvik-cache") ||
            hrStrContains(lrPath, "jit-code-cache") ||
            hrStrContains(lrPath, "dalvik-jit")) {
            return true;
        }
        if (isAddrInLibart(targetPc) &&
            (lrPath[0] == '[' ||
             hrStrContains(lrPath, "memfd:") ||
             hrStrContains(lrPath, ".dex") ||
             hrStrContains(lrPath, ".vdex"))) {
            return true;
        }
        return false;
    }
    return isAddrInLibart(targetPc);
}

// ============================================================================
// Pre-Decoded 16-Byte IR & Page Cache (P0-2 + Phase 2/3 Superblocks)
// ============================================================================
enum IrOp : uint8_t {
    IR_FALLBACK = 0,
    IR_PAGE_END,
    IR_NOP,
    // Control flow
    IR_B,
    IR_BL,
    IR_BCOND,
    IR_CBZ64,
    IR_CBNZ64,
    IR_CBZ32,
    IR_CBNZ32,
    IR_TBZ,
    IR_TBNZ,
    IR_BR,
    IR_BLR,
    IR_RET,
    // Immediates / Moves
    IR_MOV_IMM64,
    IR_MOV_IMM64_SKIP2, // Fused ADRP + ADD
    IR_MOVK64,
    IR_MOVK32,
    IR_MOV_REG64,
    IR_MOV_REG32,
    // ALU Immediate
    IR_ADD_IMM64,
    IR_SUB_IMM64,
    IR_ADDS_IMM64,
    IR_SUBS_IMM64,
    IR_ADD_IMM32,
    IR_SUB_IMM32,
    IR_ADDS_IMM32,
    IR_SUBS_IMM32,
    IR_AND_IMM64,
    IR_ORR_IMM64,
    IR_EOR_IMM64,
    IR_ANDS_IMM64,
    IR_AND_IMM32,
    IR_ORR_IMM32,
    IR_EOR_IMM32,
    IR_ANDS_IMM32,
    // ALU Register
    IR_ADD_REG64,
    IR_SUB_REG64,
    IR_ADDS_REG64,
    IR_SUBS_REG64,
    IR_ADD_SHREG64,
    IR_SUB_SHREG64,
    IR_ADDS_SHREG64,
    IR_SUBS_SHREG64,
    IR_ADD_REG32,
    IR_SUB_REG32,
    IR_ADDS_REG32,
    IR_SUBS_REG32,
    IR_ADD_EXT64,
    IR_SUB_EXT64,
    IR_ADDS_EXT64,
    IR_SUBS_EXT64,
    IR_AND_REG64,
    IR_ORR_REG64,
    IR_EOR_REG64,
    IR_ANDS_REG64,
    IR_BIC_REG64,
    IR_MVN_REG64,
    IR_AND_REG32,
    IR_ORR_REG32,
    IR_EOR_REG32,
    IR_ANDS_REG32,
    // Shifts & Bitfields
    IR_LSL_IMM64,
    IR_LSR_IMM64,
    IR_ASR_IMM64,
    IR_UBFX64,
    IR_SBFX64,
    IR_LSL_IMM32,
    IR_LSR_IMM32,
    IR_ASR_IMM32,
    IR_UBFX32,
    IR_SBFX32,
    IR_LSLV64,
    IR_LSRV64,
    IR_ASRV64,
    IR_LSLV32,
    IR_LSRV32,
    IR_ASRV32,
    // Conditional select & Multiply/Divide
    IR_CSEL64,
    IR_CSINC64,
    IR_CSINV64,
    IR_CSNEG64,
    IR_CSEL32,
    IR_CSINC32,
    IR_MADD64,
    IR_MSUB64,
    IR_MADD32,
    IR_MSUB32,
    IR_UDIV64,
    IR_SDIV64,
    IR_UDIV32,
    IR_SDIV32,
    // Loads & Stores (Immediate / Pre / Post)
    IR_LDR64_IMM,
    IR_STR64_IMM,
    IR_LDR32_IMM,
    IR_STR32_IMM,
    IR_LDRSW_IMM,
    IR_LDR16_IMM,
    IR_STR16_IMM,
    IR_LDRSH64_IMM,
    IR_LDRSH32_IMM,
    IR_LDR8_IMM,
    IR_STR8_IMM,
    IR_LDRSB64_IMM,
    IR_LDRSB32_IMM,
    IR_LDR64_PRE,
    IR_LDR64_POST,
    IR_STR64_PRE,
    IR_STR64_POST,
    IR_LDR32_PRE,
    IR_LDR32_POST,
    IR_STR32_PRE,
    IR_STR32_POST,
    // Loads & Stores (Register offset)
    IR_LDR64_REG,
    IR_STR64_REG,
    IR_LDR32_REG,
    IR_STR32_REG,
    IR_LDR16_REG,
    IR_STR16_REG,
    IR_LDR8_REG,
    IR_STR8_REG,
    // Load/Store Pair
    IR_LDP64,
    IR_STP64,
    IR_LDP64_PRE,
    IR_LDP64_POST,
    IR_STP64_PRE,
    IR_STP64_POST,
    IR_LDP32,
    IR_STP32,
    IR_LDP32_PRE,
    IR_LDP32_POST,
    IR_STP32_PRE,
    IR_STP32_POST,
    // Literal & FP/SIMD Load/Store
    IR_LDR64_LIT,
    IR_LDR32_LIT,
    IR_LDRSW_LIT,
    IR_LDRQ_IMM,
    IR_STRQ_IMM,
    IR_LDRD_IMM,
    IR_STRD_IMM,
    IR_LDRS_IMM,
    IR_STRS_IMM,
    IR_LDPQ_IMM,
    IR_STPQ_IMM,
    IR_LDPD_IMM,
    IR_STPD_IMM,
    // Phase 2: Native Hardware FP/SIMD Fast Ops (zero C++ fallback!)
    IR_FADD_S,
    IR_FSUB_S,
    IR_FMUL_S,
    IR_FDIV_S,
    IR_FMADD_S,
    IR_FADD_D,
    IR_FSUB_D,
    IR_FMUL_D,
    IR_FDIV_D,
    IR_FMADD_D,
    IR_FCMP_S,
    IR_FCMP_D,
    IR_FMOV_S,
    IR_FMOV_D,
    IR_FADD_4S,
    IR_FSUB_4S,
    IR_FMUL_4S,
    IR_FMLA_4S,
    IR_ORR_16B,
    // Phase 2 Layer A: Parameterized Micro-Trace Pre-Signed Superblocks
    IR_SB_CMP_IMM64_BCOND,  // CMP Xn, #imm12 + B.cc (0 mrs nzcv!)
    IR_SB_CMP_IMM32_BCOND,  // CMP Wn, #imm12 + B.cc (0 mrs nzcv!)
    IR_SB_CMP_REG64_BCOND,  // CMP Xn, Xm + B.cc (0 mrs nzcv!)
    IR_SB_CMP_REG32_BCOND,  // CMP Wn, Wm + B.cc (0 mrs nzcv!)
    IR_SB_SUBS_IMM64_BCOND, // SUBS Xd, Xn, #imm8 + B.cc (countdown loop!)
    IR_SB_SUBS_IMM32_BCOND, // SUBS Wd, Wn, #imm8 + B.cc
    IR_SB_ADRP_LDR64,       // ADRP Xd, pg + LDR Xt, [Xd, #off]
    IR_SB_ADRP_LDR32,       // ADRP Xd, pg + LDR Wt, [Xd, #off]
    IR_SB_LDR64_CBZ,        // LDR Xt, [Xn, #off8*8] + CBZ Xt, target
    IR_SB_LDR64_CBNZ,       // LDR Xt, [Xn, #off8*8] + CBNZ Xt, target
    IR_SB_LDR32_CBZ,        // LDR Wt, [Xn, #off8*4] + CBZ Wt, target
    IR_SB_LDR32_CBNZ,       // LDR Wt, [Xn, #off8*4] + CBNZ Wt, target
    IR_SB_LDR64_LDR64,      // LDR Xt1, [Xn, #o1*8] + LDR Xt2, [Xt1, #o2*8]
    IR_SB_STR64_STR64,      // STR Xa, [Xn, #o1*8] + STR Xb, [Xn, #o2*8]
    IR_SB_STP64_STP64,      // STP Xa,Xb,[Xn,#o1] + STP Xc,Xd,[Xn,#o2]
    IR_SB_PROLOGUE_FP_LR,   // SUB sp, sp, #sz + STP x29, x30, [sp, #o] + ADD x29, sp, #o
    IR_SB_EPILOGUE_RET,     // LDP x29, x30, [sp, #o] + ADD sp, sp, #sz + RET
    IR_SB_MOV_BL,           // MOV Xd, Xm + BL target
    IR_SB_MOV2_BL,          // MOV Xd1, Xm1 + MOV Xd2, Xm2 + BL target
    // Phase 3 Layer B: Whole-Loop & Runtime Template Pre-Signed Kernels
    IR_LB_LOOP_XOR8,        // Tight byte XOR/ADD/SUB decrypt loop (0 BR inside loop!)
    IR_LB_LOOP_XOR32,       // Tight 32-bit XOR/ADD/SUB decrypt loop
    IR_LB_LOOP_XOR64,       // Tight 64-bit XOR/ADD/SUB decrypt loop
    IR_LB_LOOP_MEMSET8,     // Tight byte fill loop
    IR_LB_LOOP_MEMCPY8,     // Tight byte copy loop
    IR_LB_LOOP_SUM32,       // Tight 32-bit/64-bit array sum loop
    IR_LB_LOOP_FDOT_S,      // Tight FP32 dot product loop (FMA!)
    IR_LB_LOOP_XOR128,      // Auto-vectorized 32B/iter NEON LDPQ+EOR.16Bx2+STPQ loop
    // Phase 2/3 Extra High-Frequency Shifted Bitwise & NEON 16B Ops
    IR_AND_SHREG64,
    IR_ORR_SHREG64,
    IR_EOR_SHREG64,
    IR_ANDS_SHREG64,
    IR_AND_SHREG32,
    IR_ORR_SHREG32,
    IR_EOR_SHREG32,
    IR_EOR_16B,
    IR_AND_16B,
    IR_ADD_16B,
    IR_SUB_16B,
    // Independent superblock_pack (libsvbox_superblocks.so) escape slot
    IR_EXT_SUPERBLOCK,
    // Direct-threaded ARMv8 Crypto (SHA-256 / AES) & NEON 4S/REV32 fast ops (zero C++ fallback!)
    IR_ADD_4S,
    IR_REV32_16B,
    IR_SHA256H,
    IR_SHA256H2,
    IR_SHA256SU0,
    IR_SHA256SU1,
    IR_AESE,
    IR_AESD,
    IR_AESMC,
    IR_AESIMC,
    // Scheme B-Inner: static-primitive Android 14 ART JNI stub fast-path for speed-compiled .odex callers
    IR_ART_FAST_JNI,
    IR_OP_COUNT
};

struct alignas(16) IrInsn {
    uint16_t asmOp;     // [0..1] Opcode index (0..IR_OP_COUNT-1) into 64B-stride asm_dispatch_table
    uint8_t  rd;        // [2] 0..30 = X0..X30, 31 = SP, 32 = read-only 0 (XZR), 33 = write-only sink
    uint8_t  rn;        // [3]
    uint8_t  rm;        // [4] or rt2 / cond / shift_type
    uint8_t  aux;       // [5] shift_amt / bit / extend opt / sub-mode
    uint8_t  aux2;      // [6] Phase 2/3 superblock extra operand
    uint8_t  aux3;      // [7] Phase 2/3 superblock extra operand
    int64_t  imm;       // [8..15] Full 64-bit pre-decoded immediate / bitmask / target PC
};
static_assert(sizeof(IrInsn) == 16, "IrInsn must be 16 bytes");
static_assert(IR_OP_COUNT <= 256, "IR_OP_COUNT must fit within 256-entry 16 KiB dispatch table");

struct IrPage {
    uint64_t pageVa;
    uint32_t epoch;
    uint32_t _pad;
    IrPage*  overflowNext;
    IrInsn insns[1025]; // 1024 instructions + 1 IR_PAGE_END sentinel
};

enum IrExitStatus : int {
    kIrExitToNative = 0,
    kIrStopSentinel = 1,
    kIrUnsupInsn    = 2,
};

struct IrFaultCursor {
    volatile uint64_t pageBase;
    const IrInsn* volatile pageIr;
    const IrInsn* volatile curIns;
};

struct alignas(16) AsmExecCtx {
    uint64_t* reg;           // +0:   reg[34]
    uint64_t  curPc;         // +8:   current / target PC
    uint64_t  nzcv;          // +16:  Guest NZCV (bits 31:28)
    void*     cpu;           // +24:  arm64_jit::Arm64CpuState*
    uint8_t*  vregs;         // +32:  &cpu->v[0][0]
    IrFaultCursor* faultCur; // +40:  exact fault cursor
    uint64_t  pageBase;      // +48:  current 4 KiB page VA
    const IrInsn* pageIr;    // +56:  current page's IrInsn*
    uintptr_t curRangeLo;    // +64
    uintptr_t curRangeHi;    // +72
    uint64_t  stopSentinel;  // +80
    void*     sigGuard;      // +88:  AsyncSigGuard*
    uint32_t  onBridgeStack; // +96
    uint32_t  hasL2b;        // +100
    uint32_t  branchTicks;   // +104
    int32_t   exitCode;      // +108
    uint64_t  sigCtxAddr;    // +112 (ucontext_t* address on sigaltstack; 0 on BridgeStack)
    uint64_t  layerAStartIns;// +120: start IrInsn* of current Layer A sequential run (0 = outside)
    uint64_t  layerAInsns;   // +128: exact Layer A instructions executed in this svbox_asm_exec_run
};
static_assert(offsetof(AsmExecCtx, reg) == 0, "reg off");
static_assert(offsetof(AsmExecCtx, curPc) == 8, "curPc off");
static_assert(offsetof(AsmExecCtx, nzcv) == 16, "nzcv off");
static_assert(offsetof(AsmExecCtx, vregs) == 32, "vregs off");
static_assert(offsetof(AsmExecCtx, faultCur) == 40, "faultCur off");
static_assert(offsetof(AsmExecCtx, pageBase) == 48, "pageBase off");
static_assert(offsetof(AsmExecCtx, pageIr) == 56, "pageIr off");
static_assert(offsetof(AsmExecCtx, branchTicks) == 104, "branchTicks off");
static_assert(offsetof(AsmExecCtx, exitCode) == 108, "exitCode off");
static_assert(offsetof(AsmExecCtx, layerAStartIns) == 120, "layerAStartIns off");
static_assert(offsetof(AsmExecCtx, layerAInsns) == 128, "layerAInsns off");

extern "C" int svbox_asm_exec_run(AsmExecCtx* ctx);
extern "C" int svbox_hr_asm_retarget(AsmExecCtx* ctx);
extern "C" int svbox_hr_asm_fallback(AsmExecCtx* ctx);
extern "C" void svbox_hr_asm_unblock_sigs(AsmExecCtx* ctx);
extern "C" int svbox_hr_asm_art_fast_jni(uint64_t stubPc, uint64_t* reg);
bool isStaticPrimitiveArtJniStub(uint64_t entryPc, uintptr_t rangeLo, uintptr_t rangeHi);
extern "C" int svbox_hr_ext_superblock_dispatch(AsmExecCtx* ctx, const IrInsn* ins);
int svboxHrFastNativeCall(uint64_t targetPc, uint64_t* reg, uint8_t* vregs);
uint8_t svboxHrResolveFastNative(uint64_t targetPc);
int svboxHrIsLiveAotKernel(uint64_t targetPc);
int svboxHrPromoteHotFunc(uint64_t targetPc);
int arenaFastMallocReg(uint64_t* reg);
int arenaFastFreeReg(uint64_t* reg);

// Independent superblock_pack loader & ABI bridge (superblock_loader.cpp)
bool superblockPackEnsureLoaded();
void superblockPackOptimizePage(IrInsn* insns, uint32_t count,
                                uint64_t pageVa, uint64_t rangeLo, uint64_t rangeHi);
void superblockPackInvalidateRange(uintptr_t lo, uintptr_t hi);
bool superblockPackShouldSkipRegNat(const char* soPath);
bool superblockPackGetStats(SvboxSbStatsV1* out);

// Lightweight live Hotspot Profiler (bridge_entry.cpp)
void profRecordEntry(bool fromTramp);
void profRecordFallback(uint32_t rawInsn, uint64_t pc);
void profRecordNativeExit(uint64_t targetSignedPc, uint64_t expectedReturnUnsignedPc);
void profRecordSegvSource(uint64_t faultPc, uint64_t faultLr);
void profMaybeReport();

extern uint32_t g_l2b_sym_count;

void invalidateIrPages(uintptr_t lo, uintptr_t hi);
IrPage* getOrDecodeIrPage(uint64_t pc, uint64_t rangeHi);

// Bridge entry helpers callable from ir_exec_c.cpp / asm_exec_core.S
void ensureRangeScanned(const hybrid_exec_range* r);
uint32_t lookupL2bSym(uint64_t pc);
bool dispatchL2bFromCpu(uint32_t symId, arm64_jit::Arm64CpuState& cpu);
void decodeOneToIr(uint32_t raw, uint64_t pc, IrInsn& out);
void maybeMountAotForRange(const hybrid_exec_range* range);
bool hasMountedAotInRange(uintptr_t lo, uintptr_t hi);
bool isFortReady();
int dispatchMountedAotInner(uint64_t* reg, uint64_t& curPc, uint64_t& nzcv,
                            arm64_jit::Arm64CpuState& cpu, AsyncSigGuard& sigGuard);
bool stepArm64Insn(arm64_jit::Arm64CpuState& r, AsyncSigGuard& sigGuard);

// Direct-threaded C++ IR executor (reference & fallback)
int runDirectThreadedIr(
    uint64_t* reg,
    uint64_t& curPc,
    uint32_t& nzcv,
    arm64_jit::Arm64CpuState& cpu,
    uintptr_t& curRangeLo,
    uintptr_t& curRangeHi,
    bool& curHasL2b,
    AsyncSigGuard& sigGuard,
    IrFaultCursor* faultCur,
    uint64_t stopSentinel,
    bool onBridgeStack = false);

} // namespace svbox_hr
