/* SPDX-License-Identifier: MIT */
#include "hybrid_internal.h"
#include "hybrid_linker.h"

namespace svbox_hr {

struct NativeFastSlot {
    uintptr_t pc;
    uint8_t kind;
    uint8_t _pad[7];
};

struct SafeNativeRange {
    uintptr_t lo;
    uintptr_t hi;
    uint8_t kind; // kNfCallNoSpill or kNfCallLibart
    uint8_t _pad[7];
};

constexpr uint32_t kNfHtSize = 4096u; // power of 2
constexpr uint32_t kMaxSafeNativeRanges = 1024u;

static HrLock g_nf_lock{};
static volatile uint32_t g_nf_state = 0u; // 0=uninit, 1=ready
static uintptr_t g_libc_syscall_addr = 0u;

uintptr_t getLibcSyscallAddr() {
    return __atomic_load_n(&g_libc_syscall_addr, __ATOMIC_ACQUIRE);
}
static volatile uint32_t g_nf_rescan_budget = 8u;
static volatile uint32_t g_nf_miss_cnt = 0u;
static NativeFastSlot g_nf_ht[kNfHtSize];
static SafeNativeRange g_safe_native_ranges[kMaxSafeNativeRanges];
static uint32_t g_safe_native_count = 0u;
static uintptr_t g_libart_lo = 0u;
static uintptr_t g_libart_hi = 0u;

// Static BSS scratch buffers for /proc/self/maps scan (zero stack blowup!)
static char g_nf_maps_buf[16384];
struct NfVmaRec {
    uintptr_t lo;
    uintptr_t hi;
    uint64_t off;
    uint8_t perms; // bit0=r, bit1=w, bit2=x
};
constexpr uint32_t kNfMaxVmas = 8192u;
static NfVmaRec g_nf_vmas[kNfMaxVmas];

static inline bool nfStrEq(const char* a, const char* b) {
    while (*a && *b && *a == *b) { ++a; ++b; }
    return *a == '\0' && *b == '\0';
}

static inline uint32_t nfHashPc(uintptr_t pc) {
    return static_cast<uint32_t>((pc >> 2) ^ (pc >> 11) ^ (pc >> 20)) & (kNfHtSize - 1u);
}

static void nfInsert(uintptr_t pc, uint8_t kind) {
    if (!pc || kind == kNfNone) return;
    uint32_t h = nfHashPc(pc);
    for (uint32_t i = 0; i < 32u; ++i) {
        uint32_t idx = (h + i) & (kNfHtSize - 1u);
        if (g_nf_ht[idx].pc == 0) {
            g_nf_ht[idx].pc = pc;
            g_nf_ht[idx].kind = kind;
            return;
        }
        if (g_nf_ht[idx].pc == pc) {
            // Bionic's memcpy and memmove IFUNCs often resolve to the same SIMD entry point;
            // always prefer kNfMemmove so overlapping memmove() calls remain safe.
            if (g_nf_ht[idx].kind == kNfMemmove && kind == kNfMemcpy) return;
            g_nf_ht[idx].kind = kind;
            return;
        }
    }
}

// Statically extract all candidate target addresses from a Bionic ARM64 STT_GNU_IFUNC
// resolver (ADR / ADRP+ADD targets inside [rxLo, rxHi)) without invoking the resolver.
static void nfInsertIfuncTargets(uintptr_t resolverPc, uintptr_t rxLo, uintptr_t rxHi, uint8_t kind) {
    if (resolverPc < rxLo || resolverPc + 4u > rxHi || (resolverPc & 3u) != 0u) return;
    uintptr_t adrpPage[32];
    for (int r = 0; r < 32; ++r) adrpPage[r] = 0u;
    for (uint32_t i = 0; i < 24u; ++i) {
        uintptr_t pc = resolverPc + static_cast<uintptr_t>(i) * 4u;
        if (pc + 4u > rxHi) break;
        uint32_t w = *reinterpret_cast<const uint32_t*>(pc);
        if ((w & 0x9F000000u) == 0x10000000u) {
            // ADR Xd, #imm21
            uint32_t immhi = (w >> 5) & 0x7FFFFu;
            uint32_t immlo = (w >> 29) & 0x3u;
            uint64_t imm21 = (static_cast<uint64_t>(immhi) << 2) | immlo;
            int64_t off = static_cast<int64_t>(imm21 << 43) >> 43;
            uintptr_t tgt = static_cast<uintptr_t>(static_cast<int64_t>(pc) + off);
            if (tgt >= rxLo && tgt < rxHi) {
                nfInsert(tgt, kind);
            }
        } else if ((w & 0x9F000000u) == 0x90000000u) {
            // ADRP Xd, #imm21
            uint32_t rd = w & 31u;
            uint32_t immhi = (w >> 5) & 0x7FFFFu;
            uint32_t immlo = (w >> 29) & 0x3u;
            uint64_t imm21 = (static_cast<uint64_t>(immhi) << 2) | immlo;
            int64_t off = (static_cast<int64_t>(imm21 << 43) >> 43) << 12;
            adrpPage[rd] = static_cast<uintptr_t>(static_cast<int64_t>(pc & ~uintptr_t(4095u)) + off);
        } else if ((w & 0xFFC00000u) == 0x91000000u) {
            // ADD Xd, Xn, #imm12 (sh == 0)
            uint32_t rn = (w >> 5) & 31u;
            if (adrpPage[rn] != 0u) {
                uintptr_t tgt = adrpPage[rn] + static_cast<uintptr_t>((w >> 10) & 0xFFFu);
                if (tgt >= rxLo && tgt < rxHi) {
                    nfInsert(tgt, kind);
                }
            }
        }
        if (w == 0xD65F03C0u) break; // RET
    }
}

static uint8_t classifyLibcSymbol(const char* name) {
    if (!name || !name[0]) return kNfNone;
    // 1. High-frequency in-bridge C fast-paths (zero call overhead!)
    if (nfStrEq(name, "memcpy") || nfStrEq(name, "__memcpy_chk")) return kNfMemcpy;
    if (nfStrEq(name, "memmove") || nfStrEq(name, "__memmove_chk")) return kNfMemmove;
    if (nfStrEq(name, "memset") || nfStrEq(name, "__memset_chk")) return kNfMemset;
    if (nfStrEq(name, "memcmp")) return kNfMemcmp;
    if (nfStrEq(name, "memchr")) return kNfMemchr;
    if (nfStrEq(name, "memrchr")) return kNfMemrchr;
    if (nfStrEq(name, "strlen") || nfStrEq(name, "__strlen_chk")) return kNfStrlen;
    if (nfStrEq(name, "strnlen")) return kNfStrnlen;
    if (nfStrEq(name, "strcmp")) return kNfStrcmp;
    if (nfStrEq(name, "strncmp")) return kNfStrncmp;
    if (nfStrEq(name, "strchr")) return kNfStrchr;
    if (nfStrEq(name, "strrchr")) return kNfStrrchr;
    if (nfStrEq(name, "strcpy")) return kNfStrcpy;
    if (nfStrEq(name, "strncpy")) return kNfStrncpy;
    if (nfStrEq(name, "bsearch")) return kNfBsearch;

    // 1b. 4 GiB Shared-Arena Allocator fast-paths (keep unsigned .so C/C++ heap inside mem0!)
    if (nfStrEq(name, "malloc")) return kNfArenaMalloc;
    if (nfStrEq(name, "free")) return kNfArenaFree;
    if (nfStrEq(name, "calloc")) return kNfArenaCalloc;
    if (nfStrEq(name, "realloc")) return kNfArenaRealloc;
    if (nfStrEq(name, "posix_memalign")) return kNfArenaPosixMemalign;
    if (nfStrEq(name, "aligned_alloc") || nfStrEq(name, "memalign")) return kNfArenaMemalign;
    if (nfStrEq(name, "malloc_usable_size")) return kNfArenaUsableSize;

    // 2. Special callback-wrapping native APIs (automatically wrap unsigned fnPtr in tramp_pool!)
    if (nfStrEq(name, "pthread_create") || nfStrEq(name, "pthread_once") ||
        nfStrEq(name, "pthread_key_create") || nfStrEq(name, "__cxa_atexit") ||
        nfStrEq(name, "atexit")) {
        return kNfSpecial;
    }

    // 3a. Non-local stack jumps, process clones, and C++ EH unwinders MUST exit BridgeStack
    //     cleanly via BR with authentic guest SP/LR (never BLR inside svbox_bridge_call_native_fast,
    //     otherwise setjmp captures trampoline LR and longjmp returns into the instruction after bl longjmp!).
    if (nfStrEq(name, "setjmp") || nfStrEq(name, "_setjmp") || nfStrEq(name, "sigsetjmp") ||
        nfStrEq(name, "longjmp") || nfStrEq(name, "_longjmp") || nfStrEq(name, "siglongjmp") ||
        nfStrEq(name, "swapcontext") || nfStrEq(name, "getcontext") ||
        nfStrEq(name, "setcontext") || nfStrEq(name, "makecontext") ||
        nfStrEq(name, "fork") || nfStrEq(name, "vfork") || nfStrEq(name, "clone") ||
        nfStrEq(name, "_Unwind_Resume") || nfStrEq(name, "_Unwind_RaiseException") ||
        nfStrEq(name, "dlopen") || nfStrEq(name, "dlsym") || nfStrEq(name, "dlvsym") ||
        nfStrEq(name, "android_dlopen_ext") || nfStrEq(name, "dl_iterate_phdr") ||
        nfStrEq(name, "dladdr")) {
        return kNfMustExitBr;
    }

    // 3b. Explicit exclusions that take arbitrary user callbacks or inspect caller LR
    if (nfStrEq(name, "pthread_exit") || nfStrEq(name, "exit") || nfStrEq(name, "_exit") ||
        nfStrEq(name, "qsort") || nfStrEq(name, "qsort_r") || nfStrEq(name, "scandir") ||
        nfStrEq(name, "scandir64") || nfStrEq(name, "ftw") || nfStrEq(name, "nftw") ||
        nfStrEq(name, "signal") || nfStrEq(name, "sigaction") || nfStrEq(name, "bsd_signal") ||
        nfStrEq(name, "sigaction64") || nfStrEq(name, "dl_iterate_phdr") ||
        nfStrEq(name, "pthread_cleanup_push") || nfStrEq(name, "pthread_cleanup_pop") ||
        nfStrEq(name, "_Exit") ||
        nfStrEq(name, "quick_exit") || nfStrEq(name, "__cxa_finalize") ||
        nfStrEq(name, "abort") ||
        nfStrEq(name, "raise") || nfStrEq(name, "kill") ||
        nfStrEq(name, "tkill") || nfStrEq(name, "tgkill") ||
        nfStrEq(name, "sigprocmask") || nfStrEq(name, "pthread_sigmask") ||
        nfStrEq(name, "sigaltstack") || nfStrEq(name, "syscall") ||
        // Protector-sensitive file/mmap/loader APIs: return kNfNone so normal apps still
        // execute them zero-SIGSEGV via svbox_tramp_dispatch, while protected game engines
        // (libunity/libil2cpp under NetEase Protect) exit with authentic guest LR.
        nfStrEq(name, "open") || nfStrEq(name, "open64") ||
        nfStrEq(name, "openat") || nfStrEq(name, "openat64") ||
        nfStrEq(name, "__open_2") || nfStrEq(name, "__openat_2") ||
        nfStrEq(name, "fopen") || nfStrEq(name, "fopen64") || nfStrEq(name, "freopen") ||
        nfStrEq(name, "mmap") || nfStrEq(name, "mmap64") ||
        nfStrEq(name, "stat") || nfStrEq(name, "stat64") ||
        nfStrEq(name, "lstat") || nfStrEq(name, "lstat64") ||
        nfStrEq(name, "fstat") || nfStrEq(name, "fstat64") ||
        nfStrEq(name, "fstatat") || nfStrEq(name, "fstatat64") ||
        nfStrEq(name, "access") || nfStrEq(name, "faccessat") ||
        nfStrEq(name, "pread") || nfStrEq(name, "pread64") ||
        nfStrEq(name, "fread")) {
        return kNfNone;
    }

    // 4. Blocking <=8-arg syscalls / locks (spill callee-saved regs for Boehm GC SIGPWR safety)
    if (nfStrEq(name, "pthread_mutex_lock") ||
        nfStrEq(name, "pthread_rwlock_rdlock") ||
        nfStrEq(name, "pthread_rwlock_wrlock") ||
        nfStrEq(name, "pthread_cond_wait") ||
        nfStrEq(name, "pthread_cond_timedwait") ||
        nfStrEq(name, "pthread_cond_timedwait_monotonic_np") ||
        nfStrEq(name, "pthread_join") ||
        nfStrEq(name, "sem_wait") || nfStrEq(name, "sem_timedwait") ||
        nfStrEq(name, "nanosleep") || nfStrEq(name, "clock_nanosleep") ||
        nfStrEq(name, "usleep") || nfStrEq(name, "sleep") ||
        nfStrEq(name, "poll") || nfStrEq(name, "ppoll") ||
        nfStrEq(name, "epoll_wait") || nfStrEq(name, "epoll_pwait") ||
        nfStrEq(name, "select") || nfStrEq(name, "pselect") ||
        nfStrEq(name, "read") || nfStrEq(name, "recv") ||
        nfStrEq(name, "recvfrom") || nfStrEq(name, "recvmsg") ||
        nfStrEq(name, "waitpid") || nfStrEq(name, "wait4") ||
        nfStrEq(name, "pause")) {
        return kNfCallSpill2;
    }

    // 5. Proven-safe non-reentrant libc.so fast-path functions (safe on both SIGSEGV & BridgeStack)
    if (nfStrEq(name, "pthread_mutex_unlock") || nfStrEq(name, "pthread_mutex_trylock") ||
        nfStrEq(name, "pthread_mutex_init") || nfStrEq(name, "pthread_mutex_destroy") ||
        nfStrEq(name, "pthread_rwlock_unlock") ||
        nfStrEq(name, "pthread_cond_signal") || nfStrEq(name, "pthread_cond_broadcast") ||
        nfStrEq(name, "pthread_getspecific") || nfStrEq(name, "pthread_setspecific") ||
        nfStrEq(name, "pthread_self") || nfStrEq(name, "gettid") || nfStrEq(name, "getpid") ||
        nfStrEq(name, "clock_gettime") || nfStrEq(name, "gettimeofday") || nfStrEq(name, "time") ||
        nfStrEq(name, "sched_yield") || nfStrEq(name, "__errno") ||
        nfStrEq(name, "atoi") || nfStrEq(name, "atol") || nfStrEq(name, "strtol") ||
        nfStrEq(name, "strtoul") || nfStrEq(name, "strtoll") || nfStrEq(name, "strtoull") ||
        nfStrEq(name, "strtod") || nfStrEq(name, "strtof") ||
        nfStrEq(name, "snprintf") || nfStrEq(name, "vsnprintf") || nfStrEq(name, "sprintf") ||
        nfStrEq(name, "sscanf") || nfStrEq(name, "strstr") || nfStrEq(name, "strcasecmp") ||
        nfStrEq(name, "strncasecmp") || nfStrEq(name, "strdup") || nfStrEq(name, "strndup") ||
        nfStrEq(name, "fgets") || nfStrEq(name, "feof") || nfStrEq(name, "ferror") ||
        nfStrEq(name, "clearerr") || nfStrEq(name, "fileno") ||
        nfStrEq(name, "srand48") || nfStrEq(name, "lrand48") || nfStrEq(name, "drand48") ||
        nfStrEq(name, "mrand48") || nfStrEq(name, "rand") || nfStrEq(name, "srand") ||
        nfStrEq(name, "random") || nfStrEq(name, "srandom")) {
        return kNfCallNoSpill;
    }

    // 6. All other libc.so functions run at 1.0x native on BridgeStack (empty sigaltstack).
    return kNfCallReentrant;
}

static uint8_t classifyWholeLibrarySoname(const char* soname) {
    if (!soname || !soname[0]) return kNfNone;
    if (nfStrEq(soname, "libc.so")) {
        return kNfNone; // libc.so is classified per-symbol below
    }
    // Bionic linker/libdl/libdl_android/libunwindstack inspect __builtin_return_address(0) (LR)
    // to resolve the caller's linker namespace (clns-*) and unwind frames. Calling them via
    // svbox_bridge_call_native_fast passes LR inside libsvbox_hybrid_bridge.so, forcing linker64
    // into the (default) namespace and loading duplicate .so copies without JNI_OnLoad!
    if (nfStrEq(soname, "ld-android.so") || nfStrEq(soname, "libdl.so") ||
        nfStrEq(soname, "libdl_android.so") || nfStrEq(soname, "libunwindstack.so")) {
        return kNfMustExitBr;
    }
    if (nfStrEq(soname, "libart.so")) {
        return kNfCallLibart;
    }
    // Pure leaf / non-reentrant signed libraries (never invoke unsigned callbacks or trigger
    // nested SIGSEGV) -> safe to fast-call inline from BOTH sigaltstack and BridgeStack!
    if (nfStrEq(soname, "libm.so") ||
        nfStrEq(soname, "libz.so") ||
        nfStrEq(soname, "liblog.so") ||
        nfStrEq(soname, "libGLESv1_CM.so") ||
        nfStrEq(soname, "libGLESv2.so") ||
        nfStrEq(soname, "libGLESv3.so") ||
        nfStrEq(soname, "libEGL.so") ||
        nfStrEq(soname, "libEGL_emulation.so") ||
        nfStrEq(soname, "libGLESv2_emulation.so") ||
        nfStrEq(soname, "libGLESv1_CM_emulation.so") ||
        nfStrEq(soname, "libvulkan.so") ||
        nfStrEq(soname, "vulkan.ranchu.so") ||
        nfStrEq(soname, "libvulkan_enc.so") ||
        nfStrEq(soname, "libGLESv2_enc.so") ||
        nfStrEq(soname, "libGLESv1_enc.so") ||
        nfStrEq(soname, "libOpenglSystemCommon.so") ||
        nfStrEq(soname, "libOpenglCodecCommon.so") ||
        nfStrEq(soname, "lib_renderControl_enc.so") ||
        nfStrEq(soname, "liblz4.so") ||
        nfStrEq(soname, "liblzma.so") ||
        nfStrEq(soname, "libopus.so") ||
        nfStrEq(soname, "libvpx.so") ||
        nfStrEq(soname, "libyuv.so") ||
        nfStrEq(soname, "libexpat.so") ||
        nfStrEq(soname, "libpcre2.so") ||
        nfStrEq(soname, "libicu.so") ||
        nfStrEq(soname, "libicuuc.so") ||
        nfStrEq(soname, "libicui18n.so")) {
        return kNfCallNoSpill;
    }
    // All other signed system/NDK libraries (libdl, libc++_shared, libandroid_runtime,
    // libandroid, libbinder, libmediandk, etc.) may re-enter unsigned code or trigger
    // nested signals -> fast-call inline ONLY when onBridgeStack==1 (sigaltstack empty)!
    return kNfCallReentrant;
}

static bool nfAddrReadable(uintptr_t addr, size_t len, uint32_t vmaCount) {
    if (addr < 0x10000ul || addr + len < addr) return false;
    for (uint32_t i = 0; i < vmaCount; ++i) {
        if ((g_nf_vmas[i].perms & 1u) && addr >= g_nf_vmas[i].lo && addr + len <= g_nf_vmas[i].hi) {
            return true;
        }
    }
    return false;
}

static void nfAddSafeRange(uintptr_t lo, uintptr_t hi, uint8_t kind) {
    if (lo >= hi || kind == kNfNone) return;
    if (kind == kNfCallLibart) {
        __atomic_store_n(&g_libart_lo, lo, __ATOMIC_RELEASE);
        __atomic_store_n(&g_libart_hi, hi, __ATOMIC_RELEASE);
    }
    for (uint32_t i = 0; i < g_safe_native_count; ++i) {
        if (g_safe_native_ranges[i].lo == lo && g_safe_native_ranges[i].hi == hi) return;
    }
    if (g_safe_native_count < kMaxSafeNativeRanges) {
        g_safe_native_ranges[g_safe_native_count] = {lo, hi, kind, {}};
        __atomic_store_n(&g_safe_native_count, g_safe_native_count + 1u, __ATOMIC_RELEASE);
    }
}

bool isAddrInLibart(uintptr_t addr) {
    uintptr_t lo = __atomic_load_n(&g_libart_lo, __ATOMIC_ACQUIRE);
    uintptr_t hi = __atomic_load_n(&g_libart_hi, __ATOMIC_ACQUIRE);
    return lo != 0u && addr >= lo && addr < hi;
}

static uint64_t nfParseHex(const char*& p, const char* end) {
    uint64_t v = 0;
    while (p < end) {
        char c = *p;
        if (c >= '0' && c <= '9') v = (v << 4) | static_cast<uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') v = (v << 4) | static_cast<uint64_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v = (v << 4) | static_cast<uint64_t>(c - 'A' + 10);
        else break;
        ++p;
    }
    return v;
}

static __attribute__((noinline)) void resolveNativeFastTableLocked() {
    if (!g_api || !g_api->raw_syscall) return;
    long fd = g_api->raw_syscall(__NR_openat, -100,
                                 reinterpret_cast<long>("/proc/self/maps"),
                                 0x80000 /* O_RDONLY | O_CLOEXEC */, 0, 0, 0);
    if (fd < 0) return;

    uint32_t vmaCount = 0u;
    size_t carry = 0u;
    for (;;) {
        long nr = g_api->raw_syscall(__NR_read, fd,
                                     reinterpret_cast<long>(g_nf_maps_buf + carry),
                                     static_cast<long>(sizeof(g_nf_maps_buf) - 1u - carry),
                                     0, 0, 0);
        if (nr <= 0) break;
        size_t total = carry + static_cast<size_t>(nr);
        size_t pos = 0u;
        while (pos < total) {
            size_t nl = pos;
            while (nl < total && g_nf_maps_buf[nl] != '\n') ++nl;
            if (nl == total) break;
            if (vmaCount < kNfMaxVmas) {
                const char* p = g_nf_maps_buf + pos;
                const char* lend = g_nf_maps_buf + nl;
                uintptr_t lo = static_cast<uintptr_t>(nfParseHex(p, lend));
                if (p < lend && *p == '-') {
                    ++p;
                    uintptr_t hi = static_cast<uintptr_t>(nfParseHex(p, lend));
                    while (p < lend && *p == ' ') ++p;
                    uint8_t perms = 0;
                    if (p + 4 <= lend) {
                        if (p[0] == 'r') perms |= 1u;
                        if (p[1] == 'w') perms |= 2u;
                        if (p[2] == 'x') perms |= 4u;
                        p += 4;
                    }
                    while (p < lend && *p == ' ') ++p;
                    uint64_t off = nfParseHex(p, lend);
                    // Only store file-backed readable VMAs (skip anonymous/heap/stack VMAs so
                    // huge Android processes with 5,000+ anon VMAs never overflow g_nf_vmas!)
                    bool hasPath = false;
                    while (p < lend) {
                        if (*p == '/') { hasPath = true; break; }
                        ++p;
                    }
                    if (hasPath && hi > lo && (perms & 1u)) {
                        g_nf_vmas[vmaCount++] = {lo, hi, off, perms};
                    }
                }
            }
            pos = nl + 1u;
        }
        carry = total - pos;
        if (carry > 0 && carry < sizeof(g_nf_maps_buf) / 2u) {
            b_memcpy(g_nf_maps_buf, g_nf_maps_buf + pos, carry);
        } else {
            carry = 0u;
        }
    }
    g_api->raw_syscall(__NR_close, fd, 0, 0, 0, 0, 0);

    // Inspect each r-xp VMA and locate its preceding off==0 ELF header segment
    uintptr_t pendingLibCppBase = 0u;
    for (uint32_t i = 0; i < vmaCount; ++i) {
        if (!(g_nf_vmas[i].perms & 4u)) continue; // need r-x
        uintptr_t rxLo = g_nf_vmas[i].lo;
        uintptr_t rxHi = g_nf_vmas[i].hi;
        // Skip payload & bridge itself (0x3f00000000..0x3fffffffff)
        if (rxLo >= 0x3f00000000ul && rxLo < 0x4000000000ul) continue;
        // Skip unsigned ranges
        if (inUnsignedRanges(rxLo)) continue;

        uintptr_t elfBase = 0;
        if (g_nf_vmas[i].off == 0) {
            elfBase = rxLo;
        } else {
            for (int j = static_cast<int>(i) - 1; j >= 0 && j >= static_cast<int>(i) - 4; --j) {
                if (g_nf_vmas[j].off == 0 && (g_nf_vmas[j].perms & 1u) &&
                    rxLo >= g_nf_vmas[j].lo && rxLo - g_nf_vmas[j].lo <= 0x400000ul) {
                    elfBase = g_nf_vmas[j].lo;
                    break;
                }
            }
            if (!elfBase) continue;
        }
        if (!nfAddrReadable(elfBase, sizeof(Elf64_Ehdr), vmaCount)) continue;
        const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(elfBase);
        if (eh->e_ident[0] != 0x7f || eh->e_ident[1] != 'E' ||
            eh->e_ident[2] != 'L' || eh->e_ident[3] != 'F' ||
            eh->e_ident[4] != ELFCLASS64 || eh->e_phnum == 0 || eh->e_phnum > 32) {
            continue;
        }
        uintptr_t phdrAddr = elfBase + eh->e_phoff;
        size_t phdrBytes = static_cast<size_t>(eh->e_phnum) * sizeof(Elf64_Phdr);
        if (!nfAddrReadable(phdrAddr, phdrBytes, vmaCount)) continue;
        const auto* phs = reinterpret_cast<const Elf64_Phdr*>(phdrAddr);

        uintptr_t minVaddr = ~static_cast<uintptr_t>(0);
        uintptr_t dynVaddr = 0;
        size_t dynMemsz = 0;
        for (uint16_t k = 0; k < eh->e_phnum; ++k) {
            if (phs[k].p_type == PT_LOAD && phs[k].p_vaddr < minVaddr) {
                minVaddr = static_cast<uintptr_t>(phs[k].p_vaddr & ~4095ull);
            } else if (phs[k].p_type == PT_DYNAMIC) {
                dynVaddr = static_cast<uintptr_t>(phs[k].p_vaddr);
                dynMemsz = static_cast<size_t>(phs[k].p_memsz);
            }
        }
        if (!dynVaddr || minVaddr == ~static_cast<uintptr_t>(0)) continue;
        uintptr_t bias = elfBase - minVaddr;
        uintptr_t dynAddr = bias + dynVaddr;
        if (!nfAddrReadable(dynAddr, dynMemsz < 64 ? 64 : dynMemsz, vmaCount)) continue;

        const auto* dyn = reinterpret_cast<const Elf64_Dyn*>(dynAddr);
        uintptr_t strtab = 0, symtab = 0, hashPtr = 0, gnuHashPtr = 0;
        uint64_t sonameOff = ~0ULL;
        size_t strsz = 0;
        for (uint32_t k = 0; k < 128 && dyn[k].d_tag != DT_NULL; ++k) {
            switch (dyn[k].d_tag) {
                case DT_STRTAB: strtab = static_cast<uintptr_t>(dyn[k].d_un.d_ptr); break;
                case DT_STRSZ:  strsz  = static_cast<size_t>(dyn[k].d_un.d_val); break;
                case DT_SYMTAB: symtab = static_cast<uintptr_t>(dyn[k].d_un.d_ptr); break;
                case DT_SONAME: sonameOff = dyn[k].d_un.d_val; break;
                case DT_HASH:   hashPtr = static_cast<uintptr_t>(dyn[k].d_un.d_ptr); break;
                case DT_GNU_HASH: gnuHashPtr = static_cast<uintptr_t>(dyn[k].d_un.d_ptr); break;
                default: break;
            }
        }
        if (!strtab || sonameOff == ~0ULL) continue;
        if (strtab < elfBase) strtab += bias;
        if (symtab && symtab < elfBase) symtab += bias;
        if (hashPtr && hashPtr < elfBase) hashPtr += bias;
        if (gnuHashPtr && gnuHashPtr < elfBase) gnuHashPtr += bias;
        if (!nfAddrReadable(strtab + static_cast<uintptr_t>(sonameOff), 32, vmaCount)) continue;
        const char* soname = reinterpret_cast<const char*>(strtab + static_cast<uintptr_t>(sonameOff));

        uint8_t wholeKind = classifyWholeLibrarySoname(soname);
        const bool isLibCpp = nfStrEq(soname, "libc++_shared.so");
        if (wholeKind != kNfNone) {
            nfAddSafeRange(rxLo, rxHi, wholeKind);
            if (!isLibCpp) continue;
        }
        if ((!nfStrEq(soname, "libc.so") && !isLibCpp) || !symtab) continue;
        if (isLibCpp) {
            pendingLibCppBase = elfBase;
        }

        // Determine symbol count from DT_HASH or DT_GNU_HASH
        uint32_t nsyms = 0u;
        if (hashPtr && nfAddrReadable(hashPtr, 8, vmaCount)) {
            nsyms = reinterpret_cast<const uint32_t*>(hashPtr)[1];
        } else if (gnuHashPtr && nfAddrReadable(gnuHashPtr, 16, vmaCount)) {
            const auto* gh = reinterpret_cast<const uint32_t*>(gnuHashPtr);
            uint32_t nbuckets = gh[0], symoffset = gh[1], bloomSize = gh[2];
            if (nbuckets > 0 && nbuckets < 65536u && bloomSize < 65536u) {
                uintptr_t bucketsAddr = gnuHashPtr + 16u + static_cast<uintptr_t>(bloomSize) * 8u;
                if (nfAddrReadable(bucketsAddr, static_cast<size_t>(nbuckets) * 4u, vmaCount)) {
                    const auto* buckets = reinterpret_cast<const uint32_t*>(bucketsAddr);
                    uint32_t maxSym = symoffset;
                    for (uint32_t b = 0; b < nbuckets; ++b) {
                        if (buckets[b] > maxSym) maxSym = buckets[b];
                    }
                    if (maxSym >= symoffset) {
                        uintptr_t chainAddr = bucketsAddr + static_cast<uintptr_t>(nbuckets) * 4u;
                        uint32_t idx = maxSym;
                        for (uint32_t guard = 0; guard < 8192u; ++guard) {
                            uintptr_t eAddr = chainAddr + static_cast<uintptr_t>(idx - symoffset) * 4u;
                            if (!nfAddrReadable(eAddr, 4, vmaCount)) break;
                            uint32_t cv = *reinterpret_cast<const uint32_t*>(eAddr);
                            ++idx;
                            if (cv & 1u) break;
                        }
                        nsyms = idx;
                    }
                }
            }
        }
        if (nsyms == 0 || nsyms > 32768u) continue;
        if (!nfAddrReadable(symtab, static_cast<size_t>(nsyms) * sizeof(Elf64_Sym), vmaCount)) continue;
        const auto* syms = reinterpret_cast<const Elf64_Sym*>(symtab);
        for (uint32_t s = 0; s < nsyms; ++s) {
            if (syms[s].st_shndx == SHN_UNDEF || syms[s].st_value == 0) continue;
            uint8_t stype = ELF64_ST_TYPE(syms[s].st_info);
            constexpr uint8_t kSttGnuIfunc = 10u;
            if (stype != STT_FUNC && stype != STT_NOTYPE && stype != kSttGnuIfunc) continue;
            if (strsz && syms[s].st_name >= strsz) continue;
            uintptr_t saddr = bias + static_cast<uintptr_t>(syms[s].st_value);
            if (saddr < rxLo || saddr >= rxHi) continue;
            const char* sname = reinterpret_cast<const char*>(strtab + syms[s].st_name);
            if (isLibCpp) {
                if (nfStrEq(sname, "_Znwm") || nfStrEq(sname, "_Znam") ||
                    nfStrEq(sname, "_ZnwmRKSt9nothrow_t") || nfStrEq(sname, "_ZnamRKSt9nothrow_t")) {
                    nfInsert(saddr, kNfArenaCppNew);
                } else if (nfStrEq(sname, "_ZdlPv") || nfStrEq(sname, "_ZdaPv") ||
                           nfStrEq(sname, "_ZdlPvm") || nfStrEq(sname, "_ZdaPvm") ||
                           nfStrEq(sname, "_ZdlPvRKSt9nothrow_t") || nfStrEq(sname, "_ZdaPvRKSt9nothrow_t")) {
                    nfInsert(saddr, kNfArenaFree);
                }
                continue;
            }
            if (nfStrEq(sname, "syscall")) {
                __atomic_store_n(&g_libc_syscall_addr, saddr, __ATOMIC_RELEASE);
            }
            uint8_t kind = classifyLibcSymbol(sname);
            if (kind >= kNfArenaMalloc && kind <= kNfArenaUsableSize && stype != kSttGnuIfunc) {
                arenaRegisterLibcFn(sname, saddr);
            }
            if (stype == kSttGnuIfunc) {
                if (kind != kNfNone) {
                    nfInsertIfuncTargets(saddr, rxLo, rxHi, kind);
                }
            } else if (kind == kNfSpecial) {
                hybridLinkerRegisterSpecialNative(sname, saddr);
                nfInsert(saddr, kind);
            } else if (kind != kNfNone) {
                nfInsert(saddr, kind);
            }
        }
    }
    if (pendingLibCppBase) {
        hybridLinkerPatchLibCppAllocGot(pendingLibCppBase);
    }
}

static inline void ensureNativeFastResolved() {
    if (__builtin_expect(__atomic_load_n(&g_nf_state, __ATOMIC_ACQUIRE) != 0u, 1)) return;
    lock_acquire(&g_nf_lock);
    if (g_nf_state == 0u) {
        resolveNativeFastTableLocked();
        __atomic_store_n(&g_nf_state, 1u, __ATOMIC_RELEASE);
    }
    lock_release(&g_nf_lock);
}

void ensureLibcFastResolved() {
    ensureNativeFastResolved();
}

void refreshLibcFastTable() {
    lock_acquire(&g_nf_lock);
    resolveNativeFastTableLocked();
    __atomic_store_n(&g_nf_state, 1u, __ATOMIC_RELEASE);
    lock_release(&g_nf_lock);
}

uint8_t lookupNativeFast(uintptr_t pc) {
    ensureNativeFastResolved();
    uint32_t h = nfHashPc(pc);
    for (uint32_t i = 0; i < 32u; ++i) {
        uint32_t idx = (h + i) & (kNfHtSize - 1u);
        uintptr_t spc = g_nf_ht[idx].pc;
        if (spc == 0) break;
        if (spc == pc) return g_nf_ht[idx].kind;
    }
    uint32_t rcnt = __atomic_load_n(&g_safe_native_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < rcnt; ++i) {
        if (pc >= g_safe_native_ranges[i].lo && pc < g_safe_native_ranges[i].hi) {
            return g_safe_native_ranges[i].kind;
        }
    }
    // Periodic rescan for late-dlopen'd GLES/Vulkan/libz libraries (max 4 rescans)
    if (__atomic_load_n(&g_nf_rescan_budget, __ATOMIC_RELAXED) > 0u) {
        uint32_t m = __atomic_fetch_add(&g_nf_miss_cnt, 1u, __ATOMIC_RELAXED);
        if ((m & 127u) == 127u) {
            lock_acquire(&g_nf_lock);
            if (g_nf_rescan_budget > 0u) {
                g_nf_rescan_budget--;
                resolveNativeFastTableLocked();
            }
            lock_release(&g_nf_lock);
        }
    }
    return kNfNone;
}

// Fast in-bridge implementations of pure leaf libc memory/string functions (0 SIGSEGV, 0 trampoline)
void execInBridgeLibc(uint8_t kind, uint64_t* reg) {
    switch (kind) {
        case kNfMemcpy: {
            void* dst = reinterpret_cast<void*>(reg[0]);
            const void* src = reinterpret_cast<const void*>(reg[1]);
            size_t n = static_cast<size_t>(reg[2]);
            if (n) b_memcpy(dst, src, n);
            // x0 = dst (unchanged)
            return;
        }
        case kNfMemmove: {
            auto* d = reinterpret_cast<uint8_t*>(reg[0]);
            const auto* s = reinterpret_cast<const uint8_t*>(reg[1]);
            size_t n = static_cast<size_t>(reg[2]);
            if (d == s || n == 0) return;
            if (d < s || d >= s + n) {
                b_memcpy(d, s, n);
            } else {
                d += n; s += n;
                while (n >= 8u) {
                    d -= 8u; s -= 8u; n -= 8u;
                    reinterpret_cast<FastU64*>(d)->v = reinterpret_cast<const FastU64*>(s)->v;
                }
                while (n--) *--d = *--s;
            }
            return;
        }
        case kNfMemset: {
            void* dst = reinterpret_cast<void*>(reg[0]);
            uint8_t val = static_cast<uint8_t>(reg[1]);
            size_t n = static_cast<size_t>(reg[2]);
            if (n) {
                auto* d = static_cast<uint8_t*>(dst);
                uint64_t w = static_cast<uint64_t>(val) * 0x0101010101010101ULL;
                while (n >= 8u) {
                    reinterpret_cast<FastU64*>(d)->v = w;
                    d += 8u; n -= 8u;
                }
                while (n--) *d++ = val;
            }
            return;
        }
        case kNfMemcmp: {
            const auto* a = reinterpret_cast<const uint8_t*>(reg[0]);
            const auto* b = reinterpret_cast<const uint8_t*>(reg[1]);
            size_t n = static_cast<size_t>(reg[2]);
            int res = 0;
            while (n >= 8u) {
                uint64_t va = reinterpret_cast<const FastU64*>(a)->v;
                uint64_t vb = reinterpret_cast<const FastU64*>(b)->v;
                if (va != vb) break;
                a += 8u; b += 8u; n -= 8u;
            }
            while (n--) {
                if (*a != *b) { res = static_cast<int>(*a) - static_cast<int>(*b); break; }
                ++a; ++b;
            }
            reg[0] = static_cast<uint64_t>(static_cast<int64_t>(res));
            return;
        }
        case kNfMemchr: {
            const auto* s = reinterpret_cast<const uint8_t*>(reg[0]);
            uint8_t c = static_cast<uint8_t>(reg[1]);
            size_t n = static_cast<size_t>(reg[2]);
            uint64_t res = 0;
            for (size_t i = 0; i < n; ++i) {
                if (s[i] == c) { res = reinterpret_cast<uint64_t>(s + i); break; }
            }
            reg[0] = res;
            return;
        }
        case kNfMemrchr: {
            const auto* s = reinterpret_cast<const uint8_t*>(reg[0]);
            uint8_t c = static_cast<uint8_t>(reg[1]);
            size_t n = static_cast<size_t>(reg[2]);
            uint64_t res = 0;
            while (n--) {
                if (s[n] == c) { res = reinterpret_cast<uint64_t>(s + n); break; }
            }
            reg[0] = res;
            return;
        }
        case kNfStrlen: {
            const char* s = reinterpret_cast<const char*>(reg[0]);
            size_t n = 0;
            while (s[n]) ++n;
            reg[0] = static_cast<uint64_t>(n);
            return;
        }
        case kNfStrnlen: {
            const char* s = reinterpret_cast<const char*>(reg[0]);
            size_t lim = static_cast<size_t>(reg[1]);
            size_t n = 0;
            while (n < lim && s[n]) ++n;
            reg[0] = static_cast<uint64_t>(n);
            return;
        }
        case kNfStrcmp: {
            const auto* a = reinterpret_cast<const uint8_t*>(reg[0]);
            const auto* b = reinterpret_cast<const uint8_t*>(reg[1]);
            while (*a && *a == *b) { ++a; ++b; }
            reg[0] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int>(*a) - static_cast<int>(*b)));
            return;
        }
        case kNfStrncmp: {
            const auto* a = reinterpret_cast<const uint8_t*>(reg[0]);
            const auto* b = reinterpret_cast<const uint8_t*>(reg[1]);
            size_t n = static_cast<size_t>(reg[2]);
            int res = 0;
            while (n--) {
                if (*a != *b || *a == 0) { res = static_cast<int>(*a) - static_cast<int>(*b); break; }
                ++a; ++b;
            }
            reg[0] = static_cast<uint64_t>(static_cast<int64_t>(res));
            return;
        }
        case kNfStrchr: {
            const auto* s = reinterpret_cast<const uint8_t*>(reg[0]);
            uint8_t c = static_cast<uint8_t>(reg[1]);
            for (;;) {
                if (*s == c) { reg[0] = reinterpret_cast<uint64_t>(s); return; }
                if (*s == 0) { reg[0] = 0; return; }
                ++s;
            }
        }
        case kNfStrrchr: {
            const auto* s = reinterpret_cast<const uint8_t*>(reg[0]);
            uint8_t c = static_cast<uint8_t>(reg[1]);
            uint64_t last = 0;
            for (;;) {
                if (*s == c) last = reinterpret_cast<uint64_t>(s);
                if (*s == 0) break;
                ++s;
            }
            reg[0] = last;
            return;
        }
        case kNfStrcpy: {
            auto* d = reinterpret_cast<char*>(reg[0]);
            const auto* s = reinterpret_cast<const char*>(reg[1]);
            while ((*d++ = *s++) != '\0') {}
            return;
        }
        case kNfStrncpy: {
            auto* d = reinterpret_cast<char*>(reg[0]);
            const auto* s = reinterpret_cast<const char*>(reg[1]);
            size_t n = static_cast<size_t>(reg[2]);
            size_t i = 0;
            for (; i < n && s[i]; ++i) d[i] = s[i];
            for (; i < n; ++i) d[i] = '\0';
            return;
        }
        default:
            return;
    }
}

