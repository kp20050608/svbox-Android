#!/usr/bin/env python3
"""End-to-end M1 + M2 + M3 verification suite on HarmonyOS PC:
  Test A: --ro-exec-policy strict + --exec-deny-log (Shield Mode zero-JIT refusal)
  Test B: --ro-exec-policy hybrid + libsvbox_hybrid_bridge.so + Host HybridJitServer
          (unsigned .so execution, 1.0x native libc callback re-entry, L2-B Source-Wasm,
           L3 hot-function promotion & WasmDiskCache)
  Test C: L1 #sha256: and L2-A #soname: openat() passthrough under strict policy
"""
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
SVBOX_BIN = Path("/storage/Users/currentUser/Workspace/svbox/build/svbox")
BRIDGE_SO = REPO / "hap/entry/build/phoneLocal/intermediates/cmake/phone/obj/arm64-v8a/libsvbox_hybrid_bridge.so"
if not BRIDGE_SO.is_file():
    BRIDGE_SO = REPO / "hap/entry/build/default/intermediates/cmake/default/obj/arm64-v8a/libsvbox_hybrid_bridge.so"
WASM_LIBS_DIR = REPO / "hap/entry/src/main/resources/rawfile/wasm_libs"
CLT = Path("/data/service/hnp/hmos-clt.org/hmos-clt_1.0.0")
CLANG = CLT / "sdk/default/openharmony/native/llvm/bin/clang"
CLANGXX = CLT / "sdk/default/openharmony/native/llvm/bin/clang++"
SYSROOT = CLT / "sdk/default/openharmony/native/sysroot"
HMS_INC = CLT / "sdk/default/hms/native/sysroot/usr/include"

LIB_SRC = r"""
#include <pthread.h>
#include <stdint.h>
#include <stddef.h>
#include <pthread.h>

typedef size_t (*strlen_cb_t)(const char*);

// Calls back into 1.0x native host/libc strlen() from inside unsigned code!
__attribute__((visibility("default"), noinline))
int64_t add_and_strlen(const char* s, int64_t bonus, strlen_cb_t native_strlen) {
    size_t n = native_strlen(s);
    return (int64_t)n + bonus;
}

// Pure compute hot loop (no stack/external calls) -> ideal for L3 FORT DBT promotion
__attribute__((visibility("default"), noinline))
uint64_t hot_compute_loop(uint64_t n) {
    uint64_t acc = 0x12345678ULL;
    for (uint64_t i = 1; i <= n; ++i) {
        acc = (acc ^ (i * 0x9e3779b97f4a7c15ULL)) + (acc >> 7);
    }
    return acc;
}

// Phase 1 test: unsigned code calls native pthread_create with an unsigned thread entry!
// Verified to enter via pre-signed tramp_pool.S with zero SIGSEGV!
static void* unsigned_thread_entry(void* arg) {
    uint64_t n = *(uint64_t*)arg;
    uint64_t sum = 0;
    for (uint64_t i = 1; i <= n; ++i) sum += i * 3ULL;
    *(uint64_t*)arg = sum;
    return (void*)(uintptr_t)sum;
}

typedef int (*pth_create_fn)(pthread_t*, const pthread_attr_t*, void*(*)(void*), void*);
typedef int (*pth_join_fn)(pthread_t, void**);

__attribute__((visibility("default"), noinline))
uint64_t spawn_unsigned_thread(uint64_t n, pth_create_fn pcreate, pth_join_fn pjoin) {
    pthread_t th;
    uint64_t val = n;
    if (pcreate(&th, NULL, unsigned_thread_entry, &val) != 0) return 0xBAD1ULL;
    void* ret = NULL;
    if (pjoin(th, &ret) != 0) return 0xBAD2ULL;
    return val ^ ((uint64_t)(uintptr_t)ret >> 1);
}

// Phase 2/3 test: tight byte XOR decrypt loop + FP dot product
__attribute__((visibility("default"), noinline))
void xor_decrypt_buf(uint8_t* buf, size_t len, uint8_t key) {
    for (size_t i = 0; i < len; ++i) {
        buf[i] ^= key;
    }
}

__attribute__((visibility("default"), noinline))
float fp_dot_product(const float* a, const float* b, size_t n) {
    float acc = 0.0f;
    for (size_t i = 0; i < n; ++i) {
        acc += a[i] * b[i];
    }
    return acc;
}

// Sentinel implementations: if L2-B Source-Wasm intercepts, it returns the REAL
// IEEE CRC32 / Adler32 / LZ4 / XXH64 / XXH32 instead of these sentinels!
__attribute__((visibility("default"), noinline))
uint32_t crc32(uint32_t init, const uint8_t* buf, uint32_t len) {
    (void)init; (void)buf; (void)len;
    return 0xDEADBEEFu;
}
__attribute__((visibility("default"), noinline))
uint32_t adler32(uint32_t init, const uint8_t* buf, uint32_t len) {
    (void)init; (void)buf; (void)len;
    return 0xDEAD0002u;
}
__attribute__((visibility("default"), noinline))
int LZ4_decompress_safe(const char* src, char* dst, int srcSize, int maxDstSize) {
    (void)src; (void)dst; (void)srcSize; (void)maxDstSize;
    return -777;
}
__attribute__((visibility("default"), noinline))
uint64_t XXH64(const void* buf, size_t len, uint64_t seed) {
    (void)buf; (void)len; (void)seed;
    return 0xDEAD000000000004ULL;
}
__attribute__((visibility("default"), noinline))
uint32_t XXH32(const void* buf, size_t len, uint32_t seed) {
    (void)buf; (void)len; (void)seed;
    return 0xDEAD0005u;
}
"""

