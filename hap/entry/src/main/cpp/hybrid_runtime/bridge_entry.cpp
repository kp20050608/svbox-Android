/* Freestanding zero-libc signed ARM64 hybrid bridge ELF (libsvbox_hybrid_bridge.so).
 *
 * Loaded lazily at HYBRID_BRIDGE_FIXED_BASE by svbox payload via direct file-backed
 * mmap(PROT_READ|PROT_EXEC) (zero WCM / zero PR_HM_JIT) when a guest process maps
 * an unsigned executable library under --ro-exec-policy hybrid.
 *
 * Responsibilities:
 *   1. Scan newly mapped unsigned ELF .dynsym for L2-B Source-Wasm symbols.
 *   2. Dispatch L2-B symbols and hot L3 functions over lock-free shared-memfd
 *      futex RPC to the HarmonyOS Host HybridJitServer (FORT OH_JSVM + WasmCache).
 *   3. Execute cold / tiny / fallback ARM64 functions directly in-process over
 *      real 64-bit guest pointers, calling back into 1.0x signed native libraries
 *      (libc, libart, GLES, Vulkan, JNI) via svbox_bridge_call_native with zero
 *      extra SIGSEGV bounces.
 */

#include <asm/unistd.h>
#include <elf.h>
#include <stddef.h>
#include <stdint.h>

#include "hybrid_exec.h"
#include "hybrid_rpc_proto.h"
#include "hybrid_internal.h"
#include "hybrid_linker.h"

static_assert(offsetof(HybridGuestRegs, sp) == 248, "HybridGuestRegs::sp offset");
static_assert(offsetof(HybridGuestRegs, pc) == 256, "HybridGuestRegs::pc offset");
static_assert(offsetof(HybridGuestRegs, v) == 288, "HybridGuestRegs::v offset");

namespace svbox_hr {
const svbox_hybrid_host_api* g_api = nullptr;
uint32_t g_l2b_sym_count = 0;
}
using namespace svbox_hr;


extern "C" __attribute__((visibility("hidden"))) void* memcpy(void* dst, const void* src, size_t n) {
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    while (n >= 8u) {
        reinterpret_cast<FastU64*>(d)->v = reinterpret_cast<const FastU64*>(s)->v;
        d += 8u; s += 8u; n -= 8u;
    }
    if (n >= 4u) {
        reinterpret_cast<FastU32*>(d)->v = reinterpret_cast<const FastU32*>(s)->v;
        d += 4u; s += 4u; n -= 4u;
    }
    if (n >= 2u) {
        reinterpret_cast<FastU16*>(d)->v = reinterpret_cast<const FastU16*>(s)->v;
        d += 2u; s += 2u; n -= 2u;
    }
    if (n) *d = *s;
    return dst;
}

extern "C" __attribute__((visibility("hidden"))) void* memset(void* dst, int v, size_t n) {
    auto* d = static_cast<uint8_t*>(dst);
    uint64_t b = static_cast<uint8_t>(v);
    uint64_t w = b * 0x0101010101010101ULL;
    while (n >= 8u) {
        reinterpret_cast<FastU64*>(d)->v = w;
        d += 8u; n -= 8u;
    }
    if (n >= 4u) {
        reinterpret_cast<FastU32*>(d)->v = static_cast<uint32_t>(w);
        d += 4u; n -= 4u;
    }
    if (n >= 2u) {
        reinterpret_cast<FastU16*>(d)->v = static_cast<uint16_t>(w);
        d += 2u; n -= 2u;
    }
    if (n) *d = static_cast<uint8_t>(b);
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

namespace {

constexpr uint32_t kHotPromoteThreshold = 16u;
constexpr uint32_t kMaxL2bSyms = 256u;
constexpr uint32_t kHotSlots = 4096u;
constexpr uint32_t kFutexWait = 0u;
constexpr uint32_t kFutexWake = 1u;

struct L2bSymSlot {
    uint64_t pc;
    uint32_t sym_id;
    uint32_t _pad;
};

struct HotFuncSlot {
    uint64_t pc;
    uint64_t hash;
    uint32_t hits;
    uint32_t state; // 0=cold, 1=compiling_async, 2=ready_fort, 3=unsupported
};

static HrLock g_rpc_lock{};
static int g_rpc_state = 0; // 0=init, 1=connected, -1=unavailable
static int g_rpc_sock = -1;
static int g_arena_fd = -1;
static uintptr_t g_arena_base = 0;
static size_t g_arena_size = 0;
static uint32_t g_fort_ready = 0;
static uint32_t g_l2b_ready = 0;
static uint64_t g_interp_calls_unsynced = 0;
static uint64_t g_prof_layera_insns = 0ULL;
static uint64_t g_prof_arena_hits = 0ULL;
static uint64_t g_prof_arena_total = 0ULL;
static uint64_t g_prof_arena_code_hits = 0ULL;
static uint64_t g_prof_arena_code_total = 0ULL;

static inline void profSampleArenaPtrs(uint64_t curPc, const uint64_t* reg) {
    uintptr_t base = __atomic_load_n(&g_arena_base, __ATOMIC_RELAXED);
    size_t sz = __atomic_load_n(&g_arena_size, __ATOMIC_RELAXED);
    if (!base || sz < (1ULL << 30)) return;
    uintptr_t hi = base + sz;
    __atomic_fetch_add(&g_prof_arena_code_total, 1ULL, __ATOMIC_RELAXED);
    if (curPc >= base && curPc < hi) {
        __atomic_fetch_add(&g_prof_arena_code_hits, 1ULL, __ATOMIC_RELAXED);
    }
    uint64_t hits = 0, tot = 0;
    auto check = [&](uint64_t p) {
        if (p < 0xA0000000ULL || p >= 0x8000000000ULL) return;
        if (p >= 0x3f00000000ULL && p < 0x4000000000ULL) return; // svbox payload/bridge
        ++tot;
        if (p >= base && p < hi) ++hits;
    };
    check(curPc);
    check(reg[31]); // guest SP
    check(reg[29]); // guest FP
    for (int i = 19; i <= 24; ++i) check(reg[i]); // callee-saved object/data pointers
    if (tot) {
        __atomic_fetch_add(&g_prof_arena_hits, hits, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_prof_arena_total, tot, __ATOMIC_RELAXED);
    }
}

static HrLock g_sym_lock{};
static L2bSymSlot g_l2b_syms[kMaxL2bSyms];

static HrLock g_hot_lock{};
static HotFuncSlot g_hot_funcs[kHotSlots];

// Phase 4/5: Per-process Mounted PIC Wasm AOT library table (lock-free hot lookup!)
constexpr uint32_t kGuestChunkStateCap = 4096u;
struct GuestAotLib {
    uint64_t range_lo;
    uint64_t range_hi;
    uint64_t so_base;
    uint32_t lib_id;
    uint32_t entry_count;
    HybridAotMountEntry* entries;
    uint64_t entries_bytes;
    uint16_t* chunk_skip;
    uint8_t* chunk_shift;
    uint32_t chunk_state_cap;
};
constexpr uint32_t kMaxGuestAotLibs = 64u;
constexpr uint32_t kMaxAotProbed = 128u;
static GuestAotLib g_aot_libs[kMaxGuestAotLibs];
static uint32_t g_aot_lib_count = 0u;
static uint64_t g_aot_probed_ranges[kMaxAotProbed];
static uint64_t g_aot_probed_fps[kMaxAotProbed];
static uint32_t g_aot_probed_count = 0u;
static HrLock g_aot_lock{};
static uint64_t g_prof_aot_calls = 0ULL;
static uint64_t g_prof_aot_ok = 0ULL;

static uint64_t fnv1a_bytes(const uint8_t* p, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint32_t matchL2bSymbolName(const char* name) {
    if (!name || !name[0]) return kL2bSymNone;
    if (b_streq(name, "crc32") || b_streq(name, "z_crc32")) return kL2bSymCrc32;
    if (b_streq(name, "adler32") || b_streq(name, "z_adler32")) return kL2bSymAdler32;
    if (b_streq(name, "LZ4_decompress_safe")) return kL2bSymLz4Decompress;
    if (b_streq(name, "XXH64")) return kL2bSymXxh64;
    if (b_streq(name, "XXH32")) return kL2bSymXxh32;
    if (b_streq(name, "svbox_fnv1a64")) return kL2bSymFnv1a64;
    if (b_streq(name, "svbox_wasm_bench_mix")) return kL2bSymBenchShaMix;
    return kL2bSymNone;
}

static void registerL2bSym(uint64_t pc, uint32_t symId) {
    if (!pc || symId == kL2bSymNone) return;
    lock_acquire(&g_sym_lock);
    for (uint32_t i = 0; i < g_l2b_sym_count; ++i) {
        if (g_l2b_syms[i].pc == pc) {
            g_l2b_syms[i].sym_id = symId;
            lock_release(&g_sym_lock);
            return;
        }
    }
    if (g_l2b_sym_count < kMaxL2bSyms) {
        g_l2b_syms[g_l2b_sym_count].pc = pc;
        g_l2b_syms[g_l2b_sym_count].sym_id = symId;
        g_l2b_sym_count++;
    }
    lock_release(&g_sym_lock);
}

uint32_t lookupL2bSym_impl(uint64_t pc) {
    uint32_t n = __atomic_load_n(&g_l2b_sym_count, __ATOMIC_ACQUIRE);
    if (n == 0) return kL2bSymNone;
    for (uint32_t i = 0; i < n; ++i) {
        if (g_l2b_syms[i].pc == pc) return g_l2b_syms[i].sym_id;
    }
    return kL2bSymNone;
}

static __attribute__((noinline)) void scanUnsignedElfSymbols(const hybrid_exec_range* range);
static uint64_t g_scanned_bases[64];
static uint32_t g_scanned_count = 0;
static HrLock g_scan_lock{};
static Elf64_Phdr g_scan_phs[32];
static Elf64_Shdr g_scan_shs[96];
static Elf64_Sym g_scan_chunk[64];
static char g_scan_name[64];

static __attribute__((noinline)) void ensureRangeScanned_impl(const hybrid_exec_range* range) {
    if (!range || range->elf_base < 0x10000ULL) return;
    uint32_t n = __atomic_load_n(&g_scanned_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n; ++i) {
        if (g_scanned_bases[i] == range->elf_base) return;
    }
    lock_acquire(&g_sym_lock);
    for (uint32_t i = 0; i < g_scanned_count; ++i) {
        if (g_scanned_bases[i] == range->elf_base) {
            lock_release(&g_sym_lock);
            return;
        }
    }
    if (g_scanned_count < 64) {
        g_scanned_bases[g_scanned_count++] = range->elf_base;
    }
    lock_release(&g_sym_lock);
    scanUnsignedElfSymbols(range);
}

static void unregisterRangeSyms(uint64_t lo, uint64_t hi) {
    lock_acquire(&g_sym_lock);
    uint32_t w = 0;
    for (uint32_t i = 0; i < g_l2b_sym_count; ++i) {
        if (g_l2b_syms[i].pc >= lo && g_l2b_syms[i].pc < hi) continue;
        g_l2b_syms[w++] = g_l2b_syms[i];
    }
    g_l2b_sym_count = w;
    uint32_t sw = 0;
    for (uint32_t i = 0; i < g_scanned_count; ++i) {
        if (g_scanned_bases[i] >= lo && g_scanned_bases[i] < hi) continue;
        g_scanned_bases[sw++] = g_scanned_bases[i];
    }
    g_scanned_count = sw;
    lock_release(&g_sym_lock);

    lock_acquire(&g_hot_lock);
    for (uint32_t i = 0; i < kHotSlots; ++i) {
        if (g_hot_funcs[i].pc >= lo && g_hot_funcs[i].pc < hi) {
            g_hot_funcs[i].pc = 0;
            g_hot_funcs[i].hits = 0;
            g_hot_funcs[i].state = 0;
        }
    }
    lock_release(&g_hot_lock);

    lock_acquire(&g_aot_lock);
    uint32_t aw = 0u;
    for (uint32_t i = 0; i < g_aot_lib_count; ++i) {
        if (g_aot_libs[i].range_lo < hi && g_aot_libs[i].range_hi > lo) {
            if (g_aot_libs[i].entries && g_aot_libs[i].entries_bytes > 0 && g_api && g_api->raw_syscall) {
                g_api->raw_syscall(__NR_munmap, reinterpret_cast<long>(g_aot_libs[i].entries),
                                   static_cast<long>(g_aot_libs[i].entries_bytes), 0, 0, 0, 0);
            }
            continue;
        }
        g_aot_libs[aw++] = g_aot_libs[i];
    }
    __atomic_store_n(&g_aot_lib_count, aw, __ATOMIC_RELEASE);
    uint32_t pw = 0u;
    for (uint32_t i = 0; i < g_aot_probed_count; ++i) {
        if (g_aot_probed_ranges[i] >= lo && g_aot_probed_ranges[i] < hi) continue;
        g_aot_probed_ranges[pw] = g_aot_probed_ranges[i];
        g_aot_probed_fps[pw] = g_aot_probed_fps[i];
        ++pw;
    }
    __atomic_store_n(&g_aot_probed_count, pw, __ATOMIC_RELEASE);
    lock_release(&g_aot_lock);
    bumpTrampCacheEpoch();
}

static bool preadAll(int fd, void* dst, size_t len, uint64_t off) {
    if (!g_api || !g_api->raw_syscall) return false;
    auto* p = static_cast<uint8_t*>(dst);
    size_t done = 0;
    while (done < len) {
        long r = g_api->raw_syscall(__NR_pread64, fd, reinterpret_cast<long>(p + done),
                                    static_cast<long>(len - done),
                                    static_cast<long>(off + done), 0, 0);
        if (r == -4 /* EINTR */) continue;
        if (r <= 0) return false;
        done += static_cast<size_t>(r);
    }
    return true;
}

// Safely scan unsigned ELF file via pread64 for exported L2-B Source-Wasm symbols.
// Never dereferences guest virtual memory so partially mapped ELFs or non-zero
// p_vaddr - p_offset layouts can never cause SEGV_MAPERR.
// Uses static BSS buffers under g_scan_lock to keep SIGSEGV sigaltstack usage tiny
// (Android worker thread sigaltstack is only 16 KiB).
static __attribute__((noinline)) void scanUnsignedElfSymbols(const hybrid_exec_range* range) {
    if (!range || !g_api || !g_api->dispatch_guest_syscall || !g_api->raw_syscall) return;
    if (!range->path[0] || range->path[0] == '<') return;
    long oa[6] = { -100 /* AT_FDCWD */, reinterpret_cast<long>(range->path),
                   0x80000 /* O_RDONLY|O_CLOEXEC */, 0, 0, 0 };
    long fd = g_api->dispatch_guest_syscall(__NR_openat, oa);
    if (fd < 0) return;

    lock_acquire(&g_scan_lock);
    Elf64_Ehdr eh;
    if (!preadAll(static_cast<int>(fd), &eh, sizeof(eh), 0) ||
        eh.e_ident[0] != 0x7f || eh.e_ident[1] != 'E' || eh.e_ident[2] != 'L' ||
        eh.e_ident[3] != 'F' || eh.e_ident[4] != ELFCLASS64 ||
        eh.e_phnum == 0 || eh.e_phnum > 32 || eh.e_phentsize != sizeof(Elf64_Phdr)) {
        lock_release(&g_scan_lock);
        g_api->raw_syscall(__NR_close, fd, 0, 0, 0, 0, 0);
        return;
    }

    if (!preadAll(static_cast<int>(fd), g_scan_phs, sizeof(Elf64_Phdr) * eh.e_phnum, eh.e_phoff)) {
        lock_release(&g_scan_lock);
        g_api->raw_syscall(__NR_close, fd, 0, 0, 0, 0, 0);
        return;
    }

    // Find the PT_LOAD matching range->file_off to compute exact loadBias.
    bool foundBias = false;
    uintptr_t loadBias = 0;
    for (uint16_t i = 0; i < eh.e_phnum; ++i) {
        if (g_scan_phs[i].p_type != PT_LOAD) continue;
        uint64_t segOffLo = g_scan_phs[i].p_offset & ~4095ULL;
        uint64_t segOffHi = g_scan_phs[i].p_offset + g_scan_phs[i].p_filesz;
        if (range->file_off >= segOffLo && range->file_off < segOffHi) {
            uint64_t segVaLo = g_scan_phs[i].p_vaddr & ~4095ULL;
            uint64_t delta = range->file_off - segOffLo;
            loadBias = static_cast<uintptr_t>(range->lo - (segVaLo + delta));
            foundBias = true;
            break;
        }
    }
    if (!foundBias) {
        lock_release(&g_scan_lock);
        g_api->raw_syscall(__NR_close, fd, 0, 0, 0, 0, 0);
        return;
    }

    // Read section headers to locate SHT_DYNSYM + its linked string table directly on disk.
    if (eh.e_shoff == 0 || eh.e_shnum == 0 || eh.e_shnum > 96 ||
        eh.e_shentsize != sizeof(Elf64_Shdr)) {
        lock_release(&g_scan_lock);
        g_api->raw_syscall(__NR_close, fd, 0, 0, 0, 0, 0);
        return;
    }
    if (!preadAll(static_cast<int>(fd), g_scan_shs, sizeof(Elf64_Shdr) * eh.e_shnum, eh.e_shoff)) {
        lock_release(&g_scan_lock);
        g_api->raw_syscall(__NR_close, fd, 0, 0, 0, 0, 0);
        return;
    }

    int dynsymIdx = -1;
    for (uint16_t i = 0; i < eh.e_shnum; ++i) {
        if (g_scan_shs[i].sh_type == SHT_DYNSYM) { dynsymIdx = i; break; }
    }
    if (dynsymIdx < 0 || g_scan_shs[dynsymIdx].sh_link >= eh.e_shnum ||
        g_scan_shs[dynsymIdx].sh_entsize != sizeof(Elf64_Sym)) {
        lock_release(&g_scan_lock);
        g_api->raw_syscall(__NR_close, fd, 0, 0, 0, 0, 0);
        return;
    }
    const Elf64_Shdr& symSh = g_scan_shs[dynsymIdx];
    const Elf64_Shdr& strSh = g_scan_shs[symSh.sh_link];
    uint64_t nsyms = symSh.sh_size / sizeof(Elf64_Sym);
    if (nsyms > 65536ULL) nsyms = 65536ULL;

    for (uint64_t idx = 0; idx < nsyms; idx += 64ULL) {
        uint64_t batch = (nsyms - idx < 64ULL) ? (nsyms - idx) : 64ULL;
        if (!preadAll(static_cast<int>(fd), g_scan_chunk, static_cast<size_t>(batch * sizeof(Elf64_Sym)),
                      symSh.sh_offset + idx * sizeof(Elf64_Sym))) {
            break;
        }
        for (uint64_t j = 0; j < batch; ++j) {
            uint8_t stType = ELF64_ST_TYPE(g_scan_chunk[j].st_info);
            if ((stType != STT_FUNC && stType != STT_NOTYPE) || g_scan_chunk[j].st_value == 0) continue;
            uint64_t symPc = loadBias + g_scan_chunk[j].st_value;
            if (symPc < range->lo || symPc >= range->hi) continue;
            if (g_scan_chunk[j].st_name >= strSh.sh_size) continue;
            size_t avail = static_cast<size_t>(strSh.sh_size - g_scan_chunk[j].st_name);
            if (avail > sizeof(g_scan_name) - 1) avail = sizeof(g_scan_name) - 1;
            if (!preadAll(static_cast<int>(fd), g_scan_name, avail, strSh.sh_offset + g_scan_chunk[j].st_name)) {
                continue;
            }
            g_scan_name[avail] = '\0';
            uint32_t sid = matchL2bSymbolName(g_scan_name);
            if (sid != kL2bSymNone) {
                registerL2bSym(symPc, sid);
            }
        }
    }
    lock_release(&g_scan_lock);
    g_api->raw_syscall(__NR_close, fd, 0, 0, 0, 0, 0);
}

// =========================================================================
// Lock-Free Shared-Memfd RPC Client to Host HybridJitServer (FORT OH_JSVM)
// =========================================================================
struct k_sockaddr_un {
    uint16_t sun_family;
    char sun_path[108];
};

struct k_iovec {
    void* iov_base;
    size_t iov_len;
};

struct k_msghdr {
    void* msg_name;
    uint32_t msg_namelen;
    uint32_t _pad0;
    k_iovec* msg_iov;
    size_t msg_iovlen;
    void* msg_control;
    size_t msg_controllen;
    int32_t msg_flags;
    int32_t _pad1;
};

struct k_cmsghdr {
    size_t cmsg_len;
    int32_t cmsg_level;
    int32_t cmsg_type;
};

static uint32_t g_spsc_slots_off = 0u;
static uint32_t g_spsc_slot_count = 0u;
static int32_t  g_rpc_self_pid = 0;
static uint64_t g_prof_spsc_calls = 0ULL;
static uint64_t g_prof_spsc_spin_hits = 0ULL;

#ifndef __NR_process_vm_readv
#define __NR_process_vm_readv 270
#endif
#ifndef __NR_process_vm_writev
#define __NR_process_vm_writev 271
#endif

static inline HybridSpscDoorbell* getSpscDoorbell() {
    if (!g_spsc_slots_off || !g_arena_base) return nullptr;
    return reinterpret_cast<HybridSpscDoorbell*>(g_arena_base + kHybridRpcSpscDoorbellOff);
}

static inline HybridSpscSlot* getSpscSlotPtr(uint32_t idx) {
    if (!g_spsc_slots_off || idx >= g_spsc_slot_count || !g_arena_base) return nullptr;
    return reinterpret_cast<HybridSpscSlot*>(
        g_arena_base + g_spsc_slots_off + static_cast<size_t>(idx) * kHybridRpcSpscSlotStride);
}

static inline HybridSpscAux* getSpscAuxPtr(uint32_t idx) {
    if (!g_spsc_slots_off || idx >= g_spsc_slot_count || !g_arena_base ||
        g_arena_size < kHybridRpcCtrlMapBytes) {
        return nullptr;
    }
    return reinterpret_cast<HybridSpscAux*>(
        g_arena_base + kHybridRpcSpscAuxOff + static_cast<size_t>(idx) * kHybridRpcSpscAuxStride);
}

static inline bool guestSafeReadBytes(int32_t selfPid, uint64_t va, void* dst, size_t len) {
    if (selfPid <= 0 || va < 0x10000ULL || !dst || len == 0u || !g_api || !g_api->raw_syscall) {
        return false;
    }
    k_iovec loc = { dst, len };
    k_iovec rem = { reinterpret_cast<void*>(static_cast<uintptr_t>(va)), len };
    long nr = g_api->raw_syscall(__NR_process_vm_readv, selfPid,
                                 reinterpret_cast<long>(&loc), 1,
                                 reinterpret_cast<long>(&rem), 1, 0);
    return nr == static_cast<long>(len);
}

struct alignas(32) ThreadSpCache {
    uint64_t tpidr;
    uint64_t verifiedLo;
    uint64_t verifiedHi;
    uint64_t pad;
};
static ThreadSpCache g_sp_cache[64];

static void guestStageSpAndTls(HybridSpscAux* aux, int32_t selfPid, uint64_t sp, uint64_t tpidr,
                               bool fullStackWin = false) {
    if (!aux) return;
    aux->write_count = 0u;
    aux->sp_dirty = 0u;
    const uint64_t aLo = g_arena_base + 0x400000ULL;
    const uint64_t aHi = g_arena_base + g_arena_size;
    // Legacy AOT stages 1 page (4 KiB); Stage 3 L3v2 (enableMem1StackWin) stages 8 KiB [spPage-4096..spPage+4096).
    if (sp >= 0x100000ULL && (sp & 15ULL) == 0ULL && (sp < aLo || sp >= aHi)) {
        const uint64_t spPage = sp & ~4095ULL;
        uint64_t winLo = spPage;
        uint64_t winHi = spPage + 4096ULL;
        if (fullStackWin) {
            const uint64_t wantLo = spPage - 4096ULL;
            uint32_t slot = static_cast<uint32_t>((tpidr >> 6) ^ (tpidr >> 12)) & 63u;
            ThreadSpCache& sc = g_sp_cache[slot];
            if (sc.tpidr == tpidr && wantLo >= sc.verifiedLo && winHi <= sc.verifiedHi) {
                winLo = wantLo;
            } else if (selfPid > 0) {
                uint8_t probe[8];
                if (guestSafeReadBytes(selfPid, wantLo, probe, sizeof(probe))) {
                    winLo = wantLo;
                }
                sc.tpidr = tpidr;
                sc.verifiedLo = winLo;
                sc.verifiedHi = winHi;
            }
        }
        uint32_t winSz = static_cast<uint32_t>(winHi - winLo);
        if (winSz > kHybridSpWinCap) winSz = kHybridSpWinCap;
        b_memcpy(aux->sp_page, reinterpret_cast<const void*>(static_cast<uintptr_t>(winLo)), winSz);
        aux->sp_page_base = winLo;
        aux->sp_win_size = winSz;
    } else {
        aux->sp_page_base = 0ULL;
        aux->sp_win_size = 0u;
    }
    if (tpidr >= 0x100000ULL && (tpidr < aLo || tpidr >= aHi)) {
        uint64_t tlsPage = tpidr & ~4095ULL;
        if (aux->sp_page_base != 0ULL && tlsPage >= aux->sp_page_base &&
            tlsPage < aux->sp_page_base + aux->sp_win_size) {
            aux->tls_page_base = 0ULL; // already covered by direct stack window
        } else {
            b_memcpy(aux->tls_page, reinterpret_cast<const void*>(static_cast<uintptr_t>(tlsPage)), 4096u);
            aux->tls_page_base = tlsPage;
        }
    } else {
        aux->tls_page_base = 0ULL;
    }
}

static inline void guestCommitSpWin(HybridSpscAux* aux, uint64_t newSp) {
    if (!aux || aux->sp_dirty == 0u) return;
    const uint64_t winLo = aux->sp_page_base;
    const uint32_t winSz = aux->sp_win_size;
    aux->sp_dirty = 0u;
    if (winLo < 0x100000ULL || winSz < 4096u || winSz > kHybridSpWinCap) return;
    const uint64_t winHi = winLo + winSz;
    // Write back live stack region [max(winLo, newSp & ~15) .. winHi) directly (0 syscalls, <150ns!)
    uint64_t wbLo = (newSp >= winLo && newSp < winHi) ? (newSp & ~15ULL) : winLo;
    if (wbLo < winHi) {
        b_memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(wbLo)),
                 aux->sp_page + (wbLo - winLo),
                 static_cast<size_t>(winHi - wbLo));
    }
}

static void guestServiceSlowRead(HybridSpscAux* aux, int32_t selfPid, uint32_t reqSeq) {
    uint64_t va = aux->read_va;
    uint32_t len = aux->read_len;
    uint32_t ok = 0u;
    if (va >= 0x10000ULL && len >= 1u && len <= 8u) {
        uint64_t pageBase = va & ~4095ULL;
        uint32_t pageOff = static_cast<uint32_t>(va & 4095ULL);
        if (pageOff + len <= 4096u && guestSafeReadBytes(selfPid, pageBase, aux->read_page, 4096u)) {
            ok = 1u;
        } else if (guestSafeReadBytes(selfPid, va, aux->read_page, len)) {
            ok = 2u;
        }
    }
    __atomic_store_n(&aux->read_ok, ok, __ATOMIC_RELAXED);
    __atomic_store_n(&aux->read_resp_seq, reqSeq, __ATOMIC_RELEASE);
    if (__atomic_load_n(&aux->host_wait_read, __ATOMIC_ACQUIRE) != 0u) {
        g_api->raw_syscall(__NR_futex, reinterpret_cast<long>(&aux->read_resp_seq),
                           kFutexWake, 1, 0, 0, 0);
    }
}

static bool guestCommitPendingWrites(HybridSpscAux* aux, int32_t selfPid) {
    if (!aux) return true;
    uint32_t n = __atomic_load_n(&aux->write_count, __ATOMIC_ACQUIRE);
    if (n == 0u) return true;
    if (n > kHybridMaxPendingWrites || selfPid <= 0 || !g_api || !g_api->raw_syscall) {
        aux->write_count = 0u;
        return false;
    }
    // Fast path: writes targeting the calling thread's own live stack page need ZERO syscalls!
    // Non-stack writes are batched via self process_vm_writev (fault-safe on EFAULT, 0 EPERM).
    const uint64_t spBase = aux->sp_page_base;
    const uint64_t spEnd = spBase + aux->sp_win_size;
    k_iovec loc[32];
    k_iovec rem[32];
    uint32_t batch = 0u;
    long total = 0;
    auto flushBatch = [&]() -> bool {
        if (batch == 0u) return true;
        long nw = g_api->raw_syscall(__NR_process_vm_writev, selfPid,
                                     reinterpret_cast<long>(loc), static_cast<long>(batch),
                                     reinterpret_cast<long>(rem), static_cast<long>(batch), 0);
        bool ok = (nw == total);
        batch = 0u;
        total = 0;
        return ok;
    };
    for (uint32_t i = 0u; i < n; ++i) {
        auto& pw = aux->writes[i];
        if (pw.va < 0x10000ULL || (pw.sz != 1u && pw.sz != 2u && pw.sz != 4u && pw.sz != 8u)) {
            aux->write_count = 0u;
            return false;
        }
        if (spBase != 0ULL && pw.va >= spBase && pw.va + pw.sz <= spEnd) {
            if (!flushBatch()) { aux->write_count = 0u; return false; }
            b_memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(pw.va)), &pw.val, pw.sz);
            continue;
        }
        loc[batch].iov_base = &pw.val;
        loc[batch].iov_len = pw.sz;
        rem[batch].iov_base = reinterpret_cast<void*>(static_cast<uintptr_t>(pw.va));
        rem[batch].iov_len = pw.sz;
        total += static_cast<long>(pw.sz);
        if (++batch == 32u) {
            if (!flushBatch()) { aux->write_count = 0u; return false; }
        }
    }
    if (!flushBatch()) {
        aux->write_count = 0u;
        return false;
    }
    aux->write_count = 0u;
    return true;
}

// Lock-free per-call SPSC slot lease (zero gettid syscall, zero slot leaks across 100+ threads!)
static int32_t acquireSpscLease(uint64_t tp) {
    uint32_t cnt = __atomic_load_n(&g_spsc_slot_count, __ATOMIC_ACQUIRE);
    if (cnt == 0u) return -1;
    uint32_t start = static_cast<uint32_t>((tp >> 6) ^ (tp >> 12)) % cnt;
    for (uint32_t i = 0; i < cnt; ++i) {
        uint32_t idx = (start + i) % cnt;
        HybridSpscSlot* sl = getSpscSlotPtr(idx);
        if (!sl) continue;
        if (__atomic_load_n(&sl->owner_tid, __ATOMIC_RELAXED) != 0u) continue;
        if (__atomic_load_n(&sl->req_seq, __ATOMIC_ACQUIRE) !=
            __atomic_load_n(&sl->resp_seq, __ATOMIC_ACQUIRE)) continue;
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&sl->owner_tid, &expected, 1u, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            if (auto* db = getSpscDoorbell()) {
                __atomic_fetch_or(&db->active_slots, (1u << idx), __ATOMIC_RELEASE);
            }
            return static_cast<int32_t>(idx);
        }
    }
    return -1;
}

static void releaseSpscLease(int32_t slotIdx, bool roundTripOk) {
    if (slotIdx < 0) return;
    HybridSpscSlot* sl = getSpscSlotPtr(static_cast<uint32_t>(slotIdx));
    if (!sl) return;
    if (roundTripOk ||
        __atomic_load_n(&sl->req_seq, __ATOMIC_ACQUIRE) ==
        __atomic_load_n(&sl->resp_seq, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&sl->owner_tid, 0u, __ATOMIC_RELEASE);
    }
}

static bool spscRoundTrip(HybridSpscSlot* sl, uint32_t slotIdx, HybridSpscAux* aux, int32_t selfPid) {
    HybridSpscDoorbell* db = getSpscDoorbell();
    if (!db || !sl) return false;
    uint32_t lastReadSeq = aux ? __atomic_load_n(&aux->read_req_seq, __ATOMIC_RELAXED) : 0u;
    uint32_t nextSeq = __atomic_load_n(&sl->req_seq, __ATOMIC_RELAXED) + 1u;
    sl->status = kHybridStPending;
    __atomic_store_n(&sl->req_seq, nextSeq, __ATOMIC_RELEASE);
    __atomic_fetch_or(&db->pending_mask, (1u << slotIdx), __ATOMIC_RELEASE);
    if (__atomic_load_n(&db->host_sleeping, __ATOMIC_ACQUIRE) != 0u) {
        g_api->raw_syscall(__NR_futex, reinterpret_cast<long>(&db->pending_mask),
                           kFutexWake, 1, 0, 0, 0);
    }
    __atomic_fetch_add(&g_prof_spsc_calls, 1ULL, __ATOMIC_RELAXED);
    for (int spin = 0; spin < 16384; ++spin) {
        if (__atomic_load_n(&sl->resp_seq, __ATOMIC_ACQUIRE) == nextSeq) {
            __atomic_fetch_add(&g_prof_spsc_spin_hits, 1ULL, __ATOMIC_RELAXED);
            return true;
        }
        if (aux) {
            uint32_t rseq = __atomic_load_n(&aux->read_req_seq, __ATOMIC_ACQUIRE);
            if (rseq != lastReadSeq) {
                lastReadSeq = rseq;
                guestServiceSlowRead(aux, selfPid, rseq);
                spin = 0; // active Wasm execution: stay spin-hot for next read or final reply
                continue;
            }
        }
        __asm__ volatile("yield" ::: "memory");
    }
    __atomic_store_n(&sl->guest_sleeping, 1u, __ATOMIC_RELEASE);
    struct { long tv_sec; long tv_nsec; } ts = { 2, 0 }; // 2s guard timeout
    bool ok = true;
    while (true) {
        uint32_t curWake = __atomic_load_n(&sl->wake_seq, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&sl->resp_seq, __ATOMIC_ACQUIRE) == nextSeq) {
            break;
        }
        if (aux) {
            uint32_t rseq = __atomic_load_n(&aux->read_req_seq, __ATOMIC_ACQUIRE);
            if (rseq != lastReadSeq) {
                lastReadSeq = rseq;
                guestServiceSlowRead(aux, selfPid, rseq);
                // Brief spin after servicing a slow read before returning to futex_wait
                bool done = false;
                for (int s2 = 0; s2 < 512; ++s2) {
                    if (__atomic_load_n(&sl->resp_seq, __ATOMIC_ACQUIRE) == nextSeq) {
                        done = true;
                        break;
                    }
                    uint32_t rseq2 = __atomic_load_n(&aux->read_req_seq, __ATOMIC_ACQUIRE);
                    if (rseq2 != lastReadSeq) {
                        lastReadSeq = rseq2;
                        guestServiceSlowRead(aux, selfPid, rseq2);
                        s2 = 0;
                        continue;
                    }
                    __asm__ volatile("yield" ::: "memory");
                }
                if (done) break;
                continue;
            }
        }
        long wr = g_api->raw_syscall(__NR_futex, reinterpret_cast<long>(&sl->wake_seq),
                                     kFutexWait, static_cast<long>(curWake),
                                     reinterpret_cast<long>(&ts), 0, 0);
        if (wr == -110 /* ETIMEDOUT */) {
            ok = false;
            break;
        }
    }
    __atomic_store_n(&sl->guest_sleeping, 0u, __ATOMIC_RELEASE);
    return ok;
}

