#include "userspace_exec.h"

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/auxv.h>
#include <sys/mman.h>

extern "C" {
extern char userspace_exec_tramp_start[];
extern char userspace_exec_tramp_end[];
}

namespace {

// AArch64 Linux / HongMeng raw syscall numbers
constexpr long kNrGetdents64      = 61;
constexpr long kNrOpenat          = 56;
constexpr long kNrClose           = 57;
constexpr long kNrRead            = 63;
constexpr long kNrWrite           = 64;
constexpr long kNrPread64         = 67;
constexpr long kNrFcntl           = 25;
constexpr long kNrSetTidAddress   = 96;
constexpr long kNrSetRobustList   = 99;
constexpr long kNrSigaltstack     = 132;
constexpr long kNrRtSigaction     = 134;
constexpr long kNrSchedYield      = 124;
constexpr long kNrPrctl           = 167;
constexpr long kPrHmJit           = 0x6a6974;
constexpr long kNrGetuid          = 174;
constexpr long kNrGeteuid         = 175;
constexpr long kNrGetgid          = 176;
constexpr long kNrGetegid         = 177;
constexpr long kNrMunmap          = 215;
constexpr long kNrMmap            = 222;
constexpr long kNrMprotect        = 226;
constexpr long kNrGetrandom       = 278;

constexpr uint32_t kPtOhosRandomData = 0x65a3dbe7u;

constexpr size_t kPageSize         = 4096;
constexpr size_t kNewStackSize     = 8u * 1024u * 1024u; // 8 MiB (demand-paged)
constexpr size_t kMaxUnmaps        = 16384;
constexpr size_t kMaxPhdrs         = 32;
constexpr size_t kMaxLoadSegs      = 16;
constexpr size_t kMaxProts         = 32;

inline long RawSyscall(long nr, long a0 = 0, long a1 = 0, long a2 = 0,
                       long a3 = 0, long a4 = 0, long a5 = 0) {
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    register long x5 __asm__("x5") = a5;
    register long x8 __asm__("x8") = nr;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8)
                     : "memory");
    return x0;
}

inline size_t StrLen(const char* s) {
    size_t n = 0;
    while (s && s[n]) ++n;
    return n;
}

inline void MemCpy(void* dst, const void* src, size_t n) {
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
}

inline void MemSet(void* dst, uint8_t v, size_t n) {
    auto* d = static_cast<uint8_t*>(dst);
    for (size_t i = 0; i < n; ++i) d[i] = v;
}

inline bool StrEq(const char* a, const char* b) {
    while (*a && *b) {
        if (*a != *b) return false;
        ++a;
        ++b;
    }
    return *a == *b;
}

inline uint64_t AlignDown(uint64_t v, uint64_t a) {
    return v & ~(a - 1);
}

inline uint64_t AlignUp(uint64_t v, uint64_t a) {
    return (v + a - 1) & ~(a - 1);
}

inline bool RangesOverlap(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) {
    return a0 < b1 && b0 < a1;
}

void FlushICache(void* addr, size_t len) {
    uintptr_t start = reinterpret_cast<uintptr_t>(addr);
    uintptr_t end = start + len;
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uintptr_t dline = uintptr_t{4} << ((ctr >> 16) & 0xf);
    uintptr_t iline = uintptr_t{4} << (ctr & 0xf);
    for (uintptr_t p = start & ~(dline - 1); p < end; p += dline) {
        __asm__ volatile("dc cvau, %0" : : "r"(p) : "memory");
    }
    __asm__ volatile("dsb ish" : : : "memory");
    for (uintptr_t p = start & ~(iline - 1); p < end; p += iline) {
        __asm__ volatile("ic ivau, %0" : : "r"(p) : "memory");
    }
    __asm__ volatile("dsb ish\nisb" : : : "memory");
}

long PreadAll(int fd, void* buf, size_t count, uint64_t offset) {
    uint8_t* p = static_cast<uint8_t*>(buf);
    size_t done = 0;
    while (done < count) {
        long r = RawSyscall(kNrPread64, fd, reinterpret_cast<long>(p + done),
                            static_cast<long>(count - done),
                            static_cast<long>(offset + done));
        if (r == -EINTR) continue;
        if (r <= 0) return r < 0 ? r : -EIO;
        done += static_cast<size_t>(r);
    }
    return static_cast<long>(done);
}

// Must match exact offsets in userspace_exec_tramp.S!
struct TrampUnmap {
    uint64_t addr;
    uint64_t len;
};

struct TrampSeg {
    uint64_t file_off;
    uint64_t vaddr;
    uint64_t filesz;
    uint64_t memsz;
    uint64_t prot;
    uint64_t direct_ok;
};

struct TrampProt {
    uint64_t addr;
    uint64_t len;
    uint64_t prot;
};

struct TrampPlan {
    uint64_t work_sp;      // 0
    uint64_t init_sp;      // 8
    uint64_t entry_pc;     // 16
    uint64_t elf_fd;       // 24
    uint64_t map_base;     // 32
    uint64_t map_len;      // 40
    uint64_t unmap_ptr;    // 48
    uint64_t unmap_count;  // 56
    uint64_t seg_ptr;      // 64
    uint64_t seg_count;    // 72
    uint64_t prot_ptr;     // 80
    uint64_t prot_count;   // 88
    uint64_t rand_vaddr;   // 96
    uint64_t rand_val;     // 104
};

static_assert(offsetof(TrampPlan, work_sp) == 0, "TrampPlan layout");
static_assert(offsetof(TrampPlan, init_sp) == 8, "TrampPlan layout");
static_assert(offsetof(TrampPlan, entry_pc) == 16, "TrampPlan layout");
static_assert(offsetof(TrampPlan, elf_fd) == 24, "TrampPlan layout");
static_assert(offsetof(TrampPlan, map_base) == 32, "TrampPlan layout");
static_assert(offsetof(TrampPlan, map_len) == 40, "TrampPlan layout");
static_assert(offsetof(TrampPlan, unmap_ptr) == 48, "TrampPlan layout");
static_assert(offsetof(TrampPlan, unmap_count) == 56, "TrampPlan layout");
static_assert(offsetof(TrampPlan, seg_ptr) == 64, "TrampPlan layout");
static_assert(offsetof(TrampPlan, seg_count) == 72, "TrampPlan layout");
static_assert(offsetof(TrampPlan, prot_ptr) == 80, "TrampPlan layout");
static_assert(offsetof(TrampPlan, prot_count) == 88, "TrampPlan layout");
static_assert(offsetof(TrampPlan, rand_vaddr) == 96, "TrampPlan layout");
static_assert(offsetof(TrampPlan, rand_val) == 104, "TrampPlan layout");
static_assert(sizeof(TrampUnmap) == 16, "TrampUnmap size");
static_assert(sizeof(TrampSeg) == 48, "TrampSeg size");
static_assert(sizeof(TrampProt) == 24, "TrampProt size");

struct KeepRange {
    uint64_t lo;
    uint64_t hi;
};

