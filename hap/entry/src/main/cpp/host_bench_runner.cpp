/* SPDX-License-Identifier: MIT */
/* Compiled with -march=armv8-a+crypto; executes the exact same `bench_core.h` kernel on Host. */
#include "bench_core.h"

#include <chrono>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace svbox_bench {
namespace {

double HostNowMs() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration<double, std::milli>(clock::now().time_since_epoch()).count();
}

int HostOpen(const char* path, int flags, int mode) {
    return ::open(path, flags, mode);
}

long HostRead(int fd, void* buf, size_t len) {
    return static_cast<long>(::read(fd, buf, len));
}

long HostWrite(int fd, const void* buf, size_t len) {
    return static_cast<long>(::write(fd, buf, len));
}

int HostFsync(int fd) {
    return ::fsync(fd);
}

int HostClose(int fd) {
    return ::close(fd);
}

int HostUnlink(const char* path) {
    return ::unlink(path);
}

int HostMkdir(const char* path, int mode) {
    return ::mkdir(path, static_cast<mode_t>(mode));
}

int HostRmdir(const char* path) {
    return ::rmdir(path);
}

void* HostAlloc(size_t len) {
    void* p = ::mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return (p == MAP_FAILED) ? nullptr : p;
}

void HostFree(void* p, size_t len) {
    if (p) ::munmap(p, len);
}

} // namespace

svbox_bench_core::BenchResult RunHostIdenticalSuite(const char* ioBaseDir, int hwSha2) {
    svbox_bench_core::BenchOps ops{};
    ops.nowMs      = HostNowMs;
    ops.openFile   = HostOpen;
    ops.readFile   = HostRead;
    ops.writeFile  = HostWrite;
    ops.fsyncFile  = HostFsync;
    ops.closeFile  = HostClose;
    ops.unlinkFile = HostUnlink;
    ops.mkdirPath  = HostMkdir;
    ops.rmdirPath  = HostRmdir;
    ops.allocBuf   = HostAlloc;
    ops.freeBuf    = HostFree;
    return svbox_bench_core::RunIdenticalSuite(ops, ioBaseDir, hwSha2);
}

} // namespace svbox_bench