static bool ensureRpcConnected() {
    int st = __atomic_load_n(&g_rpc_state, __ATOMIC_ACQUIRE);
    if (st != 0) return st > 0;
    lock_acquire(&g_rpc_lock);
    st = __atomic_load_n(&g_rpc_state, __ATOMIC_ACQUIRE);
    if (st != 0) {
        lock_release(&g_rpc_lock);
        return st > 0;
    }
    if (!g_api || !g_api->rpc_sock_path || !g_api->rpc_sock_path[0] || !g_api->get_arena) {
        __atomic_store_n(&g_rpc_state, -1, __ATOMIC_RELEASE);
        lock_release(&g_rpc_lock);
        return false;
    }
    if (g_api->get_arena(&g_arena_fd, &g_arena_base, &g_arena_size) != 0 ||
        g_arena_fd < 0 || !g_arena_base || g_arena_size < kHybridRpcArenaDataOff) {
        __atomic_store_n(&g_rpc_state, -1, __ATOMIC_RELEASE);
        lock_release(&g_rpc_lock);
        return false;
    }
    long sfd = g_api->raw_syscall(__NR_socket, 1 /* AF_UNIX */,
                                  1 | 0x80000 /* SOCK_STREAM|SOCK_CLOEXEC */, 0, 0, 0, 0);
    if (sfd < 0) {
        __atomic_store_n(&g_rpc_state, -1, __ATOMIC_RELEASE);
        lock_release(&g_rpc_lock);
        return false;
    }
    k_sockaddr_un addr;
    b_memset(&addr, 0, sizeof(addr));
    addr.sun_family = 1; // AF_UNIX
    size_t plen = b_strlen(g_api->rpc_sock_path);
    if (plen >= sizeof(addr.sun_path)) plen = sizeof(addr.sun_path) - 1;
    b_memcpy(addr.sun_path, g_api->rpc_sock_path, plen);
    if (g_api->raw_syscall(__NR_connect, sfd, reinterpret_cast<long>(&addr),
                           static_cast<long>(2 + plen + 1), 0, 0, 0) < 0) {
        g_api->raw_syscall(__NR_close, sfd, 0, 0, 0, 0, 0);
        __atomic_store_n(&g_rpc_state, -1, __ATOMIC_RELEASE);
        lock_release(&g_rpc_lock);
        return false;
    }

    auto* hdr = reinterpret_cast<HybridRpcHeader*>(g_arena_base);
    b_memset(hdr, 0, sizeof(*hdr));
    hdr->magic = kHybridRpcMagic;
    hdr->version = kHybridRpcVersion;
    hdr->arena_guest_base = g_arena_base;

    HybridRpcHello hello;
    b_memset(&hello, 0, sizeof(hello));
    hello.magic = kHybridRpcMagic;
    hello.version = kHybridRpcVersion;
    hello.pid = static_cast<int32_t>(g_api->raw_syscall(__NR_getpid, 0, 0, 0, 0, 0, 0));
    g_rpc_self_pid = hello.pid;
    hello.flags = ((g_arena_base & 0xFFFFFFFFULL) == 0ULL && g_arena_size >= (1ULL << 30)) ? 1u : 0u;
    hello.arena_bytes = static_cast<uint64_t>(g_arena_size);
    hello.arena_guest_base = g_arena_base;
    long cfd = g_api->raw_syscall(__NR_openat, -100, reinterpret_cast<long>("/proc/self/comm"),
                                  0x80000, 0, 0, 0);
    if (cfd >= 0) {
        long nr = g_api->raw_syscall(__NR_read, cfd, reinterpret_cast<long>(hello.comm), 31, 0, 0, 0);
        g_api->raw_syscall(__NR_close, cfd, 0, 0, 0, 0, 0);
        if (nr > 0) {
            hello.comm[nr] = '\0';
            while (nr > 0 && (hello.comm[nr - 1] == '\n' || hello.comm[nr - 1] == '\r')) {
                hello.comm[--nr] = '\0';
            }
        }
    }

    // Send hello + SCM_RIGHTS(g_arena_fd)
    k_iovec iov = { &hello, sizeof(hello) };
    alignas(8) uint8_t cbuf[32];
    b_memset(cbuf, 0, sizeof(cbuf));
    auto* cmsg = reinterpret_cast<k_cmsghdr*>(cbuf);
    cmsg->cmsg_len = sizeof(k_cmsghdr) + sizeof(int32_t);
    cmsg->cmsg_level = 1; // SOL_SOCKET
    cmsg->cmsg_type = 1;  // SCM_RIGHTS
    int32_t passFd = g_arena_fd;
    b_memcpy(cbuf + sizeof(k_cmsghdr), &passFd, sizeof(passFd));

    k_msghdr msg;
    b_memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = 24; // CMSG_SPACE(sizeof(int)) on 64-bit

    long sent = g_api->raw_syscall(__NR_sendmsg, sfd, reinterpret_cast<long>(&msg),
                                   0x4000 /* MSG_NOSIGNAL */, 0, 0, 0);
    HybridRpcHelloReply reply;
    b_memset(&reply, 0, sizeof(reply));
    long rcv = (sent == static_cast<long>(sizeof(hello)))
        ? g_api->raw_syscall(__NR_read, sfd, reinterpret_cast<long>(&reply),
                             sizeof(reply), 0, 0, 0)
        : -1;
    if (rcv != static_cast<long>(sizeof(reply)) || reply.magic != kHybridRpcMagic) {
        g_api->raw_syscall(__NR_close, sfd, 0, 0, 0, 0, 0);
        __atomic_store_n(&g_rpc_state, -1, __ATOMIC_RELEASE);
        lock_release(&g_rpc_lock);
        return false;
    }
    g_rpc_sock = static_cast<int>(sfd);
    g_fort_ready = reply.fort_ready;
    g_l2b_ready = reply.l2b_ready;
    if (reply.spsc_slots_off >= kHybridRpcArenaDataOff &&
        reply.spsc_slot_count > 0u &&
        reply.spsc_slot_count <= kHybridRpcSpscSlotCount &&
        g_arena_size >= kHybridRpcCtrlMapBytes) {
        g_spsc_slots_off = reply.spsc_slots_off;
        __atomic_store_n(&g_spsc_slot_count, reply.spsc_slot_count, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_rpc_state, 1, __ATOMIC_RELEASE);
    lock_release(&g_rpc_lock);
    return true;
}

static bool rpcRoundTrip(HybridRpcHeader* hdr) {
    uint32_t nextSeq = __atomic_load_n(&hdr->req_seq, __ATOMIC_RELAXED) + 1u;
    hdr->status = kHybridStPending;
    __atomic_store_n(&hdr->req_seq, nextSeq, __ATOMIC_RELEASE);
    if (auto* db = getSpscDoorbell()) {
        __atomic_fetch_or(&db->pending_mask, kHybridDoorbellLegacyBit, __ATOMIC_RELEASE);
        if (__atomic_load_n(&db->host_sleeping, __ATOMIC_ACQUIRE) != 0u) {
            g_api->raw_syscall(__NR_futex, reinterpret_cast<long>(&db->pending_mask),
                               kFutexWake, 1, 0, 0, 0);
        }
    } else {
        g_api->raw_syscall(__NR_futex, reinterpret_cast<long>(&hdr->req_seq),
                           kFutexWake, 1, 0, 0, 0);
    }
    // Spin briefly (~512 iters) then futex wait for low-latency completion
    for (int spin = 0; spin < 512; ++spin) {
        if (__atomic_load_n(&hdr->resp_seq, __ATOMIC_ACQUIRE) == nextSeq) return true;
        __asm__ volatile("yield" ::: "memory");
    }
    struct { long tv_sec; long tv_nsec; } ts = { 2, 0 }; // 2s guard timeout
    while (__atomic_load_n(&hdr->resp_seq, __ATOMIC_ACQUIRE) != nextSeq) {
        long wr = g_api->raw_syscall(__NR_futex, reinterpret_cast<long>(&hdr->resp_seq),
                                     kFutexWait, static_cast<long>(nextSeq - 1u),
                                     reinterpret_cast<long>(&ts), 0, 0);
        if (wr == -110 /* ETIMEDOUT */) return false;
    }
    return true;
}

static bool tryExecL2bWasm(uint32_t symId, HybridGuestRegs* regs) {
    if (!ensureRpcConnected() || !g_fort_ready || !g_l2b_ready) return false;
    lock_acquire(&g_rpc_lock);
    auto* hdr = reinterpret_cast<HybridRpcHeader*>(g_arena_base);
    uint8_t* scratch = reinterpret_cast<uint8_t*>(g_arena_base + kHybridRpcScratchOff);

    hdr->cmd = kHybridCmdExecL2bWasm;
    hdr->sym_id = symId;
    hdr->func_pc = regs->pc;
    for (int i = 0; i < 8; ++i) hdr->args[i] = regs->x[i];

    // Stage pointer arguments into memfd scratch (or zero-copy if already in arena).
    bool ok = false;
    uint8_t* outDst = nullptr;
    uint32_t outCap = 0;
    uint32_t outOff = 0;

    if (symId == kL2bSymCrc32 || symId == kL2bSymAdler32) {
        // (u32 init, const u8* buf, u32 len) -> u32
        uint32_t len = static_cast<uint32_t>(regs->x[2]);
        const uint8_t* buf = reinterpret_cast<const uint8_t*>(regs->x[1]);
        if (buf == nullptr || len == 0) {
            hdr->args[1] = 0;
            hdr->args[2] = 0;
            ok = true;
        } else if (len <= kHybridRpcScratchCap) {
            if (regs->x[1] >= g_arena_base && regs->x[1] + len <= g_arena_base + g_arena_size) {
                hdr->args[1] = regs->x[1] - g_arena_base;
            } else {
                b_memcpy(scratch, buf, len);
                hdr->args[1] = kHybridRpcScratchOff;
            }
            hdr->args[2] = len;
            ok = true;
        }
    } else if (symId == kL2bSymXxh64 || symId == kL2bSymXxh32 || symId == kL2bSymFnv1a64) {
        // (const u8* buf, u64 len, u64 seed) -> u64/u32
        uint64_t len = regs->x[1];
        const uint8_t* buf = reinterpret_cast<const uint8_t*>(regs->x[0]);
        if (len <= kHybridRpcScratchCap) {
            if (len == 0 || !buf) {
                hdr->args[0] = kHybridRpcScratchOff;
            } else if (regs->x[0] >= g_arena_base && regs->x[0] + len <= g_arena_base + g_arena_size) {
                hdr->args[0] = regs->x[0] - g_arena_base;
            } else {
                b_memcpy(scratch, buf, static_cast<size_t>(len));
                hdr->args[0] = kHybridRpcScratchOff;
            }
            hdr->args[1] = len;
            hdr->args[2] = regs->x[2];
            ok = true;
        }
    } else if (symId == kL2bSymLz4Decompress) {
        // LZ4_decompress_safe(const char* src, char* dst, int compSize, int maxDstSize) -> int
        int32_t srcSize = static_cast<int32_t>(regs->x[2]);
        int32_t dstCap = static_cast<int32_t>(regs->x[3]);
        if (srcSize >= 0 && dstCap >= 0 &&
            static_cast<uint64_t>(srcSize) + static_cast<uint64_t>(dstCap) + 64ULL <= kHybridRpcScratchCap) {
            uint32_t srcOff = kHybridRpcScratchOff;
            uint32_t dstOff = kHybridRpcScratchOff + ((static_cast<uint32_t>(srcSize) + 15u) & ~15u);
            if (srcSize > 0) b_memcpy(scratch, reinterpret_cast<const void*>(regs->x[0]), static_cast<size_t>(srcSize));
            hdr->args[0] = srcOff;
            hdr->args[1] = dstOff;
            hdr->args[2] = static_cast<uint64_t>(srcSize);
            hdr->args[3] = static_cast<uint64_t>(dstCap);
            outDst = reinterpret_cast<uint8_t*>(regs->x[1]);
            outCap = static_cast<uint32_t>(dstCap);
            outOff = dstOff;
            ok = true;
        }
    } else if (symId == kL2bSymBenchShaMix) {
        // (u8* buf, u32 len, u32 rounds) -> u64
        uint32_t len = static_cast<uint32_t>(regs->x[1]);
        if (len <= kHybridRpcScratchCap && regs->x[0]) {
            if (regs->x[0] >= g_arena_base && regs->x[0] + len <= g_arena_base + g_arena_size) {
                hdr->args[0] = regs->x[0] - g_arena_base;
            } else {
                b_memcpy(scratch, reinterpret_cast<const void*>(regs->x[0]), len);
                hdr->args[0] = kHybridRpcScratchOff;
            }
            hdr->args[1] = len;
            hdr->args[2] = regs->x[2];
            ok = true;
        }
    }

    bool done = false;
    if (ok && rpcRoundTrip(hdr) && hdr->status == kHybridStOk) {
        if (outDst && outCap > 0) {
            int32_t produced = static_cast<int32_t>(hdr->ret_val);
            if (produced > 0) {
                uint32_t cp = static_cast<uint32_t>(produced) < outCap ? static_cast<uint32_t>(produced) : outCap;
                b_memcpy(outDst, reinterpret_cast<const void*>(g_arena_base + outOff), cp);
            }
        }
        regs->x[0] = hdr->ret_val;
        regs->pc = regs->x[30]; // return to caller
        done = true;
    }
    lock_release(&g_rpc_lock);
    return done;
}

static bool pathEndsWithIgnoreCase(const char* s, const char* suf) {
    if (!s || !suf) return false;
    size_t sl = 0, fl = 0;
    while (s[sl]) ++sl;
    while (suf[fl]) ++fl;
    if (sl < fl) return false;
    for (size_t i = 0; i < fl; ++i) {
        char a = s[sl - fl + i];
        char b = suf[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + ('a' - 'A'));
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + ('a' - 'A'));
        if (a != b) return false;
    }
    return true;
}

static bool pathHasSubstring(const char* s, const char* needle) {
    if (!s || !needle || !needle[0]) return false;
    for (size_t i = 0; s[i]; ++i) {
        size_t j = 0;
        while (needle[j] && s[i + j] == needle[j]) ++j;
        if (!needle[j]) return true;
    }
    return false;
}

static void maybeMountAotForRange_impl(const hybrid_exec_range* range) {
    if (!range || !g_fort_ready || !g_arena_base || g_arena_size < 0x400000ULL) return;
    if (range->lo < g_arena_base + 0x400000ULL || range->hi > g_arena_base + g_arena_size ||
        range->hi <= range->lo) {
        return;
    }
    // Only allow .odex FORT Wasm AOT for the synthetic benchmark package (org.svbox.bench).
    // Real apps run Java in signed native libart.so (verify mode); never mount unsigned app base.odex
    // in FORT Wasm AOT (avoids libart.so->odex SIGSEGV storms & ART implicit-null-check mismatches).
    const bool isBenchOdex = (range->path[0] && pathHasSubstring(range->path, "/org.svbox.bench") &&
                              pathEndsWithIgnoreCase(range->path, ".odex"));
    if (range->path[0] && !isBenchOdex &&
        (pathEndsWithIgnoreCase(range->path, ".odex") ||
         pathEndsWithIgnoreCase(range->path, ".oat") ||
         pathEndsWithIgnoreCase(range->path, ".vdex") ||
         pathEndsWithIgnoreCase(range->path, ".art"))) {
        return;
    }
    // Compute a fast content+length fingerprint so in-place decrypted .so ranges (e.g. packed
    // Unity libil2cpp.so transitioning from encrypted mmap -> RWX decrypt -> RX mprotect)
    // automatically re-probe once plaintext bytes appear in memory!
    const uint64_t segLen = range->hi - range->lo;
    uint64_t fp = segLen * 0x9e3779b97f4a7c15ULL;
    const auto* codeBytes = reinterpret_cast<const uint8_t*>(range->lo);
    size_t headN = (segLen >= 64ULL) ? 64u : static_cast<size_t>(segLen);
    fp ^= fnv1a_bytes(codeBytes, headN);
    if (segLen >= 4096ULL) {
        fp ^= fnv1a_bytes(codeBytes + ((segLen >> 1) & ~63ULL), 64u) * 0xbf58476d1ce4e5b9ULL;
    }
    if (fp == 0ULL) fp = 1ULL;

    // Lock-free quick check if this exec range (with identical content fingerprint) was already probed
    uint32_t pn = __atomic_load_n(&g_aot_probed_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < pn; ++i) {
        if (g_aot_probed_ranges[i] == range->lo &&
            __atomic_load_n(&g_aot_probed_fps[i], __ATOMIC_ACQUIRE) == fp) {
            return;
        }
    }
    lock_acquire(&g_aot_lock);
    // If already mounted at this exact range_lo, never re-mount
    for (uint32_t i = 0; i < g_aot_lib_count; ++i) {
        if (g_aot_libs[i].range_lo == range->lo && g_aot_libs[i].entry_count > 0u) {
            lock_release(&g_aot_lock);
            return;
        }
    }
    int existingSlot = -1;
    for (uint32_t i = 0; i < g_aot_probed_count; ++i) {
        if (g_aot_probed_ranges[i] == range->lo) {
            if (g_aot_probed_fps[i] == fp) {
                lock_release(&g_aot_lock);
                return;
            }
            existingSlot = static_cast<int>(i);
            break;
        }
    }
    if (existingSlot >= 0) {
        __atomic_store_n(&g_aot_probed_fps[existingSlot], fp, __ATOMIC_RELEASE);
    } else if (g_aot_probed_count < kMaxAotProbed) {
        uint32_t idx = g_aot_probed_count;
        g_aot_probed_ranges[idx] = range->lo;
        g_aot_probed_fps[idx] = fp;
        __atomic_store_n(&g_aot_probed_count, idx + 1u, __ATOMIC_RELEASE);
    }
    lock_release(&g_aot_lock);

    // Determine exact ELF load base (so_base) matching wasm_aot_compiler relOff = va - minLoadVaddr
    uint64_t soBase = (range->elf_base >= 0x10000ULL && range->elf_base <= range->lo)
                          ? range->elf_base : range->lo;
    bool isAppSo = (range->path[0] && pathHasSubstring(range->path, "/data/app/") &&
                    pathEndsWithIgnoreCase(range->path, ".so"));
    bool isLargeUnpacked = (segLen >= 262144ULL &&
                            (!range->path[0] ||
                             range->path[0] == '<' ||
                             pathHasSubstring(range->path, "/data/") ||
                             pathEndsWithIgnoreCase(range->path, ".so")));
    bool allowSnap = (isAppSo && segLen >= 65536ULL) || isLargeUnpacked;

    lock_acquire(&g_rpc_lock);
    auto* hdr = reinterpret_cast<HybridRpcHeader*>(g_arena_base);
    uint32_t plen = 0u;
    if (range->path[0]) {
        while (plen < 255u && range->path[plen]) ++plen;
        b_memcpy(reinterpret_cast<void*>(g_arena_base + kHybridRpcCodeBufOff), range->path, plen + 1u);
    }
    hdr->cmd = kHybridCmdMountAotLib;
    hdr->range_lo = range->lo;
    hdr->range_hi = range->hi;
    hdr->arena_guest_base = g_arena_base;
    hdr->code_len = plen;
    hdr->args[0] = soBase;
    hdr->args[1] = allowSnap ? 1ULL : 0ULL;
    hdr->args[2] = 0ULL; // startOffset = 0 (first page)
    hdr->args[3] = 0ULL;
    hdr->interp_calls_delta = 0ULL;

    uint32_t mountedLibId = 0u;
    uint32_t mountedCount = 0u;
    HybridAotMountEntry* localEntries = nullptr;
    uint64_t localBytes = 0ULL;
    if (rpcRoundTrip(hdr) && hdr->status == kHybridStOk && hdr->args[0] != 0ULL && hdr->args[1] > 0ULL) {
        mountedLibId = static_cast<uint32_t>(hdr->args[0]);
        uint32_t pageCount = static_cast<uint32_t>(hdr->args[1]);
        uint32_t totalCount = (hdr->args[2] >= pageCount && hdr->args[2] <= 2097152ULL)
                                  ? static_cast<uint32_t>(hdr->args[2]) : pageCount;
        if (hdr->args[3] >= 0x10000ULL && hdr->args[3] <= range->lo) {
            soBase = hdr->args[3];
        }
        uint64_t pageBytes = static_cast<uint64_t>(pageCount) * sizeof(HybridAotMountEntry);
        uint64_t totalBytes = static_cast<uint64_t>(totalCount) * sizeof(HybridAotMountEntry);
        uint64_t stateOff = (totalBytes + 15ULL) & ~15ULL;
        uint64_t skipBytes = static_cast<uint64_t>(kGuestChunkStateCap) * sizeof(uint16_t);
        uint64_t shiftBytes = static_cast<uint64_t>(kGuestChunkStateCap) * sizeof(uint8_t);
        if (pageBytes <= kHybridRpcScratchCap && totalBytes > 0ULL && g_api && g_api->raw_syscall) {
            uint64_t mapBytes = (stateOff + skipBytes + shiftBytes + 4095ULL) & ~4095ULL;
            long p = g_api->raw_syscall(__NR_mmap, 0, static_cast<long>(mapBytes),
                                        3 /* PROT_READ|PROT_WRITE */,
                                        0x22 /* MAP_PRIVATE|MAP_ANONYMOUS */, -1, 0);
            if (p > 0 && static_cast<uint64_t>(p) != ~0ULL) {
                localEntries = reinterpret_cast<HybridAotMountEntry*>(static_cast<uintptr_t>(p));
                localBytes = mapBytes;
                b_memcpy(localEntries, reinterpret_cast<const void*>(g_arena_base + kHybridRpcScratchOff), pageBytes);
                uint32_t received = pageCount;
                while (received < totalCount) {
                    hdr->cmd = kHybridCmdMountAotLib;
                    hdr->args[2] = received;
                    hdr->args[3] = mountedLibId;
                    if (!rpcRoundTrip(hdr) || hdr->status != kHybridStOk || hdr->args[1] == 0ULL) break;
                    uint32_t chunkCnt = static_cast<uint32_t>(hdr->args[1]);
                    if (received + chunkCnt > totalCount) chunkCnt = totalCount - received;
                    uint64_t chunkBytes = static_cast<uint64_t>(chunkCnt) * sizeof(HybridAotMountEntry);
                    if (chunkBytes > kHybridRpcScratchCap) break;
                    b_memcpy(localEntries + received,
                             reinterpret_cast<const void*>(g_arena_base + kHybridRpcScratchOff),
                             chunkBytes);
                    received += chunkCnt;
                }
                mountedCount = received;
            }
        }
    }
    lock_release(&g_rpc_lock);

    if (localEntries && mountedCount > 0u) {
        uint64_t stateOff = (static_cast<uint64_t>(mountedCount) * sizeof(HybridAotMountEntry) + 15ULL) & ~15ULL;
        uint64_t skipBytes = static_cast<uint64_t>(kGuestChunkStateCap) * sizeof(uint16_t);
        uint64_t shiftBytes = static_cast<uint64_t>(kGuestChunkStateCap) * sizeof(uint8_t);
        auto* baseBytes = reinterpret_cast<uint8_t*>(localEntries);
        uint16_t* chunkSkip = (stateOff + skipBytes + shiftBytes <= localBytes)
                                  ? reinterpret_cast<uint16_t*>(baseBytes + stateOff) : nullptr;
        uint8_t* chunkShift = chunkSkip ? (baseBytes + stateOff + skipBytes) : nullptr;
        lock_acquire(&g_aot_lock);
        if (g_aot_lib_count < kMaxGuestAotLibs) {
            GuestAotLib& slot = g_aot_libs[g_aot_lib_count];
            slot.range_lo = range->lo;
            slot.range_hi = range->hi;
            slot.so_base = soBase;
            slot.lib_id = mountedLibId;
            slot.entry_count = mountedCount;
            slot.entries = localEntries;
            slot.entries_bytes = localBytes;
            slot.chunk_skip = chunkSkip;
            slot.chunk_shift = chunkShift;
            slot.chunk_state_cap = chunkSkip ? kGuestChunkStateCap : 0u;
            __atomic_store_n(&g_aot_lib_count, g_aot_lib_count + 1u, __ATOMIC_RELEASE);
            bumpTrampCacheEpoch();
            localEntries = nullptr;
        }
        lock_release(&g_aot_lock);
        if (localEntries && g_api && g_api->raw_syscall) {
            g_api->raw_syscall(__NR_munmap, reinterpret_cast<long>(localEntries),
                               static_cast<long>(localBytes), 0, 0, 0, 0);
        }
    }
}

static bool hasMountedAotInRange_impl(uintptr_t lo, uintptr_t hi) {
    if (!g_fort_ready) return false;
    uint32_t nLibs = __atomic_load_n(&g_aot_lib_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < nLibs; ++i) {
        if (g_aot_libs[i].range_lo < hi && g_aot_libs[i].range_hi > lo &&
            g_aot_libs[i].entry_count > 0u) {
            return true;
        }
    }
    return false;
}

static bool lookupMountedAotEntry(uint64_t entryPc, bool requireKernel, uint32_t minSpan,
                                  GuestAotLib** outLib, uint32_t* outIdx) {
    uint32_t nLibs = __atomic_load_n(&g_aot_lib_count, __ATOMIC_ACQUIRE);
    if (nLibs == 0u) return false;

    GuestAotLib* hitLib = nullptr;
    for (uint32_t i = 0; i < nLibs; ++i) {
        if (entryPc >= g_aot_libs[i].range_lo && entryPc < g_aot_libs[i].range_hi) {
            hitLib = &g_aot_libs[i];
            break;
        }
    }
    if (!hitLib || !hitLib->entries || hitLib->entry_count == 0u || entryPc < hitLib->so_base) {
        return false;
    }
    uint64_t rel64 = entryPc - hitLib->so_base;
    if (rel64 >= 0x100000000ULL) return false;
    uint32_t rel = static_cast<uint32_t>(rel64);

    // O(log N) binary search in sorted HybridAotMountEntry[] (~15 ns!)
    uint32_t lo = 0u, hi = hitLib->entry_count;
    uint32_t foundIdx = ~0u;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        uint32_t mr = hitLib->entries[mid].rel_off;
        if (mr == rel) { foundIdx = mid; break; }
        if (mr < rel) lo = mid + 1u;
        else hi = mid;
    }
    if (foundIdx == ~0u) return false;

    uint16_t rawChunk = hitLib->entries[foundIdx].chunk_id;
    bool isKernel = (rawChunk & 0x8000u) != 0u;
    if (requireKernel && !isKernel) return false;

    uint16_t tableIdx = __atomic_load_n(&hitLib->entries[foundIdx].table_idx, __ATOMIC_ACQUIRE);
    if (tableIdx == 0xFFFFu) return false; // previously demoted

    uint16_t chunkId = static_cast<uint16_t>(rawChunk & 0x7FFFu);
    if (chunkId < hitLib->chunk_state_cap && hitLib->chunk_skip) {
        uint16_t sk = __atomic_load_n(&hitLib->chunk_skip[chunkId], __ATOMIC_RELAXED);
        if (sk > 0u) {
            __atomic_store_n(&hitLib->chunk_skip[chunkId], static_cast<uint16_t>(sk - 1u), __ATOMIC_RELAXED);
            return false; // cold/unloaded chunk backoff: stay in MT-SB (~2ns, 0 SPSC overhead!)
        }
    }

    // Skip trivial leaf getters where in-process MT-SB (~20ns) beats SPSC (~660ns)
    if (minSpan > 0u && !isKernel && chunkId != 0u &&
        foundIdx + 1u < hitLib->entry_count) {
        uint32_t span = hitLib->entries[foundIdx + 1u].rel_off - rel;
        if (span <= minSpan) return false;
    }
    *outLib = hitLib;
    *outIdx = foundIdx;
    return true;
}

// Dynamic MT-SB / trampoline -> cross-process SPSC L3v2 promotion is gated off by default:
// Empirical Petit Planet 3D profiling proved Unity/IL2CPP functions side-exit on BL every 1-15us
// (< cross-process SPSC round-trip ~15-40us), so in-process MT-SB Wave 6 + verified .wcache AOT
// achieves higher FPS (10.35 vs 9.98 FPS) and 100% compatibility with GC/SDK coroutine stacks.
static constexpr bool kEnableDynamicMtsbL3v2 = false;

static uint32_t g_l3v2_promoted_count = 0u;
static uint32_t g_l3v2_total_submits = 0u;
static constexpr uint32_t kMaxL3v2Promotions = 384u;
static constexpr uint32_t kMaxL3v2TotalSubmits = 512u;

static inline void markHotSlotDeadLocked(uint32_t slotIdx, uint64_t pc) {
    if (g_hot_funcs[slotIdx].pc == pc) {
        uint8_t prev = g_hot_funcs[slotIdx].state;
        g_hot_funcs[slotIdx].state = 3u;
        if (prev == 1u || prev == 2u || prev == 4u) {
            uint32_t cur = __atomic_load_n(&g_l3v2_promoted_count, __ATOMIC_RELAXED);
            if (cur > 0u) __atomic_fetch_sub(&g_l3v2_promoted_count, 1u, __ATOMIC_RELAXED);
        }
    }
}

// Lock-free 4-way probe in g_hot_funcs[] for Stage 3 L3v2 status:
// returns state (2/4=ready, 1=compiling, 3=unsupported/demoted, 0=not found)
static inline uint32_t probeHotFuncLockFree(uint64_t pc, uint32_t* outSlot = nullptr, uint64_t* outHash = nullptr) {
    uint32_t baseSlot = static_cast<uint32_t>((pc >> 2) ^ (pc >> 11) ^ (pc >> 20)) & (kHotSlots - 1u);
    for (uint32_t p = 0u; p < 4u; ++p) {
        uint32_t idx = (baseSlot + p) & (kHotSlots - 1u);
        uint64_t spc = __atomic_load_n(&g_hot_funcs[idx].pc, __ATOMIC_ACQUIRE);
        if (spc == pc) {
            if (outSlot) *outSlot = idx;
            if (outHash) *outHash = __atomic_load_n(&g_hot_funcs[idx].hash, __ATOMIC_RELAXED);
            return __atomic_load_n(&g_hot_funcs[idx].state, __ATOMIC_ACQUIRE);
        }
        if (spc == 0ULL) break;
    }
    return 0u;
}

// Wave 5 + Stage 3: Fast lock-free query for musttail h_chain_bl / h_chain_blr!
// Returns:
//   1 = live FORT L3v2 or AOT compute kernel ready to dispatch (exit musttail -> retarget)
//   2 = unloaded cold chunk or L3v2 async compiling (chain in MT-SB this call, re-check later)
//   0 = permanently not a live kernel (cache direct chain!)
static int isLiveAotKernel_impl(uint64_t targetPc) {
    if (!g_fort_ready) return 0;
    // Stage 3: Check dynamically promoted L3v2 SIMD128+mem1-stack functions FIRST!
    uint32_t l3st = probeHotFuncLockFree(targetPc);
    if (l3st == 2u || l3st == 4u) return 1;
    if (l3st == 1u) return 2;

    uint32_t nLibs = __atomic_load_n(&g_aot_lib_count, __ATOMIC_ACQUIRE);
    if (nLibs == 0u) return 0;
    GuestAotLib* hitLib = nullptr;
    for (uint32_t i = 0; i < nLibs; ++i) {
        if (targetPc >= g_aot_libs[i].range_lo && targetPc < g_aot_libs[i].range_hi) {
            hitLib = &g_aot_libs[i];
            break;
        }
    }
    if (!hitLib || !hitLib->entries || hitLib->entry_count == 0u || targetPc < hitLib->so_base) {
        return 0;
    }
    uint64_t rel64 = targetPc - hitLib->so_base;
    if (rel64 >= 0x100000000ULL) return 0;
    uint32_t rel = static_cast<uint32_t>(rel64);

    uint32_t lo = 0u, hi = hitLib->entry_count;
    uint32_t foundIdx = ~0u;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        uint32_t mr = hitLib->entries[mid].rel_off;
        if (mr == rel) { foundIdx = mid; break; }
        if (mr < rel) lo = mid + 1u;
        else hi = mid;
    }
    if (foundIdx == ~0u) return 0;

    uint16_t rawChunk = hitLib->entries[foundIdx].chunk_id;
    if ((rawChunk & 0x8000u) == 0u) return 0; // not a compute kernel -> stay permanently in MT-SB!
    uint16_t tableIdx = __atomic_load_n(&hitLib->entries[foundIdx].table_idx, __ATOMIC_ACQUIRE);
    if (tableIdx == 0xFFFFu) return 0; // demoted -> cache direct MT-SB chain permanently!

    uint16_t chunkId = static_cast<uint16_t>(rawChunk & 0x7FFFu);
    if (chunkId < hitLib->chunk_state_cap && hitLib->chunk_skip) {
        uint16_t sk = __atomic_load_n(&hitLib->chunk_skip[chunkId], __ATOMIC_RELAXED);
        if (sk > 0u) {
            __atomic_store_n(&hitLib->chunk_skip[chunkId], static_cast<uint16_t>(sk - 1u), __ATOMIC_RELAXED);
            return 2; // cold chunk backoff -> chain in MT-SB this call
        }
    }
    return 1;
}