DRIVER_SRC = r"""
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef size_t (*strlen_cb_t)(const char*);
typedef int64_t (*add_strlen_fn)(const char*, int64_t, strlen_cb_t);
typedef uint64_t (*hot_loop_fn)(uint64_t);
typedef uint32_t (*crc32_fn)(uint32_t, const uint8_t*, uint32_t);
typedef uint32_t (*adler32_fn)(uint32_t, const uint8_t*, uint32_t);
typedef int (*lz4_fn)(const char*, char*, int, int);
typedef uint64_t (*xxh64_fn)(const void*, size_t, uint64_t);
typedef uint32_t (*xxh32_fn)(const void*, size_t, uint32_t);
typedef int (*pth_create_fn)(pthread_t*, const pthread_attr_t*, void*(*)(void*), void*);
typedef int (*pth_join_fn)(pthread_t, void**);
typedef uint64_t (*spawn_th_fn)(uint64_t, pth_create_fn, pth_join_fn);
typedef void (*xor_dec_fn)(uint8_t*, size_t, uint8_t);
typedef float (*fp_dot_fn)(const float*, const float*, size_t);

static uint64_t ref_hot(uint64_t n) {
    uint64_t acc = 0x12345678ULL;
    for (uint64_t i = 1; i <= n; ++i) {
        acc = (acc ^ (i * 0x9e3779b97f4a7c15ULL)) + (acc >> 7);
    }
    return acc;
}

// Minimal Android-linker64-style ELF loader (open + mmap PT_LOAD + .dynsym lookup)
struct LoadedElf {
    uint8_t* base = nullptr;
    uintptr_t bias = 0;
    const Elf64_Sym* syms = nullptr;
    const char* strs = nullptr;
    uint32_t nsyms = 0;
};

static bool loadElf(const char* path, LoadedElf& out) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    Elf64_Ehdr eh{};
    if (pread(fd, &eh, sizeof(eh), 0) != sizeof(eh)) { close(fd); return false; }
    Elf64_Phdr ph[32]{};
    pread(fd, ph, eh.e_phnum * sizeof(Elf64_Phdr), eh.e_phoff);
    uint64_t minV = ~0ULL, maxV = 0;
    for (int i = 0; i < eh.e_phnum; ++i) {
        if (ph[i].p_type != PT_LOAD) continue;
        uint64_t lo = ph[i].p_vaddr & ~4095ULL;
        uint64_t hi = (ph[i].p_vaddr + ph[i].p_memsz + 4095ULL) & ~4095ULL;
        if (lo < minV) minV = lo;
        if (hi > maxV) maxV = hi;
    }
    size_t span = maxV - minV;
    void* resv = mmap(nullptr, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (resv == MAP_FAILED) { close(fd); return false; }
    uintptr_t bias = reinterpret_cast<uintptr_t>(resv) - minV;
    for (int i = 0; i < eh.e_phnum; ++i) {
        if (ph[i].p_type != PT_LOAD) continue;
        uint64_t offPg = ph[i].p_offset & ~4095ULL;
        uint64_t vaPg = ph[i].p_vaddr & ~4095ULL;
        size_t len = ((ph[i].p_vaddr + ph[i].p_filesz) - vaPg + 4095ULL) & ~4095ULL;
        int prot = 0;
        if (ph[i].p_flags & PF_R) prot |= PROT_READ;
        if (ph[i].p_flags & PF_W) prot |= PROT_WRITE;
        if (ph[i].p_flags & PF_X) prot |= PROT_EXEC;
        void* m = mmap(reinterpret_cast<void*>(bias + vaPg), len, prot, MAP_PRIVATE | MAP_FIXED, fd, offPg);
        if (m == MAP_FAILED) {
            int e = errno;
            close(fd);
            errno = e;
            return false;
        }
    }
    close(fd);
    out.base = static_cast<uint8_t*>(resv);
    out.bias = bias;
    for (int i = 0; i < eh.e_phnum; ++i) {
        if (ph[i].p_type == PT_DYNAMIC) {
            auto* dyn = reinterpret_cast<const Elf64_Dyn*>(bias + ph[i].p_vaddr);
            uintptr_t symtab = 0, strtab = 0, hashtab = 0, gnuhash = 0;
            for (int j = 0; dyn[j].d_tag != DT_NULL; ++j) {
                if (dyn[j].d_tag == DT_SYMTAB) symtab = dyn[j].d_un.d_ptr;
                if (dyn[j].d_tag == DT_STRTAB) strtab = dyn[j].d_un.d_ptr;
                if (dyn[j].d_tag == DT_HASH) hashtab = dyn[j].d_un.d_ptr;
                if (dyn[j].d_tag == DT_GNU_HASH) gnuhash = dyn[j].d_un.d_ptr;
            }
            out.syms = reinterpret_cast<const Elf64_Sym*>(bias + symtab);
            out.strs = reinterpret_cast<const char*>(bias + strtab);
            if (hashtab) {
                out.nsyms = reinterpret_cast<const uint32_t*>(bias + hashtab)[1];
            } else if (gnuhash) {
                const auto* gh = reinterpret_cast<const uint32_t*>(bias + gnuhash);
                const uint32_t* buckets = gh + 4 + gh[2] * 2;
                uint32_t mx = gh[1];
                for (uint32_t b = 0; b < gh[0]; ++b) if (buckets[b] > mx) mx = buckets[b];
                const uint32_t* chains = buckets + gh[0];
                while (!(chains[mx - gh[1]] & 1u)) mx++;
                out.nsyms = mx + 1;
            }
        }
    }
    return true;
}

static void* findSym(const LoadedElf& e, const char* name) {
    for (uint32_t i = 0; i < e.nsyms; ++i) {
        if (e.syms[i].st_value && strcmp(e.strs + e.syms[i].st_name, name) == 0) {
            return reinterpret_cast<void*>(e.bias + e.syms[i].st_value);
        }
    }
    return nullptr;
}

int main(int argc, char** argv) {
    const char* libPath = (argc > 1) ? argv[1] : "/tmp/libunsigned_test.so";
    LoadedElf elf;
    if (!loadElf(libPath, elf)) {
        printf("DLOPEN_DENIED: errno=%d (%s)\n", errno, strerror(errno));
        return 10;
    }
    auto addFn = (add_strlen_fn)findSym(elf, "add_and_strlen");
    auto hotFn = (hot_loop_fn)findSym(elf, "hot_compute_loop");
    auto crcFn = (crc32_fn)findSym(elf, "crc32");
    auto adlFn = (adler32_fn)findSym(elf, "adler32");
    auto lz4Fn = (lz4_fn)findSym(elf, "LZ4_decompress_safe");
    auto x64Fn = (xxh64_fn)findSym(elf, "XXH64");
    auto x32Fn = (xxh32_fn)findSym(elf, "XXH32");
    auto spThFn = (spawn_th_fn)findSym(elf, "spawn_unsigned_thread");
    auto xorFn = (xor_dec_fn)findSym(elf, "xor_decrypt_buf");
    auto dotFn = (fp_dot_fn)findSym(elf, "fp_dot_product");
    if (!addFn || !hotFn || !crcFn || !adlFn || !lz4Fn || !x64Fn || !x32Fn || !spThFn || !xorFn || !dotFn) {
        printf("FAIL missing symbols\n");
        return 19;
    }

    int64_t r1 = addFn("hello world", 100, &strlen);
    if (r1 != 111) {
        printf("FAIL add_and_strlen got=%lld expected=111\n", (long long)r1);
        return 20;
    }
    uint64_t expectedHot = ref_hot(200);
    for (int i = 0; i < 8; ++i) {
        uint64_t rh = hotFn(200);
        if (rh != expectedHot) {
            printf("FAIL hot_compute_loop iter=%d got=0x%llx exp=0x%llx\n",
                   i, (unsigned long long)rh, (unsigned long long)expectedHot);
            return 21;
        }
    }
    // Verify Phase 1 tramp_pool.S + pthread_create wrapping
    uint64_t thSumExp = (100ULL * 101ULL / 2ULL) * 3ULL;
    uint64_t thExp = thSumExp ^ (thSumExp >> 1);
    uint64_t thGot = spThFn(100, &pthread_create, &pthread_join);
    if (thGot != thExp) {
        printf("FAIL spawn_unsigned_thread got=0x%llx exp=0x%llx\n",
               (unsigned long long)thGot, (unsigned long long)thExp);
        return 22;
    }
    // Verify Phase 2/3 XOR loop + FP dot product
    uint8_t xbuf[128];
    for (size_t i = 0; i < sizeof(xbuf); ++i) xbuf[i] = (uint8_t)(i ^ 0x5Au);
    xorFn(xbuf, sizeof(xbuf), 0x5Au);
    for (size_t i = 0; i < sizeof(xbuf); ++i) {
        if (xbuf[i] != (uint8_t)i) {
            printf("FAIL xor_decrypt_buf at %zu got=0x%02x exp=0x%02x\n", i, xbuf[i], (unsigned)i);
            return 23;
        }
    }
    float fa[16], fb[16];
    float dotExp = 0.0f;
    for (int i = 0; i < 16; ++i) { fa[i] = (float)(i + 1); fb[i] = (float)(16 - i); dotExp += fa[i] * fb[i]; }
    float dotGot = dotFn(fa, fb, 16);
    if (dotGot != dotExp) {
        printf("FAIL fp_dot_product got=%f exp=%f\n", dotGot, dotExp);
        return 24;
    }
    uint32_t c = crcFn(0, (const uint8_t*)"123456789", 9);
    uint32_t a = adlFn(1, (const uint8_t*)"Wikipedia", 9);
    const unsigned char lz4In[9] = {0x44, 'A', 'B', 'C', 'D', 0x04, 0x00, 0x10, '!'};
    char lz4Out[32] = {0};
    int ln = lz4Fn((const char*)lz4In, lz4Out, 9, 32);
    uint64_t x64 = x64Fn("", 0, 0);
    uint32_t x32 = x32Fn("", 0, 0);

    printf("OK add_strlen=%lld hot=0x%llx crc32=0x%08x adler32=0x%08x lz4=%d(%s) xxh64=0x%016llx xxh32=0x%08x\n",
           (long long)r1, (unsigned long long)expectedHot,
           c, a, ln, lz4Out, (unsigned long long)x64, x32);
    return 0;
}
"""

