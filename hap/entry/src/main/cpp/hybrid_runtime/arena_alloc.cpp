/* SPDX-License-Identifier: MIT */
/* Freestanding, async-signal-safe, thread-safe 4 GiB Arena Allocator for
 * unsigned ARM64 guest libraries.
 *
 * Why: Bionic libc's Scudo primary allocator is initialized in zygote64 at
 * ~0x10_0000_0000 (outside the 4 GiB shared memfd window at 0x1_0000_0000).
 * Routing unsigned .so malloc/calloc/realloc/free/posix_memalign/aligned_alloc
 * (and libc++_shared operator new/delete) into 4 GiB Arena slabs keeps guest
 * C/C++ heap objects inside mem0 for zero-syscall FORT Wasm AOT access.
 *
 * Cross-library safety:
 *   - Exact 4 KiB page ownership bitmap (128 KiB demand-paged BSS) guarantees
 *     zero false positives even when Bionic Scudo Secondary mmap() allocations
 *     or Boehm GC heaps also reside in the same 4 GiB Arena.
 *   - Pointers not owned by this allocator (e.g. Scudo primary/secondary) are
 *     transparently forwarded to Bionic libc free/realloc/malloc_usable_size.
 *   - Signed library GOT hooks (hybrid_linker.cpp) route signed free/realloc/
 *     malloc_usable_size through svbox_hr_{free,realloc,malloc_usable_size}_hook
 *     so Arena-allocated buffers freed by signed libraries (e.g. libc++_shared)
 *     never crash Scudo. */
#include "hybrid_internal.h"