static int execMountedAotEntry(HybridGuestRegs* regs, GuestAotLib* hitLib, uint32_t foundIdx) {
    const uint64_t entryPc = regs->pc;
    uint16_t chunkId = static_cast<uint16_t>(hitLib->entries[foundIdx].chunk_id & 0x7FFFu);
    uint16_t tableIdx = __atomic_load_n(&hitLib->entries[foundIdx].table_idx, __ATOMIC_ACQUIRE);
    if (tableIdx == 0xFFFFu) return 0;

    const uint64_t origSp = regs->sp;

    uint64_t curTpidr = 0ULL;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(curTpidr));

    int32_t spscIdx = acquireSpscLease(curTpidr);
    if (spscIdx < 0) return 0;

    HybridSpscSlot* sl = getSpscSlotPtr(static_cast<uint32_t>(spscIdx));
    HybridSpscAux* aux = getSpscAuxPtr(static_cast<uint32_t>(spscIdx));
    int32_t selfPid = g_rpc_self_pid;
    guestStageSpAndTls(aux, selfPid, origSp, curTpidr);

    sl->cmd = kHybridCmdExecAotFunc;
    sl->sym_id = hitLib->lib_id;
    sl->func_pc = entryPc;
    sl->func_hash = (static_cast<uint64_t>(chunkId) << 32) | static_cast<uint64_t>(tableIdx);
    sl->range_lo = hitLib->so_base;
    sl->range_hi = hitLib->range_hi;
    sl->arena_guest_base = g_arena_base;
    sl->interp_calls_delta = __atomic_exchange_n(&g_interp_calls_unsynced, 0ULL, __ATOMIC_RELAXED);
    sl->regs = *regs;
    sl->regs.tpidr_el0 = curTpidr;

    int result = 0;
    bool rtOk = spscRoundTrip(sl, static_cast<uint32_t>(spscIdx), aux, selfPid);
    if (rtOk) {
        if (sl->status == kHybridStPending) {
            // Chunk is unloaded or preloading on worker idle time -> exponentially back off guest probes
            // so cold chunks stay 100% in-process in MT-SB (~2ns) without flooding SPSC!
            // Exception: Hot-Chunk 0 compute kernels (isKernel) retry on the very next call so long-running
            // kernels don't miss FORT AOT for 16 calls after Chunk 0 finishes preloading (~100ms).
            const bool isKernel = (hitLib->entries[foundIdx].chunk_id & 0x8000u) != 0u;
            if (!(chunkId == 0u && isKernel) &&
                chunkId < hitLib->chunk_state_cap && hitLib->chunk_skip && hitLib->chunk_shift) {
                uint8_t sh = __atomic_load_n(&hitLib->chunk_shift[chunkId], __ATOMIC_RELAXED);
                // Mega-libs (>64 chunks, e.g. libil2cpp.so) use deeper backoff (16..512) for cold non-0 chunks
                // to avoid flooding SPSC/loadMs during gameplay, while small/medium libs & Chunk 0 stay snappy!
                uint8_t maxSh = (chunkId == 0u) ? 0u : ((hitLib->chunk_state_cap > 64u) ? 5u : 2u);
                uint16_t nextSkip = static_cast<uint16_t>(16u << (sh > maxSh ? maxSh : sh));
                if (sh < maxSh) {
                    __atomic_store_n(&hitLib->chunk_shift[chunkId], static_cast<uint8_t>(sh + 1u), __ATOMIC_RELAXED);
                }
                __atomic_store_n(&hitLib->chunk_skip[chunkId], nextSkip, __ATOMIC_RELEASE);
            }
            releaseSpscLease(spscIdx, true);
            return 0;
        }
        if (chunkId < hitLib->chunk_state_cap && hitLib->chunk_skip && hitLib->chunk_shift) {
            if (__atomic_load_n(&hitLib->chunk_shift[chunkId], __ATOMIC_RELAXED) != 0u) {
                __atomic_store_n(&hitLib->chunk_shift[chunkId], 0u, __ATOMIC_RELAXED);
                __atomic_store_n(&hitLib->chunk_skip[chunkId], 0u, __ATOMIC_RELEASE);
            }
        }
        __atomic_fetch_add(&g_prof_aot_calls, 1ULL, __ATOMIC_RELAXED);
        if (sl->status == kHybridStOk ||
            (sl->status == kHybridStNativeCall && sl->regs.pc != entryPc)) {
            if (guestCommitPendingWrites(aux, selfPid)) {
                guestCommitSpWin(aux, sl->regs.sp);
                *regs = sl->regs;
                if ((regs->pc >> 48) != 0ULL) regs->pc &= 0x0000FFFFFFFFFFFFULL;
                result = (sl->status == kHybridStOk) ? 1 : 2;
                if (result == 1) {
                    __atomic_fetch_add(&g_prof_aot_ok, 1ULL, __ATOMIC_RELAXED);
                }
                if (sl->regs.pause_flag == 2u ||
                    (result == 2 && regs->pc > entryPc && regs->pc <= entryPc + 32ULL)) {
                    // Adaptive demotion: heavy out-of-arena slow-mem (>16 sub-RPCs) or immediate wrapper bailout
                    __atomic_store_n(&hitLib->entries[foundIdx].table_idx, static_cast<uint16_t>(0xFFFFu), __ATOMIC_RELEASE);
                }
            }
        } else if (sl->status == kHybridStUnsupported ||
                   (sl->status == kHybridStNativeCall && sl->regs.pc == entryPc)) {
            __atomic_store_n(&hitLib->entries[foundIdx].table_idx, static_cast<uint16_t>(0xFFFFu), __ATOMIC_RELEASE);
        }
    } else if (chunkId < hitLib->chunk_state_cap && hitLib->chunk_skip) {
        // SPSC timeout safety: back off this chunk so a stall never cascades
        __atomic_store_n(&hitLib->chunk_skip[chunkId], 256u, __ATOMIC_RELEASE);
    }
    releaseSpscLease(spscIdx, rtOk);
    return result;
}

// Fast lock-free lookup + SPSC execution of precompiled Phase 4/5 PIC Wasm AOT function!
// Returns: 0 = not in AOT / skipped, 1 = completed (RET), 2 = partial progress (side-exit at regs->pc)
static int tryExecMountedAot(HybridGuestRegs* regs, const hybrid_exec_range* range) {
    if (!range) return 0;
    maybeMountAotForRange_impl(range);
    GuestAotLib* hitLib = nullptr;
    uint32_t foundIdx = 0u;
    if (!lookupMountedAotEntry(regs->pc, false, 96u, &hitLib, &foundIdx)) return 0;
    return execMountedAotEntry(regs, hitLib, foundIdx);
}

// Execute an already-compiled Stage 3 L3v2 function over lock-free SPSC with 12 KiB mem1 stack window!
static int execReadyL3v2Slot(HybridGuestRegs* regs, uint32_t slotIdx, uint64_t fhash,
                             const hybrid_exec_range* range) {
    if (!regs || !range || !fhash) return 0;
    const uint64_t entryPc = regs->pc;
    const uint64_t origSp = regs->sp;
    uint64_t curTpidr = 0ULL;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(curTpidr));

    int32_t spscIdx = acquireSpscLease(curTpidr);
    if (spscIdx < 0) return 0;

    HybridSpscSlot* sl = getSpscSlotPtr(static_cast<uint32_t>(spscIdx));
    HybridSpscAux* aux = getSpscAuxPtr(static_cast<uint32_t>(spscIdx));
    int32_t selfPid = g_rpc_self_pid;
    guestStageSpAndTls(aux, selfPid, origSp, curTpidr, true);

    sl->cmd = kHybridCmdExecL3Dbt;
    sl->func_pc = entryPc;
    sl->func_hash = fhash;
    sl->range_lo = range->lo;
    sl->range_hi = range->hi;
    sl->arena_guest_base = g_arena_base;
    sl->interp_calls_delta = __atomic_exchange_n(&g_interp_calls_unsynced, 0ULL, __ATOMIC_RELAXED);
    sl->regs = *regs;
    sl->regs.tpidr_el0 = curTpidr;

    int result = 0;
    bool rtOk = spscRoundTrip(sl, static_cast<uint32_t>(spscIdx), aux, selfPid);
    if (rtOk) {
        if (sl->status == kHybridStOk ||
            (sl->status == kHybridStNativeCall && sl->regs.pc != entryPc)) {
            if (guestCommitPendingWrites(aux, selfPid)) {
                guestCommitSpWin(aux, sl->regs.sp);
                *regs = sl->regs;
                if ((regs->pc >> 48) != 0ULL) regs->pc &= 0x0000FFFFFFFFFFFFULL;
                result = (sl->status == kHybridStOk) ? 1 : 2;
                if (sl->regs.pause_flag == 2u ||
                    (result == 2 && regs->pc > entryPc && regs->pc <= entryPc + 24ULL)) {
                    lock_acquire(&g_hot_lock);
                    markHotSlotDeadLocked(slotIdx, entryPc);
                    lock_release(&g_hot_lock);
                }
            }
        } else if (sl->status == kHybridStUnsupported ||
                   (sl->status == kHybridStNativeCall && sl->regs.pc == entryPc)) {
            lock_acquire(&g_hot_lock);
            markHotSlotDeadLocked(slotIdx, entryPc);
            lock_release(&g_hot_lock);
        }
    } else {
        lock_acquire(&g_hot_lock);
        markHotSlotDeadLocked(slotIdx, entryPc);
        lock_release(&g_hot_lock);
    }
    releaseSpscLease(spscIdx, rtOk);
    return result;
}

// Stage 3: Non-blocking promotion of hot MT-SB BL/BLR target into async FORT L3v2 Wasm JIT!
// Returns: 1 = ready now, 0 = async compiling, -1 = permanently skip.
static int promoteHotFunc_impl(uint64_t targetPc) {
    if (!kEnableDynamicMtsbL3v2) return -1;
    if (!g_fort_ready || !g_api || !g_api->find_range || !ensureRpcConnected()) return -1;
    if ((targetPc & 3ULL) != 0ULL) return -1;

    uint32_t existingSlot = 0u;
    uint64_t existingHash = 0ULL;
    uint32_t curSt = probeHotFuncLockFree(targetPc, &existingSlot, &existingHash);
    if (curSt == 2u || curSt == 4u) return 1;
    if (curSt == 3u) return -1;

    hybrid_exec_range rng{};
    if (!g_api->find_range(static_cast<uintptr_t>(targetPc), &rng) ||
        targetPc < rng.lo || targetPc >= rng.hi) {
        return -1;
    }
    // Mounted AOT libraries already have verified .wcache compute kernels; skip dynamic L3v2
    // re-promotion on them so GC/unwind/demoted functions stay in MT-SB and don't steal compile CPU!
    if (hasMountedAotInRange_impl(rng.lo, rng.hi)) {
        return -1;
    }
    // Never run L3v2 on real apps' ART .odex/.oat/.vdex or crash-dumper handlers
    if (rng.path[0] &&
        (pathEndsWithIgnoreCase(rng.path, ".odex") ||
         pathEndsWithIgnoreCase(rng.path, ".oat") ||
         pathEndsWithIgnoreCase(rng.path, ".vdex") ||
         pathEndsWithIgnoreCase(rng.path, "libxcrash.so"))) {
        return -1;
    }

    uint32_t baseSlot = static_cast<uint32_t>((targetPc >> 2) ^ (targetPc >> 11) ^ (targetPc >> 20)) & (kHotSlots - 1u);
    uint32_t slotIdx = existingSlot;
    uint64_t fhash = existingHash;

    if (curSt == 0u) {
        if (__atomic_load_n(&g_l3v2_promoted_count, __ATOMIC_RELAXED) >= kMaxL3v2Promotions ||
            __atomic_load_n(&g_l3v2_total_submits, __ATOMIC_RELAXED) >= kMaxL3v2TotalSubmits) {
            return -1;
        }
        uint64_t avail = rng.hi - targetPc;
        uint32_t ehSz = lookupEhFuncSize(targetPc);
        if (ehSz > 0u && ehSz < 64u) return -1; // tiny leaf getter: MT-SB is faster than SPSC!
        uint64_t wantBytes = (ehSz >= 64u && ehSz <= avail) ? ehSz : (avail > 4096ULL ? 4096ULL : avail);
        if (wantBytes > kHybridRpcCodeBufCap) wantBytes = kHybridRpcCodeBufCap;
        uint32_t entryBytes = static_cast<uint32_t>(wantBytes) & ~3u;
        if (entryBytes < 64u) return -1;
        // Fast 50ns guest-side loop & PLT filter: ONLY loop functions beat in-process MT-SB!
        const auto* probeWords = reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(targetPc));
        const uint32_t scanInsns = (entryBytes > 4096u ? 4096u : entryBytes) >> 2;
        bool hasBackBranch = false;
        for (uint32_t k = 0u; k < scanInsns; ++k) {
            uint32_t w = probeWords[k];
            if (k < 4u && ((w & 0xFC000000u) == 0x14000000u || // B imm26
                           (w & 0xFFFFFC1Fu) == 0xD61F0000u || // BR Xn (PLT stub!)
                           (w & 0xFFFFFC1Fu) == 0xD65F0000u || // RET (tiny leaf!)
                           (w & 0xFFE0001Fu) == 0xD4000001u)) { // SVC
                return -1;
            }
            if ((w & 0xFC000000u) == 0x14000000u) { // B imm26
                if ((w & 0x02000000u) != 0u) { hasBackBranch = true; break; }
            } else if ((w & 0xFF000010u) == 0x54000000u || // B.cond imm19
                       (w & 0x7E000000u) == 0x34000000u) { // CBZ/CBNZ imm19
                if ((w & 0x00800000u) != 0u) { hasBackBranch = true; break; }
            } else if ((w & 0x7E000000u) == 0x36000000u) { // TBZ/TBNZ imm14
                if ((w & 0x00040000u) != 0u) { hasBackBranch = true; break; }
            } else if (ehSz == 0u && k >= 8u && (w & 0xFFFFFC1Fu) == 0xD65F0000u) {
                break;
            }
        }
        if (!hasBackBranch) return -1;

        uint32_t codeBytes = entryBytes;
        if (codeBytes < 64u || codeBytes > kHybridRpcCodeBufCap) return -1;

        fhash = fnv1a_bytes(reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(targetPc)),
                            entryBytes > 4096u ? 4096u : entryBytes);
        fhash ^= targetPc * 0x9E3779B97F4A7C15ULL;
        fhash ^= (fhash >> 30);
        fhash *= 0xBF58476D1CE4E5B9ULL;
        if (!fhash) fhash = 1ULL;

        lock_acquire(&g_hot_lock);
        uint32_t emptySlot = ~0u;
        bool found = false;
        for (uint32_t p = 0u; p < 4u; ++p) {
            uint32_t idx = (baseSlot + p) & (kHotSlots - 1u);
            if (g_hot_funcs[idx].pc == targetPc) {
                slotIdx = idx;
                curSt = g_hot_funcs[idx].state;
                fhash = g_hot_funcs[idx].hash ? g_hot_funcs[idx].hash : fhash;
                found = true;
                break;
            }
            if (g_hot_funcs[idx].pc == 0ULL && emptySlot == ~0u) emptySlot = idx;
        }
        if (!found) {
            if (emptySlot == ~0u) {
                lock_release(&g_hot_lock);
                return -1;
            }
            slotIdx = emptySlot;
            g_hot_funcs[slotIdx].hits = 1024u;
            g_hot_funcs[slotIdx].state = 1u;
            g_hot_funcs[slotIdx].hash = fhash;
            __atomic_store_n(&g_hot_funcs[slotIdx].pc, targetPc, __ATOMIC_RELEASE);
            __atomic_fetch_add(&g_l3v2_promoted_count, 1u, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_l3v2_total_submits, 1u, __ATOMIC_RELAXED);
        } else {
            if (curSt == 2u || curSt == 4u) { lock_release(&g_hot_lock); return 1; }
            if (curSt == 3u) { lock_release(&g_hot_lock); return -1; }
            g_hot_funcs[slotIdx].state = 1u;
            g_hot_funcs[slotIdx].hash = fhash;
        }
        lock_release(&g_hot_lock);

        // Non-blocking submit of exact function slice [targetPc .. targetPc + codeBytes) to TurboFan worker
        lock_acquire(&g_rpc_lock);
        auto* hdr = reinterpret_cast<HybridRpcHeader*>(g_arena_base);
        b_memcpy(reinterpret_cast<void*>(g_arena_base + kHybridRpcCodeBufOff),
                 reinterpret_cast<const void*>(static_cast<uintptr_t>(targetPc)), codeBytes);
        hdr->cmd = kHybridCmdAsyncCompileL3;
        hdr->func_pc = targetPc;
        hdr->func_hash = fhash;
        hdr->range_lo = rng.lo;
        hdr->range_hi = rng.hi;
        hdr->code_len = codeBytes;
        hdr->arena_guest_base = g_arena_base;
        hdr->args[0] = 0ULL;
        hdr->args[1] = entryBytes;
        hdr->interp_calls_delta = __atomic_exchange_n(&g_interp_calls_unsynced, 0ULL, __ATOMIC_RELAXED);
        uint32_t st = kHybridStError;
        if (rpcRoundTrip(hdr)) st = hdr->status;
        lock_release(&g_rpc_lock);

        if (st == kHybridStOk) {
            lock_acquire(&g_hot_lock);
            if (g_hot_funcs[slotIdx].pc == targetPc) g_hot_funcs[slotIdx].state = 2u;
            lock_release(&g_hot_lock);
            return 1;
        }
        if (st == kHybridStPending) return 0;
        lock_acquire(&g_hot_lock);
        markHotSlotDeadLocked(slotIdx, targetPc);
        lock_release(&g_hot_lock);
        return -1;
    }

    // curSt == 1u: non-blocking poll to see if background TurboFan compile finished!
    lock_acquire(&g_rpc_lock);
    auto* hdr = reinterpret_cast<HybridRpcHeader*>(g_arena_base);
    hdr->cmd = kHybridCmdAsyncCompileL3;
    hdr->func_pc = targetPc;
    hdr->func_hash = fhash;
    hdr->range_lo = rng.lo;
    hdr->range_hi = rng.hi;
    hdr->code_len = 0u; // poll only
    hdr->arena_guest_base = g_arena_base;
    hdr->args[0] = 0ULL;
    hdr->interp_calls_delta = __atomic_exchange_n(&g_interp_calls_unsynced, 0ULL, __ATOMIC_RELAXED);
    uint32_t st = kHybridStError;
    if (rpcRoundTrip(hdr)) st = hdr->status;
    lock_release(&g_rpc_lock);

    if (st == kHybridStOk) {
        lock_acquire(&g_hot_lock);
        if (g_hot_funcs[slotIdx].pc == targetPc) g_hot_funcs[slotIdx].state = 2u;
        lock_release(&g_hot_lock);
        return 1;
    }
    if (st == kHybridStPending) return 0;
    lock_acquire(&g_hot_lock);
    markHotSlotDeadLocked(slotIdx, targetPc);
    lock_release(&g_hot_lock);
    return -1;
}

// Zero-copy-on-miss inner-call FORT L3v2 / AOT re-entry from MT-SB / svbox_hr_asm_retarget!
static int dispatchMountedAotInner_impl(uint64_t* reg, uint64_t& curPc, uint64_t& nzcv,
                                        arm64_jit::Arm64CpuState& cpu, AsyncSigGuard& sigGuard) {
    if (!g_fort_ready) return 0;

    // Stage 3 Fast Path: Dispatch ready L3v2 SIMD128+mem1-stack functions FIRST!
    uint32_t l3Slot = 0u;
    uint64_t l3Hash = 0ULL;
    uint32_t l3St = probeHotFuncLockFree(curPc, &l3Slot, &l3Hash);
    if ((l3St == 2u || l3St == 4u) && l3Hash != 0ULL && g_api && g_api->find_range) {
        hybrid_exec_range rng{};
        if (g_api->find_range(static_cast<uintptr_t>(curPc), &rng)) {
            sigGuard.ensureUnblocked();
            HybridGuestRegs g;
            b_memcpy(g.x, reg, sizeof(g.x));
            g.sp = reg[31];
            g.pc = curPc;
            g.nzcv = static_cast<uint32_t>(nzcv);
            g.fpsr = cpu.fpsr;
            g.fpcr = cpu.fpcr;
            g.tpidr_el0 = 0ULL;
            b_memcpy(g.v, cpu.v, sizeof(g.v));
            int rc = execReadyL3v2Slot(&g, l3Slot, l3Hash, &rng);
            if (rc != 0) {
                b_memcpy(reg, g.x, sizeof(g.x));
                reg[31] = g.sp;
                curPc = g.pc;
                nzcv = g.nzcv;
                cpu.fpsr = g.fpsr;
                cpu.fpcr = g.fpcr;
                b_memcpy(cpu.v, g.v, sizeof(g.v));
                return rc;
            }
        }
    }

    GuestAotLib* hitLib = nullptr;
    uint32_t foundIdx = 0u;
    if (!lookupMountedAotEntry(curPc, true, 0u, &hitLib, &foundIdx)) return 0;

    sigGuard.ensureUnblocked();
    HybridGuestRegs g;
    b_memcpy(g.x, reg, sizeof(g.x));
    g.sp = reg[31];
    g.pc = curPc;
    g.nzcv = static_cast<uint32_t>(nzcv);
    g.fpsr = cpu.fpsr;
    g.fpcr = cpu.fpcr;
    g.tpidr_el0 = 0ULL;
    b_memcpy(g.v, cpu.v, sizeof(g.v));

    int rc = execMountedAotEntry(&g, hitLib, foundIdx);
    if (rc != 0) {
        b_memcpy(reg, g.x, sizeof(g.x));
        reg[31] = g.sp;
        curPc = g.pc;
        nzcv = g.nzcv;
        cpu.fpsr = g.fpsr;
        cpu.fpcr = g.fpcr;
        b_memcpy(cpu.v, g.v, sizeof(cpu.v));
    }
    return rc;
}

static inline bool codeHasBackwardBranchGuest(uint64_t pc, uint32_t bytes) {
    if (!pc || (pc & 3ULL) != 0ULL) return false;
    const auto* ins = reinterpret_cast<const uint32_t*>(pc);
    const uint32_t n = bytes >> 2;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t w = ins[i];
        if ((w & 0xFC000000u) == 0x14000000u) { // B imm26
            if ((w & 0x02000000u) != 0u) return true;
        } else if ((w & 0xFF000010u) == 0x54000000u || // B.cond imm19
                   (w & 0x7E000000u) == 0x34000000u) { // CBZ/CBNZ imm19
            if ((w & 0x00800000u) != 0u) return true;
        } else if ((w & 0x7E000000u) == 0x36000000u) { // TBZ/TBNZ imm14
            if ((w & 0x00040000u) != 0u) return true;
        }
    }
    return false;
}

// Returns: 0 = not executed, 1 = completed (RET), 2 = partial progress (side-exit at regs->pc)
static int tryExecL3Dbt(HybridGuestRegs* regs, const hybrid_exec_range* range,
                        bool* outNeverL3 = nullptr) {
    if (!ensureRpcConnected() || !g_fort_ready) {
        if (outNeverL3 && __atomic_load_n(&g_rpc_state, __ATOMIC_RELAXED) < 0) *outNeverL3 = true;
        return 0;
    }
    // Only allow .odex FORT Wasm AOT for the synthetic benchmark package (org.svbox.bench);
    // NEVER run FORT Wasm AOT or legacy L3 DBT on real apps' ART .odex/.oat/.vdex.
    const bool isBenchOdex = (range && range->path[0] &&
                              pathHasSubstring(range->path, "/org.svbox.bench") &&
                              pathEndsWithIgnoreCase(range->path, ".odex"));
    if (range && range->path[0] && !isBenchOdex &&
        (pathEndsWithIgnoreCase(range->path, ".odex") ||
         pathEndsWithIgnoreCase(range->path, ".oat") ||
         pathEndsWithIgnoreCase(range->path, ".vdex"))) {
        if (outNeverL3) *outNeverL3 = true;
        return 0;
    }
    // Phase 4/5: Instant 0-warmup PIC Wasm AOT fast-path over lock-free SPSC!
    int aotRes = tryExecMountedAot(regs, range);
    if (aotRes != 0) return aotRes;
    // Wave 4/5: When this library is a bench .odex or already has a mounted PIC Wasm AOT module,
    // any function skipped by tryExecMountedAot MUST stay in-process instead of falling through
    // to legacy single-function L3 DBT over slow cross-process IPC!
    if (!kEnableDynamicMtsbL3v2 || isBenchOdex ||
        (range && hasMountedAotInRange_impl(range->lo, range->hi))) {
        if (outNeverL3) *outNeverL3 = true;
        return 0;
    }
    uint32_t baseSlot = static_cast<uint32_t>((regs->pc >> 2) ^ (regs->pc >> 11) ^ (regs->pc >> 20)) & (kHotSlots - 1u);

    // Lock-free fast-path: if already marked unsupported (state==3) or cold (< threshold),
    // avoid taking global g_hot_lock completely across all threads!
    for (uint32_t p = 0; p < 4u; ++p) {
        uint32_t idx = (baseSlot + p) & (kHotSlots - 1u);
        uint64_t spc = __atomic_load_n(&g_hot_funcs[idx].pc, __ATOMIC_ACQUIRE);
        if (spc == regs->pc) {
            uint32_t st = __atomic_load_n(&g_hot_funcs[idx].state, __ATOMIC_ACQUIRE);
            if (st == 3u /* unsupported */) {
                if (outNeverL3) *outNeverL3 = true;
                return 0;
            }
            if (st == 0u) {
                uint32_t h = __atomic_fetch_add(&g_hot_funcs[idx].hits, 1u, __ATOMIC_RELAXED) + 1u;
                if (h < kHotPromoteThreshold) return 0;
            } else if (st == 1u) {
                uint32_t h = __atomic_fetch_add(&g_hot_funcs[idx].hits, 1u, __ATOMIC_RELAXED) + 1u;
                if ((h & 7u) != 0u) return 0;
            }
            break;
        }
        if (spc == 0ULL) break;
    }

    uint32_t slotIdx = baseSlot;
    uint32_t curState = 0u;
    uint32_t curHits = 0u;
    uint64_t fhash = 0ULL;

    lock_acquire(&g_hot_lock);
    bool found = false;
    uint32_t emptySlot = ~0u;
    for (uint32_t p = 0; p < 4u; ++p) {
        uint32_t idx = (baseSlot + p) & (kHotSlots - 1u);
        if (g_hot_funcs[idx].pc == regs->pc) {
            slotIdx = idx;
            found = true;
            break;
        }
        if (g_hot_funcs[idx].pc == 0ULL && emptySlot == ~0u) emptySlot = idx;
    }
    if (!found) {
        slotIdx = (emptySlot != ~0u) ? emptySlot : baseSlot;
        g_hot_funcs[slotIdx].hits = 1u;
        g_hot_funcs[slotIdx].state = 0u;
        g_hot_funcs[slotIdx].hash = 0u;
        __atomic_store_n(&g_hot_funcs[slotIdx].pc, regs->pc, __ATOMIC_RELEASE);
        lock_release(&g_hot_lock);
        return 0;
    }
    HotFuncSlot& hs = g_hot_funcs[slotIdx];
    if (hs.state == 3u /* unsupported */) {
        lock_release(&g_hot_lock);
        return 0;
    }
    curHits = hs.hits;
    curState = hs.state;
    fhash = hs.hash;
    lock_release(&g_hot_lock);

    if (curState == 0u && curHits < kHotPromoteThreshold) return 0;
    // While async TurboFan compilation is running on background isolate, poll every 8 calls (<5us)
    // so foreground thread runs at full MT-SB speed with zero stall!
    if (curState == 1u && (curHits & 7u) != 0u) return 0;

    uint64_t avail = (range && range->hi > regs->pc) ? (range->hi - regs->pc) : 0ULL;
    if (avail < 4ULL) return 0;
    // Phase 4: Prefer exact .eh_frame function size for full multi-block CFG compilation!
    uint32_t ehSz = lookupEhFuncSize(regs->pc);
    uint64_t wantBytes = (ehSz >= 4u && ehSz <= avail) ? ehSz : (avail > 8192ULL ? 8192ULL : avail);
    if (wantBytes > kHybridRpcCodeBufCap) wantBytes = kHybridRpcCodeBufCap;
    uint32_t codeBytes = static_cast<uint32_t>(wantBytes) & ~3u;
    if (codeBytes < 4u) return 0;
    // Never ship tiny non-looping leaf functions (<96B) over cross-process SPSC IPC!
    if (ehSz > 0u && codeBytes < 96u && !codeHasBackwardBranchGuest(regs->pc, codeBytes)) {
        lock_acquire(&g_hot_lock);
        if (g_hot_funcs[slotIdx].pc == regs->pc) g_hot_funcs[slotIdx].state = 3u;
        lock_release(&g_hot_lock);
        if (outNeverL3) *outNeverL3 = true;
        return 0;
    }

    if (!fhash) {
        // Content-hash live plaintext bytes + exact ASLR funcPc (Wasm DBT bakes funcPc into ADRP/side-exits!)
        fhash = fnv1a_bytes(reinterpret_cast<const uint8_t*>(regs->pc),
                            codeBytes > 4096u ? 4096u : codeBytes);
        fhash ^= regs->pc * 0x9E3779B97F4A7C15ULL;
        fhash ^= (fhash >> 30);
        fhash *= 0xBF58476D1CE4E5B9ULL;
        if (!fhash) fhash = 1ULL;
        lock_acquire(&g_hot_lock);
        if (g_hot_funcs[slotIdx].pc == regs->pc) g_hot_funcs[slotIdx].hash = fhash;
        lock_release(&g_hot_lock);
    }

    // Step 1: If not yet confirmed ready (state 2=stack-safe, 4=sp-escapes), submit or poll async compile!
    if (curState != 2u && curState != 4u) {
        lock_acquire(&g_rpc_lock);
        auto* hdr = reinterpret_cast<HybridRpcHeader*>(g_arena_base);
        if (curState == 0u) {
            b_memcpy(reinterpret_cast<void*>(g_arena_base + kHybridRpcCodeBufOff),
                     reinterpret_cast<const void*>(regs->pc), codeBytes);
            hdr->code_len = codeBytes;
        } else {
            hdr->code_len = 0u; // poll only; no need to re-upload bytes
        }
        hdr->cmd = kHybridCmdAsyncCompileL3;
        hdr->func_pc = regs->pc;
        hdr->func_hash = fhash;
        hdr->range_lo = range->lo;
        hdr->range_hi = range->hi;
        hdr->arena_guest_base = g_arena_base;
        hdr->args[0] = 0ULL;
        hdr->interp_calls_delta = __atomic_exchange_n(&g_interp_calls_unsynced, 0ULL, __ATOMIC_RELAXED);
        uint32_t st = kHybridStError;
        uint64_t spEscFlag = 0ULL;
        if (rpcRoundTrip(hdr)) {
            st = hdr->status;
            spEscFlag = hdr->args[0];
        }
        lock_release(&g_rpc_lock);

        if (st == kHybridStOk) {
            curState = spEscFlag ? 4u : 2u;
            lock_acquire(&g_hot_lock);
            if (g_hot_funcs[slotIdx].pc == regs->pc) g_hot_funcs[slotIdx].state = curState;
            lock_release(&g_hot_lock);
        } else if (st == kHybridStPending) {
            lock_acquire(&g_hot_lock);
            if (g_hot_funcs[slotIdx].pc == regs->pc && g_hot_funcs[slotIdx].state == 0u) {
                g_hot_funcs[slotIdx].state = 1u;
            }
            lock_release(&g_hot_lock);
            return 0; // Zero stall: continue immediately on in-process MT-SB!
        } else {
            lock_acquire(&g_hot_lock);
            if (g_hot_funcs[slotIdx].pc == regs->pc) g_hot_funcs[slotIdx].state = 3u;
            lock_release(&g_hot_lock);
            return 0;
        }
    }

    // Step 2: Function is ready in FORT OH_JSVM pool / WasmCache -> execute!
    const uint64_t entryPc = regs->pc;
    const uint64_t origSp  = regs->sp;
    const bool spInArena = (origSp >= g_arena_base + 0x400000ULL &&
                            origSp < g_arena_base + g_arena_size);
    uint64_t curTpidr = 0ULL;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(curTpidr));

    // Phase 3 Topology B fast path: lock-free per-thread SPSC slot (zero g_rpc_lock contention,
    // zero stagedStack copy when SP is inside the 4 GiB shared arena, and pre-staged SP/TLS +
    // EPERM-free guest-assisted slow-mem via HybridSpscAux when outside arena!)
    int32_t spscIdx = acquireSpscLease(curTpidr);
    if (spscIdx >= 0) {
        HybridSpscSlot* sl = getSpscSlotPtr(static_cast<uint32_t>(spscIdx));
        HybridSpscAux* aux = getSpscAuxPtr(static_cast<uint32_t>(spscIdx));
        int32_t selfPid = g_rpc_self_pid;
        guestStageSpAndTls(aux, selfPid, origSp, curTpidr);

        sl->cmd = kHybridCmdExecL3Dbt;
        sl->func_pc = entryPc;
        sl->func_hash = fhash;
        sl->range_lo = range->lo;
        sl->range_hi = range->hi;
        sl->arena_guest_base = g_arena_base;
        sl->interp_calls_delta = __atomic_exchange_n(&g_interp_calls_unsynced, 0ULL, __ATOMIC_RELAXED);
        sl->regs = *regs;
        sl->regs.tpidr_el0 = curTpidr;

        int result = 0;
        bool rtOk = spscRoundTrip(sl, static_cast<uint32_t>(spscIdx), aux, selfPid);
        if (rtOk) {
            if (sl->status == kHybridStOk ||
                (sl->status == kHybridStNativeCall && sl->regs.pc != entryPc)) {
                if (guestCommitPendingWrites(aux, selfPid)) {
                    guestCommitSpWin(aux, sl->regs.sp);
                    *regs = sl->regs;
                    if ((regs->pc >> 48) != 0ULL) regs->pc &= 0x0000FFFFFFFFFFFFULL;
                    result = (sl->status == kHybridStOk) ? 1 : 2;
                    if (sl->regs.pause_flag == 2u ||
                        (result == 2 && sl->regs.pc <= entryPc + 16ULL)) {
                        lock_acquire(&g_hot_lock);
                        if (g_hot_funcs[slotIdx].pc == entryPc) g_hot_funcs[slotIdx].state = 3u;
                        lock_release(&g_hot_lock);
                    }
                }
            } else if (sl->status == kHybridStUnsupported ||
                       (sl->status == kHybridStNativeCall && sl->regs.pc == entryPc)) {
                lock_acquire(&g_hot_lock);
                if (g_hot_funcs[slotIdx].pc == entryPc) g_hot_funcs[slotIdx].state = 3u;
                lock_release(&g_hot_lock);
            }
        } else {
            lock_acquire(&g_hot_lock);
            if (g_hot_funcs[slotIdx].pc == entryPc) g_hot_funcs[slotIdx].state = 3u;
            lock_release(&g_hot_lock);
        }
        releaseSpscLease(spscIdx, rtOk);
        return result;
    }

    // Legacy fallback (for pre-fork main-thread stack needing 1.5 KiB stagedStack or >31 concurrent threads)
    uint64_t pageOffSp  = origSp & 4095ULL;
    constexpr uint64_t stageBelow = 1024ULL;
    constexpr uint64_t stageAbove = 512ULL;
    constexpr uint64_t stageTotal = stageBelow + stageAbove;
    bool stagedStack = (curState == 2u && origSp >= 0x100000ULL && (origSp & 15ULL) == 0ULL &&
                        pageOffSp >= stageBelow && (4096ULL - pageOffSp) >= stageAbove &&
                        !spInArena);
    uint64_t stagedLo = g_arena_base + kHybridRpcScratchOff;
    uint64_t stagedSp = stagedLo + stageBelow;
    uint64_t stagedHi = stagedLo + stageTotal;

    lock_acquire(&g_rpc_lock);
    auto* hdr = reinterpret_cast<HybridRpcHeader*>(g_arena_base);
    hdr->cmd = kHybridCmdExecL3Dbt;
    hdr->func_pc = entryPc;
    hdr->func_hash = fhash;
    hdr->range_lo = range->lo;
    hdr->range_hi = range->hi;
    hdr->code_len = 0u;
    hdr->arena_guest_base = g_arena_base;
    hdr->interp_calls_delta = __atomic_exchange_n(&g_interp_calls_unsynced, 0ULL, __ATOMIC_RELAXED);
    hdr->regs = *regs;
    hdr->regs.tpidr_el0 = curTpidr;
    if (stagedStack) {
        b_memcpy(reinterpret_cast<void*>(stagedLo),
                 reinterpret_cast<const void*>(origSp - stageBelow), stageTotal);
        hdr->regs.sp = stagedSp;
    }

    int result = 0;
    if (rpcRoundTrip(hdr)) {
        bool spValid = (!stagedStack || (hdr->regs.sp >= stagedLo && hdr->regs.sp <= stagedHi));
        if (spValid && (hdr->status == kHybridStOk ||
                        (hdr->status == kHybridStNativeCall && hdr->regs.pc != entryPc))) {
            if (stagedStack) {
                // Rebase SP (and FP x29 if pointing inside staged window) and commit stack frame!
                int64_t spDelta = static_cast<int64_t>(hdr->regs.sp - stagedSp);
                uint64_t newSp = static_cast<uint64_t>(static_cast<int64_t>(origSp) + spDelta);
                uint64_t copyFromOff = hdr->regs.sp - stagedLo;
                if (copyFromOff < stageTotal) {
                    b_memcpy(reinterpret_cast<void*>(origSp - stageBelow + copyFromOff),
                             reinterpret_cast<const void*>(stagedLo + copyFromOff),
                             stageTotal - copyFromOff);
                }
                hdr->regs.sp = newSp;
                if (hdr->regs.x[29] >= stagedLo && hdr->regs.x[29] < stagedHi) {
                    hdr->regs.x[29] = static_cast<uint64_t>(
                        static_cast<int64_t>(origSp) + static_cast<int64_t>(hdr->regs.x[29] - stagedSp));
                }
            }
            *regs = hdr->regs;
            result = (hdr->status == kHybridStOk) ? 1 : 2;
            if (result == 2 && hdr->regs.pc <= entryPc + 16ULL) {
                // Tiny progress before slow-mem bailout (e.g. stack outside arena) -> demote to MT-SB
                lock_acquire(&g_hot_lock);
                if (g_hot_funcs[slotIdx].pc == entryPc) g_hot_funcs[slotIdx].state = 3u;
                lock_release(&g_hot_lock);
            }
        } else if (!spValid || hdr->status == kHybridStUnsupported ||
                   hdr->status == kHybridStError ||
                   (hdr->status == kHybridStNativeCall && hdr->regs.pc == entryPc)) {
            // Unsupported or zero-progress bailout -> demote so we never waste RPC overhead
            lock_acquire(&g_hot_lock);
            if (g_hot_funcs[slotIdx].pc == entryPc) g_hot_funcs[slotIdx].state = 3u;
            lock_release(&g_hot_lock);
        }
    } else {
        // RPC timeout -> permanently demote this function to MT-SB so it never stalls again
        lock_acquire(&g_hot_lock);
        if (g_hot_funcs[slotIdx].pc == entryPc) g_hot_funcs[slotIdx].state = 3u;
        lock_release(&g_hot_lock);
    }
    lock_release(&g_rpc_lock);
    return result;
}