void EmitUnmapSubtracted(TrampUnmap* out, size_t* count, size_t cap,
                         uint64_t lo, uint64_t hi,
                         const KeepRange* keeps, size_t keepCount) {
    if (lo >= hi) return;
    // Small worklist of pending pieces (at most keepCount + 1 pieces)
    uint64_t pLo[8];
    uint64_t pHi[8];
    size_t pn = 1;
    pLo[0] = lo;
    pHi[0] = hi;

    for (size_t k = 0; k < keepCount; ++k) {
        uint64_t nLo[8];
        uint64_t nHi[8];
        size_t nn = 0;
        for (size_t i = 0; i < pn; ++i) {
            uint64_t a = pLo[i];
            uint64_t b = pHi[i];
            if (!RangesOverlap(a, b, keeps[k].lo, keeps[k].hi)) {
                if (nn < 8) { nLo[nn] = a; nHi[nn] = b; ++nn; }
            } else {
                if (a < keeps[k].lo && nn < 8) {
                    nLo[nn] = a; nHi[nn] = keeps[k].lo; ++nn;
                }
                if (b > keeps[k].hi && nn < 8) {
                    nLo[nn] = keeps[k].hi; nHi[nn] = b; ++nn;
                }
            }
        }
        pn = nn;
        for (size_t i = 0; i < pn; ++i) {
            pLo[i] = nLo[i];
            pHi[i] = nHi[i];
        }
    }

    for (size_t i = 0; i < pn; ++i) {
        if (pLo[i] < pHi[i] && *count < cap) {
            out[*count].addr = pLo[i];
            out[*count].len = pHi[i] - pLo[i];
            ++(*count);
        }
    }
}

bool ParseHex(const char** p, uint64_t* out) {
    uint64_t v = 0;
    const char* s = *p;
    bool any = false;
    while (*s) {
        uint64_t d;
        if (*s >= '0' && *s <= '9') d = static_cast<uint64_t>(*s - '0');
        else if (*s >= 'a' && *s <= 'f') d = static_cast<uint64_t>(*s - 'a' + 10);
        else if (*s >= 'A' && *s <= 'F') d = static_cast<uint64_t>(*s - 'A' + 10);
        else break;
        v = (v << 4) | d;
        ++s;
        any = true;
    }
    *p = s;
    *out = v;
    return any;
}

bool IsSpecialKernelVma(const char* line, uint64_t lo, uint64_t hi, uint64_t vdsoAddr) {
    if (vdsoAddr && lo <= vdsoAddr && vdsoAddr < hi) return true;
    // Find last '[' token
    const char* bracket = nullptr;
    for (const char* p = line; *p; ++p) {
        if (*p == '[') bracket = p;
    }
    if (!bracket) return false;
    return StrEq(bracket, "[vdso]") ||
           StrEq(bracket, "[vvar]") ||
           StrEq(bracket, "[vvar_vclock]") ||
           StrEq(bracket, "[vectors]") ||
           StrEq(bracket, "[kshare]") ||
           StrEq(bracket, "[shmm]");
}

bool IsProtectedDeviceVma(const char* line) {
    // Check if the path token starts with "/dev/" (e.g. /dev/hvgr0 GPU aperture)
    const char* p = line;
    for (int col = 0; col < 5; ++col) {
        while (*p && *p != ' ') ++p;
        while (*p == ' ') ++p;
    }
    return p[0] == '/' && p[1] == 'd' && p[2] == 'e' && p[3] == 'v' && p[4] == '/';
}

