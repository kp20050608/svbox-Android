/* SPDX-License-Identifier: MIT */
/* Freestanding zero-libc ARM64 PIE microbenchmark binary executed inside the Android 14 container.
 * Uses the exact same `bench_core.h` kernel as the HarmonyOS host (`libentry.so`) for 100%
 * apples-to-apples CPU (ARMv8 SHA2 + ALU), Memory (NEON 2048 MiB DRAM copy), and Storage I/O ratios.
 * Installed as `libs/arm64-v8a/libsvbox_bench_guest.so` so it is officially code-signed on both
 * PC/Tablet (Tier 1) and 0-ACL Phone (Tier 1S Signed-HSP). */
#include "bench_core.h"

#include <stddef.h>
#include <stdint.h>

#if defined(__aarch64__)

namespace {

constexpr long kSysMkdirat      = 34;
constexpr long kSysUnlinkat     = 35;
constexpr long kSysOpenat       = 56;
constexpr long kSysClose        = 57;
constexpr long kSysRead         = 63;
constexpr long kSysWrite        = 64;
constexpr long kSysFsync        = 82;
constexpr long kSysExitGroup    = 94;
constexpr long kSysClockGettime = 113;
constexpr long kSysMunmap       = 215;
constexpr long kSysMmap         = 222;

constexpr long kAtFdcwd      = -100;
constexpr long kAtRemovedir  = 0x200;
constexpr long kClockMono    = 1;

static inline long Syscall1(long nr, long a0) {
    register long x8 asm("x8") = nr;
    register long x0 asm("x0") = a0;
    asm volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return x0;
}

static inline long Syscall2(long nr, long a0, long a1) {
    register long x8 asm("x8") = nr;
    register long x0 asm("x0") = a0;
    register long x1 asm("x1") = a1;
    asm volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1) : "memory");
    return x0;
}

static inline long Syscall3(long nr, long a0, long a1, long a2) {
    register long x8 asm("x8") = nr;
    register long x0 asm("x0") = a0;
    register long x1 asm("x1") = a1;
    register long x2 asm("x2") = a2;
    asm volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}

static inline long Syscall4(long nr, long a0, long a1, long a2, long a3) {
    register long x8 asm("x8") = nr;
    register long x0 asm("x0") = a0;
    register long x1 asm("x1") = a1;
    register long x2 asm("x2") = a2;
    register long x3 asm("x3") = a3;
    asm volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
}

static inline long Syscall6(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
    register long x8 asm("x8") = nr;
    register long x0 asm("x0") = a0;
    register long x1 asm("x1") = a1;
    register long x2 asm("x2") = a2;
    register long x3 asm("x3") = a3;
    register long x4 asm("x4") = a4;
    register long x5 asm("x5") = a5;
    asm volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
}

struct Timespec {
    long tv_sec;
    long tv_nsec;
};

double GuestNowMs() {
    Timespec ts{0, 0};
    Syscall2(kSysClockGettime, kClockMono, reinterpret_cast<long>(&ts));
    return static_cast<double>(ts.tv_sec) * 1000.0 + static_cast<double>(ts.tv_nsec) / 1000000.0;
}

int GuestOpen(const char* path, int flags, int mode) {
    return static_cast<int>(Syscall4(kSysOpenat, kAtFdcwd, reinterpret_cast<long>(path), flags, mode));
}

long GuestRead(int fd, void* buf, size_t len) {
    return Syscall3(kSysRead, fd, reinterpret_cast<long>(buf), static_cast<long>(len));
}

long GuestWrite(int fd, const void* buf, size_t len) {
    return Syscall3(kSysWrite, fd, reinterpret_cast<long>(buf), static_cast<long>(len));
}

int GuestFsync(int fd) {
    return static_cast<int>(Syscall1(kSysFsync, fd));
}

int GuestClose(int fd) {
    return static_cast<int>(Syscall1(kSysClose, fd));
}

int GuestUnlink(const char* path) {
    return static_cast<int>(Syscall3(kSysUnlinkat, kAtFdcwd, reinterpret_cast<long>(path), 0));
}

int GuestMkdir(const char* path, int mode) {
    return static_cast<int>(Syscall3(kSysMkdirat, kAtFdcwd, reinterpret_cast<long>(path), mode));
}

int GuestRmdir(const char* path) {
    return static_cast<int>(Syscall3(kSysUnlinkat, kAtFdcwd, reinterpret_cast<long>(path), kAtRemovedir));
}

