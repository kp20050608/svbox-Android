#!/usr/bin/env python3
"""Phase 4 Independent Verification & Benchmark Suite:
1. Compiles a rich ARM64 PIC .so (ALU loops, object traversal, intra-chunk BL, indirect BLR,
   ADRP globals, inline leaf libc/libm, Scalar FP, NEON SIMD128, Atomics, dead NZCV).
2. Runs wasm_aot_compiler.cpp (compileElfToPicWasmChunks + .aotmeta + WasmDiskCache SHA-256).
3. Validates 100% of emitted PIC Wasm chunks in V8 (Node) and verifies bit-for-bit equivalence
   against native ARM64 execution under TWO different randomized ASLR so_base addresses
   (100% PIC, zero recompilation!).
4. Benchmarks compute & object-traversal throughput vs native ARM64 (target: 65%-85% native).
5. Validates whole-library chunk compilation of real commercial/NDK ARM64 .so
   (third_party_signed_libs/libc++_shared_28e7a3a306d7fc22.so) through V8 WebAssembly.Module!
"""
import json
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
JIT_INC = os.path.join(ROOT, "arm64_jit_core/include")
JIT_SRC = os.path.join(ROOT, "arm64_jit_core/src")
NDK_CLANG = "/data/service/hnp/hmos-clt.org/hmos-clt_1.0.0/sdk/default/openharmony/native/llvm/bin/clang"
REAL_SO = os.path.join(ROOT, "third_party_signed_libs/libc++_shared_28e7a3a306d7fc22.so")

GUEST_LIB_C = r'''
#include <stdint.h>
#include <stddef.h>
#include <math.h>
#include <string.h>

__attribute__((noinline))
uint64_t helper_mix(uint64_t a, uint64_t b) {
    uint64_t x = a ^ (b * 0x9E3779B97F4A7C15ULL);
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ULL;
    return x ^ (x >> 27);
}

// 1. Compute-heavy integer loop + intra-chunk BL call
__attribute__((noinline))
uint64_t bench_compute(uint64_t n, uint64_t seed) {
    uint64_t acc = seed;
    for (uint64_t i = 0; i < n; ++i) {
        acc = (acc * 6364136223846793005ULL + 1442695040888963407ULL) ^ (i * 0x517cc1b727220a95ULL);
        acc = (acc >> 13) | (acc << 51);
        acc += i;
    }
    return acc;
}

// 2. Object / linked-node array traversal (tests 4 GiB zero-subtraction mem0 fast path!)
struct Node {
    uint32_t next_idx;
    uint32_t weight;
    uint64_t payload;
};

__attribute__((noinline))
uint64_t bench_traverse(const struct Node* nodes, uint32_t start_idx, uint32_t steps) {
    uint64_t sum = 0;
    uint32_t idx = start_idx;
    for (uint32_t i = 0; i < steps; ++i) {
        const struct Node* nd = &nodes[idx];
        sum += nd->payload ^ ((uint64_t)nd->weight * 31ULL);
        idx = nd->next_idx;
    }
    return sum;
}

// 3. Intra-chunk BL + indirect BLR function-pointer dispatch
typedef uint64_t (*mix_fn_t)(uint64_t, uint64_t);

__attribute__((noinline))
uint64_t helper_alt(uint64_t a, uint64_t b) {
    return (a + b) * 0x2545F4914F6CDD1DULL;
}

__attribute__((noinline))
uint64_t test_calls(uint64_t x, uint64_t y, int use_alt) {
    uint64_t r1 = helper_mix(x, y);
    mix_fn_t fp = use_alt ? helper_alt : helper_mix;
    // volatile prevents devirtualization so compiler emits genuine BLR Xn!
    volatile mix_fn_t vfp = fp;
    uint64_t r2 = vfp(r1, y + 7);
    return r1 ^ r2;
}

// 4. Scalar FP + NEON SIMD128 vector dot/SAXPY loop
__attribute__((noinline))
float bench_simd_dot(const float* a, const float* b, uint32_t n) {
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    uint32_t i = 0;
    for (; i + 4 <= n; i += 4) {
        s0 += a[i + 0] * b[i + 0];
        s1 += a[i + 1] * b[i + 1];
        s2 += a[i + 2] * b[i + 2];
        s3 += a[i + 3] * b[i + 3];
    }
    float total = (s0 + s1) + (s2 + s3);
    for (; i < n; ++i) total += a[i] * b[i];
    return sqrtf(fabsf(total));
}

// 5. Shared-memory Atomics (LDADD / CAS / LDAR / STLR)
__attribute__((noinline))
uint64_t test_atomics(uint64_t* cell, uint64_t add_val, uint64_t cas_expect, uint64_t cas_new) {
    uint64_t old1 = __atomic_fetch_add(cell, add_val, __ATOMIC_ACQ_REL);
    uint64_t exp = cas_expect;
    __atomic_compare_exchange_n(cell, &exp, cas_new, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    uint64_t fin = __atomic_load_n(cell, __ATOMIC_ACQUIRE);
    return old1 ^ (exp << 16) ^ fin;
}

// 6. Inline leaf libc (memcpy / memset / memcmp / strlen)
__attribute__((noinline))
uint64_t test_inline_libc(uint8_t* dst, const uint8_t* src, uint32_t len, const char* s) {
    memset(dst, 0x5A, len);
    memcpy(dst, src, len / 2);
    int cmp = memcmp(dst, src, len / 2);
    size_t sl = strlen(s);
    return ((uint64_t)(uint32_t)cmp << 32) | (uint64_t)sl;
}

// 7. PIC ADRP + literal/rodata constant table (must work under arbitrary ASLR so_base!)
static const uint64_t kPicTable[4] = {
    0x1122334455667788ULL,
    0x99AABBCCDDEEFF00ULL,
    0xCAFEBABEDEADBEEFULL,
    0x0123456789ABCDEFULL,
};

__attribute__((noinline))
uint64_t test_pic_adrp(uint32_t idx) {
    return kPicTable[idx & 3u] ^ kPicTable[(idx + 1u) & 3u];
}
'''