// =========================================================================
// Freestanding In-Process 64-Bit Direct-Memory ARM64 Executor
// =========================================================================
static inline uint64_t getX(const arm64_jit::Arm64CpuState& r, uint32_t idx, bool spOn31 = false) {
    if (idx == 31u) return spOn31 ? r.sp : 0ULL;
    return r.x[idx];
}

static inline void setX(arm64_jit::Arm64CpuState& r, uint32_t idx, uint64_t val, bool is64, bool spOn31 = false) {
    uint64_t v = is64 ? val : static_cast<uint32_t>(val);
    if (idx == 31u) {
        if (spOn31) r.sp = v;
        return;
    }
    r.x[idx] = v;
}

static inline uint64_t addWithFlags(uint64_t a, uint64_t b, uint64_t carryIn, bool is64, uint32_t* nzcv) {
    if (is64) {
        __uint128_t sum = static_cast<__uint128_t>(a) + static_cast<__uint128_t>(b) + carryIn;
        uint64_t res = static_cast<uint64_t>(sum);
        if (nzcv) {
            uint32_t f = 0;
            if (res >> 63) f |= kFlagN;
            if (res == 0) f |= kFlagZ;
            if (sum >> 64) f |= kFlagC;
            if (((~(a ^ b)) & (a ^ res)) >> 63) f |= kFlagV;
            *nzcv = f;
        }
        return res;
    } else {
        uint64_t a32 = static_cast<uint32_t>(a);
        uint64_t b32 = static_cast<uint32_t>(b);
        uint64_t sum = a32 + b32 + carryIn;
        uint32_t res = static_cast<uint32_t>(sum);
        if (nzcv) {
            uint32_t f = 0;
            if (res >> 31) f |= kFlagN;
            if (res == 0) f |= kFlagZ;
            if (sum >> 32) f |= kFlagC;
            if (((~(static_cast<uint32_t>(a32) ^ static_cast<uint32_t>(b32))) &
                 (static_cast<uint32_t>(a32) ^ res)) >> 31) f |= kFlagV;
            *nzcv = f;
        }
        return res;
    }
}

static inline uint64_t subWithFlags(uint64_t a, uint64_t b, uint64_t carryIn, bool is64, uint32_t* nzcv) {
    uint64_t nb = is64 ? ~b : static_cast<uint32_t>(~b);
    return addWithFlags(a, nb, carryIn, is64, nzcv);
}

static inline uint64_t readMemU(uint64_t addr, uint32_t sz, bool isSigned) {
    switch (sz) {
        case 1: {
            uint8_t v = *reinterpret_cast<const uint8_t*>(addr);
            return isSigned ? static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(v))) : v;
        }
        case 2: {
            uint16_t v = reinterpret_cast<const UnalignedU16*>(addr)->v;
            return isSigned ? static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(v))) : v;
        }
        case 4: {
            uint32_t v = reinterpret_cast<const UnalignedU32*>(addr)->v;
            return isSigned ? static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(v))) : v;
        }
        default: {
            return reinterpret_cast<const UnalignedU64*>(addr)->v;
        }
    }
}

static inline void writeMemU(uint64_t addr, uint32_t sz, uint64_t val) {
    switch (sz) {
        case 1: *reinterpret_cast<uint8_t*>(addr) = static_cast<uint8_t>(val); break;
        case 2: reinterpret_cast<UnalignedU16*>(addr)->v = static_cast<uint16_t>(val); break;
        case 4: reinterpret_cast<UnalignedU32*>(addr)->v = static_cast<uint32_t>(val); break;
        default: reinterpret_cast<UnalignedU64*>(addr)->v = val; break;
    }
}

template <typename T> struct SignedInt;
template <> struct SignedInt<uint8_t>  { using type = int8_t;  };
template <> struct SignedInt<uint16_t> { using type = int16_t; };
template <> struct SignedInt<uint32_t> { using type = int32_t; };
template <> struct SignedInt<uint64_t> { using type = int64_t; };

static inline bool stepArm64Crypto(arm64_jit::Arm64CpuState& r, uint32_t raw, uint64_t pc) {
    // 1. Crypto AES (AESE/AESD/AESMC/AESIMC) & 2-reg SHA (SHA1H/SHA1SU1/SHA256SU0)
    if ((raw & 0xFFFFCC00u) == 0x4E284800u || (raw & 0xFFFFCC00u) == 0x5E280800u) {
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        uint32_t op = raw & 0xFFFFFC00u;
        uint8_t* pd = r.v[rd];
        const uint8_t* pn = r.v[rn];
        switch (op) {
            case 0x4E284800u: __asm__ volatile("ldr q0, [%0]\n ldr q1, [%1]\n .inst 0x4E284820\n str q0, [%0]" :: "r"(pd), "r"(pn) : "v0", "v1", "memory"); break;
            case 0x4E285800u: __asm__ volatile("ldr q0, [%0]\n ldr q1, [%1]\n .inst 0x4E285820\n str q0, [%0]" :: "r"(pd), "r"(pn) : "v0", "v1", "memory"); break;
            case 0x4E286800u: __asm__ volatile("ldr q1, [%1]\n .inst 0x4E286820\n str q0, [%0]" :: "r"(pd), "r"(pn) : "v0", "v1", "memory"); break;
            case 0x4E287800u: __asm__ volatile("ldr q1, [%1]\n .inst 0x4E287820\n str q0, [%0]" :: "r"(pd), "r"(pn) : "v0", "v1", "memory"); break;
            case 0x5E280800u: __asm__ volatile("ldr q1, [%1]\n .inst 0x5E280820\n str q0, [%0]" :: "r"(pd), "r"(pn) : "v0", "v1", "memory"); break;
            case 0x5E281800u: __asm__ volatile("ldr q0, [%0]\n ldr q1, [%1]\n .inst 0x5E281820\n str q0, [%0]" :: "r"(pd), "r"(pn) : "v0", "v1", "memory"); break;
            case 0x5E282800u: __asm__ volatile("ldr q0, [%0]\n ldr q1, [%1]\n .inst 0x5E282820\n str q0, [%0]" :: "r"(pd), "r"(pn) : "v0", "v1", "memory"); break;
            default: return false;
        }
        r.pc = pc + 4ULL;
        return true;
    }
    // 2. Crypto 3-reg SHA (SHA1C/P/M/SU0, SHA256H/H2/SU1)
    if ((raw & 0xFFE08C00u) == 0x5E000000u) {
        uint32_t rm = bits(raw, 20, 16);
        uint32_t op = bits(raw, 14, 12);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        uint8_t* pd = r.v[rd];
        const uint8_t* pn = r.v[rn];
        const uint8_t* pm = r.v[rm];
        switch (op) {
            case 0u: __asm__ volatile("ldr q0, [%0]\n ldr q1, [%1]\n ldr q2, [%2]\n .inst 0x5E020020\n str q0, [%0]" :: "r"(pd), "r"(pn), "r"(pm) : "v0", "v1", "v2", "memory"); break;
            case 1u: __asm__ volatile("ldr q0, [%0]\n ldr q1, [%1]\n ldr q2, [%2]\n .inst 0x5E021020\n str q0, [%0]" :: "r"(pd), "r"(pn), "r"(pm) : "v0", "v1", "v2", "memory"); break;
            case 2u: __asm__ volatile("ldr q0, [%0]\n ldr q1, [%1]\n ldr q2, [%2]\n .inst 0x5E022020\n str q0, [%0]" :: "r"(pd), "r"(pn), "r"(pm) : "v0", "v1", "v2", "memory"); break;
            case 3u: __asm__ volatile("ldr q0, [%0]\n ldr q1, [%1]\n ldr q2, [%2]\n .inst 0x5E023020\n str q0, [%0]" :: "r"(pd), "r"(pn), "r"(pm) : "v0", "v1", "v2", "memory"); break;
            case 4u: __asm__ volatile("ldr q0, [%0]\n ldr q1, [%1]\n ldr q2, [%2]\n .inst 0x5E024020\n str q0, [%0]" :: "r"(pd), "r"(pn), "r"(pm) : "v0", "v1", "v2", "memory"); break;
            case 5u: __asm__ volatile("ldr q0, [%0]\n ldr q1, [%1]\n ldr q2, [%2]\n .inst 0x5E025020\n str q0, [%0]" :: "r"(pd), "r"(pn), "r"(pm) : "v0", "v1", "v2", "memory"); break;
            case 6u: __asm__ volatile("ldr q0, [%0]\n ldr q1, [%1]\n ldr q2, [%2]\n .inst 0x5E026020\n str q0, [%0]" :: "r"(pd), "r"(pn), "r"(pm) : "v0", "v1", "v2", "memory"); break;
            default: return false;
        }
        r.pc = pc + 4ULL;
        return true;
    }
    // 3. ARMv8.2 SHA-512 3-reg (SHA512H / SHA512H2 / SHA512SU1) & SHA-3 RAX1
    if ((raw & 0xFFE0F000u) == 0xCE608000u) {
        auto ror64 = [](uint64_t x, unsigned s) -> uint64_t {
            return (x >> s) | (x << (64u - s));
        };
        uint32_t rm = bits(raw, 20, 16);
        uint32_t op = bits(raw, 11, 10);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        uint64_t d[2], n[2], m[2];
        b_memcpy(d, r.v[rd], 16);
        b_memcpy(n, r.v[rn], 16);
        b_memcpy(m, r.v[rm], 16);
        if (op == 0u) { // SHA512H
            uint64_t s1_1 = ror64(m[1], 14) ^ ror64(m[1], 18) ^ ror64(m[1], 41);
            uint64_t ch1 = (m[1] & n[0]) ^ ((~m[1]) & n[1]);
            uint64_t v1 = d[1] + s1_1 + ch1;
            uint64_t t = v1 + m[0];
            uint64_t s1_0 = ror64(t, 14) ^ ror64(t, 18) ^ ror64(t, 41);
            uint64_t ch0 = (t & m[1]) ^ ((~t) & n[0]);
            d[0] = d[0] + s1_0 + ch0;
            d[1] = v1;
        } else if (op == 1u) { // SHA512H2
            uint64_t s0_1 = ror64(m[0], 28) ^ ror64(m[0], 34) ^ ror64(m[0], 39);
            uint64_t maj1 = (n[0] & m[1]) ^ (n[0] & m[0]) ^ (m[1] & m[0]);
            uint64_t v1 = d[1] + s0_1 + maj1;
            uint64_t s0_0 = ror64(v1, 28) ^ ror64(v1, 34) ^ ror64(v1, 39);
            uint64_t maj0 = (v1 & m[0]) ^ (v1 & m[1]) ^ (m[0] & m[1]);
            d[0] = d[0] + s0_0 + maj0;
            d[1] = v1;
        } else if (op == 2u) { // SHA512SU1
            uint64_t g0 = ror64(n[0], 19) ^ ror64(n[0], 61) ^ (n[0] >> 6);
            uint64_t g1 = ror64(n[1], 19) ^ ror64(n[1], 61) ^ (n[1] >> 6);
            d[0] += m[0] + g0;
            d[1] += m[1] + g1;
        } else { // RAX1 (op == 3)
            d[0] = n[0] ^ ((m[0] << 1) | (m[0] >> 63));
            d[1] = n[1] ^ ((m[1] << 1) | (m[1] >> 63));
        }
        b_memcpy(r.v[rd], d, 16);
        r.pc = pc + 4ULL;
        return true;
    }
    // 4. ARMv8.2 SHA512SU0 (2-reg)
    if ((raw & 0xFFFFFC00u) == 0xCEC08000u) {
        auto ror64 = [](uint64_t x, unsigned s) -> uint64_t {
            return (x >> s) | (x << (64u - s));
        };
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        uint64_t d[2], n[2];
        b_memcpy(d, r.v[rd], 16);
        b_memcpy(n, r.v[rn], 16);
        uint64_t s0_a = ror64(d[1], 1) ^ ror64(d[1], 8) ^ (d[1] >> 7);
        uint64_t s0_b = ror64(n[0], 1) ^ ror64(n[0], 8) ^ (n[0] >> 7);
        d[0] += s0_a;
        d[1] += s0_b;
        b_memcpy(r.v[rd], d, 16);
        r.pc = pc + 4ULL;
        return true;
    }
    // 5. ARMv8.2 SHA-3 EOR3 / BCAX (4-reg) & XAR (imm6)
    if ((raw & 0xFFC08000u) == 0xCE000000u) {
        uint32_t rm = bits(raw, 20, 16);
        uint32_t ra = bits(raw, 14, 10);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        bool isBcax = ((raw >> 21) & 1u) != 0u;
        uint64_t n[2], m[2], a[2], out[2];
        b_memcpy(n, r.v[rn], 16);
        b_memcpy(m, r.v[rm], 16);
        b_memcpy(a, r.v[ra], 16);
        if (isBcax) {
            out[0] = n[0] ^ (m[0] & ~a[0]);
            out[1] = n[1] ^ (m[1] & ~a[1]);
        } else {
            out[0] = n[0] ^ m[0] ^ a[0];
            out[1] = n[1] ^ m[1] ^ a[1];
        }
        b_memcpy(r.v[rd], out, 16);
        r.pc = pc + 4ULL;
        return true;
    }
    if ((raw & 0xFFE00000u) == 0xCE800000u) { // XAR
        uint32_t rm = bits(raw, 20, 16);
        uint32_t imm6 = bits(raw, 15, 10);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        uint64_t n[2], m[2], out[2];
        b_memcpy(n, r.v[rn], 16);
        b_memcpy(m, r.v[rm], 16);
        uint64_t x0 = n[0] ^ m[0], x1 = n[1] ^ m[1];
        out[0] = imm6 ? ((x0 >> imm6) | (x0 << (64u - imm6))) : x0;
        out[1] = imm6 ? ((x1 >> imm6) | (x1 << (64u - imm6))) : x1;
        b_memcpy(r.v[rd], out, 16);
        r.pc = pc + 4ULL;
        return true;
    }
    return false;
}

static inline bool stepArm64FpSimd(arm64_jit::Arm64CpuState& cpu, uint32_t raw, uint64_t pc) {
    if (arm64_jit::execArm64FpSimd(cpu, nullptr, 0, raw, pc)) {
        cpu.pc = pc + 4ULL;
        return true;
    }
    return stepArm64Crypto(cpu, raw, pc);
}

static inline uint64_t hwPacIA(uint64_t ptr, uint64_t mod) {
    register uint64_t r17 __asm__("x17") = ptr;
    register uint64_t r16 __asm__("x16") = mod;
    __asm__ volatile("hint #8" : "+r"(r17) : "r"(r16)); // pacia1716
    return r17;
}
static inline uint64_t hwAutIA(uint64_t ptr, uint64_t mod) {
    // If top 16 bits are already 0 (e.g. matching PACIASP ran as NOP inside FORT Wasm AOT
    // before side-exiting to MT-SB/Layer A), skip hardware autia1716 to prevent FPAC SIGILL.
    if ((ptr >> 48) == 0ULL) return ptr;
    register uint64_t r17 __asm__("x17") = ptr;
    register uint64_t r16 __asm__("x16") = mod;
    __asm__ volatile("hint #12" : "+r"(r17) : "r"(r16)); // autia1716
    return r17;
}
static inline uint64_t hwPacIB(uint64_t ptr, uint64_t mod) {
    register uint64_t r17 __asm__("x17") = ptr;
    register uint64_t r16 __asm__("x16") = mod;
    __asm__ volatile("hint #10" : "+r"(r17) : "r"(r16)); // pacib1716
    return r17;
}
static inline uint64_t hwAutIB(uint64_t ptr, uint64_t mod) {
    if ((ptr >> 48) == 0ULL) return ptr;
    register uint64_t r17 __asm__("x17") = ptr;
    register uint64_t r16 __asm__("x16") = mod;
    __asm__ volatile("hint #14" : "+r"(r17) : "r"(r16)); // autib1716
    return r17;
}
static inline uint64_t hwXpacI(uint64_t ptr) {
    uint64_t res = ptr;
    __asm__ volatile(
        "mov x9, x30\n"
        "mov x30, %0\n"
        "hint #7\n" // xpaclri
        "mov %0, x30\n"
        "mov x30, x9\n"
        : "+r"(res) :: "x9");
    return res;
}

