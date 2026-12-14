/* SPDX-License-Identifier: MIT */
/* Phase 4: Position-Independent (PIC) Whole-Library / Chunked Static Binary Recompiler.
 *
 * Compiles an entire ARM64 ELF64 .so (or decrypted plaintext memory snapshot) into
 * content-addressed, ASLR-independent Chunk Wasm32 Modules (256-512 functions/chunk):
 *   - 100% PIC: all ADRP/ADR/LDR-lit/BL/side-exit addresses resolved via runtime global $g_so_base
 *   - Content-addressed .wcache keys: SHA256(abi_ver || so_sha256 || chunk_id) -> 100% ASLR hit rate
 *   - Zero-exit intra-chunk BL (Wasm direct call), tail B, indirect BLR (binary tree + call_indirect)
 *   - Cross-chunk BL/BLR chained inside the same OH_JSVM Worker via host FuncDispatchTable
 *   - Inline leaf libc/libm (memcpy/memmove/memset/memcmp/strlen/strcmp/sqrt/fabs/floor/ceil/...)
 *   - 4 Offline Optimizations:
 *       1. Function-level SSA register promotion (dense Wasm local i64 / local v128)
 *       2. Iterative backward-liveness dead NZCV flag elimination
 *       3. Hardware SIMD128 (v128) + shared-memory Atomics (LDAR/STLR/LDADD/CAS/LDAXR/STLXR)
 *       4. Zero-subtraction 4 GiB aligned fast/slow memory access template (no function blacklisting)
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace arm64_jit {

constexpr uint32_t kWasmAotCompilerAbiVersion = 0x5049430Fu; // "PIC\x0f" (Wave 6e: scalar SIMD SCVTF/UCVTF/FCVTZS/FCVTZU Sd/Dd)

struct WasmAotCompileOptions {
    uint32_t regXOff = 0;               // HybridGuestRegs::x offset in mem1
    uint32_t regSpOff = 248;            // HybridGuestRegs::sp
    uint32_t regPcOff = 256;            // HybridGuestRegs::pc
    uint32_t regNzcvOff = 264;          // HybridGuestRegs::nzcv
    uint32_t pauseFlagOff = 276;        // HybridGuestRegs::pause_flag
    uint32_t regTpidrOff = 280;         // HybridGuestRegs::tpidr_el0
    uint32_t regVOff = 288;             // HybridGuestRegs::v[32][16]
    uint32_t statusOk = 1;              // kHybridStOk
    uint32_t statusUnsupported = 3;     // kHybridStUnsupported
    uint32_t statusPaused = 4;          // kHybridStNativeCall (clean side-exit / external call)
    uint32_t maxFuncsPerChunk = 384;    // 256..512 functions per Wasm Chunk Module
    uint32_t maxChunkArm64Bytes = 192u * 1024u; // Soft ARM64 byte budget per chunk (keeps .wcache <= ~6 MiB & <80ms load)
    uint32_t maxInsnsPerFunc = 4096;    // max ARM64 insns per compiled function
    uint32_t stepBudget = 0x03000000u;  // shared basic-block step budget per invocation (50.3M = 768 * 65536 backedges)
    bool isArtOat = false;              // true when compiling Android ART .odex/.oat ELF (enables x21 suspend-check & null-check guards)
    bool sharedMem0 = true;             // 4 GiB WebAssembly.Memory(shared: true)
    uint32_t mem0Pages = 65536;         // 65536 * 64 KiB = 4 GiB
    bool useSlowMemImports = true;      // env.slow_load / env.slow_store
    bool useCrossDispatchImport = true; // env.dispatch_cross(i64 targetVa) -> i32
    bool enableDeadNzcvElim = true;     // backward-liveness dead NZCV elimination
    bool enableSimd128 = true;          // 1:1 Wasm SIMD128 (v128) codegen
    bool enableAtomics = true;          // 1:1 Wasm shared Atomics codegen
    bool enableLeafLibcInline = true;   // inline memcpy/memset/memmove/strlen/libm
    bool allowStraightLine = true;      // compile whole library (not just loop-only functions)
    bool enableMem1StackWin = false;    // Stage 3: direct mem1[0x4000..0x6FFF] stack + mem1[0x8000..0x8FFF] TLS window
    uint32_t maxChunks = 0;             // 0 = unlimited; >0 caps chunk count for bounded precompile
    uint32_t hotChunkMaxFuncs = 512;    // Top-N hot functions aggregated into Chunk 0 (0 = disabled)
    uint32_t minFuncBytesForLargeLib = 0; // If >0 and discoveredFuncs > 65536, skip tiny leaf getters (<N bytes)
    std::vector<uint32_t> hotFuncRelOffs; // Runtime-profiled hot relOffs (priority order for Hot-Chunk 0)
};

enum class AotLeafLibcKind : uint8_t {
    kNone = 0,
    kMemcpy,
    kMemmove,
    kMemset,
    kMemcmp,
    kStrlen,
    kStrcmp,
    kFabs,
    kFabsf,
    kSqrt,
    kSqrtf,
    kFloor,
    kFloorf,
    kCeil,
    kCeilf,
    kTrunc,
    kTruncf,
    kRound,
    kRoundf,
    kFmin,
    kFminf,
    kFmax,
    kFmaxf,
};

struct AotFuncInfo {
    uint32_t relOff = 0;        // offset from .so load base (4-byte aligned)
    uint32_t byteSize = 0;      // byte length
    uint32_t chunkId = 0;       // owning chunk index
    uint32_t tableIdx = 0;      // Wasm table / dispatch index within chunk
    uint32_t insnCount = 0;
    uint32_t blockCount = 0;
    bool hasLoops = false;
    bool hasSimd = false;
    bool hasAtomics = false;
    bool hasIntraCalls = false;
    bool hasInlineLibc = false;
    bool hasSideExits = false;
    std::string name;
};

struct AotChunkResult {
    uint32_t chunkId = 0;
    std::string cacheKeyHex;    // SHA256(abi_ver || so_sha256 || chunk_id)
    uint32_t funcCount = 0;
    uint32_t extraFastLeafCount = 0; // Wave 4: parallel register-ABI fast-leaf functions in table 1
    uint32_t totalInsns = 0;
    uint32_t totalBlocks = 0;
    uint32_t flagsTotal = 0;
    uint32_t flagsEliminated = 0;
    uint32_t intraDirectCalls = 0;
    uint32_t indirectCalls = 0;
    uint32_t inlineLibcCalls = 0;
    uint32_t simdInsns = 0;
    uint32_t atomicInsns = 0;
    std::vector<AotFuncInfo> funcs;
    std::vector<uint8_t> wasmBytes;
};

struct AotLibraryResult {
    bool ok = false;
    std::string error;
    std::string soSha256Hex;       // 64-char SHA-256 of .so / snapshot executable content
    uint64_t execRangeLo = 0;      // min executable rel_off
    uint64_t execRangeHi = 0;      // max executable rel_off
    uint32_t discoveredFuncs = 0;  // total functions found (.eh_frame + symtab + BL scan)
    uint32_t compiledFuncs = 0;    // successfully compiled into PIC Wasm chunks
    uint32_t skippedFuncs = 0;
    uint32_t pltResolved = 0;      // PLT stubs resolved to inlineable leaf libc/libm
    uint32_t totalFlags = 0;
    uint32_t eliminatedFlags = 0;
    uint32_t totalSimdInsns = 0;
    uint32_t totalAtomicInsns = 0;
    uint32_t totalIntraCalls = 0;
    uint32_t totalInlineLibc = 0;
    std::vector<AotChunkResult> chunks;
};

// Compact serialized manifest (<so_sha256>.aotmeta) for < 1 ms startup mounting without re-parsing ELF.
struct AotLibraryMeta {
    uint32_t abiVersion = 0;
    std::string soSha256Hex;
    uint64_t execRangeLo = 0;
    uint64_t execRangeHi = 0;
    struct ChunkMeta {
        uint32_t chunkId = 0;
        std::string cacheKeyHex;
        uint32_t wasmSize = 0;
        uint32_t funcCount = 0;
    uint32_t extraFastLeafCount = 0; // Wave 4: parallel register-ABI fast-leaf functions in table 1
    };
    struct FuncEntry {
        uint32_t relOff = 0;
        uint32_t byteSize = 0;
        uint32_t chunkId = 0;
        uint32_t tableIdx = 0;
    };
    std::vector<ChunkMeta> chunks;
    std::vector<FuncEntry> funcs; // sorted by relOff
};

// Compile an entire ARM64 ELF64 .so (from memory bytes) into PIC chunked Wasm modules.
AotLibraryResult compileElfToPicWasmChunks(const uint8_t* elfData,
                                           size_t elfSize,
                                           const WasmAotCompileOptions& opts = {});

// Compile a raw decrypted ARM64 code buffer (Timing B unpacked snapshot or unit-test buffer)
// with explicit function ranges [(relOff, byteSize), ...] (or auto-discovered if empty).
AotLibraryResult compileRawCodeToPicWasmChunks(
    const uint8_t* codeData,
    size_t codeSize,
    uint32_t baseRelOff,
    const std::vector<std::pair<uint32_t, uint32_t>>& funcRanges,
    const std::unordered_map<uint32_t, AotLeafLibcKind>& pltMap,
    const WasmAotCompileOptions& opts = {});

// Extract exact (relOff, byteSize) function table from a live in-memory AArch64 ELF64 image
// mapped at elfMemBase (soBase in guest mem0), parsing PT_GNU_EH_FRAME (.eh_frame_hdr + .eh_frame)
// without requiring section headers. Captures C# virtual methods / delegates invoked via BLR!
bool extractInMemoryElfFuncRanges(const uint8_t* elfMemBase,
                                  size_t elfMemSpan,
                                  uint32_t execRelLo,
                                  uint32_t execRelHi,
                                  std::vector<std::pair<uint32_t, uint32_t>>& outFuncRanges);

// Compute deterministic content hash for an ELF64 .so executable segments (or raw code image)
// matching compileElfToPicWasmChunks() so runtime loader can look up .aotmeta in O(1).
std::string computeElfContentSha256(const uint8_t* elfData, size_t elfSize);

// Serialize / deserialize .aotmeta manifest.
std::vector<uint8_t> serializeAotLibraryMeta(const AotLibraryResult& lib);
bool deserializeAotLibraryMeta(const uint8_t* data, size_t len, AotLibraryMeta& out);

// Resolve a C/C++ symbol name (e.g. "memcpy", "__memcpy_chk", "sqrtf") to an inlineable leaf kind.
AotLeafLibcKind matchInlineLeafLibc(const char* symName);

} // namespace arm64_jit