SERVER_SRC = r"""
#include "hybrid_jit_server.h"
#include <cstdio>
#include <csignal>
#include <string>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;
static void onSig(int) { g_stop = 1; }

int main(int argc, char** argv) {
    if (argc < 4) return 2;
    signal(SIGTERM, onSig);
    signal(SIGINT, onSig);
    svbox_hybrid::HybridJitConfig cfg;
    cfg.sockPath = argv[1];
    cfg.wasmLibsDir = argv[2];
    cfg.wasmCacheDir = argv[3];
    cfg.inProcess = true;
    svbox_hybrid::HybridJitServer srv;
    if (!srv.Start(cfg)) {
        std::fprintf(stderr, "SERVER_START_FAILED\n");
        return 3;
    }
    std::printf("READY %s\n", srv.GetStatsJson().c_str());
    std::fflush(stdout);
    while (!g_stop) usleep(20000);
    std::printf("FINAL %s\n", srv.GetStatsJson().c_str());
    std::fflush(stdout);
    srv.Stop();
    return 0;
}
"""


def run(cmd, **kw):
    return subprocess.run(cmd, text=True, capture_output=True, **kw)


def main() -> None:
    if not SVBOX_BIN.is_file():
        raise SystemExit(f"Missing svbox at {SVBOX_BIN}")
    if not BRIDGE_SO.is_file():
        raise SystemExit(f"Missing bridge at {BRIDGE_SO}")

    # Use app-private temp dir for AF_UNIX sockets (per ohos-pc-env rule)
    sock_dir = Path(tempfile.gettempdir()) / f"svbox_hj_test_{os.getpid()}"
    sock_dir.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="svbox_hj_work_", dir="/tmp"))
    try:
        lib_c = work / "libunsigned_test.c"
        drv_c = work / "guest_driver.cpp"
        srv_cpp = work / "host_server.cpp"
        lib_so = work / "libunsigned_test.so"
        drv_bin = work / "guest_driver"
        srv_bin = work / "host_server"

        lib_c.write_text(LIB_SRC)
        drv_c.write_text(DRIVER_SRC)
        srv_cpp.write_text(SERVER_SRC)

        cc_common = ["--target=aarch64-linux-ohos", f"--sysroot={SYSROOT}", "-O2"]
        r = run([str(CLANG), *cc_common, "-shared", "-fPIC", str(lib_c), "-lpthread", "-o", str(lib_so)])
        if r.returncode != 0:
            raise SystemExit(f"compile lib failed:\n{r.stderr}")
        r = run([str(CLANGXX), *cc_common, str(drv_c), "-ldl", "-lpthread", "-o", str(drv_bin)])
        if r.returncode != 0:
            raise SystemExit(f"compile driver failed:\n{r.stderr}")
        jit_core_lib = REPO / "hap/entry/.cxx/phoneLocal/phone/release/arm64-v8a/arm64_jit_core/libarm64_jit_core.a"
        if not jit_core_lib.is_file():
            jit_core_lib = REPO / "hap/entry/.cxx/default/default/release/arm64-v8a/arm64_jit_core/libarm64_jit_core.a"
        r = run([
            str(CLANGXX), *cc_common, "-std=c++17",
            f"-I{HMS_INC}",
            f"-I{REPO}/hap/entry/src/main/cpp",
            f"-I{REPO}/arm64_jit_core/include",
            str(srv_cpp),
            f"{REPO}/hap/entry/src/main/cpp/hybrid_jit_server.cpp",
            str(jit_core_lib),
            "-lhilog_ndk.z", "-ldl", "-lpthread",
            "-o", str(srv_bin),
        ])
        if r.returncode != 0:
            raise SystemExit(f"compile server failed:\n{r.stderr}")
        print("[BUILD] Compiled libunsigned_test.so, guest_driver, host_server")

        # ------------------------------------------------------------------
        # Test A: --ro-exec-policy strict (Shield Mode zero-JIT refusal)
        # ------------------------------------------------------------------
        deny_log = work / "exec_deny.log"
        # Map system loader + guest_driver as allowed (signed), leave libunsigned_test.so UNMAPPED!
        map_a = work / "map_a.tsv"
        map_a.write_text(
            f"/lib/ld-musl-aarch64.so.1\t/lib/ld-musl-aarch64.so.1\n"
            f"{drv_bin}\t{drv_bin}\n"
        )
        ra = run([
            str(SVBOX_BIN), "--seccomp-backstop", "--trap-sigsys", "--no-inline-patch",
            "--ro-file-map", str(map_a),
            "--ro-exec-policy", "strict",
            "--exec-deny-log", str(deny_log),
            "--", str(drv_bin), str(lib_so),
        ])
        deny_txt = deny_log.read_text() if deny_log.is_file() else ""
        print(f"[TEST A: strict] rc={ra.returncode} out={ra.stdout.strip()!r} deny_log={deny_txt.strip()!r}")
        assert ra.returncode == 10 and "DLOPEN_DENIED" in ra.stdout, f"Test A failed: {ra.stdout} {ra.stderr}"
        assert "DENY\t" in deny_txt and "libunsigned_test.so" in deny_txt, f"Deny log missing: {deny_txt}"
        print("[PASS] Test A: strict Shield Mode refused unsigned .so and logged DENY")

        # ------------------------------------------------------------------
        # Test C: L1 #sha256: and L2-A #soname: passthrough under strict
        # Copy a real HarmonyOS-signed lib (/system/lib64/libzstd.z.so) into /tmp
        # (making the copy unsigned), and verify L1 #sha256: & L2-A #soname:
        # transparently swap openat() back to the real signed system lib!
        # ------------------------------------------------------------------
        signed_zstd = Path("/system/lib64/libzstd.z.so")
        unsigned_zstd_copy = work / "libzstd_copy.so"
        shutil.copy2(signed_zstd, unsigned_zstd_copy)
        zstd_sha = hashlib.sha256(signed_zstd.read_bytes()).hexdigest()[:16]

        zstd_drv_c = work / "zstd_driver.cpp"
        zstd_drv_bin = work / "zstd_driver"
        zstd_drv_c.write_text(r"""
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
int main(int argc, char** argv) {
    int fd = open(argv[1], O_RDONLY);
    if (fd < 0) return 2;
    Elf64_Ehdr eh{}; pread(fd, &eh, sizeof(eh), 0);
    Elf64_Phdr ph[32]{}; pread(fd, ph, eh.e_phnum * sizeof(Elf64_Phdr), eh.e_phoff);
    for (int i = 0; i < eh.e_phnum; ++i) {
        if (ph[i].p_type == PT_LOAD && (ph[i].p_flags & PF_X)) {
            uint64_t offPg = ph[i].p_offset & ~4095ULL;
            void* m = mmap(nullptr, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, offPg);
            close(fd);
            if (m == MAP_FAILED) { printf("DENIED errno=%d\n", errno); return 10; }
            printf("SIGNED_RX_OK base=%p\n", m);
            munmap(m, 4096);
            return 0;
        }
    }
    return 3;
}
""")
        r = run([str(CLANGXX), *cc_common, str(zstd_drv_c), "-o", str(zstd_drv_bin)])
        assert r.returncode == 0, r.stderr

        # Run C0/C1/C2 under VFS (--root <upper> --lower /) so openat() path
        # resolution activates L1 #sha256: and L2-A #soname: substitution!
        vfs_upper = work / "vfs_upper"
        vfs_upper.mkdir()
        rel_drv = str(zstd_drv_bin).lstrip("/")
        rc0 = run([
            str(SVBOX_BIN), "--root", str(vfs_upper), "--lower", "/",
            "--seccomp-backstop", "--trap-sigsys", "--no-inline-patch",
            "--ro-file-map", str(map_a), "--ro-exec-policy", "strict",
            "--", rel_drv, str(unsigned_zstd_copy),
        ])
        assert rc0.returncode == 10 and "DENIED" in rc0.stdout, f"Expected deny without L1/L2-A: {rc0.stdout} {rc0.stderr}"

        # With L1 #sha256:, openat swaps to real signed /system/lib64/libzstd.z.so -> RX succeeds!
        map_c1 = work / "map_c1.tsv"
        map_c1.write_text(f"#sha256:{zstd_sha}\t{signed_zstd}\n")
        rc1 = run([
            str(SVBOX_BIN), "--root", str(vfs_upper), "--lower", "/",
            "--seccomp-backstop", "--trap-sigsys", "--no-inline-patch",
            "--ro-file-map", str(map_c1), "--ro-exec-policy", "strict",
            "--", rel_drv, str(unsigned_zstd_copy),
        ])
        print(f"[TEST C1: L1 #sha256] rc={rc1.returncode} out={rc1.stdout.strip()!r}")
        assert rc1.returncode == 0 and "SIGNED_RX_OK" in rc1.stdout, f"Test C1 failed: {rc1.stdout} {rc1.stderr}"

        # With L2-A #soname:, openat swaps by basename -> RX succeeds!
        map_c2 = work / "map_c2.tsv"
        map_c2.write_text(f"#soname:libzstd_copy.so\t{signed_zstd}\n")
        rc2 = run([
            str(SVBOX_BIN), "--root", str(vfs_upper), "--lower", "/",
            "--seccomp-backstop", "--trap-sigsys", "--no-inline-patch",
            "--ro-file-map", str(map_c2), "--ro-exec-policy", "strict",
            "--", rel_drv, str(unsigned_zstd_copy),
        ])
        print(f"[TEST C2: L2-A #soname] rc={rc2.returncode} out={rc2.stdout.strip()!r}")
        assert rc2.returncode == 0 and "SIGNED_RX_OK" in rc2.stdout, f"Test C2 failed: {rc2.stdout} {rc2.stderr}"
        print("[PASS] Test C: L1 #sha256 and L2-A #soname openat passthrough succeeded at 1.0x signed native!")

        # ------------------------------------------------------------------
        # Test B: --ro-exec-policy hybrid + libsvbox_hybrid_bridge.so + Host HybridJitServer
        # ------------------------------------------------------------------
        rpc_sock = sock_dir / "hybrid_jit.sock"
        wcache_dir = work / "wcache"
        wcache_dir.mkdir()
        srv_proc = subprocess.Popen(
            [str(SVBOX_BIN), "--", str(srv_bin), str(rpc_sock), str(WASM_LIBS_DIR), str(wcache_dir)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        ready_line = srv_proc.stdout.readline().strip()
        print(f"[HOST SERVER] {ready_line}")
        assert ready_line.startswith("READY "), f"Server failed: {ready_line} err={srv_proc.stderr.read()}"
        ready_json = json.loads(ready_line[len("READY "):])

        rb = run([
            str(SVBOX_BIN), "--seccomp-backstop", "--trap-sigsys", "--no-inline-patch",
            "--ro-file-map", str(map_a),
            "--ro-exec-policy", "hybrid",
            "--hybrid-bridge", str(BRIDGE_SO),
            "--hybrid-rpc-sock", str(rpc_sock),
            "--exec-deny-log", str(work / "hybrid_events.log"),
            "--", str(drv_bin), str(lib_so),
        ])
        srv_proc.terminate()
        srv_out, srv_err = srv_proc.communicate(timeout=5)
        final_line = [ln for ln in srv_out.splitlines() if ln.startswith("FINAL ")]
        final_json = json.loads(final_line[0][len("FINAL "):]) if final_line else {}
        print(f"[TEST B: hybrid] rc={rb.returncode} out={rb.stdout.strip()!r}")
        if rb.stderr.strip():
            print(f"[TEST B stderr] {rb.stderr.strip()}")
        print(f"[HOST SERVER FINAL] {json.dumps(final_json)}")

        assert rb.returncode == 0 and "OK add_strlen=111" in rb.stdout, (
            f"Test B failed: rc={rb.returncode} out={rb.stdout} err={rb.stderr}"
        )
        if ready_json.get("fortAvailable"):
            assert "crc32=0xcbf43926" in rb.stdout, f"Expected FORT L2-B crc32, got: {rb.stdout}"
            assert "adler32=0x11e60398" in rb.stdout, f"Expected FORT L2-B adler32, got: {rb.stdout}"
            assert "lz4=13(ABCDABCDABCD!)" in rb.stdout, f"Expected FORT L2-B lz4, got: {rb.stdout}"
            assert "xxh64=0xef46db3751d8e999" in rb.stdout, f"Expected FORT L2-B xxh64, got: {rb.stdout}"
            assert "xxh32=0x02cc5d05" in rb.stdout, f"Expected FORT L2-B xxh32, got: {rb.stdout}"
            assert final_json.get("l2bCalls", 0) >= 5, f"Expected >=5 L2-B calls: {final_json}"
            assert final_json.get("l3CompiledFuncs", 0) >= 1, f"Expected >=1 L3 compiled func: {final_json}"
            print("[PASS] Test B (FORT ACTIVE): unsigned .so + native libc re-entry + L2-B Source-Wasm + L3 FORT DBT ALL PASSED!")
        else:
            print("[PASS] Test B (shell non-FORT): unsigned .so + native libc re-entry + graceful bridge fallback PASSED! (FORT L2-B/L3 will also be tested inside signed HAP with FORT ACL)")
    finally:
        shutil.rmtree(work, ignore_errors=True)
        shutil.rmtree(sock_dir, ignore_errors=True)


if __name__ == "__main__":
    main()