// Execute a single ARM64 instruction in-process using ARMv8-A top-level op0[28:25] jump table.
bool stepArm64Insn_impl(arm64_jit::Arm64CpuState& r, AsyncSigGuard& sigGuard) {
    uint64_t pc = r.pc;
    uint32_t raw = *reinterpret_cast<const uint32_t*>(pc);
    uint64_t nextPc = pc + 4ULL;

    switch ((raw >> 25) & 0xFu) {
    case 7u:
    case 15u:
        // Scalar FP / AdvSIMD / NEON / ARMv8 Crypto (op0 = x111)
        return stepArm64FpSimd(r, raw, pc);

    case 10u:
    case 11u: {
        // Branches, Exception Generating & System (op0 = 101x)
    // 1a. Hardware-exact ARMv8.3 Pointer Authentication hints (must run BEFORE generic hint NOPs!)
    if ((raw & 0xFFFFF01Fu) == 0xD503201Fu) {
        switch (raw) {
            case 0xD503233Fu: r.x[30] = hwPacIA(r.x[30], r.sp); r.pc = nextPc; return true; // paciasp
            case 0xD50323BFu: r.x[30] = hwAutIA(r.x[30], r.sp); r.pc = nextPc; return true; // autiasp
            case 0xD503231Fu: r.x[30] = hwPacIA(r.x[30], 0ULL); r.pc = nextPc; return true; // paciaz
            case 0xD503239Fu: r.x[30] = hwAutIA(r.x[30], 0ULL); r.pc = nextPc; return true; // autiaz
            case 0xD503211Fu: r.x[17] = hwPacIA(r.x[17], r.x[16]); r.pc = nextPc; return true; // pacia1716
            case 0xD503219Fu: r.x[17] = hwAutIA(r.x[17], r.x[16]); r.pc = nextPc; return true; // autia1716
            case 0xD503237Fu: r.x[30] = hwPacIB(r.x[30], r.sp); r.pc = nextPc; return true; // pacibsp
            case 0xD50323FFu: r.x[30] = hwAutIB(r.x[30], r.sp); r.pc = nextPc; return true; // autibsp
            case 0xD503235Fu: r.x[30] = hwPacIB(r.x[30], 0ULL); r.pc = nextPc; return true; // pacibz
            case 0xD50323DFu: r.x[30] = hwAutIB(r.x[30], 0ULL); r.pc = nextPc; return true; // autibz
            case 0xD503215Fu: r.x[17] = hwPacIB(r.x[17], r.x[16]); r.pc = nextPc; return true; // pacib1716
            case 0xD50321DFu: r.x[17] = hwAutIB(r.x[17], r.x[16]); r.pc = nextPc; return true; // autib1716
            case 0xD50320FFu: r.x[30] = hwXpacI(r.x[30]); r.pc = nextPc; return true; // xpaclri
            default: r.pc = nextPc; return true; // NOP / YIELD / WFE / WFI / BTI / etc.
        }
    }
    // 1b. Barriers / CLREX
    if ((raw & 0xFFFFF09Fu) == 0xD503309Fu || (raw & 0xFFFFF0FFu) == 0xD503305Fu) {
        if ((raw & 0xFFFFF0FFu) == 0xD503305Fu) {
            r.excl_valid = 0u;
            r.excl_addr = 0ULL;
        } else {
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
        }
        r.pc = nextPc;
        return true;
    }

    // 2. Unconditional B / BL
    if ((raw & 0x7C000000u) == 0x14000000u) {
        bool isLink = (raw >> 31) != 0;
        int64_t off = sext(raw & 0x03FFFFFFu, 26) << 2;
        if (isLink) r.x[30] = nextPc;
        r.pc = static_cast<uint64_t>(static_cast<int64_t>(pc) + off);
        return true;
    }

    // 3. Conditional B.cond
    if ((raw & 0xFF000010u) == 0x54000000u) {
        uint32_t cond = raw & 0xFu;
        int64_t off = sext(bits(raw, 23, 5), 19) << 2;
        r.pc = evalCond(cond, r.nzcv) ? static_cast<uint64_t>(static_cast<int64_t>(pc) + off) : nextPc;
        return true;
    }

    // 4. CBZ / CBNZ
    if ((raw & 0x7E000000u) == 0x34000000u) {
        bool is64 = (raw >> 31) != 0;
        bool nz = bits(raw, 24, 24) != 0;
        uint32_t rt = raw & 31u;
        uint64_t v = getX(r, rt);
        if (!is64) v = static_cast<uint32_t>(v);
        int64_t off = sext(bits(raw, 23, 5), 19) << 2;
        bool taken = nz ? (v != 0) : (v == 0);
        r.pc = taken ? static_cast<uint64_t>(static_cast<int64_t>(pc) + off) : nextPc;
        return true;
    }

    // 5. TBZ / TBNZ
    if ((raw & 0x7E000000u) == 0x36000000u) {
        bool nz = bits(raw, 24, 24) != 0;
        uint32_t bit = ((raw >> 31) << 5) | bits(raw, 23, 19);
        uint32_t rt = raw & 31u;
        uint64_t v = getX(r, rt);
        int64_t off = sext(bits(raw, 18, 5), 14) << 2;
        bool set = ((v >> bit) & 1ULL) != 0;
        r.pc = (set == nz) ? static_cast<uint64_t>(static_cast<int64_t>(pc) + off) : nextPc;
        return true;
    }

    // 6. BR / BLR / RET (including PAC variants RETAA/RETAB/BRAAZ/BLRAAZ)
    if ((raw & 0xFE1FFC1Fu) == 0xD61F0000u) {
        uint32_t op = bits(raw, 22, 21);
        uint32_t rn = bits(raw, 9, 5);
        uint64_t target = getX(r, rn);
        if (op == 1u) r.x[30] = nextPc; // BLR
        r.pc = target;
        return true;
    }
    if (raw == 0xD65F0BFFu) { // RETAA
        r.pc = hwAutIA(r.x[30], r.sp);
        return true;
    }
    if (raw == 0xD65F0FFFu) { // RETAB
        r.pc = hwAutIB(r.x[30], r.sp);
        return true;
    }
    if ((raw & 0xFFDFFBFFu) == 0xD61F081Fu) { // BRAAZ/BRABZ/BLRAAZ/BLRABZ
        bool isLink = bits(raw, 21, 21) != 0;
        bool isB = bits(raw, 10, 10) != 0;
        uint32_t rn = bits(raw, 9, 5);
        uint64_t target = getX(r, rn);
        target = isB ? hwAutIB(target, 0ULL) : hwAutIA(target, 0ULL);
        if (isLink) r.x[30] = nextPc;
        r.pc = target;
        return true;
    }
    if ((raw & 0xFFDFFC00u) == 0xD71F0800u) { // BRAA/BRAB/BLRAA/BLRAB
        bool isLink = bits(raw, 21, 21) != 0;
        bool isB = bits(raw, 10, 10) != 0;
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rm = raw & 31u;
        uint64_t target = getX(r, rn);
        uint64_t mod = getX(r, rm, true);
        target = isB ? hwAutIB(target, mod) : hwAutIA(target, mod);
        if (isLink) r.x[30] = nextPc;
        r.pc = target;
        return true;
    }
    // 27. SVC #imm -> direct guest syscall via svbox payload dispatcher!
    if ((raw & 0xFFE0001Fu) == 0xD4000001u) {
        if (!g_api || !g_api->dispatch_guest_syscall) return false;
        sigGuard.ensureUnblocked();
        long a[6] = {
            static_cast<long>(r.x[0]), static_cast<long>(r.x[1]),
            static_cast<long>(r.x[2]), static_cast<long>(r.x[3]),
            static_cast<long>(r.x[4]), static_cast<long>(r.x[5])
        };
        uint32_t sysNr = static_cast<uint32_t>(r.x[8]);
        long res = g_api->dispatch_guest_syscall(static_cast<long>(sysNr), a);
        r.x[0] = static_cast<uint64_t>(res);
        r.pc = nextPc;
        return true;
    }
    // 28. MRS / MSR (TPIDR_EL0, CNTVCT_EL0, CNTFRQ_EL0, DCZID_EL0, CTR_EL0, NZCV, FPCR, FPSR)
    if ((raw & 0xFFF00000u) == 0xD5300000u) {
        uint32_t sysreg = bits(raw, 19, 5);
        uint32_t rt = raw & 31u;
        uint64_t val = 0;
        if (sysreg == 0x5E82u /* TPIDR_EL0 */) {
            __asm__ volatile("mrs %0, tpidr_el0" : "=r"(val));
        } else if (sysreg == 0x5F02u /* CNTVCT_EL0 */) {
            __asm__ volatile("mrs %0, cntvct_el0" : "=r"(val));
        } else if (sysreg == 0x5F00u /* CNTFRQ_EL0 */) {
            __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(val));
        } else if (sysreg == 0x5807u /* DCZID_EL0 */) {
            __asm__ volatile("mrs %0, dczid_el0" : "=r"(val));
        } else if (sysreg == 0x5801u /* CTR_EL0 */) {
            __asm__ volatile("mrs %0, ctr_el0" : "=r"(val));
        } else if (sysreg == 0x5A10u /* NZCV */) {
            val = r.nzcv;
        } else if (sysreg == 0x5A20u /* FPCR */) {
            val = r.fpcr;
        } else if (sysreg == 0x5A21u /* FPSR */) {
            val = r.fpsr;
        } else {
            val = 0;
        }
        setX(r, rt, val, true);
        r.pc = nextPc;
        return true;
    }
    if ((raw & 0xFFF00000u) == 0xD5100000u) {
        uint32_t sysreg = bits(raw, 19, 5);
        uint64_t val = getX(r, raw & 31u);
        if (sysreg == 0x5A10u /* NZCV */) r.nzcv = static_cast<uint32_t>(val & 0xF0000000ULL);
        else if (sysreg == 0x5A20u /* FPCR */) r.fpcr = static_cast<uint32_t>(val);
        else if (sysreg == 0x5A21u /* FPSR */) r.fpsr = static_cast<uint32_t>(val);
        r.pc = nextPc;
        return true;
    }
    // 29. DC ZVA, IC IVAU & other SYS cache maintenance (IC/DC)
    if ((raw & 0xFFFFFFE0u) == 0xD50B7420u) {
        uint64_t addr = getX(r, raw & 31u) & ~63ULL;
        b_memset(reinterpret_cast<void*>(addr), 0, 64);
        r.pc = nextPc;
        return true;
    }
    if ((raw & 0xFFFFFFE0u) == 0xD50B7520u) { // IC IVAU
        uintptr_t addr = static_cast<uintptr_t>(getX(r, raw & 31u) & ~63ULL);
        invalidateIrPages(addr, addr + 64u);
        r.pc = nextPc;
        return true;
    }
    if ((raw & 0xFFF80000u) == 0xD5080000u) {
        r.pc = nextPc;
        return true;
    }
    return false;
    }

    case 8u:
    case 9u: {
        // Data Processing - Immediate (op0 = 100x)
    // 7. ADR / ADRP
    if ((raw & 0x1F000000u) == 0x10000000u) {
        bool isPage = (raw >> 31) != 0;
        uint32_t rd = raw & 31u;
        uint64_t imm21 = (static_cast<uint64_t>(bits(raw, 23, 5)) << 2) | bits(raw, 30, 29);
        int64_t off = sext(imm21, 21);
        uint64_t res = isPage ? ((pc & ~4095ULL) + static_cast<uint64_t>(off << 12))
                              : (pc + static_cast<uint64_t>(off));
        setX(r, rd, res, true);
        r.pc = nextPc;
        return true;
    }

    // 8. ADD / ADDS / SUB / SUBS immediate
    if ((raw & 0x1F000000u) == 0x11000000u) {
        bool is64 = (raw >> 31) != 0;
        bool isSub = bits(raw, 30, 30) != 0;
        bool setF = bits(raw, 29, 29) != 0;
        uint32_t sh = bits(raw, 23, 22);
        uint64_t imm = bits(raw, 21, 10);
        if (sh == 1u) imm <<= 12;
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        uint64_t a = getX(r, rn, true);
        uint32_t* fptr = setF ? &r.nzcv : nullptr;
        uint64_t res = isSub ? subWithFlags(a, imm, 1, is64, fptr)
                             : addWithFlags(a, imm, 0, is64, fptr);
        setX(r, rd, res, is64, !setF);
        r.pc = nextPc;
        return true;
    }

    // 9. MOVZ / MOVN / MOVK
    if ((raw & 0x1F800000u) == 0x12800000u) {
        bool is64 = (raw >> 31) != 0;
        uint32_t opc = bits(raw, 30, 29);
        uint32_t hw = bits(raw, 22, 21);
        uint64_t imm16 = bits(raw, 20, 5);
        uint32_t rd = raw & 31u;
        uint32_t shift = hw * 16u;
        uint64_t res = 0;
        if (opc == 0u) res = ~(imm16 << shift); // MOVN
        else if (opc == 2u) res = (imm16 << shift); // MOVZ
        else if (opc == 3u) res = (getX(r, rd) & ~(0xFFFFULL << shift)) | (imm16 << shift); // MOVK
        setX(r, rd, res, is64);
        r.pc = nextPc;
        return true;
    }

    // 10. Logical immediate (AND/ORR/EOR/ANDS)
    if ((raw & 0x1F800000u) == 0x12000000u) {
        bool is64 = (raw >> 31) != 0;
        uint32_t opc = bits(raw, 30, 29);
        uint32_t N = bits(raw, 22, 22);
        uint32_t immr = bits(raw, 21, 16);
        uint32_t imms = bits(raw, 15, 10);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        uint64_t imm = decodeBitmask(N, imms, immr, is64);
        uint64_t a = getX(r, rn);
        if (!is64) a = static_cast<uint32_t>(a);
        uint64_t res = 0;
        if (opc == 0u || opc == 3u) res = a & imm;
        else if (opc == 1u) res = a | imm;
        else res = a ^ imm;
        if (opc == 3u) {
            uint32_t f = 0;
            if (is64 ? (res >> 63) : ((res >> 31) & 1u)) f |= kFlagN;
            if ((is64 ? res : static_cast<uint32_t>(res)) == 0) f |= kFlagZ;
            r.nzcv = f;
            setX(r, rd, res, is64, false);
        } else {
            setX(r, rd, res, is64, true);
        }
        r.pc = nextPc;
        return true;
    }

    // 11. Bitfield (SBFM / BFM / UBFM)
    if ((raw & 0x1F800000u) == 0x13000000u) {
        bool is64 = (raw >> 31) != 0;
        uint32_t opc = bits(raw, 30, 29);
        uint32_t immr = bits(raw, 21, 16);
        uint32_t imms = bits(raw, 15, 10);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        uint32_t w = is64 ? 64u : 32u;
        uint64_t src = getX(r, rn);
        if (!is64) src = static_cast<uint32_t>(src);
        uint64_t dst = (opc == 1u) ? getX(r, rd) : 0ULL;
        if (!is64) dst = static_cast<uint32_t>(dst);
        uint64_t res = 0;
        if (imms >= immr) {
            uint32_t len = imms - immr + 1u;
            uint64_t mask = (len == 64u) ? ~0ULL : ((1ULL << len) - 1ULL);
            uint64_t field = (src >> immr) & mask;
            if (opc == 0u) res = static_cast<uint64_t>(sext(field, static_cast<int>(len)));
            else if (opc == 2u) res = field;
            else res = (dst & ~mask) | field;
        } else {
            uint32_t len = imms + 1u;
            uint32_t shift = w - immr;
            uint64_t mask = (len == 64u) ? ~0ULL : ((1ULL << len) - 1ULL);
            uint64_t field = src & mask;
            if (opc == 0u) {
                uint64_t top = static_cast<uint64_t>(sext(field, static_cast<int>(len)));
                res = top << shift;
            } else if (opc == 2u) {
                res = field << shift;
            } else {
                res = (dst & ~(mask << shift)) | (field << shift);
            }
        }
        setX(r, rd, res, is64);
        r.pc = nextPc;
        return true;
    }

    // 12. EXTR
    if ((raw & 0x1F800000u) == 0x13800000u) {
        bool is64 = (raw >> 31) != 0;
        uint32_t rm = bits(raw, 20, 16);
        uint32_t imms = bits(raw, 15, 10);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        uint64_t vn = getX(r, rn), vm = getX(r, rm);
        uint64_t res = 0;
        if (is64) {
            res = imms ? ((vm >> imms) | (vn << (64u - imms))) : vm;
        } else {
            uint64_t comb = (static_cast<uint64_t>(static_cast<uint32_t>(vn)) << 32) | static_cast<uint32_t>(vm);
            res = static_cast<uint32_t>(comb >> (imms & 31u));
        }
        setX(r, rd, res, is64);
        r.pc = nextPc;
        return true;
    }
    return false;
    }

    case 5u:
    case 13u: {
        // Data Processing - Register (op0 = x101)
    // 13. ADD / SUB shifted register
    if ((raw & 0x1F200000u) == 0x0B000000u) {
        bool is64 = (raw >> 31) != 0;
        bool isSub = bits(raw, 30, 30) != 0;
        bool setF = bits(raw, 29, 29) != 0;
        uint32_t stype = bits(raw, 23, 22);
        uint32_t rm = bits(raw, 20, 16);
        uint32_t samt = bits(raw, 15, 10);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        uint64_t a = getX(r, rn);
        uint64_t b = applyShift(getX(r, rm), stype, samt, is64);
        uint32_t* fptr = setF ? &r.nzcv : nullptr;
        uint64_t res = isSub ? subWithFlags(a, b, 1, is64, fptr)
                             : addWithFlags(a, b, 0, is64, fptr);
        setX(r, rd, res, is64);
        r.pc = nextPc;
        return true;
    }

    // 14. ADD / SUB extended register
    if ((raw & 0x1F200000u) == 0x0B200000u) {
        bool is64 = (raw >> 31) != 0;
        bool isSub = bits(raw, 30, 30) != 0;
        bool setF = bits(raw, 29, 29) != 0;
        uint32_t rm = bits(raw, 20, 16);
        uint32_t opt = bits(raw, 15, 13);
        uint32_t imm3 = bits(raw, 12, 10);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        uint64_t a = getX(r, rn, true);
        uint64_t b = applyExtend(getX(r, rm), opt, imm3);
        uint32_t* fptr = setF ? &r.nzcv : nullptr;
        uint64_t res = isSub ? subWithFlags(a, b, 1, is64, fptr)
                             : addWithFlags(a, b, 0, is64, fptr);
        setX(r, rd, res, is64, !setF);
        r.pc = nextPc;
        return true;
    }

    // 15. Logical shifted register (AND/BIC/ORR/ORN/EOR/EON/ANDS/BICS)
    if ((raw & 0x1F000000u) == 0x0A000000u) {
        bool is64 = (raw >> 31) != 0;
        uint32_t opc = bits(raw, 30, 29);
        uint32_t stype = bits(raw, 23, 22);
        bool inv = bits(raw, 21, 21) != 0;
        uint32_t rm = bits(raw, 20, 16);
        uint32_t samt = bits(raw, 15, 10);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        uint64_t a = getX(r, rn);
        uint64_t b = applyShift(getX(r, rm), stype, samt, is64);
        if (inv) b = ~b;
        if (!is64) { a = static_cast<uint32_t>(a); b = static_cast<uint32_t>(b); }
        uint64_t res = (opc == 0u || opc == 3u) ? (a & b) : (opc == 1u ? (a | b) : (a ^ b));
        if (opc == 3u) {
            uint32_t f = 0;
            if (is64 ? (res >> 63) : ((res >> 31) & 1u)) f |= kFlagN;
            if ((is64 ? res : static_cast<uint32_t>(res)) == 0) f |= kFlagZ;
            r.nzcv = f;
        }
        setX(r, rd, res, is64);
        r.pc = nextPc;
        return true;
    }

    // 16. Conditional select (CSEL / CSINC / CSINV / CSNEG)
    if ((raw & 0x1FE00800u) == 0x1A800000u) {
        bool is64 = (raw >> 31) != 0;
        bool isInv = bits(raw, 30, 30) != 0;
        bool isInc = bits(raw, 10, 10) != 0;
        uint32_t rm = bits(raw, 20, 16);
        uint32_t cond = bits(raw, 15, 12);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        uint64_t res;
        if (evalCond(cond, r.nzcv)) {
            res = getX(r, rn);
        } else {
            uint64_t m = getX(r, rm);
            if (isInv) m = ~m;
            if (isInc) m = m + 1ULL;
            res = m;
        }
        setX(r, rd, res, is64);
        r.pc = nextPc;
        return true;
    }

    // 17. Conditional compare (CCMP / CCMN reg & imm)
    if ((raw & 0x1FE00410u) == 0x1A400000u) {
        bool is64 = (raw >> 31) != 0;
        bool isSub = bits(raw, 30, 30) != 0;
        bool isImm = bits(raw, 11, 11) != 0;
        uint32_t rmOrImm = bits(raw, 20, 16);
        uint32_t cond = bits(raw, 15, 12);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t nzcvImm = raw & 0xFu;
        if (evalCond(cond, r.nzcv)) {
            uint64_t a = getX(r, rn);
            uint64_t b = isImm ? static_cast<uint64_t>(rmOrImm) : getX(r, rmOrImm);
            if (isSub) subWithFlags(a, b, 1, is64, &r.nzcv);
            else addWithFlags(a, b, 0, is64, &r.nzcv);
        } else {
            r.nzcv = nzcvImm << 28;
        }
        r.pc = nextPc;
        return true;
    }

    // 18. ADC / ADCS / SBC / SBCS
    if ((raw & 0x1FE0FC00u) == 0x1A000000u) {
        bool is64 = (raw >> 31) != 0;
        bool isSub = bits(raw, 30, 30) != 0;
        bool setF = bits(raw, 29, 29) != 0;
        uint32_t rm = bits(raw, 20, 16);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        uint64_t c = (r.nzcv & kFlagC) ? 1ULL : 0ULL;
        uint32_t* fptr = setF ? &r.nzcv : nullptr;
        uint64_t res = isSub ? subWithFlags(getX(r, rn), getX(r, rm), c, is64, fptr)
                             : addWithFlags(getX(r, rn), getX(r, rm), c, is64, fptr);
        setX(r, rd, res, is64);
        r.pc = nextPc;
        return true;
    }

    // 19. Data-processing 2-source (UDIV/SDIV/LSLV/LSRV/ASRV/RORV/CRC32*)
    if ((raw & 0x5FE00000u) == 0x1AC00000u) {
        bool is64 = (raw >> 31) != 0;
        uint32_t rm = bits(raw, 20, 16);
        uint32_t op2 = bits(raw, 15, 10);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        uint64_t a = getX(r, rn), b = getX(r, rm);
        uint64_t res = 0;
        if (op2 == 2u) { // UDIV
            if (is64) res = b ? (a / b) : 0ULL;
            else { uint32_t b32 = static_cast<uint32_t>(b); res = b32 ? (static_cast<uint32_t>(a) / b32) : 0u; }
        } else if (op2 == 3u) { // SDIV
            if (is64) {
                int64_t sa = static_cast<int64_t>(a), sb = static_cast<int64_t>(b);
                res = (sb == 0) ? 0ULL : ((sa == INT64_MIN && sb == -1) ? static_cast<uint64_t>(INT64_MIN) : static_cast<uint64_t>(sa / sb));
            } else {
                int32_t sa = static_cast<int32_t>(a), sb = static_cast<int32_t>(b);
                res = (sb == 0) ? 0u : ((sa == INT32_MIN && sb == -1) ? static_cast<uint32_t>(INT32_MIN) : static_cast<uint32_t>(sa / sb));
            }
        } else if (op2 >= 8u && op2 <= 11u) {
            res = applyShift(a, op2 - 8u, static_cast<uint32_t>(b), is64);
        } else if (op2 >= 16u && op2 <= 23u) { // CRC32B/H/W/X & CRC32CB/CH/CW/CX
            uint32_t poly = (op2 & 4u) ? 0x82F63B78u : 0xEDB88320u;
            uint32_t nbytes = 1u << (op2 & 3u);
            uint32_t crc = static_cast<uint32_t>(a);
            for (uint32_t bi = 0; bi < nbytes; ++bi) {
                crc ^= static_cast<uint8_t>(b >> (bi * 8u));
                for (int k = 0; k < 8; ++k) {
                    crc = (crc & 1u) ? ((crc >> 1) ^ poly) : (crc >> 1);
                }
            }
            setX(r, rd, crc, false);
            r.pc = nextPc;
            return true;
        } else {
            return false;
        }
        setX(r, rd, res, is64);
        r.pc = nextPc;
        return true;
    }

    // 20. Data-processing 1-source (RBIT/REV16/REV32/REV/CLZ/CLS)
    if ((raw & 0x5FFF0000u) == 0x5AC00000u) {
        bool is64 = (raw >> 31) != 0;
        uint32_t op = bits(raw, 15, 10);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        uint64_t a = getX(r, rn);
        uint64_t res = 0;
        if (op == 0u) { // RBIT
            uint32_t w = is64 ? 64u : 32u;
            for (uint32_t i = 0; i < w; ++i)
                if ((a >> i) & 1ULL) res |= 1ULL << (w - 1u - i);
        } else if (op == 1u) { // REV16
            uint32_t w = is64 ? 64u : 32u;
            for (uint32_t i = 0; i < w; i += 16u) {
                uint64_t b0 = (a >> i) & 0xFFULL, b1 = (a >> (i + 8u)) & 0xFFULL;
                res |= (b0 << (i + 8u)) | (b1 << i);
            }
        } else if (op == 2u) { // REV32 / REV(32)
            uint32_t lo = __builtin_bswap32(static_cast<uint32_t>(a));
            uint32_t hi = is64 ? __builtin_bswap32(static_cast<uint32_t>(a >> 32)) : 0u;
            res = (static_cast<uint64_t>(hi) << 32) | lo;
        } else if (op == 3u && is64) { // REV(64)
            res = __builtin_bswap64(a);
        } else if (op == 4u) { // CLZ
            if (is64) res = a ? static_cast<uint64_t>(__builtin_clzll(a)) : 64ULL;
            else { uint32_t a32 = static_cast<uint32_t>(a); res = a32 ? static_cast<uint64_t>(__builtin_clz(a32)) : 32ULL; }
        } else if (op == 5u) { // CLS
            if (is64) {
                uint64_t v = (a >> 63) ? ~a : a;
                res = v ? (static_cast<uint64_t>(__builtin_clzll(v)) - 1ULL) : 63ULL;
            } else {
                uint32_t a32 = static_cast<uint32_t>(a);
                uint32_t v = (a32 >> 31) ? ~a32 : a32;
                res = v ? (static_cast<uint64_t>(__builtin_clz(v)) - 1ULL) : 31ULL;
            }
        } else {
            return false;
        }
        setX(r, rd, res, is64);
        r.pc = nextPc;
        return true;
    }
    // 20b. ARMv8.3 Pointer Authentication 1-source (PACIA/PACIB/AUTIA/AUTIB/XPACI/XPACD)
    if ((raw & 0xFFFF0000u) == 0xDAC10000u) {
        uint32_t op = bits(raw, 15, 10);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        uint64_t ptr = getX(r, rd);
        uint64_t mod = getX(r, rn, true);
        if (op == 0u) setX(r, rd, hwPacIA(ptr, mod), true);
        else if (op == 1u) setX(r, rd, hwPacIB(ptr, mod), true);
        else if (op == 4u) setX(r, rd, hwAutIA(ptr, mod), true);
        else if (op == 5u) setX(r, rd, hwAutIB(ptr, mod), true);
        else if (op == 8u) setX(r, rd, hwPacIA(ptr, 0ULL), true);
        else if (op == 9u) setX(r, rd, hwPacIB(ptr, 0ULL), true);
        else if (op == 12u) setX(r, rd, hwAutIA(ptr, 0ULL), true);
        else if (op == 13u) setX(r, rd, hwAutIB(ptr, 0ULL), true);
        else if (op == 16u || op == 17u) setX(r, rd, hwXpacI(ptr), true);
        else return false;
        r.pc = nextPc;
        return true;
    }

    // 21. Data-processing 3-source (MADD/MSUB/SMADDL/SMSUBL/UMADDL/UMSUBL/SMULH/UMULH)
    if ((raw & 0x1F000000u) == 0x1B000000u) {
        bool is64 = (raw >> 31) != 0;
        uint32_t op31 = bits(raw, 23, 21);
        uint32_t rm = bits(raw, 20, 16);
        bool o0 = bits(raw, 15, 15) != 0;
        uint32_t ra = bits(raw, 14, 10);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rd = raw & 31u;
        uint64_t vn = getX(r, rn), vm = getX(r, rm), va = getX(r, ra);
        uint64_t res = 0;
        if (op31 == 0u) {
            res = o0 ? (va - vn * vm) : (va + vn * vm);
            setX(r, rd, res, is64);
        } else if (op31 == 1u && is64) {
            int64_t prod = static_cast<int64_t>(static_cast<int32_t>(vn)) * static_cast<int64_t>(static_cast<int32_t>(vm));
            res = o0 ? (va - static_cast<uint64_t>(prod)) : (va + static_cast<uint64_t>(prod));
            setX(r, rd, res, true);
        } else if (op31 == 5u && is64) {
            uint64_t prod = static_cast<uint64_t>(static_cast<uint32_t>(vn)) * static_cast<uint64_t>(static_cast<uint32_t>(vm));
            res = o0 ? (va - prod) : (va + prod);
            setX(r, rd, res, true);
        } else if (op31 == 2u && is64) {
            __int128 prod = static_cast<__int128>(static_cast<int64_t>(vn)) * static_cast<__int128>(static_cast<int64_t>(vm));
            setX(r, rd, static_cast<uint64_t>(prod >> 64), true);
        } else if (op31 == 6u && is64) {
            __uint128_t prod = static_cast<__uint128_t>(vn) * static_cast<__uint128_t>(vm);
            setX(r, rd, static_cast<uint64_t>(prod >> 64), true);
        } else {
            return false;
        }
        r.pc = nextPc;
        return true;
    }
    return false;
    }

    case 4u:
    case 6u:
    case 12u:
    case 14u: {
        // Loads & Stores (op0 = x1x0)
    // 22. Load/Store Pair (LDP / STP / LDPSW — integer & SIMD/FP)
    if ((raw & 0x3A000000u) == 0x28000000u) {
        uint32_t opc = bits(raw, 31, 30);
        bool isVec = bits(raw, 26, 26) != 0;
        uint32_t idxMode = bits(raw, 24, 23); // 0=NP, 1=post, 2=signed-off, 3=pre
        bool isLoad = bits(raw, 22, 22) != 0;
        int64_t imm7 = sext(bits(raw, 21, 15), 7);
        uint32_t rt2 = bits(raw, 14, 10);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rt = raw & 31u;
        uint32_t sz = isVec ? (4u << opc) : ((opc == 2u) ? 8u : 4u);
        int64_t off = imm7 * static_cast<int64_t>(sz);
        uint64_t base = getX(r, rn, true);
        uint64_t addr = (idxMode == 1u) ? base : static_cast<uint64_t>(static_cast<int64_t>(base) + off);
        if (isVec) {
            if (isLoad) {
                b_memset(r.v[rt], 0, 16);
                b_memset(r.v[rt2], 0, 16);
                b_memcpy(r.v[rt], reinterpret_cast<const void*>(addr), sz);
                b_memcpy(r.v[rt2], reinterpret_cast<const void*>(addr + sz), sz);
            } else {
                b_memcpy(reinterpret_cast<void*>(addr), r.v[rt], sz);
                b_memcpy(reinterpret_cast<void*>(addr + sz), r.v[rt2], sz);
            }
        } else {
            bool isSigned = (opc == 1u);
            if (isLoad) {
                uint64_t v1 = readMemU(addr, sz, isSigned);
                uint64_t v2 = readMemU(addr + sz, sz, isSigned);
                setX(r, rt, v1, opc != 0u);
                setX(r, rt2, v2, opc != 0u);
            } else {
                writeMemU(addr, sz, getX(r, rt));
                writeMemU(addr + sz, sz, getX(r, rt2));
            }
        }
        if (idxMode == 1u || idxMode == 3u) {
            setX(r, rn, static_cast<uint64_t>(static_cast<int64_t>(base) + off), true, true);
        }
        r.pc = nextPc;
        return true;
    }

    // 23. Load/Store Register (unsigned imm, unscaled/pre/post imm, register offset — int & vec)
    if ((raw & 0x3B000000u) == 0x39000000u ||
        (raw & 0x3B200000u) == 0x38000000u ||
        (raw & 0x3B200C00u) == 0x38200800u) {
        uint32_t sizeF = bits(raw, 31, 30);
        bool isVec = bits(raw, 26, 26) != 0;
        uint32_t opc = bits(raw, 23, 22);
        // PRFM (prefetch memory — unsigned imm / unscaled / register offset) is a hint NOP.
        if (!isVec && sizeF == 3u && opc == 2u) {
            r.pc = nextPc;
            return true;
        }
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rt = raw & 31u;
        uint32_t memSz = 1u << sizeF;
        if (isVec && (opc & 2u)) memSz = 16u;
        bool isLoad = isVec ? ((opc & 1u) != 0) : (opc != 0u);
        bool isSigned = !isVec && (opc >= 2u);
        bool dst64 = !isVec && (sizeF == 3u || opc == 2u);

        uint64_t base = getX(r, rn, true);
        uint64_t addr = base;
        int64_t wbOff = 0;
        uint32_t wbMode = 0; // 0=none, 1=post, 3=pre

        if ((raw & 0x3B000000u) == 0x39000000u) {
            // Unsigned immediate
            addr = base + static_cast<uint64_t>(bits(raw, 21, 10)) * memSz;
        } else if (bits(raw, 21, 21) == 1u && bits(raw, 11, 10) == 2u) {
            // Register offset
            uint32_t rm = bits(raw, 20, 16);
            uint32_t opt = bits(raw, 15, 13);
            uint32_t S = bits(raw, 12, 12);
            uint32_t sh = S ? (memSz == 16u ? 4u : sizeF) : 0u;
            addr = base + applyExtend(getX(r, rm), opt, sh);
        } else {
            // Unscaled / pre / post 9-bit signed offset
            int64_t imm9 = sext(bits(raw, 20, 12), 9);
            uint32_t m = bits(raw, 11, 10);
            if (m == 0u) addr = static_cast<uint64_t>(static_cast<int64_t>(base) + imm9);
            else if (m == 1u) { addr = base; wbOff = imm9; wbMode = 1u; }
            else if (m == 3u) { addr = static_cast<uint64_t>(static_cast<int64_t>(base) + imm9); wbOff = imm9; wbMode = 3u; }
            else return false;
        }

        if (isVec) {
            if (isLoad) {
                b_memset(r.v[rt], 0, 16);
                b_memcpy(r.v[rt], reinterpret_cast<const void*>(addr), memSz);
            } else {
                b_memcpy(reinterpret_cast<void*>(addr), r.v[rt], memSz);
            }
        } else {
            if (isLoad) setX(r, rt, readMemU(addr, memSz, isSigned), dst64);
            else writeMemU(addr, memSz, getX(r, rt));
        }
        if (wbMode) setX(r, rn, static_cast<uint64_t>(static_cast<int64_t>(base) + wbOff), true, true);
        r.pc = nextPc;
        return true;
    }

    // 24. PC-relative literal load (LDR / LDRSW / PRFM / LDR S/D/Q)
    if ((raw & 0x3B000000u) == 0x18000000u) {
        uint32_t opc = bits(raw, 31, 30);
        bool isVec = bits(raw, 26, 26) != 0;
        int64_t off = sext(bits(raw, 23, 5), 19) << 2;
        uint32_t rt = raw & 31u;
        uint64_t addr = static_cast<uint64_t>(static_cast<int64_t>(pc) + off);
        if (isVec) {
            uint32_t sz = 4u << opc;
            b_memset(r.v[rt], 0, 16);
            b_memcpy(r.v[rt], reinterpret_cast<const void*>(addr), sz);
        } else if (opc == 0u) setX(r, rt, readMemU(addr, 4, false), false);
        else if (opc == 1u) setX(r, rt, readMemU(addr, 8, false), true);
        else if (opc == 2u) setX(r, rt, readMemU(addr, 4, true), true);
        // opc == 3 && !isVec is PRFM literal (NOP)
        r.pc = nextPc;
        return true;
    }

    // 25a. CAS / CASA / CASL / CASAL (must be checked BEFORE generic 0x08000000!)
    if ((raw & 0x3FA07C00u) == 0x08A07C00u) {
        uint32_t sizeF = bits(raw, 31, 30);
        uint32_t rs = bits(raw, 20, 16);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rt = raw & 31u;
        uint64_t addr = getX(r, rn, true);
        uint64_t desired = getX(r, rt);
        if (sizeF == 3u) {
            uint64_t expected = getX(r, rs);
            __atomic_compare_exchange_n(reinterpret_cast<uint64_t*>(addr), &expected, desired,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            setX(r, rs, expected, true);
        } else if (sizeF == 2u) {
            uint32_t expected = static_cast<uint32_t>(getX(r, rs));
            __atomic_compare_exchange_n(reinterpret_cast<uint32_t*>(addr), &expected,
                                        static_cast<uint32_t>(desired),
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            setX(r, rs, expected, false);
        } else if (sizeF == 1u) {
            uint16_t expected = static_cast<uint16_t>(getX(r, rs));
            __atomic_compare_exchange_n(reinterpret_cast<uint16_t*>(addr), &expected,
                                        static_cast<uint16_t>(desired),
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            setX(r, rs, expected, false);
        } else {
            uint8_t expected = static_cast<uint8_t>(getX(r, rs));
            __atomic_compare_exchange_n(reinterpret_cast<uint8_t*>(addr), &expected,
                                        static_cast<uint8_t>(desired),
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            setX(r, rs, expected, false);
        }
        r.pc = nextPc;
        return true;
    }

    // 25b. CASP / CASPA / CASPL / CASPAL
    if ((raw & 0xBFA07C00u) == 0x08207C00u) {
        bool is64 = bits(raw, 30, 30) != 0;
        uint32_t rs = bits(raw, 20, 16);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rt = raw & 31u;
        uint64_t addr = getX(r, rn, true);
        if (is64) {
            unsigned __int128 exp = (static_cast<unsigned __int128>(getX(r, rs + 1)) << 64) | getX(r, rs);
            unsigned __int128 des = (static_cast<unsigned __int128>(getX(r, rt + 1)) << 64) | getX(r, rt);
            __atomic_compare_exchange_n(reinterpret_cast<unsigned __int128*>(addr), &exp, des,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            setX(r, rs, static_cast<uint64_t>(exp), true);
            setX(r, rs + 1, static_cast<uint64_t>(exp >> 64), true);
        } else {
            uint64_t exp = (static_cast<uint64_t>(static_cast<uint32_t>(getX(r, rs + 1))) << 32) |
                           static_cast<uint32_t>(getX(r, rs));
            uint64_t des = (static_cast<uint64_t>(static_cast<uint32_t>(getX(r, rt + 1))) << 32) |
                           static_cast<uint32_t>(getX(r, rt));
            __atomic_compare_exchange_n(reinterpret_cast<uint64_t*>(addr), &exp, des,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            setX(r, rs, static_cast<uint32_t>(exp), false);
            setX(r, rs + 1, static_cast<uint32_t>(exp >> 32), false);
        }
        r.pc = nextPc;
        return true;
    }

    // 25c. Load/Store Exclusive Pair (LDXP/LDAXP/STXP/STLXP) — hardware-atomic CAS monitor
    if ((raw & 0xBF800000u) == 0x88000000u && bits(raw, 21, 21) == 1u) {
        bool is64 = bits(raw, 30, 30) != 0;
        bool isLoad = bits(raw, 22, 22) != 0;
        uint32_t rs = bits(raw, 20, 16);
        uint32_t rt2 = bits(raw, 14, 10);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rt = raw & 31u;
        uint64_t addr = getX(r, rn, true);
        if (isLoad) {
            if (is64) {
                unsigned __int128 cur = __atomic_load_n(
                    reinterpret_cast<const unsigned __int128*>(addr), __ATOMIC_ACQUIRE);
                uint64_t v1 = static_cast<uint64_t>(cur);
                uint64_t v2 = static_cast<uint64_t>(cur >> 64);
                r.excl_addr = addr;
                r.excl_val = v1;
                r._reserved[0] = v2;
                r.excl_valid = 16u;
                setX(r, rt, v1, true);
                setX(r, rt2, v2, true);
            } else {
                uint64_t cur = __atomic_load_n(
                    reinterpret_cast<const uint64_t*>(addr), __ATOMIC_ACQUIRE);
                uint32_t v1 = static_cast<uint32_t>(cur);
                uint32_t v2 = static_cast<uint32_t>(cur >> 32);
                r.excl_addr = addr;
                r.excl_val = v1;
                r._reserved[0] = v2;
                r.excl_valid = 8u | 0x80u;
                setX(r, rt, v1, false);
                setX(r, rt2, v2, false);
            }
        } else {
            bool ok = false;
            if (is64) {
                if (r.excl_valid == 16u && r.excl_addr == addr) {
                    unsigned __int128 exp =
                        (static_cast<unsigned __int128>(r._reserved[0]) << 64) | r.excl_val;
                    unsigned __int128 des =
                        (static_cast<unsigned __int128>(getX(r, rt2)) << 64) | getX(r, rt);
                    ok = __atomic_compare_exchange_n(
                        reinterpret_cast<unsigned __int128*>(addr), &exp, des,
                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                }
            } else {
                if (r.excl_valid == (8u | 0x80u) && r.excl_addr == addr) {
                    uint64_t exp = (static_cast<uint64_t>(static_cast<uint32_t>(r._reserved[0])) << 32) |
                                   static_cast<uint32_t>(r.excl_val);
                    uint64_t des = (static_cast<uint64_t>(static_cast<uint32_t>(getX(r, rt2))) << 32) |
                                   static_cast<uint32_t>(getX(r, rt));
                    ok = __atomic_compare_exchange_n(
                        reinterpret_cast<uint64_t*>(addr), &exp, des,
                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                }
            }
            r.excl_valid = 0u;
            r.excl_addr = 0ULL;
            setX(r, rs, ok ? 0ULL : 1ULL, false);
        }
        r.pc = nextPc;
        return true;
    }

    // 25d. Load-Acquire / Store-Release / Exclusive Single (LDAR/STLR/LDXR/LDAXR/STXR/STLXR)
    if ((raw & 0x3F200000u) == 0x08000000u) {
        uint32_t sizeF = bits(raw, 31, 30);
        uint32_t memSz = 1u << sizeF;
        bool isLoad = bits(raw, 22, 22) != 0;
        bool isExcl = bits(raw, 23, 23) == 0u;
        uint32_t rs = bits(raw, 20, 16);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rt = raw & 31u;
        uint64_t addr = getX(r, rn, true);
        if (isLoad) {
            uint64_t val = 0;
            if (sizeF == 3u) val = __atomic_load_n(reinterpret_cast<const uint64_t*>(addr), __ATOMIC_ACQUIRE);
            else if (sizeF == 2u) val = __atomic_load_n(reinterpret_cast<const uint32_t*>(addr), __ATOMIC_ACQUIRE);
            else if (sizeF == 1u) val = __atomic_load_n(reinterpret_cast<const uint16_t*>(addr), __ATOMIC_ACQUIRE);
            else val = __atomic_load_n(reinterpret_cast<const uint8_t*>(addr), __ATOMIC_ACQUIRE);
            if (isExcl) {
                r.excl_addr = addr;
                r.excl_val = val;
                r.excl_valid = memSz;
            }
            setX(r, rt, val, sizeF == 3u);
        } else if (isExcl) {
            bool ok = false;
            if (r.excl_valid == memSz && r.excl_addr == addr) {
                uint64_t des = getX(r, rt);
                if (sizeF == 3u) {
                    uint64_t exp = r.excl_val;
                    ok = __atomic_compare_exchange_n(reinterpret_cast<uint64_t*>(addr), &exp, des,
                                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                } else if (sizeF == 2u) {
                    uint32_t exp = static_cast<uint32_t>(r.excl_val);
                    ok = __atomic_compare_exchange_n(reinterpret_cast<uint32_t*>(addr), &exp,
                                                     static_cast<uint32_t>(des),
                                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                } else if (sizeF == 1u) {
                    uint16_t exp = static_cast<uint16_t>(r.excl_val);
                    ok = __atomic_compare_exchange_n(reinterpret_cast<uint16_t*>(addr), &exp,
                                                     static_cast<uint16_t>(des),
                                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                } else {
                    uint8_t exp = static_cast<uint8_t>(r.excl_val);
                    ok = __atomic_compare_exchange_n(reinterpret_cast<uint8_t*>(addr), &exp,
                                                     static_cast<uint8_t>(des),
                                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                }
            }
            r.excl_valid = 0u;
            r.excl_addr = 0ULL;
            setX(r, rs, ok ? 0ULL : 1ULL, false);
        } else {
            uint64_t des = getX(r, rt);
            if (sizeF == 3u) __atomic_store_n(reinterpret_cast<uint64_t*>(addr), des, __ATOMIC_RELEASE);
            else if (sizeF == 2u) __atomic_store_n(reinterpret_cast<uint32_t*>(addr), static_cast<uint32_t>(des), __ATOMIC_RELEASE);
            else if (sizeF == 1u) __atomic_store_n(reinterpret_cast<uint16_t*>(addr), static_cast<uint16_t>(des), __ATOMIC_RELEASE);
            else __atomic_store_n(reinterpret_cast<uint8_t*>(addr), static_cast<uint8_t>(des), __ATOMIC_RELEASE);
        }
        r.pc = nextPc;
        return true;
    }

    // 25e. LDAPR (Load-Acquire RCpc register)
    if ((raw & 0x3FFFFC00u) == 0x38BFC000u) {
        uint32_t sizeF = bits(raw, 31, 30);
        uint32_t memSz = 1u << sizeF;
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rt = raw & 31u;
        uint64_t val = readMemU(getX(r, rn, true), memSz, false);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        setX(r, rt, val, sizeF == 3u);
        r.pc = nextPc;
        return true;
    }

    // 26. LSE Atomics (LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP — 8/16/32/64-bit)
    if ((raw & 0x3B200C00u) == 0x38200000u) {
        uint32_t sizeF = bits(raw, 31, 30);
        uint32_t rs = bits(raw, 20, 16);
        uint32_t opc = bits(raw, 15, 12);
        uint32_t rn = bits(raw, 9, 5);
        uint32_t rt = raw & 31u;
        uint64_t addr = getX(r, rn, true);
        uint64_t v = getX(r, rs);
        auto doAtomic = [&](auto* p, auto tv) -> uint64_t {
            using T = decltype(tv);
            using ST = typename SignedInt<T>::type;
            if (opc == 0u) return __atomic_fetch_add(p, tv, __ATOMIC_ACQ_REL);
            if (opc == 1u) return __atomic_fetch_and(p, static_cast<T>(~tv), __ATOMIC_ACQ_REL);
            if (opc == 2u) return __atomic_fetch_xor(p, tv, __ATOMIC_ACQ_REL);
            if (opc == 3u) return __atomic_fetch_or(p, tv, __ATOMIC_ACQ_REL);
            if (opc == 8u) return __atomic_exchange_n(p, tv, __ATOMIC_ACQ_REL);
            // SMAX(4)/SMIN(5)/UMAX(6)/UMIN(7) via CAS loop
            T cur = __atomic_load_n(p, __ATOMIC_ACQUIRE);
            for (;;) {
                T nxt = cur;
                if (opc == 4u) nxt = (static_cast<ST>(tv) > static_cast<ST>(cur)) ? tv : cur;
                else if (opc == 5u) nxt = (static_cast<ST>(tv) < static_cast<ST>(cur)) ? tv : cur;
                else if (opc == 6u) nxt = (tv > cur) ? tv : cur;
                else if (opc == 7u) nxt = (tv < cur) ? tv : cur;
                if (__atomic_compare_exchange_n(p, &cur, nxt, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                    return cur;
            }
        };
        uint64_t old = 0;
        if (sizeF == 3u) old = doAtomic(reinterpret_cast<uint64_t*>(addr), static_cast<uint64_t>(v));
        else if (sizeF == 2u) old = doAtomic(reinterpret_cast<uint32_t*>(addr), static_cast<uint32_t>(v));
        else if (sizeF == 1u) old = doAtomic(reinterpret_cast<uint16_t*>(addr), static_cast<uint16_t>(v));
        else old = doAtomic(reinterpret_cast<uint8_t*>(addr), static_cast<uint8_t>(v));
        setX(r, rt, old, sizeF == 3u);
        r.pc = nextPc;
        return true;
    }
    // AdvSIMD LD1..ST4 structures (op0 = 0110) fall through to stepArm64FpSimd
    return stepArm64FpSimd(r, raw, pc);
    }

    default:
        return stepArm64FpSimd(r, raw, pc);
    }
}

// Extract / restore FPSIMD context (v0..v31, fpsr, fpcr) from AArch64 ucontext_t
struct FpsimdCtx {
    uint32_t magic;
    uint32_t size;
    uint32_t fpsr;
    uint32_t fpcr;
    uint8_t vregs[32][16];
};

static FpsimdCtx* findFpsimdCtx(void* uctx_p) {
    auto* p = static_cast<uint8_t*>(uctx_p) + 464; // uc_mcontext.__reserved
    for (int i = 0; i < 16; ++i) {
        uint32_t magic = 0, sz = 0;
        b_memcpy(&magic, p, 4);
        b_memcpy(&sz, p + 4, 4);
        if (magic == 0x46508001u /* FPSIMD_MAGIC */ && sz >= sizeof(FpsimdCtx)) {
            return reinterpret_cast<FpsimdCtx*>(p);
        }
        if (magic == 0 || sz < 8 || sz > 65536) break;
        p += sz;
    }
    return nullptr;
}

static inline void copyCpuToHybrid(const arm64_jit::Arm64CpuState& cpu, HybridGuestRegs& regs) {
    b_memcpy(regs.x, cpu.x, sizeof(regs.x));
    regs.sp = cpu.sp;
    regs.pc = cpu.pc;
    regs.nzcv = cpu.nzcv;
    regs.fpsr = cpu.fpsr;
    regs.fpcr = cpu.fpcr;
    regs.pause_flag = 0;
    b_memcpy(regs.v, cpu.v, sizeof(regs.v));
}

static inline void copyHybridToCpu(const HybridGuestRegs& regs, arm64_jit::Arm64CpuState& cpu) {
    b_memcpy(cpu.x, regs.x, sizeof(regs.x));
    cpu.sp = regs.sp;
    cpu.pc = regs.pc;
    cpu.nzcv = regs.nzcv;
    cpu.fpsr = regs.fpsr;
    cpu.fpcr = regs.fpcr;
    b_memcpy(cpu.v, regs.v, sizeof(regs.v));
}

bool dispatchL2bFromCpu_impl(uint32_t symId, arm64_jit::Arm64CpuState& cpu) {
    HybridGuestRegs tmp;
    copyCpuToHybrid(cpu, tmp);
    if (!tryExecL2bWasm(symId, &tmp)) return false;
    copyHybridToCpu(tmp, cpu);
    return true;
}

static __attribute__((noinline)) int dispatchL3FromCpu(arm64_jit::Arm64CpuState& cpu,
                                                       const hybrid_exec_range* range,
                                                       bool* outNeverL3 = nullptr) {
    HybridGuestRegs tmp;
    copyCpuToHybrid(cpu, tmp);
    int rc = tryExecL3Dbt(&tmp, range, outNeverL3);
    if (rc == 0) return 0;
    copyHybridToCpu(tmp, cpu);
    return rc;
}


struct ActiveThreadSlot;
struct ActiveCpuFrame {
    ActiveThreadSlot* slot;
    uint64_t* regs34;
    uint64_t* curPcPtr;
    uint32_t* nzcvPtr;
    uint8_t (*fpVregs)[16];
    uint32_t* fpsrPtr;
    uint32_t* fpcrPtr;
    IrFaultCursor cursor;
    ActiveCpuFrame* next;
};

struct ActiveThreadSlot {
    uint64_t tpidr;
    ActiveCpuFrame* top;
};

static constexpr uint32_t kActiveSlotCount = 2048u;
static constexpr uint32_t kActiveSlotMask  = kActiveSlotCount - 1u;
static ActiveThreadSlot g_active_slots[kActiveSlotCount];

static inline uint64_t readActiveTpidr() {
    uint64_t v = 0;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v));
    return v;
}

static inline ActiveThreadSlot* findOrAllocActiveSlot(uint64_t tp, bool create) {
    if (!tp) return nullptr;
    uint32_t h = static_cast<uint32_t>((tp >> 4) ^ (tp >> 14)) & kActiveSlotMask;
    for (uint32_t step = 0; step < kActiveSlotCount; ++step) {
        uint32_t idx = (h + step) & kActiveSlotMask;
        uint64_t cur = __atomic_load_n(&g_active_slots[idx].tpidr, __ATOMIC_ACQUIRE);
        if (cur == tp) return &g_active_slots[idx];
        if (cur == 0ULL) {
            if (!create) return nullptr;
            uint64_t expected = 0ULL;
            if (__atomic_compare_exchange_n(&g_active_slots[idx].tpidr, &expected, tp, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return &g_active_slots[idx];
            }
            if (expected == tp) return &g_active_slots[idx];
        }
    }
    if (!create) return nullptr;
    // Fallback if >2048 historical thread TLS pointers were ever seen: recycle an idle slot.
    for (uint32_t step = 0; step < kActiveSlotCount; ++step) {
        uint32_t idx = (h + step) & kActiveSlotMask;
        if (__atomic_load_n(&g_active_slots[idx].top, __ATOMIC_ACQUIRE) == nullptr) {
            uint64_t cur = __atomic_load_n(&g_active_slots[idx].tpidr, __ATOMIC_ACQUIRE);
            if (__atomic_compare_exchange_n(&g_active_slots[idx].tpidr, &cur, tp, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return &g_active_slots[idx];
            }
        }
    }
    return nullptr;
}

static inline void pushActiveCpu(ActiveCpuFrame* f, uint64_t* regs34,
                                 uint64_t* curPcPtr, uint32_t* nzcvPtr,
                                 uint8_t (*fpVregs)[16], uint32_t* fpsrPtr, uint32_t* fpcrPtr) {
    ActiveThreadSlot* sl = findOrAllocActiveSlot(readActiveTpidr(), true);
    f->slot = sl;
    f->regs34 = regs34;
    f->curPcPtr = curPcPtr;
    f->nzcvPtr = nzcvPtr;
    f->fpVregs = fpVregs;
    f->fpsrPtr = fpsrPtr;
    f->fpcrPtr = fpcrPtr;
    f->cursor.pageBase = 0ULL;
    f->cursor.pageIr = nullptr;
    f->cursor.curIns = nullptr;
    if (sl) {
        f->next = __atomic_load_n(&sl->top, __ATOMIC_RELAXED);
        __atomic_store_n(&sl->top, f, __ATOMIC_RELEASE);
    } else {
        f->next = nullptr;
    }
}

static inline void popActiveCpu(ActiveCpuFrame* f) {
    if (f && f->slot) {
        __atomic_store_n(&f->slot->top, f->next, __ATOMIC_RELEASE);
    }
}

static int translateBridgeFault(void* uctx_p) {
    if (!uctx_p) return 0;
    ActiveThreadSlot* sl = findOrAllocActiveSlot(readActiveTpidr(), false);
    if (!sl) return 0;
    ActiveCpuFrame* frame = __atomic_load_n(&sl->top, __ATOMIC_ACQUIRE);
    if (!frame || !frame->regs34 || !frame->fpVregs) return 0;
    __atomic_store_n(&sl->top, frame->next, __ATOMIC_RELEASE);
    uint64_t faultPc = *frame->curPcPtr;
    const IrInsn* faultIns = frame->cursor.curIns;
    const IrInsn* faultPageIr = frame->cursor.pageIr;
    if (faultIns && faultPageIr) {
        faultPc = frame->cursor.pageBase + (static_cast<uint64_t>(faultIns - faultPageIr) << 2);
    }
    auto* uc = static_cast<uint8_t*>(uctx_p);
    b_memcpy(uc + 184, frame->regs34, 31u * sizeof(uint64_t));
    b_memcpy(uc + 432, &frame->regs34[31], 8);
    b_memcpy(uc + 440, &faultPc, 8);
    uint64_t pstate = 0;
    b_memcpy(&pstate, uc + 448, 8);
    pstate = (pstate & ~0xF0000000ULL) | (*frame->nzcvPtr & 0xF0000000ULL);
    b_memcpy(uc + 448, &pstate, 8);
    FpsimdCtx* fpCtx = findFpsimdCtx(uctx_p);
    if (fpCtx) {
        fpCtx->fpsr = frame->fpsrPtr ? *frame->fpsrPtr : 0u;
        fpCtx->fpcr = frame->fpcrPtr ? *frame->fpcrPtr : 0u;
        b_memcpy(fpCtx->vregs, frame->fpVregs, 32u * 16u);
    }
    return 1;
}

static bool isProtectedGameEngine(const char* path) {
    if (!path || !path[0]) return false;
    for (size_t i = 0; path[i]; ++i) {
        if (path[i] == '/') {
            const char* f = path + i + 1;
            if ((f[0]=='l'&&f[1]=='i'&&f[2]=='b'&&f[3]=='i'&&f[4]=='l'&&f[5]=='2'&&f[6]=='c'&&f[7]=='p'&&f[8]=='p'&&f[9]=='.') ||
                (f[0]=='l'&&f[1]=='i'&&f[2]=='b'&&f[3]=='u'&&f[4]=='n'&&f[5]=='i'&&f[6]=='t'&&f[7]=='y'&&f[8]=='.')) {
                return true;
            }
        }
    }
    return false;
}

static bool isSafeCalleeForProtectedEngine(uintptr_t targetPc, uint64_t arg0) {
    // All protector-sensitive libc APIs (open/fopen/mmap/stat/access/pread/fread),
    // libdl.so, ld-android.so, and unknown/protector hooks return kNfNone, so any
    // non-kNfNone callee (including kNfCallReentrant / kNfCallLibart / kNfCallSpill2)
    // is safe to promote to a zero-SIGSEGV continuation trampoline.
    uint8_t nf = lookupNativeFast(targetPc);
    if (nf != kNfNone && nf != kNfMustExitBr) return true;
    // Pure concurrency/time raw syscall(nr, ...): futex(98), clock_gettime(113),
    // sched_yield(124), getpid(172), gettid(178) never inspect LR or touch files/maps.
    uintptr_t scAddr = getLibcSyscallAddr();
    if (scAddr && targetPc == scAddr) {
        return arg0 == 98ULL || arg0 == 113ULL || arg0 == 124ULL ||
               arg0 == 172ULL || arg0 == 178ULL;
    }
    return false;
}

static bool isProtectorForLr(const char* path) {
    // Allow Blizzard's standalone TACT CDN downloader service (libtact*.so) to use
    // zero-SIGSEGV continuation trampolines so it binds well within its 10s timeout.
    if (path && path[0]) {
        for (size_t i = 0; path[i]; ++i) {
            if (path[i] == '/' && path[i + 1] == 'l' && path[i + 2] == 'i' &&
                path[i + 3] == 'b' && path[i + 4] == 't' && path[i + 5] == 'a' &&
                path[i + 6] == 'c' && path[i + 7] == 't') {
                return false;
            }
        }
    }
    // Share the single hot-updatable denylist (built-in + OTA rules.sbpack) from superblock_pack!
    // Protectors like NetEase Protect (Hearthstone) inspect LR across both libunity.so and
    // libil2cpp.so when loading encrypted assets (global-metadata.dat).
    return superblockPackShouldSkipRegNat(path);
}

static int handleFault(void* uctx_p, const hybrid_exec_range* initRange) {
    auto* uc = static_cast<uint8_t*>(uctx_p);
    alignas(16) uint64_t reg[34];
    b_memcpy(reg, uc + 184, 31u * sizeof(uint64_t));
    b_memcpy(&reg[31], uc + 432, 8); // SP
    reg[32] = 0ULL;                  // XZR read source (always 0)
    reg[33] = 0ULL;                  // XZR write sink

    uint64_t curPc = 0;
    b_memcpy(&curPc, uc + 440, 8);
    profRecordSegvSource(curPc, reg[30]);
    profRecordEntry(false);
    uint64_t pstate = 0;
    b_memcpy(&pstate, uc + 448, 8);
    uint32_t nzcv = static_cast<uint32_t>(pstate & 0xF0000000ULL);

    arm64_jit::Arm64CpuState cpu;
    cpu.exit_reason = 0;
    cpu.tpidr_el0 = 0;
    cpu.fault_addr = 0;
    cpu.excl_valid = 0;
    FpsimdCtx* fpCtx = findFpsimdCtx(uctx_p);
    if (fpCtx) {
        cpu.fpsr = fpCtx->fpsr;
        cpu.fpcr = fpCtx->fpcr;
        b_memcpy(cpu.v, fpCtx->vregs, sizeof(cpu.v));
    } else {
        cpu.fpsr = 0;
        cpu.fpcr = 0;
    }

    ActiveCpuFrame activeFrame;
    pushActiveCpu(&activeFrame, reg, &curPc, &nzcv, cpu.v, &cpu.fpsr, &cpu.fpcr);
    uint64_t* prevLiveSp = nullptr;
    const uint64_t* prevLiveRegs = nullptr;
    if (g_api && g_api->bind_live_cpu) {
        g_api->bind_live_cpu(&reg[31], reg, &prevLiveSp, &prevLiveRegs);
    }

    uint64_t origSigmask = 0;
    b_memcpy(&origSigmask, uc + 40, 8);
    origSigmask &= ~((1ULL << 10) | (1ULL << 30));
    AsyncSigGuard sigGuard{origSigmask, false};

    // 0. Lazily scan unsigned ELF .dynsym + .eh_frame & install dlsym GOT hooks
    svbox_hr::ensureRangeScanned(initRange);
    hybridLinkerOnUnsignedMapped(initRange);
    uintptr_t curRangeLo = initRange ? initRange->lo : 0;
    uintptr_t curRangeHi = initRange ? initRange->hi : 0;
    bool curHasL2b = (__atomic_load_n(&g_l2b_sym_count, __ATOMIC_RELAXED) > 0u);

    // 1. Check L2-B Source-Compiled Wasm export match!
    if (__builtin_expect(curHasL2b, 0)) {
        uint32_t l2bSym = svbox_hr::lookupL2bSym(curPc);
        if (l2bSym != kL2bSymNone) {
            sigGuard.ensureUnblocked();
            b_memcpy(cpu.x, reg, sizeof(cpu.x));
            cpu.sp = reg[31];
            cpu.pc = curPc;
            cpu.nzcv = nzcv;
            if (svbox_hr::dispatchL2bFromCpu(l2bSym, cpu)) {
                b_memcpy(reg, cpu.x, sizeof(cpu.x));
                reg[31] = cpu.sp;
                curPc = cpu.pc;
                nzcv = cpu.nzcv;
                goto writeback_and_resume;
            }
        }
    }

    // 2. Check L3 Hot-Function FORT OH_JSVM Wasm DBT promotion!
    {
        int rpcSt = __atomic_load_n(&g_rpc_state, __ATOMIC_RELAXED);
        if (rpcSt == 0 || (rpcSt == 1 && g_fort_ready)) {
            b_memcpy(cpu.x, reg, sizeof(cpu.x));
            cpu.sp = reg[31];
            cpu.pc = curPc;
            cpu.nzcv = nzcv;
            int l3rc = dispatchL3FromCpu(cpu, initRange);
            if (l3rc != 0) {
                b_memcpy(reg, cpu.x, sizeof(cpu.x));
                reg[31] = cpu.sp;
                curPc = cpu.pc;
                nzcv = cpu.nzcv;
                if (l3rc == 1) goto writeback_and_resume;
                // l3rc == 2: clean partial-progress side-exit -> continue from new curPc in MT-SB!
            }
        }
    }

    // 3. Phase 2 + 3: Pre-Signed ARM64 Assembly Fast Core + Layer A/B Superblocks!
    __atomic_fetch_add(&g_interp_calls_unsynced, 1ULL, __ATOMIC_RELAXED);
    {
        AsmExecCtx asmCtx{};
        asmCtx.reg = reg;
        asmCtx.curPc = curPc;
        asmCtx.nzcv = nzcv;
        asmCtx.cpu = &cpu;
        asmCtx.vregs = &cpu.v[0][0];
        asmCtx.faultCur = &activeFrame.cursor;
        asmCtx.curRangeLo = curRangeLo;
        asmCtx.curRangeHi = curRangeHi;
        asmCtx.stopSentinel = 0ULL;
        asmCtx.sigGuard = &sigGuard;
        asmCtx.onBridgeStack = 0u;
        asmCtx.hasL2b = curHasL2b ? 1u : 0u;
        asmCtx.branchTicks = static_cast<uint32_t>(-32);
        asmCtx.sigCtxAddr = reinterpret_cast<uint64_t>(uc);
        asmCtx.layerAInsns = 0ULL;
        int rc = svbox_asm_exec_run(&asmCtx);
        if (asmCtx.layerAInsns) {
            __atomic_fetch_add(&g_prof_layera_insns, asmCtx.layerAInsns, __ATOMIC_RELAXED);
        }
        curPc = asmCtx.curPc;
        nzcv = static_cast<uint32_t>(asmCtx.nzcv);
        if (__builtin_expect(rc == kIrUnsupInsn, 0)) {
            if (g_api && g_api->log_event) {
                uint32_t bad = *reinterpret_cast<const uint32_t*>(curPc);
                hybrid_exec_range nr;
                const char* badPath = initRange ? initRange->path : "?";
                if (g_api->find_range && g_api->find_range(curPc, &nr) && nr.path[0]) {
                    badPath = nr.path;
                }
                g_api->log_event("UNSUP_INSN", badPath, curPc, bad);
            }
            sigGuard.reblockAndSave(uc);
            if (g_api && g_api->bind_live_cpu) {
                g_api->bind_live_cpu(prevLiveSp, prevLiveRegs, nullptr, nullptr);
            }
            popActiveCpu(&activeFrame);
            return 0;
        }
    }

writeback_and_resume:
    // Tail-call guard on SIGSEGV exit path: if unsigned code tail-called B free/realloc/malloc
    // (or operator delete) with an Arena-owned pointer, handle it in-bridge so Scudo never sees it.
    if (curPc >= 0x10000ULL && !inUnsignedRanges(curPc)) {
        uint8_t exitNf = lookupNativeFast(static_cast<uintptr_t>(curPc));
        if (exitNf >= kNfArenaMalloc && exitNf <= kNfArenaCppNew) {
            if (arenaExecLibcAlloc(exitNf, reg)) {
                curPc = reg[30];
            }
        }
    }
    // Zero-SIGSEGV Continuation Trampoline Promotion:
    // When exiting a SIGSEGV frame into signed native code (curPc) with an unsigned BL/BLR
    // return address (reg[30]), rewrite LR to a pre-signed continuation trampoline!
    // When the signed callee RETs, it enters BridgeStack with ZERO SIGSEGV so all subsequent
    // calls in this thread run completely signal-free!
    if (curPc >= 0x10000ULL && !inUnsignedRanges(curPc) &&
        reg[30] >= 0x10000ULL && (reg[30] >> 48) == 0ULL && !isTrampAddr(reg[30])) {
        hybrid_exec_range lrRng;
        if (inUnsignedRanges(reg[30], &lrRng) &&
            lookupNativeFast(static_cast<uintptr_t>(curPc)) != kNfMustExitBr &&
            !isArtManagedCallerForLr(lrRng.path, static_cast<uintptr_t>(curPc)) &&
            (!isProtectorForLr(lrRng.path) ||
             (isProtectedGameEngine(lrRng.path) &&
              isSafeCalleeForProtectedEngine(static_cast<uintptr_t>(curPc), reg[0])))) {
            uint32_t prevInsn = (reg[30] >= lrRng.lo + 4ULL)
                ? *reinterpret_cast<const uint32_t*>(reg[30] - 4ULL) : 0u;
            bool isBlOrBlr = ((prevInsn & 0xFC000000u) == 0x94000000u) ||
                             ((prevInsn & 0xFFFFFC1Fu) == 0xD63F0000u);
            if (isBlOrBlr) {
                reg[30] = reinterpret_cast<uint64_t>(allocContTrampSlot(reg[30]));
            }
        }
        // If we are exiting to signed code with raw unsigned LR (not promoted), record it
        // so the subsequent return SIGSEGV attributes to the exact signed callee!
        if (!isTrampAddr(reg[30]) && inUnsignedRanges(reg[30])) {
            profRecordNativeExit(curPc, reg[30]);
        }
    }
    sigGuard.reblockAndSave(uc);
    if (g_api && g_api->bind_live_cpu) {
        g_api->bind_live_cpu(prevLiveSp, prevLiveRegs, nullptr, nullptr);
    }
    popActiveCpu(&activeFrame);
    b_memcpy(uc + 184, reg, 31u * sizeof(uint64_t));
    b_memcpy(uc + 432, &reg[31], 8);
    b_memcpy(uc + 440, &curPc, 8);
    pstate = (pstate & ~0xF0000000ULL) | (nzcv & 0xF0000000ULL);
    b_memcpy(uc + 448, &pstate, 8);
    if (fpCtx) {
        fpCtx->fpsr = cpu.fpsr;
        fpCtx->fpcr = cpu.fpcr;
        b_memcpy(fpCtx->vregs, cpu.v, sizeof(cpu.v));
    }
    return 1;
}

} // namespace


namespace svbox_hr {

namespace {
struct ProfFbSlot {
    uint32_t maskKey;
    uint32_t sampleWord;
    uint64_t count;
};
struct ProfSegvSrcSlot {
    uint64_t srcPc; // key: exact signed PC (bits [63:2]) | kind in bits [1:0] (1=Call, 2=Ret, 3=Other)
    uint64_t count;
};
struct ProfLastExitSlot {
    uint64_t tpidr;
    uint64_t signedPc;
    uint64_t returnLr;
};
constexpr uint32_t kProfFbSlots = 64u;
constexpr uint32_t kProfSegvSlots = 64u;
constexpr uint32_t kProfExitSlots = 128u;
static uint64_t g_prof_tramp = 0ULL;
static uint64_t g_prof_sigsegv = 0ULL;
static uint64_t g_prof_fb_total = 0ULL;
static uint64_t g_prof_next_log = 5000ULL;
static ProfFbSlot g_prof_fb[kProfFbSlots];
static ProfSegvSrcSlot g_prof_segv_src[kProfSegvSlots];
static ProfLastExitSlot g_prof_last_exit[kProfExitSlots];
static HrLock g_prof_maps_lock{};

static inline uint64_t profReadTpidr() {
    uint64_t v = 0;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v));
    return v;
}

static void profResolveMapsBatch(const uint64_t* pcs, int n,
                                 char outNames[8][64], uint64_t outOffs[8]) {
    for (int i = 0; i < n; ++i) {
        outNames[i][0] = '?'; outNames[i][1] = '\0';
        outOffs[i] = pcs[i];
    }
    if (!g_api || !g_api->raw_syscall) return;
    lock_acquire(&g_prof_maps_lock);
    long fd = g_api->raw_syscall(__NR_openat, -100, reinterpret_cast<long>("/proc/self/maps"),
                                 0x80000 /* O_RDONLY|O_CLOEXEC */, 0, 0, 0);
    if (fd >= 0) {
        static char mbuf[8192];
        size_t carry = 0;
        int remaining = n;
        for (; remaining > 0; ) {
            long nr = g_api->raw_syscall(__NR_read, fd, reinterpret_cast<long>(mbuf + carry),
                                         static_cast<long>(sizeof(mbuf) - 1 - carry), 0, 0, 0);
            if (nr <= 0) break;
            size_t tot = carry + static_cast<size_t>(nr);
            size_t pos = 0;
            while (pos < tot && remaining > 0) {
                size_t nl = pos;
                while (nl < tot && mbuf[nl] != '\n') ++nl;
                if (nl == tot) break;
                auto parseHex = [&](size_t& idx) -> uint64_t {
                    uint64_t v = 0;
                    while (idx < nl) {
                        char c = mbuf[idx];
                        if (c >= '0' && c <= '9') v = (v << 4) | static_cast<uint64_t>(c - '0');
                        else if (c >= 'a' && c <= 'f') v = (v << 4) | static_cast<uint64_t>(c - 'a' + 10);
                        else if (c >= 'A' && c <= 'F') v = (v << 4) | static_cast<uint64_t>(c - 'A' + 10);
                        else break;
                        ++idx;
                    }
                    return v;
                };
                size_t cur = pos;
                uint64_t lo = parseHex(cur);
                if (cur < nl && mbuf[cur] == '-') {
                    ++cur;
                    uint64_t hi = parseHex(cur);
                    while (cur < nl && mbuf[cur] == ' ') ++cur;
                    while (cur < nl && mbuf[cur] != ' ') ++cur; // perms
                    while (cur < nl && mbuf[cur] == ' ') ++cur;
                    uint64_t foff = parseHex(cur);
                    for (int i = 0; i < n; ++i) {
                        if (outNames[i][0] == '?' && pcs[i] >= lo && pcs[i] < hi) {
                            outOffs[i] = (pcs[i] - lo) + foff;
                            // Find basename after last '/' (or '[' for anon/vdso)
                            size_t pstart = cur;
                            while (pstart < nl && mbuf[pstart] != '/' && mbuf[pstart] != '[') ++pstart;
                            size_t bstart = pstart;
                            for (size_t k = pstart; k < nl; ++k) {
                                if (mbuf[k] == '/') bstart = k + 1;
                            }
                            size_t blen = (bstart < nl) ? (nl - bstart) : 0;
                            if (blen == 0) {
                                outNames[i][0] = 'a'; outNames[i][1] = 'n'; outNames[i][2] = 'o';
                                outNames[i][3] = 'n'; outNames[i][4] = '\0';
                            } else {
                                if (blen > 58u) blen = 58u;
                                b_memcpy(outNames[i], mbuf + bstart, blen);
                                outNames[i][blen] = '\0';
                            }
                            --remaining;
                        }
                    }
                }
                pos = nl + 1;
            }
            carry = tot - pos;
            if (carry > 0 && carry < sizeof(mbuf) / 2) b_memcpy(mbuf, mbuf + pos, carry);
            else carry = 0;
        }
        g_api->raw_syscall(__NR_close, fd, 0, 0, 0, 0, 0);
    }
    lock_release(&g_prof_maps_lock);
}
} // namespace

void profRecordNativeExit(uint64_t targetSignedPc, uint64_t expectedReturnUnsignedPc) {
    uint64_t tp = profReadTpidr();
    uint32_t idx = static_cast<uint32_t>((tp >> 4) ^ (tp >> 12)) & (kProfExitSlots - 1u);
    g_prof_last_exit[idx].tpidr = tp;
    g_prof_last_exit[idx].signedPc = targetSignedPc;
    g_prof_last_exit[idx].returnLr = expectedReturnUnsignedPc;
}

void profRecordSegvSource(uint64_t faultPc, uint64_t faultLr) {
    uint64_t srcPc = 0;
    uint64_t kind = 3ULL; // 1=Call(BLR/BL), 2=Ret(from signed), 3=Other
    uint64_t tp = profReadTpidr();
    uint32_t eidx = static_cast<uint32_t>((tp >> 4) ^ (tp >> 12)) & (kProfExitSlots - 1u);
    if (g_prof_last_exit[eidx].tpidr == tp && g_prof_last_exit[eidx].returnLr == faultPc) {
        srcPc = g_prof_last_exit[eidx].signedPc;
        g_prof_last_exit[eidx].returnLr = 0;
        kind = 2ULL;
    } else if (faultLr >= 0x10000ULL && (faultLr >> 48) == 0ULL &&
               !inUnsignedRanges(faultLr) && !isTrampAddr(faultLr)) {
        srcPc = faultLr - 4ULL;
        kind = 1ULL;
    } else {
        srcPc = faultPc;
        kind = 3ULL;
    }
    uint64_t key = (srcPc & ~3ULL) | kind;
    uint32_t idx = static_cast<uint32_t>((key >> 2) ^ (key >> 11) ^ (key >> 20)) & (kProfSegvSlots - 1u);
    uint32_t minSlot = idx;
    uint64_t minCnt = ~0ULL;
    for (uint32_t p = 0; p < 8u; ++p) {
        uint32_t s = (idx + p) & (kProfSegvSlots - 1u);
        uint64_t cur = __atomic_load_n(&g_prof_segv_src[s].srcPc, __ATOMIC_RELAXED);
        if (cur == key) {
            __atomic_fetch_add(&g_prof_segv_src[s].count, 1ULL, __ATOMIC_RELAXED);
            return;
        }
        if (cur == 0ULL) {
            uint64_t zero = 0ULL;
            if (__atomic_compare_exchange_n(&g_prof_segv_src[s].srcPc, &zero, key, false,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                __atomic_fetch_add(&g_prof_segv_src[s].count, 1ULL, __ATOMIC_RELAXED);
                return;
            }
        }
        uint64_t c = __atomic_load_n(&g_prof_segv_src[s].count, __ATOMIC_RELAXED);
        if (c < minCnt) { minCnt = c; minSlot = s; }
    }
    if (minCnt < 64ULL) {
        __atomic_store_n(&g_prof_segv_src[minSlot].srcPc, key, __ATOMIC_RELAXED);
        __atomic_store_n(&g_prof_segv_src[minSlot].count, 1ULL, __ATOMIC_RELAXED);
    }
}

void profRecordFallback(uint32_t rawInsn, uint64_t /*pc*/) {
    __atomic_fetch_add(&g_prof_fb_total, 1ULL, __ATOMIC_RELAXED);
    uint32_t key = rawInsn & 0xFFE0FC00u;
    uint32_t idx = ((key >> 10) ^ (key >> 21)) & (kProfFbSlots - 1u);
    uint32_t minSlot = idx;
    uint64_t minCnt = ~0ULL;
    for (uint32_t p = 0; p < 8u; ++p) {
        uint32_t s = (idx + p) & (kProfFbSlots - 1u);
        uint32_t cur = __atomic_load_n(&g_prof_fb[s].maskKey, __ATOMIC_RELAXED);
        if (cur == key) {
            __atomic_fetch_add(&g_prof_fb[s].count, 1ULL, __ATOMIC_RELAXED);
            return;
        }
        if (cur == 0u) {
            uint32_t zero = 0u;
            if (__atomic_compare_exchange_n(&g_prof_fb[s].maskKey, &zero, key, false,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                g_prof_fb[s].sampleWord = rawInsn;
                __atomic_fetch_add(&g_prof_fb[s].count, 1ULL, __ATOMIC_RELAXED);
                return;
            }
        }
        uint64_t c = __atomic_load_n(&g_prof_fb[s].count, __ATOMIC_RELAXED);
        if (c < minCnt) { minCnt = c; minSlot = s; }
    }
    // Space-Saving heavy-hitter replacement so post-startup codec loops aren't hidden by cold startup ops
    if (minCnt < 256u) {
        __atomic_store_n(&g_prof_fb[minSlot].maskKey, key, __ATOMIC_RELAXED);
        g_prof_fb[minSlot].sampleWord = rawInsn;
        __atomic_store_n(&g_prof_fb[minSlot].count, 1ULL, __ATOMIC_RELAXED);
    }
}

static uint64_t g_prof_cs_hits = 0ULL;

void profMaybeReport() {
    if (!g_api || !g_api->log_event) return;
    uint64_t tramp = __atomic_load_n(&g_prof_tramp, __ATOMIC_RELAXED);
    uint64_t segv  = __atomic_load_n(&g_prof_sigsegv, __ATOMIC_RELAXED);
    uint64_t total = tramp + segv;
    uint64_t next  = __atomic_load_n(&g_prof_next_log, __ATOMIC_RELAXED);
    if (total < next) return;
    uint64_t newNext = (next < 50000ULL) ? 50000ULL : (next + 200000ULL);
    if (!__atomic_compare_exchange_n(&g_prof_next_log, &next, newNext, false,
                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        return;
    }
    g_api->log_event("PROF_ENTRY", "tramp_vs_segv", tramp, segv);
    {
        uint64_t aAllocs = 0, aFrees = 0, aBytes = 0;
        arenaGetStats(&aAllocs, &aFrees, &aBytes);
        if (aAllocs > 0) {
            g_api->log_event("PROF_ARENA_HEAP", "allocs_vs_bytes", aAllocs, aBytes);
        }
    }
    g_api->log_event("PROF_CALLSITE", "cs_hits_vs_segv",
                     __atomic_load_n(&g_prof_cs_hits, __ATOMIC_RELAXED), segv);
    uint64_t aTot = __atomic_load_n(&g_prof_arena_total, __ATOMIC_RELAXED);
    if (aTot > 0ULL) {
        g_api->log_event("PROF_ARENA", "hits_vs_total",
                         __atomic_load_n(&g_prof_arena_hits, __ATOMIC_RELAXED), aTot);
        g_api->log_event("PROF_ARENA_CODE", "pc_hits_vs_total",
                         __atomic_load_n(&g_prof_arena_code_hits, __ATOMIC_RELAXED),
                         __atomic_load_n(&g_prof_arena_code_total, __ATOMIC_RELAXED));
    }
    uint64_t spscTot = __atomic_load_n(&g_prof_spsc_calls, __ATOMIC_RELAXED);
    if (spscTot > 0ULL) {
        g_api->log_event("PROF_SPSC", "spin_vs_total",
                         __atomic_load_n(&g_prof_spsc_spin_hits, __ATOMIC_RELAXED), spscTot);
    }
    uint64_t aotTot = __atomic_load_n(&g_prof_aot_calls, __ATOMIC_RELAXED);
    if (aotTot > 0ULL) {
        g_api->log_event("PROF_AOT", "ok_vs_total",
                         __atomic_load_n(&g_prof_aot_ok, __ATOMIC_RELAXED), aotTot);
    }
    SvboxSbStatsV1 st{};
    if (superblockPackGetStats(&st)) {
        g_api->log_event("PROF_SB_LOOP", "matched_vs_hits", st.loop_kernels_matched, st.loop_kernel_hits);
        g_api->log_event("PROF_SB_MT", "built_vs_hits", st.musttail_blocks_built, st.musttail_block_hits);
        g_api->log_event("PROF_SB_MTI", "mtinsns_vs_fb", st.musttail_insns_exec,
                         __atomic_load_n(&g_prof_fb_total, __ATOMIC_RELAXED));
        g_api->log_event("PROF_SB_LAYERA", "layera_vs_mt",
                         __atomic_load_n(&g_prof_layera_insns, __ATOMIC_RELAXED),
                         st.musttail_insns_exec);
        g_api->log_event("PROF_REGNAT", "allow_vs_deny", st.regnat_allowed_count, st.regnat_denied_count);
    }
    // Report top-6 IR_FALLBACK instruction patterns for data-driven superblock mining
    constexpr int kTopN = 6;
    uint32_t topIdx[kTopN] = { ~0u, ~0u, ~0u, ~0u, ~0u, ~0u };
    uint64_t topCnt[kTopN] = { 0, 0, 0, 0, 0, 0 };
    for (uint32_t s = 0; s < kProfFbSlots; ++s) {
        uint64_t c = __atomic_load_n(&g_prof_fb[s].count, __ATOMIC_RELAXED);
        if (c == 0) continue;
        for (int k = 0; k < kTopN; ++k) {
            if (c > topCnt[k]) {
                for (int j = kTopN - 1; j > k; --j) { topCnt[j] = topCnt[j - 1]; topIdx[j] = topIdx[j - 1]; }
                topCnt[k] = c; topIdx[k] = s;
                break;
            }
        }
    }
    static constexpr const char* kLabels[kTopN] = {
        "fb_top1", "fb_top2", "fb_top3", "fb_top4", "fb_top5", "fb_top6"
    };
    for (int k = 0; k < kTopN; ++k) {
        if (topIdx[k] != ~0u && topCnt[k] > 0) {
            g_api->log_event("PROF_FB", kLabels[k], g_prof_fb[topIdx[k]].sampleWord, topCnt[k]);
        }
    }
    // Report top-8 SIGSEGV entry/return call-sites for data-driven pre-sign patching
    constexpr int kSegvTopN = 8;
    uint32_t sIdx[kSegvTopN] = { ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u };
    uint64_t sCnt[kSegvTopN] = {};
    for (uint32_t s = 0; s < kProfSegvSlots; ++s) {
        uint64_t c = __atomic_load_n(&g_prof_segv_src[s].count, __ATOMIC_RELAXED);
        if (c == 0) continue;
        for (int k = 0; k < kSegvTopN; ++k) {
            if (c > sCnt[k]) {
                for (int j = kSegvTopN - 1; j > k; --j) { sCnt[j] = sCnt[j - 1]; sIdx[j] = sIdx[j - 1]; }
                sCnt[k] = c; sIdx[k] = s;
                break;
            }
        }
    }
    uint64_t pcs[kSegvTopN] = {};
    uint8_t kinds[kSegvTopN] = {};
    int validN = 0;
    for (int k = 0; k < kSegvTopN; ++k) {
        if (sIdx[k] != ~0u && sCnt[k] > 0) {
            uint64_t key = __atomic_load_n(&g_prof_segv_src[sIdx[k]].srcPc, __ATOMIC_RELAXED);
            pcs[validN] = key & ~3ULL;
            kinds[validN] = static_cast<uint8_t>(key & 3ULL);
            ++validN;
        }
    }
    if (validN > 0) {
        char names[kSegvTopN][64];
        uint64_t offs[kSegvTopN];
        profResolveMapsBatch(pcs, validN, names, offs);
        for (int k = 0; k < validN; ++k) {
            char tagBuf[68];
            tagBuf[0] = (kinds[k] == 1u) ? 'C' : (kinds[k] == 2u) ? 'R' : 'O';
            tagBuf[1] = ':';
            size_t len = 0;
            while (len < 62u && names[k][len]) { tagBuf[2 + len] = names[k][len]; ++len; }
            tagBuf[2 + len] = '\0';
            g_api->log_event("PROF_SEGV_SRC", tagBuf, offs[k], sCnt[k]);
        }
    }
}

void profRecordEntry(bool fromTramp) {
    if (fromTramp) __atomic_fetch_add(&g_prof_tramp, 1ULL, __ATOMIC_RELAXED);
    else           __atomic_fetch_add(&g_prof_sigsegv, 1ULL, __ATOMIC_RELAXED);
    profMaybeReport();
}

uint32_t lookupL2bSym(uint64_t pc) { return lookupL2bSym_impl(pc); }
void ensureRangeScanned(const hybrid_exec_range* r) { ensureRangeScanned_impl(r); }
bool dispatchL2bFromCpu(uint32_t symId, arm64_jit::Arm64CpuState& cpu) { return dispatchL2bFromCpu_impl(symId, cpu); }
void maybeMountAotForRange(const hybrid_exec_range* range) { maybeMountAotForRange_impl(range); }
bool hasMountedAotInRange(uintptr_t lo, uintptr_t hi) { return hasMountedAotInRange_impl(lo, hi); }
bool isFortReady() { return g_fort_ready != 0u; }
int svboxHrIsLiveAotKernel(uint64_t targetPc) {
    return isLiveAotKernel_impl(targetPc);
}
int svboxHrPromoteHotFunc(uint64_t targetPc) {
    return promoteHotFunc_impl(targetPc);
}

int dispatchMountedAotInner(uint64_t* reg, uint64_t& curPc, uint64_t& nzcv,
                            arm64_jit::Arm64CpuState& cpu, AsyncSigGuard& sigGuard) {
    return dispatchMountedAotInner_impl(reg, curPc, nzcv, cpu, sigGuard);
}
bool stepArm64Insn(arm64_jit::Arm64CpuState& r, AsyncSigGuard& sigGuard) { return stepArm64Insn_impl(r, sigGuard); }

// ============================================================================
// Pre-Signed Call-Site Static Dispatch Support (0-WCM, 0-SIGSEGV, 0 ptr tamper)
// ============================================================================
extern "C" {
alignas(64) __attribute__((visibility("hidden"))) uint64_t svbox_hr_cs_min_pc = ~0ULL;
alignas(64) __attribute__((visibility("hidden"))) uint64_t svbox_hr_cs_max_pc = 0ULL;
alignas(64) __attribute__((visibility("hidden"))) uint32_t svbox_hr_cs_range_count = 0u;
alignas(64) __attribute__((visibility("hidden"))) uint64_t svbox_hr_cs_ranges[512] = {};
}

namespace {
static HrLock g_cs_lock{};
static int g_cs_activated = 0;

static constexpr uint64_t kSvbxCshMagic = 0x5356425843534831ULL; // "SVBXCSH1"

struct SvboxCallsiteHeader {
    uint64_t magic;
    uint64_t version;
    int64_t  hook_slot_rel;
    uint64_t num_sites;
};

static void callsiteRangeAdd(uintptr_t lo, uintptr_t hi) {
    if (lo >= hi) return;
    lock_acquire(&g_cs_lock);
    uint32_t n = __atomic_load_n(&svbox_hr_cs_range_count, __ATOMIC_RELAXED);
    // Reuse a previously cleared slot or existing identical range if present
    uint32_t freeIdx = ~0u;
    for (uint32_t i = 0; i < n; ++i) {
        uint64_t rlo = svbox_hr_cs_ranges[i * 2u];
        uint64_t rhi = svbox_hr_cs_ranges[i * 2u + 1u];
        if (rlo == lo && rhi == hi) {
            lock_release(&g_cs_lock);
            return;
        }
        if (rlo == ~0ULL && rhi == 0ULL && freeIdx == ~0u) {
            freeIdx = i;
        }
    }
    uint32_t idx = (freeIdx != ~0u) ? freeIdx : n;
    if (idx < 256u) {
        __atomic_store_n(&svbox_hr_cs_ranges[idx * 2u], static_cast<uint64_t>(lo), __ATOMIC_RELEASE);
        __atomic_store_n(&svbox_hr_cs_ranges[idx * 2u + 1u], static_cast<uint64_t>(hi), __ATOMIC_RELEASE);
        if (idx == n) {
            __atomic_store_n(&svbox_hr_cs_range_count, n + 1u, __ATOMIC_RELEASE);
        }
        uint64_t curMin = __atomic_load_n(&svbox_hr_cs_min_pc, __ATOMIC_RELAXED);
        uint64_t curMax = __atomic_load_n(&svbox_hr_cs_max_pc, __ATOMIC_RELAXED);
        if (lo < curMin) __atomic_store_n(&svbox_hr_cs_min_pc, static_cast<uint64_t>(lo), __ATOMIC_RELEASE);
        if (hi > curMax) __atomic_store_n(&svbox_hr_cs_max_pc, static_cast<uint64_t>(hi), __ATOMIC_RELEASE);
    }
    lock_release(&g_cs_lock);
}

static void callsiteRangeDel(uintptr_t lo, uintptr_t hi) {
    if (lo >= hi) return;
    lock_acquire(&g_cs_lock);
    uint32_t n = __atomic_load_n(&svbox_hr_cs_range_count, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < n; ++i) {
        uint64_t rlo = svbox_hr_cs_ranges[i * 2u];
        uint64_t rhi = svbox_hr_cs_ranges[i * 2u + 1u];
        if (rlo < rhi && rlo < hi && rhi > lo) {
            // Clear wait-free: set hi=0 first, then lo=~0ULL so no reader ever matches
            __atomic_store_n(&svbox_hr_cs_ranges[i * 2u + 1u], 0ULL, __ATOMIC_RELEASE);
            __atomic_store_n(&svbox_hr_cs_ranges[i * 2u], ~0ULL, __ATOMIC_RELEASE);
        }
    }
    lock_release(&g_cs_lock);
}

// Scans /proc/self/maps for signed system ELFs patched offline with SVBXCSH1 call-site
// headers and writes &svbox_callsite_dispatch into each ELF's .bss RW hook_slot.
// Re-scans on each HYBRID_OP_RANGE_ADD so lazily-dlopened libs (e.g. libaaudio_internal.so)
// are also activated while already-activated slots are skipped in O(1).
static void activateSignedCallsites() {
    if (!g_api || !g_api->raw_syscall) return;
    lock_acquire(&g_cs_lock);

    struct MapSeg {
        uintptr_t lo;
        uintptr_t hi;
        bool rx;
        bool rw;
    };
    static MapSeg segs[4096];
    uint32_t segCount = 0;

    long fd = g_api->raw_syscall(__NR_openat, -100,
                                 reinterpret_cast<long>("/proc/self/maps"),
                                 0 /* O_RDONLY */, 0, 0, 0);
    if (fd >= 0) {
        char buf[4096];
        char line[512];
        size_t lpos = 0;
        for (;;) {
            long n = g_api->raw_syscall(__NR_read, fd, reinterpret_cast<long>(buf),
                                        sizeof(buf), 0, 0, 0);
            if (n <= 0) break;
            for (long i = 0; i < n; ++i) {
                char c = buf[i];
                if (c == '\n') {
                    line[lpos] = '\0';
                    // Parse "<lo>-<hi> <perms>"
                    uintptr_t lo = 0, hi = 0;
                    size_t p = 0;
                    while (p < lpos && line[p] != '-') {
                        char h = line[p++];
                        uintptr_t d = (h >= '0' && h <= '9') ? (h - '0') :
                                      (h >= 'a' && h <= 'f') ? (h - 'a' + 10) : 16;
                        if (d >= 16) break;
                        lo = (lo << 4) | d;
                    }
                    if (p < lpos && line[p] == '-') ++p;
                    while (p < lpos && line[p] != ' ') {
                        char h = line[p++];
                        uintptr_t d = (h >= '0' && h <= '9') ? (h - '0') :
                                      (h >= 'a' && h <= 'f') ? (h - 'a' + 10) : 16;
                        if (d >= 16) break;
                        hi = (hi << 4) | d;
                    }
                    while (p < lpos && line[p] == ' ') ++p;
                    if (p + 3 < lpos && lo < hi && segCount < 4096u) {
                        bool isRx = (line[p] == 'r' && line[p + 1] == '-' && line[p + 2] == 'x');
                        bool isRw = (line[p] == 'r' && line[p + 1] == 'w' && line[p + 2] == '-');
                        // Skip payload/bridge/loader reserved region [0x3f00000000..0x4000000000)
                        if ((isRx || isRw) && !(lo >= 0x3f00000000ULL && lo < 0x4000000000ULL)) {
                            segs[segCount++] = {lo, hi, isRx, isRw};
                        }
                    }
                    lpos = 0;
                } else if (lpos + 1 < sizeof(line)) {
                    line[lpos++] = c;
                }
            }
        }
        g_api->raw_syscall(__NR_close, fd, 0, 0, 0, 0, 0);
    }

    uint32_t activatedLibs = 0;
    uint32_t activatedSites = 0;
    const uintptr_t dispatchAddr = reinterpret_cast<uintptr_t>(&svbox_callsite_dispatch);

    for (uint32_t i = 0; i < segCount; ++i) {
        if (!segs[i].rx || (segs[i].hi - segs[i].lo) < 4096u) continue;
        // Skip unsigned ranges mapped as RX (shouldn't happen on 0-WCM, extra safety)
        if (inUnsignedRanges(segs[i].lo, nullptr)) continue;
        // SvboxCallsiteHeader resides in the last 4 KiB page of the RX segment
        // (or the penultimate 4 KiB page when an offline SVBXSVC1 trampoline page is appended).
        uintptr_t scanLo = segs[i].hi - 4096u;
        if ((segs[i].hi - segs[i].lo) >= 8192u &&
            *reinterpret_cast<const uint64_t*>(segs[i].hi - 4096u) == 0x5356425853564331ULL) {
            scanLo = segs[i].hi - 8192u;
        }
        uintptr_t scanHi = segs[i].hi - sizeof(SvboxCallsiteHeader);
        for (uintptr_t a = scanLo; a <= scanHi; a += 16u) {
            const auto* hdr = reinterpret_cast<const SvboxCallsiteHeader*>(a);
            if (hdr->magic != kSvbxCshMagic || hdr->version != 1u) continue;
            if (hdr->num_sites == 0u || hdr->num_sites > 200000u) continue;
            uintptr_t slotVa = static_cast<uintptr_t>(
                static_cast<intptr_t>(a) + static_cast<intptr_t>(hdr->hook_slot_rel));
            if ((slotVa & 7u) != 0u) continue;
            // Verify slotVa is inside a verified rw-p mapping of this process!
            bool slotWritable = false;
            for (uint32_t j = 0; j < segCount; ++j) {
                if (segs[j].rw && slotVa >= segs[j].lo && slotVa + 8u <= segs[j].hi) {
                    slotWritable = true;
                    break;
                }
            }
            if (!slotWritable) continue;
            uint64_t* slotPtr = reinterpret_cast<uint64_t*>(slotVa);
            if (__atomic_load_n(slotPtr, __ATOMIC_RELAXED) != static_cast<uint64_t>(dispatchAddr)) {
                __atomic_store_n(slotPtr, static_cast<uint64_t>(dispatchAddr), __ATOMIC_RELEASE);
                ++activatedLibs;
                activatedSites += static_cast<uint32_t>(hdr->num_sites);
            }
            break;
        }
    }

    __atomic_store_n(&g_cs_activated, 1, __ATOMIC_RELEASE);
    lock_release(&g_cs_lock);
    if (g_api && g_api->log_event && activatedLibs > 0) {
        g_api->log_event("CALLSITE_ACT", "libs_sites", activatedLibs, activatedSites);
    }
}
} // anonymous namespace

// Direct callsite fast cache (256-entry direct-mapped lock-free cache for svbox_callsite_dispatch,
// e.g. signed libart.so JNI calls -> unsigned .so leaf functions & Android 14 art_jni_trampoline!)
constexpr uint32_t kDirectCsCacheSize = 256u;
constexpr uint32_t kDirectCsCacheMask = kDirectCsCacheSize - 1u;
struct alignas(64) DirectCsCacheEntry {
    uint64_t guest_pc;       // offset 0
    void*    fast_target;    // offset 8: Cached IrPage* or PureLeafProg* (when kTrampMetaFlagPureLeaf set)
    uint64_t cached_lo;      // offset 16
    uint64_t cached_hi;      // offset 24
    uint32_t call_count;     // offset 32
    uint32_t cached_epoch;   // offset 36
    uint32_t cached_flags;   // offset 40
    uint32_t _pad;           // offset 44
    uint64_t art_jni_target; // offset 48: inline cached ArtMethod->data_ for single-cache-line Scheme B!
    void*    art_jni_prog;   // offset 56: inline cached PureLeafProg* for art_jni_target
};
static_assert(sizeof(DirectCsCacheEntry) == 64, "DirectCsCacheEntry must be 64 bytes for tramp_pool.S");
static_assert(offsetof(DirectCsCacheEntry, guest_pc) == 0, "guest_pc offset mismatch");
static_assert(offsetof(DirectCsCacheEntry, fast_target) == 8, "fast_target offset mismatch");
static_assert(offsetof(DirectCsCacheEntry, cached_epoch) == 36, "cached_epoch offset mismatch");
static_assert(offsetof(DirectCsCacheEntry, cached_flags) == 40, "cached_flags offset mismatch");
static_assert(offsetof(DirectCsCacheEntry, art_jni_target) == 48, "art_jni_target offset mismatch");
static_assert(offsetof(DirectCsCacheEntry, art_jni_prog) == 56, "art_jni_prog offset mismatch");
extern "C" __attribute__((visibility("hidden"))) DirectCsCacheEntry svbox_hr_direct_cs_cache[kDirectCsCacheSize];
DirectCsCacheEntry svbox_hr_direct_cs_cache[kDirectCsCacheSize];
#define g_direct_cs_cache svbox_hr_direct_cs_cache

// Wave 5/6c: Pure-Register Leaf Trampoline Fast-Path (0 memory ops, 0 branches, 0 exceptions).
// Compact 16-byte PureLeafOp + computed-goto dispatch + MOV/MOVK constant folding!
constexpr uint32_t kPureLeafMaxOps = 16u;
constexpr uint32_t kPureLeafPoolSize = 64u;
enum PureLeafOpCode : uint8_t {
    kPlDone = 0,
    kPlMovImm64, kPlMovk64, kPlMovk32, kPlMovReg64, kPlMovReg32,
    kPlAddImm64, kPlSubImm64, kPlAddImm32, kPlSubImm32,
    kPlAndImm64, kPlOrrImm64, kPlEorImm64, kPlAndImm32, kPlOrrImm32, kPlEorImm32,
    kPlAddReg64, kPlSubReg64, kPlAddReg32, kPlSubReg32,
    kPlAndReg64, kPlOrrReg64, kPlEorReg64, kPlAndReg32, kPlOrrReg32, kPlEorReg32,
    kPlBicReg64, kPlMvnReg64,
    kPlAndSh64, kPlOrrSh64, kPlEorSh64, kPlAddSh64, kPlSubSh64,
    kPlLslImm64, kPlLsrImm64, kPlAsrImm64, kPlLslImm32, kPlLsrImm32, kPlAsrImm32,
    kPlMadd64, kPlMsub64, kPlMadd32, kPlMsub32,
};
struct PureLeafOp {
    uint8_t op;
    uint8_t rd;
    uint8_t rn;
    uint8_t rm;
    uint8_t aux;
    uint8_t _pad[3];
    uint64_t imm;
};
static_assert(sizeof(PureLeafOp) == 16, "PureLeafOp must be 16 bytes");
struct PureLeafProg {
    uint32_t   count;
    uint32_t   _pad;
    PureLeafOp ops[kPureLeafMaxOps + 1u]; // +1 sentinel kPlDone!
};
static PureLeafProg g_pure_leaf_pool[kPureLeafPoolSize];
static uint32_t g_pure_leaf_used = 0u;

static inline uint8_t irOpToPureLeafOp(uint16_t op) {
    switch (op) {
        case IR_MOV_IMM64:   return kPlMovImm64;
        case IR_MOVK64:      return kPlMovk64;
        case IR_MOVK32:      return kPlMovk32;
        case IR_MOV_REG64:   return kPlMovReg64;
        case IR_MOV_REG32:   return kPlMovReg32;
        case IR_ADD_IMM64:   return kPlAddImm64;
        case IR_SUB_IMM64:   return kPlSubImm64;
        case IR_ADD_IMM32:   return kPlAddImm32;
        case IR_SUB_IMM32:   return kPlSubImm32;
        case IR_AND_IMM64:   return kPlAndImm64;
        case IR_ORR_IMM64:   return kPlOrrImm64;
        case IR_EOR_IMM64:   return kPlEorImm64;
        case IR_AND_IMM32:   return kPlAndImm32;
        case IR_ORR_IMM32:   return kPlOrrImm32;
        case IR_EOR_IMM32:   return kPlEorImm32;
        case IR_ADD_REG64:   return kPlAddReg64;
        case IR_SUB_REG64:   return kPlSubReg64;
        case IR_ADD_REG32:   return kPlAddReg32;
        case IR_SUB_REG32:   return kPlSubReg32;
        case IR_AND_REG64:   return kPlAndReg64;
        case IR_ORR_REG64:   return kPlOrrReg64;
        case IR_EOR_REG64:   return kPlEorReg64;
        case IR_AND_REG32:   return kPlAndReg32;
        case IR_ORR_REG32:   return kPlOrrReg32;
        case IR_EOR_REG32:   return kPlEorReg32;
        case IR_BIC_REG64:   return kPlBicReg64;
        case IR_MVN_REG64:   return kPlMvnReg64;
        case IR_AND_SHREG64: return kPlAndSh64;
        case IR_ORR_SHREG64: return kPlOrrSh64;
        case IR_EOR_SHREG64: return kPlEorSh64;
        case IR_ADD_SHREG64: return kPlAddSh64;
        case IR_SUB_SHREG64: return kPlSubSh64;
        case IR_LSL_IMM64:   return kPlLslImm64;
        case IR_LSR_IMM64:   return kPlLsrImm64;
        case IR_ASR_IMM64:   return kPlAsrImm64;
        case IR_LSL_IMM32:   return kPlLslImm32;
        case IR_LSR_IMM32:   return kPlLsrImm32;
        case IR_ASR_IMM32:   return kPlAsrImm32;
        case IR_MADD64:      return kPlMadd64;
        case IR_MSUB64:      return kPlMsub64;
        case IR_MADD32:      return kPlMadd32;
        case IR_MSUB32:      return kPlMsub32;
        default:             return kPlDone;
    }
}

static inline bool isPureLeafAluOp(uint16_t op, uint8_t rd) {
    if (rd == 31u) return false; // never touch SP
    return (op == IR_NOP) || (irOpToPureLeafOp(op) != kPlDone);
}

static inline void pureLeafOpSrcMask(const IrInsn& ins, uint32_t& outMask) {
    outMask = 0u;
    auto addR = [&](uint8_t r) { if (r < 32u) outMask |= (1u << r); };
    switch (ins.asmOp) {
        case IR_MOV_IMM64: break;
        case IR_MOV_REG64: case IR_MOV_REG32: case IR_MVN_REG64:
            addR(ins.rm); break;
        case IR_MOVK64: case IR_MOVK32:
        case IR_ADD_IMM64: case IR_SUB_IMM64: case IR_ADD_IMM32: case IR_SUB_IMM32:
        case IR_AND_IMM64: case IR_ORR_IMM64: case IR_EOR_IMM64:
        case IR_AND_IMM32: case IR_ORR_IMM32: case IR_EOR_IMM32:
        case IR_LSL_IMM64: case IR_LSR_IMM64: case IR_ASR_IMM64:
        case IR_LSL_IMM32: case IR_LSR_IMM32: case IR_ASR_IMM32:
            addR(ins.rn); break;
        case IR_MADD64: case IR_MSUB64: case IR_MADD32: case IR_MSUB32:
            addR(ins.rn); addR(ins.rm); addR(ins.aux); break;
        default:
            addR(ins.rn); addR(ins.rm); break;
    }
}

static PureLeafProg* tryBuildPureLeafProg(uint64_t entryPc, uintptr_t rangeLo, uintptr_t rangeHi,
                                          bool* outCallerSavedOnly = nullptr) {
    if (outCallerSavedOnly) *outCallerSavedOnly = false;
    if (entryPc < rangeLo || entryPc + 4ULL > rangeHi || (entryPc & 3ULL) != 0ULL) return nullptr;
    IrInsn tmp[kPureLeafMaxOps];
    uint32_t cnt = 0u;
    uint64_t pc = entryPc;
    uint32_t hops = 0u;
    for (uint32_t step = 0u; step < kPureLeafMaxOps + 4u; ++step) {
        if (pc < rangeLo || pc + 4ULL > rangeHi || (pc & 3ULL) != 0ULL) return nullptr;
        uint32_t raw = *reinterpret_cast<const uint32_t*>(pc);
        IrInsn ins{};
        decodeOneToIr(raw, pc, ins);
        if (ins.asmOp == IR_RET && ins.rn == 30u) {
            if (cnt == 0u) return nullptr;
            // Verify whether this prog only reads x0..x7/XZR as inputs and writes only caller-saved x0..x17
            bool csOk = true;
            uint32_t writtenMask = 0xFFu; // x0..x7 are valid AAPCS64 inputs
            for (uint32_t k = 0u; k < cnt; ++k) {
                uint32_t rm = 0u;
                pureLeafOpSrcMask(tmp[k], rm);
                if ((rm & ~writtenMask) != 0u) { csOk = false; break; }
                if (tmp[k].rd != 32u && tmp[k].rd >= 18u) { csOk = false; break; }
                if (tmp[k].rd < 18u) writtenMask |= (1u << tmp[k].rd);
            }
            if (outCallerSavedOnly) *outCallerSavedOnly = csOk;
            uint32_t idx = __atomic_fetch_add(&g_pure_leaf_used, 1u, __ATOMIC_RELAXED);
            if (idx >= kPureLeafPoolSize) return nullptr;
            PureLeafProg& dst = g_pure_leaf_pool[idx];
            dst.count = cnt;
            dst._pad = 0u;
            for (uint32_t k = 0u; k < cnt; ++k) {
                dst.ops[k].op = irOpToPureLeafOp(tmp[k].asmOp);
                dst.ops[k].rd = tmp[k].rd;
                dst.ops[k].rn = tmp[k].rn;
                dst.ops[k].rm = tmp[k].rm;
                dst.ops[k].aux = tmp[k].aux;
                dst.ops[k]._pad[0] = 0u;
                dst.ops[k]._pad[1] = 0u;
                dst.ops[k]._pad[2] = 0u;
                dst.ops[k].imm = static_cast<uint64_t>(tmp[k].imm);
            }
            dst.ops[cnt] = PureLeafOp{kPlDone, 0u, 0u, 0u, 0u, {0u, 0u, 0u}, 0ULL};
            return &dst;
        }
        if (ins.asmOp == IR_B && hops == 0u) {
            uint64_t tgt = static_cast<uint64_t>(ins.imm);
            if (tgt < rangeLo || tgt + 4ULL > rangeHi || (tgt & 3ULL) != 0ULL) return nullptr;
            pc = tgt;
            ++hops;
            continue;
        }
        if (!isPureLeafAluOp(ins.asmOp, ins.rd)) return nullptr;
        if (ins.asmOp != IR_NOP && ins.rd != 32u) {
            // Fold MOVK into an earlier unconsumed IR_MOV_IMM64 targeting the same rd (collapses 32/64-bit const loads!)
            bool folded = false;
            if ((ins.asmOp == IR_MOVK64 || ins.asmOp == IR_MOVK32) && ins.rn == ins.rd && ins.rd < 32u) {
                const uint32_t rdBit = 1u << ins.rd;
                for (int k = static_cast<int>(cnt) - 1; k >= 0; --k) {
                    uint32_t rm = 0u;
                    pureLeafOpSrcMask(tmp[k], rm);
                    if ((rm & rdBit) != 0u) break;
                    if (tmp[k].rd == ins.rd) {
                        if (tmp[k].asmOp == IR_MOV_IMM64) {
                            uint64_t v = (static_cast<uint64_t>(tmp[k].imm) & ~(0xFFFFULL << ins.aux)) |
                                         static_cast<uint64_t>(ins.imm);
                            if (ins.asmOp == IR_MOVK32) v = static_cast<uint32_t>(v);
                            tmp[k].imm = static_cast<int64_t>(v);
                            folded = true;
                        }
                        break;
                    }
                }
            }
            if (!folded) {
                if (cnt >= kPureLeafMaxOps) return nullptr;
                tmp[cnt++] = ins;
            }
        }
        pc += 4ULL;
    }
    return nullptr;
}

// Scheme B verifier: recognizes Android 14 ART static-primitive art_jni_trampoline stubs
// (0 object args, primitive/void return, standard [x19,#176]/[x22,#24]/[x1,#16] layout).
bool isStaticPrimitiveArtJniStub(uint64_t entryPc, uintptr_t rangeLo, uintptr_t rangeHi) {
    if (entryPc < rangeLo || entryPc + 160ULL > rangeHi || (entryPc & 3ULL) != 0ULL) return false;
    const uint32_t* p = reinterpret_cast<const uint32_t*>(entryPc);
    const uint32_t maxInsns = static_cast<uint32_t>((rangeHi - entryPc) >> 2);
    const uint32_t lim = (maxInsns < 80u) ? maxInsns : 80u;
    if ((p[0] & 0xFFC003FFu) != 0xD10003FFu) return false; // sub sp, sp, #imm
    int idxTop = -1;
    bool sawStrX0Sp = false;
    bool sawCbnzW20 = false;
    for (uint32_t i = 1u; i < 32u && i < lim; ++i) {
        uint32_t w = p[i];
        if (w == 0xF90003E0u) { sawStrX0Sp = true; }
        else if ((w & 0xFF00001Fu) == 0x35000014u) { sawCbnzW20 = true; }
        else if (w == 0xF9005A70u) { idxTop = static_cast<int>(i); break; }
        else if (sawCbnzW20 && w != 0x910003F0u) { return false; } // object arg HandleScope stores!
    }
    if (idxTop < 0 || !sawStrX0Sp || !sawCbnzW20) return false;
    int idxCookie = -1;
    for (uint32_t i = static_cast<uint32_t>(idxTop) + 1u; i < static_cast<uint32_t>(idxTop) + 20u && i < lim; ++i) {
        if (p[i] == 0xB9001AD8u) { idxCookie = static_cast<int>(i); break; } // str w24, [x22, #24]
    }
    if (idxCookie < 0) return false;
    int idxBlr = -1;
    uint32_t i = static_cast<uint32_t>(idxCookie) + 1u;
    while (i + 3u < lim) {
        uint32_t w = p[i];
        if (w == 0xAA0003E1u && p[i + 1u] == 0xAA1603E0u &&
            p[i + 2u] == 0xF940083Eu && p[i + 3u] == 0xD63F03C0u) {
            idxBlr = static_cast<int>(i + 3u);
            break;
        }
        bool okMov = false;
        for (uint32_t k = 1u; k <= 6u; ++k) {
            if (w == (0xAA0003E0u | (k << 16) | (k + 1u)) ||
                w == (0x2A0003E0u | (k << 16) | (k + 1u))) {
                okMov = true;
                break;
            }
        }
        if (!okMov) return false;
        ++i;
    }
    if (idxBlr < 0) return false;
    for (uint32_t j = static_cast<uint32_t>(idxBlr) + 1u; j < static_cast<uint32_t>(idxBlr) + 40u && j < lim; ++j) {
        uint32_t w = p[j];
        if ((w & 0xFFF8001Fu) == 0x37080000u || w == 0xB9400000u) return false; // jobject return decode!
        if (w == 0xD65F03C0u) return true; // ret
    }
    return false;
}

// Warm g_direct_cs_cache (and inline stubEntry->art_jni_target/prog) for ArtMethod->data_ ([artMethodPtr + 16])
// when it is a caller-saved PureLeaf. Returns PureLeafProg* (and writes outTarget) on success.
static PureLeafProg* maybeWarmArtJniTarget(DirectCsCacheEntry* stubEntry, uint64_t artMethodPtr,
                                           uint32_t curEpoch, uint64_t* outTarget = nullptr) {
    if (outTarget) *outTarget = 0ULL;
    if (artMethodPtr < 0x10000ULL || (artMethodPtr & 7ULL) != 0ULL || curEpoch == 0u ||
        !g_api || !g_api->find_range) {
        return nullptr;
    }
    uint64_t jniTarget = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(artMethodPtr + 16ULL));
    if (jniTarget < 0x10000ULL || (jniTarget & 3ULL) != 0ULL) return nullptr;
    uint64_t guestJniPc = unwrapTrampAddr(jniTarget);
    if (guestJniPc < 0x10000ULL || (guestJniPc & 3ULL) != 0ULL) return nullptr;
    uint32_t idx = static_cast<uint32_t>((jniTarget >> 2) ^ (jniTarget >> 10)) & kDirectCsCacheMask;
    DirectCsCacheEntry* e = &g_direct_cs_cache[idx];
    PureLeafProg* leaf = nullptr;
    if (__atomic_load_n(&e->cached_epoch, __ATOMIC_ACQUIRE) == curEpoch &&
        __atomic_load_n(&e->guest_pc, __ATOMIC_ACQUIRE) == jniTarget &&
        (e->cached_flags & kTrampMetaFlagPureLeafCS) != 0u) {
        leaf = static_cast<PureLeafProg*>(__atomic_load_n(&e->fast_target, __ATOMIC_ACQUIRE));
    } else {
        hybrid_exec_range jr{};
        if (!g_api->find_range(static_cast<uintptr_t>(guestJniPc), &jr)) return nullptr;
        if (lookupL2bSym(guestJniPc) != kL2bSymNone) return nullptr;
        bool csOnly = false;
        leaf = tryBuildPureLeafProg(guestJniPc, jr.lo, jr.hi, &csOnly);
        if (!leaf || !csOnly) return nullptr;
        if (__atomic_load_n(&g_tramp_cache_epoch, __ATOMIC_ACQUIRE) != curEpoch) return nullptr;
        if (e != stubEntry) {
            __atomic_store_n(&e->cached_epoch, 0u, __ATOMIC_RELEASE);
            e->cached_lo = static_cast<uint64_t>(jr.lo);
            e->cached_hi = static_cast<uint64_t>(jr.hi);
            e->cached_flags = kTrampMetaFlagNoL3 | kTrampMetaFlagNoL2b | kTrampMetaFlagPureLeaf | kTrampMetaFlagPureLeafCS;
            e->art_jni_target = 0ULL;
            e->art_jni_prog = nullptr;
            __atomic_store_n(&e->fast_target, static_cast<void*>(leaf), __ATOMIC_RELEASE);
            __atomic_store_n(&e->guest_pc, jniTarget, __ATOMIC_RELEASE);
            __atomic_store_n(&e->cached_epoch, curEpoch, __ATOMIC_RELEASE);
        }
    }
    if (!leaf) return nullptr;
    if (outTarget) *outTarget = jniTarget;
    if (stubEntry != nullptr && __atomic_load_n(&g_tramp_cache_epoch, __ATOMIC_ACQUIRE) == curEpoch &&
        __atomic_load_n(&stubEntry->cached_epoch, __ATOMIC_ACQUIRE) == curEpoch &&
        (stubEntry->art_jni_target != jniTarget || stubEntry->art_jni_prog != static_cast<void*>(leaf))) {
        __atomic_store_n(&stubEntry->cached_epoch, 0u, __ATOMIC_RELEASE);
        stubEntry->art_jni_target = jniTarget;
        stubEntry->art_jni_prog = static_cast<void*>(leaf);
        __atomic_store_n(&stubEntry->cached_epoch, curEpoch, __ATOMIC_RELEASE);
    }
    return leaf;
}

static inline uint64_t applyShift64(uint64_t v, uint8_t aux) {
    uint8_t st = (aux >> 6) & 3u;
    uint8_t sa = aux & 63u;
    if (st == 0u) return v << sa;
    if (st == 1u) return v >> sa;
    if (st == 2u) return static_cast<uint64_t>(static_cast<int64_t>(v) >> sa);
    return (sa == 0u) ? v : ((v >> sa) | (v << (64u - sa)));
}

static inline void execPureLeafProg(const PureLeafProg* prog, uint64_t* r) {
    static const void* const kDisp[] = {
        [kPlDone]     = &&L_done,
        [kPlMovImm64] = &&L_mov_imm64,
        [kPlMovk64]   = &&L_movk64,
        [kPlMovk32]   = &&L_movk32,
        [kPlMovReg64] = &&L_mov_reg64,
        [kPlMovReg32] = &&L_mov_reg32,
        [kPlAddImm64] = &&L_add_imm64,
        [kPlSubImm64] = &&L_sub_imm64,
        [kPlAddImm32] = &&L_add_imm32,
        [kPlSubImm32] = &&L_sub_imm32,
        [kPlAndImm64] = &&L_and_imm64,
        [kPlOrrImm64] = &&L_orr_imm64,
        [kPlEorImm64] = &&L_eor_imm64,
        [kPlAndImm32] = &&L_and_imm32,
        [kPlOrrImm32] = &&L_orr_imm32,
        [kPlEorImm32] = &&L_eor_imm32,
        [kPlAddReg64] = &&L_add_reg64,
        [kPlSubReg64] = &&L_sub_reg64,
        [kPlAddReg32] = &&L_add_reg32,
        [kPlSubReg32] = &&L_sub_reg32,
        [kPlAndReg64] = &&L_and_reg64,
        [kPlOrrReg64] = &&L_orr_reg64,
        [kPlEorReg64] = &&L_eor_reg64,
        [kPlAndReg32] = &&L_and_reg32,
        [kPlOrrReg32] = &&L_orr_reg32,
        [kPlEorReg32] = &&L_eor_reg32,
        [kPlBicReg64] = &&L_bic_reg64,
        [kPlMvnReg64] = &&L_mvn_reg64,
        [kPlAndSh64]  = &&L_and_sh64,
        [kPlOrrSh64]  = &&L_orr_sh64,
        [kPlEorSh64]  = &&L_eor_sh64,
        [kPlAddSh64]  = &&L_add_sh64,
        [kPlSubSh64]  = &&L_sub_sh64,
        [kPlLslImm64] = &&L_lsl_imm64,
        [kPlLsrImm64] = &&L_lsr_imm64,
        [kPlAsrImm64] = &&L_asr_imm64,
        [kPlLslImm32] = &&L_lsl_imm32,
        [kPlLsrImm32] = &&L_lsr_imm32,
        [kPlAsrImm32] = &&L_asr_imm32,
        [kPlMadd64]   = &&L_madd64,
        [kPlMsub64]   = &&L_msub64,
        [kPlMadd32]   = &&L_madd32,
        [kPlMsub32]   = &&L_msub32,
    };
    const PureLeafOp* p = prog->ops;
    goto *kDisp[p->op];
#define PL_NEXT() do { ++p; goto *kDisp[p->op]; } while (0)
L_mov_imm64: r[p->rd] = p->imm; PL_NEXT();
L_movk64:    r[p->rd] = (r[p->rn] & ~(0xFFFFULL << p->aux)) | p->imm; PL_NEXT();
L_movk32:    r[p->rd] = static_cast<uint32_t>((r[p->rn] & ~(0xFFFFULL << p->aux)) | p->imm); PL_NEXT();
L_mov_reg64: r[p->rd] = r[p->rm]; PL_NEXT();
L_mov_reg32: r[p->rd] = static_cast<uint32_t>(r[p->rm]); PL_NEXT();
L_add_imm64: r[p->rd] = r[p->rn] + p->imm; PL_NEXT();
L_sub_imm64: r[p->rd] = r[p->rn] - p->imm; PL_NEXT();
L_add_imm32: r[p->rd] = static_cast<uint32_t>(static_cast<uint32_t>(r[p->rn]) + static_cast<uint32_t>(p->imm)); PL_NEXT();
L_sub_imm32: r[p->rd] = static_cast<uint32_t>(static_cast<uint32_t>(r[p->rn]) - static_cast<uint32_t>(p->imm)); PL_NEXT();
L_and_imm64: r[p->rd] = r[p->rn] & p->imm; PL_NEXT();
L_orr_imm64: r[p->rd] = r[p->rn] | p->imm; PL_NEXT();
L_eor_imm64: r[p->rd] = r[p->rn] ^ p->imm; PL_NEXT();
L_and_imm32: r[p->rd] = static_cast<uint32_t>(r[p->rn]) & static_cast<uint32_t>(p->imm); PL_NEXT();
L_orr_imm32: r[p->rd] = static_cast<uint32_t>(r[p->rn]) | static_cast<uint32_t>(p->imm); PL_NEXT();
L_eor_imm32: r[p->rd] = static_cast<uint32_t>(r[p->rn]) ^ static_cast<uint32_t>(p->imm); PL_NEXT();
L_add_reg64: r[p->rd] = r[p->rn] + r[p->rm]; PL_NEXT();
L_sub_reg64: r[p->rd] = r[p->rn] - r[p->rm]; PL_NEXT();
L_add_reg32: r[p->rd] = static_cast<uint32_t>(static_cast<uint32_t>(r[p->rn]) + static_cast<uint32_t>(r[p->rm])); PL_NEXT();
L_sub_reg32: r[p->rd] = static_cast<uint32_t>(static_cast<uint32_t>(r[p->rn]) - static_cast<uint32_t>(r[p->rm])); PL_NEXT();
L_and_reg64: r[p->rd] = r[p->rn] & r[p->rm]; PL_NEXT();
L_orr_reg64: r[p->rd] = r[p->rn] | r[p->rm]; PL_NEXT();
L_eor_reg64: r[p->rd] = r[p->rn] ^ r[p->rm]; PL_NEXT();
L_and_reg32: r[p->rd] = static_cast<uint32_t>(r[p->rn]) & static_cast<uint32_t>(r[p->rm]); PL_NEXT();
L_orr_reg32: r[p->rd] = static_cast<uint32_t>(r[p->rn]) | static_cast<uint32_t>(r[p->rm]); PL_NEXT();
L_eor_reg32: r[p->rd] = static_cast<uint32_t>(r[p->rn]) ^ static_cast<uint32_t>(r[p->rm]); PL_NEXT();
L_bic_reg64: r[p->rd] = r[p->rn] & ~r[p->rm]; PL_NEXT();
L_mvn_reg64: r[p->rd] = ~r[p->rm]; PL_NEXT();
L_and_sh64:  r[p->rd] = r[p->rn] & applyShift64(r[p->rm], p->aux); PL_NEXT();
L_orr_sh64:  r[p->rd] = r[p->rn] | applyShift64(r[p->rm], p->aux); PL_NEXT();
L_eor_sh64:  r[p->rd] = r[p->rn] ^ applyShift64(r[p->rm], p->aux); PL_NEXT();
L_add_sh64:  r[p->rd] = r[p->rn] + applyShift64(r[p->rm], p->aux); PL_NEXT();
L_sub_sh64:  r[p->rd] = r[p->rn] - applyShift64(r[p->rm], p->aux); PL_NEXT();
L_lsl_imm64: r[p->rd] = r[p->rn] << (p->aux & 63u); PL_NEXT();
L_lsr_imm64: r[p->rd] = r[p->rn] >> (p->aux & 63u); PL_NEXT();
L_asr_imm64: r[p->rd] = static_cast<uint64_t>(static_cast<int64_t>(r[p->rn]) >> (p->aux & 63u)); PL_NEXT();
L_lsl_imm32: r[p->rd] = static_cast<uint32_t>(static_cast<uint32_t>(r[p->rn]) << (p->aux & 31u)); PL_NEXT();
L_lsr_imm32: r[p->rd] = static_cast<uint32_t>(r[p->rn]) >> (p->aux & 31u); PL_NEXT();
L_asr_imm32: r[p->rd] = static_cast<uint32_t>(static_cast<int32_t>(r[p->rn]) >> (p->aux & 31u)); PL_NEXT();
L_madd64:    r[p->rd] = r[p->aux] + r[p->rn] * r[p->rm]; PL_NEXT();
L_msub64:    r[p->rd] = r[p->aux] - r[p->rn] * r[p->rm]; PL_NEXT();
L_madd32:    r[p->rd] = static_cast<uint32_t>(static_cast<uint32_t>(r[p->aux]) + static_cast<uint32_t>(r[p->rn]) * static_cast<uint32_t>(r[p->rm])); PL_NEXT();
L_msub32:    r[p->rd] = static_cast<uint32_t>(static_cast<uint32_t>(r[p->aux]) - static_cast<uint32_t>(r[p->rn]) * static_cast<uint32_t>(r[p->rm])); PL_NEXT();
#undef PL_NEXT
L_done:
    return;
}

extern "C" __attribute__((noinline, visibility("hidden")))
void svbox_hr_exec_pure_leaf_fast(const void* prog, uint64_t* r) {
    execPureLeafProg(static_cast<const PureLeafProg*>(prog), r);
}

// Scheme B-Inner fast helper called by asm_exec_core.S (IR_ART_FAST_JNI) when speed-compiled
// base.odex calls a verified static-primitive ART JNI stub inside unsigned .odex code.
extern "C" __attribute__((noinline, visibility("hidden")))
int svbox_hr_asm_art_fast_jni(uint64_t stubPc, uint64_t* reg) {
    (void)stubPc;
    if (static_cast<uint32_t>(reg[20]) != 0u) return 0; // GC marking active
    const uint64_t threadPtr = reg[19];
    if (threadPtr < 0x10000ULL || (threadPtr & 7ULL) != 0ULL) return 0;
    if (*reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(threadPtr)) != 0u) return 0; // not kRunnable
    const uint64_t artMethodPtr = reg[0];
    if (artMethodPtr < 0x10000ULL || (artMethodPtr & 7ULL) != 0ULL) return 0;
    const uint32_t curEpoch = __atomic_load_n(&g_tramp_cache_epoch, __ATOMIC_ACQUIRE);
    if (curEpoch == 0u) return 0;
    const uint64_t jniTarget = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(artMethodPtr + 16ULL));
    if (jniTarget < 0x10000ULL || (jniTarget & 3ULL) != 0ULL) return 0;

    // Single-cache-line O(1) lookup in g_direct_cs_cache
    const uint32_t idx = static_cast<uint32_t>((jniTarget >> 2) ^ (jniTarget >> 10)) & kDirectCsCacheMask;
    DirectCsCacheEntry* e = &g_direct_cs_cache[idx];
    const PureLeafProg* leaf = nullptr;
    if (__builtin_expect(__atomic_load_n(&e->cached_epoch, __ATOMIC_ACQUIRE) == curEpoch &&
                         __atomic_load_n(&e->guest_pc, __ATOMIC_ACQUIRE) == jniTarget &&
                         (e->cached_flags & kTrampMetaFlagPureLeafCS) != 0u, 1)) {
        leaf = static_cast<const PureLeafProg*>(__atomic_load_n(&e->fast_target, __ATOMIC_ACQUIRE));
    } else {
        leaf = maybeWarmArtJniTarget(nullptr, artMethodPtr, curEpoch);
    }
    if (__builtin_expect(!leaf, 0)) return 0;

    // Shift ART Quick static-primitive args -> JNI C args (x0=JNIEnvExt*, x1=ArtMethod*, x2..x7=args)
    reg[7] = reg[6];
    reg[6] = reg[5];
    reg[5] = reg[4];
    reg[4] = reg[3];
    reg[3] = reg[2];
    reg[2] = reg[1];
    reg[1] = artMethodPtr;
    reg[0] = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(threadPtr + 208ULL));
    execPureLeafProg(leaf, reg);
    return 1;
}

// Phase 1: Zero-SIGSEGV entry point from pre-signed 32K static Trampoline Pool (tramp_pool.S)
// and from offline-patched signed system library call-sites (svbox_callsite_dispatch).
void runGuestFromTrampoline(uint64_t slotOrPc, TrampSavedState* st) {
    if (!st) return;
    const bool isDirectCallsite = (slotOrPc >= kTrampPoolCount);
    uint64_t curPc = 0;
    bool isContinuation = false;
    TrampMeta* metaPtr = nullptr;
    DirectCsCacheEntry* csPtr = nullptr;
    uint32_t metaCalls = 0u;
    if (isDirectCallsite) {
        curPc = slotOrPc;
        uint32_t csIdx = static_cast<uint32_t>((curPc >> 2) ^ (curPc >> 10)) & kDirectCsCacheMask;
        csPtr = &g_direct_cs_cache[csIdx];
        metaCalls = ++csPtr->call_count;
        if (__builtin_expect((metaCalls & 63u) == 1u, 0)) {
            uint64_t add = (metaCalls > 1u) ? 64ULL : 1ULL;
            __atomic_fetch_add(&g_prof_cs_hits, add, __ATOMIC_RELAXED);
            if (metaCalls > 1u) __atomic_fetch_add(&g_prof_tramp, 63ULL, __ATOMIC_RELAXED);
            profRecordEntry(true);
        }
    } else {
        uint32_t slot = static_cast<uint32_t>(slotOrPc);
        metaPtr = &g_tramp_meta[slot];
        metaCalls = ++metaPtr->call_count;
        if (__builtin_expect((metaCalls & 63u) == 1u, 0)) {
            if (metaCalls > 1u) {
                __atomic_fetch_add(&g_prof_tramp, 63ULL, __ATOMIC_RELAXED);
            }
            profRecordEntry(true);
        }
        curPc = __atomic_load_n(&metaPtr->guest_pc, __ATOMIC_ACQUIRE);
        if (!curPc) return;
        isContinuation = (metaPtr->eh_size & kTrampFlagContinuation) != 0u;
    }
    const uint64_t entryPc = curPc;
    st->exit_br_pc = 0ULL;

    const uint32_t curEpoch = __atomic_load_n(&g_tramp_cache_epoch, __ATOMIC_ACQUIRE);
    bool metaHit = false;
    uint32_t cachedFlags = 0u;
    IrPage* cachedPage = nullptr;
    uintptr_t curRangeLo = 0;
    uintptr_t curRangeHi = 0;
    hybrid_exec_range initRange;
    const hybrid_exec_range* rangePtr = nullptr;

    if (__builtin_expect(metaPtr != nullptr && !isContinuation && curEpoch != 0u &&
                         __atomic_load_n(&metaPtr->cached_epoch, __ATOMIC_ACQUIRE) == curEpoch, 1)) {
        metaHit = true;
        cachedFlags = metaPtr->cached_flags;
        void* ft = __atomic_load_n(&metaPtr->fast_target, __ATOMIC_ACQUIRE);
        if (__builtin_expect((cachedFlags & kTrampMetaFlagPureLeaf) != 0u && ft != nullptr, 1)) {
            execPureLeafProg(static_cast<const PureLeafProg*>(ft), st->reg);
            return;
        }
        curRangeLo = static_cast<uintptr_t>(metaPtr->cached_lo);
        curRangeHi = static_cast<uintptr_t>(metaPtr->cached_hi);
        cachedPage = static_cast<IrPage*>(ft);
    } else if (__builtin_expect(csPtr != nullptr && curEpoch != 0u &&
                                __atomic_load_n(&csPtr->cached_epoch, __ATOMIC_ACQUIRE) == curEpoch &&
                                __atomic_load_n(&csPtr->guest_pc, __ATOMIC_ACQUIRE) == curPc, 1)) {
        metaHit = true;
        cachedFlags = csPtr->cached_flags;
        void* ft = __atomic_load_n(&csPtr->fast_target, __ATOMIC_ACQUIRE);
        if (__builtin_expect((cachedFlags & kTrampMetaFlagPureLeaf) != 0u && ft != nullptr, 1)) {
            execPureLeafProg(static_cast<const PureLeafProg*>(ft), st->reg);
            return;
        }
        if (__builtin_expect((cachedFlags & kTrampMetaFlagArtFastJni) != 0u, 0)) {
            maybeWarmArtJniTarget(csPtr, st->reg[0], curEpoch);
        }
        curRangeLo = static_cast<uintptr_t>(csPtr->cached_lo);
        curRangeHi = static_cast<uintptr_t>(csPtr->cached_hi);
        cachedPage = static_cast<IrPage*>(ft);
    } else {
        if (g_api && g_api->find_range && g_api->find_range(static_cast<uintptr_t>(curPc), &initRange)) {
            rangePtr = &initRange;
            curRangeLo = initRange.lo;
            curRangeHi = initRange.hi;
            ensureRangeScanned(rangePtr);
        } else if (isDirectCallsite) {
            // Unmap race: target PC is no longer an unsigned range -> transparent tail jump!
            st->exit_br_pc = curPc;
            return;
        }
    }

    // For normal pool trampolines from signed native callers (e.g. pthread_create, JNI)
    // or signed continuation-trampoline callers (e.g. .odex art_jni_trampoline -> JNI tramp),
    // preserve authentic st->native_lr so if the guest exits BridgeStack via BR (dlopen/setjmp/longjmp),
    // the guest stack never retains an orphaned kTrampRetSentinel return address!
    bool useRealNativeLr = false;
    uint64_t wrappedUnsignedLr = 0ULL;
    if (!isContinuation && !isDirectCallsite && st->native_lr >= 0x10000ULL) {
        if (isTrampAddr(st->native_lr)) {
            useRealNativeLr = true;
        } else {
            // Fast in-bridge bounds check avoids cross-SO find_range when LR is in signed libart/libc!
            const bool lrMaybeUnsigned = (st->native_lr >= svbox_hr_cs_min_pc &&
                                          st->native_lr < svbox_hr_cs_max_pc);
            if (!lrMaybeUnsigned || !inUnsignedRanges(st->native_lr)) {
                useRealNativeLr = true;
            } else {
                // Caller is raw unsigned code (e.g. .odex art_jni_trampoline -> JNI trampoline):
                // wrap return PC in a real continuation trampoline instead of synthetic kTrampRetSentinel
                // so post-kNfMustExitBr (dlopen/setjmp/unwind) return resumes caller seamlessly!
                wrappedUnsignedLr = reinterpret_cast<uint64_t>(allocContTrampSlot(st->native_lr));
                st->reg[30] = wrappedUnsignedLr;
            }
        }
    }
    if (!isContinuation && !isDirectCallsite && !useRealNativeLr && !wrappedUnsignedLr) {
        st->reg[30] = kTrampRetSentinel;
    }
    st->reg[32] = 0ULL;
    st->reg[33] = 0ULL;
    if (__builtin_expect(!metaHit || (metaCalls & 63u) == 1u, 0)) {
        profSampleArenaPtrs(curPc, st->reg);
    }

    arm64_jit::Arm64CpuState cpu;
    cpu.exit_reason = 0;
    cpu.tpidr_el0 = 0;
    cpu.fault_addr = 0;
    cpu.excl_valid = 0;
    cpu.fpsr = st->fpsr;
    cpu.fpcr = st->fpcr;

    const bool curHasL2b = metaHit
        ? ((cachedFlags & kTrampMetaFlagNoL2b) == 0u)
        : (__atomic_load_n(&g_l2b_sym_count, __ATOMIC_RELAXED) > 0u);

    // Signals are NOT blocked (we did NOT enter via a signal handler) -> zero rt_sigprocmask syscalls!
    AsyncSigGuard sigGuard{0, true};

    ActiveCpuFrame activeFrame;
    pushActiveCpu(&activeFrame, st->reg, &curPc, &st->nzcv, st->v, &st->fpsr, &st->fpcr);
    uint64_t* prevLiveSp = nullptr;
    const uint64_t* prevLiveRegs = nullptr;
    if (g_api && g_api->bind_live_cpu) {
        g_api->bind_live_cpu(&st->reg[31], st->reg, &prevLiveSp, &prevLiveRegs);
    }

    bool neverL3 = metaHit && ((cachedFlags & kTrampMetaFlagNoL3) != 0u);

    // 1. Check L2-B Source-Compiled Wasm match (only on function-entry call trampolines)
    if (__builtin_expect(!isContinuation && curHasL2b, 0)) {
        uint32_t l2bSym = lookupL2bSym(curPc);
        if (l2bSym != kL2bSymNone) {
            b_memcpy(cpu.x, st->reg, sizeof(cpu.x));
            b_memcpy(cpu.v, st->v, sizeof(cpu.v));
            cpu.sp = st->reg[31];
            cpu.pc = curPc;
            cpu.nzcv = st->nzcv;
            if (dispatchL2bFromCpu(l2bSym, cpu)) {
                b_memcpy(st->reg, cpu.x, sizeof(cpu.x));
                b_memcpy(st->v, cpu.v, sizeof(cpu.v));
                st->reg[31] = cpu.sp;
                st->nzcv = cpu.nzcv;
                st->fpsr = cpu.fpsr;
                st->fpcr = cpu.fpcr;
                goto tramp_done;
            }
        }
    }

    // 2. Check L3 Hot-Function FORT Wasm DBT (only on function-entry call trampolines)
    if (!isContinuation && !neverL3) {
        int rpcSt = __atomic_load_n(&g_rpc_state, __ATOMIC_RELAXED);
        if (rpcSt == 0 || (rpcSt == 1 && g_fort_ready)) {
            b_memcpy(cpu.x, st->reg, sizeof(cpu.x));
            b_memcpy(cpu.v, st->v, sizeof(cpu.v));
            cpu.sp = st->reg[31];
            cpu.pc = curPc;
            cpu.nzcv = st->nzcv;
            int l3rc = dispatchL3FromCpu(cpu, rangePtr, &neverL3);
            if (l3rc != 0) {
                b_memcpy(st->reg, cpu.x, sizeof(cpu.x));
                b_memcpy(st->v, cpu.v, sizeof(cpu.v));
                st->reg[31] = cpu.sp;
                st->nzcv = cpu.nzcv;
                st->fpsr = cpu.fpsr;
                st->fpcr = cpu.fpcr;
                if (l3rc == 1) goto tramp_done;
                // l3rc == 2: clean partial-progress side-exit -> continue from new curPc in MT-SB!
                curPc = cpu.pc;
            }
        } else if (rpcSt < 0) {
            neverL3 = true;
        }
    }

    // 3. Phase 2 + 3: Execute in Pre-Signed ARM64 Assembly Fast Core + independent superblock_pack!
    if (__builtin_expect(!metaHit || (metaCalls & 63u) == 1u, 0)) {
        __atomic_fetch_add(&g_interp_calls_unsynced, metaHit ? 64ULL : 1ULL, __ATOMIC_RELAXED);
    }
    {
        const uint64_t stopPc = isContinuation ? 0ULL :
                                ((isDirectCallsite || useRealNativeLr) ? st->native_lr :
                                 (wrappedUnsignedLr ? wrappedUnsignedLr : kTrampRetSentinel));
        if (isContinuation && rangePtr && g_fort_ready) {
            maybeMountAotForRange_impl(rangePtr);
        }
        uint32_t asmHasFlags = curHasL2b ? 1u : 0u;
        if (metaHit) {
            if ((cachedFlags & kTrampMetaFlagHasAot) != 0u && stopPc != kBsearchRetSentinel) {
                asmHasFlags |= 2u;
            }
        } else if (stopPc != kBsearchRetSentinel && hasMountedAotInRange_impl(curRangeLo, curRangeHi)) {
            asmHasFlags |= 2u;
        }

        AsmExecCtx asmCtx{};
        asmCtx.reg = st->reg;
        asmCtx.curPc = curPc;
        asmCtx.nzcv = st->nzcv;
        asmCtx.cpu = &cpu;
        asmCtx.vregs = &st->v[0][0];
        asmCtx.faultCur = &activeFrame.cursor;
        asmCtx.curRangeLo = curRangeLo;
        asmCtx.curRangeHi = curRangeHi;
        asmCtx.stopSentinel = stopPc;
        asmCtx.sigGuard = &sigGuard;
        asmCtx.onBridgeStack = 1u;
        asmCtx.hasL2b = asmHasFlags;
        asmCtx.branchTicks = 0x40000000u;

        // Wave 4 Direct Musttail Fast-Entry: for cached non-AOT/leaf trampolines (e.g. JNI),
        // jump straight into superblock_pack without svbox_asm_exec_run or retarget lookup!
        if (__builtin_expect(metaHit && cachedPage != nullptr &&
                             curPc >= cachedPage->pageVa && curPc < cachedPage->pageVa + 4096ULL, 1)) {
            const IrInsn* entryIns = &cachedPage->insns[(curPc - cachedPage->pageVa) >> 2];
            if (__builtin_expect(entryIns->asmOp == IR_EXT_SUPERBLOCK, 1)) {
                asmCtx.pageBase = cachedPage->pageVa;
                asmCtx.pageIr = cachedPage->insns;
                activeFrame.cursor.pageBase = cachedPage->pageVa;
                activeFrame.cursor.pageIr = cachedPage->insns;
                activeFrame.cursor.curIns = entryIns;
                int sbRc = svbox_hr_ext_superblock_dispatch(&asmCtx, entryIns);
                activeFrame.cursor.curIns = nullptr;
                curPc = asmCtx.curPc;
                st->nzcv = static_cast<uint32_t>(asmCtx.nzcv);
                if (__builtin_expect(sbRc == 0 && stopPc != 0ULL && curPc == stopPc, 1)) {
                    goto tramp_done;
                }
                if (__builtin_expect(sbRc == 2, 0)) {
                    goto tramp_done;
                }
            }
        }

        // Populate per-slot / direct-callsite fast cache on cold miss once confirmed non-L3
        if (!metaHit && !isContinuation && rangePtr != nullptr && neverL3 && curEpoch != 0u &&
            (metaPtr != nullptr || csPtr != nullptr)) {
            IrPage* pg = getOrDecodeIrPage(entryPc, curRangeHi);
            if (pg && __atomic_load_n(&g_tramp_cache_epoch, __ATOMIC_ACQUIRE) == curEpoch) {
                uint32_t nf = kTrampMetaFlagNoL3;
                const bool noL2b = (!curHasL2b || lookupL2bSym(entryPc) == kL2bSymNone);
                if (noL2b) nf |= kTrampMetaFlagNoL2b;
                if ((asmHasFlags & 2u) != 0u) nf |= kTrampMetaFlagHasAot;
                void* fastPtr = static_cast<void*>(pg);
                uint64_t artJniTarget = 0ULL;
                void* artJniProg = nullptr;
                if (noL2b) {
                    bool csOnly = false;
                    if (PureLeafProg* leaf = tryBuildPureLeafProg(entryPc, curRangeLo, curRangeHi, &csOnly)) {
                        nf |= kTrampMetaFlagPureLeaf;
                        if (csOnly) nf |= kTrampMetaFlagPureLeafCS;
                        fastPtr = static_cast<void*>(leaf);
                    } else if (csPtr != nullptr && isStaticPrimitiveArtJniStub(entryPc, curRangeLo, curRangeHi)) {
                        nf |= kTrampMetaFlagArtFastJni;
                        artJniProg = static_cast<void*>(
                            maybeWarmArtJniTarget(nullptr, st->reg[0], curEpoch, &artJniTarget));
                    }
                }
                if (metaPtr != nullptr) {
                    metaPtr->cached_lo = static_cast<uint64_t>(curRangeLo);
                    metaPtr->cached_hi = static_cast<uint64_t>(curRangeHi);
                    metaPtr->cached_flags = nf;
                    __atomic_store_n(&metaPtr->fast_target, fastPtr, __ATOMIC_RELEASE);
                    __atomic_store_n(&metaPtr->cached_epoch, curEpoch, __ATOMIC_RELEASE);
                } else {
                    __atomic_store_n(&csPtr->cached_epoch, 0u, __ATOMIC_RELEASE);
                    csPtr->cached_lo = static_cast<uint64_t>(curRangeLo);
                    csPtr->cached_hi = static_cast<uint64_t>(curRangeHi);
                    csPtr->cached_flags = nf;
                    csPtr->art_jni_target = artJniTarget;
                    csPtr->art_jni_prog = artJniProg;
                    __atomic_store_n(&csPtr->fast_target, fastPtr, __ATOMIC_RELEASE);
                    __atomic_store_n(&csPtr->guest_pc, entryPc, __ATOMIC_RELEASE);
                    __atomic_store_n(&csPtr->cached_epoch, curEpoch, __ATOMIC_RELEASE);
                }
            }
        }

        for (;;) {
            asmCtx.curPc = curPc;
            asmCtx.layerAInsns = 0ULL;
            int rc = svbox_asm_exec_run(&asmCtx);
            if (asmCtx.layerAInsns) {
                __atomic_fetch_add(&g_prof_layera_insns, asmCtx.layerAInsns, __ATOMIC_RELAXED);
            }
            curPc = asmCtx.curPc;
            st->nzcv = static_cast<uint32_t>(asmCtx.nzcv);
            if (__builtin_expect(rc == kIrStopSentinel, 1)) {
                break;
            }
            if (__builtin_expect(rc == kIrExitToNative, 1)) {
                if (stopPc && curPc == stopPc) break;
                const uint8_t exitNf = lookupNativeFast(static_cast<uintptr_t>(curPc));
                if (exitNf >= kNfArenaMalloc && exitNf <= kNfArenaCppNew) {
                    if (arenaExecLibcAlloc(exitNf, st->reg)) {
                        curPc = st->reg[30];
                        if (curPc == kTrampRetSentinel || (stopPc && curPc == stopPc)) break;
                        if (isTrampAddr(curPc)) {
                            curPc = unwrapTrampAddr(curPc);
                            st->reg[30] = curPc;
                        }
                        if (!inUnsignedRanges(curPc, nullptr)) {
                            // Tail-call returned directly to signed caller!
                            st->exit_br_pc = curPc;
                            break;
                        }
                        continue;
                    }
                }
                const bool mustExitBr = (exitNf == kNfMustExitBr);
                if (!isContinuation && !isDirectCallsite) {
                    if (curPc == kTrampRetSentinel) break;
                    if (mustExitBr) {
                        if (isTrampAddr(st->reg[30])) st->reg[30] = unwrapTrampAddr(st->reg[30]);
                        st->exit_br_pc = curPc;
                        break;
                    }
                    if (!hybridLinkerInterceptOutbound(static_cast<uintptr_t>(curPc), st->reg, st->v)) {
                        svbox_bridge_call_native_fast(curPc, st->reg, st->v);
                    }
                    curPc = st->reg[30];
                    if (curPc == kTrampRetSentinel || (stopPc && curPc == stopPc)) break;
                    continue;
                } else {
                    // Continuation & Direct Call-Site mode: distinguish outbound BL/BLR call to
                    // signed code (reg[30] is unsigned resume PC) vs RET/tail-call back to signed!
                    if (curPc == kTrampRetSentinel) break;
                    uint64_t lr = st->reg[30];
                    if (isTrampAddr(lr)) {
                        lr = unwrapTrampAddr(lr);
                        st->reg[30] = lr;
                    }
                    hybrid_exec_range lrRng;
                    if (lr != curPc && inUnsignedRanges(lr, &lrRng)) {
                        // For non-local jumps (setjmp/longjmp/fork/unwind), ART OAT/JIT calls into
                        // libart.so, or protected game engines calling protector-sensitive APIs:
                        // preserve authentic guest LR and exit BridgeStack cleanly via BR curPc!
                        if (mustExitBr ||
                            isArtManagedCallerForLr(lrRng.path, static_cast<uintptr_t>(curPc)) ||
                            (isProtectorForLr(lrRng.path) &&
                             !isSafeCalleeForProtectedEngine(static_cast<uintptr_t>(curPc), st->reg[0]))) {
                            profRecordNativeExit(curPc, lr);
                            st->exit_br_pc = curPc;
                            break;
                        }
                        if (!hybridLinkerInterceptOutbound(static_cast<uintptr_t>(curPc), st->reg, st->v, true)) {
                            svbox_bridge_call_native_fast(curPc, st->reg, st->v);
                        }
                        curPc = st->reg[30];
                        if (stopPc && curPc == stopPc) break;
                        if (isTrampAddr(curPc)) curPc = unwrapTrampAddr(curPc);
                        continue;
                    }
                    // Returning or tail-calling back into signed native code: exit via BR curPc!
                    st->exit_br_pc = curPc;
                    break;
                }
            }
            // kIrUnsupInsn
            if (g_api && g_api->log_event) {
                uint32_t bad = *reinterpret_cast<const uint32_t*>(curPc);
                hybrid_exec_range nr;
                const char* badPath = rangePtr ? rangePtr->path : "?";
                if (g_api->find_range && g_api->find_range(curPc, &nr) && nr.path[0]) {
                    badPath = nr.path;
                }
                g_api->log_event("UNSUP_INSN", badPath, curPc, bad);
            }
            break;
        }
        st->fpsr = cpu.fpsr;
        st->fpcr = cpu.fpcr;
    }

tramp_done:
    if (g_api && g_api->bind_live_cpu) {
        g_api->bind_live_cpu(prevLiveSp, prevLiveRegs, nullptr, nullptr);
    }
    popActiveCpu(&activeFrame);
}
} // namespace svbox_hr

extern "C" __attribute__((visibility("default")))
int _start_bridge(const svbox_hybrid_host_api* api, int op, void* uctx_p,
                  const hybrid_exec_range* range) {
    if (!api || api->version != SVBOX_HYBRID_API_VERSION) return -1;
    if (op == HYBRID_OP_INIT) {
        g_api = api;
        superblockPackEnsureLoaded();
        return 0;
    }
    if (!g_api) g_api = api;
    if (op == HYBRID_OP_RANGE_ADD) {
        // Invalidate any stale IR pages if this virtual address range was reused,
        // register range in fast callsite dispatch table, activate pre-signed call-sites,
        // and install signed dlsym GOT hooks.
        if (range) {
            invalidateIrPages(range->lo, range->hi);
            callsiteRangeAdd(range->lo, range->hi);
            activateSignedCallsites();
            hybridLinkerOnUnsignedMapped(nullptr);
        }
        return 0;
    }
    if (op == HYBRID_OP_RANGE_DEL) {
        if (range) {
            callsiteRangeDel(range->lo, range->hi);
            unregisterRangeSyms(range->lo, range->hi);
            hybridLinkerOnUnsignedUnmapped(range->lo, range->hi);
            invalidateIrPages(range->lo, range->hi);
        }
        return 0;
    }
    if (op == HYBRID_OP_FAULT) {
        return handleFault(uctx_p, range);
    }
    if (op == HYBRID_OP_TRANSLATE_FAULT) {
        return translateBridgeFault(uctx_p);
    }
    return 0;
}