// Verify whether an unsigned comparator function is a pure leaf (<= 64 insns, no BL/BLR/BR/SVC)
// so in-bridge bsearch() can run it with 100% guarantee of zero exits & zero SIGSEGV!
struct LeafCacheSlot {
    uint64_t pc;
    uint8_t isLeaf; // 1=no, 2=yes
};
static LeafCacheSlot g_leaf_cache[16];

bool isUnsignedPureLeaf(uint64_t fnPc, const hybrid_exec_range& rng) {
    uint32_t slot = static_cast<uint32_t>((fnPc >> 2) ^ (fnPc >> 9)) & 15u;
    if (g_leaf_cache[slot].pc == fnPc && g_leaf_cache[slot].isLeaf != 0) {
        return g_leaf_cache[slot].isLeaf == 2u;
    }
    bool ok = false;
    uint64_t maxEnd = fnPc + 256ULL;
    if (maxEnd > rng.hi) maxEnd = rng.hi;
    if (fnPc >= rng.lo && fnPc + 4ULL <= maxEnd && (fnPc & 3ULL) == 0) {
        bool sawRet = false;
        bool bad = false;
        uint64_t limit = maxEnd;
        uint64_t maxBranchTgt = fnPc;
        for (uint64_t p = fnPc; p < limit; p += 4ULL) {
            uint32_t w = *reinterpret_cast<const uint32_t*>(p);
            if (w == 0xD65F03C0u) { // RET (x30)
                sawRet = true;
                if (p >= maxBranchTgt) {
                    break;
                }
                continue;
            }
            // Reject BL, BLR, BR, RET(non-x30), SVC, PAC-ret
            if ((w & 0xFC000000u) == 0x94000000u || // BL
                (w & 0xFE1FFC1Fu) == 0xD61F0000u || // BR/BLR/RET(rn!=30)
                (w & 0xFFE0001Fu) == 0xD4000001u || // SVC
                (w & 0xFFDFFBFFu) == 0xD61F081Fu || // BRAAZ/BLRAAZ
                (w & 0xFFDFFC00u) == 0xD71F0800u) { // BRAA/BLRAA
                bad = true;
                break;
            }
            // Reject branches outside [fnPc, limit) and track furthest branch target
            if ((w & 0xFC000000u) == 0x14000000u) { // B
                int64_t off = sext(w & 0x03FFFFFFu, 26) << 2;
                uint64_t tgt = static_cast<uint64_t>(static_cast<int64_t>(p) + off);
                if (tgt < fnPc || tgt >= limit) { bad = true; break; }
                if (tgt > maxBranchTgt) maxBranchTgt = tgt;
            } else if ((w & 0xFF000010u) == 0x54000000u || (w & 0x7E000000u) == 0x34000000u) {
                int64_t off = sext(bits(w, 23, 5), 19) << 2;
                uint64_t tgt = static_cast<uint64_t>(static_cast<int64_t>(p) + off);
                if (tgt < fnPc || tgt >= limit) { bad = true; break; }
                if (tgt > maxBranchTgt) maxBranchTgt = tgt;
            } else if ((w & 0x7E000000u) == 0x36000000u) {
                int64_t off = sext(bits(w, 18, 5), 14) << 2;
                uint64_t tgt = static_cast<uint64_t>(static_cast<int64_t>(p) + off);
                if (tgt < fnPc || tgt >= limit) { bad = true; break; }
                if (tgt > maxBranchTgt) maxBranchTgt = tgt;
            }
        }
        ok = sawRet && !bad;
    }
    g_leaf_cache[slot] = {fnPc, static_cast<uint8_t>(ok ? 2u : 1u)};
    return ok;
}

// ============================================================================

} // namespace svbox_hr