namespace svbox_hr {

namespace {

constexpr uint64_t kMagicSmall        = 0x5356414C534D4101ULL; // "SVALSMA\x01"
constexpr uint64_t kMagicAlignedSmall = 0x5356414C414C4702ULL; // "SVALALG\x02"
constexpr uint64_t kMagicLarge        = 0x5356414C4C524703ULL; // "SVALLRG\x03"

constexpr uint32_t kNumClasses = 22u;
constexpr uint32_t kTcacheClasses = 14u; // 16 B .. 1024 B
constexpr uint32_t kTcacheSlots = 128u;
constexpr uint32_t kTcacheMaxPerClass = 2048u;
constexpr uint32_t kTcacheBatch = 512u;
constexpr size_t   kSlabBytes = 1024u * 1024u; // 1 MiB per slab refill
constexpr size_t   kMaxArenaAllocSingle = 128u * 1024u * 1024u; // >128 MiB -> Scudo
constexpr uint64_t kMaxArenaHeapBytes = 1536ULL * 1024ULL * 1024ULL; // 1.5 GiB cap (leave room for Boehm GC & .so)

static constexpr uint32_t kClassSizes[kNumClasses] = {
    16u, 32u, 48u, 64u, 80u, 96u, 112u, 128u,
    160u, 192u, 256u, 320u, 384u, 512u,
    768u, 1024u, 1536u, 2048u, 4096u, 8192u, 16384u, 32768u
};

// Always sits at [userPtr - 16, userPtr)
struct alignas(16) ArenaTailHdr {
    uint64_t magic;
    uint32_t meta;   // Small: cls; AlignedSmall: (cls << 16) | delta; Large: 0
    uint32_t usable; // Usable bytes from userPtr
};
static_assert(sizeof(ArenaTailHdr) == 16, "ArenaTailHdr must be 16B");

// For kMagicLarge, sits at [userPtr - 32, userPtr - 16)
struct alignas(16) ArenaLargeExt {
    uint64_t rawBase;
    uint64_t rawLen;
};
static_assert(sizeof(ArenaLargeExt) == 16, "ArenaLargeExt must be 16B");

struct FreeNode {
    FreeNode* next;
};

struct SizeClassPool {
    HrLock lock;
    FreeNode* freelist;
    uint8_t* slabCur;
    uint8_t* slabEnd;
};

struct ThreadCacheSlot {
    volatile uint64_t tpidr;
    FreeNode* heads[kTcacheClasses];
    uint16_t counts[kTcacheClasses];
    uint64_t allocs;
    uint64_t frees;
};

// Cached 4 GiB Arena bounds
static volatile uint32_t g_arena_info_ready = 0u;
static uintptr_t g_arena_base = 0u;
static size_t    g_arena_size = 0u;
static HrLock    g_arena_init_lock{};

// Exact 4 KiB page ownership bitmap for 4 GiB Arena (1,048,576 pages = 128 KiB demand-paged BSS)
constexpr uint32_t kArenaBmWords = 16384u;
static uint64_t g_alloc_page_bm[kArenaBmWords];
static volatile uint64_t g_arena_mapped_bytes = 0ULL;

static SizeClassPool g_pools[kNumClasses];
static ThreadCacheSlot g_tcache[kTcacheSlots];

// Verified Bionic libc.so allocator entry points (populated by libc_fastpath.cpp)
static uintptr_t g_libc_malloc = 0u;
static uintptr_t g_libc_free = 0u;
static uintptr_t g_libc_calloc = 0u;
static uintptr_t g_libc_realloc = 0u;
static uintptr_t g_libc_posix_memalign = 0u;
static uintptr_t g_libc_memalign = 0u;
static uintptr_t g_libc_aligned_alloc = 0u;
static uintptr_t g_libc_malloc_usable_size = 0u;

// Lightweight diagnostics counters
static volatile uint64_t g_stat_allocs = 0ULL;
static volatile uint64_t g_stat_frees = 0ULL;

static inline uint64_t readTpidrEl0() {
    uint64_t t = 0;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(t));
    return t;
}

static bool ensureArenaInfo() {
    uint32_t st = __atomic_load_n(&g_arena_info_ready, __ATOMIC_RELAXED);
    if (__builtin_expect(st == 1u, 1)) return true;
    if (!g_api || !g_api->get_arena || !g_api->dispatch_guest_syscall) return false;
    lock_acquire(&g_arena_init_lock);
    if (g_arena_info_ready == 0u) {
        int mfd = -1;
        uintptr_t base = 0;
        size_t sz = 0;
        if (g_api->get_arena(&mfd, &base, &sz) == 0 && base != 0u && sz >= 0x40000000ULL) {
            g_arena_base = base;
            g_arena_size = sz;
            __atomic_store_n(&g_arena_info_ready, 1u, __ATOMIC_RELEASE);
        }
    }
    bool ok = (g_arena_info_ready == 1u);
    lock_release(&g_arena_init_lock);
    return ok;
}

static inline void bmSetPages(uintptr_t addr, size_t len) {
    uint32_t first = static_cast<uint32_t>((addr - g_arena_base) >> 12);
    uint32_t count = static_cast<uint32_t>((len + 4095u) >> 12);
    uint32_t end = first + count;
    if (end > kArenaBmWords * 64u) end = kArenaBmWords * 64u;
    uint32_t p = first;
    while (p < end) {
        uint32_t w = p >> 6;
        uint32_t b = p & 63u;
        uint32_t rem = end - p;
        uint32_t take = 64u - b;
        if (take > rem) take = rem;
        uint64_t mask = (take == 64u) ? ~0ULL : (((1ULL << take) - 1ULL) << b);
        __atomic_fetch_or(&g_alloc_page_bm[w], mask, __ATOMIC_RELEASE);
        p += take;
    }
}

static inline void bmClearPages(uintptr_t addr, size_t len) {
    uint32_t first = static_cast<uint32_t>((addr - g_arena_base) >> 12);
    uint32_t count = static_cast<uint32_t>((len + 4095u) >> 12);
    uint32_t end = first + count;
    if (end > kArenaBmWords * 64u) end = kArenaBmWords * 64u;
    uint32_t p = first;
    while (p < end) {
        uint32_t w = p >> 6;
        uint32_t b = p & 63u;
        uint32_t rem = end - p;
        uint32_t take = 64u - b;
        if (take > rem) take = rem;
        uint64_t mask = (take == 64u) ? ~0ULL : (((1ULL << take) - 1ULL) << b);
        __atomic_fetch_and(&g_alloc_page_bm[w], ~mask, __ATOMIC_ACQ_REL);
        p += take;
    }
}

static void* arenaMmapChunk(size_t len) {
    if (!ensureArenaInfo() || !len) return nullptr;
    size_t alen = (len + 4095u) & ~size_t(4095u);
    if (!alen || alen > kMaxArenaAllocSingle) return nullptr;
    uint64_t cur = __atomic_load_n(&g_arena_mapped_bytes, __ATOMIC_RELAXED);
    if (cur + alen > kMaxArenaHeapBytes) return nullptr;

    long args[6] = {
        0,
        static_cast<long>(alen),
        3,    // PROT_READ | PROT_WRITE
        0x22, // MAP_PRIVATE | MAP_ANONYMOUS
        -1,
        0
    };
    long r = g_api->dispatch_guest_syscall(__NR_mmap, args);
    if (r <= 0 || static_cast<unsigned long>(r) >= static_cast<unsigned long>(-4095L)) {
        return nullptr;
    }
    uintptr_t u = static_cast<uintptr_t>(r);
    // Strict guard: only keep if it landed inside the 4 GiB shared Arena!
    if (u < g_arena_base || u + alen < u || u + alen > g_arena_base + g_arena_size) {
        long uargs[6] = { static_cast<long>(u), static_cast<long>(alen), 0, 0, 0, 0 };
        g_api->dispatch_guest_syscall(__NR_munmap, uargs);
        return nullptr;
    }
    bmSetPages(u, alen);
    __atomic_fetch_add(&g_arena_mapped_bytes, alen, __ATOMIC_RELAXED);
    return reinterpret_cast<void*>(u);
}

static void arenaMunmapChunk(uintptr_t base, size_t len) {
    if (!base || !len || !g_api || !g_api->dispatch_guest_syscall) return;
    size_t alen = (len + 4095u) & ~size_t(4095u);
    bmClearPages(base, alen);
    __atomic_fetch_sub(&g_arena_mapped_bytes, alen, __ATOMIC_RELAXED);
    long uargs[6] = { static_cast<long>(base), static_cast<long>(alen), 0, 0, 0, 0 };
    g_api->dispatch_guest_syscall(__NR_munmap, uargs);
}

static inline int findSizeClass(size_t sz) {
    if (sz <= 128u) {
        return (sz <= 16u) ? 0 : static_cast<int>((sz + 15u) >> 4) - 1;
    }
    for (uint32_t i = 8u; i < kNumClasses; ++i) {
        if (sz <= kClassSizes[i]) return static_cast<int>(i);
    }
    return -1;
}

static inline ThreadCacheSlot* getThreadCache() {
    uint64_t tp = readTpidrEl0();
    if (!tp) return nullptr;
    uint32_t h = static_cast<uint32_t>((tp >> 4) ^ (tp >> 12)) & (kTcacheSlots - 1u);
    for (uint32_t p = 0; p < 4u; ++p) {
        ThreadCacheSlot& s = g_tcache[(h + p) & (kTcacheSlots - 1u)];
        uint64_t cur = __atomic_load_n(&s.tpidr, __ATOMIC_RELAXED);
        if (__builtin_expect(cur == tp, 1)) return &s;
        if (cur == 0ULL) {
            uint64_t exp = 0ULL;
            if (__atomic_compare_exchange_n(&s.tpidr, &exp, tp, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                return &s;
            }
        }
    }
    return nullptr;
}

// Allocate 1 raw chunk (returns pointer to ArenaTailHdr, payload is +16) from global pool
static uint8_t* poolPopLocked(uint32_t cls) {
    SizeClassPool& pool = g_pools[cls];
    if (pool.freelist) {
        FreeNode* n = pool.freelist;
        pool.freelist = n->next;
        return reinterpret_cast<uint8_t*>(n);
    }
    const size_t stride = 16u + static_cast<size_t>(kClassSizes[cls]);
    if (pool.slabCur + stride > pool.slabEnd) {
        size_t reqSlab = kSlabBytes;
        if (stride * 8u > reqSlab) reqSlab = (stride * 8u + 4095u) & ~size_t(4095u);
        void* mem = arenaMmapChunk(reqSlab);
        if (!mem) return nullptr;
        pool.slabCur = static_cast<uint8_t*>(mem);
        pool.slabEnd = pool.slabCur + reqSlab;
    }
    uint8_t* raw = pool.slabCur;
    pool.slabCur += stride;
    return raw;
}

static uint8_t* allocSmallRaw(uint32_t cls) {
    if (cls < kTcacheClasses) {
        ThreadCacheSlot* tc = getThreadCache();
        if (tc) {
            tc->allocs++;
            if (tc->heads[cls]) {
                FreeNode* n = tc->heads[cls];
                tc->heads[cls] = n->next;
                tc->counts[cls]--;
                return reinterpret_cast<uint8_t*>(n);
            }
            // Batch refill up to kTcacheBatch chunks under per-class HrLock
            SizeClassPool& pool = g_pools[cls];
            lock_acquire(&pool.lock);
            uint8_t* first = nullptr;
            if (pool.freelist) {
                first = reinterpret_cast<uint8_t*>(pool.freelist);
                FreeNode* cur = pool.freelist->next;
                FreeNode* head = tc->heads[cls];
                uint16_t cnt = tc->counts[cls];
                uint32_t taken = 1u;
                while (cur && taken < kTcacheBatch) {
                    FreeNode* nxt = cur->next;
                    cur->next = head;
                    head = cur;
                    cnt++;
                    cur = nxt;
                    taken++;
                }
                pool.freelist = cur;
                tc->heads[cls] = head;
                tc->counts[cls] = cnt;
            }
            if (!first) {
                // Fast bulk slab carve: 1 pointer bump for up to kTcacheBatch contiguous chunks!
                const size_t stride = 16u + static_cast<size_t>(kClassSizes[cls]);
                if (pool.slabCur + stride > pool.slabEnd) {
                    size_t reqSlab = kSlabBytes;
                    if (stride * 8u > reqSlab) reqSlab = (stride * 8u + 4095u) & ~size_t(4095u);
                    void* mem = arenaMmapChunk(reqSlab);
                    if (mem) {
                        pool.slabCur = static_cast<uint8_t*>(mem);
                        pool.slabEnd = pool.slabCur + reqSlab;
                    }
                }
                if (pool.slabCur + stride <= pool.slabEnd) {
                    size_t avail = static_cast<size_t>(pool.slabEnd - pool.slabCur) / stride;
                    uint32_t n = (avail > kTcacheBatch) ? kTcacheBatch : static_cast<uint32_t>(avail);
                    first = pool.slabCur;
                    uint8_t* p = first + stride;
                    FreeNode* head = tc->heads[cls];
                    // Link backwards so sequential pops return ascending addresses (cache-friendly!)
                    uint8_t* last = first + static_cast<size_t>(n - 1u) * stride;
                    for (uint8_t* q = last; q >= p; q -= stride) {
                        auto* fn = reinterpret_cast<FreeNode*>(q);
                        fn->next = head;
                        head = fn;
                    }
                    tc->heads[cls] = head;
                    tc->counts[cls] = static_cast<uint16_t>(tc->counts[cls] + (n - 1u));
                    pool.slabCur += static_cast<size_t>(n) * stride;
                }
            }
            lock_release(&pool.lock);
            return first;
        }
    }
    SizeClassPool& pool = g_pools[cls];
    lock_acquire(&pool.lock);
    uint8_t* raw = poolPopLocked(cls);
    lock_release(&pool.lock);
    if (raw) __atomic_fetch_add(&g_stat_allocs, 1ULL, __ATOMIC_RELAXED);
    return raw;
}

static void freeSmallRaw(uint32_t cls, uint8_t* raw) {
    if (cls >= kNumClasses || !raw) return;
    if (cls < kTcacheClasses) {
        ThreadCacheSlot* tc = getThreadCache();
        if (tc) {
            tc->frees++;
            auto* fn = reinterpret_cast<FreeNode*>(raw);
            fn->next = tc->heads[cls];
            tc->heads[cls] = fn;
            tc->counts[cls]++;
            if (tc->counts[cls] > kTcacheMaxPerClass) {
                // Drain kTcacheBatch items back to global pool
                FreeNode* drainHead = nullptr;
                FreeNode* drainTail = nullptr;
                for (uint32_t i = 0; i < kTcacheBatch && tc->heads[cls]; ++i) {
                    FreeNode* x = tc->heads[cls];
                    tc->heads[cls] = x->next;
                    tc->counts[cls]--;
                    x->next = drainHead;
                    drainHead = x;
                    if (!drainTail) drainTail = x;
                }
                if (drainHead) {
                    SizeClassPool& pool = g_pools[cls];
                    lock_acquire(&pool.lock);
                    drainTail->next = pool.freelist;
                    pool.freelist = drainHead;
                    lock_release(&pool.lock);
                }
            }
            return;
        }
    }
    SizeClassPool& pool = g_pools[cls];
    lock_acquire(&pool.lock);
    auto* fn = reinterpret_cast<FreeNode*>(raw);
    fn->next = pool.freelist;
    pool.freelist = fn;
    lock_release(&pool.lock);
    __atomic_fetch_add(&g_stat_frees, 1ULL, __ATOMIC_RELAXED);
}

static void* allocLargeOrAligned(size_t align, size_t sz) {
    if (align < 16u) align = 16u;
    if (sz == 0) sz = 16u;
    // Overflow guard
    if (sz > kMaxArenaAllocSingle || align > (16u * 1024u * 1024u)) return nullptr;

    // Fast path: over-aligned small/medium allocation inside slab!
    if (align <= 4096u) {
        size_t need = sz + align;
        int cls = findSizeClass(need);
        if (cls >= 0) {
            uint8_t* raw = allocSmallRaw(static_cast<uint32_t>(cls));
            if (!raw) return nullptr;
            uintptr_t rawAddr = reinterpret_cast<uintptr_t>(raw);
            uintptr_t userAddr = (rawAddr + 16u + align - 1u) & ~(align - 1u);
            uint32_t delta = static_cast<uint32_t>(userAddr - rawAddr);
            auto* hdr = reinterpret_cast<ArenaTailHdr*>(userAddr - 16u);
            hdr->magic = kMagicAlignedSmall;
            hdr->meta = (static_cast<uint32_t>(cls) << 16) | (delta & 0xFFFFu);
            hdr->usable = static_cast<uint32_t>(16u + kClassSizes[cls] - delta);
            __atomic_fetch_add(&g_stat_allocs, 1ULL, __ATOMIC_RELAXED);
            return reinterpret_cast<void*>(userAddr);
        }
    }

    // Large allocation via direct Arena mmap (with 32B header before userPtr)
    size_t hdrPad = (align > 32u) ? align : 32u;
    size_t total = (hdrPad + sz + 4095u) & ~size_t(4095u);
    void* mem = arenaMmapChunk(total);
    if (!mem) return nullptr;
    uintptr_t rawAddr = reinterpret_cast<uintptr_t>(mem);
    uintptr_t userAddr = (rawAddr + 32u + align - 1u) & ~(align - 1u);
    auto* ext = reinterpret_cast<ArenaLargeExt*>(userAddr - 32u);
    ext->rawBase = static_cast<uint64_t>(rawAddr);
    ext->rawLen = static_cast<uint64_t>(total);
    auto* hdr = reinterpret_cast<ArenaTailHdr*>(userAddr - 16u);
    hdr->magic = kMagicLarge;
    hdr->meta = 0u;
    size_t usable = total - static_cast<size_t>(userAddr - rawAddr);
    hdr->usable = (usable > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : static_cast<uint32_t>(usable);
    __atomic_fetch_add(&g_stat_allocs, 1ULL, __ATOMIC_RELAXED);
    return reinterpret_cast<void*>(userAddr);
}

static inline bool isPowerOfTwo(size_t v) {
    return v != 0 && (v & (v - 1u)) == 0;
}

} // namespace

// ============================================================================
// Public Arena Allocator API
// ============================================================================

void arenaRegisterLibcFn(const char* name, uintptr_t addr) {
    if (!name || !addr) return;
    if (b_streq(name, "malloc")) {
        __atomic_store_n(&g_libc_malloc, addr, __ATOMIC_RELEASE);
    } else if (b_streq(name, "free")) {
        __atomic_store_n(&g_libc_free, addr, __ATOMIC_RELEASE);
    } else if (b_streq(name, "calloc")) {
        __atomic_store_n(&g_libc_calloc, addr, __ATOMIC_RELEASE);
    } else if (b_streq(name, "realloc")) {
        __atomic_store_n(&g_libc_realloc, addr, __ATOMIC_RELEASE);
    } else if (b_streq(name, "posix_memalign")) {
        __atomic_store_n(&g_libc_posix_memalign, addr, __ATOMIC_RELEASE);
    } else if (b_streq(name, "memalign")) {
        __atomic_store_n(&g_libc_memalign, addr, __ATOMIC_RELEASE);
    } else if (b_streq(name, "aligned_alloc")) {
        __atomic_store_n(&g_libc_aligned_alloc, addr, __ATOMIC_RELEASE);
    } else if (b_streq(name, "malloc_usable_size")) {
        __atomic_store_n(&g_libc_malloc_usable_size, addr, __ATOMIC_RELEASE);
    }
}

uintptr_t arenaGetLibcFreeAddr() {
    return __atomic_load_n(&g_libc_free, __ATOMIC_ACQUIRE);
}

uintptr_t arenaGetLibcReallocAddr() {
    return __atomic_load_n(&g_libc_realloc, __ATOMIC_ACQUIRE);
}

uintptr_t arenaGetLibcUsableSizeAddr() {
    return __atomic_load_n(&g_libc_malloc_usable_size, __ATOMIC_ACQUIRE);
}

bool arenaOwnsPtr(const void* p) {
    if (__builtin_expect(!p || __atomic_load_n(&g_arena_info_ready, __ATOMIC_RELAXED) == 0u, 0)) return false;
    uintptr_t u = reinterpret_cast<uintptr_t>(p);
    uint64_t off = u - g_arena_base;
    if (__builtin_expect(off < 32u || off >= g_arena_size, 0)) return false;
    uint32_t pg = static_cast<uint32_t>(off >> 12);
    if (__builtin_expect(pg >= kArenaBmWords * 64u, 0)) return false;
    return (__atomic_load_n(&g_alloc_page_bm[pg >> 6], __ATOMIC_RELAXED) &
            (1ULL << (pg & 63u))) != 0ULL;
}

void* arenaMalloc(size_t sz) {
    if (!ensureArenaInfo()) return nullptr;
    if (sz == 0) sz = 16u;
    int cls = findSizeClass(sz);
    if (__builtin_expect(cls >= 0, 1)) {
        uint8_t* raw = allocSmallRaw(static_cast<uint32_t>(cls));
        if (!raw) return nullptr;
        auto* hdr = reinterpret_cast<ArenaTailHdr*>(raw);
        hdr->magic = kMagicSmall;
        hdr->meta = static_cast<uint32_t>(cls);
        hdr->usable = kClassSizes[cls];
        return raw + 16u;
    }
    return allocLargeOrAligned(16u, sz);
}

void* arenaCalloc(size_t nmemb, size_t sz) {
    if (nmemb != 0 && sz > (~size_t(0)) / nmemb) return nullptr;
    size_t total = nmemb * sz;
    void* p = arenaMalloc(total);
    if (p && total > 0) {
        // Note: large blocks come freshly zeroed from mmap/PUNCH_HOLE, small slab chunks may be reused
        if (total <= kClassSizes[kNumClasses - 1u]) {
            b_memset(p, 0, total);
        }
    }
    return p;
}

void* arenaAlignedAlloc(size_t align, size_t sz) {
    if (!ensureArenaInfo()) return nullptr;
    if (align <= 16u) return arenaMalloc(sz);
    if (!isPowerOfTwo(align)) return nullptr;
    return allocLargeOrAligned(align, sz);
}

size_t arenaUsableSize(const void* p) {
    if (!arenaOwnsPtr(p)) return 0u;
    const auto* hdr = reinterpret_cast<const ArenaTailHdr*>(
        reinterpret_cast<uintptr_t>(p) - 16u);
    if (hdr->magic == kMagicSmall || hdr->magic == kMagicAlignedSmall || hdr->magic == kMagicLarge) {
        return hdr->usable;
    }
    return 0u;
}

static inline void arenaFreeOwned(void* p) {
    uintptr_t u = reinterpret_cast<uintptr_t>(p);
    auto* hdr = reinterpret_cast<ArenaTailHdr*>(u - 16u);
    uint64_t magic = hdr->magic;
    if (__builtin_expect(magic == kMagicSmall, 1)) {
        uint32_t cls = hdr->meta;
        hdr->magic = 0ULL; // guard against double-free corruption
        freeSmallRaw(cls, reinterpret_cast<uint8_t*>(u - 16u));
    } else if (magic == kMagicAlignedSmall) {
        uint32_t cls = hdr->meta >> 16;
        uint32_t delta = hdr->meta & 0xFFFFu;
        hdr->magic = 0ULL;
        freeSmallRaw(cls, reinterpret_cast<uint8_t*>(u - delta));
    } else if (magic == kMagicLarge) {
        const auto* ext = reinterpret_cast<const ArenaLargeExt*>(u - 32u);
        uintptr_t rawBase = static_cast<uintptr_t>(ext->rawBase);
        size_t rawLen = static_cast<size_t>(ext->rawLen);
        hdr->magic = 0ULL;
        arenaMunmapChunk(rawBase, rawLen);
        __atomic_fetch_add(&g_stat_frees, 1ULL, __ATOMIC_RELAXED);
    }
}

void arenaFree(void* p) {
    if (!p || !arenaOwnsPtr(p)) return;
    arenaFreeOwned(p);
}

void* arenaRealloc(void* p, size_t newSz) {
    if (!p) return arenaMalloc(newSz);
    if (!arenaOwnsPtr(p)) return nullptr; // caller must forward to Bionic realloc
    if (newSz == 0) {
        arenaFree(p);
        return nullptr;
    }
    size_t oldUsable = arenaUsableSize(p);
    if (oldUsable == 0) return nullptr;
    // In-place fast path if it fits and we aren't shrinking a huge large-block dramatically
    if (newSz <= oldUsable) {
        if (oldUsable <= 65536u || newSz * 2u >= oldUsable) {
            return p;
        }
    }
    void* np = arenaMalloc(newSz);
    if (!np) {
        // Arena full: fall back to real Bionic libc malloc so realloc never fails spuriously!
        uintptr_t mAddr = __atomic_load_n(&g_libc_malloc, __ATOMIC_ACQUIRE);
        if (mAddr) {
            using MallocFn = void* (*)(size_t);
            np = reinterpret_cast<MallocFn>(mAddr)(newSz);
        }
    }
    if (!np) return nullptr;
    size_t copyLen = (oldUsable < newSz) ? oldUsable : newSz;
    b_memcpy(np, p, copyLen);
    arenaFree(p);
    return np;
}

int arenaFastMallocReg(uint64_t* reg) {
    size_t sz = static_cast<size_t>(reg[0]);
    if (__builtin_expect(__atomic_load_n(&g_arena_info_ready, __ATOMIC_RELAXED) == 1u && sz <= 128u, 1)) {
        uint32_t cls = (sz <= 16u) ? 0u : static_cast<uint32_t>((sz + 15u) >> 4) - 1u;
        ThreadCacheSlot* tc = getThreadCache();
        if (__builtin_expect(tc != nullptr && tc->heads[cls] != nullptr, 1)) {
            FreeNode* n = tc->heads[cls];
            tc->heads[cls] = n->next;
            tc->counts[cls]--;
            tc->allocs++;
            auto* hdr = reinterpret_cast<ArenaTailHdr*>(n);
            hdr->magic = kMagicSmall;
            hdr->meta = cls;
            hdr->usable = kClassSizes[cls];
            reg[0] = reinterpret_cast<uint64_t>(n) + 16ULL;
            return 1;
        }
    }
    void* p = arenaMalloc(sz);
    if (!p) return 0;
    reg[0] = reinterpret_cast<uint64_t>(p);
    return 1;
}

int arenaFastFreeReg(uint64_t* reg) {
    void* p = reinterpret_cast<void*>(reg[0]);
    if (__builtin_expect(!p, 0)) return 1;
    if (__builtin_expect(!arenaOwnsPtr(p), 0)) return 0;
    uintptr_t u = reinterpret_cast<uintptr_t>(p);
    auto* hdr = reinterpret_cast<ArenaTailHdr*>(u - 16u);
    if (__builtin_expect(hdr->magic == kMagicSmall, 1)) {
        uint32_t cls = hdr->meta;
        hdr->magic = 0ULL;
        if (__builtin_expect(cls < kTcacheClasses, 1)) {
            ThreadCacheSlot* tc = getThreadCache();
            if (__builtin_expect(tc != nullptr && tc->counts[cls] < kTcacheMaxPerClass, 1)) {
                auto* fn = reinterpret_cast<FreeNode*>(u - 16u);
                fn->next = tc->heads[cls];
                tc->heads[cls] = fn;
                tc->counts[cls]++;
                tc->frees++;
                return 1;
            }
        }
        freeSmallRaw(cls, reinterpret_cast<uint8_t*>(u - 16u));
        return 1;
    }
    arenaFreeOwned(p);
    return 1;
}

bool arenaExecLibcAlloc(uint8_t kind, uint64_t* reg) {
    switch (kind) {
        case kNfArenaMalloc: {
            void* p = arenaMalloc(static_cast<size_t>(reg[0]));
            if (!p) return false; // fall back to Bionic malloc
            reg[0] = reinterpret_cast<uint64_t>(p);
            return true;
        }
        case kNfArenaCppNew: {
            size_t sz = static_cast<size_t>(reg[0]);
            if (sz == 0) sz = 1u;
            void* p = arenaMalloc(sz);
            if (!p) return false; // fall back to libc++_shared operator new (handles new_handler/bad_alloc)
            reg[0] = reinterpret_cast<uint64_t>(p);
            return true;
        }
        case kNfArenaCalloc: {
            void* p = arenaCalloc(static_cast<size_t>(reg[0]), static_cast<size_t>(reg[1]));
            if (!p) return false;
            reg[0] = reinterpret_cast<uint64_t>(p);
            return true;
        }
        case kNfArenaFree: {
            void* p = reinterpret_cast<void*>(reg[0]);
            if (!p) return true; // free(NULL) / delete nullptr -> instant no-op!
            if (arenaOwnsPtr(p)) {
                arenaFreeOwned(p);
                return true;
            }
            return false; // Scudo pointer -> forward to Bionic free / libc++ delete
        }
        case kNfArenaRealloc: {
            void* p = reinterpret_cast<void*>(reg[0]);
            size_t newSz = static_cast<size_t>(reg[1]);
            if (!p) {
                void* np = arenaMalloc(newSz);
                if (!np) return false;
                reg[0] = reinterpret_cast<uint64_t>(np);
                return true;
            }
            if (arenaOwnsPtr(p)) {
                void* np = arenaRealloc(p, newSz);
                if (!np && newSz != 0) {
                    reg[0] = 0ULL;
                    return true;
                }
                reg[0] = reinterpret_cast<uint64_t>(np);
                return true;
            }
            return false; // Scudo pointer -> forward to Bionic realloc
        }
        case kNfArenaPosixMemalign: {
            // int posix_memalign(void** memptr, size_t alignment, size_t size)
            auto** outPtr = reinterpret_cast<void**>(reg[0]);
            size_t align = static_cast<size_t>(reg[1]);
            size_t sz = static_cast<size_t>(reg[2]);
            if (!outPtr || align < sizeof(void*) || !isPowerOfTwo(align)) {
                return false; // let Bionic return EINVAL
            }
            void* p = arenaAlignedAlloc(align, sz);
            if (!p) return false; // fall back to Bionic
            *outPtr = p;
            reg[0] = 0ULL; // success
            return true;
        }
        case kNfArenaMemalign: {
            // void* aligned_alloc(size_t alignment, size_t size) / memalign(size_t alignment, size_t size)
            size_t align = static_cast<size_t>(reg[0]);
            size_t sz = static_cast<size_t>(reg[1]);
            if (!isPowerOfTwo(align)) return false;
            void* p = arenaAlignedAlloc(align, sz);
            if (!p) return false;
            reg[0] = reinterpret_cast<uint64_t>(p);
            return true;
        }
        case kNfArenaUsableSize: {
            const void* p = reinterpret_cast<const void*>(reg[0]);
            if (!p) {
                reg[0] = 0ULL;
                return true;
            }
            if (arenaOwnsPtr(p)) {
                reg[0] = static_cast<uint64_t>(arenaUsableSize(p));
                return true;
            }
            return false; // Scudo pointer -> forward to Bionic malloc_usable_size
        }
        default:
            return false;
    }
}

void arenaGetStats(uint64_t* allocsOut, uint64_t* freesOut, uint64_t* mappedBytesOut) {
    uint64_t a = __atomic_load_n(&g_stat_allocs, __ATOMIC_RELAXED);
    uint64_t f = __atomic_load_n(&g_stat_frees, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < kTcacheSlots; ++i) {
        if (__atomic_load_n(&g_tcache[i].tpidr, __ATOMIC_RELAXED) != 0ULL) {
            a += g_tcache[i].allocs;
            f += g_tcache[i].frees;
        }
    }
    if (allocsOut) *allocsOut = a;
    if (freesOut) *freesOut = f;
    if (mappedBytesOut) *mappedBytesOut = __atomic_load_n(&g_arena_mapped_bytes, __ATOMIC_RELAXED);
}

// ============================================================================
// Signed Library GOT Hooks (for cross-library free/realloc/malloc_usable_size)
// ============================================================================
extern "C" void svbox_hr_free_hook(void* p) {
    if (p && arenaOwnsPtr(p)) {
        arenaFreeOwned(p);
        return;
    }
    uintptr_t orig = __atomic_load_n(&g_libc_free, __ATOMIC_ACQUIRE);
    if (orig) {
        using FreeFn = void (*)(void*);
        reinterpret_cast<FreeFn>(orig)(p);
    }
}

extern "C" void* svbox_hr_realloc_hook(void* p, size_t newSz) {
    if (p && arenaOwnsPtr(p)) {
        return arenaRealloc(p, newSz);
    }
    uintptr_t orig = __atomic_load_n(&g_libc_realloc, __ATOMIC_ACQUIRE);
    if (orig) {
        using ReallocFn = void* (*)(void*, size_t);
        return reinterpret_cast<ReallocFn>(orig)(p, newSz);
    }
    return nullptr;
}

extern "C" size_t svbox_hr_malloc_usable_size_hook(const void* p) {
    if (p && arenaOwnsPtr(p)) {
        return arenaUsableSize(p);
    }
    uintptr_t orig = __atomic_load_n(&g_libc_malloc_usable_size, __ATOMIC_ACQUIRE);
    if (orig) {
        using UsableFn = size_t (*)(const void*);
        return reinterpret_cast<UsableFn>(orig)(p);
    }
    return 0u;
}

} // namespace svbox_hr