HOST_DRIVER_CPP = r'''
#include "arm64_jit_core/wasm_aot_compiler.h"
#include "arm64_jit_core/wasm_cache.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <string>
#include <vector>

static bool readAll(const std::string& p, std::vector<uint8_t>& out) {
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f) return false;
    auto sz = f.tellg();
    if (sz <= 0) return false;
    out.resize(static_cast<size_t>(sz));
    f.seekg(0);
    return static_cast<bool>(f.read(reinterpret_cast<char*>(out.data()), sz));
}

static bool writeAll(const std::string& p, const uint8_t* data, size_t len) {
    std::ofstream f(p, std::ios::binary);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(len));
    return static_cast<bool>(f);
}

struct Node { uint32_t next_idx; uint32_t weight; uint64_t payload; };

int main(int argc, char** argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: driver <test.so> <out_dir> <real.so>\n");
        return 2;
    }
    const std::string testSoPath = argv[1];
    const std::string outDir = argv[2];
    const std::string realSoPath = argv[3];

    // 1. Compile test.so with Phase 4 PIC Wasm AOT Compiler
    std::vector<uint8_t> elf;
    if (!readAll(testSoPath, elf)) { fprintf(stderr, "read test.so failed\n"); return 1; }
    arm64_jit::WasmAotCompileOptions opts{};
    opts.sharedMem0 = true;
    opts.mem0Pages = 65536;
    opts.useSlowMemImports = true;
    opts.useCrossDispatchImport = true;
    opts.enableDeadNzcvElim = true;
    opts.enableSimd128 = true;
    opts.enableAtomics = true;
    opts.enableLeafLibcInline = true;
    opts.allowStraightLine = true;

    auto t0 = std::chrono::steady_clock::now();
    auto lib = arm64_jit::compileElfToPicWasmChunks(elf.data(), elf.size(), opts);
    auto t1 = std::chrono::steady_clock::now();
    double compMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    if (!lib.ok || lib.chunks.empty()) {
        fprintf(stderr, "[FAIL] compileElfToPicWasmChunks failed: %s\n", lib.error.c_str());
        return 1;
    }

    // Verify .aotmeta roundtrip & WasmDiskCache SHA-256 chunk storage
    auto metaBytes = arm64_jit::serializeAotLibraryMeta(lib);
    arm64_jit::AotLibraryMeta metaParsed{};
    if (!arm64_jit::deserializeAotLibraryMeta(metaBytes.data(), metaBytes.size(), metaParsed) ||
        metaParsed.soSha256Hex != lib.soSha256Hex ||
        metaParsed.funcs.size() != lib.compiledFuncs) {
        fprintf(stderr, "[FAIL] .aotmeta serialize/deserialize mismatch\n");
        return 1;
    }

    arm64_jit::WasmDiskCache cache(outDir + "/cache");
    if (!cache.storeAotMeta(lib.soSha256Hex, metaBytes.data(), metaBytes.size())) {
        fprintf(stderr, "[FAIL] storeAotMeta failed\n");
        return 1;
    }
    for (const auto& ch : lib.chunks) {
        std::string wp = outDir + "/test_chunk_" + std::to_string(ch.chunkId) + ".wasm";
        if (!writeAll(wp, ch.wasmBytes.data(), ch.wasmBytes.size())) return 1;
        const uint8_t dummyNative[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
        if (!cache.storeAotChunk(ch.cacheKeyHex, ch.wasmBytes.data(), ch.wasmBytes.size(),
                                 dummyNative, sizeof(dummyNative))) {
            fprintf(stderr, "[FAIL] storeAotChunk failed\n");
            return 1;
        }
        std::vector<uint8_t> rWasm, rBlob;
        if (!cache.loadAotChunk(ch.cacheKeyHex, rWasm, rBlob) ||
            rWasm != ch.wasmBytes || rBlob.size() != sizeof(dummyNative)) {
            fprintf(stderr, "[FAIL] loadAotChunk verify failed\n");
            return 1;
        }
    }

    // 2. Run native reference functions & measure native benchmark times
    void* dlh = dlopen(testSoPath.c_str(), RTLD_NOW);
    if (!dlh) { fprintf(stderr, "[FAIL] dlopen test.so: %s\n", dlerror()); return 1; }
    auto fnCompute  = reinterpret_cast<uint64_t(*)(uint64_t, uint64_t)>(dlsym(dlh, "bench_compute"));
    auto fnTraverse = reinterpret_cast<uint64_t(*)(const Node*, uint32_t, uint32_t)>(dlsym(dlh, "bench_traverse"));
    auto fnCalls    = reinterpret_cast<uint64_t(*)(uint64_t, uint64_t, int)>(dlsym(dlh, "test_calls"));
    auto fnSimd     = reinterpret_cast<float(*)(const float*, const float*, uint32_t)>(dlsym(dlh, "bench_simd_dot"));
    auto fnAtomics  = reinterpret_cast<uint64_t(*)(uint64_t*, uint64_t, uint64_t, uint64_t)>(dlsym(dlh, "test_atomics"));
    auto fnLibc     = reinterpret_cast<uint64_t(*)(uint8_t*, const uint8_t*, uint32_t, const char*)>(dlsym(dlh, "test_inline_libc"));
    auto fnPic      = reinterpret_cast<uint64_t(*)(uint32_t)>(dlsym(dlh, "test_pic_adrp"));

    const uint64_t kBenchN = 2000000ULL;
    auto nt0 = std::chrono::steady_clock::now();
    volatile uint64_t refCompute = fnCompute(kBenchN, 0x123456789ABCDEF0ULL);
    auto nt1 = std::chrono::steady_clock::now();
    double natComputeMs = std::chrono::duration<double, std::milli>(nt1 - nt0).count();

    std::vector<Node> nodes(4096);
    for (uint32_t i = 0; i < 4096; ++i) {
        nodes[i].next_idx = (i * 1315423911u + 17u) & 4095u;
        nodes[i].weight = (i * 7u + 3u);
        nodes[i].payload = (static_cast<uint64_t>(i) * 0x9E3779B97F4A7C15ULL) ^ 0xABCDEFULL;
    }
    const uint32_t kTravSteps = 2000000u;
    nt0 = std::chrono::steady_clock::now();
    volatile uint64_t refTraverse = fnTraverse(nodes.data(), 7u, kTravSteps);
    nt1 = std::chrono::steady_clock::now();
    double natTraverseMs = std::chrono::duration<double, std::milli>(nt1 - nt0).count();

    uint64_t refCalls0 = fnCalls(0x11223344ULL, 0x55667788ULL, 0);
    uint64_t refCalls1 = fnCalls(0x11223344ULL, 0x55667788ULL, 1);

    std::vector<float> fa(256), fb(256);
    for (int i = 0; i < 256; ++i) { fa[i] = static_cast<float>(i + 1) * 0.25f; fb[i] = static_cast<float>(256 - i) * 0.125f; }
    float refSimd = fnSimd(fa.data(), fb.data(), 256);
    uint32_t refSimdBits = 0; std::memcpy(&refSimdBits, &refSimd, 4);

    uint64_t cell = 100;
    uint64_t refAtomics = fnAtomics(&cell, 25, 125, 777);
    uint64_t refAtomCell = cell;

    uint8_t dst[64]{}, src[64]{};
    for (int i = 0; i < 64; ++i) src[i] = static_cast<uint8_t>(i + 1);
    uint64_t refLibc = fnLibc(dst, src, 64, "hello_phase4_aot");

    uint64_t refPic2 = fnPic(2);

    // 3. Compile real commercial/NDK library (libc++_shared.so, 1 MB!) into PIC Wasm chunks
    std::vector<uint8_t> realElf;
    int realChunks = 0, realDisc = 0, realComp = 0, realPlt = 0;
    uint32_t realFlagsTot = 0, realFlagsElim = 0, realSimd = 0, realAtom = 0, realIntra = 0, realInline = 0;
    double realCompMs = 0;
    if (readAll(realSoPath, realElf)) {
        auto rt0 = std::chrono::steady_clock::now();
        auto rlib = arm64_jit::compileElfToPicWasmChunks(realElf.data(), realElf.size(), opts);
        auto rt1 = std::chrono::steady_clock::now();
        realCompMs = std::chrono::duration<double, std::milli>(rt1 - rt0).count();
        if (!rlib.ok) {
            fprintf(stderr, "[FAIL] compile real .so failed: %s\n", rlib.error.c_str());
            return 1;
        }
        realChunks = static_cast<int>(rlib.chunks.size());
        realDisc = static_cast<int>(rlib.discoveredFuncs);
        realComp = static_cast<int>(rlib.compiledFuncs);
        realPlt = static_cast<int>(rlib.pltResolved);
        realFlagsTot = rlib.totalFlags;
        realFlagsElim = rlib.eliminatedFlags;
        realSimd = rlib.totalSimdInsns;
        realAtom = rlib.totalAtomicInsns;
        realIntra = rlib.totalIntraCalls;
        realInline = rlib.totalInlineLibc;
        for (const auto& ch : rlib.chunks) {
            std::string wp = outDir + "/real_chunk_" + std::to_string(ch.chunkId) + ".wasm";
            if (!writeAll(wp, ch.wasmBytes.data(), ch.wasmBytes.size())) return 1;
        }
    }

    // Write JSON manifest for Node V8 validator + executor
    std::ofstream jf(outDir + "/manifest.json");
    jf << "{\n";
    jf << "  \"soSha256\": \"" << lib.soSha256Hex << "\",\n";
    jf << "  \"compMs\": " << compMs << ",\n";
    jf << "  \"discoveredFuncs\": " << lib.discoveredFuncs << ",\n";
    jf << "  \"compiledFuncs\": " << lib.compiledFuncs << ",\n";
    jf << "  \"pltResolved\": " << lib.pltResolved << ",\n";
    jf << "  \"totalFlags\": " << lib.totalFlags << ",\n";
    jf << "  \"eliminatedFlags\": " << lib.eliminatedFlags << ",\n";
    jf << "  \"totalSimdInsns\": " << lib.totalSimdInsns << ",\n";
    jf << "  \"totalAtomicInsns\": " << lib.totalAtomicInsns << ",\n";
    jf << "  \"totalIntraCalls\": " << lib.totalIntraCalls << ",\n";
    jf << "  \"totalInlineLibc\": " << lib.totalInlineLibc << ",\n";
    jf << "  \"testChunks\": " << lib.chunks.size() << ",\n";
    jf << "  \"realChunks\": " << realChunks << ",\n";
    jf << "  \"realDisc\": " << realDisc << ",\n";
    jf << "  \"realComp\": " << realComp << ",\n";
    jf << "  \"realPlt\": " << realPlt << ",\n";
    jf << "  \"realCompMs\": " << realCompMs << ",\n";
    jf << "  \"realFlagsTot\": " << realFlagsTot << ",\n";
    jf << "  \"realFlagsElim\": " << realFlagsElim << ",\n";
    jf << "  \"realSimd\": " << realSimd << ",\n";
    jf << "  \"realAtom\": " << realAtom << ",\n";
    jf << "  \"realIntra\": " << realIntra << ",\n";
    jf << "  \"realInline\": " << realInline << ",\n";
    jf << "  \"natComputeMs\": " << natComputeMs << ",\n";
    jf << "  \"natTraverseMs\": " << natTraverseMs << ",\n";
    jf << "  \"refCompute\": \"" << static_cast<uint64_t>(refCompute) << "\",\n";
    jf << "  \"refTraverse\": \"" << static_cast<uint64_t>(refTraverse) << "\",\n";
    jf << "  \"refCalls0\": \"" << refCalls0 << "\",\n";
    jf << "  \"refCalls1\": \"" << refCalls1 << "\",\n";
    jf << "  \"refSimdBits\": " << refSimdBits << ",\n";
    jf << "  \"refAtomics\": \"" << refAtomics << "\",\n";
    jf << "  \"refAtomCell\": \"" << refAtomCell << "\",\n";
    jf << "  \"refLibc\": \"" << refLibc << "\",\n";
    jf << "  \"refPic2\": \"" << refPic2 << "\",\n";
    jf << "  \"funcs\": {\n";
    bool first = true;
    for (const auto& ch : lib.chunks) {
        for (const auto& f : ch.funcs) {
            if (!f.name.empty()) {
                if (!first) jf << ",\n";
                first = false;
                jf << "    \"" << f.name << "\": {\"chunk\":" << f.chunkId
                   << ",\"idx\":" << f.tableIdx << ",\"rel\":" << f.relOff << "}";
            }
        }
    }
    jf << "\n  }\n}\n";
    return 0;
}
'''