void* GuestAlloc(size_t len) {
    // PROT_READ|PROT_WRITE (3), MAP_PRIVATE|MAP_ANONYMOUS (0x22)
    long r = Syscall6(kSysMmap, 0, static_cast<long>(len), 3, 0x22, -1, 0);
    if (r < 0 && r >= -4095) return nullptr;
    return reinterpret_cast<void*>(r);
}

void GuestFree(void* p, size_t len) {
    if (p) Syscall2(kSysMunmap, reinterpret_cast<long>(p), static_cast<long>(len));
}

void WriteStr(const char* s) {
    size_t n = 0;
    while (s[n]) ++n;
    if (n > 0) Syscall3(kSysWrite, 1, reinterpret_cast<long>(s), static_cast<long>(n));
}

void WriteFixed2(double val) {
    if (val < 0.0) val = 0.0;
    uint64_t scaled = static_cast<uint64_t>(val * 100.0 + 0.5);
    uint64_t whole = scaled / 100u;
    uint64_t frac = scaled % 100u;
    char buf[40];
    int p = 0;
    char rev[24];
    int r = 0;
    if (whole == 0) rev[r++] = '0';
    while (whole > 0 && r < 23) { rev[r++] = char('0' + (whole % 10u)); whole /= 10u; }
    while (r > 0) buf[p++] = rev[--r];
    buf[p++] = '.';
    buf[p++] = char('0' + (frac / 10u));
    buf[p++] = char('0' + (frac % 10u));
    buf[p] = '\0';
    WriteStr(buf);
}

void WriteKv(const char* key, double val) {
    WriteStr(key);
    WriteStr("=");
    WriteFixed2(val);
    WriteStr("\n");
}

void WriteKvInt(const char* key, uint64_t val) {
    WriteStr(key);
    WriteStr("=");
    char buf[32];
    int p = 0;
    char rev[24];
    int r = 0;
    if (val == 0) rev[r++] = '0';
    while (val > 0 && r < 23) { rev[r++] = char('0' + (val % 10u)); val /= 10u; }
    while (r > 0) buf[p++] = rev[--r];
    buf[p++] = '\n';
    buf[p] = '\0';
    WriteStr(buf);
}

} // namespace

extern "C" void BenchMain(long* sp) {
    long argc = sp[0];
    const char** argv = reinterpret_cast<const char**>(sp + 1);
    const char* ioDir = (argc >= 2 && argv[1] && argv[1][0]) ? argv[1] : "/data/local/tmp";

    // Walk past argv and envp to read AT_HWCAP (16) from auxv
    long* p = sp + 1 + argc + 1;
    while (*p != 0) ++p; // skip envp
    ++p; // start of auxv
    uint64_t hwcap = 0;
    while (p[0] != 0) {
        if (p[0] == 16 /* AT_HWCAP */) {
            hwcap = static_cast<uint64_t>(p[1]);
            break;
        }
        p += 2;
    }
    int hwSha2 = (hwcap & (1ULL << 6)) ? 1 : 0; // HWCAP_SHA2

    svbox_bench_core::BenchOps ops{};
    ops.nowMs      = GuestNowMs;
    ops.openFile   = GuestOpen;
    ops.readFile   = GuestRead;
    ops.writeFile  = GuestWrite;
    ops.fsyncFile  = GuestFsync;
    ops.closeFile  = GuestClose;
    ops.unlinkFile = GuestUnlink;
    ops.mkdirPath  = GuestMkdir;
    ops.rmdirPath  = GuestRmdir;
    ops.allocBuf   = GuestAlloc;
    ops.freeBuf    = GuestFree;

    auto r = svbox_bench_core::RunIdenticalSuite(ops, ioDir, hwSha2);
    WriteKv("CPU_MS", r.cpuShaMs);
    WriteKv("CPU_MBPS", r.cpuShaMbps);
    WriteKvInt("CPU_HW_SHA2", static_cast<uint64_t>(r.cpuHwSha2));
    WriteKv("ALU_MS", r.aluMs);
    WriteKv("MEM_MS", r.memMs);
    WriteKv("MEM_GBPS", r.memGbps);
    WriteKv("WR_MS", r.wrMs);
    WriteKv("WR_MBPS", r.wrMbps);
    WriteKv("RD_MS", r.rdMs);
    WriteKv("RD_MBPS", r.rdMbps);
    WriteKv("SM_MS", r.smMs);
    WriteKv("SM_OPS", r.smOps);
    WriteStr("BENCH_BIN_OK=1\n");

    Syscall1(kSysExitGroup, 0);
    __builtin_unreachable();
}

extern "C" __attribute__((naked, used)) void _start() {
    asm volatile(
        "mov x0, sp\n"
        "bl BenchMain\n"
        "mov x0, #0\n"
        "mov x8, #94\n"
        "svc #0\n"
    );
}

#endif