bool FindAnyOverlap(uint64_t winLo, uint64_t winHi,
                    char* conflictOut, size_t conflictCap) {
    long fd = RawSyscall(kNrOpenat, AT_FDCWD,
                         reinterpret_cast<long>("/proc/self/maps"),
                         O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return false;
    char buf[4096];
    char line[512];
    size_t lineLen = 0;
    bool hit = false;

    auto checkLine = [&]() {
        if (hit || lineLen == 0) return;
        line[lineLen] = '\0';
        const char* p = line;
        uint64_t lo = 0, hi = 0;
        if (!ParseHex(&p, &lo) || *p != '-') return;
        ++p;
        if (!ParseHex(&p, &hi) || hi <= lo) return;
        if (!RangesOverlap(lo, hi, winLo, winHi)) return;
        hit = true;
        if (conflictOut && conflictCap > 0) {
            size_t n = lineLen < (conflictCap - 1) ? lineLen : (conflictCap - 1);
            MemCpy(conflictOut, line, n);
            conflictOut[n] = '\0';
        }
    };

    while (!hit) {
        long n = RawSyscall(kNrRead, fd, reinterpret_cast<long>(buf), sizeof(buf));
        if (n == -EINTR) continue;
        if (n <= 0) break;
        for (long i = 0; i < n; ++i) {
            if (buf[i] == '\n') {
                checkLine();
                lineLen = 0;
                if (hit) break;
            } else if (lineLen + 1 < sizeof(line)) {
                line[lineLen++] = buf[i];
            }
        }
    }
    if (!hit && lineLen > 0) checkLine();
    RawSyscall(kNrClose, fd);
    return hit;
}

bool FindProtectedOverlap(uint64_t winLo, uint64_t winHi, uint64_t vdsoAddr,
                          char* conflictOut, size_t conflictCap) {
    long fd = RawSyscall(kNrOpenat, AT_FDCWD,
                         reinterpret_cast<long>("/proc/self/maps"),
                         O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return false;
    char buf[4096];
    char line[512];
    size_t lineLen = 0;
    bool hit = false;

    auto checkLine = [&]() {
        if (hit || lineLen == 0) return;
        line[lineLen] = '\0';
        const char* p = line;
        uint64_t lo = 0, hi = 0;
        if (!ParseHex(&p, &lo) || *p != '-') return;
        ++p;
        if (!ParseHex(&p, &hi) || hi <= lo) return;
        if (!RangesOverlap(lo, hi, winLo, winHi)) return;
        if (IsSpecialKernelVma(line, lo, hi, vdsoAddr) || IsProtectedDeviceVma(line)) {
            hit = true;
            if (conflictOut && conflictCap > 0) {
                size_t n = lineLen < (conflictCap - 1) ? lineLen : (conflictCap - 1);
                MemCpy(conflictOut, line, n);
                conflictOut[n] = '\0';
            }
        }
    };

    while (!hit) {
        long n = RawSyscall(kNrRead, fd, reinterpret_cast<long>(buf), sizeof(buf));
        if (n == -EINTR) continue;
        if (n <= 0) break;
        for (long i = 0; i < n; ++i) {
            if (buf[i] == '\n') {
                checkLine();
                lineLen = 0;
                if (hit) break;
            } else if (lineLen + 1 < sizeof(line)) {
                line[lineLen++] = buf[i];
            }
        }
    }
    if (!hit && lineLen > 0) checkLine();
    RawSyscall(kNrClose, fd);
    return hit;
}

size_t CollectUnmaps(TrampUnmap* out, size_t cap,
                     const KeepRange* keeps, size_t keepCount,
                     uint64_t vdsoAddr) {
    long fd = RawSyscall(kNrOpenat, AT_FDCWD,
                         reinterpret_cast<long>("/proc/self/maps"),
                         O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return 0;

    size_t count = 0;
    char buf[4096];
    char line[1024];
    size_t lineLen = 0;

    for (;;) {
        long n = RawSyscall(kNrRead, fd, reinterpret_cast<long>(buf), sizeof(buf));
        if (n == -EINTR) continue;
        if (n <= 0) break;
        for (long i = 0; i < n; ++i) {
            char c = buf[i];
            if (c == '\n') {
                line[lineLen] = '\0';
                const char* p = line;
                uint64_t lo = 0, hi = 0;
                if (ParseHex(&p, &lo) && *p == '-') {
                    ++p;
                    if (ParseHex(&p, &hi) && hi > lo && !IsSpecialKernelVma(line, lo, hi, vdsoAddr)) {
                        EmitUnmapSubtracted(out, &count, cap, lo, hi, keeps, keepCount);
                    }
                }
                lineLen = 0;
            } else if (lineLen + 1 < sizeof(line)) {
                line[lineLen++] = c;
            }
        }
    }
    if (lineLen > 0) {
        line[lineLen] = '\0';
        const char* p = line;
        uint64_t lo = 0, hi = 0;
        if (ParseHex(&p, &lo) && *p == '-') {
            ++p;
            if (ParseHex(&p, &hi) && hi > lo && !IsSpecialKernelVma(line, lo, hi, vdsoAddr)) {
                EmitUnmapSubtracted(out, &count, cap, lo, hi, keeps, keepCount);
            }
        }
    }
    RawSyscall(kNrClose, fd);
    return count;
}

void CloseCloexecFds(int keepElfFd) {
    long dfd = RawSyscall(kNrOpenat, AT_FDCWD,
                          reinterpret_cast<long>("/proc/self/fd"),
                          O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (dfd < 0) return;

    struct LinuxDirent64 {
        uint64_t d_ino;
        int64_t  d_off;
        uint16_t d_reclen;
        uint8_t  d_type;
        char     d_name[1];
    };

    alignas(8) uint8_t dbuf[4096];
    for (;;) {
        long n = RawSyscall(kNrGetdents64, dfd, reinterpret_cast<long>(dbuf), sizeof(dbuf));
        if (n == -EINTR) continue;
        if (n <= 0) break;
        long pos = 0;
        while (pos < n) {
            auto* d = reinterpret_cast<LinuxDirent64*>(dbuf + pos);
            if (d->d_reclen == 0) break;
            const char* name = d->d_name;
            if (name[0] >= '0' && name[0] <= '9') {
                int fd = 0;
                bool valid = true;
                for (const char* p = name; *p; ++p) {
                    if (*p < '0' || *p > '9') { valid = false; break; }
                    fd = fd * 10 + (*p - '0');
                }
                if (valid && fd != static_cast<int>(dfd) && fd != keepElfFd) {
                    long flags = RawSyscall(kNrFcntl, fd, F_GETFD, 0);
                    if (flags >= 0 && (flags & FD_CLOEXEC)) {
                        RawSyscall(kNrClose, fd);
                    }
                }
            }
            pos += d->d_reclen;
        }
    }
    RawSyscall(kNrClose, dfd);
}

void ResetExecKernelState(const char* commSource) {
    struct KernelSigAction {
        uint64_t handler;
        uint64_t flags;
        uint64_t restorer;
        uint64_t mask;
    };
    KernelSigAction oldAct{};
    KernelSigAction dflAct{};
    dflAct.handler = 0; // SIG_DFL
    for (int sig = 1; sig <= 64; ++sig) {
        if (sig == 9 || sig == 19) continue; // SIGKILL, SIGSTOP
        if (RawSyscall(kNrRtSigaction, sig, 0, reinterpret_cast<long>(&oldAct), 8) == 0) {
            if (oldAct.handler != 0 && oldAct.handler != 1 /* SIG_IGN */) {
                RawSyscall(kNrRtSigaction, sig, reinterpret_cast<long>(&dflAct), 0, 8);
            }
        }
    }
    struct KernelStackT {
        uint64_t ss_sp;
        int32_t  ss_flags;
        int32_t  _pad;
        uint64_t ss_size;
    } ss{};
    ss.ss_flags = 2; // SS_DISABLE
    RawSyscall(kNrSigaltstack, reinterpret_cast<long>(&ss), 0);
    RawSyscall(kNrSetTidAddress, 0);
    RawSyscall(kNrSetRobustList, 0, 0);

    if (commSource && commSource[0]) {
        const char* base = commSource;
        for (const char* p = commSource; *p; ++p) {
            if (*p == '/' && p[1]) base = p + 1;
        }
        char comm[16];
        size_t i = 0;
        for (; i < 15 && base[i]; ++i) comm[i] = base[i];
        comm[i] = '\0';
        RawSyscall(kNrPrctl, 15 /* PR_SET_NAME */, reinterpret_cast<long>(comm), 0, 0, 0);
    }
}

bool ReadKernelMmArgRange(uint64_t* loOut, uint64_t* hiOut) {
    *loOut = 0;
    *hiOut = 0;
    long fd = RawSyscall(kNrOpenat, AT_FDCWD,
                         reinterpret_cast<long>("/proc/self/stat"),
                         O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return false;
    char buf[1024];
    long n = RawSyscall(kNrRead, fd, reinterpret_cast<long>(buf), sizeof(buf) - 1);
    RawSyscall(kNrClose, fd);
    if (n <= 0) return false;
    buf[n] = '\0';

    // Find last ')' ending "<pid> (<comm>)"
    const char* rp = nullptr;
    for (long i = n - 1; i >= 0; --i) {
        if (buf[i] == ')') { rp = buf + i; break; }
    }
    if (!rp) return false;

    const char* p = rp + 1;
    uint64_t minA = UINT64_MAX;
    uint64_t maxA = 0;
    int idx = 0; // 0 = field 3 (state), 25 = startstack (28), 45..48 = arg/env start/end (48..51)
    while (*p && *p != '\n' && *p != '\r') {
        while (*p == ' ') ++p;
        if (!*p || *p == '\n' || *p == '\r') break;
        const char* tok = p;
        while (*p && *p != ' ' && *p != '\n' && *p != '\r') ++p;
        if (idx == 25 || (idx >= 45 && idx <= 48)) {
            uint64_t v = 0;
            bool ok = true;
            for (const char* q = tok; q < p; ++q) {
                if (*q < '0' || *q > '9') { ok = false; break; }
                v = v * 10 + static_cast<uint64_t>(*q - '0');
            }
            if (ok && v >= kPageSize) {
                if (v < minA) minA = v;
                if (v > maxA) maxA = v;
            }
        }
        ++idx;
    }
    if (minA >= maxA || maxA - minA > 4u * 1024u * 1024u) {
        return false;
    }
    *loOut = AlignDown(minA, kPageSize);
    *hiOut = AlignUp(maxA + 1, kPageSize);
    return *hiOut > *loOut;
}

struct HostScalarAuxv {
    uint64_t type;
    uint64_t val;
};

size_t ReadHostScalarAuxv(HostScalarAuxv* out, size_t cap) {
    static constexpr uint64_t kScalarTypes[] = {
        AT_HWCAP,
        AT_CLKTCK,
        AT_FLAGS,
        26 /* AT_HWCAP2 */,
        33 /* AT_SYSINFO_EHDR */,
        19 /* AT_DCACHEBSIZE */,
        20 /* AT_ICACHEBSIZE */,
        21 /* AT_UCACHEBSIZE */,
        51 /* AT_MINSIGSTKSZ */,
    };

    size_t count = 0;
    // Prefer libc's in-memory getauxval() first: in release normal_hap builds
    // (PR_SET_DUMPABLE=0 / SELinux), open("/proc/self/auxv") fails with EACCES,
    // which previously left AT_CLKTCK unset (0) and crashed Android system_server
    // in ProcessCpuTracker.<init> (1000 / sysconf(_SC_CLK_TCK) -> divide by zero).
    for (uint64_t t : kScalarTypes) {
        if (count >= cap) break;
        errno = 0;
        unsigned long v = getauxval(static_cast<unsigned long>(t));
        if (v != 0 || (errno == 0 && t == AT_FLAGS)) {
            out[count++] = {t, static_cast<uint64_t>(v)};
        }
    }

    if (count == 0) {
        long fd = RawSyscall(kNrOpenat, AT_FDCWD,
                             reinterpret_cast<long>("/proc/self/auxv"),
                             O_RDONLY | O_CLOEXEC, 0);
        if (fd >= 0) {
            uint64_t raw[128];
            long n = RawSyscall(kNrRead, fd, reinterpret_cast<long>(raw), sizeof(raw));
            RawSyscall(kNrClose, fd);
            if (n > 0) {
                size_t pairs = static_cast<size_t>(n) / (2 * sizeof(uint64_t));
                for (size_t i = 0; i < pairs && count < cap; ++i) {
                    uint64_t t = raw[i * 2];
                    uint64_t v = raw[i * 2 + 1];
                    if (t == AT_NULL) break;
                    switch (t) {
                        case AT_HWCAP:
                        case AT_CLKTCK:
                        case AT_FLAGS:
                        case 26 /* AT_HWCAP2 */:
                        case 33 /* AT_SYSINFO_EHDR */:
                        case 19 /* AT_DCACHEBSIZE */:
                        case 20 /* AT_ICACHEBSIZE */:
                        case 21 /* AT_UCACHEBSIZE */:
                        case 51 /* AT_MINSIGSTKSZ */:
                            out[count++] = {t, v};
                            break;
                        default:
                            break;
                    }
                }
            }
        }
    }

    // Always guarantee a valid non-zero AT_CLKTCK (standard USER_HZ = 100).
    bool hasClktck = false;
    for (size_t i = 0; i < count; ++i) {
        if (out[i].type == AT_CLKTCK) {
            if (out[i].val == 0) out[i].val = 100;
            hasClktck = true;
            break;
        }
    }
    if (!hasClktck && count < cap) {
        out[count++] = {AT_CLKTCK, 100};
    }

    return count;
}

void* MmapAvoiding(size_t len, int prot, int extraFlags,
                   const uint64_t* hints, size_t hintCount,
                   const KeepRange* avoid, size_t avoidCount,
                   bool requireAbove4G) {
    for (size_t i = 0; i < hintCount; ++i) {
        long r = RawSyscall(kNrMmap, static_cast<long>(hints[i]),
                            static_cast<long>(len), prot,
                            MAP_PRIVATE | MAP_ANONYMOUS | extraFlags, -1, 0);
        if (r < 0 && r > -4096) continue;
        uint64_t lo = static_cast<uint64_t>(r);
        uint64_t hi = lo + len;
        bool bad = (requireAbove4G && lo < 0x100000000ULL);
        for (size_t a = 0; !bad && a < avoidCount; ++a) {
            if (RangesOverlap(lo, hi, avoid[a].lo, avoid[a].hi)) bad = true;
        }
        if (!bad) return reinterpret_cast<void*>(lo);
        RawSyscall(kNrMunmap, static_cast<long>(lo), static_cast<long>(len));
    }
    return MAP_FAILED;
}

// Locate the backing signed ELF file and file-page offset of an address inside
// this shared library via /proc/self/maps, then map it directly PROT_READ|PROT_EXEC
// at a safe address outside target ELF & new stack (zero anonymous mprotect(+X)!).
bool MapFileBackedTramp(uint64_t codeStart, size_t codeSize,
                        const uint64_t* hints, size_t hintCount,
                        const KeepRange* avoid, size_t avoidCount,
                        uint64_t* mapBaseOut, size_t* mapLenOut, uint64_t* entryOut) {
    long fd = RawSyscall(kNrOpenat, AT_FDCWD, reinterpret_cast<long>("/proc/self/maps"),
                         O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return false;
    char buf[4096];
    char line[512];
    size_t lineLen = 0;
    uint64_t vmaStart = 0, vmaFileOff = 0;
    char backingPath[256];
    backingPath[0] = '\0';
    bool found = false;

    auto processLine = [&]() {
        if (found || lineLen == 0) return;
        line[lineLen] = '\0';
        const char* p = line;
        uint64_t lo = 0, hi = 0, foff = 0;
        if (!ParseHex(&p, &lo) || *p != '-') return;
        ++p;
        if (!ParseHex(&p, &hi) || *p != ' ') return;
        if (codeStart < lo || codeStart + codeSize > hi) return;
        ++p;
        while (*p && *p != ' ') ++p; // perms
        while (*p == ' ') ++p;
        if (!ParseHex(&p, &foff)) return;
        while (*p == ' ') ++p;
        while (*p && *p != ' ') ++p; // dev
        while (*p == ' ') ++p;
        while (*p && *p != ' ') ++p; // inode
        while (*p == ' ') ++p;
        if (*p != '/') return;
        size_t pi = 0;
        while (*p && *p != '\n' && *p != '\r' && pi + 1 < sizeof(backingPath)) {
            backingPath[pi++] = *p++;
        }
        backingPath[pi] = '\0';
        vmaStart = lo;
        vmaFileOff = foff;
        found = (pi > 0);
    };

    while (!found) {
        long nr = RawSyscall(kNrRead, fd, reinterpret_cast<long>(buf), sizeof(buf));
        if (nr <= 0) break;
        for (long i = 0; i < nr; ++i) {
            if (buf[i] == '\n') {
                processLine();
                lineLen = 0;
                if (found) break;
            } else if (lineLen + 1 < sizeof(line)) {
                line[lineLen++] = buf[i];
            }
        }
    }
    if (!found && lineLen > 0) processLine();
    RawSyscall(kNrClose, fd);
    if (!found) return false;

    uint64_t fileAddr = vmaFileOff + (codeStart - vmaStart);
    uint64_t filePgOff = AlignDown(fileAddr, kPageSize);
    uint64_t inPageOff = fileAddr - filePgOff;
    size_t mapLen = static_cast<size_t>(AlignUp(inPageOff + codeSize, kPageSize));

    long tfd = RawSyscall(kNrOpenat, AT_FDCWD, reinterpret_cast<long>(backingPath),
                          O_RDONLY | O_CLOEXEC, 0);
    if (tfd < 0) return false;

    void* mapped = MAP_FAILED;
    for (size_t hi = 0; hi < hintCount; ++hi) {
        long r = RawSyscall(kNrMmap, static_cast<long>(hints[hi]), static_cast<long>(mapLen),
                            PROT_READ | PROT_EXEC, MAP_PRIVATE, tfd, static_cast<long>(filePgOff));
        if (r < 0 && r > -4096) continue;
        uint64_t base = static_cast<uint64_t>(r);
        bool bad = false;
        for (size_t a = 0; a < avoidCount; ++a) {
            if (RangesOverlap(base, base + mapLen, avoid[a].lo, avoid[a].hi)) {
                bad = true;
                break;
            }
        }
        if (!bad) {
            mapped = reinterpret_cast<void*>(base);
            break;
        }
        RawSyscall(kNrMunmap, static_cast<long>(base), static_cast<long>(mapLen));
    }
    RawSyscall(kNrClose, tfd);
    if (mapped == MAP_FAILED) return false;

    *mapBaseOut = reinterpret_cast<uint64_t>(mapped);
    *mapLenOut = mapLen;
    *entryOut = reinterpret_cast<uint64_t>(mapped) + inPageOff;
    return true;
}

} // namespace

extern "C" int UserspaceExecStaticElf(const char* elfPath,
                                      char* const argv[],
                                      char* const envp[]) {
    if (!elfPath || !elfPath[0]) {
        errno = EINVAL;
        return -1;
    }

    long elfFdLong = RawSyscall(kNrOpenat, AT_FDCWD,
                                reinterpret_cast<long>(elfPath),
                                O_RDONLY, 0);
    if (elfFdLong < 0) {
        errno = static_cast<int>(-elfFdLong);
        return -1;
    }
    int elfFd = static_cast<int>(elfFdLong);
    // Move elfFd to >= 3 if somehow 0..2
    if (elfFd < 3) {
        long hi = RawSyscall(kNrFcntl, elfFd, F_DUPFD, 3);
        RawSyscall(kNrClose, elfFd);
        if (hi < 0) {
            errno = static_cast<int>(-hi);
            return -1;
        }
        elfFd = static_cast<int>(hi);
    }

    Elf64_Ehdr ehdr{};
    if (PreadAll(elfFd, &ehdr, sizeof(ehdr), 0) != static_cast<long>(sizeof(ehdr))) {
        RawSyscall(kNrClose, elfFd);
        errno = ENOEXEC;
        return -1;
    }
    if (ehdr.e_ident[EI_MAG0] != ELFMAG0 || ehdr.e_ident[EI_MAG1] != ELFMAG1 ||
        ehdr.e_ident[EI_MAG2] != ELFMAG2 || ehdr.e_ident[EI_MAG3] != ELFMAG3 ||
        ehdr.e_ident[EI_CLASS] != ELFCLASS64 || ehdr.e_machine != EM_AARCH64 ||
        ehdr.e_type != ET_EXEC || ehdr.e_phentsize != sizeof(Elf64_Phdr) ||
        ehdr.e_phnum == 0 || ehdr.e_phnum > kMaxPhdrs) {
        RawSyscall(kNrClose, elfFd);
        errno = ENOEXEC;
        return -1;
    }

    Elf64_Phdr phdrs[kMaxPhdrs];
    size_t phBytes = static_cast<size_t>(ehdr.e_phnum) * sizeof(Elf64_Phdr);
    if (PreadAll(elfFd, phdrs, phBytes, ehdr.e_phoff) != static_cast<long>(phBytes)) {
        RawSyscall(kNrClose, elfFd);
        errno = ENOEXEC;
        return -1;
    }

    TrampSeg segs[kMaxLoadSegs];
    uint64_t segPgLo[kMaxLoadSegs];
    uint64_t segPgHi[kMaxLoadSegs];
    uint64_t segProt[kMaxLoadSegs];
    size_t segCount = 0;

    uint64_t minPg = UINT64_MAX;
    uint64_t maxPg = 0;
    uint64_t phdrVaddr = 0;
    uint64_t randVaddr = 0;

    for (uint16_t i = 0; i < ehdr.e_phnum; ++i) {
        const Elf64_Phdr& ph = phdrs[i];
        if (ph.p_type == PT_INTERP || ph.p_type == PT_DYNAMIC) {
            RawSyscall(kNrClose, elfFd);
            errno = ENOEXEC;
            return -1;
        }
        if (ph.p_type == PT_PHDR) {
            phdrVaddr = ph.p_vaddr;
        } else if (ph.p_type == kPtOhosRandomData && ph.p_memsz >= 8) {
            randVaddr = ph.p_vaddr;
        } else if (ph.p_type == PT_LOAD) {
            if (segCount >= kMaxLoadSegs || ph.p_filesz > ph.p_memsz) {
                RawSyscall(kNrClose, elfFd);
                errno = ENOEXEC;
                return -1;
            }
            uint64_t plo = AlignDown(ph.p_vaddr, kPageSize);
            uint64_t phi = AlignUp(ph.p_vaddr + ph.p_memsz, kPageSize);
            if (phi <= plo) continue;
            if (plo < minPg) minPg = plo;
            if (phi > maxPg) maxPg = phi;
            if (phdrVaddr == 0 && ph.p_offset <= ehdr.e_phoff &&
                ehdr.e_phoff < ph.p_offset + ph.p_filesz) {
                phdrVaddr = ph.p_vaddr + (ehdr.e_phoff - ph.p_offset);
            }
            uint64_t prot = 0;
            if (ph.p_flags & PF_R) prot |= PROT_READ;
            if (ph.p_flags & PF_W) prot |= PROT_WRITE;
            if (ph.p_flags & PF_X) prot |= PROT_EXEC;

            segs[segCount] = {ph.p_offset, ph.p_vaddr, ph.p_filesz, ph.p_memsz, prot, 0};
            segPgLo[segCount] = plo;
            segPgHi[segCount] = phi;
            segProt[segCount] = prot;
            ++segCount;
        }
    }
    if (segCount == 0 || minPg >= maxPg) {
        RawSyscall(kNrClose, elfFd);
        errno = ENOEXEC;
        return -1;
    }

    // Only probe direct file-backed mmap(PROT_READ|PROT_EXEC) for bundle-signed ELFs
    // under /data/storage/el1/bundle/. On HarmonyOS, mmap(PROT_READ|PROT_EXEC) on an
    // unsigned file in el2 may return a valid VA and only fail with CODE_SIGN SIGKILL
    // on first instruction fetch, so unsigned el2 binaries must use the anonymous copy path.
    bool elfDirectExecOk = false;
    static constexpr const char kBundlePrefix[] = "/data/storage/el1/bundle/";
    bool isBundleSignedPath = true;
    for (size_t k = 0; kBundlePrefix[k]; ++k) {
        if (elfPath[k] != kBundlePrefix[k]) {
            isBundleSignedPath = false;
            break;
        }
    }
    if (isBundleSignedPath) {
        for (size_t i = 0; i < segCount; ++i) {
            if ((segProt[i] & PROT_EXEC) && !(segProt[i] & PROT_WRITE) &&
                segs[i].filesz == segs[i].memsz &&
                (segs[i].file_off & (kPageSize - 1)) == (segs[i].vaddr & (kPageSize - 1))) {
                uint64_t offPg = AlignDown(segs[i].file_off, kPageSize);
                long pr = RawSyscall(kNrMmap, 0, static_cast<long>(kPageSize),
                                     PROT_READ | PROT_EXEC, MAP_PRIVATE, elfFd,
                                     static_cast<long>(offPg));
                if (!(pr < 0 && pr > -4096)) {
                    RawSyscall(kNrMunmap, pr, static_cast<long>(kPageSize));
                    elfDirectExecOk = true;
                }
                break;
            }
        }
    }
    if (elfDirectExecOk) {
        for (size_t i = 0; i < segCount; ++i) {
            if (!(segProt[i] & PROT_WRITE) && segs[i].filesz == segs[i].memsz &&
                (segs[i].file_off & (kPageSize - 1)) == (segs[i].vaddr & (kPageSize - 1))) {
                bool overlaps = false;
                for (size_t j = 0; j < segCount; ++j) {
                    if (i != j && RangesOverlap(segPgLo[i], segPgHi[i], segPgLo[j], segPgHi[j])) {
                        overlaps = true;
                        break;
                    }
                }
                if (!overlaps) segs[i].direct_ok = 1;
            }
        }
    }

    // Build disjoint sorted page-protection ranges (handles overlapping/gapped PT_LOADs cleanly)
    uint64_t bounds[kMaxLoadSegs * 2];
    size_t bCount = 0;
    for (size_t i = 0; i < segCount; ++i) {
        bounds[bCount++] = segPgLo[i];
        bounds[bCount++] = segPgHi[i];
    }
    // Insertion sort + deduplicate
    for (size_t i = 1; i < bCount; ++i) {
        uint64_t key = bounds[i];
        size_t j = i;
        while (j > 0 && bounds[j - 1] > key) {
            bounds[j] = bounds[j - 1];
            --j;
        }
        bounds[j] = key;
    }
    size_t uCount = 0;
    for (size_t i = 0; i < bCount; ++i) {
        if (uCount == 0 || bounds[i] != bounds[uCount - 1]) {
            bounds[uCount++] = bounds[i];
        }
    }

    TrampProt prots[kMaxProts];
    size_t protCount = 0;
    for (size_t i = 0; i + 1 < uCount; ++i) {
        uint64_t lo = bounds[i];
        uint64_t hi = bounds[i + 1];
        uint64_t p = 0;
        bool coveredDirect = false;
        for (size_t s = 0; s < segCount; ++s) {
            if (segPgLo[s] <= lo && hi <= segPgHi[s]) {
                p |= segProt[s];
                if (segs[s].direct_ok) coveredDirect = true;
            }
        }
        if (coveredDirect) continue;
        if (protCount > 0 &&
            prots[protCount - 1].addr + prots[protCount - 1].len == lo &&
            prots[protCount - 1].prot == p) {
            prots[protCount - 1].len += (hi - lo);
        } else if (protCount < kMaxProts) {
            prots[protCount++] = {lo, hi - lo, p};
        }
    }

    // Allocate new 8 MiB stack avoiding target ELF and svbox 0x3e..0x3f window
    const KeepRange stackAvoid[2] = {
        {minPg, maxPg},
        {0x3e00000000ULL, 0x4000000000ULL},
    };
    const uint64_t stackHints[5] = {
        0x7d80000000ULL, 0x7c80000000ULL, 0x5800000000ULL, 0x4800000000ULL, 0
    };
    void* stackMem = MmapAvoiding(kNewStackSize, PROT_READ | PROT_WRITE, MAP_STACK,
                                  stackHints, 5, stackAvoid, 2, true);
    if (stackMem == MAP_FAILED) {
        RawSyscall(kNrClose, elfFd);
        errno = ENOMEM;
        return -1;
    }
    uint64_t stackBase = reinterpret_cast<uint64_t>(stackMem);
    uint64_t stackTop = stackBase + kNewStackSize;

    // Map trampoline avoiding target ELF and new stack.
    // Prefer direct file-backed PROT_READ|PROT_EXEC remap of signed libentry.so
    // (zero anonymous mprotect(+X), zero PR_HM_JIT); fall back to anonymous copy.
    const KeepRange trampAvoid[2] = {
        {minPg, maxPg},
        {stackBase, stackTop},
    };
    const uint64_t trampHints[4] = {
        0x3ef0000000ULL, 0x3ee0000000ULL, 0x5f00000000ULL, 0
    };
    size_t trampSize = static_cast<size_t>(userspace_exec_tramp_end - userspace_exec_tramp_start);
    if (trampSize == 0 || trampSize > kPageSize) {
        RawSyscall(kNrMunmap, static_cast<long>(stackBase), static_cast<long>(kNewStackSize));
        RawSyscall(kNrClose, elfFd);
        errno = ENOEXEC;
        return -1;
    }
    uint64_t trampBase = 0;
    size_t trampMapLen = kPageSize;
    uint64_t trampEntry = 0;
    bool trampFileMapped = MapFileBackedTramp(
        reinterpret_cast<uint64_t>(userspace_exec_tramp_start), trampSize,
        trampHints, 4, trampAvoid, 2, &trampBase, &trampMapLen, &trampEntry);
    if (!trampFileMapped) {
        void* trampMem = MmapAvoiding(kPageSize, PROT_READ | PROT_WRITE, 0,
                                      trampHints, 4, trampAvoid, 2, true);
        if (trampMem == MAP_FAILED) {
            RawSyscall(kNrMunmap, static_cast<long>(stackBase), static_cast<long>(kNewStackSize));
            RawSyscall(kNrClose, elfFd);
            errno = ENOMEM;
            return -1;
        }
        trampBase = reinterpret_cast<uint64_t>(trampMem);
        trampMapLen = kPageSize;
        trampEntry = trampBase;
        MemCpy(trampMem, userspace_exec_tramp_start, trampSize);
        long mpRc = RawSyscall(kNrMprotect, static_cast<long>(trampBase),
                               static_cast<long>(kPageSize), PROT_READ | PROT_EXEC);
        if (mpRc != 0) {
            for (int attempt = 0; attempt < 32; ++attempt) {
                RawSyscall(kNrPrctl, kPrHmJit, 0, 0, 0, 0);
                mpRc = RawSyscall(kNrMprotect, static_cast<long>(trampBase),
                                  static_cast<long>(kPageSize), PROT_READ | PROT_EXEC);
                RawSyscall(kNrPrctl, kPrHmJit, 0, 1, 0, 0);
                if (mpRc == 0) break;
                RawSyscall(kNrSchedYield);
            }
        }
        if (mpRc != 0) {
            RawSyscall(kNrMunmap, static_cast<long>(trampBase), static_cast<long>(kPageSize));
            RawSyscall(kNrMunmap, static_cast<long>(stackBase), static_cast<long>(kNewStackSize));
            RawSyscall(kNrClose, elfFd);
            errno = (mpRc < 0 && mpRc > -4096) ? static_cast<int>(-mpRc) : EACCES;
            return -1;
        }
        FlushICache(trampMem, trampSize);
    }

    // Random bytes for AT_RANDOM and optional PT_OHOS_RANDOMDATA
    uint8_t randBytes[24];
    for (size_t i = 0; i < sizeof(randBytes); ++i) {
        randBytes[i] = static_cast<uint8_t>(0x5au ^ (i * 37u));
    }
    RawSyscall(kNrGetrandom, reinterpret_cast<long>(randBytes), sizeof(randBytes), 0);

    // Build initial Linux stack at top of new_stack
    size_t argc = 0;
    if (argv) {
        while (argv[argc]) ++argc;
    }
    size_t envc = 0;
    if (envp) {
        while (envp[envc]) ++envc;
    }

    // Reserve scratch area in bottom 512 KiB of new_stack:
    //   [stackBase + 4096 .. stackBase + 8192): TrampPlan + TrampSeg[] + TrampProt[]
    //   [stackBase + 8192 .. stackBase + 270336): TrampUnmap[16384]
    //   work_sp = stackBase + 327680
    uint64_t planLimit = stackBase + 512u * 1024u;
    uint64_t cursor = stackTop - 16;

    // 16 random bytes
    cursor -= 16;
    uint64_t atRandomAddr = cursor;
    MemCpy(reinterpret_cast<void*>(atRandomAddr), randBytes, 16);

    // AT_EXECFN string
    size_t execfnLen = StrLen(elfPath) + 1;
    if (cursor < planLimit + execfnLen + 65536) {
        RawSyscall(kNrMunmap, static_cast<long>(trampBase), static_cast<long>(trampMapLen));
        RawSyscall(kNrMunmap, static_cast<long>(stackBase), static_cast<long>(kNewStackSize));
        RawSyscall(kNrClose, elfFd);
        errno = E2BIG;
        return -1;
    }
    cursor -= execfnLen;
    uint64_t atExecfnAddr = cursor;
    MemCpy(reinterpret_cast<void*>(atExecfnAddr), elfPath, execfnLen);

    // Copy envp strings
    // Store pointer table temporarily below strings; first calculate total string bytes
    size_t totalStrBytes = 0;
    for (size_t i = 0; i < argc; ++i) totalStrBytes += StrLen(argv[i]) + 1;
    for (size_t i = 0; i < envc; ++i) totalStrBytes += StrLen(envp[i]) + 1;

    HostScalarAuxv hostAuxv[16];
    size_t hostAuxvCount = ReadHostScalarAuxv(hostAuxv, 16);

    // Fixed auxv entries: PHDR, PHENT, PHNUM, PAGESZ, BASE, ENTRY, UID, EUID, GID, EGID, SECURE, RANDOM, EXECFN, NULL = 14
    size_t auxvPairs = 14 + hostAuxvCount;
    size_t vecWords = 1 + argc + 1 + envc + 1 + auxvPairs * 2;
    size_t vecBytes = vecWords * sizeof(uint64_t);

    if (cursor < planLimit + totalStrBytes + vecBytes + 4096) {
        RawSyscall(kNrMunmap, static_cast<long>(trampBase), static_cast<long>(trampMapLen));
        RawSyscall(kNrMunmap, static_cast<long>(stackBase), static_cast<long>(kNewStackSize));
        RawSyscall(kNrClose, elfFd);
        errno = E2BIG;
        return -1;
    }

    uint64_t strStart = cursor - totalStrBytes;
    uint64_t initSp = AlignDown(strStart - vecBytes, 16);
    auto* sp = reinterpret_cast<uint64_t*>(initSp);
    size_t w = 0;
    uint64_t strCur = strStart;

    sp[w++] = static_cast<uint64_t>(argc);
    for (size_t i = 0; i < argc; ++i) {
        size_t l = StrLen(argv[i]) + 1;
        MemCpy(reinterpret_cast<void*>(strCur), argv[i], l);
        sp[w++] = strCur;
        strCur += l;
    }
    sp[w++] = 0; // argv NULL terminator

    for (size_t i = 0; i < envc; ++i) {
        size_t l = StrLen(envp[i]) + 1;
        MemCpy(reinterpret_cast<void*>(strCur), envp[i], l);
        sp[w++] = strCur;
        strCur += l;
    }
    sp[w++] = 0; // envp NULL terminator

    auto pushAux = [&](uint64_t t, uint64_t v) {
        sp[w++] = t;
        sp[w++] = v;
    };
    pushAux(AT_PHDR, phdrVaddr);
    pushAux(AT_PHENT, ehdr.e_phentsize);
    pushAux(AT_PHNUM, ehdr.e_phnum);
    pushAux(AT_PAGESZ, kPageSize);
    pushAux(AT_BASE, 0);
    pushAux(AT_ENTRY, ehdr.e_entry);
    pushAux(AT_UID, static_cast<uint64_t>(RawSyscall(kNrGetuid)));
    pushAux(AT_EUID, static_cast<uint64_t>(RawSyscall(kNrGeteuid)));
    pushAux(AT_GID, static_cast<uint64_t>(RawSyscall(kNrGetgid)));
    pushAux(AT_EGID, static_cast<uint64_t>(RawSyscall(kNrGetegid)));
    pushAux(AT_SECURE, 0);
    pushAux(AT_RANDOM, atRandomAddr);
    pushAux(AT_EXECFN, atExecfnAddr);
    for (size_t i = 0; i < hostAuxvCount; ++i) {
        pushAux(hostAuxv[i].type, hostAuxv[i].val);
    }
    pushAux(AT_NULL, 0);

    // Populate TrampPlan inside [stackBase + 4096 .. stackBase + 270336)
    auto* plan = reinterpret_cast<TrampPlan*>(stackBase + 4096);
    auto* planSegs = reinterpret_cast<TrampSeg*>(stackBase + 4096 + 256);
    auto* planProts = reinterpret_cast<TrampProt*>(stackBase + 4096 + 256 + sizeof(TrampSeg) * kMaxLoadSegs);
    auto* planUnmaps = reinterpret_cast<TrampUnmap*>(stackBase + 8192);

    MemSet(plan, 0, sizeof(TrampPlan));
    for (size_t i = 0; i < segCount; ++i) planSegs[i] = segs[i];
    for (size_t i = 0; i < protCount; ++i) planProts[i] = prots[i];

    uint64_t vdsoAddr = 0;
    for (size_t i = 0; i < hostAuxvCount; ++i) {
        if (hostAuxv[i].type == 33 /* AT_SYSINFO_EHDR */) {
            vdsoAddr = hostAuxv[i].val;
        }
    }

    uint64_t mmArgLo = 0, mmArgHi = 0;
    bool hasMmArg = ReadKernelMmArgRange(&mmArgLo, &mmArgHi);

    KeepRange keeps[4] = {
        {stackBase, stackTop},
        {trampBase, trampBase + trampMapLen},
        {0, 0},
        {0, 0},
    };
    size_t keepCount = 2;
    if (vdsoAddr >= 0x4000ULL) {
        keeps[keepCount++] = {vdsoAddr - 0x3000ULL, vdsoAddr + 0x4000ULL};
    }
    if (hasMmArg && !RangesOverlap(mmArgLo, mmArgHi, minPg, maxPg)) {
        keeps[keepCount++] = {mmArgLo, mmArgHi};
    }
    {
        char overlapLine[256];
        overlapLine[0] = '\0';
        if (FindProtectedOverlap(minPg, maxPg, vdsoAddr, overlapLine, sizeof(overlapLine))) {
            static constexpr const char kPfx[] = "uexec: fixed ELF VA overlaps protected VMA: ";
            RawSyscall(kNrWrite, 2, reinterpret_cast<long>(kPfx), sizeof(kPfx) - 1);
            RawSyscall(kNrWrite, 2, reinterpret_cast<long>(overlapLine),
                       static_cast<long>(StrLen(overlapLine)));
            RawSyscall(kNrWrite, 2, reinterpret_cast<long>("\n"), 1);
            RawSyscall(kNrMunmap, static_cast<long>(trampBase), static_cast<long>(trampMapLen));
            RawSyscall(kNrMunmap, static_cast<long>(stackBase), static_cast<long>(kNewStackSize));
            RawSyscall(kNrClose, elfFd);
            errno = EADDRINUSE;
            return -1;
        }
    }
    size_t unmapCount = CollectUnmaps(planUnmaps, kMaxUnmaps, keeps, keepCount, vdsoAddr);

    uint64_t randVal = 0;
    MemCpy(&randVal, randBytes + 16, 8);

    plan->work_sp = stackBase + 327680;
    plan->init_sp = initSp;
    plan->entry_pc = ehdr.e_entry;
    plan->elf_fd = static_cast<uint64_t>(elfFd);
    plan->map_base = minPg;
    plan->map_len = maxPg - minPg;
    plan->unmap_ptr = reinterpret_cast<uint64_t>(planUnmaps);
    plan->unmap_count = unmapCount;
    plan->seg_ptr = reinterpret_cast<uint64_t>(planSegs);
    plan->seg_count = segCount;
    plan->prot_ptr = reinterpret_cast<uint64_t>(planProts);
    plan->prot_count = protCount;
    plan->rand_vaddr = randVaddr;
    plan->rand_val = randVal;

    // Point of no return: mimic kernel execve() process cleanup
    CloseCloexecFds(elfFd);
    ResetExecKernelState((argc > 0 && argv[0] && argv[0][0]) ? argv[0] : elfPath);

    using TrampFn = void (*)(TrampPlan*);
    auto tramp = reinterpret_cast<TrampFn>(trampEntry);
    tramp(plan);

    // Unreachable
    __builtin_unreachable();
}

namespace {
constexpr uint64_t kSvboxVaWinBase[2] = { 0x3f00000000ULL, 0x3f80000000ULL };
constexpr size_t   kSvboxVaWinLen[2]  = { 16u * 1024u * 1024u, 32u * 1024u * 1024u };
constexpr int      kMapFixedNoreplace = 0x100000;
volatile int       g_svboxVaWinReserved[2] = { 0, 0 };
volatile long      g_svboxVaWinLastMr[2] = { 0, 0 };

void AppendStr(char* out, size_t cap, size_t* pos, const char* s) {
    if (!out || !s || cap == 0) return;
    while (*s && *pos + 1 < cap) {
        out[(*pos)++] = *s++;
    }
    out[*pos] = '\0';
}

void AppendHex64(char* out, size_t cap, size_t* pos, uint64_t v) {
    static constexpr char kHex[] = "0123456789abcdef";
    char tmp[20];
    int n = 0;
    do {
        tmp[n++] = kHex[v & 0xf];
        v >>= 4;
    } while (v && n < 16);
    AppendStr(out, cap, pos, "0x");
    while (n > 0 && *pos + 1 < cap) {
        out[(*pos)++] = tmp[--n];
    }
    if (*pos < cap) out[*pos] = '\0';
}

bool StrContains(const char* hay, const char* needle) {
    if (!hay || !needle || !needle[0]) return false;
    for (const char* p = hay; *p; ++p) {
        const char* a = p;
        const char* b = needle;
        while (*a && *b && *a == *b) { ++a; ++b; }
        if (!*b) return true;
    }
    return false;
}
} // namespace

extern "C" int ReserveSvboxExecVaWindows(char* conflictOut, size_t conflictCap) {
    if (conflictOut && conflictCap > 0) conflictOut[0] = '\0';

    HostScalarAuxv hostAuxv[16];
    size_t hostAuxvCount = ReadHostScalarAuxv(hostAuxv, 16);
    uint64_t vdsoAddr = 0;
    for (size_t i = 0; i < hostAuxvCount; ++i) {
        if (hostAuxv[i].type == 33 /* AT_SYSINFO_EHDR */) {
            vdsoAddr = hostAuxv[i].val;
            break;
        }
    }

    int rc = 0;
    for (int w = 0; w < 2; ++w) {
        if (__atomic_load_n(&g_svboxVaWinReserved[w], __ATOMIC_ACQUIRE)) continue;
        uint64_t base = kSvboxVaWinBase[w];
        size_t len = kSvboxVaWinLen[w];
        long mr = RawSyscall(kNrMmap, static_cast<long>(base), static_cast<long>(len),
                             PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | kMapFixedNoreplace,
                             -1, 0);
        g_svboxVaWinLastMr[w] = mr;
        if (static_cast<uint64_t>(mr) == base) {
            __atomic_store_n(&g_svboxVaWinReserved[w], 1, __ATOMIC_RELEASE);
            continue;
        }
        // Clean up if kernel ignored MAP_FIXED_NOREPLACE and returned a different VA
        if (!(mr < 0 && mr > -4096)) {
            RawSyscall(kNrMunmap, mr, static_cast<long>(len));
        }
        // Window 0 (0x3f_0000_0000, libsvbox_loader.so fixed ET_EXEC base) MUST be
        // reserved cleanly; any pre-existing overlap (including anonymous/GPU VMAs)
        // triggers an immediate fresh NativeChildProcess respawn.
        if (w == 0) {
            if (!FindAnyOverlap(base, base + len, conflictOut, conflictCap) &&
                conflictOut && conflictCap > 0 && !conflictOut[0]) {
                size_t p = 0;
                AppendStr(conflictOut, conflictCap, &p, "w0_mmap_fail=");
                AppendHex64(conflictOut, conflictCap, &p, static_cast<uint64_t>(mr));
            }
            rc = -1;
        } else if (FindProtectedOverlap(base, base + len, vdsoAddr, conflictOut, conflictCap) ||
                   !FindAnyOverlap(base, base + len, nullptr, 0)) {
            if (conflictOut && conflictCap > 0 && !conflictOut[0]) {
                size_t p = 0;
                AppendStr(conflictOut, conflictCap, &p, "w1_mmap_fail=");
                AppendHex64(conflictOut, conflictCap, &p, static_cast<uint64_t>(mr));
            }
            rc = -1;
        }
    }
    return rc;
}

extern "C" void FormatSvboxVaMapsDiag(char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    size_t pos = 0;
    AppendStr(out, cap, &pos, "w0=");
    AppendStr(out, cap, &pos, __atomic_load_n(&g_svboxVaWinReserved[0], __ATOMIC_ACQUIRE) ? "1" : "0");
    AppendStr(out, cap, &pos, "(");
    AppendHex64(out, cap, &pos, static_cast<uint64_t>(g_svboxVaWinLastMr[0]));
    AppendStr(out, cap, &pos, ") w1=");
    AppendStr(out, cap, &pos, __atomic_load_n(&g_svboxVaWinReserved[1], __ATOMIC_ACQUIRE) ? "1" : "0");
    AppendStr(out, cap, &pos, "(");
    AppendHex64(out, cap, &pos, static_cast<uint64_t>(g_svboxVaWinLastMr[1]));
    AppendStr(out, cap, &pos, ") maps=[");

    long fd = RawSyscall(kNrOpenat, AT_FDCWD,
                         reinterpret_cast<long>("/proc/self/maps"),
                         O_RDONLY | O_CLOEXEC, 0);
    if (fd >= 0) {
        char buf[4096];
        char line[512];
        size_t lineLen = 0;
        int hits = 0;
        auto inspect = [&]() {
            if (lineLen == 0) return;
            line[lineLen] = '\0';
            const char* p = line;
            uint64_t lo = 0, hi = 0;
            if (!ParseHex(&p, &lo) || *p != '-') return;
            ++p;
            if (!ParseHex(&p, &hi) || hi <= lo) return;
            bool in3f = RangesOverlap(lo, hi, 0x3f00000000ULL, 0x3f02000000ULL) ||
                        RangesOverlap(lo, hi, 0x3f80000000ULL, 0x3f82000000ULL);
            bool bigOrDevGpu = ((hi - lo) >= 0x40000000ULL) || StrContains(line, "/dev/hvgr");
            if ((in3f || bigOrDevGpu) && hits < 10 && pos + 8 < cap) {
                if (hits > 0) AppendStr(out, cap, &pos, " | ");
                AppendStr(out, cap, &pos, line);
                ++hits;
            }
        };
        for (;;) {
            long n = RawSyscall(kNrRead, fd, reinterpret_cast<long>(buf), sizeof(buf));
            if (n == -EINTR) continue;
            if (n <= 0) break;
            for (long i = 0; i < n; ++i) {
                if (buf[i] == '\n') {
                    inspect();
                    lineLen = 0;
                } else if (lineLen + 1 < sizeof(line)) {
                    line[lineLen++] = buf[i];
                }
            }
        }
        if (lineLen > 0) inspect();
        RawSyscall(kNrClose, fd);
    }
    AppendStr(out, cap, &pos, "]");
}

__attribute__((constructor(101)))
static void SvboxEarlyReserveVaCtor() {
    (void)ReserveSvboxExecVaWindows(nullptr, 0);
}