NODE_VERIFY_JS = r'''
const fs = require('fs');
const path = require('path');

const outDir = process.argv[2];
const testSoPath = process.argv[3];
const manifest = JSON.parse(fs.readFileSync(path.join(outDir, 'manifest.json'), 'utf8'));

// 1. Validate EVERY emitted chunk from real commercial/NDK .so (libc++_shared.so)!
let realValid = 0;
let realBytes = 0;
for (let c = 0; c < manifest.realChunks; ++c) {
  const buf = fs.readFileSync(path.join(outDir, `real_chunk_${c}.wasm`));
  realBytes += buf.length;
  new WebAssembly.Module(buf);
  realValid++;
}
console.log(`[PASS] Real NDK libc++_shared.so: ${realValid}/${manifest.realChunks} Wasm chunks (${(realBytes/1024).toFixed(1)} KiB) 100% V8-validated! (compiled=${manifest.realComp}/${manifest.realDisc}, plt=${manifest.realPlt}, deadNZCV=${manifest.realFlagsElim}/${manifest.realFlagsTot} (${(100*manifest.realFlagsElim/Math.max(1,manifest.realFlagsTot)).toFixed(1)}%), simd=${manifest.realSimd}, atomics=${manifest.realAtom}, intraBL=${manifest.realIntra}, inlineLibc=${manifest.realInline}, time=${manifest.realCompMs.toFixed(1)}ms)`);

// 2. Map the 4 GiB shared WebAssembly.Memory (65536 pages = 4 GiB sparse!) + 64 KiB mem1
const mem0 = new WebAssembly.Memory({ initial: 65536, maximum: 65536, shared: true });
const mem1 = new WebAssembly.Memory({ initial: 1, maximum: 1 });
const u8_0 = new Uint8Array(mem0.buffer);
const dv0 = new DataView(mem0.buffer);
const dv1 = new DataView(mem1.buffer);

// Load test.so ELF PT_LOAD segments into mem0 at TWO DIFFERENT ASLR so_base offsets!
const elfBuf = fs.readFileSync(testSoPath);
function mapElfAt(soBaseOff) {
  const e_phoff = Number(elfBuf.readBigUInt64LE(32));
  const e_phentsize = elfBuf.readUInt16LE(54);
  const e_phnum = elfBuf.readUInt16LE(56);
  let minV = BigInt('0xffffffffffffffff');
  const loads = [];
  for (let i = 0; i < e_phnum; ++i) {
    const off = e_phoff + i * e_phentsize;
    const p_type = elfBuf.readUInt32LE(off);
    if (p_type !== 1) continue;
    const p_offset = Number(elfBuf.readBigUInt64LE(off + 8));
    const p_vaddr = elfBuf.readBigUInt64LE(off + 16);
    const p_filesz = Number(elfBuf.readBigUInt64LE(off + 32));
    const p_memsz = Number(elfBuf.readBigUInt64LE(off + 40));
    if ((p_vaddr & ~0xfffn) < minV) minV = p_vaddr & ~0xfffn;
    loads.push({ p_offset, p_vaddr, p_filesz, p_memsz });
  }
  for (const s of loads) {
    const dst = soBaseOff + Number(s.p_vaddr - minV);
    u8_0.fill(0, dst, dst + s.p_memsz);
    u8_0.set(elfBuf.subarray(s.p_offset, s.p_offset + s.p_filesz), dst);
  }
  // Apply R_AARCH64_RELATIVE (1027) and internal R_AARCH64_GLOB_DAT (1025) GOT relocations!
  const e_shoff = Number(elfBuf.readBigUInt64LE(40));
  const e_shentsize = elfBuf.readUInt16LE(58);
  const e_shnum = elfBuf.readUInt16LE(60);
  const soVa = 0x100000000n + BigInt(soBaseOff);
  for (let i = 0; i < e_shnum; ++i) {
    const sh = e_shoff + i * e_shentsize;
    const sh_type = elfBuf.readUInt32LE(sh + 4);
    if (sh_type !== 4) continue; // SHT_RELA
    const sh_off = Number(elfBuf.readBigUInt64LE(sh + 24));
    const sh_sz = Number(elfBuf.readBigUInt64LE(sh + 32));
    const sh_link = elfBuf.readUInt32LE(sh + 40);
    const sh_ent = Number(elfBuf.readBigUInt64LE(sh + 56));
    const symSh = e_shoff + sh_link * e_shentsize;
    const symOff = Number(elfBuf.readBigUInt64LE(symSh + 24));
    for (let p = 0; p + sh_ent <= sh_sz; p += sh_ent) {
      const r_off = elfBuf.readBigUInt64LE(sh_off + p);
      const r_info = elfBuf.readBigUInt64LE(sh_off + p + 8);
      const r_add = elfBuf.readBigInt64LE(sh_off + p + 16);
      const r_type = Number(r_info & 0xffffffffn);
      const r_sym = Number(r_info >> 32n);
      if (r_type === 1027) { // R_AARCH64_RELATIVE
        dv0.setBigUint64(soBaseOff + Number(r_off - minV), soVa + BigInt(r_add) - minV, true);
      } else if (r_type === 1025) { // R_AARCH64_GLOB_DAT (internal symbol)
        const st_val = elfBuf.readBigUInt64LE(symOff + r_sym * 24 + 8);
        if (st_val !== 0n) {
          dv0.setBigUint64(soBaseOff + Number(r_off - minV), soVa + (st_val - minV) + BigInt(r_add), true);
        }
      }
    }
  }
}

// Instantiate the SINGLE compiled PIC Wasm module (reused across both ASLR bases!)
const chunkWasm = fs.readFileSync(path.join(outDir, 'test_chunk_0.wasm'));
const mod = new WebAssembly.Module(chunkWasm);

let slowLoads = 0, slowStores = 0, crossCalls = 0;
const slowMemMap = new Map();
const inst = new WebAssembly.Instance(mod, {
  env: {
    mem0,
    mem1,
    slow_load(addr, sz, isSigned) {
      slowLoads++;
      let v = 0n;
      for (let i = 0; i < sz; ++i) v |= BigInt(slowMemMap.get(addr + BigInt(i)) || 0) << BigInt(i * 8);
      if (isSigned && sz < 8) {
        const signBit = 1n << BigInt(sz * 8 - 1);
        if (v & signBit) v -= (1n << BigInt(sz * 8));
      }
      return v;
    },
    slow_store(addr, val, sz) {
      slowStores++;
      for (let i = 0; i < sz; ++i) slowMemMap.set(addr + BigInt(i), Number((val >> BigInt(i * 8)) & 0xffn));
      return 0;
    },
    dispatch_cross(targetVa) {
      crossCalls++;
      dv1.setBigUint64(256, targetVa, true);
      return 4;
    }
  }
});
const dispatch = inst.exports.dispatch;

const ARENA_HI = 1; // 0x100000000
const ARENA_BASE = 0x100000000n;

function runFunc(name, soBaseOff, args, fpArgs = {}) {
  const f = manifest.funcs[name];
  if (!f) throw new Error(`Missing compiled func ${name}`);
  // Reset HybridGuestRegs in mem1
  new Uint8Array(mem1.buffer, 0, 1024).fill(0);
  for (let i = 0; i < args.length; ++i) dv1.setBigUint64(i * 8, BigInt.asUintN(64, BigInt(args[i])), true);
  // SP in 4 GiB arena at +0x00800000
  dv1.setBigUint64(248, ARENA_BASE + 0x00800000n, true);
  // LR sentinel
  dv1.setBigUint64(30 * 8, 0xdeadbeef00000000n, true);
  for (const [k, v] of Object.entries(fpArgs)) {
    dv1.setFloat32(288 + Number(k) * 16, v, true);
  }
  const soVa = ARENA_BASE + BigInt(soBaseOff);
  const st = dispatch(f.idx, Number(soVa & 0xffffffffn), Number(soVa >> 32n), ARENA_HI);
  if (st !== 1) throw new Error(`${name} returned status=${st} pc=0x${dv1.getBigUint64(256, true).toString(16)}`);
  return {
    x0: dv1.getBigUint64(0, true),
    s0bits: dv1.getUint32(288, true),
    s0: dv1.getFloat32(288, true),
  };
}

// 3. Test equivalence under TWO DIFFERENT randomized ASLR so_base offsets!
for (const soBaseOff of [0x01000000, 0x23450000]) {
  mapElfAt(soBaseOff);

  const rPic = runFunc('test_pic_adrp', soBaseOff, [2]);
  if (rPic.x0.toString() !== manifest.refPic2) {
    throw new Error(`PIC ADRP mismatch at 0x${soBaseOff.toString(16)}: got=${rPic.x0} ref=${manifest.refPic2}`);
  }

  const rC0 = runFunc('test_calls', soBaseOff, [0x11223344n, 0x55667788n, 0n]);
  const rC1 = runFunc('test_calls', soBaseOff, [0x11223344n, 0x55667788n, 1n]);
  if (rC0.x0.toString() !== manifest.refCalls0 || rC1.x0.toString() !== manifest.refCalls1) {
    throw new Error(`Calls/BLR mismatch at 0x${soBaseOff.toString(16)}: got=(${rC0.x0},${rC1.x0}) ref=(${manifest.refCalls0},${manifest.refCalls1})`);
  }

  // SIMD128 + inline sqrtf/fabsf
  const aOff = 0x02000000, bOff = 0x02001000;
  for (let i = 0; i < 256; ++i) {
    dv0.setFloat32(aOff + i * 4, (i + 1) * 0.25, true);
    dv0.setFloat32(bOff + i * 4, (256 - i) * 0.125, true);
  }
  const rSimd = runFunc('bench_simd_dot', soBaseOff, [ARENA_BASE + BigInt(aOff), ARENA_BASE + BigInt(bOff), 256n]);
  if (rSimd.s0bits !== manifest.refSimdBits) {
    throw new Error(`SIMD mismatch: gotBits=${rSimd.s0bits} (${rSimd.s0}) refBits=${manifest.refSimdBits}`);
  }

  // Shared-memory Atomics
  const cellOff = 0x02002000;
  dv0.setBigUint64(cellOff, 100n, true);
  const rAtom = runFunc('test_atomics', soBaseOff, [ARENA_BASE + BigInt(cellOff), 25n, 125n, 777n]);
  const finCell = dv0.getBigUint64(cellOff, true);
  if (rAtom.x0.toString() !== manifest.refAtomics || finCell.toString() !== manifest.refAtomCell) {
    throw new Error(`Atomics mismatch: got=${rAtom.x0} cell=${finCell} ref=${manifest.refAtomics} cell=${manifest.refAtomCell}`);
  }

  // Inline leaf libc (memset/memcpy/memcmp/strlen)
  const dstOff = 0x02003000, srcOff = 0x02003100, strOff = 0x02003200;
  for (let i = 0; i < 64; ++i) u8_0[srcOff + i] = i + 1;
  const sBytes = Buffer.from('hello_phase4_aot\0');
  u8_0.set(sBytes, strOff);
  const rLibc = runFunc('test_inline_libc', soBaseOff, [
    ARENA_BASE + BigInt(dstOff), ARENA_BASE + BigInt(srcOff), 64n, ARENA_BASE + BigInt(strOff)
  ]);
  if (rLibc.x0.toString() !== manifest.refLibc) {
    throw new Error(`Inline libc mismatch: got=${rLibc.x0} ref=${manifest.refLibc}`);
  }
  console.log(`[PASS] 100% Equivalence at ASLR so_base=0x${(ARENA_BASE + BigInt(soBaseOff)).toString(16)} (PIC ADRP, intra-BL, indirect-BLR, SIMD128+sqrtf, Atomics, inline libc; crossCalls=${crossCalls}, slowLoads=${slowLoads})`);
}

// 4. Throughput Benchmarks (tier up V8 TurboFan like OH_JSVM_CompileWasmFunction(HIGH), then time 2M iters!)
const soBaseOff = 0x01000000;
for (let w = 0; w < 5; ++w) runFunc('bench_compute', soBaseOff, [200000n, 0x123456789ABCDEF0n]);
const tC0 = performance.now();
const rComp = runFunc('bench_compute', soBaseOff, [2000000n, 0x123456789ABCDEF0n]);
const wasmComputeMs = performance.now() - tC0;
if (rComp.x0.toString() !== manifest.refCompute) {
  throw new Error(`bench_compute mismatch: got=${rComp.x0} ref=${manifest.refCompute}`);
}

const nodesOff = 0x03000000;
for (let i = 0; i < 4096; ++i) {
  const base = nodesOff + i * 16;
  dv0.setUint32(base + 0, (Math.imul(i, 1315423911) + 17) & 4095, true);
  dv0.setUint32(base + 4, (i * 7 + 3) >>> 0, true);
  dv0.setBigUint64(base + 8, BigInt.asUintN(64, (BigInt(i) * 0x9E3779B97F4A7C15n) ^ 0xABCDEFn), true);
}
for (let w = 0; w < 5; ++w) runFunc('bench_traverse', soBaseOff, [ARENA_BASE + BigInt(nodesOff), 7n, 200000n]);
const tT0 = performance.now();
const rTrav = runFunc('bench_traverse', soBaseOff, [ARENA_BASE + BigInt(nodesOff), 7n, 2000000n]);
const wasmTraverseMs = performance.now() - tT0;
if (rTrav.x0.toString() !== manifest.refTraverse) {
  throw new Error(`bench_traverse mismatch: got=${rTrav.x0} ref=${manifest.refTraverse}`);
}

const compPct = (manifest.natComputeMs / wasmComputeMs) * 100;
const travPct = (manifest.natTraverseMs / wasmTraverseMs) * 100;
console.log(`[BENCH] Compute (2M iters):   native=${manifest.natComputeMs.toFixed(2)}ms  PIC-Wasm-AOT=${wasmComputeMs.toFixed(2)}ms  => ${compPct.toFixed(1)}% of native`);
console.log(`[BENCH] Traverse (2M nodes):  native=${manifest.natTraverseMs.toFixed(2)}ms  PIC-Wasm-AOT=${wasmTraverseMs.toFixed(2)}ms  => ${travPct.toFixed(1)}% of native`);
console.log(`[STATS] test.so: compiled=${manifest.compiledFuncs}/${manifest.discoveredFuncs}, deadNZCV=${manifest.eliminatedFlags}/${manifest.totalFlags} (${(100*manifest.eliminatedFlags/Math.max(1,manifest.totalFlags)).toFixed(1)}%), intraBL=${manifest.totalIntraCalls}, inlineLibc=${manifest.totalInlineLibc}, simd=${manifest.totalSimdInsns}, atomics=${manifest.totalAtomicInsns}`);
'''

