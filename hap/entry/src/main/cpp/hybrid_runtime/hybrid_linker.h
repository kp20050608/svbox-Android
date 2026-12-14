/* SPDX-License-Identifier: MIT */
/* Phase 1: Tiered Hybrid Linker + 32K Pre-Signed Static Trampoline Pool + .eh_frame Index. */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "hybrid_exec.h"

namespace svbox_hr {

constexpr uint32_t kTrampPoolCount = 32768u;
constexpr uint32_t kTrampSlotBytes = 8u;
// Canonical 38-bit user-space return sentinel (inside unexecutable ELF header page 0
// of HYBRID_BRIDGE_FIXED_BASE = 0x3F50000000). Bits [63:39] MUST be 0 so ARMv8.3 PAC
// hardware instructions (PACIASP / AUTIASP / RETAA with FEAT_FPAC) sign and authenticate
// guest X30 without raising SIGILL (FPAC).
constexpr uint64_t kTrampRetSentinel = 0x0000003F50000008ULL;

constexpr uint32_t kTrampFlagContinuation = 0x80000000u;

constexpr uint32_t kTrampMetaFlagNoL3       = 1u << 0;
constexpr uint32_t kTrampMetaFlagNoL2b      = 1u << 1;
constexpr uint32_t kTrampMetaFlagHasAot     = 1u << 2;
constexpr uint32_t kTrampMetaFlagPureLeaf   = 1u << 3;
constexpr uint32_t kTrampMetaFlagPureLeafCS = 1u << 4; // PureLeaf touching only caller-saved x0..x17/XZR (no BridgeStack!)
constexpr uint32_t kTrampMetaFlagArtFastJni = 1u << 5; // Verified Android 14 static-primitive art_jni_trampoline stub

struct TrampMeta {
    uint64_t guest_pc;      // Target unsigned ARM64 function / continuation address
    void*    fast_target;   // Cached IrPage* for direct fast-entry (cleared on epoch bump)
    uint64_t cached_lo;     // Cached unsigned range [lo, hi)
    uint64_t cached_hi;
    uint32_t call_count;    // Function-level hotness counter
    uint32_t eh_size;       // Exact function byte size from PT_GNU_EH_FRAME | kTrampFlagContinuation
    uint32_t cached_epoch;  // Valid when == svbox_hr_tramp_cache_epoch (!= 0)
    uint32_t cached_flags;  // kTrampMetaFlag* bitmask
};

extern "C" uint32_t svbox_hr_tramp_cache_epoch;
#define g_tramp_cache_epoch ::svbox_hr::svbox_hr_tramp_cache_epoch
inline void bumpTrampCacheEpoch() {
    uint32_t nxt = __atomic_fetch_add(&svbox_hr_tramp_cache_epoch, 1u, __ATOMIC_RELEASE) + 1u;
    if (nxt == 0u) __atomic_fetch_add(&svbox_hr_tramp_cache_epoch, 1u, __ATOMIC_RELEASE);
}

struct ThreadBridgeStack {
    uint64_t tpidr;
    uint64_t cur_sp;
    uint64_t stack_lo;
    uint64_t stack_hi;
};
static_assert(sizeof(ThreadBridgeStack) == 32, "ThreadBridgeStack must be 32 bytes for tramp_pool.S");

struct alignas(16) TrampSavedState {
    uint64_t reg[34];       // 0..247: X0..X30, 248: guest_sp, 256: XZR(0), 264: sink(0)
    uint32_t nzcv;          // 272
    uint32_t _pad0;         // 276
    uint64_t native_lr;     // 280
    uint32_t fpsr;          // 288
    uint32_t fpcr;          // 292
    ThreadBridgeStack* tstack_slot; // 296
    uint64_t exit_br_pc;    // 304: if non-zero, continuation exit: restore full state & BR exit_br_pc!
    uint64_t reserved1;     // 312
    alignas(16) uint8_t v[32][16]; // 320..831
};
static_assert(offsetof(TrampSavedState, reg) == 0, "reg offset");
static_assert(offsetof(TrampSavedState, nzcv) == 272, "nzcv offset");
static_assert(offsetof(TrampSavedState, native_lr) == 280, "native_lr offset");
static_assert(offsetof(TrampSavedState, fpsr) == 288, "fpsr offset");
static_assert(offsetof(TrampSavedState, tstack_slot) == 296, "tstack_slot offset");
static_assert(offsetof(TrampSavedState, exit_br_pc) == 304, "exit_br_pc offset");
static_assert(offsetof(TrampSavedState, v) == 320, "v offset");

extern "C" {
extern const uint8_t svbox_tramp_pool_start[];
extern const uint8_t svbox_tramp_pool_end[];
extern ThreadBridgeStack svbox_hr_tstack_table[1024];
ThreadBridgeStack* svbox_hr_get_thread_stack(uint64_t tpidr);
void svbox_hr_tramp_dispatch(uint64_t slotOrPc, TrampSavedState* st);
void svbox_callsite_dispatch();
extern uint64_t svbox_hr_cs_min_pc;
extern uint64_t svbox_hr_cs_max_pc;
extern uint32_t svbox_hr_cs_range_count;
extern uint64_t svbox_hr_cs_ranges[512];
}

extern TrampMeta g_tramp_meta[kTrampPoolCount];

// Fast O(1) trampoline pointer inspection & unwrapping (2-instruction check)
inline bool isTrampAddr(uint64_t addr) {
    uintptr_t start = reinterpret_cast<uintptr_t>(svbox_tramp_pool_start);
    uintptr_t off = static_cast<uintptr_t>(addr) - start;
    return off < (kTrampPoolCount * kTrampSlotBytes) && (off & 7u) == 0u;
}

inline uint64_t unwrapTrampAddr(uint64_t addr) {
    uintptr_t start = reinterpret_cast<uintptr_t>(svbox_tramp_pool_start);
    uintptr_t off = static_cast<uintptr_t>(addr) - start;
    if (__builtin_expect(off < (kTrampPoolCount * kTrampSlotBytes), 0)) {
        uint32_t slot = static_cast<uint32_t>(off >> 3);
        uint64_t gpc = __atomic_load_n(&g_tramp_meta[slot].guest_pc, __ATOMIC_ACQUIRE);
        if (gpc) return gpc;
    }
    return addr;
}

// Allocate (or reuse existing) pre-signed trampoline slot for an unsigned guest function PC.
// Returns &svbox_tramp_pool_start[slot * 8], or raw guestPc if pool is full.
void* allocTrampSlot(uint64_t guestPc);

// Allocate (or reuse existing) continuation trampoline slot for an unsigned LR resume PC.
// Entered via signed RET -> switches to BridgeStack with zero SIGSEGV!
void* allocContTrampSlot(uint64_t resumePc);

// Query exact function byte length from parsed PT_GNU_EH_FRAME index (0 if not found).
uint32_t lookupEhFuncSize(uint64_t guestPc, uint64_t* funcStartOut = nullptr);

// Called on HYBRID_OP_RANGE_ADD / first fault of an unsigned ELF:
//   1. Parses PT_GNU_EH_FRAME into EhFrameIndex
//   2. Installs signed system library dlsym/dlvsym GOT hooks (once per process)
void hybridLinkerOnUnsignedMapped(const hybrid_exec_range* range);

// Called on HYBRID_OP_RANGE_DEL: invalidates trampoline slots & .eh_frame entries in [lo, hi)
void hybridLinkerOnUnsignedUnmapped(uintptr_t lo, uintptr_t hi);

// Special outbound native call interceptors (RegisterNatives, pthread_create, atexit, __cxa_atexit)
// Returns true if call was handled completely; false to proceed with normal fast-call.
bool hybridLinkerInterceptOutbound(uintptr_t targetPc, uint64_t* reg, uint8_t (*vregs)[16],
                                   bool allowSyncCallback = true);

// Register special native symbol addresses discovered during signed library scan
void hybridLinkerRegisterSpecialNative(const char* symName, uintptr_t addr);

// Check if targetPc is one of the special intercepted native symbols
bool hybridLinkerIsSpecialNative(uintptr_t targetPc);

// Execute a guest function starting at `guestPc` directly on the current BridgeStack
// (called by svbox_hr_tramp_dispatch in bridge_entry.cpp).
// `slotOrPc < kTrampPoolCount` indexes g_tramp_meta[]; `>= kTrampPoolCount` is a direct raw guest PC.
void runGuestFromTrampoline(uint64_t slotOrPc, TrampSavedState* st);

} // namespace svbox_hr