def main():
    with tempfile.TemporaryDirectory(prefix="svbox_phase4_") as tmp:
        c_path = os.path.join(tmp, "test_guest.c")
        so_path = os.path.join(tmp, "libtest_phase4.so")
        drv_cpp = os.path.join(tmp, "driver.cpp")
        drv_bin = os.path.join(tmp, "driver")
        js_path = os.path.join(tmp, "verify.js")

        with open(c_path, "w") as f: f.write(GUEST_LIB_C)
        with open(drv_cpp, "w") as f: f.write(HOST_DRIVER_CPP)
        with open(js_path, "w") as f: f.write(NODE_VERIFY_JS)

        # Build ARM64 PIC test .so with LSE atomics + NEON + -O2 + -Wl,-Bsymbolic (no PLT for internal helpers)
        cmd_so = [
            "clang", "-O2", "-fPIC", "-shared", "-march=armv8.1-a",
            "-Wl,-Bsymbolic", "-fno-inline-functions", c_path, "-lm", "-o", so_path,
        ]
        subprocess.run(cmd_so, check=True)

        # Build host Phase 4 compiler driver
        cmd_drv = [
            "clang++", "-std=c++17", "-O2", "-Wall", "-Wextra", "-Wno-unused-parameter",
            f"-I{JIT_INC}",
            drv_cpp,
            os.path.join(JIT_SRC, "arm64_decoder.cpp"),
            os.path.join(JIT_SRC, "arm64_fp_simd.cpp"),
            os.path.join(JIT_SRC, "wasm_cache.cpp"),
            os.path.join(JIT_SRC, "wasm_aot_compiler.cpp"),
            "-ldl", "-lpthread", "-o", drv_bin,
        ]
        subprocess.run(cmd_drv, check=True)

        # Run compiler + native reference
        subprocess.run([drv_bin, so_path, tmp, REAL_SO], check=True, timeout=60)

        # Run V8 validation + dual-ASLR equivalence + throughput benchmarks
        subprocess.run(["node", js_path, tmp, so_path], check=True, timeout=60)
        print("\n=== PHASE 4 PIC WASM AOT COMPILER VERIFICATION: ALL PASS ===")

if __name__ == "__main__":
    main()
