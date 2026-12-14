/* SPDX-License-Identifier: MIT */
#include "arm64_jit_core/wasm_aot_compiler.h"
#include "arm64_jit_core/arm64_decoder.h"
#include "arm64_jit_core/wasm_cache.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <elf.h>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace arm64_jit {

namespace {

// =============================================================================
// Low-level Wasm binary builder (Core + Multi-Memory + Bulk + SIMD128 + Atomics)
// =============================================================================
struct WasmBuf {
    std::vector<uint8_t> b;

    void u8(uint8_t v) { b.push_back(v); }
    void u32(uint32_t v) {
        do {
            uint8_t c = static_cast<uint8_t>(v & 0x7Fu);
            v >>= 7;
            if (v) c |= 0x80u;
            b.push_back(c);
        } while (v);
    }
    void s64(int64_t v) {
        bool more = true;
        while (more) {
            uint8_t c = static_cast<uint8_t>(v & 0x7F);
            v >>= 7;
            if ((v == 0 && (c & 0x40) == 0) || (v == -1 && (c & 0x40) != 0)) {
                more = false;
            } else {
                c |= 0x80u;
            }
            b.push_back(c);
        }
    }
    void f32Const(float v) {
        u8(0x43);
        uint8_t raw[4];
        std::memcpy(raw, &v, 4);
        b.insert(b.end(), raw, raw + 4);
    }
    void f64Const(double v) {
        u8(0x44);
        uint8_t raw[8];
        std::memcpy(raw, &v, 8);
        b.insert(b.end(), raw, raw + 8);
    }
    void v128ConstZero() {
        u8(0xFD); u32(0x0C);
        for (int i = 0; i < 16; ++i) u8(0);
    }
    void v128ConstBytes(const uint8_t bytes[16]) {
        u8(0xFD); u32(0x0C);
        b.insert(b.end(), bytes, bytes + 16);
    }
    void str(const char* s) {
        size_t n = std::strlen(s);
        u32(static_cast<uint32_t>(n));
        for (size_t i = 0; i < n; ++i) b.push_back(static_cast<uint8_t>(s[i]));
    }
    void section(uint8_t id, const WasmBuf& body) {
        u8(id);
        u32(static_cast<uint32_t>(body.b.size()));
        b.insert(b.end(), body.b.begin(), body.b.end());
    }

    void i32Const(int32_t v) { u8(0x41); s64(v); }
    void i64Const(int64_t v) { u8(0x42); s64(v); }
    void localGet(uint32_t idx) { u8(0x20); u32(idx); }
    void localSet(uint32_t idx) { u8(0x21); u32(idx); }
    void localTee(uint32_t idx) { u8(0x22); u32(idx); }
    void globalGet(uint32_t idx) { u8(0x23); u32(idx); }
    void globalSet(uint32_t idx) { u8(0x24); u32(idx); }
    void call(uint32_t fnIdx) { u8(0x10); u32(fnIdx); }
    void callIndirect(uint32_t typeIdx, uint32_t tableIdx = 0) {
        u8(0x11); u32(typeIdx); u32(tableIdx);
    }

    // Memory 1 (HybridGuestRegs + Stage 3 12 KiB direct stack window @0x4000 + 4 KiB TLS @0x8000, memidx=1)
    void loadMem1I64(uint32_t off)  { u8(0x29); u8(0x43); u8(0x01); u32(off); }
    void storeMem1I64(uint32_t off) { u8(0x37); u8(0x43); u8(0x01); u32(off); }
    void loadMem1I32(uint32_t off)  { u8(0x28); u8(0x42); u8(0x01); u32(off); }
    void storeMem1I32(uint32_t off) { u8(0x36); u8(0x42); u8(0x01); u32(off); }
    void loadMem1F32(uint32_t off)  { u8(0x2A); u8(0x42); u8(0x01); u32(off); }
    void loadMem1F64(uint32_t off)  { u8(0x2B); u8(0x43); u8(0x01); u32(off); }
    void loadMem1V128(uint32_t off) { u8(0xFD); u32(0x00); u8(0x44); u8(0x01); u32(off); }
    void storeMem1V128(uint32_t off){ u8(0xFD); u32(0x0B); u8(0x44); u8(0x01); u32(off); }
    // Unaligned (align=0, memidx=1) typed loads/stores for direct mem1 stack/TLS window:
    void loadMem1IntU(uint8_t sz, bool isSigned, uint32_t off) {
        if (sz == 1)      { u8(isSigned ? 0x30 : 0x31); u8(0x40); u8(0x01); u32(off); }
        else if (sz == 2) { u8(isSigned ? 0x32 : 0x33); u8(0x40); u8(0x01); u32(off); }
        else if (sz == 4) { u8(isSigned ? 0x34 : 0x35); u8(0x40); u8(0x01); u32(off); }
        else              { u8(0x29);                   u8(0x40); u8(0x01); u32(off); }
    }
    void storeMem1IntU(uint8_t sz, uint32_t off) {
        if (sz == 1)      { u8(0x3C); u8(0x40); u8(0x01); u32(off); }
        else if (sz == 2) { u8(0x3D); u8(0x40); u8(0x01); u32(off); }
        else if (sz == 4) { u8(0x3E); u8(0x40); u8(0x01); u32(off); }
        else              { u8(0x37); u8(0x40); u8(0x01); u32(off); }
    }
    void loadMem1F32U(uint32_t off)  { u8(0x2A); u8(0x40); u8(0x01); u32(off); }
    void storeMem1F32U(uint32_t off) { u8(0x38); u8(0x40); u8(0x01); u32(off); }
    void loadMem1F64U(uint32_t off)  { u8(0x2B); u8(0x40); u8(0x01); u32(off); }
    void storeMem1F64U(uint32_t off) { u8(0x39); u8(0x40); u8(0x01); u32(off); }
    void loadMem1V128U(uint32_t off) { u8(0xFD); u32(0x00); u8(0x40); u8(0x01); u32(off); }
    void storeMem1V128U(uint32_t off){ u8(0xFD); u32(0x0B); u8(0x40); u8(0x01); u32(off); }

    // Memory 2 (Static flat direct-mapped BLR hash table, memidx=2)
    void loadMem2I64(uint32_t off)  { u8(0x29); u8(0x43); u8(0x02); u32(off); }

    // Memory 0 (4 GiB shared guest arena, memidx=0)
    void loadMem0V128()              { u8(0xFD); u32(0x00); u8(0x00); u8(0x00); }
    void storeMem0V128()             { u8(0xFD); u32(0x0B); u8(0x00); u8(0x00); }
    void loadMem0V128Off(uint32_t o) { u8(0xFD); u32(0x00); u8(0x00); u32(o); }
    void storeMem0V128Off(uint32_t o){ u8(0xFD); u32(0x0B); u8(0x00); u32(o); }
    void loadMem0F32Off(uint32_t o)  { u8(0x2A); u8(0x00); u32(o); }
    void storeMem0F32Off(uint32_t o) { u8(0x38); u8(0x00); u32(o); }
    void loadMem0F64Off(uint32_t o)  { u8(0x2B); u8(0x00); u32(o); }
    void storeMem0F64Off(uint32_t o) { u8(0x39); u8(0x00); u32(o); }

    // SIMD128 prefix helper
    void simd(uint32_t op) { u8(0xFD); u32(op); }
    void simdLane(uint32_t op, uint8_t lane) { u8(0xFD); u32(op); u8(lane); }
    void simdShuffle(const uint8_t lanes[16]) {
        u8(0xFD); u32(0x0D);
        b.insert(b.end(), lanes, lanes + 16);
    }

    // Atomics prefix helper (on mem0, natural alignment!)
    void atomicMem0(uint32_t op, uint8_t alignPow2) {
        u8(0xFE); u32(op); u8(alignPow2); u8(0x00);
    }
    void atomicFence() { u8(0xFE); u32(0x03); u8(0x00); }

    // Bulk memory on mem0
    void memoryCopy0() { u8(0xFC); u32(0x0A); u8(0x00); u8(0x00); }
    void memoryFill0() { u8(0xFC); u32(0x0B); u8(0x00); }
};

// Module-wide fixed global indices
constexpr uint32_t kGlobSoBase    = 0; // (mut i64) runtime .so base VA
constexpr uint32_t kGlobArenaHi32 = 1; // (mut i32) (arena_guest_base >> 32)
constexpr uint32_t kGlobBudget    = 2; // (mut i32) shared basic-block step budget

// Module-wide fixed type indices
constexpr uint32_t kTypeFnVoidI32     = 0; // () -> i32  (all compiled AOT funcs + libc helpers)
constexpr uint32_t kTypeDispatch      = 1; // (i32, i32, i32, i32) -> i32  (exported dispatch)
constexpr uint32_t kTypeResolveLocal  = 2; // (i32) -> i32
constexpr uint32_t kTypeSlowLoad      = 3; // (i64, i32, i32) -> i64
constexpr uint32_t kTypeSlowStore     = 4; // (i64, i64, i32) -> i32
constexpr uint32_t kTypeDispatchCross = 5; // (i64) -> i32
constexpr uint32_t kTypeFastLeaf       = 6; // (i64, i64, i64, i64) -> i64 (zero-mem1 fast leaf ABI)
constexpr uint32_t kTypeFastLeafSwitch = 7; // (i64, i64, i64, i64, i32) -> i64 (Wave 6a direct-call switch)

struct ChunkLayout {
    uint32_t fnSlowLoad = ~0u;
    uint32_t fnSlowStore = ~0u;
    uint32_t fnDispatchCross = ~0u;
    uint32_t numImports = 0;

    uint32_t fnResolveLocal = 0;
    uint32_t fnMemcpy = 0;
    uint32_t fnMemmove = 0;
    uint32_t fnMemset = 0;
    uint32_t fnMemcmp = 0;
    uint32_t fnStrlen = 0;
    uint32_t fnStrcmp = 0;
    uint32_t fnExportDispatch = 0;
    uint32_t fnSlowIndirect = 0;     // out-of-line slow BLR fallback (keeps hot BLR loops tiny!)
    uint32_t fnFastLeafSwitch = ~0u; // optional direct-call switch when 1 <= numFastLeafs <= 24
    uint32_t fnUserBase = 0; // first compiled ARM64 function index

    // Wave 4/6: Fast-Leaf register-ABI table 1 + static mem2 direct-mapped hash table
    uint32_t numFastLeafs = 0;        // table indices [0 .. numFastLeafs-1]
    uint32_t fastLeafReadArgMask = 0; // subset of 0x0F (x0..x3) read by fast-leafs
    uint32_t fastLeafClobberMask = 0; // union of (writeGpr & ~1u) across fast-leafs
    bool     hasMem2Hash = false;
    uint8_t  mem2HashMode = 0;        // 0 = mul-hash, 1 = direct (rel32 & byteMask), 2 = ((rel32<<1) & byteMask)
    uint32_t mem2HashShiftBits = 0;   // M = 1 << mem2HashShiftBits (128..2048)
    uint32_t mem2HashMult = 0;
    uint32_t mem2HashByteMask = 0;    // (M - 1) << 3 for mode 1/2 (zero-multiply 1-insn hash!)
};

// =============================================================================
// Dense per-function register promotion layout (Opt 1)
// =============================================================================
struct FuncRegLayout {
    static constexpr uint32_t kLocBbIdx     = 0;
    static constexpr uint32_t kLocNzcv      = 1;
    static constexpr uint32_t kLocTmpI32    = 2;
    static constexpr uint32_t kLocBudget    = 3; // register-pinned step budget (i32)
    static constexpr uint32_t kLocArenaHi   = 4; // register-pinned arena_hi32 (i32)
    static constexpr uint32_t kLocFusedCond = 5; // fused CMP/SUBS/ADDS/ANDS -> B.cc/CSEL bool (i32)
    static constexpr uint32_t kLocSpan0     = 6; // cached coalesced span base lo32 #0..#3 (i32)
    static constexpr uint32_t kLocSpan1     = 7;
    static constexpr uint32_t kLocSpan2     = 8;
    static constexpr uint32_t kLocSpan3     = 9;
    static constexpr uint32_t kLocBailPc     = 10; // shared cold bailout relOff (i32)
    static constexpr uint32_t kLocSpWinSize  = 11; // Stage 3: mem1 direct stack window byte size (i32)
    static constexpr uint32_t kLocA          = 12;
    static constexpr uint32_t kLocB          = 13;
    static constexpr uint32_t kLocR          = 14;
    static constexpr uint32_t kLocExclAddr   = 15;
    static constexpr uint32_t kLocExclVal    = 16;
    static constexpr uint32_t kLocSoBase     = 17; // register-pinned g_so_base (i64)
    static constexpr uint32_t kLocArenaBase  = 18; // register-pinned (u64)g_arena_hi32 << 32 (i64)
    static constexpr uint32_t kLocSpWinBase  = 19; // Stage 3: mem1 direct stack window base VA (i64)
    static constexpr uint32_t kLocTlsWinBase = 20; // Stage 3: mem1 direct TLS window base VA (i64)
    static constexpr uint32_t kLocWinOff     = 21; // Stage 3: scratch window offset (i64)
    static constexpr uint32_t kLocTmpF32     = 22;
    static constexpr uint32_t kLocTmpF64     = 23;
    static constexpr uint32_t kLocTmpV       = 24;
    static constexpr uint32_t kFixedLocals   = 25;

    uint32_t readGprMask = 0;
    uint32_t writeGprMask = 0;
    uint32_t usedGprMask = 0;
    uint32_t readVecMask = 0;
    uint32_t writeVecMask = 0;
    uint32_t usedVecMask = 0;
    uint32_t nonScalarF32VecMask = 0;
    uint32_t scalarF32VecMask = 0;
    uint32_t nonScalarF64VecMask = 0;
    uint32_t scalarF64VecMask = 0;
    uint32_t calleeSaveDMask = 0;
    bool usesSp = false;
    bool writesSp = false;
    bool readsNzcv = false;
    bool writesNzcv = false;

    uint32_t gprLocal[31]{};
    uint32_t spLocalIdx = ~0u;
    uint32_t vecLocal[32]{};
    uint32_t numDynI64 = 0;
    uint32_t numDynF32 = 0;
    uint32_t numDynF64 = 0;
    uint32_t numDynV128 = 0;

    bool isScalarF32(uint32_t v) const {
        return v < 32u && ((scalarF32VecMask & (1u << v)) != 0u);
    }
    bool isScalarF64(uint32_t v) const {
        return v < 32u && ((scalarF64VecMask & (1u << v)) != 0u);
    }

    void finalize() {
        usedGprMask = readGprMask | writeGprMask;
        usedVecMask = readVecMask | writeVecMask;
        scalarF32VecMask = usedVecMask & ~nonScalarF32VecMask;
        scalarF64VecMask = (usedVecMask & ~scalarF32VecMask) & ~nonScalarF64VecMask;
        uint32_t nextIdx = kFixedLocals;
        numDynI64 = 0;
        for (uint32_t r = 0; r < 31; ++r) {
            if (usedGprMask & (1u << r)) {
                gprLocal[r] = nextIdx++;
                numDynI64++;
            } else {
                gprLocal[r] = ~0u;
            }
        }
        if (usesSp || writesSp) {
            usesSp = true;
            spLocalIdx = nextIdx++;
            numDynI64++;
        } else {
            spLocalIdx = ~0u;
        }
        numDynF32 = 0;
        for (uint32_t v = 0; v < 32; ++v) {
            if (scalarF32VecMask & (1u << v)) {
                vecLocal[v] = nextIdx++;
                numDynF32++;
            } else {
                vecLocal[v] = ~0u;
            }
        }
        numDynF64 = 0;
        for (uint32_t v = 0; v < 32; ++v) {
            if (scalarF64VecMask & (1u << v)) {
                vecLocal[v] = nextIdx++;
                numDynF64++;
            }
        }
        numDynV128 = 0;
        for (uint32_t v = 0; v < 32; ++v) {
            if ((usedVecMask & ~(scalarF32VecMask | scalarF64VecMask)) & (1u << v)) {
                vecLocal[v] = nextIdx++;
                numDynV128++;
            }
        }
    }

    void emitLocalDecls(WasmBuf& fn) const {
        uint32_t groups = 5 + (numDynI64 > 0 ? 1 : 0) + (numDynF32 > 0 ? 1 : 0) +
                          (numDynF64 > 0 ? 1 : 0) + (numDynV128 > 0 ? 1 : 0);
        fn.u32(groups);
        fn.u32(12); fn.u8(0x7F);                 // 0..11: bbIdx, nzcv, tmpI32, budget, arenaHi, fusedCond, span0..3, bailPc, spWinSize
        fn.u32(10); fn.u8(0x7E);                 // 12..21: tmpA, tmpB, tmpR, exclAddr, exclVal, soBase, arenaBase, spWinBase, tlsWinBase, winOff
        fn.u32(1); fn.u8(0x7D);                  // 22: f32
        fn.u32(1); fn.u8(0x7C);                  // 23: f64
        fn.u32(1); fn.u8(0x7B);                  // 24: v128
        if (numDynI64 > 0)  { fn.u32(numDynI64);  fn.u8(0x7E); }
        if (numDynF32 > 0)  { fn.u32(numDynF32);  fn.u8(0x7D); }
        if (numDynF64 > 0)  { fn.u32(numDynF64);  fn.u8(0x7C); }
        if (numDynV128 > 0) { fn.u32(numDynV128); fn.u8(0x7B); }
    }
};

// =============================================================================
// Helper emitters for promoted GPR/VEC/Flags/Shifts/Memory
// =============================================================================
inline uint32_t bits32(uint32_t v, int hi, int lo) {
    return (v >> lo) & ((1u << (hi - lo + 1)) - 1u);
}

inline void emitGetX(WasmBuf& c, const FuncRegLayout& rl, uint8_t reg, bool useSp) {
    if (reg == 31) {
        if (useSp) c.localGet(rl.spLocalIdx);
        else c.i64Const(0);
        return;
    }
    c.localGet(rl.gprLocal[reg]);
}

inline void emitSetXFromTop(WasmBuf& c, const FuncRegLayout& rl, uint8_t reg, bool is64, bool useSp) {
    if (reg == 31 && !useSp) {
        c.u8(0x1A); // drop
        return;
    }
    if (!is64 && reg != 31) {
        c.i64Const(0xFFFFFFFFLL);
        c.u8(0x83);
    }
    if (reg == 31) c.localSet(rl.spLocalIdx);
    else c.localSet(rl.gprLocal[reg]);
}

void emitLoadUsedRegs(WasmBuf& c, const WasmAotCompileOptions& opts, const FuncRegLayout& rl) {
    for (uint32_t r = 0; r < 31; ++r) {
        if (rl.usedGprMask & (1u << r)) {
            c.i32Const(0);
            c.loadMem1I64(opts.regXOff + r * 8u);
            c.localSet(rl.gprLocal[r]);
        }
    }
    if (rl.usesSp) {
        c.i32Const(0);
        c.loadMem1I64(opts.regSpOff);
        c.localSet(rl.spLocalIdx);
    }
    if (rl.readsNzcv || rl.writesNzcv) {
        c.i32Const(0);
        c.loadMem1I32(opts.regNzcvOff);
        c.localSet(FuncRegLayout::kLocNzcv);
    }
    for (uint32_t v = 0; v < 32; ++v) {
        if (rl.usedVecMask & (1u << v)) {
            c.i32Const(0);
            if (rl.isScalarF32(v)) {
                c.loadMem1F32(opts.regVOff + v * 16u);
            } else if (rl.isScalarF64(v)) {
                c.loadMem1F64(opts.regVOff + v * 16u);
            } else {
                c.loadMem1V128(opts.regVOff + v * 16u);
            }
            c.localSet(rl.vecLocal[v]);
        }
    }
}

void emitFlushRegs(WasmBuf& c, const WasmAotCompileOptions& opts, const FuncRegLayout& rl,
                   bool flushAllUsed = false, uint32_t skipVecMask = 0u) {
    uint32_t gm = flushAllUsed ? rl.usedGprMask : rl.writeGprMask;
    uint32_t vm = (flushAllUsed ? rl.usedVecMask : rl.writeVecMask) & ~skipVecMask;
    for (uint32_t r = 0; r < 31; ++r) {
        if (gm & (1u << r)) {
            c.i32Const(0);
            c.localGet(rl.gprLocal[r]);
            c.storeMem1I64(opts.regXOff + r * 8u);
        }
    }
    if (rl.writesSp || (flushAllUsed && rl.usesSp)) {
        c.i32Const(0);
        c.localGet(rl.spLocalIdx);
        c.storeMem1I64(opts.regSpOff);
    }
    if (rl.writesNzcv || (flushAllUsed && rl.readsNzcv)) {
        c.i32Const(0);
        c.localGet(FuncRegLayout::kLocNzcv);
        c.storeMem1I32(opts.regNzcvOff);
    }
    for (uint32_t v = 0; v < 32; ++v) {
        if (vm & (1u << v)) {
            if (rl.isScalarF32(v)) {
                // Only flush written scalar S regs (preserves upper 96 bits for read-only S regs!)
                if (rl.writeVecMask & (1u << v)) {
                    c.i32Const(0);
                    c.v128ConstZero();
                    c.localGet(rl.vecLocal[v]);
                    c.simdLane(0x20, 0); // f32x4.replace_lane 0 (zero-extends upper 96 bits per ARM64)
                    c.storeMem1V128(opts.regVOff + v * 16u);
                }
            } else if (rl.isScalarF64(v)) {
                // Only flush written scalar D regs (preserves upper 64 bits for read-only D regs!)
                if (rl.writeVecMask & (1u << v)) {
                    c.i32Const(0);
                    c.v128ConstZero();
                    c.localGet(rl.vecLocal[v]);
                    c.simdLane(0x22, 0); // f64x2.replace_lane 0 (zero-extends upper 64 bits per ARM64)
                    c.storeMem1V128(opts.regVOff + v * 16u);
                }
            } else {
                c.i32Const(0);
                c.localGet(rl.vecLocal[v]);
                c.storeMem1V128(opts.regVOff + v * 16u);
            }
        }
    }
}

void emitPicAddr(WasmBuf& c, int64_t relOff) {
    c.globalGet(kGlobSoBase);
    if (relOff != 0) {
        c.i64Const(relOff);
        c.u8(0x7C); // i64.add
    }
}

void emitBailoutReturn(WasmBuf& c, const WasmAotCompileOptions& opts, const FuncRegLayout& rl,
                       uint32_t exitRelOff, uint32_t status) {
    emitFlushRegs(c, opts, rl, false);
    c.i32Const(0);
    emitPicAddr(c, static_cast<int64_t>(static_cast<int32_t>(exitRelOff)));
    c.storeMem1I64(opts.regPcOff);
    c.i32Const(static_cast<int32_t>(status));
    c.u8(0x0F); // return
}

// Wave 6a: Tiny 7-byte branch to function-level shared cold bailout block $bail (eliminates 90%+ flush bloat!)
inline void emitFastBail(WasmBuf& c, const WasmAotCompileOptions& opts, const FuncRegLayout& rl,
                         uint32_t exitRelOff, uint32_t bailDepth) {
    if (bailDepth != ~0u) {
        c.i32Const(static_cast<int32_t>(exitRelOff));
        c.localSet(FuncRegLayout::kLocBailPc);
        c.u8(0x0C); c.u32(bailDepth); // br $bail
    } else {
        emitBailoutReturn(c, opts, rl, exitRelOff, opts.statusPaused);
    }
}

void emitSetLogicFlags(WasmBuf& c, bool is64, uint32_t locR) {
    c.localGet(locR);
    if (!is64) { c.i64Const(0xFFFFFFFFLL); c.u8(0x83); }
    c.i64Const(is64 ? 63 : 31);
    c.u8(0x88); c.u8(0xA7); c.i32Const(31); c.u8(0x74); // N

    c.localGet(locR);
    if (!is64) { c.i64Const(0xFFFFFFFFLL); c.u8(0x83); }
    c.u8(0x50); c.i32Const(30); c.u8(0x74); // Z

    c.u8(0x72);
    c.localSet(FuncRegLayout::kLocNzcv);
}

void emitSetAddFlags(WasmBuf& c, bool is64, uint32_t locA, uint32_t locB, uint32_t locR) {
    if (!is64) {
        c.localGet(locA); c.i64Const(0xFFFFFFFFLL); c.u8(0x83); c.localSet(locA);
        c.localGet(locB); c.i64Const(0xFFFFFFFFLL); c.u8(0x83); c.localSet(locB);
        c.localGet(locR); c.i64Const(0xFFFFFFFFLL); c.u8(0x83); c.localSet(locR);
    }
    const int signShift = is64 ? 63 : 31;
    c.localGet(locR); c.i64Const(signShift); c.u8(0x88); c.u8(0xA7); c.i32Const(31); c.u8(0x74);
    c.localGet(locR); c.u8(0x50); c.i32Const(30); c.u8(0x74); c.u8(0x72);
    if (!is64) {
        c.localGet(locA); c.localGet(locB); c.u8(0x7C);
        c.i64Const(32); c.u8(0x88); c.u8(0xA7); c.i32Const(1); c.u8(0x71);
    } else {
        c.localGet(locR); c.localGet(locA); c.u8(0x54); // i64.lt_u
    }
    c.i32Const(29); c.u8(0x74); c.u8(0x72);
    c.localGet(locA); c.localGet(locR); c.u8(0x85);
    c.localGet(locB); c.localGet(locR); c.u8(0x85);
    c.u8(0x83); c.i64Const(signShift); c.u8(0x88); c.u8(0xA7); c.i32Const(1); c.u8(0x71);
    c.i32Const(28); c.u8(0x74); c.u8(0x72);
    c.localSet(FuncRegLayout::kLocNzcv);
}

void emitSetSubFlags(WasmBuf& c, bool is64, uint32_t locA, uint32_t locB, uint32_t locR) {
    if (!is64) {
        c.localGet(locA); c.i64Const(0xFFFFFFFFLL); c.u8(0x83); c.localSet(locA);
        c.localGet(locB); c.i64Const(0xFFFFFFFFLL); c.u8(0x83); c.localSet(locB);
        c.localGet(locR); c.i64Const(0xFFFFFFFFLL); c.u8(0x83); c.localSet(locR);
    }
    const int signShift = is64 ? 63 : 31;
    c.localGet(locR); c.i64Const(signShift); c.u8(0x88); c.u8(0xA7); c.i32Const(31); c.u8(0x74);
    c.localGet(locR); c.u8(0x50); c.i32Const(30); c.u8(0x74); c.u8(0x72);
    c.localGet(locA); c.localGet(locB); c.u8(0x5A); // i64.ge_u
    c.i32Const(29); c.u8(0x74); c.u8(0x72);
    c.localGet(locA); c.localGet(locB); c.u8(0x85);
    c.localGet(locA); c.localGet(locR); c.u8(0x85);
    c.u8(0x83); c.i64Const(signShift); c.u8(0x88); c.u8(0xA7); c.i32Const(1); c.u8(0x71);
    c.i32Const(28); c.u8(0x74); c.u8(0x72);
    c.localSet(FuncRegLayout::kLocNzcv);
}

void emitCondCheck(WasmBuf& c, uint8_t cond) {
    const uint32_t locNzcv = FuncRegLayout::kLocNzcv;
    const uint8_t base = cond & 0xEu;
    if (base == 0xEu) { c.i32Const(1); return; }
    switch (base) {
        case 0x0u: c.localGet(locNzcv); c.i32Const(30); c.u8(0x76); c.i32Const(1); c.u8(0x71); break;
        case 0x2u: c.localGet(locNzcv); c.i32Const(29); c.u8(0x76); c.i32Const(1); c.u8(0x71); break;
        case 0x4u: c.localGet(locNzcv); c.i32Const(31); c.u8(0x76); c.i32Const(1); c.u8(0x71); break;
        case 0x6u: c.localGet(locNzcv); c.i32Const(28); c.u8(0x76); c.i32Const(1); c.u8(0x71); break;
        case 0x8u:
            c.localGet(locNzcv); c.i32Const(29); c.u8(0x76); c.i32Const(1); c.u8(0x71);
            c.localGet(locNzcv); c.i32Const(30); c.u8(0x76); c.i32Const(1); c.u8(0x71); c.u8(0x45);
            c.u8(0x71);
            break;
        case 0xAu:
            c.localGet(locNzcv); c.i32Const(31); c.u8(0x76); c.i32Const(1); c.u8(0x71);
            c.localGet(locNzcv); c.i32Const(28); c.u8(0x76); c.i32Const(1); c.u8(0x71);
            c.u8(0x46);
            break;
        case 0xCu:
            c.localGet(locNzcv); c.i32Const(30); c.u8(0x76); c.i32Const(1); c.u8(0x71); c.u8(0x45);
            c.localGet(locNzcv); c.i32Const(31); c.u8(0x76); c.i32Const(1); c.u8(0x71);
            c.localGet(locNzcv); c.i32Const(28); c.u8(0x76); c.i32Const(1); c.u8(0x71);
            c.u8(0x46); c.u8(0x71);
            break;
    }
    if (cond & 1u) c.u8(0x45);
}

void emitShiftVal(WasmBuf& c, bool is64, uint8_t shiftType, uint8_t shiftAmt) {
    if (!is64) { c.i64Const(0xFFFFFFFFLL); c.u8(0x83); }
    if (shiftAmt == 0) return;
    if (shiftType == 0) {
        c.i64Const(shiftAmt); c.u8(0x86);
        if (!is64) { c.i64Const(0xFFFFFFFFLL); c.u8(0x83); }
    } else if (shiftType == 1) {
        c.i64Const(shiftAmt); c.u8(0x88);
    } else if (shiftType == 2) {
        if (!is64) {
            c.i64Const(32); c.u8(0x86);
            c.i64Const(32 + shiftAmt); c.u8(0x87);
            c.i64Const(0xFFFFFFFFLL); c.u8(0x83);
        } else {
            c.i64Const(shiftAmt); c.u8(0x87);
        }
    } else {
        if (!is64) {
            c.u8(0xA7); c.i32Const(shiftAmt); c.u8(0x78); c.u8(0xAD);
        } else {
            c.i64Const(shiftAmt); c.u8(0x8A);
        }
    }
}

void emitExtendVal(WasmBuf& c, uint8_t extType, uint8_t shiftAmt) {
    switch (extType) {
        case 0: c.i64Const(0xFFLL); c.u8(0x83); break;
        case 1: c.i64Const(0xFFFFLL); c.u8(0x83); break;
        case 2: c.i64Const(0xFFFFFFFFLL); c.u8(0x83); break;
        case 3: break;
        case 4: c.i64Const(56); c.u8(0x86); c.i64Const(56); c.u8(0x87); break;
        case 5: c.i64Const(48); c.u8(0x86); c.i64Const(48); c.u8(0x87); break;
        case 6: c.i64Const(32); c.u8(0x86); c.i64Const(32); c.u8(0x87); break;
        case 7: break;
    }
    if (shiftAmt > 0) { c.i64Const(shiftAmt); c.u8(0x86); }
}

// =============================================================================
// Opt 4: 4 GiB Aligned Zero-Subtraction Fast/Slow Memory Template (Wave 6a 1-Compare!)
// Fast path: ((addr - $locArenaBase - guardMin) <_u (4GiB - guardMin)) -> direct mem0
// Slow path: env.slow_load / env.slow_store (NEVER blacklists the function!)
// =============================================================================
void emitFastAddrCheck(WasmBuf& c, uint32_t locAddr, uint32_t guardMin) {
    if (guardMin == 0u) {
        // 3-insn zero-constant check: ((addr ^ kLocArenaBase) >> 32) == 0 -> eor + tst + b.ne!
        c.localGet(locAddr);
        c.localGet(FuncRegLayout::kLocArenaBase);
        c.u8(0x85); // i64.xor
        c.i64Const(32);
        c.u8(0x88); // i64.shr_u
        c.u8(0x50); // i64.eqz
        return;
    }
    c.localGet(locAddr);
    c.u8(0xA7); // i32.wrap_i64 (zero-cost W alias, required by callers reading kLocTmpI32)
    c.localSet(FuncRegLayout::kLocTmpI32);
    c.localGet(locAddr);
    c.localGet(FuncRegLayout::kLocArenaBase);
    c.u8(0x7D); // i64.sub
    c.i64Const(static_cast<int64_t>(guardMin));
    c.u8(0x7D); // i64.sub
    c.i64Const(static_cast<int64_t>(0x100000000ULL - static_cast<uint64_t>(guardMin)));
    c.u8(0x54); // i64.lt_u (proves high32 == arenaHi && lo32 >= guardMin in 1 compare!)
}

// Single-compare check for pair access [addr .. addr + pairBytes): proves arenaHi + guardMin + no 4GiB wrap!
void emitFastPairAddrCheck(WasmBuf& c, uint32_t locAddr, uint32_t guardMin, uint32_t pairBytes) {
    c.localGet(locAddr);
    c.u8(0xA7); // i32.wrap_i64
    c.localSet(FuncRegLayout::kLocTmpI32);
    c.localGet(locAddr);
    c.localGet(FuncRegLayout::kLocArenaBase);
    c.u8(0x7D); // i64.sub
    if (guardMin != 0u) {
        c.i64Const(static_cast<int64_t>(guardMin));
        c.u8(0x7D); // i64.sub
    }
    c.i64Const(static_cast<int64_t>(0x100000000ULL - static_cast<uint64_t>(guardMin) - static_cast<uint64_t>(pairBytes)));
    c.u8(0x54); // i64.lt_u (1 single compare replaces 3 compares + 2 ands!)
}

void emitMemLoad64Op(WasmBuf& c, uint8_t memSize, bool isSigned, uint32_t off) {
    if (memSize == 1)      { c.u8(isSigned ? 0x30 : 0x31); c.u8(0); c.u32(off); }
    else if (memSize == 2) { c.u8(isSigned ? 0x32 : 0x33); c.u8(0); c.u32(off); }
    else if (memSize == 4) { c.u8(isSigned ? 0x34 : 0x35); c.u8(0); c.u32(off); }
    else                   { c.u8(0x29);                   c.u8(0); c.u32(off); }
}

void emitMemStore64Op(WasmBuf& c, uint8_t memSize, uint32_t off) {
    if (memSize == 1)      { c.u8(0x3C); c.u8(0); c.u32(off); }
    else if (memSize == 2) { c.u8(0x3D); c.u8(0); c.u32(off); }
    else if (memSize == 4) { c.u8(0x3E); c.u8(0); c.u32(off); }
    else                   { c.u8(0x37); c.u8(0); c.u32(off); }
}

// Stage 3: Zero-callback direct mem1 stack/TLS window bounds checks!
void emitMem1StackCheck(WasmBuf& c, uint32_t memSize) {
    c.localGet(FuncRegLayout::kLocB);
    c.localGet(FuncRegLayout::kLocSpWinBase);
    c.u8(0x7D); // i64.sub
    c.localTee(FuncRegLayout::kLocWinOff);
    c.localGet(FuncRegLayout::kLocSpWinSize);
    c.u8(0xAD); // i64.extend_i32_u
    c.u8(0x54); // i64.lt_u (always 0 when spWinSize == 0)
    if (memSize > 1u) {
        c.localGet(FuncRegLayout::kLocWinOff);
        c.u8(0xA7); // i32.wrap_i64
        c.i32Const(static_cast<int32_t>(memSize));
        c.u8(0x6A); // i32.add
        c.localGet(FuncRegLayout::kLocSpWinSize);
        c.u8(0x4D); // i32.le_u
        c.u8(0x71); // i32.and
    }
}

void emitMem1TlsCheck(WasmBuf& c, uint32_t memSize) {
    c.localGet(FuncRegLayout::kLocTlsWinBase);
    c.i64Const(0);
    c.u8(0x52); // i64.ne
    c.localGet(FuncRegLayout::kLocB);
    c.localGet(FuncRegLayout::kLocTlsWinBase);
    c.u8(0x7D); // i64.sub
    c.localTee(FuncRegLayout::kLocWinOff);
    c.i64Const(static_cast<int64_t>(4096u - memSize));
    c.u8(0x58); // i64.le_u
    c.u8(0x71); // i32.and
}

// Fast direct f32 load from address in kLocB -> leaves f32 on stack
void emitMemLoadF32(WasmBuf& c, const WasmAotCompileOptions& opts, const FuncRegLayout& rl,
                    const ChunkLayout& layout, uint32_t insRelOff, bool allowSlowCall = true,
                    uint32_t bailDepth = ~0u) {
    const uint32_t extra = opts.enableMem1StackWin ? 2u : 0u;
    const uint32_t b1 = (bailDepth != ~0u) ? (bailDepth + 1u + extra) : ~0u;
    const uint32_t b2 = (bailDepth != ~0u) ? (bailDepth + 2u + extra) : ~0u;
    emitFastAddrCheck(c, FuncRegLayout::kLocB, 0u);
    c.u8(0x04); c.u8(0x7D); // if (result f32)
    c.localGet(FuncRegLayout::kLocB);
    c.u8(0xA7);
    c.loadMem0F32Off(0);
    c.u8(0x05);
    if (opts.enableMem1StackWin) {
        emitMem1StackCheck(c, 4u);
        c.u8(0x04); c.u8(0x7D);
        c.localGet(FuncRegLayout::kLocWinOff); c.u8(0xA7); c.loadMem1F32U(0x4000u);
        c.u8(0x05);
        emitMem1TlsCheck(c, 4u);
        c.u8(0x04); c.u8(0x7D);
        c.localGet(FuncRegLayout::kLocWinOff); c.u8(0xA7); c.loadMem1F32U(0x8000u);
        c.u8(0x05);
    }
    if (opts.useSlowMemImports && allowSlowCall) {
        c.localGet(FuncRegLayout::kLocB);
        c.i32Const(4); c.i32Const(0);
        c.call(layout.fnSlowLoad);
        c.u8(0xA7); c.u8(0xBE); // i32.wrap_i64 -> f32.reinterpret_i32
        if (opts.pauseFlagOff != 0) {
            c.i32Const(0); c.loadMem1I32(opts.pauseFlagOff);
            c.u8(0x04); c.u8(0x40);
            emitFastBail(c, opts, rl, insRelOff, b2);
            c.u8(0x0B);
        }
    } else {
        emitFastBail(c, opts, rl, insRelOff, b1);
        if (b1 == ~0u) c.f32Const(0.0f);
    }
    if (opts.enableMem1StackWin) { c.u8(0x0B); c.u8(0x0B); }
    c.u8(0x0B);
}

// Fast direct f32 store from f32 local locF32 to address in kLocB
void emitMemStoreF32(WasmBuf& c, const WasmAotCompileOptions& opts, const FuncRegLayout& rl,
                     const ChunkLayout& layout, uint32_t insRelOff, uint32_t locF32,
                     bool allowSlowCall = true, uint32_t bailDepth = ~0u) {
    const uint32_t extra = opts.enableMem1StackWin ? 1u : 0u;
    const uint32_t b1 = (bailDepth != ~0u) ? (bailDepth + 1u + extra) : ~0u;
    const uint32_t b2 = (bailDepth != ~0u) ? (bailDepth + 2u + extra) : ~0u;
    emitFastAddrCheck(c, FuncRegLayout::kLocB, 0x400000u);
    c.u8(0x04); c.u8(0x40);
    c.localGet(FuncRegLayout::kLocTmpI32);
    c.localGet(locF32);
    c.storeMem0F32Off(0);
    c.u8(0x05);
    if (opts.enableMem1StackWin) {
        emitMem1StackCheck(c, 4u);
        c.u8(0x04); c.u8(0x40);
        c.localGet(FuncRegLayout::kLocWinOff); c.u8(0xA7);
        c.localGet(locF32);
        c.storeMem1F32U(0x4000u);
        c.i32Const(0); c.i32Const(1); c.storeMem1I32(0x040Cu);
        c.u8(0x05);
    }
    if (opts.useSlowMemImports && allowSlowCall) {
        c.localGet(FuncRegLayout::kLocB);
        c.localGet(locF32); c.u8(0xBC); c.u8(0xAD); // f32 -> i32 -> i64
        c.i32Const(4);
        c.call(layout.fnSlowStore);
        c.u8(0x04); c.u8(0x40);
        emitFastBail(c, opts, rl, insRelOff, b2);
        c.u8(0x0B);
    } else {
        emitFastBail(c, opts, rl, insRelOff, b1);
    }
    if (opts.enableMem1StackWin) { c.u8(0x0B); }
    c.u8(0x0B);
}

// Fast direct f64 load from address in kLocB -> leaves f64 on stack
void emitMemLoadF64(WasmBuf& c, const WasmAotCompileOptions& opts, const FuncRegLayout& rl,
                    const ChunkLayout& layout, uint32_t insRelOff, bool allowSlowCall = true,
                    uint32_t bailDepth = ~0u) {
    const uint32_t extra = opts.enableMem1StackWin ? 2u : 0u;
    const uint32_t b1 = (bailDepth != ~0u) ? (bailDepth + 1u + extra) : ~0u;
    const uint32_t b2 = (bailDepth != ~0u) ? (bailDepth + 2u + extra) : ~0u;
    emitFastAddrCheck(c, FuncRegLayout::kLocB, 0u);
    c.u8(0x04); c.u8(0x7C); // if (result f64)
    c.localGet(FuncRegLayout::kLocB);
    c.u8(0xA7);
    c.loadMem0F64Off(0);
    c.u8(0x05);
    if (opts.enableMem1StackWin) {
        emitMem1StackCheck(c, 8u);
        c.u8(0x04); c.u8(0x7C);
        c.localGet(FuncRegLayout::kLocWinOff); c.u8(0xA7); c.loadMem1F64U(0x4000u);
        c.u8(0x05);
        emitMem1TlsCheck(c, 8u);
        c.u8(0x04); c.u8(0x7C);
        c.localGet(FuncRegLayout::kLocWinOff); c.u8(0xA7); c.loadMem1F64U(0x8000u);
        c.u8(0x05);
    }
    if (opts.useSlowMemImports && allowSlowCall) {
        c.localGet(FuncRegLayout::kLocB);
        c.i32Const(8); c.i32Const(0);
        c.call(layout.fnSlowLoad);
        c.u8(0xBF); // f64.reinterpret_i64
        if (opts.pauseFlagOff != 0) {
            c.i32Const(0); c.loadMem1I32(opts.pauseFlagOff);
            c.u8(0x04); c.u8(0x40);
            emitFastBail(c, opts, rl, insRelOff, b2);
            c.u8(0x0B);
        }
    } else {
        emitFastBail(c, opts, rl, insRelOff, b1);
        if (b1 == ~0u) c.f64Const(0.0);
    }
    if (opts.enableMem1StackWin) { c.u8(0x0B); c.u8(0x0B); }
    c.u8(0x0B);
}

// Fast direct f64 store from f64 local locF64 to address in kLocB
void emitMemStoreF64(WasmBuf& c, const WasmAotCompileOptions& opts, const FuncRegLayout& rl,
                     const ChunkLayout& layout, uint32_t insRelOff, uint32_t locF64,
                     bool allowSlowCall = true, uint32_t bailDepth = ~0u) {
    const uint32_t extra = opts.enableMem1StackWin ? 1u : 0u;
    const uint32_t b1 = (bailDepth != ~0u) ? (bailDepth + 1u + extra) : ~0u;
    const uint32_t b2 = (bailDepth != ~0u) ? (bailDepth + 2u + extra) : ~0u;
    emitFastAddrCheck(c, FuncRegLayout::kLocB, 0x400000u);
    c.u8(0x04); c.u8(0x40);
    c.localGet(FuncRegLayout::kLocTmpI32);
    c.localGet(locF64);
    c.storeMem0F64Off(0);
    c.u8(0x05);
    if (opts.enableMem1StackWin) {
        emitMem1StackCheck(c, 8u);
        c.u8(0x04); c.u8(0x40);
        c.localGet(FuncRegLayout::kLocWinOff); c.u8(0xA7);
        c.localGet(locF64);
        c.storeMem1F64U(0x4000u);
        c.i32Const(0); c.i32Const(1); c.storeMem1I32(0x040Cu);
        c.u8(0x05);
    }
    if (opts.useSlowMemImports && allowSlowCall) {
        c.localGet(FuncRegLayout::kLocB);
        c.localGet(locF64); c.u8(0xBD); // i64.reinterpret_f64
        c.i32Const(8);
        c.call(layout.fnSlowStore);
        c.u8(0x04); c.u8(0x40);
        emitFastBail(c, opts, rl, insRelOff, b2);
        c.u8(0x0B);
    } else {
        emitFastBail(c, opts, rl, insRelOff, b1);
    }
    if (opts.enableMem1StackWin) { c.u8(0x0B); }
    c.u8(0x0B);
}

// Address in kLocB -> leaves loaded i64 on stack (zero-subtraction, 1-compare fast path + mem1 stack/TLS!)
void emitMemLoad64(WasmBuf& c, const WasmAotCompileOptions& opts, const FuncRegLayout& rl,
                   const ChunkLayout& layout, uint32_t insRelOff, uint8_t memSize, bool isSigned,
                   bool allowSlowCall = true, uint32_t bailDepth = ~0u) {
    const uint32_t extra = opts.enableMem1StackWin ? 2u : 0u;
    const uint32_t b1 = (bailDepth != ~0u) ? (bailDepth + 1u + extra) : ~0u;
    const uint32_t b2 = (bailDepth != ~0u) ? (bailDepth + 2u + extra) : ~0u;
    emitFastAddrCheck(c, FuncRegLayout::kLocB, 0u);
    c.u8(0x04); c.u8(0x7E); // if (result i64)
    c.localGet(FuncRegLayout::kLocB);
    c.u8(0xA7); // i32.wrap_i64 (zero subtraction!)
    if (memSize == 1)      { c.u8(isSigned ? 0x30 : 0x31); c.u8(0); c.u8(0); }
    else if (memSize == 2) { c.u8(isSigned ? 0x32 : 0x33); c.u8(0); c.u8(0); }
    else if (memSize == 4) { c.u8(isSigned ? 0x34 : 0x35); c.u8(0); c.u8(0); }
    else                   { c.u8(0x29);                   c.u8(0); c.u8(0); }
    c.u8(0x05); // else
    if (opts.enableMem1StackWin) {
        emitMem1StackCheck(c, memSize);
        c.u8(0x04); c.u8(0x7E);
        c.localGet(FuncRegLayout::kLocWinOff); c.u8(0xA7); c.loadMem1IntU(memSize, isSigned, 0x4000u);
        c.u8(0x05);
        emitMem1TlsCheck(c, memSize);
        c.u8(0x04); c.u8(0x7E);
        c.localGet(FuncRegLayout::kLocWinOff); c.u8(0xA7); c.loadMem1IntU(memSize, isSigned, 0x8000u);
        c.u8(0x05);
    }
    if (opts.useSlowMemImports && allowSlowCall) {
        c.localGet(FuncRegLayout::kLocB);
        c.i32Const(memSize);
        c.i32Const(isSigned ? 1 : 0);
        c.call(layout.fnSlowLoad);
        if (opts.pauseFlagOff != 0) {
            c.i32Const(0);
            c.loadMem1I32(opts.pauseFlagOff);
            c.u8(0x04); c.u8(0x40);
            emitFastBail(c, opts, rl, insRelOff, b2);
            c.u8(0x0B);
        }
    } else {
        emitFastBail(c, opts, rl, insRelOff, b1);
        if (b1 == ~0u) c.i64Const(0);
    }
    if (opts.enableMem1StackWin) { c.u8(0x0B); c.u8(0x0B); }
    c.u8(0x0B);
}

// Address in kLocB, value in locVal -> stores memSize bytes
void emitMemStore64(WasmBuf& c, const WasmAotCompileOptions& opts, const FuncRegLayout& rl,
                    const ChunkLayout& layout, uint32_t insRelOff, uint8_t memSize, uint32_t locVal,
                    bool allowSlowCall = true, uint32_t bailDepth = ~0u) {
    const uint32_t extra = opts.enableMem1StackWin ? 1u : 0u;
    const uint32_t b1 = (bailDepth != ~0u) ? (bailDepth + 1u + extra) : ~0u;
    const uint32_t b2 = (bailDepth != ~0u) ? (bailDepth + 2u + extra) : ~0u;
    emitFastAddrCheck(c, FuncRegLayout::kLocB, 0x400000u); // protect 4 MiB control+guard
    c.u8(0x04); c.u8(0x40); // if
    c.localGet(FuncRegLayout::kLocTmpI32);
    c.localGet(locVal);
    if (memSize == 1)      { c.u8(0x3C); c.u8(0); c.u8(0); }
    else if (memSize == 2) { c.u8(0x3D); c.u8(0); c.u8(0); }
    else if (memSize == 4) { c.u8(0x3E); c.u8(0); c.u8(0); }
    else                   { c.u8(0x37); c.u8(0); c.u8(0); }
    c.u8(0x05); // else
    if (opts.enableMem1StackWin) {
        emitMem1StackCheck(c, memSize);
        c.u8(0x04); c.u8(0x40);
        c.localGet(FuncRegLayout::kLocWinOff); c.u8(0xA7);
        c.localGet(locVal);
        c.storeMem1IntU(memSize, 0x4000u);
        c.i32Const(0); c.i32Const(1); c.storeMem1I32(0x040Cu);
        c.u8(0x05);
    }
    if (opts.useSlowMemImports && allowSlowCall) {
        c.localGet(FuncRegLayout::kLocB);
        c.localGet(locVal);
        c.i32Const(memSize);
        c.call(layout.fnSlowStore);
        c.u8(0x04); c.u8(0x40);
        emitFastBail(c, opts, rl, insRelOff, b2);
        c.u8(0x0B);
    } else {
        emitFastBail(c, opts, rl, insRelOff, b1);
    }
    if (opts.enableMem1StackWin) { c.u8(0x0B); }
    c.u8(0x0B);
}

// Load 1/2/4/8/16 bytes from address in kLocB into v128 (upper bytes zero-extended, per ARM64 LDR B/H/S/D/Q)
void emitMemLoadVec(WasmBuf& c, const WasmAotCompileOptions& opts, const FuncRegLayout& rl,
                    const ChunkLayout& layout, uint32_t insRelOff, uint8_t memSize,
                    bool allowSlowCall = true, uint32_t bailDepth = ~0u) {
    if (memSize < 16) {
        // Load into i64 (zero-extended) then place in lane 0 of zeroed v128
        emitMemLoad64(c, opts, rl, layout, insRelOff, memSize, false, allowSlowCall, bailDepth);
        c.localSet(FuncRegLayout::kLocR);
        c.v128ConstZero();
        c.localGet(FuncRegLayout::kLocR);
        c.simdLane(0x1E, 0); // i64x2.replace_lane 0
        return;
    }
    const uint32_t extra = opts.enableMem1StackWin ? 2u : 0u;
    const uint32_t b1 = (bailDepth != ~0u) ? (bailDepth + 1u + extra) : ~0u;
    const uint32_t b2 = (bailDepth != ~0u) ? (bailDepth + 2u + extra) : ~0u;
    // 16-byte Q load: fast path uses hardware v128.load on mem0 (or mem1 stack/TLS)!
    emitFastAddrCheck(c, FuncRegLayout::kLocB, 0x240000u);
    c.u8(0x04); c.u8(0x7B); // if (result v128)
    c.localGet(FuncRegLayout::kLocTmpI32);
    c.loadMem0V128();
    c.u8(0x05); // else
    if (opts.enableMem1StackWin) {
        emitMem1StackCheck(c, 16u);
        c.u8(0x04); c.u8(0x7B);
        c.localGet(FuncRegLayout::kLocWinOff); c.u8(0xA7); c.loadMem1V128U(0x4000u);
        c.u8(0x05);
        emitMem1TlsCheck(c, 16u);
        c.u8(0x04); c.u8(0x7B);
        c.localGet(FuncRegLayout::kLocWinOff); c.u8(0xA7); c.loadMem1V128U(0x8000u);
        c.u8(0x05);
    }
    if (opts.useSlowMemImports && allowSlowCall) {
        c.v128ConstZero();
        c.localGet(FuncRegLayout::kLocB); c.i32Const(8); c.i32Const(0); c.call(layout.fnSlowLoad);
        c.simdLane(0x1E, 0);
        c.localGet(FuncRegLayout::kLocB); c.i64Const(8); c.u8(0x7C);
        c.i32Const(8); c.i32Const(0); c.call(layout.fnSlowLoad);
        c.simdLane(0x1E, 1);
        if (opts.pauseFlagOff != 0) {
            c.i32Const(0); c.loadMem1I32(opts.pauseFlagOff);
            c.u8(0x04); c.u8(0x40);
            emitFastBail(c, opts, rl, insRelOff, b2);
            c.u8(0x0B);
        }
    } else {
        emitFastBail(c, opts, rl, insRelOff, b1);
        if (b1 == ~0u) c.v128ConstZero();
    }
    if (opts.enableMem1StackWin) { c.u8(0x0B); c.u8(0x0B); }
    c.u8(0x0B);
}

// Store 1/2/4/8/16 bytes from v128 local locV to address in kLocB
void emitMemStoreVec(WasmBuf& c, const WasmAotCompileOptions& opts, const FuncRegLayout& rl,
                     const ChunkLayout& layout, uint32_t insRelOff, uint8_t memSize, uint32_t locV,
                     bool allowSlowCall = true, uint32_t bailDepth = ~0u) {
    if (memSize < 16) {
        c.localGet(locV);
        c.simdLane(0x1D, 0); // i64x2.extract_lane 0
        c.localSet(FuncRegLayout::kLocR);
        emitMemStore64(c, opts, rl, layout, insRelOff, memSize, FuncRegLayout::kLocR, allowSlowCall, bailDepth);
        return;
    }
    const uint32_t extra = opts.enableMem1StackWin ? 1u : 0u;
    const uint32_t b1 = (bailDepth != ~0u) ? (bailDepth + 1u + extra) : ~0u;
    const uint32_t b2 = (bailDepth != ~0u) ? (bailDepth + 2u + extra) : ~0u;
    emitFastAddrCheck(c, FuncRegLayout::kLocB, 0x400000u);
    c.u8(0x04); c.u8(0x40);
    c.localGet(FuncRegLayout::kLocTmpI32);
    c.localGet(locV);
    c.storeMem0V128();
    c.u8(0x05);
    if (opts.enableMem1StackWin) {
        emitMem1StackCheck(c, 16u);
        c.u8(0x04); c.u8(0x40);
        c.localGet(FuncRegLayout::kLocWinOff); c.u8(0xA7);
        c.localGet(locV);
        c.storeMem1V128U(0x4000u);
        c.i32Const(0); c.i32Const(1); c.storeMem1I32(0x040Cu);
        c.u8(0x05);
    }
    if (opts.useSlowMemImports && allowSlowCall) {
        c.localGet(FuncRegLayout::kLocB);
        c.localGet(locV); c.simdLane(0x1D, 0);
        c.i32Const(8); c.call(layout.fnSlowStore);
        c.u8(0x04); c.u8(0x40);
        emitFastBail(c, opts, rl, insRelOff, b2);
        c.u8(0x0B);
        c.localGet(FuncRegLayout::kLocB); c.i64Const(8); c.u8(0x7C);
        c.localGet(locV); c.simdLane(0x1D, 1);
        c.i32Const(8); c.call(layout.fnSlowStore);
        c.u8(0x04); c.u8(0x40);
        emitFastBail(c, opts, rl, insRelOff, b2);
        c.u8(0x0B);
    } else {
        emitFastBail(c, opts, rl, insRelOff, b1);
    }
    if (opts.enableMem1StackWin) { c.u8(0x0B); }
    c.u8(0x0B);
}

// Coalesced base-register span guard (Wave 6a: 1-compare 64-bit unsigned range check + 7-byte $bail!):
// Proves [rn + minOff .. rn + maxEnd) lies strictly inside the 4 GiB Arena (>= guardMin, no wrap)
// via: (lo64 - kLocArenaBase - guardMin) <_u (0x100000000ULL - guardMin - spanBytes).
template <typename OnColdBailFn>
void emitCoalescedSpanGuard(WasmBuf& c, const WasmAotCompileOptions& opts, const FuncRegLayout& rl,
                            uint32_t insRelOff, uint8_t rn, int64_t minOff, int64_t maxEnd,
                            uint32_t guardMin, uint32_t spanLocal, uint32_t bailDepth,
                            OnColdBailFn&& onColdBail) {
    // kLocA = rn + minOff
    emitGetX(c, rl, rn, false);
    if (minOff != 0) { c.i64Const(minOff); c.u8(0x7C); }
    const uint64_t spanBytes = (maxEnd > minOff) ? static_cast<uint64_t>(maxEnd - minOff) : 1ULL;
    const uint32_t b1 = (bailDepth != ~0u) ? (bailDepth + 1u) : ~0u;
    if (spanBytes <= 0x10000000ULL && (static_cast<uint64_t>(guardMin) + spanBytes) < 0xFFFFFFFFULL) {
        if (spanLocal != 0u) {
            c.localTee(FuncRegLayout::kLocA);
            c.u8(0xA7); // zero-cost W alias -> cache lo32 in spanLocal
            c.localSet(spanLocal);
            c.localGet(FuncRegLayout::kLocA);
        }
        c.localGet(FuncRegLayout::kLocArenaBase);
        c.u8(0x7D); // i64.sub
        if (guardMin != 0u) {
            c.i64Const(static_cast<int64_t>(guardMin));
            c.u8(0x7D); // i64.sub
        }
        c.i64Const(static_cast<int64_t>(0x100000000ULL - static_cast<uint64_t>(guardMin) - spanBytes));
        c.u8(0x5A); // i64.ge_u -> failed check! (1 single compare!)
    } else {
        // Rare fallback for huge spans (>256 MiB)
        c.localTee(FuncRegLayout::kLocA);
        if (spanLocal != 0u) {
            c.u8(0xA7); c.localSet(spanLocal);
            c.localGet(FuncRegLayout::kLocA);
        }
        c.localGet(FuncRegLayout::kLocArenaBase);
        c.u8(0x7D);
        if (guardMin != 0u) { c.i64Const(static_cast<int64_t>(guardMin)); c.u8(0x7D); }
        c.i64Const(static_cast<int64_t>(0x100000000ULL - static_cast<uint64_t>(guardMin)));
        c.u8(0x5A); // lo failed
        emitGetX(c, rl, rn, false);
        int64_t hiOff = maxEnd - 1;
        if (hiOff != 0) { c.i64Const(hiOff); c.u8(0x7C); }
        c.localGet(FuncRegLayout::kLocArenaBase);
        c.u8(0x7D);
        c.i64Const(static_cast<int64_t>(0x100000000ULL));
        c.u8(0x5A); // hi failed
        c.u8(0x72); // i32.or
    }
    c.u8(0x04); c.u8(0x40);
    onColdBail();
    emitFastBail(c, opts, rl, insRelOff, b1);
    c.u8(0x0B);
}

// =============================================================================
// Opt 3a: Scalar FP & 128-bit NEON SIMD128 1:1 Codegen
// Returns true if emitted directly into Wasm SIMD128/FP; false -> emit clean side-exit
// =============================================================================
struct FpSimdRegInfo {
    bool supported = false;
    uint32_t readGpr = 0;
    uint32_t writeGpr = 0;
    uint32_t readVec = 0;
    uint32_t writeVec = 0;
    uint32_t nonScalarF32Vec = 0; // regs touched as non-S (D, Q, integer/vector SIMD)
    uint32_t nonScalarF64Vec = 0; // regs touched as non-D (S, Q, integer/vector SIMD)
    bool readsNzcv = false;
    bool writesNzcv = false;
    bool usesSp = false;
    bool writesSp = false;
};

// Decode & classify supported high-frequency Scalar FP + NEON SIMD128 instructions
bool tryEmitFpSimd(uint32_t raw, bool dryRun, FpSimdRegInfo& info,
                   WasmBuf* c, const WasmAotCompileOptions* opts,
                   const FuncRegLayout* rl, const ChunkLayout* layout,
                   uint32_t insRelOff, bool needFlags) {
    info = {};
    const uint8_t rd = static_cast<uint8_t>(bits32(raw, 4, 0));
    const uint8_t rn = static_cast<uint8_t>(bits32(raw, 9, 5));
    const uint8_t rm = static_cast<uint8_t>(bits32(raw, 20, 16));
    const uint8_t ra = static_cast<uint8_t>(bits32(raw, 14, 10));

    auto getS = [&](uint8_t r) {
        if (rl->isScalarF32(r)) {
            c->localGet(rl->vecLocal[r]);
        } else {
            c->localGet(rl->vecLocal[r]);
            c->simdLane(0x1F, 0); // f32x4.extract_lane 0
        }
    };
    auto getD = [&](uint8_t r) {
        if (rl->isScalarF64(r)) {
            c->localGet(rl->vecLocal[r]);
        } else {
            c->localGet(rl->vecLocal[r]);
            c->simdLane(0x21, 0); // f64x2.extract_lane 0
        }
    };
    auto setSFromTop = [&](uint8_t r) {
        if (rl->isScalarF32(r)) {
            c->localSet(rl->vecLocal[r]);
        } else {
            c->localSet(FuncRegLayout::kLocTmpF32);
            c->v128ConstZero();
            c->localGet(FuncRegLayout::kLocTmpF32);
            c->simdLane(0x20, 0); // f32x4.replace_lane 0
            c->localSet(rl->vecLocal[r]);
        }
    };
    auto setDFromTop = [&](uint8_t r) {
        if (rl->isScalarF64(r)) {
            c->localSet(rl->vecLocal[r]);
        } else {
            c->localSet(FuncRegLayout::kLocTmpF64);
            c->v128ConstZero();
            c->localGet(FuncRegLayout::kLocTmpF64);
            c->simdLane(0x22, 0); // f64x2.replace_lane 0
            c->localSet(rl->vecLocal[r]);
        }
    };

    // 1. Scalar FP Data-Processing (2-source): FADD/FSUB/FMUL/FDIV/FMAX/FMIN/FMAXNM/FMINNM
    // Encoding: 00011110 ftype(23:22) 1 Rm(20:16) opcode(15:12) 10 Rn(9:5) Rd(4:0)
    if ((raw & 0xFF200C00u) == 0x1E200800u) {
        uint32_t ftype = bits32(raw, 23, 22);
        uint32_t opcode = bits32(raw, 15, 12);
        if (ftype <= 1u && opcode <= 7u) {
            bool isD = (ftype == 1u);
            info.supported = true;
            info.readVec = (1u << rn) | (1u << rm);
            info.writeVec = (1u << rd);
            if (isD) info.nonScalarF32Vec = info.readVec | info.writeVec;
            else     info.nonScalarF64Vec = info.readVec | info.writeVec;
            if (dryRun) return true;
            if (isD) { getD(rn); getD(rm); } else { getS(rn); getS(rm); }
            switch (opcode) {
                case 0: c->u8(isD ? 0xA2 : 0x94); break; // FMUL
                case 1: c->u8(isD ? 0xA3 : 0x95); break; // FDIV
                case 2: c->u8(isD ? 0xA0 : 0x92); break; // FADD
                case 3: c->u8(isD ? 0xA1 : 0x93); break; // FSUB
                case 4: case 6: c->u8(isD ? 0xA5 : 0x97); break; // FMAX/FMAXNM
                case 5: case 7: c->u8(isD ? 0xA4 : 0x96); break; // FMIN/FMINNM
            }
            if (isD) setDFromTop(rd); else setSFromTop(rd);
            return true;
        }
    }

    // 2. Scalar FP Data-Processing (3-source): FMADD/FMSUB/FNMADD/FNMSUB
    // Encoding: 00011111 ftype(23:22) o1(21) Rm(20:16) o0(15) Ra(14:10) Rn(9:5) Rd(4:0)
    if ((raw & 0xFF000000u) == 0x1F000000u) {
        uint32_t ftype = bits32(raw, 23, 22);
        if (ftype <= 1u) {
            bool isD = (ftype == 1u);
            uint32_t o1 = bits32(raw, 21, 21);
            uint32_t o0 = bits32(raw, 15, 15);
            info.supported = true;
            info.readVec = (1u << rn) | (1u << rm) | (1u << ra);
            info.writeVec = (1u << rd);
            if (isD) info.nonScalarF32Vec = info.readVec | info.writeVec;
            else     info.nonScalarF64Vec = info.readVec | info.writeVec;
            if (dryRun) return true;
            // FMADD: ra + rn*rm; FMSUB: ra - rn*rm; FNMADD: -ra - rn*rm; FNMSUB: -ra + rn*rm
            if (isD) {
                getD(ra); if (o1) c->u8(0x9A); // f64.neg
                getD(rn); getD(rm); c->u8(0xA2); // f64.mul
                c->u8((o1 ^ o0) ? 0xA1 : 0xA0); // sub or add
                setDFromTop(rd);
            } else {
                getS(ra); if (o1) c->u8(0x8C); // f32.neg
                getS(rn); getS(rm); c->u8(0x94); // f32.mul
                c->u8((o1 ^ o0) ? 0x93 : 0x92);
                setSFromTop(rd);
            }
            return true;
        }
    }

    // 3. Scalar FP Data-Processing (1-source): FMOV/FABS/FNEG/FSQRT/FCVT/FRINTN/P/M/Z
    // Encoding: 00011110 ftype(23:22) 1 opcode(20:15) 10000 Rn(9:5) Rd(4:0)
    if ((raw & 0xFF207C00u) == 0x1E204000u) {
        uint32_t ftype = bits32(raw, 23, 22);
        uint32_t opc = bits32(raw, 20, 15);
        if (ftype <= 1u && (opc <= 3u || (opc == 4u && ftype == 1u) || (opc == 5u && ftype == 0u) ||
                            opc == 8u || opc == 9u || opc == 10u || opc == 11u)) {
            bool isD = (ftype == 1u);
            info.supported = true;
            info.readVec = (1u << rn);
            info.writeVec = (1u << rd);
            if (opc == 4u && isD)       { info.nonScalarF32Vec = (1u << rn); info.nonScalarF64Vec = (1u << rd); }
            else if (opc == 5u && !isD) { info.nonScalarF32Vec = (1u << rd); info.nonScalarF64Vec = (1u << rn); }
            else if (isD)               { info.nonScalarF32Vec = info.readVec | info.writeVec; }
            else                        { info.nonScalarF64Vec = info.readVec | info.writeVec; }
            if (dryRun) return true;
            if (opc == 4u && isD) { // FCVT Sd, Dn
                getD(rn); c->u8(0xB6); setSFromTop(rd); return true;
            }
            if (opc == 5u && !isD) { // FCVT Dd, Sn
                getS(rn); c->u8(0xBB); setDFromTop(rd); return true;
            }
            if (isD) getD(rn); else getS(rn);
            switch (opc) {
                case 0: break; // FMOV
                case 1: c->u8(isD ? 0x99 : 0x8B); break; // FABS
                case 2: c->u8(isD ? 0x9A : 0x8C); break; // FNEG
                case 3: c->u8(isD ? 0x9F : 0x91); break; // FSQRT
                case 8: c->u8(isD ? 0x9E : 0x90); break; // FRINTN (nearest)
                case 9: c->u8(isD ? 0x9B : 0x8D); break; // FRINTP (ceil)
                case 10: c->u8(isD ? 0x9C : 0x8E); break; // FRINTM (floor)
                case 11: c->u8(isD ? 0x9D : 0x8F); break; // FRINTZ (trunc)
            }
            if (isD) setDFromTop(rd); else setSFromTop(rd);
            return true;
        }
    }

    // 4. Scalar FP Immediate: FMOV Sd/Dd, #imm8
    // Encoding: 00011110 ftype(23:22) 1 imm8(20:13) 100 00000 Rd(4:0)
    if ((raw & 0xFF201FE0u) == 0x1E201000u) {
        uint32_t ftype = bits32(raw, 23, 22);
        if (ftype <= 1u) {
            uint32_t imm8 = bits32(raw, 20, 13);
            uint32_t sign = (imm8 >> 7) & 1u;
            uint32_t expB = (imm8 >> 6) & 1u;
            uint32_t expRest = (imm8 >> 4) & 3u;
            uint32_t frac = imm8 & 0xFu;
            info.supported = true;
            info.writeVec = (1u << rd);
            if (ftype == 1u) info.nonScalarF32Vec = info.writeVec;
            else             info.nonScalarF64Vec = info.writeVec;
            if (dryRun) return true;
            if (ftype == 0u) {
                uint32_t exp8 = ((expB ^ 1u) << 7) | (expB ? 0x7Cu : 0x00u) | expRest;
                uint32_t u = (sign << 31) | (exp8 << 23) | (frac << 19);
                float fv = 0.0f; std::memcpy(&fv, &u, 4);
                c->f32Const(fv); setSFromTop(rd);
            } else {
                uint64_t exp11 = ((static_cast<uint64_t>(expB ^ 1u)) << 10) |
                                 (expB ? 0x3FCULL : 0ULL) | expRest;
                uint64_t u = (static_cast<uint64_t>(sign) << 63) | (exp11 << 52) | (static_cast<uint64_t>(frac) << 48);
                double dv = 0.0; std::memcpy(&dv, &u, 8);
                c->f64Const(dv); setDFromTop(rd);
            }
            return true;
        }
    }

    // 5. Scalar FP Compare: FCMP/FCMPE Sn/Dn, Sm/Dm or #0.0
    // Encoding: 00011110 ftype(23:22) 1 Rm(20:16) 00 1000 Rn(9:5) opc(4:3) 000
    if ((raw & 0xFF20FC07u) == 0x1E202000u) {
        uint32_t ftype = bits32(raw, 23, 22);
        if (ftype <= 1u) {
            bool isD = (ftype == 1u);
            bool withZero = (bits32(raw, 3, 3) != 0);
            info.supported = true;
            info.readVec = (1u << rn) | (withZero ? 0u : (1u << rm));
            if (isD) info.nonScalarF32Vec = info.readVec;
            else     info.nonScalarF64Vec = info.readVec;
            info.writesNzcv = true;
            if (dryRun) return true;
            if (!needFlags) return true;
            // ARM64 FCMP NZCV:
            //   eq: Z=1, C=1 (0x60000000)
            //   lt: N=1      (0x80000000)
            //   gt: C=1      (0x20000000)
            //   unordered (NaN): C=1, V=1 (0x30000000)
            if (isD) {
                getD(rn); c->localSet(FuncRegLayout::kLocTmpF64);
                c->localGet(FuncRegLayout::kLocTmpF64); if (withZero) c->f64Const(0.0); else getD(rm); c->u8(0x61); // f64.eq
                c->u8(0x04); c->u8(0x7F); c->i32Const(0x60000000);
                c->u8(0x05);
                c->localGet(FuncRegLayout::kLocTmpF64); if (withZero) c->f64Const(0.0); else getD(rm); c->u8(0x63); // f64.lt
                c->u8(0x04); c->u8(0x7F); c->i32Const(static_cast<int32_t>(0x80000000u));
                c->u8(0x05);
                c->localGet(FuncRegLayout::kLocTmpF64); if (withZero) c->f64Const(0.0); else getD(rm); c->u8(0x64); // f64.gt
                c->u8(0x04); c->u8(0x7F); c->i32Const(0x20000000);
                c->u8(0x05); c->i32Const(0x30000000);
                c->u8(0x0B); c->u8(0x0B); c->u8(0x0B);
            } else {
                getS(rn); c->localSet(FuncRegLayout::kLocTmpF32);
                c->localGet(FuncRegLayout::kLocTmpF32); if (withZero) c->f32Const(0.0f); else getS(rm); c->u8(0x5B); // f32.eq
                c->u8(0x04); c->u8(0x7F); c->i32Const(0x60000000);
                c->u8(0x05);
                c->localGet(FuncRegLayout::kLocTmpF32); if (withZero) c->f32Const(0.0f); else getS(rm); c->u8(0x5D); // f32.lt
                c->u8(0x04); c->u8(0x7F); c->i32Const(static_cast<int32_t>(0x80000000u));
                c->u8(0x05);
                c->localGet(FuncRegLayout::kLocTmpF32); if (withZero) c->f32Const(0.0f); else getS(rm); c->u8(0x5E); // f32.gt
                c->u8(0x04); c->u8(0x7F); c->i32Const(0x20000000);
                c->u8(0x05); c->i32Const(0x30000000);
                c->u8(0x0B); c->u8(0x0B); c->u8(0x0B);
            }
            c->localSet(FuncRegLayout::kLocNzcv);
            return true;
        }
    }

    // 6. Scalar FP Conditional Select: FCSEL Sd/Dd, Sn/Dn, Sm/Dm, cond
    // Encoding: 00011110 ftype(23:22) 1 Rm(20:16) cond(15:12) 11 Rn(9:5) Rd(4:0)
    if ((raw & 0xFF200C00u) == 0x1E200C00u) {
        uint32_t ftype = bits32(raw, 23, 22);
        if (ftype <= 1u) {
            bool isD = (ftype == 1u);
            uint8_t cond = static_cast<uint8_t>(bits32(raw, 15, 12));
            info.supported = true;
            info.readVec = (1u << rn) | (1u << rm);
            info.writeVec = (1u << rd);
            if (isD) info.nonScalarF32Vec = info.readVec | info.writeVec;
            else     info.nonScalarF64Vec = info.readVec | info.writeVec;
            info.readsNzcv = true;
            if (dryRun) return true;
            if (isD) { getD(rn); getD(rm); emitCondCheck(*c, cond); c->u8(0x1B); setDFromTop(rd); }
            else     { getS(rn); getS(rm); emitCondCheck(*c, cond); c->u8(0x1B); setSFromTop(rd); }
            return true;
        }
    }

    // 7. Conversion between FP and Integer: SCVTF/UCVTF/FCVTZS/FCVTZU/FMOV(GPR<->FP)
    // Encoding: sf(31) 0011110 ftype(23:22) 1 rmode(20:19) opcode(18:16) 000000 Rn(9:5) Rd(4:0)
    if ((raw & 0x7F20FC00u) == 0x1E200000u) {
        uint32_t sf = bits32(raw, 31, 31);
        uint32_t ftype = bits32(raw, 23, 22);
        uint32_t rmode = bits32(raw, 20, 19);
        uint32_t opc = bits32(raw, 18, 16);
        if (ftype <= 1u) {
            bool isD = (ftype == 1u);
            if (rmode == 0u && (opc == 2u || opc == 3u)) {
                // SCVTF / UCVTF (GPR Rn -> FP Rd)
                info.supported = true;
                if (rn < 31) info.readGpr = (1u << rn);
                info.writeVec = (1u << rd);
                if (isD) info.nonScalarF32Vec = info.writeVec;
                else     info.nonScalarF64Vec = info.writeVec;
                if (dryRun) return true;
                emitGetX(*c, *rl, rn, false);
                if (!sf) {
                    c->u8(0xA7); // i32.wrap_i64
                    if (isD) c->u8(opc == 2u ? 0xB7 : 0xB8);
                    else     c->u8(opc == 2u ? 0xB2 : 0xB3);
                } else {
                    if (isD) c->u8(opc == 2u ? 0xB9 : 0xBA);
                    else     c->u8(opc == 2u ? 0xB4 : 0xB5);
                }
                if (isD) setDFromTop(rd); else setSFromTop(rd);
                return true;
            }
            if (rmode == 3u && (opc == 0u || opc == 1u)) {
                // FCVTZS / FCVTZU (FP Rn -> GPR Rd) using non-trapping saturating trunc!
                info.supported = true;
                info.readVec = (1u << rn);
                if (isD) info.nonScalarF32Vec = info.readVec;
                else     info.nonScalarF64Vec = info.readVec;
                if (rd < 31) info.writeGpr = (1u << rd);
                if (dryRun) return true;
                if (isD) getD(rn); else getS(rn);
                c->u8(0xFC);
                if (!sf) {
                    if (isD) c->u32(opc == 0u ? 0x02 : 0x03);
                    else     c->u32(opc == 0u ? 0x00 : 0x01);
                    c->u8(0xAD); // i64.extend_i32_u
                } else {
                    if (isD) c->u32(opc == 0u ? 0x06 : 0x07);
                    else     c->u32(opc == 0u ? 0x04 : 0x05);
                }
                emitSetXFromTop(*c, *rl, rd, sf != 0, false);
                return true;
            }
            if (rmode == 0u && opc == 6u && ((sf == 0 && !isD) || (sf == 1 && isD))) {
                // FMOV Wd/Xd, Sn/Dn (bitcast FP -> GPR)
                info.supported = true;
                info.readVec = (1u << rn);
                if (isD) info.nonScalarF32Vec = info.readVec;
                else     info.nonScalarF64Vec = info.readVec;
                if (rd < 31) info.writeGpr = (1u << rd);
                if (dryRun) return true;
                if (isD) { getD(rn); c->u8(0xBD); }
                else     { getS(rn); c->u8(0xBC); c->u8(0xAD); }
                emitSetXFromTop(*c, *rl, rd, sf != 0, false);
                return true;
            }
            if (rmode == 0u && opc == 7u && ((sf == 0 && !isD) || (sf == 1 && isD))) {
                // FMOV Sd/Dd, Wn/Xn (bitcast GPR -> FP)
                info.supported = true;
                if (rn < 31) info.readGpr = (1u << rn);
                info.writeVec = (1u << rd);
                if (isD) info.nonScalarF32Vec = info.writeVec;
                else     info.nonScalarF64Vec = info.writeVec;
                if (dryRun) return true;
                emitGetX(*c, *rl, rn, false);
                if (isD) { c->u8(0xBF); setDFromTop(rd); }
                else     { c->u8(0xA7); c->u8(0xBE); setSFromTop(rd); }
                return true;
            }
        }
    }

    // 7b. Advanced SIMD Scalar Two-Register Miscellaneous:
    //     SCVTF/UCVTF Sd, Sn / Dd, Dn (0 1 U 11110 0 sz 10000 11101 10 Rn Rd)
    //     FCVTZS/FCVTZU Sd, Sn / Dd, Dn (0 1 U 11110 1 sz 10000 11011 10 Rn Rd)
    if ((raw & 0xDFBFFC00u) == 0x5E21D800u || (raw & 0xDFBFFC00u) == 0x5EA1B800u) {
        const bool isFcvt = ((raw & 0x00800000u) != 0u);
        const bool isUnsigned = (bits32(raw, 29, 29) != 0u);
        const bool isD = (bits32(raw, 22, 22) != 0u);
        info.supported = true;
        info.readVec = (1u << rn);
        info.writeVec = (1u << rd);
        if (isD) info.nonScalarF32Vec = info.readVec | info.writeVec;
        else     info.nonScalarF64Vec = info.readVec | info.writeVec;
        if (dryRun) return true;
        if (!isFcvt) {
            // SCVTF / UCVTF: integer bits in low lane of Vn -> float in low lane of Vd
            if (isD) {
                getD(rn);
                c->u8(0xBD); // i64.reinterpret_f64
                c->u8(isUnsigned ? 0xBA : 0xB9); // f64.convert_i64_u / _s
                setDFromTop(rd);
            } else {
                getS(rn);
                c->u8(0xBC); // i32.reinterpret_f32
                c->u8(isUnsigned ? 0xB3 : 0xB2); // f32.convert_i32_u / _s
                setSFromTop(rd);
            }
        } else {
            // FCVTZS / FCVTZU: float in low lane of Vn -> saturating int bits in low lane of Vd
            if (isD) {
                getD(rn);
                c->u8(0xFC); c->u32(isUnsigned ? 0x07 : 0x06); // i64.trunc_sat_f64_u / _s
                c->u8(0xBF); // f64.reinterpret_i64
                setDFromTop(rd);
            } else {
                getS(rn);
                c->u8(0xFC); c->u32(isUnsigned ? 0x01 : 0x00); // i32.trunc_sat_f32_u / _s
                c->u8(0xBE); // f32.reinterpret_i32
                setSFromTop(rd);
            }
        }
        return true;
    }

    // All vector/SIMD instructions below operate on full v128 locals
    auto markAllVecNonScalar = [&]() {
        info.nonScalarF32Vec = info.readVec | info.writeVec;
        info.nonScalarF64Vec = info.readVec | info.writeVec;
    };

    // 8. Advanced SIMD 128-bit (Q=1) Three-Same Vector Ops (1:1 Wasm SIMD128!)
    // Bitwise: AND/BIC/ORR/ORN/EOR/BSL (0 Q U 01110 size 1 Rm 00011 1 Rn Rd)
    if ((raw & 0xBF20FC00u) == 0x0E201C00u) {
        uint32_t Q = bits32(raw, 30, 30);
        uint32_t U = bits32(raw, 29, 29);
        uint32_t sz = bits32(raw, 23, 22);
        if (Q == 1u) {
            info.supported = true;
            info.readVec = (1u << rn) | (1u << rm);
            if (U == 1u && sz == 1u) info.readVec |= (1u << rd); // BSL reads Vd as mask
            info.writeVec = (1u << rd);
            markAllVecNonScalar();
            if (dryRun) return true;
            if (U == 0u && sz == 0u) { // AND
                c->localGet(rl->vecLocal[rn]); c->localGet(rl->vecLocal[rm]); c->simd(0x4E);
            } else if (U == 0u && sz == 1u) { // BIC: rn & ~rm
                c->localGet(rl->vecLocal[rn]); c->localGet(rl->vecLocal[rm]); c->simd(0x4F);
            } else if (U == 0u && sz == 2u) { // ORR
                c->localGet(rl->vecLocal[rn]); c->localGet(rl->vecLocal[rm]); c->simd(0x50);
            } else if (U == 0u && sz == 3u) { // ORN: rn | ~rm
                c->localGet(rl->vecLocal[rn]); c->localGet(rl->vecLocal[rm]); c->simd(0x4D); c->simd(0x50);
            } else if (U == 1u && sz == 0u) { // EOR
                c->localGet(rl->vecLocal[rn]); c->localGet(rl->vecLocal[rm]); c->simd(0x51);
            } else if (U == 1u && sz == 1u) { // BSL: (rn & rd) | (rm & ~rd) = bitselect(rn, rm, rd)
                c->localGet(rl->vecLocal[rn]); c->localGet(rl->vecLocal[rm]); c->localGet(rl->vecLocal[rd]);
                c->simd(0x52);
            } else {
                return false;
            }
            c->localSet(rl->vecLocal[rd]);
            return true;
        }
    }

    // 9. Advanced SIMD 128-bit (Q=1) Integer & Codec Three-Same Ops
    // Encoding: 0 Q U 01110 size(23:22) 1 Rm(20:16) opcode(15:11) 1 Rn(9:5) Rd(4:0)
    if ((raw & 0x9F200400u) == 0x0E200400u) {
        uint32_t Q = bits32(raw, 30, 30);
        uint32_t U = bits32(raw, 29, 29);
        uint32_t sz = bits32(raw, 23, 22);
        uint32_t opc = bits32(raw, 15, 11);
        if (Q == 1u) {
            uint32_t simdOp = 0;
            if (opc == 0x10u) { // ADD (U=0) / SUB (U=1)
                static constexpr uint32_t kAdd[4] = { 0x6E, 0x8E, 0xAE, 0xCE };
                static constexpr uint32_t kSub[4] = { 0x71, 0x91, 0xB1, 0xD1 };
                simdOp = U ? kSub[sz] : kAdd[sz];
            } else if (opc == 0x13u && U == 0u && (sz == 1u || sz == 2u)) { // MUL 8H/4S
                simdOp = (sz == 1u) ? 0x95u : 0xB5u;
            } else if (opc == 0x01u && sz <= 1u) { // SQADD (U=0) / UQADD (U=1) 16B/8H
                simdOp = (sz == 0u) ? (U ? 0x70u : 0x6Fu) : (U ? 0x90u : 0x8Fu);
            } else if (opc == 0x05u && sz <= 1u) { // SQSUB (U=0) / UQSUB (U=1) 16B/8H
                simdOp = (sz == 0u) ? (U ? 0x73u : 0x72u) : (U ? 0x93u : 0x92u);
            } else if (opc == 0x02u && U == 1u && sz <= 1u) { // URHADD 16B/8H -> avgr_u!
                simdOp = (sz == 0u) ? 0x7Bu : 0x9Bu;
            } else if (opc == 0x0Cu && sz < 3u) { // SMAX (U=0) / UMAX (U=1)
                static constexpr uint32_t kMaxS[3] = { 0x78, 0x98, 0xB8 };
                static constexpr uint32_t kMaxU[3] = { 0x79, 0x99, 0xB9 };
                simdOp = U ? kMaxU[sz] : kMaxS[sz];
            } else if (opc == 0x0Du && sz < 3u) { // SMIN (U=0) / UMIN (U=1)
                static constexpr uint32_t kMinS[3] = { 0x76, 0x96, 0xB6 };
                static constexpr uint32_t kMinU[3] = { 0x77, 0x97, 0xB7 };
                simdOp = U ? kMinU[sz] : kMinS[sz];
            } else if (opc == 0x11u && U == 1u) { // CMEQ
                static constexpr uint32_t kEq[4] = { 0x23, 0x2D, 0x37, 0xD6 };
                simdOp = kEq[sz];
            } else if (opc == 0x06u) { // CMGT (U=0) / CMHI (U=1)
                if (U == 0u) {
                    static constexpr uint32_t kGtS[4] = { 0x27, 0x31, 0x3B, 0xDA };
                    simdOp = kGtS[sz];
                } else if (sz < 3u) {
                    static constexpr uint32_t kGtU[3] = { 0x28, 0x32, 0x3C };
                    simdOp = kGtU[sz];
                }
            } else if (opc == 0x07u) { // CMGE (U=0) / CMHS (U=1)
                if (U == 0u) {
                    static constexpr uint32_t kGeS[4] = { 0x2B, 0x35, 0x3F, 0xDC };
                    simdOp = kGeS[sz];
                } else if (sz < 3u) {
                    static constexpr uint32_t kGeU[3] = { 0x2C, 0x36, 0x40 };
                    simdOp = kGeU[sz];
                }
            }
            if (simdOp != 0) {
                info.supported = true;
                info.readVec = (1u << rn) | (1u << rm);
                info.writeVec = (1u << rd);
                markAllVecNonScalar();
                if (dryRun) return true;
                c->localGet(rl->vecLocal[rn]);
                c->localGet(rl->vecLocal[rm]);
                c->simd(simdOp);
                c->localSet(rl->vecLocal[rd]);
                return true;
            }
            // SABD (U=0) / UABD (U=1): |a - b| = max(a, b) - min(a, b)
            if (opc == 0x0Eu && sz < 3u) {
                static constexpr uint32_t kMaxS[3] = { 0x78, 0x98, 0xB8 };
                static constexpr uint32_t kMaxU[3] = { 0x79, 0x99, 0xB9 };
                static constexpr uint32_t kMinS[3] = { 0x76, 0x96, 0xB6 };
                static constexpr uint32_t kMinU[3] = { 0x77, 0x97, 0xB7 };
                static constexpr uint32_t kSub[3]  = { 0x71, 0x91, 0xB1 };
                info.supported = true;
                info.readVec = (1u << rn) | (1u << rm);
                info.writeVec = (1u << rd);
                markAllVecNonScalar();
                if (dryRun) return true;
                c->localGet(rl->vecLocal[rn]); c->localGet(rl->vecLocal[rm]);
                c->simd(U ? kMaxU[sz] : kMaxS[sz]);
                c->localGet(rl->vecLocal[rn]); c->localGet(rl->vecLocal[rm]);
                c->simd(U ? kMinU[sz] : kMinS[sz]);
                c->simd(kSub[sz]);
                c->localSet(rl->vecLocal[rd]);
                return true;
            }

            // Floating-point 128-bit Vector (Q=1): FADD/FSUB/FMUL/FDIV/FMLA/FMLS/FMIN/FMAX (.4S / .2D)
            bool isD = (sz & 1u) != 0;
            uint32_t szHi = (sz >> 1) & 1u;
            if (opc == 0x1Au && U == 0u) { // FADD (szHi=0) / FSUB (szHi=1)
                info.supported = true; info.readVec = (1u << rn) | (1u << rm); info.writeVec = (1u << rd);
                markAllVecNonScalar();
                if (dryRun) return true;
                c->localGet(rl->vecLocal[rn]); c->localGet(rl->vecLocal[rm]);
                c->simd(szHi ? (isD ? 0xF1u : 0xE5u) : (isD ? 0xF0u : 0xE4u));
                c->localSet(rl->vecLocal[rd]);
                return true;
            }
            if (opc == 0x1Bu && U == 1u && szHi == 0u) { // FMUL
                info.supported = true; info.readVec = (1u << rn) | (1u << rm); info.writeVec = (1u << rd);
                markAllVecNonScalar();
                if (dryRun) return true;
                c->localGet(rl->vecLocal[rn]); c->localGet(rl->vecLocal[rm]);
                c->simd(isD ? 0xF2u : 0xE6u);
                c->localSet(rl->vecLocal[rd]);
                return true;
            }
            if (opc == 0x1Fu && U == 1u && szHi == 0u) { // FDIV
                info.supported = true; info.readVec = (1u << rn) | (1u << rm); info.writeVec = (1u << rd);
                markAllVecNonScalar();
                if (dryRun) return true;
                c->localGet(rl->vecLocal[rn]); c->localGet(rl->vecLocal[rm]);
                c->simd(isD ? 0xF3u : 0xE7u);
                c->localSet(rl->vecLocal[rd]);
                return true;
            }
            if (opc == 0x19u && U == 0u) { // FMLA (szHi=0) / FMLS (szHi=1)
                info.supported = true;
                info.readVec = (1u << rd) | (1u << rn) | (1u << rm);
                info.writeVec = (1u << rd);
                markAllVecNonScalar();
                if (dryRun) return true;
                c->localGet(rl->vecLocal[rd]);
                c->localGet(rl->vecLocal[rn]); c->localGet(rl->vecLocal[rm]);
                c->simd(isD ? 0xF2u : 0xE6u); // mul
                c->simd(szHi ? (isD ? 0xF1u : 0xE5u) : (isD ? 0xF0u : 0xE4u));
                c->localSet(rl->vecLocal[rd]);
                return true;
            }
            if ((opc == 0x1Eu || opc == 0x18u) && U == 0u) { // FMAX/FMIN/FMAXNM/FMINNM
                info.supported = true; info.readVec = (1u << rn) | (1u << rm); info.writeVec = (1u << rd);
                markAllVecNonScalar();
                if (dryRun) return true;
                c->localGet(rl->vecLocal[rn]); c->localGet(rl->vecLocal[rm]);
                c->simd(szHi ? (isD ? 0xF4u : 0xE8u) : (isD ? 0xF5u : 0xE9u));
                c->localSet(rl->vecLocal[rd]);
                return true;
            }
        }
    }

    // 10. Advanced SIMD 128-bit (Q=1) Two-Reg Misc: NOT/FABS/FNEG/FSQRT/SADDLP/UADDLP/SADALP/UADALP
    if ((raw & 0xBF3FFC00u) == 0x0E205800u && bits32(raw, 30, 30) == 1u && bits32(raw, 29, 29) == 1u) {
        // NOT Vd.16B, Vn.16B (0x6E205800)
        info.supported = true; info.readVec = (1u << rn); info.writeVec = (1u << rd);
        markAllVecNonScalar();
        if (dryRun) return true;
        c->localGet(rl->vecLocal[rn]); c->simd(0x4D); c->localSet(rl->vecLocal[rd]);
        return true;
    }
    if ((raw & 0x9FBFFC00u) == 0x0EA0F800u && bits32(raw, 30, 30) == 1u) {
        uint32_t U = bits32(raw, 29, 29);
        bool isD = bits32(raw, 22, 22) != 0;
        info.supported = true; info.readVec = (1u << rn); info.writeVec = (1u << rd);
        markAllVecNonScalar();
        if (dryRun) return true;
        c->localGet(rl->vecLocal[rn]);
        c->simd(U ? (isD ? 0xEDu : 0xE1u) : (isD ? 0xECu : 0xE0u));
        c->localSet(rl->vecLocal[rd]);
        return true;
    }
    if ((raw & 0xBFBFFC00u) == 0x2EA1F800u && bits32(raw, 30, 30) == 1u) {
        bool isD = bits32(raw, 22, 22) != 0;
        info.supported = true; info.readVec = (1u << rn); info.writeVec = (1u << rd);
        markAllVecNonScalar();
        if (dryRun) return true;
        c->localGet(rl->vecLocal[rn]); c->simd(isD ? 0xEFu : 0xE3u); c->localSet(rl->vecLocal[rd]);
        return true;
    }
    // SADDLP/UADDLP (opc=0x02) & SADALP/UADALP (opc=0x06): 0 Q U 01110 sz(23:22) 10000 opc(16:12) 10 Rn Rd
    if ((raw & 0x9F3E0C00u) == 0x0E200800u && bits32(raw, 30, 30) == 1u) {
        uint32_t U = bits32(raw, 29, 29);
        uint32_t sz = bits32(raw, 23, 22);
        uint32_t opc = bits32(raw, 16, 12);
        if ((opc == 0x02u || opc == 0x06u) && sz <= 1u) {
            uint32_t extOp = (sz == 0u) ? (U ? 0x7Du : 0x7Cu) : (U ? 0x7Fu : 0x7Eu);
            info.supported = true;
            info.readVec = (1u << rn) | (opc == 0x06u ? (1u << rd) : 0u);
            info.writeVec = (1u << rd);
            markAllVecNonScalar();
            if (dryRun) return true;
            if (opc == 0x06u) { // SADALP / UADALP: vd = vd + extadd_pairwise(vn)
                c->localGet(rl->vecLocal[rd]);
                c->localGet(rl->vecLocal[rn]);
                c->simd(extOp);
                c->simd(sz == 0u ? 0x8Eu : 0xAEu); // i16x8.add / i32x4.add
            } else { // SADDLP / UADDLP
                c->localGet(rl->vecLocal[rn]);
                c->simd(extOp);
            }
            c->localSet(rl->vecLocal[rd]);
            return true;
        }
    }

    // 10b. Advanced SIMD Across-Lanes (Q=1): UADDLV/SADDLV (opc=0x03), ADDV (opc=0x1B, U=0)
    // Encoding: 0 Q U 01110 sz(23:22) 11000 opc(16:12) 10 Rn(9:5) Rd(4:0)
    if ((raw & 0x9F3E0C00u) == 0x0E300800u && bits32(raw, 30, 30) == 1u) {
        uint32_t U = bits32(raw, 29, 29);
        uint32_t sz = bits32(raw, 23, 22);
        uint32_t opc = bits32(raw, 16, 12);
        if ((opc == 0x03u || (opc == 0x1Bu && U == 0u)) && sz <= 2u) {
            info.supported = true;
            info.readVec = (1u << rn);
            info.writeVec = (1u << rd);
            markAllVecNonScalar();
            if (dryRun) return true;
            c->localGet(rl->vecLocal[rn]);
            if (sz == 0u) {
                c->simd((opc == 0x03u && U == 0u) ? 0x7Cu : 0x7Du); // -> i16x8
                c->simd((opc == 0x03u && U == 0u) ? 0x7Eu : 0x7Fu); // -> i32x4
            } else if (sz == 1u) {
                c->simd((opc == 0x03u && U == 0u) ? 0x7Eu : 0x7Fu); // -> i32x4
            }
            c->localSet(FuncRegLayout::kLocTmpV);
            // Sum all 4 i32 lanes of kLocTmpV into i64 (signed for SADDLV, unsigned for UADDLV/ADDV)
            const bool signedSum = (opc == 0x03u && U == 0u);
            for (uint8_t lane = 0; lane < 4u; ++lane) {
                c->localGet(FuncRegLayout::kLocTmpV);
                c->simdLane(0x1B, lane); // i32x4.extract_lane
                c->u8(signedSum ? 0xAC : 0xAD); // i64.extend_i32_s / _u
                if (lane > 0u) c->u8(0x7C); // i64.add
            }
            if (opc == 0x1Bu) {
                // ADDV masks to lane width (B/H/S)
                if (sz == 0u)      { c->i64Const(0xFFLL); c->u8(0x83); }
                else if (sz == 1u) { c->i64Const(0xFFFFLL); c->u8(0x83); }
                else               { c->i64Const(0xFFFFFFFFLL); c->u8(0x83); }
            }
            c->localSet(FuncRegLayout::kLocR);
            c->v128ConstZero();
            c->localGet(FuncRegLayout::kLocR);
            c->simdLane(0x1E, 0); // i64x2.replace_lane 0
            c->localSet(rl->vecLocal[rd]);
            return true;
        }
    }

    // 10c. Advanced SIMD Modified Immediate: MOVI / MVNI / FMOV Vd.4S / Vd.2D, #imm (Q=0/1)
    // Encoding: 0 Q(30) op(29) 0111100000 abc(18:16) cmode(15:12) 01 defgh(9:5) Rd(4:0)
    if ((raw & 0x9FF80C00u) == 0x0F000400u) {
        uint32_t Q = bits32(raw, 30, 30);
        uint32_t op = bits32(raw, 29, 29);
        uint32_t cmode = bits32(raw, 15, 12);
        uint32_t imm8 = (bits32(raw, 18, 16) << 5) | bits32(raw, 9, 5);
        uint8_t bytes[16]{};
        bool matched = false;
        if ((cmode & 1u) == 0u && cmode <= 6u) { // MOVI/MVNI .4S/.2S LSL #(cmode*4)
            uint32_t val = imm8 << (cmode * 4u);
            if (op) val = ~val;
            for (int k = 0; k < 4; ++k) std::memcpy(bytes + k * 4, &val, 4);
            matched = true;
        } else if (cmode == 8u || cmode == 10u) { // MOVI/MVNI .8H/.4H LSL #((cmode-8)*4)
            uint16_t val = static_cast<uint16_t>(imm8 << ((cmode - 8u) * 4u));
            if (op) val = static_cast<uint16_t>(~val);
            for (int k = 0; k < 8; ++k) std::memcpy(bytes + k * 2, &val, 2);
            matched = true;
        } else if (cmode == 12u || cmode == 13u) { // MOVI/MVNI .4S/.2S MSL #8/#16
            uint32_t sh = (cmode == 12u) ? 8u : 16u;
            uint32_t val = (imm8 << sh) | ((1u << sh) - 1u);
            if (op) val = ~val;
            for (int k = 0; k < 4; ++k) std::memcpy(bytes + k * 4, &val, 4);
            matched = true;
        } else if (cmode == 14u && op == 0u) { // MOVI .16B/.8B
            std::memset(bytes, static_cast<uint8_t>(imm8), 16);
            matched = true;
        } else if (cmode == 14u && op == 1u) { // MOVI .2D/D (each bit expands to 0xFF or 0x00)
            for (int k = 0; k < 8; ++k) {
                uint8_t b = (imm8 & (1u << k)) ? 0xFFu : 0x00u;
                bytes[k] = b;
                bytes[k + 8] = b;
            }
            matched = true;
        } else if (cmode == 15u && op == 0u) { // FMOV .4S/.2S, #imm8
            uint32_t sign = (imm8 >> 7) & 1u;
            uint32_t expB = (imm8 >> 6) & 1u;
            uint32_t expRest = (imm8 >> 4) & 3u;
            uint32_t frac = imm8 & 0xFu;
            uint32_t exp8 = ((expB ^ 1u) << 7) | (expB ? 0x7Cu : 0x00u) | expRest;
            uint32_t u = (sign << 31) | (exp8 << 23) | (frac << 19);
            for (int k = 0; k < 4; ++k) std::memcpy(bytes + k * 4, &u, 4);
            matched = true;
        } else if (cmode == 15u && op == 1u && Q == 1u) { // FMOV .2D, #imm8
            uint32_t sign = (imm8 >> 7) & 1u;
            uint32_t expB = (imm8 >> 6) & 1u;
            uint32_t expRest = (imm8 >> 4) & 3u;
            uint32_t frac = imm8 & 0xFu;
            uint64_t exp11 = ((static_cast<uint64_t>(expB ^ 1u)) << 10) |
                             (expB ? 0x3FCULL : 0ULL) | expRest;
            uint64_t u = (static_cast<uint64_t>(sign) << 63) | (exp11 << 52) | (static_cast<uint64_t>(frac) << 48);
            std::memcpy(bytes, &u, 8);
            std::memcpy(bytes + 8, &u, 8);
            matched = true;
        }
        if (matched) {
            if (Q == 0u) std::memset(bytes + 8, 0, 8);
            bool isZeroD = (Q == 0u && op == 1u && cmode == 14u && imm8 == 0u);
            info.supported = true;
            info.writeVec = (1u << rd);
            if (!isZeroD) markAllVecNonScalar();
            if (dryRun) return true;
            if (isZeroD && rl->isScalarF32(rd)) {
                c->f32Const(0.0f);
                c->localSet(rl->vecLocal[rd]);
            } else if (isZeroD && rl->isScalarF64(rd)) {
                c->f64Const(0.0);
                c->localSet(rl->vecLocal[rd]);
            } else {
                c->v128ConstBytes(bytes);
                c->localSet(rl->vecLocal[rd]);
            }
            return true;
        }
    }

    // 10d. Advanced SIMD DUP (element): DUP Vd.T, Vn.Ts[index] (Q=0/1)
    // Encoding: 0 Q(30) 0 01110000 imm5(20:16) 000001 Rn(9:5) Rd(4:0)
    if ((raw & 0xBFE0FC00u) == 0x0E000400u) {
        uint32_t Q = bits32(raw, 30, 30);
        uint32_t imm5 = bits32(raw, 20, 16);
        uint32_t esz = 0, idx = 0;
        if (imm5 & 1u)      { esz = 1u; idx = imm5 >> 1; }
        else if (imm5 & 2u) { esz = 2u; idx = imm5 >> 2; }
        else if (imm5 & 4u) { esz = 4u; idx = imm5 >> 3; }
        else if (imm5 & 8u) { esz = 8u; idx = imm5 >> 4; }
        if (esz != 0u && (Q == 1u || esz <= 4u) && (idx + 1u) * esz <= 16u) {
            info.supported = true;
            info.readVec = (1u << rn);
            info.writeVec = (1u << rd);
            markAllVecNonScalar();
            if (dryRun) return true;
            uint8_t lanes[16];
            uint32_t baseByte = idx * esz;
            for (uint32_t k = 0; k < 16u; ++k) {
                if (Q == 0u && k >= 8u) lanes[k] = 16u; // zero from second v128
                else lanes[k] = static_cast<uint8_t>(baseByte + (k % esz));
            }
            c->localGet(rl->vecLocal[rn]);
            if (Q == 0u) c->v128ConstZero();
            else         c->localGet(rl->vecLocal[rn]);
            c->simdShuffle(lanes);
            c->localSet(rl->vecLocal[rd]);
            return true;
        }
    }

    // 10e. Advanced SIMD UMOV / SMOV (element -> GPR): 0 Q 0 01110000 imm5 001 op(12) 11 Rn Rd
    if ((raw & 0xBFE0EC00u) == 0x0E002C00u) {
        uint32_t Q = bits32(raw, 30, 30);
        uint32_t isU = bits32(raw, 12, 12); // 1=UMOV, 0=SMOV
        uint32_t imm5 = bits32(raw, 20, 16);
        uint32_t esz = 0, idx = 0;
        if (imm5 & 1u)      { esz = 1u; idx = imm5 >> 1; }
        else if (imm5 & 2u) { esz = 2u; idx = imm5 >> 2; }
        else if (imm5 & 4u) { esz = 4u; idx = imm5 >> 3; }
        else if (imm5 & 8u && Q == 1u && isU == 1u) { esz = 8u; idx = imm5 >> 4; }
        if (esz != 0u && (idx + 1u) * esz <= 16u) {
            info.supported = true;
            info.readVec = (1u << rn);
            if (rd < 31) info.writeGpr = (1u << rd);
            markAllVecNonScalar();
            if (dryRun) return true;
            c->localGet(rl->vecLocal[rn]);
            if (esz == 1u)      { c->simdLane(isU ? 0x16u : 0x15u, static_cast<uint8_t>(idx)); c->u8(isU ? 0xAD : 0xAC); }
            else if (esz == 2u) { c->simdLane(isU ? 0x19u : 0x18u, static_cast<uint8_t>(idx)); c->u8(isU ? 0xAD : 0xAC); }
            else if (esz == 4u) { c->simdLane(0x1Bu, static_cast<uint8_t>(idx)); c->u8(isU ? 0xAD : 0xAC); }
            else                { c->simdLane(0x1Du, static_cast<uint8_t>(idx)); }
            emitSetXFromTop(*c, *rl, rd, Q != 0u, false);
            return true;
        }
    }

    // 11. DUP Vd.<T>, Rn (general register broadcast, Q=1): 01001110000 imm5(20:16) 000011 Rn Rd
    if ((raw & 0xFFE0FC00u) == 0x4E000C00u) {
        uint32_t imm5 = bits32(raw, 20, 16);
        uint32_t splatOp = 0;
        bool is64Lane = false;
        if (imm5 & 1u)      splatOp = 0x0Fu; // i8x16.splat
        else if (imm5 & 2u) splatOp = 0x10u; // i16x8.splat
        else if (imm5 & 4u) splatOp = 0x11u; // i32x4.splat
        else if (imm5 & 8u) { splatOp = 0x12u; is64Lane = true; } // i64x2.splat
        if (splatOp) {
            info.supported = true;
            if (rn < 31) info.readGpr = (1u << rn);
            info.writeVec = (1u << rd);
            markAllVecNonScalar();
            if (dryRun) return true;
            emitGetX(*c, *rl, rn, false);
            if (!is64Lane) c->u8(0xA7); // i32.wrap_i64
            c->simd(splatOp);
            c->localSet(rl->vecLocal[rd]);
            return true;
        }
    }

    // 12. LD1 / ST1 single 128-bit register ({Vt.16B/8H/4S/2D}, [Xn] / [Xn], #16)
    if (bits32(raw, 30, 30) == 1u && ((raw & 0xFFBFFC00u) == 0x4C007000u ||
                                      (raw & 0xFFBFFC00u) == 0x4C9F7000u)) {
        bool isLoad = bits32(raw, 22, 22) != 0;
        bool postInc = bits32(raw, 23, 23) != 0;
        info.supported = true;
        if (rn == 31) { info.usesSp = true; if (postInc) info.writesSp = true; }
        else { info.readGpr = (1u << rn); if (postInc) info.writeGpr = (1u << rn); }
        if (isLoad) info.writeVec = (1u << rd);
        else        info.readVec = (1u << rd);
        markAllVecNonScalar();
        if (dryRun) return true;
        emitGetX(*c, *rl, rn, true);
        c->localSet(FuncRegLayout::kLocB);
        if (isLoad) {
            emitMemLoadVec(*c, *opts, *rl, *layout, insRelOff, 16);
            c->localSet(rl->vecLocal[rd]);
        } else {
            emitMemStoreVec(*c, *opts, *rl, *layout, insRelOff, 16, rl->vecLocal[rd]);
        }
        if (postInc) {
            c->localGet(FuncRegLayout::kLocB);
            c->i64Const(16); c->u8(0x7C);
            emitSetXFromTop(*c, *rl, rn, true, true);
        }
        return true;
    }

    return false;
}

// =============================================================================
// Opt 3b: Shared-Memory Atomics 1:1 Mapping on 4 GiB shared mem0
// =============================================================================
void emitAtomicLoad(WasmBuf& c, const WasmAotCompileOptions& opts, const FuncRegLayout& rl,
                    const ChunkLayout& layout, uint32_t insRelOff, uint8_t memSize) {
    if (!opts.sharedMem0 || !opts.enableAtomics) {
        emitMemLoad64(c, opts, rl, layout, insRelOff, memSize, false);
        return;
    }
    emitFastAddrCheck(c, FuncRegLayout::kLocB, 0x240000u);
    // Natural alignment check for Wasm Atomics: (addr & (memSize - 1)) == 0
    if (memSize > 1) {
        c.localGet(FuncRegLayout::kLocTmpI32);
        c.i32Const(memSize - 1);
        c.u8(0x71); c.u8(0x45); // aligned == 0
        c.u8(0x71);
    }
    c.u8(0x04); c.u8(0x7E); // if (result i64)
    c.localGet(FuncRegLayout::kLocTmpI32);
    if (memSize == 1)      { c.atomicMem0(0x12, 0); c.u8(0xAD); } // i32.atomic.load8_u -> i64
    else if (memSize == 2) { c.atomicMem0(0x13, 1); c.u8(0xAD); } // i32.atomic.load16_u -> i64
    else if (memSize == 4) { c.atomicMem0(0x10, 2); c.u8(0xAD); } // i32.atomic.load -> i64
    else                   { c.atomicMem0(0x11, 3); }             // i64.atomic.load
    c.u8(0x05);
    emitBailoutReturn(c, opts, rl, insRelOff, opts.statusPaused);
    c.i64Const(0);
    c.u8(0x0B);
}

void emitAtomicStore(WasmBuf& c, const WasmAotCompileOptions& opts, const FuncRegLayout& rl,
                     const ChunkLayout& layout, uint32_t insRelOff, uint8_t memSize, uint32_t locVal) {
    if (!opts.sharedMem0 || !opts.enableAtomics) {
        emitMemStore64(c, opts, rl, layout, insRelOff, memSize, locVal);
        return;
    }
    emitFastAddrCheck(c, FuncRegLayout::kLocB, 0x400000u);
    if (memSize > 1) {
        c.localGet(FuncRegLayout::kLocTmpI32);
        c.i32Const(memSize - 1);
        c.u8(0x71); c.u8(0x45);
        c.u8(0x71);
    }
    c.u8(0x04); c.u8(0x40);
    c.localGet(FuncRegLayout::kLocTmpI32);
    c.localGet(locVal);
    if (memSize == 1)      { c.u8(0xA7); c.atomicMem0(0x19, 0); }
    else if (memSize == 2) { c.u8(0xA7); c.atomicMem0(0x1A, 1); }
    else if (memSize == 4) { c.u8(0xA7); c.atomicMem0(0x17, 2); }
    else                   { c.atomicMem0(0x18, 3); }
    c.u8(0x05);
    emitBailoutReturn(c, opts, rl, insRelOff, opts.statusPaused);
    c.u8(0x0B);
}

// =============================================================================
// Inline Leaf libc/libm Helpers (0 external exits, hardware memory.copy/fill!)
// =============================================================================
AotLeafLibcKind matchInlineLeafLibc(const char* symName) {
    if (!symName || !symName[0]) return AotLeafLibcKind::kNone;
    if (std::strcmp(symName, "memcpy") == 0 || std::strcmp(symName, "__memcpy_chk") == 0)
        return AotLeafLibcKind::kMemcpy;
    if (std::strcmp(symName, "memmove") == 0 || std::strcmp(symName, "__memmove_chk") == 0)
        return AotLeafLibcKind::kMemmove;
    if (std::strcmp(symName, "memset") == 0 || std::strcmp(symName, "__memset_chk") == 0)
        return AotLeafLibcKind::kMemset;
    if (std::strcmp(symName, "memcmp") == 0)  return AotLeafLibcKind::kMemcmp;
    if (std::strcmp(symName, "strlen") == 0)  return AotLeafLibcKind::kStrlen;
    if (std::strcmp(symName, "strcmp") == 0)  return AotLeafLibcKind::kStrcmp;
    if (std::strcmp(symName, "fabs") == 0)    return AotLeafLibcKind::kFabs;
    if (std::strcmp(symName, "fabsf") == 0)   return AotLeafLibcKind::kFabsf;
    if (std::strcmp(symName, "sqrt") == 0)    return AotLeafLibcKind::kSqrt;
    if (std::strcmp(symName, "sqrtf") == 0)   return AotLeafLibcKind::kSqrtf;
    if (std::strcmp(symName, "floor") == 0)   return AotLeafLibcKind::kFloor;
    if (std::strcmp(symName, "floorf") == 0)  return AotLeafLibcKind::kFloorf;
    if (std::strcmp(symName, "ceil") == 0)    return AotLeafLibcKind::kCeil;
    if (std::strcmp(symName, "ceilf") == 0)   return AotLeafLibcKind::kCeilf;
    if (std::strcmp(symName, "trunc") == 0)   return AotLeafLibcKind::kTrunc;
    if (std::strcmp(symName, "truncf") == 0)  return AotLeafLibcKind::kTruncf;
    if (std::strcmp(symName, "round") == 0 || std::strcmp(symName, "rint") == 0)
        return AotLeafLibcKind::kRound;
    if (std::strcmp(symName, "roundf") == 0 || std::strcmp(symName, "rintf") == 0)
        return AotLeafLibcKind::kRoundf;
    if (std::strcmp(symName, "fmin") == 0)    return AotLeafLibcKind::kFmin;
    if (std::strcmp(symName, "fminf") == 0)   return AotLeafLibcKind::kFminf;
    if (std::strcmp(symName, "fmax") == 0)    return AotLeafLibcKind::kFmax;
    if (std::strcmp(symName, "fmaxf") == 0)   return AotLeafLibcKind::kFmaxf;
    return AotLeafLibcKind::kNone;
}

bool isInlineFpMath(AotLeafLibcKind k) {
    return k >= AotLeafLibcKind::kFabs && k <= AotLeafLibcKind::kFmaxf;
}

// Emit balanced binary search tree over sorted (relOff, tableIdx) pairs -> returns tableIdx or -1
void emitBinaryResolveNode(WasmBuf& c, const std::vector<std::pair<uint32_t, uint32_t>>& pairs,
                           size_t lo, size_t hi) {
    if (lo >= hi) {
        c.i32Const(-1);
        return;
    }
    if (hi - lo == 1) {
        c.localGet(0);
        c.i32Const(static_cast<int32_t>(pairs[lo].first));
        c.u8(0x46); // i32.eq
        c.u8(0x04); c.u8(0x7F);
        c.i32Const(static_cast<int32_t>(pairs[lo].second));
        c.u8(0x05);
        c.i32Const(-1);
        c.u8(0x0B);
        return;
    }
    size_t mid = lo + (hi - lo) / 2;
    c.localGet(0);
    c.i32Const(static_cast<int32_t>(pairs[mid].first));
    c.u8(0x49); // i32.lt_u
    c.u8(0x04); c.u8(0x7F);
    emitBinaryResolveNode(c, pairs, lo, mid);
    c.u8(0x05);
    emitBinaryResolveNode(c, pairs, mid, hi);
    c.u8(0x0B);
}

WasmBuf buildResolveLocalFunc(const std::vector<uint32_t>& sortedRels) {
    WasmBuf c;
    c.u32(0); // 0 extra locals; param 0 = rel (i32)
    const size_t n = sortedRels.size();
    // O(1) br_table hash dispatch for chunks with 4..512 functions (eliminates
    // unpredictable binary-search branches on polymorphic vtable/BLR dispatch!).
    if (n >= 4u && n <= 512u) {
        uint32_t shiftBits = 3u; // M = 8..1024
        while ((1u << shiftBits) < n * 2u && shiftBits < 10u) ++shiftBits;
        const uint32_t M = 1u << shiftBits;
        const uint32_t rshift = 32u - shiftBits;
        static constexpr uint32_t kMults[4] = {
            0x9e3779b1u, 0x85ebca6bu, 0xc2b2ae35u, 0x27d4eb2fu
        };
        uint32_t bestMult = kMults[0];
        size_t bestMax = SIZE_MAX;
        std::vector<std::vector<std::pair<uint32_t, uint32_t>>> bestBuckets;
        for (uint32_t mult : kMults) {
            std::vector<std::vector<std::pair<uint32_t, uint32_t>>> bkts(M);
            size_t curMax = 0;
            for (size_t i = 0; i < n; ++i) {
                uint32_t h = static_cast<uint32_t>(((sortedRels[i] >> 2) * mult) >> rshift);
                bkts[h].push_back({sortedRels[i], static_cast<uint32_t>(i)});
                if (bkts[h].size() > curMax) curMax = bkts[h].size();
            }
            if (curMax < bestMax) {
                bestMax = curMax;
                bestMult = mult;
                bestBuckets = std::move(bkts);
                if (bestMax <= 1u) break;
            }
        }
        // Assign dense block indices 1..B to non-empty buckets; 0 = empty ($miss).
        std::vector<uint32_t> nonEmptyList;
        nonEmptyList.reserve(n);
        std::vector<uint32_t> slotTarget(M, 0u);
        for (uint32_t s = 0; s < M; ++s) {
            if (!bestBuckets[s].empty()) {
                nonEmptyList.push_back(s);
                slotTarget[s] = static_cast<uint32_t>(nonEmptyList.size()); // 1..B
            }
        }
        const uint32_t B = static_cast<uint32_t>(nonEmptyList.size());
        // Open (B + 1) nested void blocks: depth 0 = $miss, depth 1..B = bucket 0..B-1
        for (uint32_t k = 0; k <= B; ++k) {
            c.u8(0x02); c.u8(0x40);
        }
        // hash = ((rel >> 2) * bestMult) >>> rshift
        c.localGet(0);
        c.i32Const(2);
        c.u8(0x76); // i32.shr_u
        c.i32Const(static_cast<int32_t>(bestMult));
        c.u8(0x6C); // i32.mul
        c.i32Const(static_cast<int32_t>(rshift));
        c.u8(0x76); // i32.shr_u
        c.u8(0x0E); // br_table
        c.u32(M);
        for (uint32_t s = 0; s < M; ++s) c.u32(slotTarget[s]);
        c.u32(0u); // default -> $miss
        // Close $miss (depth 0)
        c.u8(0x0B);
        c.i32Const(-1);
        c.u8(0x0F); // return -1
        // Close each non-empty bucket block 0..B-1
        for (uint32_t k = 0; k < B; ++k) {
            c.u8(0x0B);
            const auto& entries = bestBuckets[nonEmptyList[k]];
            for (const auto& kv : entries) {
                c.localGet(0);
                c.i32Const(static_cast<int32_t>(kv.first));
                c.u8(0x46); // i32.eq
                c.u8(0x04); c.u8(0x40);
                c.i32Const(static_cast<int32_t>(kv.second));
                c.u8(0x0F); // return tableIdx
                c.u8(0x0B);
            }
            c.i32Const(-1);
            c.u8(0x0F); // return -1
        }
        c.i32Const(-1);
        c.u8(0x0B);
        return c;
    }
    std::vector<std::pair<uint32_t, uint32_t>> pairs;
    pairs.reserve(n);
    for (size_t i = 0; i < n; ++i) pairs.push_back({sortedRels[i], static_cast<uint32_t>(i)});
    std::sort(pairs.begin(), pairs.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    emitBinaryResolveNode(c, pairs, 0, n);
    c.u8(0x0B);
    return c;
}

// =============================================================================
// Wave 4: Pure-ALU Register-ABI Fast-Leaf Compiler ((i64,i64,i64,i64) -> i64)
// Compiles pure register-only ARM64 leaf functions (e.g. C++ virtual methods,
// hash/transform/getter callbacks) with ZERO mem1 loads/stores & ZERO status checks!
// =============================================================================
struct FastLeafCompiled {
    bool ok = false;
    uint32_t readArgMask = 0;  // subset of 0x0F (x0..x3) read before written
    uint32_t clobberMask = 0;  // subset of 0x0007FFFE (x1..x18) written
    WasmBuf body;
};

FastLeafCompiled tryCompileFastLeaf(uint32_t funcRelOff, const uint8_t* code, uint32_t byteSize) {
    FastLeafCompiled res{};
    if (!code || byteSize < 4u || byteSize > 256u || (byteSize & 3u) != 0u) return res;
    const uint32_t nInsns = byteSize >> 2;
    std::vector<Arm64Insn> insns(nInsns);
    for (uint32_t i = 0; i < nInsns; ++i) {
        uint32_t raw = 0;
        std::memcpy(&raw, code + i * 4u, 4);
        insns[i] = decodeArm64Insn(raw, funcRelOff + i * 4u);
    }
    if (insns[nInsns - 1u].op != Arm64Op::kRet || insns[nInsns - 1u].rn != 30u) return res;

    uint32_t writtenSoFar = 0u;
    uint32_t readBeforeWrite = 0u;
    uint32_t allWritten = 0u;
    auto checkRead = [&](uint8_t r) -> bool {
        if (r == 31u) return true; // XZR
        uint32_t bit = 1u << r;
        if ((writtenSoFar & bit) == 0u) {
            if (r > 3u) return false; // reads non-arg reg (x4..x30) before writing it!
            readBeforeWrite |= bit;
        }
        return true;
    };
    auto checkWrite = [&](uint8_t r) -> bool {
        if (r == 31u) return true; // XZR sink
        if (r > 18u) return false; // never allow modifying callee-saved x19..x30
        uint32_t bit = 1u << r;
        writtenSoFar |= bit;
        allWritten |= bit;
        return true;
    };

    for (uint32_t i = 0; i + 1u < nInsns; ++i) {
        const auto& ins = insns[i];
        if (ins.setFlags) return res;
        switch (ins.op) {
            case Arm64Op::kNop: break;
            case Arm64Op::kAdr:
            case Arm64Op::kMovz:
            case Arm64Op::kMovn:
                if (!checkWrite(ins.rd)) return res;
                break;
            case Arm64Op::kMovk:
                if (!checkRead(ins.rd) || !checkWrite(ins.rd)) return res;
                break;
            case Arm64Op::kAddImm: case Arm64Op::kSubImm:
            case Arm64Op::kAndImm: case Arm64Op::kOrrImm: case Arm64Op::kEorImm:
            case Arm64Op::kUbfm: case Arm64Op::kSbfm:
                if ((ins.op == Arm64Op::kAddImm || ins.op == Arm64Op::kSubImm) &&
                    (ins.rn == 31u || ins.rd == 31u)) return res; // SP!
                if (!checkRead(ins.rn) || !checkWrite(ins.rd)) return res;
                break;
            case Arm64Op::kBfm:
                if (!checkRead(ins.rd) || !checkRead(ins.rn) || !checkWrite(ins.rd)) return res;
                break;
            case Arm64Op::kAddReg: case Arm64Op::kSubReg:
            case Arm64Op::kAndReg: case Arm64Op::kOrrReg: case Arm64Op::kEorReg:
            case Arm64Op::kLslv: case Arm64Op::kLsrv: case Arm64Op::kAsrv: case Arm64Op::kRorv:
            case Arm64Op::kExtr:
                if (!checkRead(ins.rn) || !checkRead(ins.rm) || !checkWrite(ins.rd)) return res;
                break;
            case Arm64Op::kAddExt: case Arm64Op::kSubExt:
                if (ins.rn == 31u || ins.rd == 31u) return res; // SP!
                if (!checkRead(ins.rn) || !checkRead(ins.rm) || !checkWrite(ins.rd)) return res;
                break;
            case Arm64Op::kMadd: case Arm64Op::kMsub:
                if (!checkRead(ins.rn) || !checkRead(ins.rm) || !checkRead(ins.ra) || !checkWrite(ins.rd)) return res;
                break;
            default:
                return res;
        }
    }

    // Params 0..3 = x0..x3; allocate extra i64 locals for written scratch regs in x4..x18
    uint32_t locMap[19];
    for (uint32_t r = 0; r < 4u; ++r) locMap[r] = r;
    uint32_t extraLocs = 0u;
    for (uint32_t r = 4u; r < 19u; ++r) {
        if (allWritten & (1u << r)) locMap[r] = 4u + extraLocs++;
        else locMap[r] = ~0u;
    }

    WasmBuf& b = res.body;
    if (extraLocs > 0u) {
        b.u32(1);
        b.u32(extraLocs); b.u8(0x7E); // i64
    } else {
        b.u32(0);
    }

    auto getR = [&](uint8_t r) {
        if (r == 31u) b.i64Const(0);
        else b.localGet(locMap[r]);
    };
    auto setR = [&](uint8_t r, bool is64) {
        if (r == 31u) { b.u8(0x1A); return; }
        if (!is64) { b.i64Const(0xFFFFFFFFLL); b.u8(0x83); }
        b.localSet(locMap[r]);
    };

    // Track compile-time constant registers in Fast-Leaf to fold MOVZ + MOVK* into 1 i64.const!
    bool regIsConst[19]{};
    uint64_t regConstVal[19]{};
    // Pre-mark MOVZ/MOVN followed by MOVK(s) on the same reg with no intervening reads of that reg
    std::vector<uint8_t> skipConstInit(nInsns, 0u);
    std::vector<uint8_t> emitFoldedConst(nInsns, 0u);
    std::vector<uint64_t> foldedConstVal(nInsns, 0ULL);
    for (uint32_t i = 0; i + 1u < nInsns; ++i) {
        const auto& ins = insns[i];
        if ((ins.op == Arm64Op::kMovz || ins.op == Arm64Op::kMovn) && ins.rd < 19u) {
            uint64_t curVal = (ins.op == Arm64Op::kMovz)
                ? (ins.imm << ins.shiftAmt)
                : ~(ins.imm << ins.shiftAmt);
            if (!ins.is64) curVal &= 0xFFFFFFFFULL;
            uint8_t targetR = ins.rd;
            uint32_t lastMovk = i;
            bool okFold = true;
            for (uint32_t j = i + 1u; j + 1u < nInsns; ++j) {
                const auto& nj = insns[j];
                if (nj.op == Arm64Op::kMovk && nj.rd == targetR) {
                    uint64_t m = ~(0xFFFFULL << nj.shiftAmt);
                    curVal = (curVal & m) | (nj.imm << nj.shiftAmt);
                    if (!nj.is64) curVal &= 0xFFFFFFFFULL;
                    lastMovk = j;
                } else {
                    // Stop if nj reads or writes targetR
                    bool readsT = (nj.rn == targetR || nj.rm == targetR ||
                                   ((nj.op == Arm64Op::kMadd || nj.op == Arm64Op::kMsub) && nj.ra == targetR) ||
                                   ((nj.op == Arm64Op::kMovk || nj.op == Arm64Op::kBfm) && nj.rd == targetR));
                    bool writesT = (nj.rd == targetR);
                    if (readsT || writesT) break;
                }
            }
            if (okFold && lastMovk > i) {
                skipConstInit[i] = 1u;
                for (uint32_t j = i + 1u; j < lastMovk; ++j) {
                    if (insns[j].op == Arm64Op::kMovk && insns[j].rd == targetR) skipConstInit[j] = 1u;
                }
                emitFoldedConst[lastMovk] = 1u;
                foldedConstVal[lastMovk] = curVal;
            }
        }
    }
    (void)regIsConst; (void)regConstVal;

    for (uint32_t i = 0; i + 1u < nInsns; ++i) {
        if (skipConstInit[i]) continue;
        const auto& ins = insns[i];
        const bool is64 = (ins.is64 != 0);
        if (emitFoldedConst[i]) {
            b.i64Const(static_cast<int64_t>(foldedConstVal[i]));
            setR(ins.rd, true);
            continue;
        }
        switch (ins.op) {
            case Arm64Op::kNop: break;
            case Arm64Op::kAdr:
                emitPicAddr(b, static_cast<int64_t>(ins.imm));
                setR(ins.rd, true);
                break;
            case Arm64Op::kMovz:
                b.i64Const(static_cast<int64_t>(ins.imm << ins.shiftAmt));
                setR(ins.rd, is64);
                break;
            case Arm64Op::kMovn: {
                uint64_t v = ~(ins.imm << ins.shiftAmt);
                if (!is64) v &= 0xFFFFFFFFULL;
                b.i64Const(static_cast<int64_t>(v));
                setR(ins.rd, is64);
                break;
            }
            case Arm64Op::kMovk: {
                uint64_t m = ~(0xFFFFULL << ins.shiftAmt);
                getR(ins.rd);
                b.i64Const(static_cast<int64_t>(m)); b.u8(0x83);
                b.i64Const(static_cast<int64_t>(ins.imm << ins.shiftAmt)); b.u8(0x84);
                setR(ins.rd, is64);
                break;
            }
            case Arm64Op::kAddImm:
            case Arm64Op::kSubImm:
                getR(ins.rn);
                b.i64Const(static_cast<int64_t>(ins.imm));
                b.u8(ins.op == Arm64Op::kSubImm ? 0x7D : 0x7C);
                setR(ins.rd, is64);
                break;
            case Arm64Op::kAndImm:
            case Arm64Op::kOrrImm:
            case Arm64Op::kEorImm:
                getR(ins.rn);
                b.i64Const(static_cast<int64_t>(ins.imm));
                b.u8(ins.op == Arm64Op::kAndImm ? 0x83 : (ins.op == Arm64Op::kOrrImm ? 0x84 : 0x85));
                setR(ins.rd, is64);
                break;
            case Arm64Op::kAddReg:
            case Arm64Op::kSubReg:
                getR(ins.rn);
                getR(ins.rm);
                emitShiftVal(b, is64, ins.shiftType, ins.shiftAmt);
                b.u8(ins.op == Arm64Op::kSubReg ? 0x7D : 0x7C);
                setR(ins.rd, is64);
                break;
            case Arm64Op::kAddExt:
            case Arm64Op::kSubExt:
                getR(ins.rn);
                getR(ins.rm);
                emitExtendVal(b, ins.extType, ins.shiftAmt);
                b.u8(ins.op == Arm64Op::kSubExt ? 0x7D : 0x7C);
                setR(ins.rd, is64);
                break;
            case Arm64Op::kAndReg:
            case Arm64Op::kOrrReg:
            case Arm64Op::kEorReg:
                getR(ins.rn);
                getR(ins.rm);
                emitShiftVal(b, is64, ins.shiftType, ins.shiftAmt);
                if (ins.invRm) { b.i64Const(-1); b.u8(0x85); }
                b.u8(ins.op == Arm64Op::kAndReg ? 0x83 : (ins.op == Arm64Op::kOrrReg ? 0x84 : 0x85));
                setR(ins.rd, is64);
                break;
            case Arm64Op::kMadd:
            case Arm64Op::kMsub:
                getR(ins.ra);
                getR(ins.rn);
                getR(ins.rm);
                b.u8(0x7E);
                b.u8(ins.op == Arm64Op::kMsub ? 0x7D : 0x7C);
                setR(ins.rd, is64);
                break;
            case Arm64Op::kLslv:
            case Arm64Op::kLsrv:
            case Arm64Op::kAsrv:
            case Arm64Op::kRorv:
                getR(ins.rn);
                if (!is64) b.u8(0xA7);
                getR(ins.rm);
                if (!is64) {
                    b.u8(0xA7);
                    if (ins.op == Arm64Op::kLslv) b.u8(0x74);
                    else if (ins.op == Arm64Op::kLsrv) b.u8(0x76);
                    else if (ins.op == Arm64Op::kAsrv) b.u8(0x75);
                    else b.u8(0x78);
                    b.u8(0xAD);
                } else {
                    if (ins.op == Arm64Op::kLslv) b.u8(0x86);
                    else if (ins.op == Arm64Op::kLsrv) b.u8(0x88);
                    else if (ins.op == Arm64Op::kAsrv) b.u8(0x87);
                    else b.u8(0x8A);
                }
                setR(ins.rd, is64);
                break;
            case Arm64Op::kUbfm:
            case Arm64Op::kSbfm: {
                const bool isS = (ins.op == Arm64Op::kSbfm);
                const uint32_t width = is64 ? 64u : 32u;
                const uint32_t r = ins.immr;
                const uint32_t s = ins.imms;
                getR(ins.rn);
                if (!is64) { b.i64Const(0xFFFFFFFFLL); b.u8(0x83); }
                if (s >= r) {
                    uint32_t fieldW = s - r + 1u;
                    if (isS) {
                        uint32_t shl = 64u - (r + fieldW);
                        if (shl > 0) { b.i64Const(shl); b.u8(0x86); }
                        b.i64Const(64u - fieldW); b.u8(0x87);
                    } else {
                        if (r > 0) { b.i64Const(r); b.u8(0x88); }
                        if (fieldW < 64u) {
                            b.i64Const(static_cast<int64_t>((1ULL << fieldW) - 1ULL));
                            b.u8(0x83);
                        }
                    }
                } else {
                    uint32_t shl = width - r;
                    uint32_t fieldW = s + 1u;
                    if (isS) {
                        b.i64Const(64u - fieldW); b.u8(0x86);
                        b.i64Const(64u - fieldW - shl); b.u8(0x87);
                    } else {
                        if (fieldW < 64u) {
                            b.i64Const(static_cast<int64_t>((1ULL << fieldW) - 1ULL));
                            b.u8(0x83);
                        }
                        b.i64Const(shl); b.u8(0x86);
                    }
                }
                setR(ins.rd, is64);
                break;
            }
            case Arm64Op::kBfm: {
                const uint32_t width = is64 ? 64u : 32u;
                const uint32_t r = ins.immr;
                const uint32_t s = ins.imms;
                getR(ins.rd);
                if (!is64) { b.i64Const(0xFFFFFFFFLL); b.u8(0x83); }
                if (s >= r) {
                    uint32_t fw = s - r + 1u;
                    uint64_t m = (fw >= 64u) ? ~0ULL : ((1ULL << fw) - 1ULL);
                    b.i64Const(static_cast<int64_t>(~m)); b.u8(0x83);
                    getR(ins.rn);
                    if (r > 0) { b.i64Const(r); b.u8(0x88); }
                    b.i64Const(static_cast<int64_t>(m)); b.u8(0x83);
                    b.u8(0x84);
                } else {
                    uint32_t shl = width - r;
                    uint32_t fw = s + 1u;
                    uint64_t m = (fw >= 64u) ? ~0ULL : ((1ULL << fw) - 1ULL);
                    b.i64Const(static_cast<int64_t>(~(m << shl))); b.u8(0x83);
                    getR(ins.rn);
                    b.i64Const(static_cast<int64_t>(m)); b.u8(0x83);
                    b.i64Const(shl); b.u8(0x86);
                    b.u8(0x84);
                }
                setR(ins.rd, is64);
                break;
            }
            case Arm64Op::kExtr: {
                uint32_t sh = ins.shiftAmt;
                if (sh == 0) {
                    getR(ins.rm);
                } else if (ins.rn == ins.rm) {
                    getR(ins.rm);
                    if (!is64) { b.u8(0xA7); b.i32Const(sh); b.u8(0x78); b.u8(0xAD); }
                    else       { b.i64Const(sh); b.u8(0x8A); }
                } else {
                    uint32_t w = is64 ? 64u : 32u;
                    getR(ins.rm);
                    if (!is64) { b.i64Const(0xFFFFFFFFLL); b.u8(0x83); }
                    b.i64Const(sh); b.u8(0x88);
                    getR(ins.rn);
                    b.i64Const(w - sh); b.u8(0x86);
                    b.u8(0x84);
                }
                setR(ins.rd, is64);
                break;
            }
            default:
                return res;
        }
    }
    b.localGet(0); // return x0
    b.u8(0x0B);    // end
    res.ok = true;
    res.readArgMask = readBeforeWrite & 0x0Fu;
    res.clobberMask = allWritten & ~1u;
    return res;
}

WasmBuf buildMemcpyOrMoveHelper(const WasmAotCompileOptions& opts, const ChunkLayout& layout, bool isMove) {
    (void)isMove; // Wasm memory.copy handles overlapping regions identically to memmove!
    WasmBuf c;
    // Locals: 0=dst(i64), 1=src(i64), 2=len(i64), 3=i(i64), 4=tmp(i64)
    c.u32(1); c.u32(5); c.u8(0x7E);
    c.i32Const(0); c.loadMem1I64(opts.regXOff + 0);  c.localSet(0); // x0 = dst
    c.i32Const(0); c.loadMem1I64(opts.regXOff + 8);  c.localSet(1); // x1 = src
    c.i32Const(0); c.loadMem1I64(opts.regXOff + 16); c.localSet(2); // x2 = len
    // Fast path: len <= 0x10000000 && both dst,src in 4 GiB arena & dst_lo >= 0x400000 && src_lo >= 0x240000
    c.localGet(2); c.i64Const(0x10000000LL); c.u8(0x58); // len <= 256MiB
    c.localGet(0); c.i64Const(32); c.u8(0x88); c.u8(0xA7); c.globalGet(kGlobArenaHi32); c.u8(0x46); c.u8(0x71);
    c.localGet(1); c.i64Const(32); c.u8(0x88); c.u8(0xA7); c.globalGet(kGlobArenaHi32); c.u8(0x46); c.u8(0x71);
    c.localGet(0); c.u8(0xA7); c.i32Const(0x400000); c.u8(0x4F); c.u8(0x71);
    c.localGet(1); c.u8(0xA7); c.i32Const(0x240000); c.u8(0x4F); c.u8(0x71);
    c.u8(0x04); c.u8(0x40);
    c.localGet(0); c.u8(0xA7); // dst32
    c.localGet(1); c.u8(0xA7); // src32
    c.localGet(2); c.u8(0xA7); // len32
    c.memoryCopy0();
    c.i32Const(static_cast<int32_t>(opts.statusOk)); c.u8(0x0F);
    c.u8(0x0B); // out-of-arena or >256MiB: bail cleanly to native Bionic NEON memcpy!
    c.i32Const(static_cast<int32_t>(opts.statusPaused));
    c.u8(0x0B);
    return c;
}

WasmBuf buildMemsetHelper(const WasmAotCompileOptions& opts) {
    WasmBuf c;
    c.u32(1); c.u32(3); c.u8(0x7E); // 0=dst, 1=val, 2=len
    c.i32Const(0); c.loadMem1I64(opts.regXOff + 0);  c.localSet(0);
    c.i32Const(0); c.loadMem1I64(opts.regXOff + 8);  c.localSet(1);
    c.i32Const(0); c.loadMem1I64(opts.regXOff + 16); c.localSet(2);
    c.localGet(2); c.i64Const(0x10000000LL); c.u8(0x58);
    c.localGet(0); c.i64Const(32); c.u8(0x88); c.u8(0xA7); c.globalGet(kGlobArenaHi32); c.u8(0x46); c.u8(0x71);
    c.localGet(0); c.u8(0xA7); c.i32Const(0x400000); c.u8(0x4F); c.u8(0x71);
    c.u8(0x04); c.u8(0x40);
    c.localGet(0); c.u8(0xA7);
    c.localGet(1); c.u8(0xA7);
    c.localGet(2); c.u8(0xA7);
    c.memoryFill0();
    c.i32Const(static_cast<int32_t>(opts.statusOk)); c.u8(0x0F);
    c.u8(0x0B);
    c.i32Const(static_cast<int32_t>(opts.statusPaused));
    c.u8(0x0B);
    return c;
}

WasmBuf buildMemcmpHelper(const WasmAotCompileOptions& opts) {
    WasmBuf c;
    // 0=a(i64), 1=b(i64), 2=len(i64), 3=i(i32), 4=ba(i32), 5=bb(i32), 6=a32(i32), 7=b32(i32), 8=l32(i32)
    c.u32(2); c.u32(3); c.u8(0x7E); c.u32(6); c.u8(0x7F);
    c.i32Const(0); c.loadMem1I64(opts.regXOff + 0);  c.localSet(0);
    c.i32Const(0); c.loadMem1I64(opts.regXOff + 8);  c.localSet(1);
    c.i32Const(0); c.loadMem1I64(opts.regXOff + 16); c.localSet(2);
    c.localGet(2); c.i64Const(0x10000000LL); c.u8(0x58);
    c.localGet(0); c.i64Const(32); c.u8(0x88); c.u8(0xA7); c.globalGet(kGlobArenaHi32); c.u8(0x46); c.u8(0x71);
    c.localGet(1); c.i64Const(32); c.u8(0x88); c.u8(0xA7); c.globalGet(kGlobArenaHi32); c.u8(0x46); c.u8(0x71);
    c.localGet(0); c.u8(0xA7); c.localTee(6); c.i32Const(0x240000); c.u8(0x4F); c.u8(0x71);
    c.localGet(1); c.u8(0xA7); c.localTee(7); c.i32Const(0x240000); c.u8(0x4F); c.u8(0x71);
    c.u8(0x04); c.u8(0x40);
    c.localGet(2); c.u8(0xA7); c.localSet(8);
    c.i32Const(0); c.localSet(3);
    c.u8(0x02); c.u8(0x40);
    c.u8(0x03); c.u8(0x40);
    c.localGet(3); c.localGet(8); c.u8(0x4F); c.u8(0x0D); c.u32(1); // br_if i >= l32
    c.localGet(6); c.localGet(3); c.u8(0x6A); c.u8(0x2D); c.u8(0); c.u8(0); c.localTee(4);
    c.localGet(7); c.localGet(3); c.u8(0x6A); c.u8(0x2D); c.u8(0); c.u8(0); c.localTee(5);
    c.u8(0x47); // i32.ne
    c.u8(0x04); c.u8(0x40);
    c.i32Const(0); c.localGet(4); c.localGet(5); c.u8(0x6B); c.u8(0xAC); // i64.extend_i32_s
    c.storeMem1I64(opts.regXOff + 0);
    c.i32Const(static_cast<int32_t>(opts.statusOk)); c.u8(0x0F);
    c.u8(0x0B);
    c.localGet(3); c.i32Const(1); c.u8(0x6A); c.localSet(3);
    c.u8(0x0C); c.u32(0);
    c.u8(0x0B); c.u8(0x0B);
    c.i32Const(0); c.i64Const(0); c.storeMem1I64(opts.regXOff + 0);
    c.i32Const(static_cast<int32_t>(opts.statusOk)); c.u8(0x0F);
    c.u8(0x0B);
    c.i32Const(static_cast<int32_t>(opts.statusPaused));
    c.u8(0x0B);
    return c;
}

WasmBuf buildStrlenHelper(const WasmAotCompileOptions& opts) {
    WasmBuf c;
    // 0=s(i64), 1=p32(i32), 2=i(i32)
    c.u32(2); c.u32(1); c.u8(0x7E); c.u32(2); c.u8(0x7F);
    c.i32Const(0); c.loadMem1I64(opts.regXOff + 0); c.localSet(0);
    c.localGet(0); c.i64Const(32); c.u8(0x88); c.u8(0xA7); c.globalGet(kGlobArenaHi32); c.u8(0x46);
    c.localGet(0); c.u8(0xA7); c.localTee(1); c.i32Const(0x240000); c.u8(0x4F); c.u8(0x71);
    c.u8(0x04); c.u8(0x40);
    c.i32Const(0); c.localSet(2);
    c.u8(0x02); c.u8(0x40);
    c.u8(0x03); c.u8(0x40);
    c.localGet(1); c.localGet(2); c.u8(0x6A); c.u8(0x2D); c.u8(0); c.u8(0);
    c.u8(0x45); c.u8(0x0D); c.u32(1); // break if byte == 0
    c.localGet(2); c.i32Const(1); c.u8(0x6A); c.localSet(2);
    c.u8(0x0C); c.u32(0);
    c.u8(0x0B); c.u8(0x0B);
    c.i32Const(0); c.localGet(2); c.u8(0xAD); c.storeMem1I64(opts.regXOff + 0);
    c.i32Const(static_cast<int32_t>(opts.statusOk)); c.u8(0x0F);
    c.u8(0x0B);
    c.i32Const(static_cast<int32_t>(opts.statusPaused));
    c.u8(0x0B);
    return c;
}

WasmBuf buildStrcmpHelper(const WasmAotCompileOptions& opts) {
    WasmBuf c;
    // 0=a(i64), 1=b(i64), 2=a32(i32), 3=b32(i32), 4=i(i32), 5=ca(i32), 6=cb(i32)
    c.u32(2); c.u32(2); c.u8(0x7E); c.u32(5); c.u8(0x7F);
    c.i32Const(0); c.loadMem1I64(opts.regXOff + 0); c.localSet(0);
    c.i32Const(0); c.loadMem1I64(opts.regXOff + 8); c.localSet(1);
    c.localGet(0); c.i64Const(32); c.u8(0x88); c.u8(0xA7); c.globalGet(kGlobArenaHi32); c.u8(0x46);
    c.localGet(1); c.i64Const(32); c.u8(0x88); c.u8(0xA7); c.globalGet(kGlobArenaHi32); c.u8(0x46); c.u8(0x71);
    c.localGet(0); c.u8(0xA7); c.localTee(2); c.i32Const(0x240000); c.u8(0x4F); c.u8(0x71);
    c.localGet(1); c.u8(0xA7); c.localTee(3); c.i32Const(0x240000); c.u8(0x4F); c.u8(0x71);
    c.u8(0x04); c.u8(0x40);
    c.i32Const(0); c.localSet(4);
    c.u8(0x02); c.u8(0x40);
    c.u8(0x03); c.u8(0x40);
    c.localGet(2); c.localGet(4); c.u8(0x6A); c.u8(0x2D); c.u8(0); c.u8(0); c.localTee(5);
    c.localGet(3); c.localGet(4); c.u8(0x6A); c.u8(0x2D); c.u8(0); c.u8(0); c.localTee(6);
    c.u8(0x47); c.localGet(5); c.u8(0x45); c.u8(0x72); // (ca != cb) || (ca == 0)
    c.u8(0x0D); c.u32(1);
    c.localGet(4); c.i32Const(1); c.u8(0x6A); c.localSet(4);
    c.u8(0x0C); c.u32(0);
    c.u8(0x0B); c.u8(0x0B);
    c.i32Const(0); c.localGet(5); c.localGet(6); c.u8(0x6B); c.u8(0xAC);
    c.storeMem1I64(opts.regXOff + 0);
    c.i32Const(static_cast<int32_t>(opts.statusOk)); c.u8(0x0F);
    c.u8(0x0B);
    c.i32Const(static_cast<int32_t>(opts.statusPaused));
    c.u8(0x0B);
    return c;
}

WasmBuf buildExportDispatchFunc(const WasmAotCompileOptions& opts) {
    WasmBuf c;
    c.u32(0); // params: 0=funcIdx(i32), 1=soBaseLo(i32), 2=soBaseHi(i32), 3=arenaHi32(i32)
    c.localGet(2); c.u8(0xAD); c.i64Const(32); c.u8(0x86);
    c.localGet(1); c.u8(0xAD); c.u8(0x84);
    c.globalSet(kGlobSoBase);
    c.localGet(3);
    c.globalSet(kGlobArenaHi32);
    c.i32Const(static_cast<int32_t>(opts.stepBudget));
    c.globalSet(kGlobBudget);
    c.localGet(0);
    c.callIndirect(kTypeFnVoidI32, 0);
    c.u8(0x0B);
    return c;
}

// =============================================================================
// Per-Function Compiler (SSA Reg Promotion + Dead NZCV Elim + SIMD128 + Atomics + PIC)
// =============================================================================
struct CompiledFuncBody {
    bool ok = false;
    AotFuncInfo info;
    uint32_t flagsTotal = 0;
    uint32_t flagsEliminated = 0;
    uint32_t intraDirectCalls = 0;
    uint32_t indirectCalls = 0;
    uint32_t inlineLibcCalls = 0;
    uint32_t simdInsns = 0;
    uint32_t atomicInsns = 0;
    WasmBuf body;
};

struct BasicBlock {
    uint32_t startIdx = 0;
    uint32_t endIdx = 0;
    std::vector<uint32_t> succs;
    bool exitsToHost = false;
};

bool insnReadsNzcv(const Arm64Insn& ins, const FpSimdRegInfo& fpInfo) {
    switch (ins.op) {
        case Arm64Op::kBCond:
        case Arm64Op::kCsel:
        case Arm64Op::kCsinc:
        case Arm64Op::kCsinv:
        case Arm64Op::kCsneg:
        case Arm64Op::kCcmpReg:
        case Arm64Op::kCcmnReg:
        case Arm64Op::kCcmpImm:
        case Arm64Op::kCcmnImm:
        case Arm64Op::kAdc:
        case Arm64Op::kSbc:
            return true;
        case Arm64Op::kMrs:
            return ins.imm == kSysRegNzcv;
        case Arm64Op::kFpSimd:
            return fpInfo.readsNzcv;
        default:
            return false;
    }
}

bool insnWritesNzcv(const Arm64Insn& ins, const FpSimdRegInfo& fpInfo) {
    if (ins.setFlags) return true;
    switch (ins.op) {
        case Arm64Op::kCcmpReg:
        case Arm64Op::kCcmnReg:
        case Arm64Op::kCcmpImm:
        case Arm64Op::kCcmnImm:
            return true;
        case Arm64Op::kMsr:
            return ins.imm == kSysRegNzcv;
        case Arm64Op::kFpSimd:
            return fpInfo.writesNzcv;
        default:
            return false;
    }
}

CompiledFuncBody compileOneFunction(
    uint32_t funcRelOff,
    const uint8_t* code,
    uint32_t byteSize,
    const std::string& symName,
    uint32_t chunkId,
    uint32_t tableIdx,
    const std::unordered_map<uint32_t, uint32_t>& chunkRelToWasmFnIdx,
    const std::unordered_map<uint32_t, AotLeafLibcKind>& pltMap,
    const ChunkLayout& layout,
    const WasmAotCompileOptions& opts) {
    CompiledFuncBody out{};
    out.info.relOff = funcRelOff;
    out.info.byteSize = byteSize;
    out.info.chunkId = chunkId;
    out.info.tableIdx = tableIdx;
    out.info.name = symName;

    uint32_t nInsns = byteSize >> 2;
    if (nInsns == 0 || nInsns > opts.maxInsnsPerFunc) return out;
    const uint32_t funcEndRel = funcRelOff + nInsns * 4u;

    std::vector<Arm64Insn> insns(nInsns);
    std::vector<FpSimdRegInfo> fpInfos(nInsns);
    std::vector<bool> insnSupported(nInsns, true);

    // 1. Decode all instructions with PIC pc = funcRelOff + i*4
    for (uint32_t i = 0; i < nInsns; ++i) {
        uint32_t raw = 0;
        std::memcpy(&raw, code + i * 4u, 4);
        insns[i] = decodeArm64Insn(raw, funcRelOff + i * 4u);
    }

    // 2. Discover basic block leaders & classify support/register usage
    std::vector<uint8_t> isLeader(nInsns, 0);
    isLeader[0] = 1;
    FuncRegLayout rl{};

    auto markReadG = [&](uint8_t r, bool useSp) {
        if (r == 31) { if (useSp) rl.usesSp = true; }
        else rl.readGprMask |= (1u << r);
    };
    auto markWriteG = [&](uint8_t r, bool useSp) {
        if (r == 31) { if (useSp) { rl.usesSp = true; rl.writesSp = true; } }
        else rl.writeGprMask |= (1u << r);
    };

    bool hasLoops = false;
    bool hasSimd = false;
    bool hasAtomics = false;
    bool hasIntraCalls = false;
    bool hasInlineLibc = false;
    bool hasSideExits = false;

    for (uint32_t i = 0; i < nInsns; ++i) {
        const auto& ins = insns[i];
        bool ok = true;
        switch (ins.op) {
            case Arm64Op::kNop:
            case Arm64Op::kClrex:
                break;
            case Arm64Op::kAdr:
            case Arm64Op::kMovz:
            case Arm64Op::kMovn:
                markWriteG(ins.rd, false);
                break;
            case Arm64Op::kMovk:
                markReadG(ins.rd, false);
                markWriteG(ins.rd, false);
                break;
            case Arm64Op::kAddImm:
            case Arm64Op::kSubImm:
                markReadG(ins.rn, true);
                markWriteG(ins.rd, !ins.setFlags);
                break;
            case Arm64Op::kAndImm:
            case Arm64Op::kOrrImm:
            case Arm64Op::kEorImm:
                markReadG(ins.rn, false);
                markWriteG(ins.rd, !ins.setFlags);
                break;
            case Arm64Op::kUbfm:
            case Arm64Op::kSbfm:
            case Arm64Op::kClz:
            case Arm64Op::kRbit:
            case Arm64Op::kRev:
                markReadG(ins.rn, false);
                markWriteG(ins.rd, false);
                break;
            case Arm64Op::kBfm:
                markReadG(ins.rn, false);
                markReadG(ins.rd, false);
                markWriteG(ins.rd, false);
                break;
            case Arm64Op::kExtr:
            case Arm64Op::kAddReg:
            case Arm64Op::kSubReg:
            case Arm64Op::kAdc:
            case Arm64Op::kSbc:
            case Arm64Op::kAndReg:
            case Arm64Op::kOrrReg:
            case Arm64Op::kEorReg:
            case Arm64Op::kUdiv:
            case Arm64Op::kSdiv:
            case Arm64Op::kLslv:
            case Arm64Op::kLsrv:
            case Arm64Op::kAsrv:
            case Arm64Op::kRorv:
            case Arm64Op::kSmulh:
            case Arm64Op::kUmulh:
            case Arm64Op::kCsel:
            case Arm64Op::kCsinc:
            case Arm64Op::kCsinv:
            case Arm64Op::kCsneg:
            case Arm64Op::kCrc32:
                markReadG(ins.rn, false);
                markReadG(ins.rm, false);
                markWriteG(ins.rd, false);
                break;
            case Arm64Op::kAddExt:
            case Arm64Op::kSubExt:
                markReadG(ins.rn, true);
                markReadG(ins.rm, false);
                markWriteG(ins.rd, !ins.setFlags);
                break;
            case Arm64Op::kMadd:
            case Arm64Op::kMsub:
            case Arm64Op::kSmaddl:
            case Arm64Op::kSmsubl:
            case Arm64Op::kUmaddl:
            case Arm64Op::kUmsubl:
                markReadG(ins.rn, false);
                markReadG(ins.rm, false);
                markReadG(ins.ra, false);
                markWriteG(ins.rd, false);
                break;
            case Arm64Op::kCcmpReg:
            case Arm64Op::kCcmnReg:
                markReadG(ins.rn, false);
                markReadG(ins.rm, false);
                break;
            case Arm64Op::kCcmpImm:
            case Arm64Op::kCcmnImm:
                markReadG(ins.rn, false);
                break;
            case Arm64Op::kLdrImm:
                markReadG(ins.rn, true);
                markWriteG(ins.rd, false);
                if (ins.writeback) markWriteG(ins.rn, true);
                break;
            case Arm64Op::kStrImm:
                markReadG(ins.rn, true);
                markReadG(ins.rd, false);
                if (ins.writeback) markWriteG(ins.rn, true);
                break;
            case Arm64Op::kLdrReg:
                markReadG(ins.rn, true);
                markReadG(ins.rm, false);
                markWriteG(ins.rd, false);
                break;
            case Arm64Op::kStrReg:
                markReadG(ins.rn, true);
                markReadG(ins.rm, false);
                markReadG(ins.rd, false);
                break;
            case Arm64Op::kLdrLit:
                markWriteG(ins.rd, false);
                break;
            case Arm64Op::kLdp:
                markReadG(ins.rn, true);
                markWriteG(ins.rd, false);
                markWriteG(ins.ra, false);
                if (ins.writeback) markWriteG(ins.rn, true);
                break;
            case Arm64Op::kStp:
                markReadG(ins.rn, true);
                markReadG(ins.rd, false);
                markReadG(ins.ra, false);
                if (ins.writeback) markWriteG(ins.rn, true);
                break;
            case Arm64Op::kLdar:
            case Arm64Op::kLdxr:
                markReadG(ins.rn, true);
                markWriteG(ins.rd, false);
                hasAtomics = true;
                break;
            case Arm64Op::kStlr:
                markReadG(ins.rn, true);
                markReadG(ins.rd, false);
                hasAtomics = true;
                break;
            case Arm64Op::kStxr:
                markReadG(ins.rn, true);
                markReadG(ins.rd, false);
                markWriteG(ins.rm, false);
                hasAtomics = true;
                break;
            case Arm64Op::kCas:
                markReadG(ins.rn, true);
                markReadG(ins.rm, false);
                markReadG(ins.rd, false);
                markWriteG(ins.rm, false);
                hasAtomics = true;
                break;
            case Arm64Op::kLdadd:
                if (ins.extType <= 3u || ins.extType == 8u) {
                    markReadG(ins.rn, true);
                    markReadG(ins.rm, false);
                    markWriteG(ins.rd, false);
                    hasAtomics = true;
                } else {
                    ok = false;
                }
                break;
            case Arm64Op::kLdrVecImm:
                markReadG(ins.rn, true);
                rl.writeVecMask |= (1u << ins.rd);
                if (ins.memSize != 4) rl.nonScalarF32VecMask |= (1u << ins.rd);
                if (ins.memSize != 8) rl.nonScalarF64VecMask |= (1u << ins.rd);
                if (ins.writeback) markWriteG(ins.rn, true);
                hasSimd = true;
                break;
            case Arm64Op::kStrVecImm:
                markReadG(ins.rn, true);
                rl.readVecMask |= (1u << ins.rd);
                if (ins.memSize != 4) rl.nonScalarF32VecMask |= (1u << ins.rd);
                if (ins.memSize != 8) rl.nonScalarF64VecMask |= (1u << ins.rd);
                if (ins.writeback) markWriteG(ins.rn, true);
                hasSimd = true;
                break;
            case Arm64Op::kLdrVecReg:
                markReadG(ins.rn, true);
                markReadG(ins.rm, false);
                rl.writeVecMask |= (1u << ins.rd);
                if (ins.memSize != 4) rl.nonScalarF32VecMask |= (1u << ins.rd);
                if (ins.memSize != 8) rl.nonScalarF64VecMask |= (1u << ins.rd);
                hasSimd = true;
                break;
            case Arm64Op::kStrVecReg:
                markReadG(ins.rn, true);
                markReadG(ins.rm, false);
                rl.readVecMask |= (1u << ins.rd);
                if (ins.memSize != 4) rl.nonScalarF32VecMask |= (1u << ins.rd);
                if (ins.memSize != 8) rl.nonScalarF64VecMask |= (1u << ins.rd);
                hasSimd = true;
                break;
            case Arm64Op::kLdrVecLit:
                rl.writeVecMask |= (1u << ins.rd);
                if (ins.memSize != 4) rl.nonScalarF32VecMask |= (1u << ins.rd);
                if (ins.memSize != 8) rl.nonScalarF64VecMask |= (1u << ins.rd);
                hasSimd = true;
                break;
            case Arm64Op::kLdpVec:
                markReadG(ins.rn, true);
                rl.writeVecMask |= (1u << ins.rd) | (1u << ins.ra);
                if (ins.memSize != 4) rl.nonScalarF32VecMask |= (1u << ins.rd) | (1u << ins.ra);
                if (ins.memSize != 8) rl.nonScalarF64VecMask |= (1u << ins.rd) | (1u << ins.ra);
                if (ins.writeback) markWriteG(ins.rn, true);
                hasSimd = true;
                break;
            case Arm64Op::kStpVec:
                markReadG(ins.rn, true);
                rl.readVecMask |= (1u << ins.rd) | (1u << ins.ra);
                if (ins.memSize != 4) rl.nonScalarF32VecMask |= (1u << ins.rd) | (1u << ins.ra);
                if (ins.memSize != 8) rl.nonScalarF64VecMask |= (1u << ins.rd) | (1u << ins.ra);
                if (ins.writeback) markWriteG(ins.rn, true);
                hasSimd = true;
                break;
            case Arm64Op::kDupVec:
                rl.writeVecMask |= (1u << ins.rd);
                hasSimd = true;
                break;
            case Arm64Op::kVecMov:
                rl.readVecMask |= (1u << ins.rn);
                rl.writeVecMask |= (1u << ins.rd);
                rl.nonScalarF32VecMask |= (1u << ins.rn) | (1u << ins.rd);
                rl.nonScalarF64VecMask |= (1u << ins.rn) | (1u << ins.rd);
                hasSimd = true;
                break;
            case Arm64Op::kFpSimd:
                if (opts.enableSimd128 &&
                    tryEmitFpSimd(ins.raw, true, fpInfos[i], nullptr, nullptr, nullptr, nullptr, 0, false)) {
                    rl.readGprMask |= fpInfos[i].readGpr;
                    rl.writeGprMask |= fpInfos[i].writeGpr;
                    rl.readVecMask |= fpInfos[i].readVec;
                    rl.writeVecMask |= fpInfos[i].writeVec;
                    rl.nonScalarF32VecMask |= fpInfos[i].nonScalarF32Vec;
                    rl.nonScalarF64VecMask |= fpInfos[i].nonScalarF64Vec;
                    if (fpInfos[i].usesSp) rl.usesSp = true;
                    if (fpInfos[i].writesSp) { rl.usesSp = true; rl.writesSp = true; }
                    hasSimd = true;
                } else {
                    ok = false;
                }
                break;
            case Arm64Op::kMrs:
                if (ins.imm == kSysRegNzcv || (ins.imm == kSysRegTpidrEl0 && opts.regTpidrOff != 0)) {
                    markWriteG(ins.rd, false);
                } else {
                    ok = false;
                }
                break;
            case Arm64Op::kMsr:
                if (ins.imm == kSysRegNzcv) markReadG(ins.rd, false);
                else ok = false;
                break;
            case Arm64Op::kB: {
                uint64_t tgt = ins.imm;
                if (tgt >= funcRelOff && tgt < funcEndRel && ((tgt - funcRelOff) & 3u) == 0) {
                    uint32_t ti = static_cast<uint32_t>((tgt - funcRelOff) >> 2);
                    isLeader[ti] = 1;
                    if (ti <= i) hasLoops = true;
                } else {
                    auto pltIt = pltMap.find(static_cast<uint32_t>(tgt));
                    if (opts.enableLeafLibcInline && pltIt != pltMap.end() && isInlineFpMath(pltIt->second)) {
                        markReadG(30, false); // tail-call return sets mem1.pc = x30
                        rl.readVecMask |= 0x3u;
                        rl.writeVecMask |= 0x1u;
                        bool isF32Math = (pltIt->second == AotLeafLibcKind::kFabsf || pltIt->second == AotLeafLibcKind::kSqrtf ||
                                          pltIt->second == AotLeafLibcKind::kFloorf || pltIt->second == AotLeafLibcKind::kCeilf ||
                                          pltIt->second == AotLeafLibcKind::kTruncf || pltIt->second == AotLeafLibcKind::kRoundf ||
                                          pltIt->second == AotLeafLibcKind::kFminf || pltIt->second == AotLeafLibcKind::kFmaxf);
                        if (isF32Math) rl.nonScalarF64VecMask |= 0x3u;
                        else           rl.nonScalarF32VecMask |= 0x3u;
                        hasInlineLibc = true;
                    } else if (opts.enableLeafLibcInline && pltIt != pltMap.end()) {
                        markReadG(30, false); // tail-call return sets mem1.pc = x30
                        rl.readGprMask |= 0x7u;
                        rl.writeGprMask |= 0x1u;
                        hasInlineLibc = true;
                    } else if (chunkRelToWasmFnIdx.count(static_cast<uint32_t>(tgt))) {
                        hasIntraCalls = true;
                    } else {
                        hasSideExits = true;
                    }
                }
                if (i + 1u < nInsns) isLeader[i + 1u] = 1;
                break;
            }
            case Arm64Op::kBCond:
            case Arm64Op::kCbz:
            case Arm64Op::kCbnz:
            case Arm64Op::kTbz:
            case Arm64Op::kTbnz: {
                if (ins.op != Arm64Op::kBCond) markReadG(ins.rd, false);
                uint64_t tgt = ins.imm;
                if (tgt >= funcRelOff && tgt < funcEndRel && ((tgt - funcRelOff) & 3u) == 0) {
                    uint32_t ti = static_cast<uint32_t>((tgt - funcRelOff) >> 2);
                    isLeader[ti] = 1;
                    if (ti <= i) hasLoops = true;
                } else {
                    hasSideExits = true;
                }
                if (i + 1u < nInsns) isLeader[i + 1u] = 1;
                break;
            }
            case Arm64Op::kBl: {
                markWriteG(30, false);
                uint32_t tgt32 = static_cast<uint32_t>(ins.imm);
                auto pltIt = pltMap.find(tgt32);
                bool willReturnHere = false;
                if (opts.enableLeafLibcInline && pltIt != pltMap.end()) {
                    if (isInlineFpMath(pltIt->second)) {
                        rl.readVecMask |= 0x3u;
                        rl.writeVecMask |= 0x1u;
                        bool isF32Math = (pltIt->second == AotLeafLibcKind::kFabsf || pltIt->second == AotLeafLibcKind::kSqrtf ||
                                          pltIt->second == AotLeafLibcKind::kFloorf || pltIt->second == AotLeafLibcKind::kCeilf ||
                                          pltIt->second == AotLeafLibcKind::kTruncf || pltIt->second == AotLeafLibcKind::kRoundf ||
                                          pltIt->second == AotLeafLibcKind::kFminf || pltIt->second == AotLeafLibcKind::kFmaxf);
                        if (isF32Math) rl.nonScalarF64VecMask |= 0x3u;
                        else           rl.nonScalarF32VecMask |= 0x3u;
                    } else {
                        rl.readGprMask |= 0x7u;
                        rl.writeGprMask |= 0x1u;
                    }
                    hasInlineLibc = true;
                    willReturnHere = true;
                } else if (chunkRelToWasmFnIdx.count(tgt32)) {
                    hasIntraCalls = true;
                    willReturnHere = true;
                } else {
                    hasSideExits = true;
                    willReturnHere = opts.useCrossDispatchImport;
                }
                if (!willReturnHere && i + 1u < nInsns) isLeader[i + 1u] = 1;
                break;
            }
            case Arm64Op::kBlr:
                markReadG(ins.rn, false);
                markWriteG(30, false);
                break;
            case Arm64Op::kBr:
                markReadG(ins.rn, false);
                if (i + 1u < nInsns) isLeader[i + 1u] = 1;
                break;
            case Arm64Op::kRet:
                markReadG(ins.rn, false);
                if (i + 1u < nInsns) isLeader[i + 1u] = 1;
                break;
            default:
                ok = false;
                break;
        }
        insnSupported[i] = ok;
        if (!ok) {
            hasSideExits = true;
            if (i + 1u < nInsns) isLeader[i + 1u] = 1;
        }
        if (insnReadsNzcv(ins, fpInfos[i])) rl.readsNzcv = true;
        if (insnWritesNzcv(ins, fpInfos[i])) rl.writesNzcv = true;
    }

    // Do not waste a slot on functions whose very first instruction is unsupported (0 progress)
    if (!insnSupported[0]) return out;
    if (!opts.allowStraightLine && !hasLoops) return out;

    // 3. Build basic blocks & CFG edges
    std::vector<BasicBlock> blocks;
    std::vector<uint32_t> insnToBb(nInsns, 0);
    for (uint32_t i = 0; i < nInsns; ++i) {
        if (isLeader[i]) {
            if (!blocks.empty()) blocks.back().endIdx = i;
            blocks.push_back({i, nInsns, {}, false});
        }
        insnToBb[i] = static_cast<uint32_t>(blocks.size() - 1u);
    }
    const uint32_t nBlocks = static_cast<uint32_t>(blocks.size());

    for (uint32_t b = 0; b < nBlocks; ++b) {
        auto& bb = blocks[b];
        bool ended = false;
        for (uint32_t i = bb.startIdx; i < bb.endIdx; ++i) {
            if (!insnSupported[i]) {
                bb.exitsToHost = true;
                ended = true;
                break;
            }
            const auto& ins = insns[i];
            if (ins.op == Arm64Op::kRet) {
                // LLVM MachineOutliner (-Oz/-moutline) emits helpers like
                // `ldur x9,[x29,#-8]; cmp x8,x9; ret` that return live flags in NZCV!
                bb.exitsToHost = true;
                ended = true;
                break;
            }
            if (ins.op == Arm64Op::kB) {
                if (ins.imm >= funcRelOff && ins.imm < funcEndRel && ((ins.imm - funcRelOff) & 3u) == 0) {
                    bb.succs.push_back(insnToBb[static_cast<uint32_t>((ins.imm - funcRelOff) >> 2)]);
                } else {
                    bb.exitsToHost = true;
                }
                ended = true;
                break;
            }
            if (ins.op == Arm64Op::kBCond || ins.op == Arm64Op::kCbz || ins.op == Arm64Op::kCbnz ||
                ins.op == Arm64Op::kTbz || ins.op == Arm64Op::kTbnz) {
                if (ins.imm >= funcRelOff && ins.imm < funcEndRel && ((ins.imm - funcRelOff) & 3u) == 0) {
                    bb.succs.push_back(insnToBb[static_cast<uint32_t>((ins.imm - funcRelOff) >> 2)]);
                } else {
                    bb.exitsToHost = true;
                }
                if (i + 1u < nInsns) bb.succs.push_back(insnToBb[i + 1u]);
                else bb.exitsToHost = true;
                ended = true;
                break;
            }
            if (ins.op == Arm64Op::kBr) {
                bb.exitsToHost = true;
                ended = true;
                break;
            }
            if (ins.op == Arm64Op::kBl && !opts.useCrossDispatchImport) {
                uint32_t tgt32 = static_cast<uint32_t>(ins.imm);
                bool inChunkOrLibc = (opts.enableLeafLibcInline && pltMap.count(tgt32)) ||
                                     chunkRelToWasmFnIdx.count(tgt32);
                if (!inChunkOrLibc) {
                    bb.exitsToHost = true;
                    ended = true;
                    break;
                }
            }
        }
        if (!ended) {
            if (bb.endIdx < nInsns) bb.succs.push_back(insnToBb[bb.endIdx]);
            else bb.exitsToHost = true;
        }
    }

    // 4. Opt 2: Iterative Backward-Liveness Dead NZCV Elimination + Compare-Branch/Select Fusion
    std::vector<uint8_t> flagNeeded(nInsns, 1);
    std::vector<uint8_t> nzcvDeadAfter(nInsns, 0);
    std::vector<uint8_t> fusedProducer(nInsns, 0); // 1 = emit direct compare into kLocFusedCond instead of NZCV
    std::vector<uint8_t> fusedConsumer(nInsns, 0); // 1 = read kLocFusedCond instead of emitCondCheck(kLocNzcv)
    std::vector<uint8_t> fusedCondArr(nInsns, 0);  // condition code for fusedProducer[i]
    std::vector<int32_t> fusedDeferredProd(nInsns, -1); // for instructions inside (i, j) needing cold-bailout NZCV
    if (opts.enableDeadNzcvElim) {
        std::vector<uint8_t> bbUse(nBlocks, 0), bbDef(nBlocks, 0);
        for (uint32_t b = 0; b < nBlocks; ++b) {
            bool killed = false;
            for (uint32_t i = blocks[b].startIdx; i < blocks[b].endIdx; ++i) {
                if (!insnSupported[i]) break;
                if (!killed && (insnReadsNzcv(insns[i], fpInfos[i]) ||
                                insns[i].op == Arm64Op::kBl || insns[i].op == Arm64Op::kBlr)) {
                    bbUse[b] = 1;
                }
                if (insnWritesNzcv(insns[i], fpInfos[i])) {
                    bbDef[b] = 1;
                    killed = true;
                }
            }
        }
        std::vector<uint8_t> liveIn(nBlocks, 0), liveOut(nBlocks, 0);
        // AAPCS64 & ART Quick ABI never return live NZCV across RET in normal looping/ART functions!
        // Keep conservative RET-live-NZCV ONLY for tiny loop-free stubs (LLVM MachineOutliner -Oz).
        const bool retKillsNzcv = hasLoops || opts.isArtOat;
        bool changed = true;
        while (changed) {
            changed = false;
            for (int b = static_cast<int>(nBlocks) - 1; b >= 0; --b) {
                uint8_t outL = 0u;
                if (blocks[b].exitsToHost) {
                    bool isRetExit = retKillsNzcv &&
                                     blocks[b].endIdx > blocks[b].startIdx &&
                                     insnSupported[blocks[b].endIdx - 1u] &&
                                     insns[blocks[b].endIdx - 1u].op == Arm64Op::kRet;
                    outL = isRetExit ? 0u : 1u;
                }
                for (uint32_t s : blocks[b].succs) {
                    if (liveIn[s]) { outL = 1u; break; }
                }
                uint8_t inL = bbUse[b] ? 1u : (bbDef[b] ? 0u : outL);
                if (outL != liveOut[b] || inL != liveIn[b]) {
                    liveOut[b] = outL;
                    liveIn[b] = inL;
                    changed = true;
                }
            }
        }
        for (uint32_t b = 0; b < nBlocks; ++b) {
            bool live = (liveOut[b] != 0);
            for (int i = static_cast<int>(blocks[b].endIdx) - 1; i >= static_cast<int>(blocks[b].startIdx); --i) {
                nzcvDeadAfter[i] = live ? 0u : 1u;
                if (!insnSupported[i]) {
                    live = true; // side-exit conservatively preserves live flags
                    continue;
                }
                const auto& ins = insns[i];
                if (insnWritesNzcv(ins, fpInfos[i])) {
                    out.flagsTotal++;
                    if (!live) {
                        flagNeeded[i] = 0;
                        out.flagsEliminated++;
                    } else {
                        flagNeeded[i] = 1;
                    }
                    // CCMP/CCMN conditionally keep/overwrite flags so live before depends on read below
                    if (ins.op != Arm64Op::kCcmpReg && ins.op != Arm64Op::kCcmnReg &&
                        ins.op != Arm64Op::kCcmpImm && ins.op != Arm64Op::kCcmnImm) {
                        live = false;
                    }
                }
                if (insnReadsNzcv(ins, fpInfos[i]) || ins.op == Arm64Op::kBl || ins.op == Arm64Op::kBlr) {
                    // Preserve NZCV into BL/BLR in case callee is an LLVM MachineOutliner helper
                    live = true;
                }
            }
        }

        // Fuse (CMP/SUBS/ADDS/ANDS + same-BB B.cc or CSEL/CSINC/CSINV/CSNEG) when NZCV is dead after consumer!
        // Supports BOTH adjacent (j == i + 1) AND non-adjacent Clang-scheduled loops (j > i + 1)!
        auto canFuseCond = [](const Arm64Insn& prod, uint8_t cond) -> bool {
            uint8_t base = cond & 0xEu;
            if (prod.op == Arm64Op::kSubImm || prod.op == Arm64Op::kSubReg || prod.op == Arm64Op::kSubExt) {
                return base != 0x6u; // all except VS/VC
            }
            if (prod.op == Arm64Op::kAddImm || prod.op == Arm64Op::kAddReg || prod.op == Arm64Op::kAddExt ||
                prod.op == Arm64Op::kAndImm || prod.op == Arm64Op::kAndReg) {
                return base == 0x0u || base == 0x4u; // EQ/NE/MI/PL
            }
            return false;
        };
        auto insnWrittenGpr = [&](uint32_t idx) -> uint32_t {
            const auto& in = insns[idx];
            switch (in.op) {
                case Arm64Op::kBl: case Arm64Op::kBlr: case Arm64Op::kBr:
                case Arm64Op::kRet: case Arm64Op::kInvalid: case Arm64Op::kSvc:
                    return 0xFFFFFFFFu;
                case Arm64Op::kNop: case Arm64Op::kB: case Arm64Op::kBCond:
                case Arm64Op::kCbz: case Arm64Op::kCbnz: case Arm64Op::kTbz:
                case Arm64Op::kTbnz: case Arm64Op::kMsr:
                    return 0u;
                case Arm64Op::kStrImm: case Arm64Op::kStrReg: case Arm64Op::kStp:
                case Arm64Op::kStlr: case Arm64Op::kStrVecImm: case Arm64Op::kStrVecReg:
                case Arm64Op::kStpVec: case Arm64Op::kLdrVecImm: case Arm64Op::kLdrVecReg:
                case Arm64Op::kLdrVecLit: case Arm64Op::kLdpVec:
                    return (in.writeback != 0 && in.rn < 31u) ? (1u << in.rn) : 0u;
                case Arm64Op::kLdp: {
                    uint32_t m = 0u;
                    if (in.rd < 31u) m |= (1u << in.rd);
                    if (in.ra < 31u) m |= (1u << in.ra);
                    if (in.writeback != 0 && in.rn < 31u) m |= (1u << in.rn);
                    return m;
                }
                case Arm64Op::kStxr: case Arm64Op::kCas:
                    return (in.rm < 31u) ? (1u << in.rm) : 0u;
                default: {
                    if (fpInfos[idx].supported) return fpInfos[idx].writeGpr;
                    uint32_t m = (in.rd < 31u) ? (1u << in.rd) : 0u;
                    if (in.writeback != 0 && in.rn < 31u) m |= (1u << in.rn);
                    return m;
                }
            }
        };
        auto insnCanBail = [&](uint32_t idx) -> bool {
            const auto& in = insns[idx];
            switch (in.op) {
                case Arm64Op::kLdrImm: case Arm64Op::kStrImm: case Arm64Op::kLdrReg: case Arm64Op::kStrReg:
                case Arm64Op::kLdrLit: case Arm64Op::kLdp: case Arm64Op::kStp:
                case Arm64Op::kLdar: case Arm64Op::kStlr: case Arm64Op::kLdxr: case Arm64Op::kStxr:
                case Arm64Op::kCas: case Arm64Op::kLdadd:
                case Arm64Op::kLdrVecImm: case Arm64Op::kStrVecImm: case Arm64Op::kLdrVecReg:
                case Arm64Op::kStrVecReg: case Arm64Op::kLdrVecLit: case Arm64Op::kLdpVec: case Arm64Op::kStpVec:
                    return true;
                case Arm64Op::kFpSimd:
                    return (fpInfos[idx].usesSp || ((in.raw & 0xFFBFFC00u) == 0x4C007000u) ||
                            ((in.raw & 0xFFBFFC00u) == 0x4C9F7000u));
                default:
                    return false;
            }
        };
        for (uint32_t b = 0; b < nBlocks; ++b) {
            for (uint32_t i = blocks[b].startIdx; i + 1u < blocks[b].endIdx; ++i) {
                if (!insnSupported[i]) continue;
                const auto& p = insns[i];
                if (!p.setFlags || !flagNeeded[i]) continue;
                // Find the unique in-BB consumer j > i with no intervening NZCV reader/writer/call/branch
                bool isPureCmp = (p.rd == 31u) &&
                    (p.op == Arm64Op::kSubImm || p.op == Arm64Op::kSubReg || p.op == Arm64Op::kSubExt);
                uint32_t cmpSrcMask = 0u;
                if (isPureCmp) {
                    if (p.rn < 31u) cmpSrcMask |= (1u << p.rn);
                    if ((p.op == Arm64Op::kSubReg || p.op == Arm64Op::kSubExt) && p.rm < 31u) {
                        cmpSrcMask |= (1u << p.rm);
                    }
                }
                bool sawBail = false;
                bool cmpSrcClobbered = false;
                for (uint32_t j = i + 1u; j < blocks[b].endIdx; ++j) {
                    if (!insnSupported[j]) break;
                    const auto& c = insns[j];
                    if (insnReadsNzcv(c, fpInfos[j])) {
                        bool isCons = (c.op == Arm64Op::kBCond || c.op == Arm64Op::kCsel ||
                                       c.op == Arm64Op::kCsinc || c.op == Arm64Op::kCsinv ||
                                       c.op == Arm64Op::kCsneg);
                        bool bailSafe = (!sawBail) || (isPureCmp && !cmpSrcClobbered);
                        if (isCons && nzcvDeadAfter[j] && canFuseCond(p, c.cond) && bailSafe) {
                            fusedProducer[i] = 1;
                            fusedConsumer[j] = 1;
                            fusedCondArr[i] = c.cond;
                            flagNeeded[i] = 0;
                            out.flagsEliminated++;
                            if (sawBail && isPureCmp) {
                                for (uint32_t k = i + 1u; k < j; ++k) {
                                    fusedDeferredProd[k] = static_cast<int32_t>(i);
                                }
                            }
                        }
                        break;
                    }
                    if (insnWritesNzcv(c, fpInfos[j]) ||
                        c.op == Arm64Op::kBl || c.op == Arm64Op::kBlr || c.op == Arm64Op::kBr ||
                        c.op == Arm64Op::kRet || c.op == Arm64Op::kB || c.op == Arm64Op::kCbz ||
                        c.op == Arm64Op::kCbnz || c.op == Arm64Op::kTbz || c.op == Arm64Op::kTbnz) {
                        break;
                    }
                    if (insnCanBail(j)) sawBail = true;
                    if (isPureCmp && (insnWrittenGpr(j) & cmpSrcMask) != 0u) cmpSrcClobbered = true;
                }
            }
        }
        // If no flag-setting instruction survived (and no cold-bailout deferred CMP needs kLocNzcv),
        // we don't even write NZCV!
        bool anyDeferredCmp = false;
        for (int32_t dp : fusedDeferredProd) { if (dp >= 0) { anyDeferredCmp = true; break; } }
        if (out.flagsTotal > 0 && out.flagsTotal == out.flagsEliminated && !anyDeferredCmp) {
            rl.writesNzcv = false;
        }
    } else {
        for (uint32_t i = 0; i < nInsns; ++i) {
            if (insnSupported[i] && insnWritesNzcv(insns[i], fpInfos[i])) out.flagsTotal++;
        }
    }

    // 4b. Forward reachability of written vector regs per BB so:
    //  (1) early-return paths (e.g. cbz -> ret) never flush unwritten scalarF32 regs;
    //  (2) prologue STR/STP D, [sp] in ANY non-loop entry block (e.g. BB 1 after cbz) is proven
    //      to precede every write to that vector register!
    std::vector<uint32_t> bbGenWriteVec(nBlocks, 0u);
    std::vector<uint32_t> bbMayWriteVecIn(nBlocks, 0u);
    std::vector<uint32_t> bbMayWriteVecOut(nBlocks, 0u);
    for (uint32_t b = 0; b < nBlocks; ++b) {
        uint32_t g = 0u;
        for (uint32_t i = blocks[b].startIdx; i < blocks[b].endIdx; ++i) {
            if (!insnSupported[i]) continue;
            const auto& in = insns[i];
            if (in.op == Arm64Op::kLdrVecImm || in.op == Arm64Op::kLdrVecReg ||
                in.op == Arm64Op::kLdrVecLit || in.op == Arm64Op::kDupVec ||
                in.op == Arm64Op::kVecMov) {
                g |= (1u << in.rd);
            } else if (in.op == Arm64Op::kLdpVec) {
                g |= (1u << in.rd) | (1u << in.ra);
            } else if (in.op == Arm64Op::kFpSimd && fpInfos[i].supported) {
                g |= fpInfos[i].writeVec;
            } else if (in.op == Arm64Op::kBl || in.op == Arm64Op::kBlr) {
                g |= rl.writeVecMask;
            }
        }
        bbGenWriteVec[b] = g;
        bbMayWriteVecOut[b] = g;
    }
    {
        bool ch = true;
        while (ch) {
            ch = false;
            for (uint32_t b = 0; b < nBlocks; ++b) {
                uint32_t outM = bbMayWriteVecIn[b] | bbGenWriteVec[b];
                if (outM != bbMayWriteVecOut[b]) { bbMayWriteVecOut[b] = outM; ch = true; }
                for (uint32_t s : blocks[b].succs) {
                    uint32_t nIn = bbMayWriteVecIn[s] | outM;
                    if (nIn != bbMayWriteVecIn[s]) { bbMayWriteVecIn[s] = nIn; ch = true; }
                }
            }
        }
    }

    // 4c. Scalar-F32 Preservation across AAPCS64 Callee-Save `STR/STP/LDR/LDP D, [sp]`!
    // Functions like `bench_so_fp_matrix` save d8..d12 on [sp] in prologue (even in BB 1 after
    // an early-exit `cbz`) & restore before RET, while using s8..s12 purely as scalar f32 in loops.
    // Handle D save/restore directly against mem1 so s8..s12 stay pure Wasm f32 locals!
    if (nBlocks > 0u && rl.nonScalarF32VecMask != 0u) {
        uint32_t scalarF32UseMask = 0u;
        uint32_t badCalleeDMask = 0u;
        std::vector<uint8_t> bbEndsInRet(nBlocks, 0u);
        for (uint32_t b = 0; b < nBlocks; ++b) {
            if (blocks[b].endIdx > blocks[b].startIdx &&
                insnSupported[blocks[b].endIdx - 1u] &&
                insns[blocks[b].endIdx - 1u].op == Arm64Op::kRet) {
                bbEndsInRet[b] = 1u;
            }
        }
        for (uint32_t b = 0; b < nBlocks; ++b) {
            uint32_t writtenSoFar = bbMayWriteVecIn[b];
            for (uint32_t i = blocks[b].startIdx; i < blocks[b].endIdx; ++i) {
                if (!insnSupported[i]) continue;
                const auto& in = insns[i];
                if ((in.op == Arm64Op::kStrVecImm || in.op == Arm64Op::kStpVec) &&
                    in.memSize == 8 && in.rn == 31u) {
                    uint32_t vm = (1u << in.rd) | (in.op == Arm64Op::kStpVec ? (1u << in.ra) : 0u);
                    if ((writtenSoFar & vm) != 0u) badCalleeDMask |= (writtenSoFar & vm);
                } else if ((in.op == Arm64Op::kLdrVecImm || in.op == Arm64Op::kLdpVec) &&
                           in.memSize == 8 && in.rn == 31u) {
                    uint32_t vm = (1u << in.rd) | (in.op == Arm64Op::kLdpVec ? (1u << in.ra) : 0u);
                    if (!bbEndsInRet[b]) {
                        badCalleeDMask |= vm;
                    } else {
                        for (uint32_t k = i + 1u; k < blocks[b].endIdx; ++k) {
                            const auto& nk = insns[k];
                            uint32_t touch = 0u;
                            if (nk.op == Arm64Op::kFpSimd) {
                                touch = fpInfos[k].readVec | fpInfos[k].writeVec;
                            } else if (nk.op == Arm64Op::kLdrVecImm || nk.op == Arm64Op::kStrVecImm ||
                                       nk.op == Arm64Op::kLdrVecReg || nk.op == Arm64Op::kStrVecReg ||
                                       nk.op == Arm64Op::kLdrVecLit || nk.op == Arm64Op::kDupVec) {
                                touch = (1u << nk.rd);
                            } else if (nk.op == Arm64Op::kLdpVec || nk.op == Arm64Op::kStpVec) {
                                touch = (1u << nk.rd) | (1u << nk.ra);
                            } else if (nk.op == Arm64Op::kVecMov) {
                                touch = (1u << nk.rd) | (1u << nk.rn);
                            }
                            if (touch & vm) { badCalleeDMask |= (touch & vm); }
                        }
                    }
                    writtenSoFar |= vm;
                } else if (in.op == Arm64Op::kLdrVecImm || in.op == Arm64Op::kStrVecImm ||
                           in.op == Arm64Op::kLdrVecReg || in.op == Arm64Op::kStrVecReg ||
                           in.op == Arm64Op::kLdrVecLit) {
                    if (in.memSize == 4) scalarF32UseMask |= (1u << in.rd);
                    else                 badCalleeDMask |= (1u << in.rd);
                    if (in.op != Arm64Op::kStrVecImm && in.op != Arm64Op::kStrVecReg) {
                        writtenSoFar |= (1u << in.rd);
                    }
                } else if (in.op == Arm64Op::kLdpVec || in.op == Arm64Op::kStpVec) {
                    uint32_t vm = (1u << in.rd) | (1u << in.ra);
                    if (in.memSize == 4) scalarF32UseMask |= vm;
                    else                 badCalleeDMask |= vm;
                    if (in.op == Arm64Op::kLdpVec) writtenSoFar |= vm;
                } else if (in.op == Arm64Op::kDupVec) {
                    writtenSoFar |= (1u << in.rd);
                } else if (in.op == Arm64Op::kVecMov) {
                    badCalleeDMask |= (1u << in.rd) | (1u << in.rn);
                    writtenSoFar |= (1u << in.rd);
                } else if (in.op == Arm64Op::kFpSimd && fpInfos[i].supported) {
                    uint32_t allV = fpInfos[i].readVec | fpInfos[i].writeVec;
                    scalarF32UseMask |= (allV & ~fpInfos[i].nonScalarF32Vec);
                    badCalleeDMask |= fpInfos[i].nonScalarF32Vec;
                    writtenSoFar |= fpInfos[i].writeVec;
                } else if (in.op == Arm64Op::kBl || in.op == Arm64Op::kBlr) {
                    writtenSoFar |= rl.writeVecMask;
                }
            }
        }
        uint32_t promoteMask = rl.nonScalarF32VecMask & scalarF32UseMask & ~badCalleeDMask;
        if (promoteMask != 0u) {
            rl.calleeSaveDMask = promoteMask;
            rl.nonScalarF32VecMask &= ~promoteMask;
        }
    }

    // 4d. Wave 4: Backward GPR liveness for layout.fastLeafClobberMask at BLR sites!
    // Allows BLR to dispatch pure-ALU leaf virtual methods via register-to-register table 1
    // (ZERO mem1 spill/reload, ZERO x30 write, ZERO status check) whenever no clobbered
    // scratch register (e.g. x8, x9) is read after the BLR before being overwritten!
    std::vector<uint8_t> canFastLeafBlr(nInsns, 0u);
    if (layout.numFastLeafs > 0u && rl.usesSp && (rl.writeGprMask & (1u << 30)) != 0u) {
        bool hasAnyBlr = false;
        for (uint32_t i = 0; i < nInsns; ++i) {
            if (insnSupported[i] && insns[i].op == Arm64Op::kBlr) { hasAnyBlr = true; break; }
        }
        if (hasAnyBlr) {
            const uint32_t clobMask = layout.fastLeafClobberMask;
            auto getInsnRwGpr = [&](uint32_t idx, uint32_t& rM, uint32_t& wM) {
                rM = 0u; wM = 0u;
                const auto& in = insns[idx];
                auto mr = [&](uint8_t r) { if (r < 31u) rM |= (1u << r); };
                auto mw = [&](uint8_t r) { if (r < 31u) wM |= (1u << r); };
                if (in.op == Arm64Op::kFpSimd) {
                    rM = fpInfos[idx].readGpr; wM = fpInfos[idx].writeGpr; return;
                }
                switch (in.op) {
                    case Arm64Op::kNop: case Arm64Op::kClrex: case Arm64Op::kB: case Arm64Op::kBCond:
                        break;
                    case Arm64Op::kAdr: case Arm64Op::kMovz: case Arm64Op::kMovn: case Arm64Op::kLdrLit:
                    case Arm64Op::kMrs:
                        mw(in.rd); break;
                    case Arm64Op::kMovk: case Arm64Op::kBfm:
                        mr(in.rd); mr(in.rn); mw(in.rd); break;
                    case Arm64Op::kAddImm: case Arm64Op::kSubImm:
                    case Arm64Op::kAndImm: case Arm64Op::kOrrImm: case Arm64Op::kEorImm:
                    case Arm64Op::kUbfm: case Arm64Op::kSbfm:
                    case Arm64Op::kRbit: case Arm64Op::kRev:
                    case Arm64Op::kClz:
                        mr(in.rn); mw(in.rd); break;
                    case Arm64Op::kAddReg: case Arm64Op::kSubReg: case Arm64Op::kAddExt: case Arm64Op::kSubExt:
                    case Arm64Op::kAdc: case Arm64Op::kSbc:
                    case Arm64Op::kAndReg: case Arm64Op::kOrrReg: case Arm64Op::kEorReg:
                    case Arm64Op::kUdiv: case Arm64Op::kSdiv:
                    case Arm64Op::kLslv: case Arm64Op::kLsrv: case Arm64Op::kAsrv: case Arm64Op::kRorv:
                    case Arm64Op::kExtr: case Arm64Op::kCsel: case Arm64Op::kCsinc: case Arm64Op::kCsinv:
                    case Arm64Op::kCsneg: case Arm64Op::kSmulh: case Arm64Op::kUmulh:
                        mr(in.rn); mr(in.rm); mw(in.rd); break;
                    case Arm64Op::kMadd: case Arm64Op::kMsub: case Arm64Op::kSmaddl: case Arm64Op::kUmaddl:
                        mr(in.rn); mr(in.rm); mr(in.ra); mw(in.rd); break;
                    case Arm64Op::kCcmpReg: case Arm64Op::kCcmnReg:
                        mr(in.rn); mr(in.rm); break;
                    case Arm64Op::kCcmpImm: case Arm64Op::kCcmnImm:
                        mr(in.rn); break;
                    case Arm64Op::kLdrImm: case Arm64Op::kLdar: case Arm64Op::kLdxr:
                        mr(in.rn); mw(in.rd); if (in.writeback) mw(in.rn); break;
                    case Arm64Op::kStrImm: case Arm64Op::kStlr:
                        mr(in.rn); mr(in.rd); if (in.writeback) mw(in.rn); break;
                    case Arm64Op::kLdrReg:
                        mr(in.rn); mr(in.rm); mw(in.rd); break;
                    case Arm64Op::kStrReg:
                        mr(in.rn); mr(in.rm); mr(in.rd); break;
                    case Arm64Op::kLdp:
                        mr(in.rn); mw(in.rd); mw(in.ra); if (in.writeback) mw(in.rn); break;
                    case Arm64Op::kStp:
                        mr(in.rn); mr(in.rd); mr(in.ra); if (in.writeback) mw(in.rn); break;
                    case Arm64Op::kLdrVecImm: case Arm64Op::kStrVecImm: case Arm64Op::kLdpVec: case Arm64Op::kStpVec:
                        mr(in.rn); if (in.writeback) mw(in.rn); break;
                    case Arm64Op::kLdrVecReg: case Arm64Op::kStrVecReg:
                        mr(in.rn); mr(in.rm); break;
                    case Arm64Op::kLdrVecLit: case Arm64Op::kDupVec: case Arm64Op::kVecMov:
                        break;
                    case Arm64Op::kCbz: case Arm64Op::kCbnz: case Arm64Op::kTbz: case Arm64Op::kTbnz:
                    case Arm64Op::kMsr:
                        mr(in.rd); break;
                    case Arm64Op::kRet: case Arm64Op::kBr:
                        mr(in.rn); break;
                    case Arm64Op::kBl:
                        rM = 0xFFu; wM = 0x7FFFFu; break; // AAPCS64 call reads x0..x7, clobbers x0..x18
                    case Arm64Op::kBlr:
                        mr(in.rn); rM |= 0xFFu; wM = 0x7FFFFu; break;
                    default:
                        rM = clobMask; break; // conservative
                }
                rM &= clobMask;
                wM &= clobMask;
            };

            std::vector<uint32_t> gUse(nBlocks, 0u), gDef(nBlocks, 0u);
            for (uint32_t b = 0; b < nBlocks; ++b) {
                uint32_t killed = 0u;
                for (uint32_t i = blocks[b].startIdx; i < blocks[b].endIdx; ++i) {
                    if (!insnSupported[i]) { gUse[b] |= (clobMask & ~killed); break; }
                    uint32_t rM = 0u, wM = 0u;
                    getInsnRwGpr(i, rM, wM);
                    gUse[b] |= (rM & ~killed);
                    gDef[b] |= wM;
                    killed |= wM;
                }
            }
            std::vector<uint32_t> gLiveIn(nBlocks, 0u), gLiveOut(nBlocks, 0u);
            bool chg = true;
            while (chg) {
                chg = false;
                for (int b = static_cast<int>(nBlocks) - 1; b >= 0; --b) {
                    // On normal AAPCS64 RET, x8..x18 are volatile scratch regs; only x1..x7 conservatively live-out.
                    // On non-RET side-exit, all clobMask regs are conservatively live-out.
                    uint32_t outL = 0u;
                    if (blocks[b].exitsToHost) {
                        bool isRetExit = (blocks[b].endIdx > blocks[b].startIdx &&
                                          insnSupported[blocks[b].endIdx - 1u] &&
                                          insns[blocks[b].endIdx - 1u].op == Arm64Op::kRet);
                        outL = isRetExit ? (clobMask & 0xFEu) : clobMask;
                    }
                    for (uint32_t s : blocks[b].succs) outL |= gLiveIn[s];
                    uint32_t inL = gUse[b] | (outL & ~gDef[b]);
                    if (outL != gLiveOut[b] || inL != gLiveIn[b]) {
                        gLiveOut[b] = outL;
                        gLiveIn[b] = inL;
                        chg = true;
                    }
                }
            }
            for (uint32_t b = 0; b < nBlocks; ++b) {
                uint32_t live = gLiveOut[b];
                for (int i = static_cast<int>(blocks[b].endIdx) - 1; i >= static_cast<int>(blocks[b].startIdx); --i) {
                    if (!insnSupported[i]) { live = clobMask; continue; }
                    if (insns[i].op == Arm64Op::kBlr && (live & clobMask) == 0u) {
                        canFastLeafBlr[i] = 1u;
                    }
                    uint32_t rM = 0u, wM = 0u;
                    getInsnRwGpr(static_cast<uint32_t>(i), rM, wM);
                    live = rM | (live & ~wM);
                }
            }
        }
    }

    rl.finalize();

    // 5. Emit Wasm function body
    WasmBuf& body = out.body;
    rl.emitLocalDecls(body);

    // Load only used registers from mem1 into dense Wasm locals + pin arenaHi32, arenaBase & budget in locals!
    const bool singleBlockFast = (nBlocks == 1u && !hasLoops && !hasSideExits);
    emitLoadUsedRegs(body, opts, rl);
    body.globalGet(kGlobArenaHi32);
    body.localTee(FuncRegLayout::kLocArenaHi);
    body.u8(0xAD); // i64.extend_i32_u
    body.i64Const(32);
    body.u8(0x86); // i64.shl -> (u64)arenaHi32 << 32
    body.localSet(FuncRegLayout::kLocArenaBase);
    body.globalGet(kGlobSoBase);
    body.localSet(FuncRegLayout::kLocSoBase);
    if (opts.enableMem1StackWin) {
        body.i32Const(0); body.loadMem1I64(0x0400u); body.localSet(FuncRegLayout::kLocSpWinBase);
        body.i32Const(0); body.loadMem1I32(0x0408u); body.localSet(FuncRegLayout::kLocSpWinSize);
        body.i32Const(0); body.loadMem1I64(0x0410u); body.localSet(FuncRegLayout::kLocTlsWinBase);
    }
    if (hasLoops) {
        body.globalGet(kGlobBudget);
        body.localSet(FuncRegLayout::kLocBudget);
    }
    if (!singleBlockFast) {
        body.i32Const(0);
        body.localSet(FuncRegLayout::kLocBbIdx);

        // Wave 6a: Shared cold bailout block $bail wrapping loop $L (depth = curOuterLDepth + 1)
        body.u8(0x02); body.u8(0x40); // block $bail

        // Main basic-block dispatch loop $L (safepoint/budget checked on exact-PC backedges)
        body.u8(0x03); body.u8(0x40); // loop $L

        // Open (nBlocks + 1) nested blocks for br_table dispatch
        for (uint32_t k = 0; k <= nBlocks; ++k) {
            body.u8(0x02); body.u8(0x40);
        }
        body.localGet(FuncRegLayout::kLocBbIdx);
        body.u8(0x0E); // br_table
        body.u32(nBlocks);
        for (uint32_t b = 0; b < nBlocks; ++b) body.u32(b);
        body.u32(nBlocks);
    }

    // Emit volatile uncached ART x21 suspend check (invoked only once per 65,536 iterations!)
    auto emitArtSuspendCheckBody = [&](uint32_t ldrRelOff, uint32_t bailDepthAtHere) {
        const uint32_t b1 = (bailDepthAtHere != ~0u) ? (bailDepthAtHere + 1u) : ~0u;
        emitGetX(body, rl, 21u, false);
        body.u8(0x50); // i64.eqz -> x21 == 0: bail out at exact ldrRelOff for real SIGSEGV
        body.u8(0x04); body.u8(0x40);
        emitFastBail(body, opts, rl, ldrRelOff, b1);
        body.u8(0x0B);
        emitGetX(body, rl, 21u, false);
        body.i32Const(8);
        body.i32Const(2); // isSigned == 2 => volatile uncached ART suspend read
        body.call(layout.fnSlowLoad);
        body.localSet(FuncRegLayout::kLocR);
        if (opts.pauseFlagOff != 0) {
            body.i32Const(0);
            body.loadMem1I32(opts.pauseFlagOff);
            body.u8(0x04); body.u8(0x40);
            emitFastBail(body, opts, rl, ldrRelOff, b1);
            body.u8(0x0B);
        }
        // Android 14 ART suspend trigger is self-referential (*x21 == x21 when unarmed).
        // Only write x21 inside the cold `val != x21` bailout branch so x21 stays 100% loop-invariant
        // (eliminating loop-header phi move & double-branch trampoline on EVERY iteration!).
        body.localGet(FuncRegLayout::kLocR);
        emitGetX(body, rl, 21u, false);
        body.u8(0x52); // i64.ne -> changed (including GC armed val == 0)
        body.u8(0x04); body.u8(0x40);
        body.localGet(FuncRegLayout::kLocR);
        emitSetXFromTop(body, rl, 21u, true, false);
        emitFastBail(body, opts, rl, ldrRelOff + 4u, b1);
        body.u8(0x0B);
    };

    auto emitBackedgeCheck = [&](uint32_t targetRelOff, uint32_t bailDepthAtHere,
                                 uint32_t fusedArtSuspendRel = ~0u,
                                 uint32_t directLoopDepth = ~0u) {
        // Pure register decrement! Zero global/memory traffic except once every 65,536 iterations (~200us)!
        body.localGet(FuncRegLayout::kLocBudget);
        body.i32Const(1);
        body.u8(0x6B);
        body.localTee(FuncRegLayout::kLocBudget);
        body.i32Const(65535);
        body.u8(0x71); // i32.and
        if (directLoopDepth != ~0u) {
            // Single direct backward branch `b.ne loop_head`! Cold ART suspend / bailout stays out-of-line.
            body.u8(0x0D); body.u32(directLoopDepth); // br_if $loop
            if (fusedArtSuspendRel != ~0u) {
                emitArtSuspendCheckBody(fusedArtSuspendRel, bailDepthAtHere);
            }
            body.localGet(FuncRegLayout::kLocBudget);
            body.globalSet(kGlobBudget);
            body.localGet(FuncRegLayout::kLocBudget);
            body.i32Const(0);
            body.u8(0x4C);
            if (opts.pauseFlagOff != 0) {
                body.i32Const(0);
                body.loadMem1I32(opts.pauseFlagOff);
                body.u8(0x72);
            }
            body.u8(0x04); body.u8(0x40);
            emitFastBail(body, opts, rl, targetRelOff,
                         (bailDepthAtHere != ~0u) ? (bailDepthAtHere + 1u) : ~0u);
            body.u8(0x0B);
            return;
        }
        const uint32_t b1 = (bailDepthAtHere != ~0u) ? (bailDepthAtHere + 1u) : ~0u;
        const uint32_t b2 = (bailDepthAtHere != ~0u) ? (bailDepthAtHere + 2u) : ~0u;
        body.u8(0x45); // i32.eqz -> fires every 65,536 backedges
        body.u8(0x04); body.u8(0x40);
        if (fusedArtSuspendRel != ~0u) {
            emitArtSuspendCheckBody(fusedArtSuspendRel, b1);
        }
        body.localGet(FuncRegLayout::kLocBudget);
        body.globalSet(kGlobBudget);
        body.localGet(FuncRegLayout::kLocBudget);
        body.i32Const(0);
        body.u8(0x4C);
        if (opts.pauseFlagOff != 0) {
            body.i32Const(0);
            body.loadMem1I32(opts.pauseFlagOff);
            body.u8(0x72);
        }
        body.u8(0x04); body.u8(0x40);
        emitFastBail(body, opts, rl, targetRelOff, b2);
        body.u8(0x0B);
        body.u8(0x0B);
    };

    // Emit direct 1-instruction Wasm compare into kLocTmpI32 for fused CMP/SUBS/ADDS/ANDS + B.cc/CSEL
    auto emitFusedSubCond = [&](bool is64, uint8_t cond) {
        auto pushAB = [&]() {
            body.localGet(FuncRegLayout::kLocA);
            if (!is64) body.u8(0xA7);
            body.localGet(FuncRegLayout::kLocB);
            if (!is64) body.u8(0xA7);
        };
        if (cond == 0xEu || cond == 0xFu) {
            body.i32Const(1);
        } else if (cond == 0x4u || cond == 0x5u) { // MI / PL -> sign bit of result R
            body.localGet(FuncRegLayout::kLocR);
            if (!is64) { body.u8(0xA7); body.i32Const(0); body.u8(cond == 0x4u ? 0x48 : 0x4E); }
            else       { body.i64Const(0); body.u8(cond == 0x4u ? 0x53 : 0x59); }
        } else {
            pushAB();
            if (!is64) {
                switch (cond) {
                    case 0x0u: body.u8(0x46); break; // eq
                    case 0x1u: body.u8(0x47); break; // ne
                    case 0x2u: body.u8(0x4F); break; // ge_u (CS/HS)
                    case 0x3u: body.u8(0x49); break; // lt_u (CC/LO)
                    case 0x8u: body.u8(0x4B); break; // gt_u (HI)
                    case 0x9u: body.u8(0x4D); break; // le_u (LS)
                    case 0xAu: body.u8(0x4E); break; // ge_s (GE)
                    case 0xBu: body.u8(0x48); break; // lt_s (LT)
                    case 0xCu: body.u8(0x4A); break; // gt_s (GT)
                    case 0xDu: body.u8(0x4C); break; // le_s (LE)
                    default:   body.u8(0x46); break;
                }
            } else {
                switch (cond) {
                    case 0x0u: body.u8(0x51); break; // eq
                    case 0x1u: body.u8(0x52); break; // ne
                    case 0x2u: body.u8(0x5A); break; // ge_u (CS/HS)
                    case 0x3u: body.u8(0x54); break; // lt_u (CC/LO)
                    case 0x8u: body.u8(0x56); break; // gt_u (HI)
                    case 0x9u: body.u8(0x58); break; // le_u (LS)
                    case 0xAu: body.u8(0x59); break; // ge_s (GE)
                    case 0xBu: body.u8(0x53); break; // lt_s (LT)
                    case 0xCu: body.u8(0x55); break; // gt_s (GT)
                    case 0xDu: body.u8(0x57); break; // le_s (LE)
                    default:   body.u8(0x51); break;
                }
            }
        }
        body.localSet(FuncRegLayout::kLocFusedCond);
    };

    auto emitFusedResultCond = [&](bool is64, uint8_t cond) {
        body.localGet(FuncRegLayout::kLocR);
        if (!is64) {
            body.u8(0xA7);
            if (cond == 0x0u)      { body.u8(0x45); } // eqz
            else if (cond == 0x1u) { body.i32Const(0); body.u8(0x47); } // ne 0
            else if (cond == 0x4u) { body.i32Const(0); body.u8(0x48); } // lt_s 0
            else                   { body.i32Const(0); body.u8(0x4E); } // ge_s 0
        } else {
            if (cond == 0x0u)      { body.u8(0x50); } // i64.eqz
            else if (cond == 0x1u) { body.i64Const(0); body.u8(0x52); } // ne 0
            else if (cond == 0x4u) { body.i64Const(0); body.u8(0x53); } // lt_s 0
            else                   { body.i64Const(0); body.u8(0x59); } // ge_s 0
        }
        body.localSet(FuncRegLayout::kLocFusedCond);
    };

    // Cold-path helper: materialize exact NZCV for a deferred non-adjacent CMP right before bailout!
    auto emitDeferredCmpFlags = [&](int32_t prodIdx) {
        if (prodIdx < 0) return;
        const auto& p = insns[static_cast<uint32_t>(prodIdx)];
        const bool p64 = (p.is64 != 0);
        if (p.op == Arm64Op::kSubImm) {
            emitGetX(body, rl, p.rn, true);
            body.localTee(FuncRegLayout::kLocA);
            body.i64Const(static_cast<int64_t>(p.imm));
            body.localTee(FuncRegLayout::kLocB);
            body.u8(0x7D);
            body.localSet(FuncRegLayout::kLocR);
            emitSetSubFlags(body, p64, FuncRegLayout::kLocA, FuncRegLayout::kLocB, FuncRegLayout::kLocR);
        } else if (p.op == Arm64Op::kSubReg) {
            emitGetX(body, rl, p.rn, false);
            body.localTee(FuncRegLayout::kLocA);
            emitGetX(body, rl, p.rm, false);
            emitShiftVal(body, p64, p.shiftType, p.shiftAmt);
            body.localTee(FuncRegLayout::kLocB);
            body.u8(0x7D);
            body.localSet(FuncRegLayout::kLocR);
            emitSetSubFlags(body, p64, FuncRegLayout::kLocA, FuncRegLayout::kLocB, FuncRegLayout::kLocR);
        } else if (p.op == Arm64Op::kSubExt) {
            emitGetX(body, rl, p.rn, true);
            body.localTee(FuncRegLayout::kLocA);
            emitGetX(body, rl, p.rm, false);
            emitExtendVal(body, p.extType, p.shiftAmt);
            body.localTee(FuncRegLayout::kLocB);
            body.u8(0x7D);
            body.localSet(FuncRegLayout::kLocR);
            emitSetSubFlags(body, p64, FuncRegLayout::kLocA, FuncRegLayout::kLocB, FuncRegLayout::kLocR);
        }
    };

    auto emitInlineFpMathCall = [&](AotLeafLibcKind kind) {
        auto getS = [&](uint8_t r) {
            body.localGet(rl.vecLocal[r]);
            if (!rl.isScalarF32(r)) body.simdLane(0x1F, 0);
        };
        auto getD = [&](uint8_t r) {
            body.localGet(rl.vecLocal[r]);
            if (!rl.isScalarF64(r)) body.simdLane(0x21, 0);
        };
        auto setS0 = [&]() {
            if (rl.isScalarF32(0)) {
                body.localSet(rl.vecLocal[0]);
            } else {
                body.localSet(FuncRegLayout::kLocTmpF32);
                body.v128ConstZero();
                body.localGet(FuncRegLayout::kLocTmpF32);
                body.simdLane(0x20, 0);
                body.localSet(rl.vecLocal[0]);
            }
        };
        auto setD0 = [&]() {
            if (rl.isScalarF64(0)) {
                body.localSet(rl.vecLocal[0]);
            } else {
                body.localSet(FuncRegLayout::kLocTmpF64);
                body.v128ConstZero();
                body.localGet(FuncRegLayout::kLocTmpF64);
                body.simdLane(0x22, 0);
                body.localSet(rl.vecLocal[0]);
            }
        };
        switch (kind) {
            case AotLeafLibcKind::kFabsf:  getS(0); body.u8(0x8B); setS0(); break;
            case AotLeafLibcKind::kFabs:   getD(0); body.u8(0x99); setD0(); break;
            case AotLeafLibcKind::kSqrtf:  getS(0); body.u8(0x91); setS0(); break;
            case AotLeafLibcKind::kSqrt:   getD(0); body.u8(0x9F); setD0(); break;
            case AotLeafLibcKind::kFloorf: getS(0); body.u8(0x8E); setS0(); break;
            case AotLeafLibcKind::kFloor:  getD(0); body.u8(0x9C); setD0(); break;
            case AotLeafLibcKind::kCeilf:  getS(0); body.u8(0x8D); setS0(); break;
            case AotLeafLibcKind::kCeil:   getD(0); body.u8(0x9B); setD0(); break;
            case AotLeafLibcKind::kTruncf: getS(0); body.u8(0x8F); setS0(); break;
            case AotLeafLibcKind::kTrunc:  getD(0); body.u8(0x9D); setD0(); break;
            case AotLeafLibcKind::kRoundf: getS(0); body.u8(0x90); setS0(); break;
            case AotLeafLibcKind::kRound:  getD(0); body.u8(0x9E); setD0(); break;
            case AotLeafLibcKind::kFminf:  getS(0); getS(1); body.u8(0x96); setS0(); break;
            case AotLeafLibcKind::kFmin:   getD(0); getD(1); body.u8(0xA4); setD0(); break;
            case AotLeafLibcKind::kFmaxf:  getS(0); getS(1); body.u8(0x97); setS0(); break;
            case AotLeafLibcKind::kFmax:   getD(0); getD(1); body.u8(0xA5); setD0(); break;
            default: break;
        }
    };

    // Emit mem2 8-byte slot offset from i32 relOff on top of stack!
    // Mode 1: (rel32 & byteMask) -> 1 single ARM64 `and` instruction!
    // Mode 2: ((rel32 << 1) & byteMask) -> 2 instructions, 0 multiply!
    // Mode 0: (((rel32 >>> 2) * mult) >>> rshift) << 3 -> general multiplicative hash.
    auto emitMem2SlotOffFromI32 = [&]() {
        if (layout.mem2HashMode == 1u) {
            body.i32Const(static_cast<int32_t>(layout.mem2HashByteMask));
            body.u8(0x71); // i32.and (ONE instruction!)
        } else if (layout.mem2HashMode == 2u) {
            body.i32Const(1); body.u8(0x74); // i32.shl
            body.i32Const(static_cast<int32_t>(layout.mem2HashByteMask));
            body.u8(0x71); // i32.and
        } else {
            const uint32_t rshift = 32u - layout.mem2HashShiftBits;
            body.i32Const(2); body.u8(0x76); // i32.shr_u
            body.i32Const(static_cast<int32_t>(layout.mem2HashMult));
            body.u8(0x6C); // i32.mul
            body.i32Const(static_cast<int32_t>(rshift));
            body.u8(0x76); // i32.shr_u
            body.i32Const(3); body.u8(0x74); // i32.shl
        }
    };

    // Inline static mem2 direct-mapped hash lookup (0 function call, 0 br_table mispredict!)
    // Input: rel32 in kLocTmpI32. Leaves resolved tableIdx (0..N-1 or -1) in kLocTmpI32 and on stack.
    auto emitResolveLocalInline = [&]() {
        if (layout.hasMem2Hash) {
            body.localGet(FuncRegLayout::kLocTmpI32);
            emitMem2SlotOffFromI32();
            body.loadMem2I64(0);
            body.localTee(FuncRegLayout::kLocB); // entry = (tableIdx << 32) | (relOff | nonFastBit31)
            body.u8(0xA7);
            body.i32Const(0x7FFFFFFF); body.u8(0x71); // clear bit 31 non-fast-leaf marker
            body.localGet(FuncRegLayout::kLocTmpI32);
            body.u8(0x46); // i32.eq
            body.u8(0x04); body.u8(0x7F); // if (result i32)
            body.localGet(FuncRegLayout::kLocB);
            body.i64Const(32); body.u8(0x88); body.u8(0xA7); // tableIdx!
            body.u8(0x05); // collision or miss -> fallback to exact fnResolveLocal
            body.localGet(FuncRegLayout::kLocTmpI32);
            body.call(layout.fnResolveLocal);
            body.u8(0x0B);
            body.localTee(FuncRegLayout::kLocTmpI32);
        } else {
            body.localGet(FuncRegLayout::kLocTmpI32);
            body.call(layout.fnResolveLocal);
            body.localTee(FuncRegLayout::kLocTmpI32);
        }
    };

    auto emitIndirectOrCrossCall = [&](uint32_t nextRelOff, bool isCall, uint32_t locTargetVa,
                                       bool canFastLeaf = false) {
        if (isCall && canFastLeaf && layout.numFastLeafs > 0u) {
            // Wave 6c Ultra-Fast Register-ABI Fast-Leaf BLR path!
            // Zero-multiply 1-insn mem2 hash + single i64.eq + direct call fnFastLeafSwitch
            // + tiny out-of-line cold fallback fnSlowIndirect (prevents 128-case fnResolveLocal inlining!).
            body.localGet(locTargetVa);
            body.localGet(FuncRegLayout::kLocSoBase);
            body.u8(0x7D); // rel64 = targetVa - soBase
            body.localTee(FuncRegLayout::kLocR);
            if (layout.hasMem2Hash) {
                body.u8(0xA7);
                emitMem2SlotOffFromI32();
                body.loadMem2I64(0);
                body.localTee(FuncRegLayout::kLocB); // entry = (tableIdx << 32) | (relOff | nonFastBit31)
                body.i64Const(0xFFFFFFFFLL); body.u8(0x83);
                body.localGet(FuncRegLayout::kLocR);
                body.u8(0x51); // SINGLE i64.eq proves in-chunk + hit + fast-leaf (< numFastLeafs)!
                body.u8(0x04); body.u8(0x40);
                for (uint8_t arg = 0; arg < 4u; ++arg) {
                    if (rl.usedGprMask & (1u << arg)) {
                        emitGetX(body, rl, arg, false);
                    } else if (layout.fastLeafReadArgMask & (1u << arg)) {
                        body.i32Const(0);
                        body.loadMem1I64(opts.regXOff + arg * 8u);
                    } else {
                        body.i64Const(0);
                    }
                }
                body.localGet(FuncRegLayout::kLocB);
                body.i64Const(32); body.u8(0x88); body.u8(0xA7); // tableIdx (0..numFastLeafs-1)
                if (layout.fnFastLeafSwitch != ~0u) {
                    body.call(layout.fnFastLeafSwitch); // Direct call -> V8 TurboFan inlines switch + leaf!
                } else {
                    body.callIndirect(kTypeFastLeaf, 1);
                }
                if (rl.usedGprMask & 1u) {
                    emitSetXFromTop(body, rl, 0, true, false);
                } else {
                    body.localSet(FuncRegLayout::kLocR);
                    body.i32Const(0); body.localGet(FuncRegLayout::kLocR);
                    body.storeMem1I64(opts.regXOff);
                }
                body.u8(0x05); // tiny cold fallback -> out-of-line fnSlowIndirect via table 1 (NEVER inlined!)
                emitPicAddr(body, static_cast<int64_t>(nextRelOff));
                emitSetXFromTop(body, rl, 30, true, false);
                emitFlushRegs(body, opts, rl, false);
                body.localGet(locTargetVa);
                body.i32Const(static_cast<int32_t>(layout.numFastLeafs));
                body.callIndirect(kTypeDispatchCross, 1);
                body.localTee(FuncRegLayout::kLocTmpI32);
                body.i32Const(static_cast<int32_t>(opts.statusOk));
                body.u8(0x47);
                body.u8(0x04); body.u8(0x40);
                body.localGet(FuncRegLayout::kLocTmpI32);
                body.u8(0x0F);
                body.u8(0x0B);
                emitLoadUsedRegs(body, opts, rl);
                body.u8(0x0B);
                return;
            }
            body.i64Const(32); body.u8(0x88); body.u8(0x50); // high 32 bits == 0?
            body.u8(0x04); body.u8(0x40); // if (in 4GiB range of soBase)
            body.localGet(FuncRegLayout::kLocR);
            body.u8(0xA7);
            body.localSet(FuncRegLayout::kLocTmpI32);
            emitResolveLocalInline(); // leaves tableIdx in kLocTmpI32 & on stack
            body.i32Const(static_cast<int32_t>(layout.numFastLeafs));
            body.u8(0x49); // i32.lt_u -> 0 <= tableIdx < numFastLeafs!
            body.u8(0x04); body.u8(0x40);
            // Push (x0, x1, x2, x3) directly from Wasm locals -> ZERO mem1 traffic!
            for (uint8_t arg = 0; arg < 4u; ++arg) {
                if (rl.usedGprMask & (1u << arg)) {
                    emitGetX(body, rl, arg, false);
                } else if (layout.fastLeafReadArgMask & (1u << arg)) {
                    body.i32Const(0);
                    body.loadMem1I64(opts.regXOff + arg * 8u);
                } else {
                    body.i64Const(0);
                }
            }
            body.localGet(FuncRegLayout::kLocTmpI32);
            if (layout.fnFastLeafSwitch != ~0u) {
                body.call(layout.fnFastLeafSwitch);
            } else {
                body.callIndirect(kTypeFastLeaf, 1); // table 1!
            }
            if (rl.usedGprMask & 1u) {
                emitSetXFromTop(body, rl, 0, true, false);
            } else {
                body.localSet(FuncRegLayout::kLocR);
                body.i32Const(0); body.localGet(FuncRegLayout::kLocR);
                body.storeMem1I64(opts.regXOff);
            }
            body.u8(0x05); // else: non-fast-leaf local OR cross-chunk/external
            emitPicAddr(body, static_cast<int64_t>(nextRelOff));
            emitSetXFromTop(body, rl, 30, true, false);
            emitFlushRegs(body, opts, rl, false);
            body.localGet(FuncRegLayout::kLocTmpI32);
            body.i32Const(0);
            body.u8(0x4E); // i32.ge_s -> local in table 0
            body.u8(0x04); body.u8(0x7F);
            body.localGet(FuncRegLayout::kLocTmpI32);
            body.callIndirect(kTypeFnVoidI32, 0);
            body.u8(0x05);
            if (opts.useCrossDispatchImport) {
                body.localGet(locTargetVa);
                body.call(layout.fnDispatchCross);
            } else {
                body.i32Const(0); body.localGet(locTargetVa); body.storeMem1I64(opts.regPcOff);
                body.i32Const(static_cast<int32_t>(opts.statusPaused));
            }
            body.u8(0x0B);
            body.localTee(FuncRegLayout::kLocTmpI32);
            body.i32Const(static_cast<int32_t>(opts.statusOk));
            body.u8(0x47);
            body.u8(0x04); body.u8(0x40);
            body.localGet(FuncRegLayout::kLocTmpI32);
            body.u8(0x0F);
            body.u8(0x0B);
            emitLoadUsedRegs(body, opts, rl);
            body.u8(0x0B);
            body.u8(0x05); // else: high32 != 0 -> cross-chunk/external
            emitPicAddr(body, static_cast<int64_t>(nextRelOff));
            emitSetXFromTop(body, rl, 30, true, false);
            emitFlushRegs(body, opts, rl, false);
            if (opts.useCrossDispatchImport) {
                body.localGet(locTargetVa);
                body.call(layout.fnDispatchCross);
            } else {
                body.i32Const(0); body.localGet(locTargetVa); body.storeMem1I64(opts.regPcOff);
                body.i32Const(static_cast<int32_t>(opts.statusPaused));
            }
            body.localTee(FuncRegLayout::kLocTmpI32);
            body.i32Const(static_cast<int32_t>(opts.statusOk));
            body.u8(0x47);
            body.u8(0x04); body.u8(0x40);
            body.localGet(FuncRegLayout::kLocTmpI32);
            body.u8(0x0F);
            body.u8(0x0B);
            emitLoadUsedRegs(body, opts, rl);
            body.u8(0x0B);
            return;
        }

        // Standard path: Set LR for BLR/BL, flush only modified regs to mem1
        if (isCall) {
            emitPicAddr(body, static_cast<int64_t>(nextRelOff));
            emitSetXFromTop(body, rl, 30, true, false);
        }
        emitFlushRegs(body, opts, rl, false);

        // Check if targetVa is inside this chunk: rel = targetVa - kLocSoBase
        body.localGet(locTargetVa);
        body.localGet(FuncRegLayout::kLocSoBase);
        body.u8(0x7D); // i64.sub
        body.localTee(FuncRegLayout::kLocR);
        body.i64Const(32); body.u8(0x88); body.u8(0x50); // high 32 bits == 0
        body.u8(0x04); body.u8(0x7F); // if (result i32) -> status
        body.localGet(FuncRegLayout::kLocR);
        body.u8(0xA7);
        body.localSet(FuncRegLayout::kLocTmpI32);
        emitResolveLocalInline();
        body.i32Const(0);
        body.u8(0x4E); // i32.ge_s -> found in this chunk!
        body.u8(0x04); body.u8(0x7F);
        body.localGet(FuncRegLayout::kLocTmpI32);
        body.callIndirect(kTypeFnVoidI32, 0);
        body.u8(0x05); // else: cross-chunk or external
        if (opts.useCrossDispatchImport) {
            body.localGet(locTargetVa);
            body.call(layout.fnDispatchCross);
        } else {
            body.i32Const(0); body.localGet(locTargetVa); body.storeMem1I64(opts.regPcOff);
            body.i32Const(static_cast<int32_t>(opts.statusPaused));
        }
        body.u8(0x0B);
        body.u8(0x05); // high32 != 0 -> cross-chunk or external
        if (opts.useCrossDispatchImport) {
            body.localGet(locTargetVa);
            body.call(layout.fnDispatchCross);
        } else {
            body.i32Const(0); body.localGet(locTargetVa); body.storeMem1I64(opts.regPcOff);
            body.i32Const(static_cast<int32_t>(opts.statusPaused));
        }
        body.u8(0x0B);

        // Status on stack: if != statusOk, propagate immediately!
        body.localTee(FuncRegLayout::kLocTmpI32);
        body.i32Const(static_cast<int32_t>(opts.statusOk));
        body.u8(0x47); // i32.ne
        body.u8(0x04); body.u8(0x40);
        body.localGet(FuncRegLayout::kLocTmpI32);
        body.u8(0x0F); // return status
        body.u8(0x0B);

        if (isCall) {
            emitLoadUsedRegs(body, opts, rl);
        } else {
            body.i32Const(static_cast<int32_t>(opts.statusOk));
            body.u8(0x0F);
        }
    };

    // Wave 5b: Detect forward-structured multi-BB natural inner loops [b .. bEnd] (2..8 blocks)
    // with single header entry b, forward-only internal edges, and backedge(s) to b.
    // Emits a direct Wasm `loop` + nested forward `block`s so multi-BB loops (e.g. if-diamonds
    // inside for/while loops) run with ZERO br_table / $bbIdx dispatch overhead!
    std::vector<uint32_t> multiLoopEnd(nBlocks, ~0u);
    std::vector<uint8_t> multiLoopConsumed(nBlocks, 0u);
    if (!singleBlockFast && nBlocks >= 2u) {
        auto getBlockSuccs = [&](uint32_t bi, uint32_t outSucc[2], uint32_t& outCnt) {
            outCnt = 0u;
            const auto& blk = blocks[bi];
            if (blk.endIdx == blk.startIdx) return;
            uint32_t li = blk.endIdx - 1u;
            const auto& last = insns[li];
            if (!insnSupported[li]) return;
            bool isCond = (last.op == Arm64Op::kBCond || last.op == Arm64Op::kCbz ||
                           last.op == Arm64Op::kCbnz || last.op == Arm64Op::kTbz ||
                           last.op == Arm64Op::kTbnz);
            bool isUncond = (last.op == Arm64Op::kB);
            bool isTerm = (last.op == Arm64Op::kRet || last.op == Arm64Op::kBr ||
                           last.op == Arm64Op::kInvalid || last.op == Arm64Op::kSvc);
            if (isCond || isUncond) {
                if (last.imm >= funcRelOff && last.imm < funcEndRel && ((last.imm - funcRelOff) & 3u) == 0) {
                    uint32_t ti = static_cast<uint32_t>((last.imm - funcRelOff) >> 2);
                    outSucc[outCnt++] = insnToBb[ti];
                }
            }
            if (!isUncond && !isTerm) {
                uint32_t fallBb = (blk.endIdx < nInsns) ? insnToBb[blk.endIdx] : nBlocks;
                if (fallBb < nBlocks) outSucc[outCnt++] = fallBb;
            }
        };
        for (uint32_t b = 0; b < nBlocks; ++b) {
            if (multiLoopConsumed[b]) continue;
            uint32_t bestEnd = ~0u;
            uint32_t maxEnd = std::min<uint32_t>(nBlocks - 1u, b + 7u);
            for (uint32_t cand = maxEnd; cand > b; --cand) {
                if (multiLoopConsumed[cand]) continue;
                // Require cand to actually branch back to header b
                uint32_t s[2]; uint32_t sc = 0u;
                getBlockSuccs(cand, s, sc);
                bool hasBackToB = false;
                for (uint32_t si = 0; si < sc; ++si) {
                    if (s[si] == b) hasBackToB = true;
                }
                if (!hasBackToB) continue;
                // Condition 1: no block outside [b..cand] jumps or falls into [b+1..cand]
                bool ok = true;
                for (uint32_t x = 0; x < nBlocks && ok; ++x) {
                    if (x >= b && x <= cand) continue;
                    uint32_t xs[2]; uint32_t xsc = 0u;
                    getBlockSuccs(x, xs, xsc);
                    for (uint32_t si = 0; si < xsc; ++si) {
                        if (xs[si] > b && xs[si] <= cand) { ok = false; break; }
                    }
                }
                // Condition 2: every internal edge inside [b..cand] is strictly forward (s > k) or back to header b
                for (uint32_t k = b; k <= cand && ok; ++k) {
                    uint32_t ks[2]; uint32_t ksc = 0u;
                    getBlockSuccs(k, ks, ksc);
                    for (uint32_t si = 0; si < ksc; ++si) {
                        uint32_t dst = ks[si];
                        if (dst > b && dst <= k) { ok = false; break; }
                    }
                }
                if (ok) { bestEnd = cand; break; }
            }
            if (bestEnd != ~0u) {
                multiLoopEnd[b] = bestEnd;
                for (uint32_t k = b + 1u; k <= bestEnd; ++k) multiLoopConsumed[k] = 1u;
            }
        }
    }

    for (uint32_t outerB = 0; outerB < nBlocks; ++outerB) {
        if (!singleBlockFast) {
            body.u8(0x0B); // end block outerB -> label for bb outerB
        }
        const uint32_t loopDepth = nBlocks - outerB;
        if (multiLoopConsumed[outerB]) {
            // Consumed inside a structured multi-BB inner loop; unreachable from outer br_table.
            body.u8(0x00); // unreachable
            continue;
        }
        const uint32_t mEnd = multiLoopEnd[outerB];
        const bool isMultiLoop = (mEnd != ~0u);
        const uint32_t mCount = isMultiLoop ? (mEnd - outerB + 1u) : 1u;
        if (isMultiLoop) {
            body.u8(0x03); body.u8(0x40); // inner loop $inner
            for (uint32_t f = 0; f + 1u < mCount; ++f) {
                body.u8(0x02); body.u8(0x40); // forward block $B_{mCount-1-f}
            }
        }

        for (uint32_t subK = 0; subK < mCount; ++subK) {
            const uint32_t b = outerB + subK;
            if (isMultiLoop && subK > 0u) {
                body.u8(0x0B); // end forward block $B_{subK}
            }
            const uint32_t remFwd = isMultiLoop ? (mCount - 1u - subK) : 0u;
            const uint32_t innerLoopDepth = remFwd;
            const uint32_t outerLDepth = isMultiLoop ? (remFwd + 1u + loopDepth) : loopDepth;
            const auto& bb = blocks[b];
            bool terminated = false;

            // Detect tight single-block inner self-loop (terminator branches directly to bb.startIdx!)
            bool hasSelfLoop = false;
            if (!isMultiLoop && bb.endIdx > bb.startIdx) {
                const auto& lastIns = insns[bb.endIdx - 1u];
                if (insnSupported[bb.endIdx - 1u] &&
                    (lastIns.op == Arm64Op::kBCond || lastIns.op == Arm64Op::kCbz ||
                     lastIns.op == Arm64Op::kCbnz || lastIns.op == Arm64Op::kTbz ||
                     lastIns.op == Arm64Op::kTbnz || lastIns.op == Arm64Op::kB)) {
                    if (lastIns.imm == funcRelOff + bb.startIdx * 4u) {
                        hasSelfLoop = true;
                    }
                }
            }
            if (hasSelfLoop) {
                body.u8(0x03); body.u8(0x40); // inner loop $self (0 br_table overhead!)
            }
            const uint32_t curOuterLDepth = isMultiLoop ? outerLDepth : (hasSelfLoop ? (loopDepth + 1u) : loopDepth);
            const uint32_t bailDepth = singleBlockFast ? ~0u : (curOuterLDepth + 1u);

        // Wave 1: Coalesced Base-Register Span Check inside tight self-loops!
        // Proves [rn + minOff .. rn + maxEnd) ONCE per live base segment (count >= 2),
        // then emits raw 1-instruction unchecked mem0 loads/stores with ZERO slow_load calls!
        struct CoalescedGuard {
            bool valid = false;
            uint8_t rn = 0;
            int64_t minOff = 0;
            int64_t maxEnd = 0;
            uint32_t guardMin = 0;
            uint32_t spanLocal = 0; // kLocSpan0..3 when cached, 0 otherwise
        };
        const uint32_t bbLen = bb.endIdx - bb.startIdx;
        std::vector<CoalescedGuard> spanGuardAt;
        std::vector<uint8_t> uncheckedMem;
        std::vector<uint32_t> uncheckedSpanLoc;
        std::vector<uint32_t> uncheckedSpanOff;
        if (hasSelfLoop && bbLen >= 2u) {
            spanGuardAt.resize(bbLen);
            uncheckedMem.assign(bbLen, 0u);
            uncheckedSpanLoc.assign(bbLen, 0u);
            uncheckedSpanOff.assign(bbLen, 0u);
            struct ActiveSpan {
                bool active = false;
                int64_t minOff = 0;
                int64_t maxEnd = 0;
                bool hasStore = false;
                bool hasQ = false;
                std::vector<uint32_t> relIndices;
            };
            ActiveSpan active[31]{};
            // Track which of the 4 span locals (kLocSpan0..3) are free across non-overlapping lifetimes
            uint32_t spanSlotEnd[4] = {0u, 0u, 0u, 0u};
            auto flushSpan = [&](uint32_t r) {
                auto& sp = active[r];
                if (sp.active && sp.relIndices.size() >= 2u) {
                    uint32_t firstRel = sp.relIndices[0];
                    uint32_t lastRel = sp.relIndices.back();
                    if (!spanGuardAt[firstRel].valid) {
                        uint32_t assignedLoc = 0u;
                        for (uint32_t s = 0; s < 4u; ++s) {
                            if (spanSlotEnd[s] <= firstRel) {
                                assignedLoc = FuncRegLayout::kLocSpan0 + s;
                                spanSlotEnd[s] = lastRel + 1u;
                                break;
                            }
                        }
                        spanGuardAt[firstRel].valid = true;
                        spanGuardAt[firstRel].rn = static_cast<uint8_t>(r);
                        spanGuardAt[firstRel].minOff = sp.minOff;
                        spanGuardAt[firstRel].maxEnd = sp.maxEnd;
                        // Only stores protect [0..0x400000); read-only spans (including Q-loads) use guardMin=0
                        // so 0x100000000-spanBytes folds into 1-insn ARM64 bitmask immediate with ZERO sub!
                        spanGuardAt[firstRel].guardMin = sp.hasStore ? 0x400000u : 0u;
                        spanGuardAt[firstRel].spanLocal = assignedLoc;
                        for (uint32_t idx : sp.relIndices) {
                            uncheckedMem[idx] = 1u;
                            if (assignedLoc != 0u) {
                                int64_t relOff = static_cast<int64_t>(insns[bb.startIdx + idx].imm) - sp.minOff;
                                if (relOff >= 0 && relOff <= 0x7FFFFFFFLL) {
                                    uncheckedSpanLoc[idx] = assignedLoc;
                                    uncheckedSpanOff[idx] = static_cast<uint32_t>(relOff);
                                }
                            }
                        }
                    }
                }
                sp.active = false;
                sp.relIndices.clear();
            };
            auto writtenGprMask = [&](const Arm64Insn& in, const FpSimdRegInfo& fi) -> uint32_t {
                switch (in.op) {
                    case Arm64Op::kBl: case Arm64Op::kBlr: case Arm64Op::kBr:
                    case Arm64Op::kRet: case Arm64Op::kInvalid: case Arm64Op::kSvc:
                        return 0xFFFFFFFFu;
                    case Arm64Op::kNop: case Arm64Op::kB: case Arm64Op::kBCond:
                    case Arm64Op::kCbz: case Arm64Op::kCbnz: case Arm64Op::kTbz:
                    case Arm64Op::kTbnz: case Arm64Op::kMsr:
                        return 0u;
                    case Arm64Op::kStrImm: case Arm64Op::kStrReg: case Arm64Op::kStp:
                    case Arm64Op::kStlr: case Arm64Op::kStrVecImm: case Arm64Op::kStrVecReg:
                    case Arm64Op::kStpVec:
                        return (in.writeback != 0 && in.rn < 31u) ? (1u << in.rn) : 0u;
                    case Arm64Op::kLdrVecImm: case Arm64Op::kLdrVecReg: case Arm64Op::kLdrVecLit:
                    case Arm64Op::kLdpVec:
                        return (in.writeback != 0 && in.rn < 31u) ? (1u << in.rn) : 0u;
                    case Arm64Op::kLdp: {
                        uint32_t m = 0u;
                        if (in.rd < 31u) m |= (1u << in.rd);
                        if (in.ra < 31u) m |= (1u << in.ra);
                        if (in.writeback != 0 && in.rn < 31u) m |= (1u << in.rn);
                        return m;
                    }
                    case Arm64Op::kStxr: case Arm64Op::kCas:
                        return (in.rm < 31u) ? (1u << in.rm) : 0u;
                    default: {
                        if (fi.supported) return fi.writeGpr;
                        uint32_t m = (in.rd < 31u) ? (1u << in.rd) : 0u;
                        if (in.writeback != 0 && in.rn < 31u) m |= (1u << in.rn);
                        return m;
                    }
                }
            };
            for (uint32_t rel = 0; rel < bbLen; ++rel) {
                uint32_t idx = bb.startIdx + rel;
                const auto& in = insns[idx];
                if (!insnSupported[idx]) {
                    for (uint32_t r = 0; r < 31u; ++r) flushSpan(r);
                    break;
                }
                // Check if this instruction is a fixed-offset non-writeback mem op on rn < 31
                bool isFixedMem = false;
                bool isStore = false;
                bool isQ = false;
                int64_t off = static_cast<int64_t>(in.imm);
                int64_t sz = 0;
                if (in.writeback == 0 && in.rn < 31u) {
                    if (in.op == Arm64Op::kLdrImm || in.op == Arm64Op::kStrImm) {
                        bool isArtSusp = opts.isArtOat && in.op == Arm64Op::kLdrImm &&
                                         in.rn == 21u && in.rd == 21u && in.imm == 0 && in.memSize == 8;
                        if (!isArtSusp) {
                            isFixedMem = true; isStore = (in.op == Arm64Op::kStrImm); sz = in.memSize;
                        }
                    } else if (in.op == Arm64Op::kLdp || in.op == Arm64Op::kStp) {
                        isFixedMem = true; isStore = (in.op == Arm64Op::kStp); sz = static_cast<int64_t>(in.memSize) * 2;
                    } else if (in.op == Arm64Op::kLdrVecImm || in.op == Arm64Op::kStrVecImm) {
                        if (in.memSize == 16 || (in.memSize == 4 && rl.isScalarF32(in.rd)) ||
                            (in.memSize == 8 && rl.isScalarF64(in.rd))) {
                            isFixedMem = true; isStore = (in.op == Arm64Op::kStrVecImm);
                            isQ = (in.memSize == 16); sz = in.memSize;
                        }
                    } else if (in.op == Arm64Op::kLdpVec || in.op == Arm64Op::kStpVec) {
                        bool bothF32 = (in.memSize == 4 && rl.isScalarF32(in.rd) && rl.isScalarF32(in.ra));
                        bool bothF64 = (in.memSize == 8 && rl.isScalarF64(in.rd) && rl.isScalarF64(in.ra));
                        bool bothQ = (in.memSize == 16);
                        if (bothF32 || bothF64 || bothQ) {
                            isFixedMem = true; isStore = (in.op == Arm64Op::kStpVec);
                            isQ = bothQ; sz = static_cast<int64_t>(in.memSize) * 2;
                        }
                    }
                }
                if (isFixedMem) {
                    auto& sp = active[in.rn];
                    if (!sp.active) {
                        sp.active = true;
                        sp.minOff = off;
                        sp.maxEnd = off + sz;
                        sp.hasStore = isStore;
                        sp.hasQ = isQ;
                    } else {
                        if (off < sp.minOff) sp.minOff = off;
                        if (off + sz > sp.maxEnd) sp.maxEnd = off + sz;
                        sp.hasStore = sp.hasStore || isStore;
                        sp.hasQ = sp.hasQ || isQ;
                    }
                    sp.relIndices.push_back(rel);
                }
                uint32_t wmask = writtenGprMask(in, fpInfos[idx]);
                if (wmask == 0xFFFFFFFFu) {
                    for (uint32_t r = 0; r < 31u; ++r) flushSpan(r);
                } else if (wmask != 0u) {
                    for (uint32_t r = 0; r < 31u; ++r) {
                        if (wmask & (1u << r)) flushSpan(r);
                    }
                }
            }
            for (uint32_t r = 0; r < 31u; ++r) flushSpan(r);
        }

        auto emitUncheckedBase32 = [&](uint32_t bbRel, uint8_t rn, int64_t off, uint32_t& outWasmOff) {
            if (!uncheckedSpanLoc.empty() && uncheckedSpanLoc[bbRel] != 0u) {
                body.localGet(uncheckedSpanLoc[bbRel]);
                outWasmOff = uncheckedSpanOff[bbRel];
                return;
            }
            emitGetX(body, rl, rn, false);
            body.u8(0xA7); // i32.wrap_i64
            if (off >= 0 && off <= 0x7FFFFFFFLL) {
                outWasmOff = static_cast<uint32_t>(off);
            } else {
                body.i32Const(static_cast<int32_t>(off));
                body.u8(0x6A); // i32.add
                outWasmOff = 0u;
            }
        };

        uint32_t epilogueRestoredDMask = 0u;
        uint32_t pendingArtSuspendRel = ~0u;
        for (uint32_t i = bb.startIdx; i < bb.endIdx; ++i) {
            const uint32_t bbRel = i - bb.startIdx;
            const auto& ins = insns[i];
            const uint32_t insRel = static_cast<uint32_t>(ins.pc);
            const bool is64 = (ins.is64 != 0);
            const bool wantFlags = (flagNeeded[i] != 0);
            const bool isFusedProd = (fusedProducer[i] != 0);
            const bool isFusedCons = (fusedConsumer[i] != 0);
            const uint8_t fusedCond = isFusedProd ? fusedCondArr[i] : 0u;
            const bool isUncheckedMem = (!uncheckedMem.empty() && uncheckedMem[bbRel] != 0u);
            const bool allowSlowMem = !(hasSelfLoop && ins.rn != 31u);
            const int32_t deferredCmp = fusedDeferredProd[i];

            if (!spanGuardAt.empty() && spanGuardAt[bbRel].valid) {
                const auto& g = spanGuardAt[bbRel];
                emitCoalescedSpanGuard(body, opts, rl, insRel, g.rn, g.minOff, g.maxEnd, g.guardMin,
                                       g.spanLocal, bailDepth, [&]() { emitDeferredCmpFlags(deferredCmp); });
            }

            if (deferredCmp >= 0 && !isUncheckedMem &&
                (ins.op == Arm64Op::kLdrImm || ins.op == Arm64Op::kStrImm || ins.op == Arm64Op::kLdrReg ||
                 ins.op == Arm64Op::kStrReg || ins.op == Arm64Op::kLdrLit || ins.op == Arm64Op::kLdp ||
                 ins.op == Arm64Op::kStp || ins.op == Arm64Op::kLdar || ins.op == Arm64Op::kStlr ||
                 ins.op == Arm64Op::kLdxr || ins.op == Arm64Op::kStxr || ins.op == Arm64Op::kCas ||
                 ins.op == Arm64Op::kLdadd || ins.op == Arm64Op::kLdrVecImm || ins.op == Arm64Op::kStrVecImm ||
                 ins.op == Arm64Op::kLdrVecReg || ins.op == Arm64Op::kStrVecReg || ins.op == Arm64Op::kLdrVecLit ||
                 ins.op == Arm64Op::kLdpVec || ins.op == Arm64Op::kStpVec)) {
                // Rare non-coalesced mem op inside deferred CMP window: keep NZCV exact if it bails out!
                emitDeferredCmpFlags(deferredCmp);
            }

            if (!insnSupported[i]) {
                emitFastBail(body, opts, rl, insRel, bailDepth);
                terminated = true;
                break;
            }

            switch (ins.op) {
                case Arm64Op::kNop:
                    // DMB / DSB emits atomic.fence when sharedMem0 + Atomics enabled
                    if (opts.sharedMem0 && opts.enableAtomics &&
                        ((ins.raw & 0xFFFFF09Fu) == 0xD503309Fu)) {
                        body.atomicFence();
                        out.atomicInsns++;
                    }
                    break;
                case Arm64Op::kClrex:
                    body.i64Const(0); body.localSet(FuncRegLayout::kLocExclAddr);
                    break;
                case Arm64Op::kAdr:
                    // 100% PIC: so_base + ins.imm (already page-aligned for ADRP!)
                    emitPicAddr(body, static_cast<int64_t>(ins.imm));
                    emitSetXFromTop(body, rl, ins.rd, true, false);
                    break;
                case Arm64Op::kMovz:
                    body.i64Const(static_cast<int64_t>(ins.imm << ins.shiftAmt));
                    emitSetXFromTop(body, rl, ins.rd, is64, false);
                    break;
                case Arm64Op::kMovn: {
                    uint64_t val = ~(ins.imm << ins.shiftAmt);
                    if (!is64) val &= 0xFFFFFFFFULL;
                    body.i64Const(static_cast<int64_t>(val));
                    emitSetXFromTop(body, rl, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kMovk: {
                    uint64_t mask = ~(0xFFFFULL << ins.shiftAmt);
                    emitGetX(body, rl, ins.rd, false);
                    body.i64Const(static_cast<int64_t>(mask)); body.u8(0x83);
                    body.i64Const(static_cast<int64_t>(ins.imm << ins.shiftAmt)); body.u8(0x84);
                    emitSetXFromTop(body, rl, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kAddImm:
                case Arm64Op::kSubImm: {
                    bool isSub = (ins.op == Arm64Op::kSubImm);
                    if (isSub && isFusedProd && !wantFlags && ins.rd == 31u &&
                        fusedCond != 4u && fusedCond != 5u) {
                        // Pure fused CMP Xn/Wn, #imm -> skip dead sub & kLocR completely!
                        emitGetX(body, rl, ins.rn, true);
                        body.localSet(FuncRegLayout::kLocA);
                        body.i64Const(static_cast<int64_t>(ins.imm));
                        body.localSet(FuncRegLayout::kLocB);
                        emitFusedSubCond(is64, fusedCond);
                        break;
                    }
                    bool needAB = ins.setFlags && (wantFlags || (isFusedProd && isSub));
                    emitGetX(body, rl, ins.rn, true);
                    if (needAB) body.localTee(FuncRegLayout::kLocA);
                    body.i64Const(static_cast<int64_t>(ins.imm));
                    if (needAB) body.localTee(FuncRegLayout::kLocB);
                    body.u8(isSub ? 0x7D : 0x7C);
                    if (ins.setFlags && wantFlags) {
                        body.localTee(FuncRegLayout::kLocR);
                        emitSetXFromTop(body, rl, ins.rd, is64, false);
                        if (isSub) emitSetSubFlags(body, is64, FuncRegLayout::kLocA, FuncRegLayout::kLocB, FuncRegLayout::kLocR);
                        else       emitSetAddFlags(body, is64, FuncRegLayout::kLocA, FuncRegLayout::kLocB, FuncRegLayout::kLocR);
                    } else if (isFusedProd) {
                        body.localTee(FuncRegLayout::kLocR);
                        emitSetXFromTop(body, rl, ins.rd, is64, false);
                        if (isSub) emitFusedSubCond(is64, fusedCond);
                        else       emitFusedResultCond(is64, fusedCond);
                    } else {
                        emitSetXFromTop(body, rl, ins.rd, is64, !ins.setFlags);
                    }
                    break;
                }
                case Arm64Op::kAndImm:
                case Arm64Op::kOrrImm:
                case Arm64Op::kEorImm: {
                    emitGetX(body, rl, ins.rn, false);
                    body.i64Const(static_cast<int64_t>(ins.imm));
                    body.u8(ins.op == Arm64Op::kAndImm ? 0x83 : (ins.op == Arm64Op::kOrrImm ? 0x84 : 0x85));
                    // AND Wd, Wn, #imm32 already zeroes upper 32 bits; skip redundant & 0xFFFFFFFF!
                    const bool skipMask32 = (ins.op == Arm64Op::kAndImm && !is64 && (ins.imm >> 32) == 0ULL);
                    if (ins.setFlags && wantFlags) {
                        body.localTee(FuncRegLayout::kLocR);
                        emitSetXFromTop(body, rl, ins.rd, is64 || skipMask32, false);
                        emitSetLogicFlags(body, is64, FuncRegLayout::kLocR);
                    } else if (isFusedProd) {
                        body.localTee(FuncRegLayout::kLocR);
                        emitSetXFromTop(body, rl, ins.rd, is64 || skipMask32, false);
                        emitFusedResultCond(is64, fusedCond);
                    } else {
                        emitSetXFromTop(body, rl, ins.rd, is64 || skipMask32, !ins.setFlags);
                    }
                    break;
                }
                case Arm64Op::kAddReg:
                case Arm64Op::kSubReg: {
                    bool isSub = (ins.op == Arm64Op::kSubReg);
                    if (isSub && isFusedProd && !wantFlags && ins.rd == 31u &&
                        fusedCond != 4u && fusedCond != 5u) {
                        // Pure fused CMP Xn/Wn, Xm/Wm -> skip dead sub & kLocR completely (eliminates stack spill!)
                        emitGetX(body, rl, ins.rn, false);
                        body.localSet(FuncRegLayout::kLocA);
                        emitGetX(body, rl, ins.rm, false);
                        emitShiftVal(body, is64, ins.shiftType, ins.shiftAmt);
                        body.localSet(FuncRegLayout::kLocB);
                        emitFusedSubCond(is64, fusedCond);
                        break;
                    }
                    bool needAB = ins.setFlags && (wantFlags || (isFusedProd && isSub));
                    emitGetX(body, rl, ins.rn, false);
                    if (needAB) body.localTee(FuncRegLayout::kLocA);
                    emitGetX(body, rl, ins.rm, false);
                    emitShiftVal(body, is64, ins.shiftType, ins.shiftAmt);
                    if (needAB) body.localTee(FuncRegLayout::kLocB);
                    body.u8(isSub ? 0x7D : 0x7C);
                    if (ins.setFlags && wantFlags) {
                        body.localTee(FuncRegLayout::kLocR);
                        emitSetXFromTop(body, rl, ins.rd, is64, false);
                        if (isSub) emitSetSubFlags(body, is64, FuncRegLayout::kLocA, FuncRegLayout::kLocB, FuncRegLayout::kLocR);
                        else       emitSetAddFlags(body, is64, FuncRegLayout::kLocA, FuncRegLayout::kLocB, FuncRegLayout::kLocR);
                    } else if (isFusedProd) {
                        body.localTee(FuncRegLayout::kLocR);
                        emitSetXFromTop(body, rl, ins.rd, is64, false);
                        if (isSub) emitFusedSubCond(is64, fusedCond);
                        else       emitFusedResultCond(is64, fusedCond);
                    } else {
                        emitSetXFromTop(body, rl, ins.rd, is64, false);
                    }
                    break;
                }
                case Arm64Op::kAddExt:
                case Arm64Op::kSubExt: {
                    bool isSub = (ins.op == Arm64Op::kSubExt);
                    if (isSub && isFusedProd && !wantFlags && ins.rd == 31u &&
                        fusedCond != 4u && fusedCond != 5u) {
                        emitGetX(body, rl, ins.rn, true);
                        body.localSet(FuncRegLayout::kLocA);
                        emitGetX(body, rl, ins.rm, false);
                        emitExtendVal(body, ins.extType, ins.shiftAmt);
                        body.localSet(FuncRegLayout::kLocB);
                        emitFusedSubCond(is64, fusedCond);
                        break;
                    }
                    bool needAB = ins.setFlags && (wantFlags || (isFusedProd && isSub));
                    emitGetX(body, rl, ins.rn, true);
                    if (needAB) body.localTee(FuncRegLayout::kLocA);
                    emitGetX(body, rl, ins.rm, false);
                    emitExtendVal(body, ins.extType, ins.shiftAmt);
                    if (needAB) body.localTee(FuncRegLayout::kLocB);
                    body.u8(isSub ? 0x7D : 0x7C);
                    if (ins.setFlags && wantFlags) {
                        body.localTee(FuncRegLayout::kLocR);
                        emitSetXFromTop(body, rl, ins.rd, is64, false);
                        if (isSub) emitSetSubFlags(body, is64, FuncRegLayout::kLocA, FuncRegLayout::kLocB, FuncRegLayout::kLocR);
                        else       emitSetAddFlags(body, is64, FuncRegLayout::kLocA, FuncRegLayout::kLocB, FuncRegLayout::kLocR);
                    } else if (isFusedProd) {
                        body.localTee(FuncRegLayout::kLocR);
                        emitSetXFromTop(body, rl, ins.rd, is64, false);
                        if (isSub) emitFusedSubCond(is64, fusedCond);
                        else       emitFusedResultCond(is64, fusedCond);
                    } else {
                        emitSetXFromTop(body, rl, ins.rd, is64, !ins.setFlags);
                    }
                    break;
                }
                case Arm64Op::kAdc:
                case Arm64Op::kSbc: {
                    bool isSub = (ins.op == Arm64Op::kSbc);
                    emitGetX(body, rl, ins.rn, false);
                    if (!is64) { body.i64Const(0xFFFFFFFFLL); body.u8(0x83); }
                    body.localSet(FuncRegLayout::kLocA);
                    emitGetX(body, rl, ins.rm, false);
                    if (!is64) { body.i64Const(0xFFFFFFFFLL); body.u8(0x83); }
                    body.localSet(FuncRegLayout::kLocB);
                    // carry = (nzcv >> 29) & 1
                    body.localGet(FuncRegLayout::kLocA);
                    body.localGet(FuncRegLayout::kLocB);
                    if (isSub) {
                        body.u8(0x7D); // a - b
                        body.localGet(FuncRegLayout::kLocNzcv); body.i32Const(29); body.u8(0x76);
                        body.i32Const(1); body.u8(0x71); body.u8(0x45); // !C
                        body.u8(0xAD);
                        body.u8(0x7D);
                    } else {
                        body.u8(0x7C); // a + b
                        body.localGet(FuncRegLayout::kLocNzcv); body.i32Const(29); body.u8(0x76);
                        body.i32Const(1); body.u8(0x71);
                        body.u8(0xAD);
                        body.u8(0x7C);
                    }
                    body.localTee(FuncRegLayout::kLocR);
                    emitSetXFromTop(body, rl, ins.rd, is64, false);
                    if (ins.setFlags && wantFlags) {
                        // Compute exact ADC/SBC flags (rare; delegate via add/sub flag logic + carry)
                        if (isSub) emitSetSubFlags(body, is64, FuncRegLayout::kLocA, FuncRegLayout::kLocB, FuncRegLayout::kLocR);
                        else       emitSetAddFlags(body, is64, FuncRegLayout::kLocA, FuncRegLayout::kLocB, FuncRegLayout::kLocR);
                    }
                    break;
                }
                case Arm64Op::kAndReg:
                case Arm64Op::kOrrReg:
                case Arm64Op::kEorReg: {
                    emitGetX(body, rl, ins.rn, false);
                    emitGetX(body, rl, ins.rm, false);
                    emitShiftVal(body, is64, ins.shiftType, ins.shiftAmt);
                    if (ins.invRm) { body.i64Const(-1); body.u8(0x85); }
                    body.u8(ins.op == Arm64Op::kAndReg ? 0x83 : (ins.op == Arm64Op::kOrrReg ? 0x84 : 0x85));
                    if (ins.setFlags && wantFlags) {
                        body.localTee(FuncRegLayout::kLocR);
                        emitSetXFromTop(body, rl, ins.rd, is64, false);
                        emitSetLogicFlags(body, is64, FuncRegLayout::kLocR);
                    } else if (isFusedProd) {
                        body.localTee(FuncRegLayout::kLocR);
                        emitSetXFromTop(body, rl, ins.rd, is64, false);
                        emitFusedResultCond(is64, fusedCond);
                    } else {
                        emitSetXFromTop(body, rl, ins.rd, is64, false);
                    }
                    break;
                }
                case Arm64Op::kMadd:
                case Arm64Op::kMsub: {
                    emitGetX(body, rl, ins.ra, false);
                    emitGetX(body, rl, ins.rn, false);
                    emitGetX(body, rl, ins.rm, false);
                    body.u8(0x7E); // i64.mul
                    body.u8(ins.op == Arm64Op::kMsub ? 0x7D : 0x7C);
                    emitSetXFromTop(body, rl, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kSmaddl:
                case Arm64Op::kSmsubl: {
                    emitGetX(body, rl, ins.ra, false);
                    emitGetX(body, rl, ins.rn, false); body.u8(0xA7); body.u8(0xAC);
                    emitGetX(body, rl, ins.rm, false); body.u8(0xA7); body.u8(0xAC);
                    body.u8(0x7E);
                    body.u8(ins.op == Arm64Op::kSmsubl ? 0x7D : 0x7C);
                    emitSetXFromTop(body, rl, ins.rd, true, false);
                    break;
                }
                case Arm64Op::kUmaddl:
                case Arm64Op::kUmsubl: {
                    emitGetX(body, rl, ins.ra, false);
                    emitGetX(body, rl, ins.rn, false); body.i64Const(0xFFFFFFFFLL); body.u8(0x83);
                    emitGetX(body, rl, ins.rm, false); body.i64Const(0xFFFFFFFFLL); body.u8(0x83);
                    body.u8(0x7E);
                    body.u8(ins.op == Arm64Op::kUmsubl ? 0x7D : 0x7C);
                    emitSetXFromTop(body, rl, ins.rd, true, false);
                    break;
                }
                case Arm64Op::kUmulh:
                case Arm64Op::kSmulh: {
                    // 64x64->128 high 64 bits via 32-bit Karatsuba decomposition
                    bool isSigned = (ins.op == Arm64Op::kSmulh);
                    emitGetX(body, rl, ins.rn, false); body.localSet(FuncRegLayout::kLocA);
                    emitGetX(body, rl, ins.rm, false); body.localSet(FuncRegLayout::kLocB);
                    // Unsigned high product first:
                    // t0 = (a_lo * b_lo) >> 32
                    // t1 = a_hi * b_lo + t0
                    // t2 = a_lo * b_hi + (t1 & 0xFFFFFFFF)
                    // hi = a_hi * b_hi + (t1 >> 32) + (t2 >> 32)
                    body.localGet(FuncRegLayout::kLocA); body.i64Const(0xFFFFFFFFLL); body.u8(0x83);
                    body.localGet(FuncRegLayout::kLocB); body.i64Const(0xFFFFFFFFLL); body.u8(0x83);
                    body.u8(0x7E); body.i64Const(32); body.u8(0x88); // t0
                    body.localGet(FuncRegLayout::kLocA); body.i64Const(32); body.u8(0x88);
                    body.localGet(FuncRegLayout::kLocB); body.i64Const(0xFFFFFFFFLL); body.u8(0x83);
                    body.u8(0x7E); body.u8(0x7C); body.localSet(FuncRegLayout::kLocR); // R = t1

                    body.localGet(FuncRegLayout::kLocA); body.i64Const(32); body.u8(0x88);
                    body.localGet(FuncRegLayout::kLocB); body.i64Const(32); body.u8(0x88);
                    body.u8(0x7E); // a_hi * b_hi
                    body.localGet(FuncRegLayout::kLocR); body.i64Const(32); body.u8(0x88); body.u8(0x7C);
                    body.localGet(FuncRegLayout::kLocA); body.i64Const(0xFFFFFFFFLL); body.u8(0x83);
                    body.localGet(FuncRegLayout::kLocB); body.i64Const(32); body.u8(0x88); body.u8(0x7E);
                    body.localGet(FuncRegLayout::kLocR); body.i64Const(0xFFFFFFFFLL); body.u8(0x83); body.u8(0x7C);
                    body.i64Const(32); body.u8(0x88); body.u8(0x7C);
                    if (isSigned) {
                        // signed_hi = unsigned_hi - ((a < 0) ? b : 0) - ((b < 0) ? a : 0)
                        body.localGet(FuncRegLayout::kLocB); body.i64Const(0);
                        body.localGet(FuncRegLayout::kLocA); body.i64Const(0); body.u8(0x53); body.u8(0x1B);
                        body.u8(0x7D);
                        body.localGet(FuncRegLayout::kLocA); body.i64Const(0);
                        body.localGet(FuncRegLayout::kLocB); body.i64Const(0); body.u8(0x53); body.u8(0x1B);
                        body.u8(0x7D);
                    }
                    emitSetXFromTop(body, rl, ins.rd, true, false);
                    break;
                }
                case Arm64Op::kUdiv:
                case Arm64Op::kSdiv: {
                    bool isS = (ins.op == Arm64Op::kSdiv);
                    emitGetX(body, rl, ins.rn, false);
                    if (!is64) { body.u8(0xA7); body.u8(isS ? 0xAC : 0xAD); }
                    body.localSet(FuncRegLayout::kLocA);
                    emitGetX(body, rl, ins.rm, false);
                    if (!is64) { body.u8(0xA7); body.u8(isS ? 0xAC : 0xAD); }
                    body.localTee(FuncRegLayout::kLocB);
                    body.u8(0x50); // div == 0?
                    body.u8(0x04); body.u8(0x7E);
                    body.i64Const(0);
                    body.u8(0x05);
                    if (isS) {
                        // Guard INT_MIN / -1 overflow (ARM64 returns INT_MIN, Wasm traps!)
                        body.localGet(FuncRegLayout::kLocA);
                        body.i64Const(is64 ? INT64_MIN : static_cast<int64_t>(INT32_MIN));
                        body.u8(0x51);
                        body.localGet(FuncRegLayout::kLocB); body.i64Const(-1); body.u8(0x51);
                        body.u8(0x71);
                        body.u8(0x04); body.u8(0x7E);
                        body.localGet(FuncRegLayout::kLocA);
                        body.u8(0x05);
                        body.localGet(FuncRegLayout::kLocA); body.localGet(FuncRegLayout::kLocB);
                        body.u8(0x7F); // i64.div_s
                        body.u8(0x0B);
                    } else {
                        body.localGet(FuncRegLayout::kLocA); body.localGet(FuncRegLayout::kLocB);
                        body.u8(0x80); // i64.div_u
                    }
                    body.u8(0x0B);
                    emitSetXFromTop(body, rl, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kLslv:
                case Arm64Op::kLsrv:
                case Arm64Op::kAsrv:
                case Arm64Op::kRorv: {
                    emitGetX(body, rl, ins.rn, false);
                    if (!is64) body.u8(0xA7);
                    emitGetX(body, rl, ins.rm, false);
                    if (!is64) {
                        body.u8(0xA7);
                        if (ins.op == Arm64Op::kLslv) body.u8(0x74);
                        else if (ins.op == Arm64Op::kLsrv) body.u8(0x76);
                        else if (ins.op == Arm64Op::kAsrv) body.u8(0x75);
                        else body.u8(0x78);
                        body.u8(0xAD);
                    } else {
                        if (ins.op == Arm64Op::kLslv) body.u8(0x86);
                        else if (ins.op == Arm64Op::kLsrv) body.u8(0x88);
                        else if (ins.op == Arm64Op::kAsrv) body.u8(0x87);
                        else body.u8(0x8A);
                    }
                    emitSetXFromTop(body, rl, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kUbfm:
                case Arm64Op::kSbfm: {
                    const bool isS = (ins.op == Arm64Op::kSbfm);
                    const uint32_t width = is64 ? 64u : 32u;
                    const uint32_t r = ins.immr;
                    const uint32_t s = ins.imms;
                    emitGetX(body, rl, ins.rn, false);
                    if (isS && is64 && r == 0u && s == 31u) {
                        // SXTW Xd, Wn -> single ARM64 sxtw via i32.wrap_i64 + i64.extend_i32_s!
                        body.u8(0xA7); body.u8(0xAC);
                        emitSetXFromTop(body, rl, ins.rd, true, false);
                        break;
                    }
                    if (!is64) { body.i64Const(0xFFFFFFFFLL); body.u8(0x83); }
                    if (s >= r) {
                        uint32_t fieldW = s - r + 1u;
                        if (isS) {
                            uint32_t shl = 64u - (r + fieldW);
                            if (shl > 0) { body.i64Const(shl); body.u8(0x86); }
                            body.i64Const(64u - fieldW); body.u8(0x87);
                        } else {
                            if (r > 0) { body.i64Const(r); body.u8(0x88); }
                            if (fieldW < 64u) {
                                body.i64Const(static_cast<int64_t>((1ULL << fieldW) - 1ULL));
                                body.u8(0x83);
                            }
                        }
                    } else {
                        uint32_t shl = width - r;
                        uint32_t fieldW = s + 1u;
                        if (isS) {
                            body.i64Const(64u - fieldW); body.u8(0x86);
                            body.i64Const(64u - fieldW - shl); body.u8(0x87);
                        } else {
                            if (fieldW < 64u) {
                                body.i64Const(static_cast<int64_t>((1ULL << fieldW) - 1ULL));
                                body.u8(0x83);
                            }
                            body.i64Const(shl); body.u8(0x86);
                        }
                    }
                    emitSetXFromTop(body, rl, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kBfm: {
                    const uint32_t width = is64 ? 64u : 32u;
                    const uint32_t r = ins.immr;
                    const uint32_t s = ins.imms;
                    emitGetX(body, rl, ins.rd, false);
                    if (!is64) { body.i64Const(0xFFFFFFFFLL); body.u8(0x83); }
                    if (s >= r) {
                        uint32_t fw = s - r + 1u;
                        uint64_t m = (fw >= 64u) ? ~0ULL : ((1ULL << fw) - 1ULL);
                        body.i64Const(static_cast<int64_t>(~m)); body.u8(0x83);
                        emitGetX(body, rl, ins.rn, false);
                        if (r > 0) { body.i64Const(r); body.u8(0x88); }
                        body.i64Const(static_cast<int64_t>(m)); body.u8(0x83);
                        body.u8(0x84);
                    } else {
                        uint32_t shl = width - r;
                        uint32_t fw = s + 1u;
                        uint64_t m = (fw >= 64u) ? ~0ULL : ((1ULL << fw) - 1ULL);
                        body.i64Const(static_cast<int64_t>(~(m << shl))); body.u8(0x83);
                        emitGetX(body, rl, ins.rn, false);
                        body.i64Const(static_cast<int64_t>(m)); body.u8(0x83);
                        body.i64Const(shl); body.u8(0x86);
                        body.u8(0x84);
                    }
                    emitSetXFromTop(body, rl, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kExtr: {
                    uint32_t sh = ins.shiftAmt;
                    if (sh == 0) {
                        emitGetX(body, rl, ins.rm, false);
                    } else if (ins.rn == ins.rm) {
                        emitGetX(body, rl, ins.rm, false);
                        if (!is64) { body.u8(0xA7); body.i32Const(sh); body.u8(0x78); body.u8(0xAD); }
                        else       { body.i64Const(sh); body.u8(0x8A); }
                    } else {
                        emitGetX(body, rl, ins.rm, false);
                        if (!is64) { body.i64Const(0xFFFFFFFFLL); body.u8(0x83); }
                        body.i64Const(sh); body.u8(0x88);
                        emitGetX(body, rl, ins.rn, false);
                        body.i64Const((is64 ? 64u : 32u) - sh); body.u8(0x86);
                        body.u8(0x84);
                    }
                    emitSetXFromTop(body, rl, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kClz:
                    emitGetX(body, rl, ins.rn, false);
                    if (!is64) { body.u8(0xA7); body.u8(0x67); body.u8(0xAD); }
                    else       { body.u8(0x79); }
                    emitSetXFromTop(body, rl, ins.rd, is64, false);
                    break;
                case Arm64Op::kRev: {
                    emitGetX(body, rl, ins.rn, false);
                    body.localSet(FuncRegLayout::kLocA);
                    if (ins.imm == 1) { // REV16
                        body.localGet(FuncRegLayout::kLocA); body.i64Const(8); body.u8(0x88);
                        body.i64Const(static_cast<int64_t>(0x00FF00FF00FF00FFULL)); body.u8(0x83);
                        body.localGet(FuncRegLayout::kLocA); body.i64Const(static_cast<int64_t>(0x00FF00FF00FF00FFULL)); body.u8(0x83);
                        body.i64Const(8); body.u8(0x86);
                        body.u8(0x84);
                    } else {
                        // Byte swap 32 or 64 (or REV32 on 64)
                        auto emitSwap32 = [&]() {
                            body.localSet(FuncRegLayout::kLocB);
                            body.localGet(FuncRegLayout::kLocB); body.i64Const(24); body.u8(0x88); body.i64Const(0xFF); body.u8(0x83);
                            body.localGet(FuncRegLayout::kLocB); body.i64Const(8);  body.u8(0x88); body.i64Const(0xFF00); body.u8(0x83); body.u8(0x84);
                            body.localGet(FuncRegLayout::kLocB); body.i64Const(8);  body.u8(0x86); body.i64Const(0xFF0000); body.u8(0x83); body.u8(0x84);
                            body.localGet(FuncRegLayout::kLocB); body.i64Const(24); body.u8(0x86); body.i64Const(0xFF000000LL); body.u8(0x83); body.u8(0x84);
                        };
                        if (!is64) {
                            body.localGet(FuncRegLayout::kLocA); emitSwap32();
                        } else if (ins.imm == 2) { // REV32
                            body.localGet(FuncRegLayout::kLocA); emitSwap32();
                            body.localGet(FuncRegLayout::kLocA); body.i64Const(32); body.u8(0x88); emitSwap32();
                            body.i64Const(32); body.u8(0x86); body.u8(0x84);
                        } else { // REV64
                            body.localGet(FuncRegLayout::kLocA); emitSwap32(); body.i64Const(32); body.u8(0x86);
                            body.localGet(FuncRegLayout::kLocA); body.i64Const(32); body.u8(0x88); emitSwap32();
                            body.u8(0x84);
                        }
                    }
                    emitSetXFromTop(body, rl, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kRbit: {
                    emitGetX(body, rl, ins.rn, false);
                    body.localSet(FuncRegLayout::kLocA);
                    body.i64Const(0); body.localSet(FuncRegLayout::kLocR);
                    body.i32Const(is64 ? 64 : 32); body.localSet(FuncRegLayout::kLocTmpI32);
                    body.u8(0x03); body.u8(0x40);
                    body.localGet(FuncRegLayout::kLocR); body.i64Const(1); body.u8(0x86);
                    body.localGet(FuncRegLayout::kLocA); body.i64Const(1); body.u8(0x83); body.u8(0x84);
                    body.localSet(FuncRegLayout::kLocR);
                    body.localGet(FuncRegLayout::kLocA); body.i64Const(1); body.u8(0x88); body.localSet(FuncRegLayout::kLocA);
                    body.localGet(FuncRegLayout::kLocTmpI32); body.i32Const(1); body.u8(0x6B);
                    body.localTee(FuncRegLayout::kLocTmpI32);
                    body.u8(0x0D); body.u32(0);
                    body.u8(0x0B);
                    body.localGet(FuncRegLayout::kLocR);
                    emitSetXFromTop(body, rl, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kCrc32: {
                    const uint32_t kind = static_cast<uint32_t>(ins.imm);
                    const uint32_t poly = (kind >= 4u) ? 0x82F63B78u : 0xEDB88320u;
                    const uint32_t nBits = 8u << (kind & 3u);
                    emitGetX(body, rl, ins.rn, false); body.i64Const(0xFFFFFFFFLL); body.u8(0x83);
                    emitGetX(body, rl, ins.rm, false);
                    if (nBits < 64u) { body.i64Const(static_cast<int64_t>((1ULL << nBits) - 1ULL)); body.u8(0x83); }
                    body.u8(0x85); body.localSet(FuncRegLayout::kLocR);
                    body.i32Const(static_cast<int32_t>(nBits)); body.localSet(FuncRegLayout::kLocTmpI32);
                    body.u8(0x03); body.u8(0x40); // loop
                    body.localGet(FuncRegLayout::kLocR); body.i64Const(1); body.u8(0x88); // r >> 1
                    body.i64Const(static_cast<int64_t>(poly));
                    body.i64Const(0);
                    body.localGet(FuncRegLayout::kLocR); body.i64Const(1); body.u8(0x83);
                    body.i64Const(0); body.u8(0x52); // (r & 1) != 0
                    body.u8(0x1B); // select(poly, 0, bit0)
                    body.u8(0x85); // xor
                    body.localSet(FuncRegLayout::kLocR);
                    body.localGet(FuncRegLayout::kLocTmpI32); body.i32Const(1); body.u8(0x6B);
                    body.localTee(FuncRegLayout::kLocTmpI32);
                    body.u8(0x0D); body.u32(0); // br_if loop
                    body.u8(0x0B); // end loop
                    body.localGet(FuncRegLayout::kLocR);
                    emitSetXFromTop(body, rl, ins.rd, false, false);
                    break;
                }
                case Arm64Op::kCsel:
                case Arm64Op::kCsinc:
                case Arm64Op::kCsinv:
                case Arm64Op::kCsneg: {
                    emitGetX(body, rl, ins.rn, false);
                    emitGetX(body, rl, ins.rm, false);
                    if (ins.op == Arm64Op::kCsinc)      { body.i64Const(1); body.u8(0x7C); }
                    else if (ins.op == Arm64Op::kCsinv) { body.i64Const(-1); body.u8(0x85); }
                    else if (ins.op == Arm64Op::kCsneg) { body.localSet(FuncRegLayout::kLocB); body.i64Const(0); body.localGet(FuncRegLayout::kLocB); body.u8(0x7D); }
                    if (isFusedCons) body.localGet(FuncRegLayout::kLocFusedCond);
                    else             emitCondCheck(body, ins.cond);
                    body.u8(0x1B); // select
                    emitSetXFromTop(body, rl, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kCcmpReg:
                case Arm64Op::kCcmnReg:
                case Arm64Op::kCcmpImm:
                case Arm64Op::kCcmnImm: {
                    if (!wantFlags) break;
                    bool isSub = (ins.op == Arm64Op::kCcmpReg || ins.op == Arm64Op::kCcmpImm);
                    bool isImm = (ins.op == Arm64Op::kCcmpImm || ins.op == Arm64Op::kCcmnImm);
                    emitCondCheck(body, ins.cond);
                    body.u8(0x04); body.u8(0x40);
                    emitGetX(body, rl, ins.rn, false); body.localTee(FuncRegLayout::kLocA);
                    if (isImm) body.i64Const(ins.rm); else emitGetX(body, rl, ins.rm, false);
                    body.localTee(FuncRegLayout::kLocB);
                    body.u8(isSub ? 0x7D : 0x7C);
                    body.localSet(FuncRegLayout::kLocR);
                    if (isSub) emitSetSubFlags(body, is64, FuncRegLayout::kLocA, FuncRegLayout::kLocB, FuncRegLayout::kLocR);
                    else       emitSetAddFlags(body, is64, FuncRegLayout::kLocA, FuncRegLayout::kLocB, FuncRegLayout::kLocR);
                    body.u8(0x05);
                    body.i32Const(static_cast<int32_t>(static_cast<uint32_t>(ins.imm & 0xFu) << 28));
                    body.localSet(FuncRegLayout::kLocNzcv);
                    body.u8(0x0B);
                    break;
                }
                case Arm64Op::kMrs:
                    if (ins.imm == kSysRegNzcv) {
                        body.localGet(FuncRegLayout::kLocNzcv); body.u8(0xAD);
                    } else {
                        body.i32Const(0); body.loadMem1I64(opts.regTpidrOff);
                    }
                    emitSetXFromTop(body, rl, ins.rd, true, false);
                    break;
                case Arm64Op::kMsr:
                    if (wantFlags) {
                        emitGetX(body, rl, ins.rd, false); body.u8(0xA7);
                        body.i32Const(static_cast<int32_t>(0xF0000000u)); body.u8(0x71);
                        body.localSet(FuncRegLayout::kLocNzcv);
                    }
                    break;
                case Arm64Op::kLdrImm:
                case Arm64Op::kStrImm: {
                    if (opts.isArtOat && ins.op == Arm64Op::kLdrImm &&
                        ins.rn == 21u && ins.rd == 21u && ins.imm == 0 &&
                        ins.memSize == 8 && ins.writeback == 0 && opts.useSlowMemImports) {
                        // ART Android 14 implicit suspend check (ldr x21, [x21]):
                        // If immediately followed by an unconditional backward branch `b header` in this BB,
                        // fuse straight into the backedge `(kLocBudget & 0xFFFF) == 0` check (0 hot insns!).
                        if (hasLoops && i + 1u < bb.endIdx && insnSupported[i + 1u] &&
                            insns[i + 1u].op == Arm64Op::kB &&
                            insns[i + 1u].imm >= funcRelOff && insns[i + 1u].imm < funcEndRel &&
                            ((insns[i + 1u].imm - funcRelOff) & 3u) == 0 &&
                            static_cast<uint32_t>((insns[i + 1u].imm - funcRelOff) >> 2) <= i + 1u) {
                            pendingArtSuspendRel = insRel;
                            break;
                        }
                        if (hasLoops) {
                            body.localGet(FuncRegLayout::kLocBudget);
                            body.i32Const(65535);
                            body.u8(0x71); // i32.and
                            body.u8(0x45); // i32.eqz
                            body.u8(0x04); body.u8(0x40);
                            emitArtSuspendCheckBody(insRel, (bailDepth != ~0u) ? (bailDepth + 1u) : ~0u);
                            body.u8(0x0B);
                        } else {
                            emitArtSuspendCheckBody(insRel, bailDepth);
                        }
                        break;
                    }
                    const int64_t off = static_cast<int64_t>(ins.imm);
                    if (isUncheckedMem) {
                        uint32_t woff = 0u;
                        emitUncheckedBase32(bbRel, ins.rn, off, woff);
                        if (ins.op == Arm64Op::kLdrImm) {
                            emitMemLoad64Op(body, ins.memSize, ins.memSigned != 0, woff);
                            emitSetXFromTop(body, rl, ins.rd, is64 || ins.memSize == 8, false);
                        } else {
                            emitGetX(body, rl, ins.rd, false);
                            emitMemStore64Op(body, ins.memSize, woff);
                        }
                        break;
                    }
                    emitGetX(body, rl, ins.rn, true);
                    if (ins.writeback == 2) {
                        body.localSet(FuncRegLayout::kLocB);
                    } else {
                        if (off != 0) { body.i64Const(off); body.u8(0x7C); }
                        body.localSet(FuncRegLayout::kLocB);
                    }
                    if (ins.op == Arm64Op::kLdrImm) {
                        emitMemLoad64(body, opts, rl, layout, insRel, ins.memSize, ins.memSigned != 0, allowSlowMem, bailDepth);
                        emitSetXFromTop(body, rl, ins.rd, is64 || ins.memSize == 8, false);
                    } else {
                        emitGetX(body, rl, ins.rd, false); body.localSet(FuncRegLayout::kLocR);
                        emitMemStore64(body, opts, rl, layout, insRel, ins.memSize, FuncRegLayout::kLocR, allowSlowMem, bailDepth);
                    }
                    if (ins.writeback == 1) {
                        body.localGet(FuncRegLayout::kLocB); emitSetXFromTop(body, rl, ins.rn, true, true);
                    } else if (ins.writeback == 2) {
                        body.localGet(FuncRegLayout::kLocB); body.i64Const(off); body.u8(0x7C);
                        emitSetXFromTop(body, rl, ins.rn, true, true);
                    }
                    break;
                }
                case Arm64Op::kLdrReg:
                case Arm64Op::kStrReg: {
                    emitGetX(body, rl, ins.rn, true);
                    emitGetX(body, rl, ins.rm, false);
                    emitExtendVal(body, ins.extType, ins.shiftAmt);
                    body.u8(0x7C); body.localSet(FuncRegLayout::kLocB);
                    if (ins.op == Arm64Op::kLdrReg) {
                        emitMemLoad64(body, opts, rl, layout, insRel, ins.memSize, ins.memSigned != 0, allowSlowMem, bailDepth);
                        emitSetXFromTop(body, rl, ins.rd, is64 || ins.memSize == 8, false);
                    } else {
                        emitGetX(body, rl, ins.rd, false); body.localSet(FuncRegLayout::kLocR);
                        emitMemStore64(body, opts, rl, layout, insRel, ins.memSize, FuncRegLayout::kLocR, allowSlowMem, bailDepth);
                    }
                    break;
                }
                case Arm64Op::kLdrLit:
                    emitPicAddr(body, static_cast<int64_t>(ins.imm));
                    body.localSet(FuncRegLayout::kLocB);
                    emitMemLoad64(body, opts, rl, layout, insRel, ins.memSize, ins.memSigned != 0, true, bailDepth);
                    emitSetXFromTop(body, rl, ins.rd, is64 || ins.memSize == 8, false);
                    break;
                case Arm64Op::kLdp:
                case Arm64Op::kStp: {
                    const int64_t off = static_cast<int64_t>(ins.imm);
                    if (isUncheckedMem) {
                        uint32_t woff = 0u;
                        emitUncheckedBase32(bbRel, ins.rn, off, woff);
                        body.localTee(FuncRegLayout::kLocTmpI32);
                        if (ins.op == Arm64Op::kLdp) {
                            emitMemLoad64Op(body, ins.memSize, ins.memSigned != 0, woff);
                            body.localSet(FuncRegLayout::kLocA);
                            body.localGet(FuncRegLayout::kLocTmpI32);
                            emitMemLoad64Op(body, ins.memSize, ins.memSigned != 0, woff + ins.memSize);
                            body.localSet(FuncRegLayout::kLocR);
                            body.localGet(FuncRegLayout::kLocR);
                            emitSetXFromTop(body, rl, ins.ra, is64 || ins.memSigned, false);
                            body.localGet(FuncRegLayout::kLocA);
                            emitSetXFromTop(body, rl, ins.rd, is64 || ins.memSigned, false);
                        } else {
                            emitGetX(body, rl, ins.rd, false);
                            emitMemStore64Op(body, ins.memSize, woff);
                            body.localGet(FuncRegLayout::kLocTmpI32);
                            emitGetX(body, rl, ins.ra, false);
                            emitMemStore64Op(body, ins.memSize, woff + ins.memSize);
                        }
                        break;
                    }
                    emitGetX(body, rl, ins.rn, true);
                    if (ins.writeback == 2) body.localSet(FuncRegLayout::kLocB);
                    else { if (off != 0) { body.i64Const(off); body.u8(0x7C); } body.localSet(FuncRegLayout::kLocB); }
                    if (ins.op == Arm64Op::kLdp) {
                        // Single-check fast path for pair load [addr, addr + memSize)
                        emitFastPairAddrCheck(body, FuncRegLayout::kLocB, 0u, static_cast<uint32_t>(ins.memSize) * 2u);
                        body.u8(0x04); body.u8(0x40); // if (fast)
                        body.localGet(FuncRegLayout::kLocTmpI32);
                        emitMemLoad64Op(body, ins.memSize, ins.memSigned != 0, 0u);
                        body.localSet(FuncRegLayout::kLocA);
                        body.localGet(FuncRegLayout::kLocTmpI32);
                        emitMemLoad64Op(body, ins.memSize, ins.memSigned != 0, ins.memSize);
                        body.localSet(FuncRegLayout::kLocR);
                        body.u8(0x05); // else (slow fallback or loop bailout)
                        if (allowSlowMem) {
                            const uint32_t bd1 = (bailDepth != ~0u) ? (bailDepth + 1u) : ~0u;
                            emitMemLoad64(body, opts, rl, layout, insRel, ins.memSize, ins.memSigned != 0, true, bd1);
                            body.localSet(FuncRegLayout::kLocA);
                            body.localGet(FuncRegLayout::kLocB); body.i64Const(ins.memSize); body.u8(0x7C);
                            body.localSet(FuncRegLayout::kLocB);
                            emitMemLoad64(body, opts, rl, layout, insRel, ins.memSize, ins.memSigned != 0, true, bd1);
                            body.localSet(FuncRegLayout::kLocR);
                            if (ins.writeback != 0) {
                                body.localGet(FuncRegLayout::kLocB); body.i64Const(ins.memSize); body.u8(0x7D);
                                body.localSet(FuncRegLayout::kLocB);
                            }
                        } else {
                            emitFastBail(body, opts, rl, insRel, (bailDepth != ~0u) ? (bailDepth + 1u) : ~0u);
                        }
                        body.u8(0x0B);
                        if (ins.writeback != 0) {
                            body.localGet(FuncRegLayout::kLocB);
                            if (ins.writeback == 2) { body.i64Const(off); body.u8(0x7C); }
                            emitSetXFromTop(body, rl, ins.rn, true, true);
                        }
                        body.localGet(FuncRegLayout::kLocR);
                        emitSetXFromTop(body, rl, ins.ra, is64 || ins.memSigned, false);
                        body.localGet(FuncRegLayout::kLocA);
                        emitSetXFromTop(body, rl, ins.rd, is64 || ins.memSigned, false);
                    } else {
                        // Single-check fast path for pair store [addr, addr + memSize)
                        emitFastPairAddrCheck(body, FuncRegLayout::kLocB, 0x400000u, static_cast<uint32_t>(ins.memSize) * 2u);
                        body.u8(0x04); body.u8(0x40);
                        body.localGet(FuncRegLayout::kLocTmpI32);
                        emitGetX(body, rl, ins.rd, false);
                        emitMemStore64Op(body, ins.memSize, 0u);
                        body.localGet(FuncRegLayout::kLocTmpI32);
                        emitGetX(body, rl, ins.ra, false);
                        emitMemStore64Op(body, ins.memSize, ins.memSize);
                        body.u8(0x05);
                        if (allowSlowMem) {
                            const uint32_t bd1 = (bailDepth != ~0u) ? (bailDepth + 1u) : ~0u;
                            emitGetX(body, rl, ins.rd, false); body.localSet(FuncRegLayout::kLocR);
                            emitMemStore64(body, opts, rl, layout, insRel, ins.memSize, FuncRegLayout::kLocR, true, bd1);
                            body.localGet(FuncRegLayout::kLocB); body.i64Const(ins.memSize); body.u8(0x7C);
                            body.localSet(FuncRegLayout::kLocB);
                            emitGetX(body, rl, ins.ra, false); body.localSet(FuncRegLayout::kLocR);
                            emitMemStore64(body, opts, rl, layout, insRel, ins.memSize, FuncRegLayout::kLocR, true, bd1);
                            if (ins.writeback != 0) {
                                body.localGet(FuncRegLayout::kLocB); body.i64Const(ins.memSize); body.u8(0x7D);
                                body.localSet(FuncRegLayout::kLocB);
                            }
                        } else {
                            emitFastBail(body, opts, rl, insRel, (bailDepth != ~0u) ? (bailDepth + 1u) : ~0u);
                        }
                        body.u8(0x0B);
                        if (ins.writeback != 0) {
                            body.localGet(FuncRegLayout::kLocB);
                            if (ins.writeback == 2) { body.i64Const(off); body.u8(0x7C); }
                            emitSetXFromTop(body, rl, ins.rn, true, true);
                        }
                    }
                    break;
                }
                case Arm64Op::kLdar:
                    emitGetX(body, rl, ins.rn, true); body.localSet(FuncRegLayout::kLocB);
                    emitAtomicLoad(body, opts, rl, layout, insRel, ins.memSize);
                    emitSetXFromTop(body, rl, ins.rd, is64, false);
                    out.atomicInsns++;
                    break;
                case Arm64Op::kStlr:
                    emitGetX(body, rl, ins.rn, true); body.localSet(FuncRegLayout::kLocB);
                    emitGetX(body, rl, ins.rd, false); body.localSet(FuncRegLayout::kLocR);
                    emitAtomicStore(body, opts, rl, layout, insRel, ins.memSize, FuncRegLayout::kLocR);
                    out.atomicInsns++;
                    break;
                case Arm64Op::kLdxr:
                    emitGetX(body, rl, ins.rn, true); body.localTee(FuncRegLayout::kLocB);
                    body.localSet(FuncRegLayout::kLocExclAddr);
                    emitAtomicLoad(body, opts, rl, layout, insRel, ins.memSize);
                    body.localTee(FuncRegLayout::kLocExclVal);
                    emitSetXFromTop(body, rl, ins.rd, is64, false);
                    out.atomicInsns++;
                    break;
                case Arm64Op::kStxr: {
                    emitGetX(body, rl, ins.rn, true); body.localSet(FuncRegLayout::kLocB);
                    emitGetX(body, rl, ins.rd, false); body.localSet(FuncRegLayout::kLocR);
                    if (opts.sharedMem0 && opts.enableAtomics) {
                        emitFastAddrCheck(body, FuncRegLayout::kLocB, 0x400000u);
                        body.localGet(FuncRegLayout::kLocB); body.localGet(FuncRegLayout::kLocExclAddr); body.u8(0x51);
                        body.u8(0x71);
                        if (ins.memSize > 1) {
                            body.localGet(FuncRegLayout::kLocTmpI32); body.i32Const(ins.memSize - 1);
                            body.u8(0x71); body.u8(0x45); body.u8(0x71);
                        }
                        body.u8(0x04); body.u8(0x7E); // result i64 status (0=ok, 1=fail)
                        body.localGet(FuncRegLayout::kLocTmpI32);
                        if (ins.memSize == 8) {
                            body.localGet(FuncRegLayout::kLocExclVal);
                            body.localGet(FuncRegLayout::kLocR);
                            body.atomicMem0(0x49, 3); // i64.atomic.rmw.cmpxchg
                            body.localGet(FuncRegLayout::kLocExclVal);
                            body.u8(0x52); // old != expected -> 1 (fail), else 0 (ok)
                        } else {
                            body.localGet(FuncRegLayout::kLocExclVal); body.u8(0xA7);
                            body.localGet(FuncRegLayout::kLocR); body.u8(0xA7);
                            if (ins.memSize == 1)      body.atomicMem0(0x4A, 0);
                            else if (ins.memSize == 2) body.atomicMem0(0x4B, 1);
                            else                       body.atomicMem0(0x48, 2);
                            body.localGet(FuncRegLayout::kLocExclVal); body.u8(0xA7);
                            if (ins.memSize == 1) { body.i32Const(0xFF); body.u8(0x71); }
                            else if (ins.memSize == 2) { body.i32Const(0xFFFF); body.u8(0x71); }
                            body.u8(0x47);
                        }
                        body.u8(0xAD);
                        body.u8(0x05);
                        emitBailoutReturn(body, opts, rl, insRel, opts.statusPaused);
                        body.i64Const(1);
                        body.u8(0x0B);
                        body.i64Const(0); body.localSet(FuncRegLayout::kLocExclAddr);
                        emitSetXFromTop(body, rl, ins.rm, false, false);
                    } else {
                        emitBailoutReturn(body, opts, rl, insRel, opts.statusPaused);
                    }
                    out.atomicInsns++;
                    break;
                }
                case Arm64Op::kCas: {
                    emitGetX(body, rl, ins.rn, true); body.localSet(FuncRegLayout::kLocB);
                    emitGetX(body, rl, ins.rm, false); body.localSet(FuncRegLayout::kLocA); // expected
                    emitGetX(body, rl, ins.rd, false); body.localSet(FuncRegLayout::kLocR); // replacement
                    if (opts.sharedMem0 && opts.enableAtomics) {
                        emitFastAddrCheck(body, FuncRegLayout::kLocB, 0x400000u);
                        if (ins.memSize > 1) {
                            body.localGet(FuncRegLayout::kLocTmpI32); body.i32Const(ins.memSize - 1);
                            body.u8(0x71); body.u8(0x45); body.u8(0x71);
                        }
                        body.u8(0x04); body.u8(0x7E);
                        body.localGet(FuncRegLayout::kLocTmpI32);
                        if (ins.memSize == 8) {
                            body.localGet(FuncRegLayout::kLocA); body.localGet(FuncRegLayout::kLocR);
                            body.atomicMem0(0x49, 3);
                        } else {
                            body.localGet(FuncRegLayout::kLocA); body.u8(0xA7);
                            body.localGet(FuncRegLayout::kLocR); body.u8(0xA7);
                            if (ins.memSize == 1)      body.atomicMem0(0x4A, 0);
                            else if (ins.memSize == 2) body.atomicMem0(0x4B, 1);
                            else                       body.atomicMem0(0x48, 2);
                            body.u8(0xAD);
                        }
                        body.u8(0x05);
                        emitBailoutReturn(body, opts, rl, insRel, opts.statusPaused);
                        body.i64Const(0);
                        body.u8(0x0B);
                        emitSetXFromTop(body, rl, ins.rm, is64, false);
                    } else {
                        emitBailoutReturn(body, opts, rl, insRel, opts.statusPaused);
                    }
                    out.atomicInsns++;
                    break;
                }
                case Arm64Op::kLdadd: {
                    emitGetX(body, rl, ins.rn, true); body.localSet(FuncRegLayout::kLocB);
                    emitGetX(body, rl, ins.rm, false);
                    if (ins.extType == 1u) { body.i64Const(-1); body.u8(0x85); } // LDCLR = AND ~val
                    body.localSet(FuncRegLayout::kLocR);
                    if (opts.sharedMem0 && opts.enableAtomics) {
                        emitFastAddrCheck(body, FuncRegLayout::kLocB, 0x400000u);
                        if (ins.memSize > 1) {
                            body.localGet(FuncRegLayout::kLocTmpI32); body.i32Const(ins.memSize - 1);
                            body.u8(0x71); body.u8(0x45); body.u8(0x71);
                        }
                        body.u8(0x04); body.u8(0x7E);
                        body.localGet(FuncRegLayout::kLocTmpI32);
                        uint32_t baseOp = 0x1Eu; // ADD
                        if (ins.extType == 1u) baseOp = 0x2Cu;      // AND (LDCLR)
                        else if (ins.extType == 2u) baseOp = 0x3Au; // XOR (LDEOR)
                        else if (ins.extType == 3u) baseOp = 0x33u; // OR  (LDSET)
                        else if (ins.extType == 8u) baseOp = 0x41u; // XCHG (SWP)
                        if (ins.memSize == 8) {
                            body.localGet(FuncRegLayout::kLocR);
                            body.atomicMem0(baseOp + 1u, 3);
                        } else {
                            body.localGet(FuncRegLayout::kLocR); body.u8(0xA7);
                            if (ins.memSize == 1)      body.atomicMem0(baseOp + 2u, 0);
                            else if (ins.memSize == 2) body.atomicMem0(baseOp + 3u, 1);
                            else                       body.atomicMem0(baseOp + 0u, 2);
                            body.u8(0xAD);
                        }
                        body.u8(0x05);
                        emitBailoutReturn(body, opts, rl, insRel, opts.statusPaused);
                        body.i64Const(0);
                        body.u8(0x0B);
                        emitSetXFromTop(body, rl, ins.rd, is64, false);
                    } else {
                        emitBailoutReturn(body, opts, rl, insRel, opts.statusPaused);
                    }
                    out.atomicInsns++;
                    break;
                }
                case Arm64Op::kLdrVecImm:
                case Arm64Op::kStrVecImm: {
                    const int64_t off = static_cast<int64_t>(ins.imm);
                    if (ins.memSize == 8 && ins.rn == 31u && (rl.calleeSaveDMask & (1u << ins.rd))) {
                        // Callee-save D prologue/epilogue directly against mem1 (preserves all 64 bits!)
                        emitGetX(body, rl, ins.rn, true);
                        if (ins.writeback == 2) body.localSet(FuncRegLayout::kLocB);
                        else { if (off != 0) { body.i64Const(off); body.u8(0x7C); } body.localSet(FuncRegLayout::kLocB); }
                        if (ins.op == Arm64Op::kStrVecImm) {
                            body.i32Const(0); body.loadMem1I64(opts.regVOff + ins.rd * 16u);
                            body.localSet(FuncRegLayout::kLocR);
                            emitMemStore64(body, opts, rl, layout, insRel, 8, FuncRegLayout::kLocR, true, bailDepth);
                        } else {
                            emitMemLoad64(body, opts, rl, layout, insRel, 8, false, true, bailDepth);
                            body.localSet(FuncRegLayout::kLocR);
                            body.i32Const(0); body.localGet(FuncRegLayout::kLocR);
                            body.storeMem1I64(opts.regVOff + ins.rd * 16u);
                            body.i32Const(0); body.i64Const(0);
                            body.storeMem1I64(opts.regVOff + ins.rd * 16u + 8u);
                            epilogueRestoredDMask |= (1u << ins.rd);
                        }
                        if (ins.writeback == 1) {
                            body.localGet(FuncRegLayout::kLocB); emitSetXFromTop(body, rl, ins.rn, true, true);
                        } else if (ins.writeback == 2) {
                            body.localGet(FuncRegLayout::kLocB); body.i64Const(off); body.u8(0x7C);
                            emitSetXFromTop(body, rl, ins.rn, true, true);
                        }
                        out.simdInsns++;
                        break;
                    }
                    if (isUncheckedMem) {
                        uint32_t woff = 0u;
                        emitUncheckedBase32(bbRel, ins.rn, off, woff);
                        if (ins.op == Arm64Op::kLdrVecImm) {
                            if (ins.memSize == 4 && rl.isScalarF32(ins.rd)) {
                                body.loadMem0F32Off(woff);
                            } else if (ins.memSize == 8 && rl.isScalarF64(ins.rd)) {
                                body.loadMem0F64Off(woff);
                            } else {
                                body.loadMem0V128Off(woff);
                            }
                            body.localSet(rl.vecLocal[ins.rd]);
                        } else {
                            body.localGet(rl.vecLocal[ins.rd]);
                            if (ins.memSize == 4 && rl.isScalarF32(ins.rd)) {
                                body.storeMem0F32Off(woff);
                            } else if (ins.memSize == 8 && rl.isScalarF64(ins.rd)) {
                                body.storeMem0F64Off(woff);
                            } else {
                                body.storeMem0V128Off(woff);
                            }
                        }
                        out.simdInsns++;
                        break;
                    }
                    emitGetX(body, rl, ins.rn, true);
                    if (ins.writeback == 2) body.localSet(FuncRegLayout::kLocB);
                    else { if (off != 0) { body.i64Const(off); body.u8(0x7C); } body.localSet(FuncRegLayout::kLocB); }
                    if (ins.op == Arm64Op::kLdrVecImm) {
                        if (ins.memSize == 4 && rl.isScalarF32(ins.rd)) {
                            emitMemLoadF32(body, opts, rl, layout, insRel, allowSlowMem, bailDepth);
                        } else if (ins.memSize == 8 && rl.isScalarF64(ins.rd)) {
                            emitMemLoadF64(body, opts, rl, layout, insRel, allowSlowMem, bailDepth);
                        } else {
                            emitMemLoadVec(body, opts, rl, layout, insRel, ins.memSize, allowSlowMem, bailDepth);
                        }
                        body.localSet(rl.vecLocal[ins.rd]);
                    } else {
                        if (ins.memSize == 4 && rl.isScalarF32(ins.rd)) {
                            emitMemStoreF32(body, opts, rl, layout, insRel, rl.vecLocal[ins.rd], allowSlowMem, bailDepth);
                        } else if (ins.memSize == 8 && rl.isScalarF64(ins.rd)) {
                            emitMemStoreF64(body, opts, rl, layout, insRel, rl.vecLocal[ins.rd], allowSlowMem, bailDepth);
                        } else {
                            emitMemStoreVec(body, opts, rl, layout, insRel, ins.memSize, rl.vecLocal[ins.rd], allowSlowMem, bailDepth);
                        }
                    }
                    if (ins.writeback == 1) {
                        body.localGet(FuncRegLayout::kLocB); emitSetXFromTop(body, rl, ins.rn, true, true);
                    } else if (ins.writeback == 2) {
                        body.localGet(FuncRegLayout::kLocB); body.i64Const(off); body.u8(0x7C);
                        emitSetXFromTop(body, rl, ins.rn, true, true);
                    }
                    out.simdInsns++;
                    break;
                }
                case Arm64Op::kLdrVecReg:
                case Arm64Op::kStrVecReg: {
                    emitGetX(body, rl, ins.rn, true);
                    emitGetX(body, rl, ins.rm, false);
                    emitExtendVal(body, ins.extType, ins.shiftAmt);
                    body.u8(0x7C); body.localSet(FuncRegLayout::kLocB);
                    if (ins.op == Arm64Op::kLdrVecReg) {
                        if (ins.memSize == 4 && rl.isScalarF32(ins.rd)) {
                            emitMemLoadF32(body, opts, rl, layout, insRel, allowSlowMem, bailDepth);
                        } else if (ins.memSize == 8 && rl.isScalarF64(ins.rd)) {
                            emitMemLoadF64(body, opts, rl, layout, insRel, allowSlowMem, bailDepth);
                        } else {
                            emitMemLoadVec(body, opts, rl, layout, insRel, ins.memSize, allowSlowMem, bailDepth);
                        }
                        body.localSet(rl.vecLocal[ins.rd]);
                    } else {
                        if (ins.memSize == 4 && rl.isScalarF32(ins.rd)) {
                            emitMemStoreF32(body, opts, rl, layout, insRel, rl.vecLocal[ins.rd], allowSlowMem, bailDepth);
                        } else if (ins.memSize == 8 && rl.isScalarF64(ins.rd)) {
                            emitMemStoreF64(body, opts, rl, layout, insRel, rl.vecLocal[ins.rd], allowSlowMem, bailDepth);
                        } else {
                            emitMemStoreVec(body, opts, rl, layout, insRel, ins.memSize, rl.vecLocal[ins.rd], allowSlowMem, bailDepth);
                        }
                    }
                    out.simdInsns++;
                    break;
                }
                case Arm64Op::kLdrVecLit:
                    emitPicAddr(body, static_cast<int64_t>(ins.imm));
                    body.localSet(FuncRegLayout::kLocB);
                    if (ins.memSize == 4 && rl.isScalarF32(ins.rd)) {
                        emitMemLoadF32(body, opts, rl, layout, insRel, true, bailDepth);
                    } else if (ins.memSize == 8 && rl.isScalarF64(ins.rd)) {
                        emitMemLoadF64(body, opts, rl, layout, insRel, true, bailDepth);
                    } else {
                        emitMemLoadVec(body, opts, rl, layout, insRel, ins.memSize, true, bailDepth);
                    }
                    body.localSet(rl.vecLocal[ins.rd]);
                    out.simdInsns++;
                    break;
                case Arm64Op::kLdpVec:
                case Arm64Op::kStpVec: {
                    const int64_t off = static_cast<int64_t>(ins.imm);
                    if (ins.memSize == 8 && ins.rn == 31u &&
                        ((rl.calleeSaveDMask & (1u << ins.rd)) || (rl.calleeSaveDMask & (1u << ins.ra)))) {
                        // Callee-save D pair prologue/epilogue directly against mem1 (handles mixed or both!)
                        emitGetX(body, rl, ins.rn, true);
                        if (ins.writeback == 2) body.localSet(FuncRegLayout::kLocB);
                        else { if (off != 0) { body.i64Const(off); body.u8(0x7C); } body.localSet(FuncRegLayout::kLocB); }
                        auto emitSaveOneD = [&](uint8_t r) {
                            if (rl.calleeSaveDMask & (1u << r)) {
                                body.i32Const(0); body.loadMem1I64(opts.regVOff + r * 16u);
                                body.localSet(FuncRegLayout::kLocR);
                                emitMemStore64(body, opts, rl, layout, insRel, 8, FuncRegLayout::kLocR, true, bailDepth);
                            } else if (rl.isScalarF64(r)) {
                                emitMemStoreF64(body, opts, rl, layout, insRel, rl.vecLocal[r], true, bailDepth);
                            } else {
                                emitMemStoreVec(body, opts, rl, layout, insRel, 8, rl.vecLocal[r], true, bailDepth);
                            }
                        };
                        auto emitLoadOneD = [&](uint8_t r) {
                            if (rl.calleeSaveDMask & (1u << r)) {
                                emitMemLoad64(body, opts, rl, layout, insRel, 8, false, true, bailDepth);
                                body.localSet(FuncRegLayout::kLocR);
                                body.i32Const(0); body.localGet(FuncRegLayout::kLocR);
                                body.storeMem1I64(opts.regVOff + r * 16u);
                                body.i32Const(0); body.i64Const(0);
                                body.storeMem1I64(opts.regVOff + r * 16u + 8u);
                                epilogueRestoredDMask |= (1u << r);
                            } else if (rl.isScalarF64(r)) {
                                emitMemLoadF64(body, opts, rl, layout, insRel, true, bailDepth);
                                body.localSet(rl.vecLocal[r]);
                            } else {
                                emitMemLoadVec(body, opts, rl, layout, insRel, 8, true, bailDepth);
                                body.localSet(rl.vecLocal[r]);
                            }
                        };
                        if (ins.op == Arm64Op::kStpVec) {
                            emitSaveOneD(ins.rd);
                            body.localGet(FuncRegLayout::kLocB); body.i64Const(8); body.u8(0x7C);
                            body.localSet(FuncRegLayout::kLocB);
                            emitSaveOneD(ins.ra);
                        } else {
                            emitLoadOneD(ins.rd);
                            body.localGet(FuncRegLayout::kLocB); body.i64Const(8); body.u8(0x7C);
                            body.localSet(FuncRegLayout::kLocB);
                            emitLoadOneD(ins.ra);
                        }
                        if (ins.writeback != 0) {
                            body.localGet(FuncRegLayout::kLocB); body.i64Const(8); body.u8(0x7D);
                            if (ins.writeback == 2) { body.i64Const(off); body.u8(0x7C); }
                            emitSetXFromTop(body, rl, ins.rn, true, true);
                        }
                        out.simdInsns++;
                        break;
                    }
                    const bool bothF32 = (ins.memSize == 4 && rl.isScalarF32(ins.rd) && rl.isScalarF32(ins.ra));
                    const bool bothF64 = (ins.memSize == 8 && rl.isScalarF64(ins.rd) && rl.isScalarF64(ins.ra));
                    const bool bothQ = (ins.memSize == 16);
                    if (isUncheckedMem && (bothF32 || bothF64 || bothQ)) {
                        uint32_t woff = 0u;
                        emitUncheckedBase32(bbRel, ins.rn, off, woff);
                        body.localTee(FuncRegLayout::kLocTmpI32);
                        if (ins.op == Arm64Op::kLdpVec) {
                            if (bothF32) {
                                body.loadMem0F32Off(woff);
                                body.localSet(FuncRegLayout::kLocTmpF32);
                                body.localGet(FuncRegLayout::kLocTmpI32); body.loadMem0F32Off(woff + 4u);
                                body.localSet(rl.vecLocal[ins.ra]);
                                body.localGet(FuncRegLayout::kLocTmpF32);
                                body.localSet(rl.vecLocal[ins.rd]);
                            } else if (bothF64) {
                                body.loadMem0F64Off(woff);
                                body.localSet(FuncRegLayout::kLocTmpF64);
                                body.localGet(FuncRegLayout::kLocTmpI32); body.loadMem0F64Off(woff + 8u);
                                body.localSet(rl.vecLocal[ins.ra]);
                                body.localGet(FuncRegLayout::kLocTmpF64);
                                body.localSet(rl.vecLocal[ins.rd]);
                            } else {
                                body.loadMem0V128Off(woff);
                                body.localSet(FuncRegLayout::kLocTmpV);
                                body.localGet(FuncRegLayout::kLocTmpI32); body.loadMem0V128Off(woff + 16u);
                                body.localSet(rl.vecLocal[ins.ra]);
                                body.localGet(FuncRegLayout::kLocTmpV);
                                body.localSet(rl.vecLocal[ins.rd]);
                            }
                        } else {
                            if (bothF32) {
                                body.localGet(rl.vecLocal[ins.rd]); body.storeMem0F32Off(woff);
                                body.localGet(FuncRegLayout::kLocTmpI32);
                                body.localGet(rl.vecLocal[ins.ra]); body.storeMem0F32Off(woff + 4u);
                            } else if (bothF64) {
                                body.localGet(rl.vecLocal[ins.rd]); body.storeMem0F64Off(woff);
                                body.localGet(FuncRegLayout::kLocTmpI32);
                                body.localGet(rl.vecLocal[ins.ra]); body.storeMem0F64Off(woff + 8u);
                            } else {
                                body.localGet(rl.vecLocal[ins.rd]); body.storeMem0V128Off(woff);
                                body.localGet(FuncRegLayout::kLocTmpI32);
                                body.localGet(rl.vecLocal[ins.ra]); body.storeMem0V128Off(woff + 16u);
                            }
                        }
                        out.simdInsns++;
                        break;
                    }
                    emitGetX(body, rl, ins.rn, true);
                    if (ins.writeback == 2) body.localSet(FuncRegLayout::kLocB);
                    else { if (off != 0) { body.i64Const(off); body.u8(0x7C); } body.localSet(FuncRegLayout::kLocB); }
                    if (ins.op == Arm64Op::kLdpVec) {
                        if (bothF32 || bothF64 || bothQ) {
                            const uint32_t bd1 = (bailDepth != ~0u) ? (bailDepth + 1u) : ~0u;
                            emitFastPairAddrCheck(body, FuncRegLayout::kLocB, bothQ ? 0x240000u : 0u,
                                                  static_cast<uint32_t>(ins.memSize) * 2u);
                            body.u8(0x04); body.u8(0x40);
                            if (bothF32) {
                                body.localGet(FuncRegLayout::kLocTmpI32); body.loadMem0F32Off(0u);
                                body.localSet(FuncRegLayout::kLocTmpF32);
                                body.localGet(FuncRegLayout::kLocTmpI32); body.loadMem0F32Off(4u);
                                body.localSet(rl.vecLocal[ins.ra]);
                                body.localGet(FuncRegLayout::kLocTmpF32);
                                body.localSet(rl.vecLocal[ins.rd]);
                            } else if (bothF64) {
                                body.localGet(FuncRegLayout::kLocTmpI32); body.loadMem0F64Off(0u);
                                body.localSet(FuncRegLayout::kLocTmpF64);
                                body.localGet(FuncRegLayout::kLocTmpI32); body.loadMem0F64Off(8u);
                                body.localSet(rl.vecLocal[ins.ra]);
                                body.localGet(FuncRegLayout::kLocTmpF64);
                                body.localSet(rl.vecLocal[ins.rd]);
                            } else {
                                body.localGet(FuncRegLayout::kLocTmpI32); body.loadMem0V128Off(0u);
                                body.localSet(FuncRegLayout::kLocTmpV);
                                body.localGet(FuncRegLayout::kLocTmpI32); body.loadMem0V128Off(16u);
                                body.localSet(rl.vecLocal[ins.ra]);
                                body.localGet(FuncRegLayout::kLocTmpV);
                                body.localSet(rl.vecLocal[ins.rd]);
                            }
                            body.u8(0x05);
                            if (allowSlowMem) {
                                if (bothF32) {
                                    emitMemLoadF32(body, opts, rl, layout, insRel, true, bd1);
                                    body.localSet(FuncRegLayout::kLocTmpF32);
                                    body.localGet(FuncRegLayout::kLocB); body.i64Const(4); body.u8(0x7C);
                                    body.localSet(FuncRegLayout::kLocB);
                                    emitMemLoadF32(body, opts, rl, layout, insRel, true, bd1);
                                    body.localSet(rl.vecLocal[ins.ra]);
                                    body.localGet(FuncRegLayout::kLocTmpF32);
                                    body.localSet(rl.vecLocal[ins.rd]);
                                } else if (bothF64) {
                                    emitMemLoadF64(body, opts, rl, layout, insRel, true, bd1);
                                    body.localSet(FuncRegLayout::kLocTmpF64);
                                    body.localGet(FuncRegLayout::kLocB); body.i64Const(8); body.u8(0x7C);
                                    body.localSet(FuncRegLayout::kLocB);
                                    emitMemLoadF64(body, opts, rl, layout, insRel, true, bd1);
                                    body.localSet(rl.vecLocal[ins.ra]);
                                    body.localGet(FuncRegLayout::kLocTmpF64);
                                    body.localSet(rl.vecLocal[ins.rd]);
                                } else {
                                    emitMemLoadVec(body, opts, rl, layout, insRel, 16, true, bd1);
                                    body.localSet(FuncRegLayout::kLocTmpV);
                                    body.localGet(FuncRegLayout::kLocB); body.i64Const(16); body.u8(0x7C);
                                    body.localSet(FuncRegLayout::kLocB);
                                    emitMemLoadVec(body, opts, rl, layout, insRel, 16, true, bd1);
                                    body.localSet(rl.vecLocal[ins.ra]);
                                    body.localGet(FuncRegLayout::kLocTmpV);
                                    body.localSet(rl.vecLocal[ins.rd]);
                                }
                                if (ins.writeback != 0) {
                                    body.localGet(FuncRegLayout::kLocB); body.i64Const(ins.memSize); body.u8(0x7D);
                                    body.localSet(FuncRegLayout::kLocB);
                                }
                            } else {
                                emitFastBail(body, opts, rl, insRel, bd1);
                            }
                            body.u8(0x0B);
                            if (ins.writeback != 0) {
                                body.localGet(FuncRegLayout::kLocB);
                                if (ins.writeback == 2) { body.i64Const(off); body.u8(0x7C); }
                                emitSetXFromTop(body, rl, ins.rn, true, true);
                            }
                        } else {
                            if (ins.memSize == 4 && rl.isScalarF32(ins.rd)) {
                                emitMemLoadF32(body, opts, rl, layout, insRel, allowSlowMem, bailDepth);
                                body.localSet(FuncRegLayout::kLocTmpF32);
                            } else if (ins.memSize == 8 && rl.isScalarF64(ins.rd)) {
                                emitMemLoadF64(body, opts, rl, layout, insRel, allowSlowMem, bailDepth);
                                body.localSet(FuncRegLayout::kLocTmpF64);
                            } else {
                                emitMemLoadVec(body, opts, rl, layout, insRel, ins.memSize, allowSlowMem, bailDepth);
                                body.localSet(FuncRegLayout::kLocTmpV);
                            }
                            body.localGet(FuncRegLayout::kLocB); body.i64Const(ins.memSize); body.u8(0x7C);
                            body.localSet(FuncRegLayout::kLocB);
                            if (ins.memSize == 4 && rl.isScalarF32(ins.ra)) {
                                emitMemLoadF32(body, opts, rl, layout, insRel, allowSlowMem, bailDepth);
                            } else if (ins.memSize == 8 && rl.isScalarF64(ins.ra)) {
                                emitMemLoadF64(body, opts, rl, layout, insRel, allowSlowMem, bailDepth);
                            } else {
                                emitMemLoadVec(body, opts, rl, layout, insRel, ins.memSize, allowSlowMem, bailDepth);
                            }
                            body.localSet(rl.vecLocal[ins.ra]);
                            if (ins.memSize == 4 && rl.isScalarF32(ins.rd)) {
                                body.localGet(FuncRegLayout::kLocTmpF32);
                            } else if (ins.memSize == 8 && rl.isScalarF64(ins.rd)) {
                                body.localGet(FuncRegLayout::kLocTmpF64);
                            } else {
                                body.localGet(FuncRegLayout::kLocTmpV);
                            }
                            body.localSet(rl.vecLocal[ins.rd]);
                            if (ins.writeback != 0) {
                                body.localGet(FuncRegLayout::kLocB); body.i64Const(ins.memSize); body.u8(0x7D);
                                if (ins.writeback == 2) { body.i64Const(off); body.u8(0x7C); }
                                emitSetXFromTop(body, rl, ins.rn, true, true);
                            }
                        }
                    } else {
                        if (bothF32 || bothF64 || bothQ) {
                            const uint32_t bd1 = (bailDepth != ~0u) ? (bailDepth + 1u) : ~0u;
                            emitFastPairAddrCheck(body, FuncRegLayout::kLocB, 0x400000u,
                                                  static_cast<uint32_t>(ins.memSize) * 2u);
                            body.u8(0x04); body.u8(0x40);
                            if (bothF32) {
                                body.localGet(FuncRegLayout::kLocTmpI32); body.localGet(rl.vecLocal[ins.rd]);
                                body.storeMem0F32Off(0u);
                                body.localGet(FuncRegLayout::kLocTmpI32); body.localGet(rl.vecLocal[ins.ra]);
                                body.storeMem0F32Off(4u);
                            } else if (bothF64) {
                                body.localGet(FuncRegLayout::kLocTmpI32); body.localGet(rl.vecLocal[ins.rd]);
                                body.storeMem0F64Off(0u);
                                body.localGet(FuncRegLayout::kLocTmpI32); body.localGet(rl.vecLocal[ins.ra]);
                                body.storeMem0F64Off(8u);
                            } else {
                                body.localGet(FuncRegLayout::kLocTmpI32); body.localGet(rl.vecLocal[ins.rd]);
                                body.storeMem0V128Off(0u);
                                body.localGet(FuncRegLayout::kLocTmpI32); body.localGet(rl.vecLocal[ins.ra]);
                                body.storeMem0V128Off(16u);
                            }
                            body.u8(0x05);
                            if (allowSlowMem) {
                                if (bothF32) {
                                    emitMemStoreF32(body, opts, rl, layout, insRel, rl.vecLocal[ins.rd], true, bd1);
                                    body.localGet(FuncRegLayout::kLocB); body.i64Const(4); body.u8(0x7C);
                                    body.localSet(FuncRegLayout::kLocB);
                                    emitMemStoreF32(body, opts, rl, layout, insRel, rl.vecLocal[ins.ra], true, bd1);
                                } else if (bothF64) {
                                    emitMemStoreF64(body, opts, rl, layout, insRel, rl.vecLocal[ins.rd], true, bd1);
                                    body.localGet(FuncRegLayout::kLocB); body.i64Const(8); body.u8(0x7C);
                                    body.localSet(FuncRegLayout::kLocB);
                                    emitMemStoreF64(body, opts, rl, layout, insRel, rl.vecLocal[ins.ra], true, bd1);
                                } else {
                                    emitMemStoreVec(body, opts, rl, layout, insRel, 16, rl.vecLocal[ins.rd], true, bd1);
                                    body.localGet(FuncRegLayout::kLocB); body.i64Const(16); body.u8(0x7C);
                                    body.localSet(FuncRegLayout::kLocB);
                                    emitMemStoreVec(body, opts, rl, layout, insRel, 16, rl.vecLocal[ins.ra], true, bd1);
                                }
                                if (ins.writeback != 0) {
                                    body.localGet(FuncRegLayout::kLocB); body.i64Const(ins.memSize); body.u8(0x7D);
                                    body.localSet(FuncRegLayout::kLocB);
                                }
                            } else {
                                emitFastBail(body, opts, rl, insRel, bd1);
                            }
                            body.u8(0x0B);
                            if (ins.writeback != 0) {
                                body.localGet(FuncRegLayout::kLocB);
                                if (ins.writeback == 2) { body.i64Const(off); body.u8(0x7C); }
                                emitSetXFromTop(body, rl, ins.rn, true, true);
                            }
                        } else {
                            if (ins.memSize == 4 && rl.isScalarF32(ins.rd)) {
                                emitMemStoreF32(body, opts, rl, layout, insRel, rl.vecLocal[ins.rd], allowSlowMem, bailDepth);
                            } else if (ins.memSize == 8 && rl.isScalarF64(ins.rd)) {
                                emitMemStoreF64(body, opts, rl, layout, insRel, rl.vecLocal[ins.rd], allowSlowMem, bailDepth);
                            } else {
                                emitMemStoreVec(body, opts, rl, layout, insRel, ins.memSize, rl.vecLocal[ins.rd], allowSlowMem, bailDepth);
                            }
                            body.localGet(FuncRegLayout::kLocB); body.i64Const(ins.memSize); body.u8(0x7C);
                            body.localSet(FuncRegLayout::kLocB);
                            if (ins.memSize == 4 && rl.isScalarF32(ins.ra)) {
                                emitMemStoreF32(body, opts, rl, layout, insRel, rl.vecLocal[ins.ra], allowSlowMem, bailDepth);
                            } else if (ins.memSize == 8 && rl.isScalarF64(ins.ra)) {
                                emitMemStoreF64(body, opts, rl, layout, insRel, rl.vecLocal[ins.ra], allowSlowMem, bailDepth);
                            } else {
                                emitMemStoreVec(body, opts, rl, layout, insRel, ins.memSize, rl.vecLocal[ins.ra], allowSlowMem, bailDepth);
                            }
                            if (ins.writeback != 0) {
                                body.localGet(FuncRegLayout::kLocB); body.i64Const(ins.memSize); body.u8(0x7D);
                                if (ins.writeback == 2) { body.i64Const(off); body.u8(0x7C); }
                                emitSetXFromTop(body, rl, ins.rn, true, true);
                            }
                        }
                    }
                    out.simdInsns++;
                    break;
                }
                case Arm64Op::kDupVec:
                    if (rl.isScalarF32(ins.rd))      body.f32Const(0.0f);
                    else if (rl.isScalarF64(ins.rd)) body.f64Const(0.0);
                    else                             body.v128ConstZero();
                    body.localSet(rl.vecLocal[ins.rd]);
                    out.simdInsns++;
                    break;
                case Arm64Op::kVecMov:
                    body.localGet(rl.vecLocal[ins.rn]);
                    body.localSet(rl.vecLocal[ins.rd]);
                    out.simdInsns++;
                    break;
                case Arm64Op::kFpSimd: {
                    FpSimdRegInfo dummy{};
                    if (!tryEmitFpSimd(ins.raw, false, dummy, &body, &opts, &rl, &layout, insRel, wantFlags)) {
                        emitFastBail(body, opts, rl, insRel, bailDepth);
                        terminated = true;
                    } else {
                        out.simdInsns++;
                    }
                    break;
                }
                case Arm64Op::kB: {
                    uint64_t tgt = ins.imm;
                    if (tgt >= funcRelOff && tgt < funcEndRel && ((tgt - funcRelOff) & 3u) == 0) {
                        uint32_t ti = static_cast<uint32_t>((tgt - funcRelOff) >> 2);
                        uint32_t tgtBb = insnToBb[ti];
                        uint32_t directLoop = ~0u;
                        if (isMultiLoop && tgtBb == outerB) directLoop = innerLoopDepth;
                        else if (!isMultiLoop && hasSelfLoop && ti == bb.startIdx) directLoop = 0u;
                        if (ti <= i) {
                            emitBackedgeCheck(static_cast<uint32_t>(tgt), bailDepth,
                                              pendingArtSuspendRel, directLoop);
                            pendingArtSuspendRel = ~0u;
                        }
                        if (isMultiLoop) {
                            if (tgtBb == outerB) {
                                body.u8(0x0C); body.u32(innerLoopDepth); // br $inner
                            } else if (tgtBb > b && tgtBb <= mEnd) {
                                body.u8(0x0C); body.u32(tgtBb - b - 1u); // br $B_tgt
                            } else {
                                body.i32Const(static_cast<int32_t>(tgtBb));
                                body.localSet(FuncRegLayout::kLocBbIdx);
                                body.u8(0x0C); body.u32(outerLDepth); // br $L
                            }
                        } else if (hasSelfLoop && ti == bb.startIdx) {
                            body.u8(0x0C); body.u32(0); // br $self
                        } else {
                            body.i32Const(static_cast<int32_t>(tgtBb));
                            body.localSet(FuncRegLayout::kLocBbIdx);
                        }
                    } else {
                        uint32_t tgt32 = static_cast<uint32_t>(tgt);
                        auto pltIt = pltMap.find(tgt32);
                        auto fnIt = chunkRelToWasmFnIdx.find(tgt32);
                        if (opts.enableLeafLibcInline && pltIt != pltMap.end() && isInlineFpMath(pltIt->second)) {
                            emitInlineFpMathCall(pltIt->second);
                            emitFlushRegs(body, opts, rl, false);
                            body.i32Const(0); emitGetX(body, rl, 30, false); body.storeMem1I64(opts.regPcOff);
                            body.i32Const(static_cast<int32_t>(opts.statusOk)); body.u8(0x0F);
                            out.inlineLibcCalls++;
                        } else if (opts.enableLeafLibcInline && pltIt != pltMap.end()) {
                            emitFlushRegs(body, opts, rl, true);
                            uint32_t hFn = layout.fnMemcpy;
                            if (pltIt->second == AotLeafLibcKind::kMemmove) hFn = layout.fnMemmove;
                            else if (pltIt->second == AotLeafLibcKind::kMemset) hFn = layout.fnMemset;
                            else if (pltIt->second == AotLeafLibcKind::kMemcmp) hFn = layout.fnMemcmp;
                            else if (pltIt->second == AotLeafLibcKind::kStrlen) hFn = layout.fnStrlen;
                            else if (pltIt->second == AotLeafLibcKind::kStrcmp) hFn = layout.fnStrcmp;
                            body.call(hFn);
                            body.localTee(FuncRegLayout::kLocTmpI32);
                            body.i32Const(static_cast<int32_t>(opts.statusOk)); body.u8(0x47);
                            body.u8(0x04); body.u8(0x40);
                            body.i32Const(0); emitPicAddr(body, static_cast<int64_t>(ins.imm)); body.storeMem1I64(opts.regPcOff);
                            body.localGet(FuncRegLayout::kLocTmpI32); body.u8(0x0F);
                            body.u8(0x0B);
                            body.i32Const(0); emitGetX(body, rl, 30, false); body.storeMem1I64(opts.regPcOff);
                            body.i32Const(static_cast<int32_t>(opts.statusOk)); body.u8(0x0F);
                            out.inlineLibcCalls++;
                        } else if (fnIt != chunkRelToWasmFnIdx.end()) {
                            // Tail call into same chunk: 0 exit!
                            emitFlushRegs(body, opts, rl, true);
                            body.call(fnIt->second);
                            body.u8(0x0F);
                            out.intraDirectCalls++;
                        } else if (opts.useCrossDispatchImport) {
                            emitPicAddr(body, static_cast<int64_t>(ins.imm));
                            body.localSet(FuncRegLayout::kLocA);
                            emitIndirectOrCrossCall(insRel + 4u, false, FuncRegLayout::kLocA);
                            out.indirectCalls++;
                        } else {
                            emitFastBail(body, opts, rl, tgt32, bailDepth);
                        }
                    }
                    terminated = true;
                    break;
                }
                case Arm64Op::kBl: {
                    uint32_t tgt32 = static_cast<uint32_t>(ins.imm);
                    uint32_t nextRel = insRel + 4u;
                    auto pltIt = pltMap.find(tgt32);
                    auto fnIt = chunkRelToWasmFnIdx.find(tgt32);
                    if (opts.enableLeafLibcInline && pltIt != pltMap.end() && isInlineFpMath(pltIt->second)) {
                        emitPicAddr(body, static_cast<int64_t>(nextRel));
                        emitSetXFromTop(body, rl, 30, true, false);
                        emitInlineFpMathCall(pltIt->second);
                        out.inlineLibcCalls++;
                    } else if (opts.enableLeafLibcInline && pltIt != pltMap.end()) {
                        emitPicAddr(body, static_cast<int64_t>(nextRel));
                        emitSetXFromTop(body, rl, 30, true, false);
                        emitFlushRegs(body, opts, rl, true);
                        uint32_t hFn = layout.fnMemcpy;
                        if (pltIt->second == AotLeafLibcKind::kMemmove) hFn = layout.fnMemmove;
                        else if (pltIt->second == AotLeafLibcKind::kMemset) hFn = layout.fnMemset;
                        else if (pltIt->second == AotLeafLibcKind::kMemcmp) hFn = layout.fnMemcmp;
                        else if (pltIt->second == AotLeafLibcKind::kStrlen) hFn = layout.fnStrlen;
                        else if (pltIt->second == AotLeafLibcKind::kStrcmp) hFn = layout.fnStrcmp;
                        body.call(hFn);
                        body.localTee(FuncRegLayout::kLocTmpI32);
                        body.i32Const(static_cast<int32_t>(opts.statusOk)); body.u8(0x47);
                        body.u8(0x04); body.u8(0x40);
                        body.i32Const(0); emitPicAddr(body, static_cast<int64_t>(ins.imm)); body.storeMem1I64(opts.regPcOff);
                        body.localGet(FuncRegLayout::kLocTmpI32); body.u8(0x0F);
                        body.u8(0x0B);
                        emitLoadUsedRegs(body, opts, rl);
                        out.inlineLibcCalls++;
                    } else if (fnIt != chunkRelToWasmFnIdx.end()) {
                        // Direct intra-chunk Wasm call -> native ARM64 BL via TurboFan!
                        emitPicAddr(body, static_cast<int64_t>(nextRel));
                        emitSetXFromTop(body, rl, 30, true, false);
                        emitFlushRegs(body, opts, rl, false);
                        body.call(fnIt->second);
                        body.localTee(FuncRegLayout::kLocTmpI32);
                        body.i32Const(static_cast<int32_t>(opts.statusOk)); body.u8(0x47);
                        body.u8(0x04); body.u8(0x40);
                        body.localGet(FuncRegLayout::kLocTmpI32); body.u8(0x0F);
                        body.u8(0x0B);
                        emitLoadUsedRegs(body, opts, rl);
                        out.intraDirectCalls++;
                    } else if (opts.useCrossDispatchImport) {
                        emitPicAddr(body, static_cast<int64_t>(ins.imm));
                        body.localSet(FuncRegLayout::kLocA);
                        emitIndirectOrCrossCall(nextRel, true, FuncRegLayout::kLocA);
                        out.indirectCalls++;
                    } else {
                        emitPicAddr(body, static_cast<int64_t>(nextRel));
                        emitSetXFromTop(body, rl, 30, true, false);
                        emitFastBail(body, opts, rl, tgt32, bailDepth);
                        terminated = true;
                    }
                    break;
                }
                case Arm64Op::kBlr: {
                    emitGetX(body, rl, ins.rn, false);
                    body.localSet(FuncRegLayout::kLocA);
                    emitIndirectOrCrossCall(insRel + 4u, true, FuncRegLayout::kLocA, canFastLeafBlr[i] != 0u);
                    out.indirectCalls++;
                    break;
                }
                case Arm64Op::kBr: {
                    emitGetX(body, rl, ins.rn, false);
                    body.localSet(FuncRegLayout::kLocA);
                    emitIndirectOrCrossCall(insRel + 4u, false, FuncRegLayout::kLocA);
                    out.indirectCalls++;
                    terminated = true;
                    break;
                }
                case Arm64Op::kBCond: {
                    uint32_t fallBb = (i + 1u < nInsns) ? insnToBb[i + 1u] : nBlocks;
                    const uint32_t bd1 = (bailDepth != ~0u) ? (bailDepth + 1u) : ~0u;
                    auto emitC = [&]() {
                        if (isFusedCons) body.localGet(FuncRegLayout::kLocFusedCond);
                        else             emitCondCheck(body, ins.cond);
                    };
                    if (ins.imm >= funcRelOff && ins.imm < funcEndRel && ((ins.imm - funcRelOff) & 3u) == 0) {
                        uint32_t ti = static_cast<uint32_t>((ins.imm - funcRelOff) >> 2);
                        uint32_t tgtBb = insnToBb[ti];
                        if (isMultiLoop) {
                            if (tgtBb > b && tgtBb <= mEnd) {
                                emitC();
                                body.u8(0x0D); body.u32(tgtBb - b - 1u); // br_if $B_tgt
                            } else if (tgtBb == outerB) {
                                emitC();
                                body.u8(0x04); body.u8(0x40);
                                emitBackedgeCheck(static_cast<uint32_t>(ins.imm), bd1);
                                body.u8(0x0C); body.u32(innerLoopDepth + 1u);
                                body.u8(0x0B);
                            } else {
                                emitC();
                                body.u8(0x04); body.u8(0x40);
                                body.i32Const(static_cast<int32_t>(tgtBb));
                                body.localSet(FuncRegLayout::kLocBbIdx);
                                body.u8(0x0C); body.u32(outerLDepth + 1u);
                                body.u8(0x0B);
                            }
                            if (b == mEnd) {
                                body.i32Const(static_cast<int32_t>(fallBb));
                                body.localSet(FuncRegLayout::kLocBbIdx);
                            }
                        } else if (hasSelfLoop && ti == bb.startIdx) {
                            emitC();
                            body.u8(0x04); body.u8(0x40);
                            emitBackedgeCheck(static_cast<uint32_t>(ins.imm), bd1);
                            body.u8(0x0C); body.u32(1); // br $self (inside if -> depth 1)
                            body.u8(0x0B);
                            body.i32Const(static_cast<int32_t>(fallBb));
                            body.localSet(FuncRegLayout::kLocBbIdx);
                        } else if (ti <= i) {
                            emitC();
                            body.u8(0x04); body.u8(0x40);
                            emitBackedgeCheck(static_cast<uint32_t>(ins.imm), bd1);
                            body.i32Const(static_cast<int32_t>(tgtBb));
                            body.localSet(FuncRegLayout::kLocBbIdx);
                            body.u8(0x05);
                            body.i32Const(static_cast<int32_t>(fallBb));
                            body.localSet(FuncRegLayout::kLocBbIdx);
                            body.u8(0x0B);
                        } else {
                            body.i32Const(static_cast<int32_t>(tgtBb));
                            body.i32Const(static_cast<int32_t>(fallBb));
                            emitC();
                            body.u8(0x1B);
                            body.localSet(FuncRegLayout::kLocBbIdx);
                        }
                    } else {
                        emitC();
                        body.u8(0x04); body.u8(0x40);
                        emitFastBail(body, opts, rl, static_cast<uint32_t>(ins.imm), bd1);
                        body.u8(0x0B);
                        if (!isMultiLoop || b == mEnd) {
                            body.i32Const(static_cast<int32_t>(fallBb));
                            body.localSet(FuncRegLayout::kLocBbIdx);
                        }
                    }
                    terminated = true;
                    break;
                }
                case Arm64Op::kCbz:
                case Arm64Op::kCbnz: {
                    uint32_t fallBb = (i + 1u < nInsns) ? insnToBb[i + 1u] : nBlocks;
                    const uint32_t bd1 = (bailDepth != ~0u) ? (bailDepth + 1u) : ~0u;
                    auto emitCond = [&]() {
                        emitGetX(body, rl, ins.rd, false);
                        if (!is64) {
                            body.u8(0xA7); // i32.wrap_i64 (maps directly to ARM64 cbz/cbnz wD!)
                            if (ins.op == Arm64Op::kCbz) body.u8(0x45); // i32.eqz
                        } else {
                            body.u8(0x50); // i64.eqz
                            if (ins.op == Arm64Op::kCbnz) body.u8(0x45);
                        }
                    };
                    if (ins.imm >= funcRelOff && ins.imm < funcEndRel && ((ins.imm - funcRelOff) & 3u) == 0) {
                        uint32_t ti = static_cast<uint32_t>((ins.imm - funcRelOff) >> 2);
                        uint32_t tgtBb = insnToBb[ti];
                        if (isMultiLoop) {
                            if (tgtBb > b && tgtBb <= mEnd) {
                                emitCond();
                                body.u8(0x0D); body.u32(tgtBb - b - 1u); // br_if $B_tgt
                            } else if (tgtBb == outerB) {
                                emitCond();
                                body.u8(0x04); body.u8(0x40);
                                emitBackedgeCheck(static_cast<uint32_t>(ins.imm), bd1);
                                body.u8(0x0C); body.u32(innerLoopDepth + 1u);
                                body.u8(0x0B);
                            } else {
                                emitCond();
                                body.u8(0x04); body.u8(0x40);
                                body.i32Const(static_cast<int32_t>(tgtBb));
                                body.localSet(FuncRegLayout::kLocBbIdx);
                                body.u8(0x0C); body.u32(outerLDepth + 1u);
                                body.u8(0x0B);
                            }
                            if (b == mEnd) {
                                body.i32Const(static_cast<int32_t>(fallBb));
                                body.localSet(FuncRegLayout::kLocBbIdx);
                            }
                        } else if (hasSelfLoop && ti == bb.startIdx) {
                            emitCond();
                            body.u8(0x04); body.u8(0x40);
                            emitBackedgeCheck(static_cast<uint32_t>(ins.imm), bd1);
                            body.u8(0x0C); body.u32(1); // br $self
                            body.u8(0x0B);
                            body.i32Const(static_cast<int32_t>(fallBb));
                            body.localSet(FuncRegLayout::kLocBbIdx);
                        } else if (ti <= i) {
                            emitCond();
                            body.u8(0x04); body.u8(0x40);
                            emitBackedgeCheck(static_cast<uint32_t>(ins.imm), bd1);
                            body.i32Const(static_cast<int32_t>(tgtBb));
                            body.localSet(FuncRegLayout::kLocBbIdx);
                            body.u8(0x05);
                            body.i32Const(static_cast<int32_t>(fallBb));
                            body.localSet(FuncRegLayout::kLocBbIdx);
                            body.u8(0x0B);
                        } else {
                            body.i32Const(static_cast<int32_t>(tgtBb));
                            body.i32Const(static_cast<int32_t>(fallBb));
                            emitCond();
                            body.u8(0x1B);
                            body.localSet(FuncRegLayout::kLocBbIdx);
                        }
                    } else {
                        emitCond();
                        body.u8(0x04); body.u8(0x40);
                        emitFastBail(body, opts, rl, static_cast<uint32_t>(ins.imm), bd1);
                        body.u8(0x0B);
                        if (!isMultiLoop || b == mEnd) {
                            body.i32Const(static_cast<int32_t>(fallBb));
                            body.localSet(FuncRegLayout::kLocBbIdx);
                        }
                    }
                    terminated = true;
                    break;
                }
                case Arm64Op::kTbz:
                case Arm64Op::kTbnz: {
                    uint32_t fallBb = (i + 1u < nInsns) ? insnToBb[i + 1u] : nBlocks;
                    const uint32_t bd1 = (bailDepth != ~0u) ? (bailDepth + 1u) : ~0u;
                    auto emitCond = [&]() {
                        emitGetX(body, rl, ins.rd, false);
                        body.i64Const(ins.shiftAmt); body.u8(0x88);
                        body.i64Const(1); body.u8(0x83);
                        body.u8(0x50);
                        if (ins.op == Arm64Op::kTbnz) body.u8(0x45);
                    };
                    if (ins.imm >= funcRelOff && ins.imm < funcEndRel && ((ins.imm - funcRelOff) & 3u) == 0) {
                        uint32_t ti = static_cast<uint32_t>((ins.imm - funcRelOff) >> 2);
                        uint32_t tgtBb = insnToBb[ti];
                        if (isMultiLoop) {
                            if (tgtBb > b && tgtBb <= mEnd) {
                                emitCond();
                                body.u8(0x0D); body.u32(tgtBb - b - 1u); // br_if $B_tgt
                            } else if (tgtBb == outerB) {
                                emitCond();
                                body.u8(0x04); body.u8(0x40);
                                emitBackedgeCheck(static_cast<uint32_t>(ins.imm), bd1);
                                body.u8(0x0C); body.u32(innerLoopDepth + 1u);
                                body.u8(0x0B);
                            } else {
                                emitCond();
                                body.u8(0x04); body.u8(0x40);
                                body.i32Const(static_cast<int32_t>(tgtBb));
                                body.localSet(FuncRegLayout::kLocBbIdx);
                                body.u8(0x0C); body.u32(outerLDepth + 1u);
                                body.u8(0x0B);
                            }
                            if (b == mEnd) {
                                body.i32Const(static_cast<int32_t>(fallBb));
                                body.localSet(FuncRegLayout::kLocBbIdx);
                            }
                        } else if (hasSelfLoop && ti == bb.startIdx) {
                            emitCond();
                            body.u8(0x04); body.u8(0x40);
                            emitBackedgeCheck(static_cast<uint32_t>(ins.imm), bd1);
                            body.u8(0x0C); body.u32(1); // br $self
                            body.u8(0x0B);
                            body.i32Const(static_cast<int32_t>(fallBb));
                            body.localSet(FuncRegLayout::kLocBbIdx);
                        } else if (ti <= i) {
                            emitCond();
                            body.u8(0x04); body.u8(0x40);
                            emitBackedgeCheck(static_cast<uint32_t>(ins.imm), bd1);
                            body.i32Const(static_cast<int32_t>(tgtBb));
                            body.localSet(FuncRegLayout::kLocBbIdx);
                            body.u8(0x05);
                            body.i32Const(static_cast<int32_t>(fallBb));
                            body.localSet(FuncRegLayout::kLocBbIdx);
                            body.u8(0x0B);
                        } else {
                            body.i32Const(static_cast<int32_t>(tgtBb));
                            body.i32Const(static_cast<int32_t>(fallBb));
                            emitCond();
                            body.u8(0x1B);
                            body.localSet(FuncRegLayout::kLocBbIdx);
                        }
                    } else {
                        emitCond();
                        body.u8(0x04); body.u8(0x40);
                        emitFastBail(body, opts, rl, static_cast<uint32_t>(ins.imm), bd1);
                        body.u8(0x0B);
                        if (!isMultiLoop || b == mEnd) {
                            body.i32Const(static_cast<int32_t>(fallBb));
                            body.localSet(FuncRegLayout::kLocBbIdx);
                        }
                    }
                    terminated = true;
                    break;
                }
                case Arm64Op::kRet: {
                    uint32_t skipVec = epilogueRestoredDMask |
                                       ((rl.scalarF32VecMask | rl.scalarF64VecMask) & ~bbMayWriteVecOut[b]);
                    emitFlushRegs(body, opts, rl, false, skipVec);
                    body.i32Const(0);
                    emitGetX(body, rl, ins.rn, false);
                    body.storeMem1I64(opts.regPcOff);
                    body.i32Const(static_cast<int32_t>(opts.statusOk));
                    body.u8(0x0F);
                    terminated = true;
                    break;
                }
                default:
                    emitFastBail(body, opts, rl, insRel, bailDepth);
                    terminated = true;
                    break;
            }
            if (terminated) break;
        }

            if (singleBlockFast) {
                if (!terminated) {
                    emitBailoutReturn(body, opts, rl, funcEndRel, opts.statusPaused);
                }
            } else {
                if (!terminated && (!isMultiLoop || b == mEnd)) {
                    uint32_t fallBb = (bb.endIdx < nInsns) ? insnToBb[bb.endIdx] : nBlocks;
                    body.i32Const(static_cast<int32_t>(fallBb));
                    body.localSet(FuncRegLayout::kLocBbIdx);
                }
                if (hasSelfLoop) {
                    body.u8(0x0B); // end inner loop $self
                }
            }
        } // end subK

        if (!singleBlockFast) {
            if (isMultiLoop) {
                body.u8(0x0B); // end inner loop $inner
            }
            body.u8(0x0C); body.u32(loopDepth); // br $L
        }
    }

    if (!singleBlockFast) {
        // Default handler (fall-off past end of function -> shared cold bailout at funcEndRel)
        body.u8(0x0B);
        body.i32Const(static_cast<int32_t>(funcEndRel));
        body.localSet(FuncRegLayout::kLocBailPc);
        body.u8(0x0C); body.u32(1); // br $bail (depth 1 past loop $L)
        body.u8(0x0B); // end loop $L
        body.u8(0x0B); // end block $bail
        // Single shared cold register-flush & side-exit handler for the entire function!
        emitFlushRegs(body, opts, rl, false);
        body.i32Const(0);
        body.localGet(FuncRegLayout::kLocSoBase);
        body.localGet(FuncRegLayout::kLocBailPc);
        body.u8(0xAC); // i64.extend_i32_s (handles negative PC-relative offsets around L3v2 soBase!)
        body.u8(0x7C); // i64.add
        body.storeMem1I64(opts.regPcOff);
        body.i32Const(static_cast<int32_t>(opts.statusPaused));
        body.u8(0x0F); // return
    }
    body.i32Const(static_cast<int32_t>(opts.statusPaused));
    body.u8(0x0B); // end function

    out.ok = true;
    out.info.insnCount = nInsns;
    out.info.blockCount = nBlocks;
    out.info.hasLoops = hasLoops;
    out.info.hasSimd = hasSimd;
    out.info.hasAtomics = hasAtomics;
    out.info.hasIntraCalls = hasIntraCalls;
    out.info.hasInlineLibc = hasInlineLibc;
    out.info.hasSideExits = hasSideExits;
    return out;
}

// =============================================================================
// Assemble a Chunk of 1..maxFuncsPerChunk ARM64 functions into one PIC Wasm32 Module
// =============================================================================
struct FuncSliceInput {
    uint32_t relOff = 0;
    uint32_t byteSize = 0;
    const uint8_t* code = nullptr;
    std::string name;
};

// Wave 6a: Direct-call br_table switch over K <= 24 Fast-Leaf functions (ZERO call_indirect!)
// Signature: (i64 x0, i64 x1, i64 x2, i64 x3, i32 idx) -> i64
// V8 TurboFan inlines both this switch AND all tiny pure-ALU leaf bodies straight into BLR loops!
WasmBuf buildFastLeafSwitchFunc(uint32_t fnFastLeafBase, uint32_t nFastLeafs) {
    WasmBuf fn;
    fn.u32(0); // 0 extra locals
    if (nFastLeafs == 0u) {
        fn.i64Const(0);
        fn.u8(0x0B);
        return fn;
    }
    if (nFastLeafs == 1u) {
        fn.localGet(0); fn.localGet(1); fn.localGet(2); fn.localGet(3);
        fn.call(fnFastLeafBase);
        fn.u8(0x0B);
        return fn;
    }
    for (uint32_t k = 0; k < nFastLeafs; ++k) {
        fn.u8(0x02); fn.u8(0x40); // block $case_k
    }
    fn.localGet(4); // idx
    fn.u8(0x0E); // br_table
    fn.u32(nFastLeafs);
    for (uint32_t k = 0; k < nFastLeafs; ++k) fn.u32(k);
    fn.u32(0); // default -> case 0 (caller already proved idx < nFastLeafs)
    for (uint32_t k = 0; k < nFastLeafs; ++k) {
        fn.u8(0x0B); // end block $case_k
        fn.localGet(0); fn.localGet(1); fn.localGet(2); fn.localGet(3);
        fn.call(fnFastLeafBase + k);
        if (k + 1u < nFastLeafs) fn.u8(0x0F); // return
    }
    fn.u8(0x0B); // end function
    return fn;
}

// Wave 6c: Out-of-line slow indirect call helper (i64 targetVa) -> i32
// Keeps hot BLR loops compact so V8 TurboFan NEVER inlines 128-case fnResolveLocal into hot loops!
WasmBuf buildSlowIndirectFunc(const WasmAotCompileOptions& opts, const ChunkLayout& layout) {
    WasmBuf fn;
    // param 0: i64 targetVa; local 1: i64 rel64; local 2: i32 idx
    fn.u32(2);
    fn.u32(1); fn.u8(0x7E); // local 1: rel64
    fn.u32(1); fn.u8(0x7F); // local 2: idx
    fn.localGet(0);
    fn.globalGet(kGlobSoBase);
    fn.u8(0x7D); // rel64 = targetVa - g_so_base
    fn.localTee(1);
    fn.i64Const(32); fn.u8(0x88); fn.u8(0x50); // high32 == 0?
    fn.u8(0x04); fn.u8(0x7F);
    fn.localGet(1); fn.u8(0xA7);
    fn.call(layout.fnResolveLocal);
    fn.localTee(2);
    fn.i32Const(0); fn.u8(0x4E); // idx >= 0?
    fn.u8(0x04); fn.u8(0x7F);
    fn.localGet(2);
    fn.callIndirect(kTypeFnVoidI32, 0);
    fn.u8(0x05);
    if (opts.useCrossDispatchImport) {
        fn.localGet(0);
        fn.call(layout.fnDispatchCross);
    } else {
        fn.i32Const(0); fn.localGet(0); fn.storeMem1I64(opts.regPcOff);
        fn.i32Const(static_cast<int32_t>(opts.statusPaused));
    }
    fn.u8(0x0B);
    fn.u8(0x05);
    if (opts.useCrossDispatchImport) {
        fn.localGet(0);
        fn.call(layout.fnDispatchCross);
    } else {
        fn.i32Const(0); fn.localGet(0); fn.storeMem1I64(opts.regPcOff);
        fn.i32Const(static_cast<int32_t>(opts.statusPaused));
    }
    fn.u8(0x0B);
    fn.u8(0x0B); // end function
    return fn;
}

AotChunkResult compileChunkToWasm(
    uint32_t chunkId,
    const std::string& soSha256Hex,
    const std::vector<FuncSliceInput>& slice,
    const std::unordered_map<uint32_t, AotLeafLibcKind>& pltMap,
    const WasmAotCompileOptions& opts) {
    AotChunkResult chunk{};
    chunk.chunkId = chunkId;
    chunk.cacheKeyHex = WasmDiskCache::makeAotChunkKeyHex(kWasmAotCompilerAbiVersion, soSha256Hex, chunkId);

    // 1. First pass: filter compilable functions, detect Wave 4 pure-ALU Fast-Leaf functions,
    // and partition fast-leafs into table indices [0 .. K-1] (others in [K .. N-1]).
    std::vector<FuncSliceInput> fastSlices;
    std::vector<FastLeafCompiled> fastBodies;
    std::vector<FuncSliceInput> otherSlices;
    fastSlices.reserve(slice.size());
    otherSlices.reserve(slice.size());
    for (const auto& f : slice) {
        if (!f.code || f.byteSize < 4 || (f.byteSize & 3u) != 0) continue;
        uint32_t raw0 = 0;
        std::memcpy(&raw0, f.code, 4);
        Arm64Insn first = decodeArm64Insn(raw0, f.relOff);
        if (first.op == Arm64Op::kInvalid || first.op == Arm64Op::kSvc) continue;
        FastLeafCompiled fl = tryCompileFastLeaf(f.relOff, f.code, f.byteSize);
        if (fl.ok) {
            fastSlices.push_back(f);
            fastBodies.push_back(std::move(fl));
        } else {
            otherSlices.push_back(f);
        }
    }
    std::vector<FuncSliceInput> valid;
    valid.reserve(fastSlices.size() + otherSlices.size());
    for (const auto& f : fastSlices) valid.push_back(f);
    for (const auto& f : otherSlices) valid.push_back(f);
    if (valid.empty()) return chunk;

    // 2. Pre-compute import & helper function indices (9 fixed helpers + optional fnFastLeafSwitch)
    const bool hasFastSwitch = (!fastBodies.empty() && fastBodies.size() <= 24u);
    ChunkLayout layout{};
    uint32_t idx = 0;
    if (opts.useSlowMemImports) {
        layout.fnSlowLoad = idx++;
        layout.fnSlowStore = idx++;
    }
    if (opts.useCrossDispatchImport) {
        layout.fnDispatchCross = idx++;
    }
    layout.numImports = idx;
    layout.fnResolveLocal   = idx++;
    layout.fnMemcpy         = idx++;
    layout.fnMemmove        = idx++;
    layout.fnMemset         = idx++;
    layout.fnMemcmp         = idx++;
    layout.fnStrlen         = idx++;
    layout.fnStrcmp         = idx++;
    layout.fnExportDispatch = idx++;
    layout.fnSlowIndirect   = idx++;
    if (hasFastSwitch) {
        layout.fnFastLeafSwitch = idx++;
    }
    layout.fnUserBase       = idx;

    // Helper to build layout fast-leaf metadata + static mem2 direct-mapped hash table for `valid`
    std::vector<uint8_t> mem2HashBytes;
    auto rebuildDispatchMeta = [&]() {
        layout.numFastLeafs = static_cast<uint32_t>(fastBodies.size());
        layout.fastLeafReadArgMask = 0u;
        layout.fastLeafClobberMask = 0u;
        for (const auto& fl : fastBodies) {
            layout.fastLeafReadArgMask |= fl.readArgMask;
            layout.fastLeafClobberMask |= fl.clobberMask;
        }
        mem2HashBytes.clear();
        layout.hasMem2Hash = false;
        layout.mem2HashMode = 0u;
        layout.mem2HashShiftBits = 0u;
        layout.mem2HashMult = 0u;
        layout.mem2HashByteMask = 0u;
        const size_t n = valid.size();
        if (n >= 4u && n <= 512u) {
            uint32_t shiftBits = 7u; // M = 128 .. 2048 (1 KiB .. 16 KiB, fits in 1 Wasm page!)
            while ((1u << shiftBits) < n * 4u && shiftBits < 11u) ++shiftBits;
            const uint32_t M = 1u << shiftBits;
            const uint32_t byteMask = (M - 1u) << 3;

            // Wave 6c: First try ZERO-MULTIPLY hashing:
            //   Mode 1: slotByte = (rel32 & byteMask)         -> 1 single ARM64 `and`!
            //   Mode 2: slotByte = ((rel32 << 1) & byteMask)  -> 2 insns, 0 multiply!
            // Require 100% collision-free coverage of ALL fast-leafs [0..numFastLeafs-1]!
            std::vector<uint64_t> bestTab;
            uint8_t chosenMode = 0u;
            if (layout.numFastLeafs > 0u) {
                for (uint8_t tryMode : {1u, 2u}) {
                    std::vector<uint64_t> tab(M, 0xFFFFFFFFFFFFFFFFULL);
                    bool allFastOk = true;
                    for (size_t k = 0; k < n; ++k) {
                        uint32_t rel = valid[k].relOff;
                        uint32_t h = (tryMode == 1u) ? ((rel & byteMask) >> 3)
                                                     : (((rel << 1) & byteMask) >> 3);
                        if (tab[h] == 0xFFFFFFFFFFFFFFFFULL) {
                            uint32_t tagRel = rel | ((k >= layout.numFastLeafs) ? 0x80000000u : 0u);
                            tab[h] = (static_cast<uint64_t>(k) << 32) | static_cast<uint64_t>(tagRel);
                        } else if (k < layout.numFastLeafs) {
                            allFastOk = false;
                            break;
                        }
                    }
                    if (allFastOk) {
                        chosenMode = tryMode;
                        bestTab = std::move(tab);
                        break;
                    }
                }
            }

            if (chosenMode != 0u) {
                layout.hasMem2Hash = true;
                layout.mem2HashMode = chosenMode;
                layout.mem2HashShiftBits = shiftBits;
                layout.mem2HashByteMask = byteMask;
                mem2HashBytes.resize(M * 8u);
                std::memcpy(mem2HashBytes.data(), bestTab.data(), M * 8u);
            } else {
                const uint32_t rshift = 32u - shiftBits;
                static constexpr uint32_t kMults[8] = {
                    0x9e3779b1u, 0x85ebca6bu, 0xc2b2ae35u, 0x27d4eb2fu,
                    0x165667b1u, 0xd3a2646cu, 0xfd7046c5u, 0xb55a4f09u
                };
                uint32_t bestMult = kMults[0];
                size_t bestHits = 0u;
                for (uint32_t mult : kMults) {
                    std::vector<uint64_t> tab(M, 0xFFFFFFFFFFFFFFFFULL);
                    size_t hits = 0u;
                    for (size_t k = 0; k < n; ++k) {
                        uint32_t rel = valid[k].relOff;
                        uint32_t h = static_cast<uint32_t>(((rel >> 2) * mult) >> rshift);
                        if (tab[h] == 0xFFFFFFFFFFFFFFFFULL) {
                            uint32_t tagRel = rel | ((k >= layout.numFastLeafs) ? 0x80000000u : 0u);
                            tab[h] = (static_cast<uint64_t>(k) << 32) | static_cast<uint64_t>(tagRel);
                            hits++;
                        }
                    }
                    if (hits > bestHits) {
                        bestHits = hits;
                        bestMult = mult;
                        bestTab = std::move(tab);
                        if (bestHits == n) break;
                    }
                }
                layout.hasMem2Hash = true;
                layout.mem2HashMode = 0u;
                layout.mem2HashShiftBits = shiftBits;
                layout.mem2HashMult = bestMult;
                mem2HashBytes.resize(M * 8u);
                std::memcpy(mem2HashBytes.data(), bestTab.data(), M * 8u);
            }
        }
    };

    std::unordered_map<uint32_t, uint32_t> prelimRelToFn;
    prelimRelToFn.reserve(valid.size() * 2);
    for (size_t k = 0; k < valid.size(); ++k) {
        prelimRelToFn[valid[k].relOff] = layout.fnUserBase + static_cast<uint32_t>(k);
    }
    rebuildDispatchMeta();

    // Compile all valid functions (with intra-chunk direct call map + Wave 4/6 BLR fast-leaf & mem2 hash!)
    std::vector<CompiledFuncBody> compiled;
    compiled.reserve(valid.size());
    std::vector<uint32_t> sortedRels;
    sortedRels.reserve(valid.size());

    // Two-pass stability: if any function in `valid` rejects, recompile once with exact map
    for (int pass = 0; pass < 2; ++pass) {
        compiled.clear();
        sortedRels.clear();
        bool allKept = true;
        std::vector<FuncSliceInput> kept;
        std::vector<FastLeafCompiled> keptFast;
        kept.reserve(valid.size());
        keptFast.reserve(fastBodies.size());
        const size_t nFast = fastBodies.size();
        for (size_t k = 0; k < valid.size(); ++k) {
            auto cf = compileOneFunction(
                valid[k].relOff, valid[k].code, valid[k].byteSize, valid[k].name,
                chunkId, static_cast<uint32_t>(k), prelimRelToFn, pltMap, layout, opts);
            if (cf.ok) {
                compiled.push_back(std::move(cf));
                sortedRels.push_back(valid[k].relOff);
                kept.push_back(valid[k]);
                if (k < nFast) keptFast.push_back(fastBodies[k]);
            } else {
                allKept = false;
            }
        }
        if (allKept || kept.empty()) break;
        valid = std::move(kept);
        fastBodies = std::move(keptFast);
        prelimRelToFn.clear();
        for (size_t k = 0; k < valid.size(); ++k) {
            prelimRelToFn[valid[k].relOff] = layout.fnUserBase + static_cast<uint32_t>(k);
        }
        rebuildDispatchMeta();
    }
    if (compiled.empty()) return chunk;

    const uint32_t nFastLeafs = static_cast<uint32_t>(fastBodies.size());
    const uint32_t fnFastLeafBase = layout.fnUserBase + static_cast<uint32_t>(compiled.size());

    // 3. Build internal helper bodies
    WasmBuf fnResolve  = buildResolveLocalFunc(sortedRels);
    WasmBuf fnMemcpy   = buildMemcpyOrMoveHelper(opts, layout, false);
    WasmBuf fnMemmove  = buildMemcpyOrMoveHelper(opts, layout, true);
    WasmBuf fnMemset   = buildMemsetHelper(opts);
    WasmBuf fnMemcmp   = buildMemcmpHelper(opts);
    WasmBuf fnStrlen   = buildStrlenHelper(opts);
    WasmBuf fnStrcmp   = buildStrcmpHelper(opts);
    WasmBuf fnDispatch = buildExportDispatchFunc(opts);
    WasmBuf fnSlowInd  = buildSlowIndirectFunc(opts, layout);
    WasmBuf fnFastSwitch;
    if (hasFastSwitch) {
        fnFastSwitch = buildFastLeafSwitchFunc(fnFastLeafBase, nFastLeafs);
    }

    // 4. Assemble complete Wasm32 binary module
    WasmBuf mod;
    mod.b = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};

    // Section 1: Type
    {
        WasmBuf s;
        s.u32(8);
        // type 0: () -> i32
        s.u8(0x60); s.u32(0); s.u32(1); s.u8(0x7F);
        // type 1: (i32, i32, i32, i32) -> i32
        s.u8(0x60); s.u32(4); s.u8(0x7F); s.u8(0x7F); s.u8(0x7F); s.u8(0x7F); s.u32(1); s.u8(0x7F);
        // type 2: (i32) -> i32
        s.u8(0x60); s.u32(1); s.u8(0x7F); s.u32(1); s.u8(0x7F);
        // type 3: (i64, i32, i32) -> i64
        s.u8(0x60); s.u32(3); s.u8(0x7E); s.u8(0x7F); s.u8(0x7F); s.u32(1); s.u8(0x7E);
        // type 4: (i64, i64, i32) -> i32
        s.u8(0x60); s.u32(3); s.u8(0x7E); s.u8(0x7E); s.u8(0x7F); s.u32(1); s.u8(0x7F);
        // type 5: (i64) -> i32
        s.u8(0x60); s.u32(1); s.u8(0x7E); s.u32(1); s.u8(0x7F);
        // type 6: (i64, i64, i64, i64) -> i64  (Wave 4 Fast-Leaf register ABI)
        s.u8(0x60); s.u32(4); s.u8(0x7E); s.u8(0x7E); s.u8(0x7E); s.u8(0x7E); s.u32(1); s.u8(0x7E);
        // type 7: (i64, i64, i64, i64, i32) -> i64  (Wave 6a Direct-Call Fast-Leaf Switch)
        s.u8(0x60); s.u32(5); s.u8(0x7E); s.u8(0x7E); s.u8(0x7E); s.u8(0x7E); s.u8(0x7F); s.u32(1); s.u8(0x7E);
        mod.section(1, s);
    }

    // Section 2: Import (functions + mem0 + mem1)
    {
        WasmBuf s;
        uint32_t totalImports = layout.numImports + 2u;
        s.u32(totalImports);
        if (opts.useSlowMemImports) {
            s.str("env"); s.str("slow_load");  s.u8(0x00); s.u32(kTypeSlowLoad);
            s.str("env"); s.str("slow_store"); s.u8(0x00); s.u32(kTypeSlowStore);
        }
        if (opts.useCrossDispatchImport) {
            s.str("env"); s.str("dispatch_cross"); s.u8(0x00); s.u32(kTypeDispatchCross);
        }
        // mem0
        s.str("env"); s.str("mem0"); s.u8(0x02);
        if (opts.sharedMem0) {
            s.u8(0x03); s.u32(opts.mem0Pages); s.u32(opts.mem0Pages);
        } else {
            s.u8(0x00); s.u32(1);
        }
        // mem1
        s.str("env"); s.str("mem1"); s.u8(0x02); s.u8(0x00); s.u32(1);
        mod.section(2, s);
    }

    // Section 3: Function (9 helpers + optional fnFastLeafSwitch + N standard funcs + K fast-leaf funcs)
    const uint32_t nDefined = 9u + (hasFastSwitch ? 1u : 0u) + static_cast<uint32_t>(compiled.size()) + nFastLeafs;
    {
        WasmBuf s;
        s.u32(nDefined);
        s.u32(kTypeResolveLocal);  // fnResolveLocal
        s.u32(kTypeFnVoidI32);     // fnMemcpy
        s.u32(kTypeFnVoidI32);     // fnMemmove
        s.u32(kTypeFnVoidI32);     // fnMemset
        s.u32(kTypeFnVoidI32);     // fnMemcmp
        s.u32(kTypeFnVoidI32);     // fnStrlen
        s.u32(kTypeFnVoidI32);     // fnStrcmp
        s.u32(kTypeDispatch);      // fnExportDispatch
        s.u32(kTypeDispatchCross); // fnSlowIndirect: (i64) -> i32
        if (hasFastSwitch) {
            s.u32(kTypeFastLeafSwitch); // fnFastLeafSwitch
        }
        for (size_t k = 0; k < compiled.size(); ++k) {
            s.u32(kTypeFnVoidI32);
        }
        for (uint32_t k = 0; k < nFastLeafs; ++k) {
            s.u32(kTypeFastLeaf);
        }
        mod.section(3, s);
    }

    // Section 4: Table (table 0 = all N funcs; optional table 1 = K fast-leaf funcs)
    {
        WasmBuf s;
        s.u32(nFastLeafs > 0u ? 2u : 1u);
        s.u8(0x70); // funcref
        s.u8(0x01); // has_max
        s.u32(static_cast<uint32_t>(compiled.size()));
        s.u32(static_cast<uint32_t>(compiled.size()));
        if (nFastLeafs > 0u) {
            s.u8(0x70); // funcref
            s.u8(0x01); // has_max
            s.u32(nFastLeafs + 1u); // [0..nFastLeafs-1] = fast-leafs, [nFastLeafs] = fnSlowIndirect
            s.u32(nFastLeafs + 1u);
        }
        mod.section(4, s);
    }

    // Section 5: Memory (optional internal 1-page mem2 for static BLR direct-mapped hash table)
    if (layout.hasMem2Hash) {
        WasmBuf s;
        s.u32(1);
        s.u8(0x01); // has_max
        s.u32(1);   // initial = 1 page (64 KiB)
        s.u32(1);   // maximum = 1 page
        mod.section(5, s);
    }

    // Section 6: Global ($g_so_base, $g_arena_hi32, $g_budget)
    {
        WasmBuf s;
        s.u32(3);
        s.u8(0x7E); s.u8(0x01); s.i64Const(0); s.u8(0x0B); // g0: mut i64
        s.u8(0x7F); s.u8(0x01); s.i32Const(1); s.u8(0x0B); // g1: mut i32
        s.u8(0x7F); s.u8(0x01); s.i32Const(static_cast<int32_t>(opts.stepBudget)); s.u8(0x0B); // g2: mut i32
        mod.section(6, s);
    }

    // Section 7: Export ("dispatch" + "resolve")
    {
        WasmBuf s;
        s.u32(2);
        s.str("dispatch"); s.u8(0x00); s.u32(layout.fnExportDispatch);
        s.str("resolve");  s.u8(0x00); s.u32(layout.fnResolveLocal);
        mod.section(7, s);
    }

    // Section 9: Element (table 0 active + optional table 1 active for fast-leafs)
    {
        WasmBuf s;
        s.u32(nFastLeafs > 0u ? 2u : 1u);
        s.u32(0); // table 0 active
        s.i32Const(0); s.u8(0x0B);
        s.u32(static_cast<uint32_t>(compiled.size()));
        for (size_t k = 0; k < compiled.size(); ++k) {
            s.u32(layout.fnUserBase + static_cast<uint32_t>(k));
        }
        if (nFastLeafs > 0u) {
            s.u32(2); // active segment with explicit table index & elemkind
            s.u32(1); // table 1
            s.i32Const(0); s.u8(0x0B);
            s.u8(0x00); // elemkind = funcref
            s.u32(nFastLeafs + 1u);
            for (uint32_t k = 0; k < nFastLeafs; ++k) {
                s.u32(fnFastLeafBase + k);
            }
            s.u32(layout.fnSlowIndirect);
        }
        mod.section(9, s);
    }

    // Section 10: Code
    {
        WasmBuf s;
        s.u32(nDefined);
        auto emitFn = [&](const WasmBuf& fnBody) {
            s.u32(static_cast<uint32_t>(fnBody.b.size()));
            s.b.insert(s.b.end(), fnBody.b.begin(), fnBody.b.end());
        };
        emitFn(fnResolve);
        emitFn(fnMemcpy);
        emitFn(fnMemmove);
        emitFn(fnMemset);
        emitFn(fnMemcmp);
        emitFn(fnStrlen);
        emitFn(fnStrcmp);
        emitFn(fnDispatch);
        emitFn(fnSlowInd);
        if (hasFastSwitch) {
            emitFn(fnFastSwitch);
        }
        for (const auto& cf : compiled) {
            emitFn(cf.body);
        }
        for (const auto& fl : fastBodies) {
            emitFn(fl.body);
        }
        mod.section(10, s);
    }

    // Section 11: Data (initialize static mem2 hash table at offset 0)
    if (layout.hasMem2Hash && !mem2HashBytes.empty()) {
        WasmBuf s;
        s.u32(1);
        s.u32(2); // active data segment with explicit memory index
        s.u32(2); // memidx = 2 (mem2)
        s.i32Const(0); s.u8(0x0B);
        s.u32(static_cast<uint32_t>(mem2HashBytes.size()));
        s.b.insert(s.b.end(), mem2HashBytes.begin(), mem2HashBytes.end());
        mod.section(11, s);
    }

    chunk.funcCount = static_cast<uint32_t>(compiled.size());
    chunk.extraFastLeafCount = nFastLeafs + (hasFastSwitch ? 1u : 0u);
    chunk.funcs.reserve(compiled.size());
    for (auto& cf : compiled) {
        chunk.totalInsns += cf.info.insnCount;
        chunk.totalBlocks += cf.info.blockCount;
        chunk.flagsTotal += cf.flagsTotal;
        chunk.flagsEliminated += cf.flagsEliminated;
        chunk.intraDirectCalls += cf.intraDirectCalls;
        chunk.indirectCalls += cf.indirectCalls;
        chunk.inlineLibcCalls += cf.inlineLibcCalls;
        chunk.simdInsns += cf.simdInsns;
        chunk.atomicInsns += cf.atomicInsns;
        chunk.funcs.push_back(std::move(cf.info));
    }
    chunk.wasmBytes = std::move(mod.b);
    return chunk;
}

// =============================================================================
// ELF64 ARM64 Parser: .eh_frame FDE + .dynsym/.symtab + BL scan + .rela.plt/.plt
// =============================================================================
struct ElfExecImage {
    bool ok = false;
    bool isArtOat = false;
    std::string error;
    uint64_t minVaddr = 0;
    uint64_t execRelLo = 0;
    uint64_t execRelHi = 0;
    std::vector<uint8_t> execBytes; // mapped from execRelLo..execRelHi (page-aligned)
    std::string soSha256Hex;
    std::vector<FuncSliceInput> discoveredFuncs;
    std::unordered_map<uint32_t, AotLeafLibcKind> pltMap;
};

// Fast deterministic content hash identical for disk ELF, Timing B snapshot, and live memfd!
std::string hashExecSegmentFast(const uint8_t* data, size_t len) {
    if (!data || len == 0) return WasmDiskCache::sha256Hex(nullptr, 0);
    // Align to 4 KiB page boundary when >= 4 KiB so disk PT_LOAD & live mmap match byte-for-byte
    size_t useLen = (len >= 4096u) ? (len & ~4095u) : len;
    if (useLen <= 256u * 1024u) {
        std::vector<uint8_t> buf(useLen + 8u);
        std::memcpy(buf.data(), data, useLen);
        uint64_t sz64 = static_cast<uint64_t>(useLen);
        std::memcpy(buf.data() + useLen, &sz64, 8);
        return WasmDiskCache::sha256Hex(buf.data(), buf.size());
    }
    // > 256 KiB: hash first 64 KiB + middle 64 KiB + last 64 KiB + total page-aligned size (< 0.1 ms even for 157 MB!)
    std::vector<uint8_t> buf(3u * 65536u + 8u);
    size_t midOff = (useLen / 2u) & ~4095u;
    size_t endOff = useLen - 65536u;
    std::memcpy(buf.data(), data, 65536u);
    std::memcpy(buf.data() + 65536u, data + midOff, 65536u);
    std::memcpy(buf.data() + 131072u, data + endOff, 65536u);
    uint64_t sz64 = static_cast<uint64_t>(useLen);
    std::memcpy(buf.data() + 196608u, &sz64, 8);
    return WasmDiskCache::sha256Hex(buf.data(), buf.size());
}

uint64_t readUleb128(const uint8_t* p, const uint8_t* end, const uint8_t*& outNext) {
    uint64_t val = 0;
    unsigned shift = 0;
    while (p < end && shift < 64) {
        uint8_t b = *p++;
        val |= static_cast<uint64_t>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) break;
        shift += 7;
    }
    outNext = p;
    return val;
}

int64_t readSleb128(const uint8_t* p, const uint8_t* end, const uint8_t*& outNext) {
    int64_t val = 0;
    unsigned shift = 0;
    uint8_t b = 0;
    while (p < end && shift < 64) {
        b = *p++;
        val |= static_cast<int64_t>(b & 0x7Fu) << shift;
        shift += 7;
        if ((b & 0x80u) == 0) break;
    }
    if (shift < 64 && (b & 0x40u)) val |= -(1LL << shift);
    outNext = p;
    return val;
}

bool readEhEncodedPtr(uint8_t enc, const uint8_t* p, const uint8_t* end,
                      uint64_t fieldVaddr, uint64_t& outVal, const uint8_t*& outNext,
                      uint64_t datarelBase = 0ULL) {
    if (enc == 0xFFu) { outNext = p; return false; }
    uint8_t fmt = enc & 0x0Fu;
    uint8_t app = enc & 0x70u;
    int64_t sval = 0;
    uint64_t uval = 0;
    bool isSigned = false;
    switch (fmt) {
        case 0x00u: // absptr (8B on AArch64)
        case 0x04u: // udata8
            if (p + 8 > end) return false;
            std::memcpy(&uval, p, 8); p += 8; break;
        case 0x01u: // uleb128
            uval = readUleb128(p, end, p); break;
        case 0x02u: // udata2
            if (p + 2 > end) return false;
            { uint16_t v = 0; std::memcpy(&v, p, 2); uval = v; p += 2; } break;
        case 0x03u: // udata4
            if (p + 4 > end) return false;
            { uint32_t v = 0; std::memcpy(&v, p, 4); uval = v; p += 4; } break;
        case 0x09u: // sleb128
            sval = readSleb128(p, end, p); isSigned = true; break;
        case 0x0Au: // sdata2
            if (p + 2 > end) return false;
            { int16_t v = 0; std::memcpy(&v, p, 2); sval = v; p += 2; isSigned = true; } break;
        case 0x0Bu: // sdata4
            if (p + 4 > end) return false;
            { int32_t v = 0; std::memcpy(&v, p, 4); sval = v; p += 4; isSigned = true; } break;
        case 0x0Cu: // sdata8
            if (p + 8 > end) return false;
            std::memcpy(&sval, p, 8); p += 8; isSigned = true; break;
        default:
            return false;
    }
    uint64_t base = 0ULL;
    if (app == 0x10u) base = fieldVaddr;       // DW_EH_PE_pcrel
    else if (app == 0x30u) base = datarelBase; // DW_EH_PE_datarel
    outVal = isSigned ? static_cast<uint64_t>(static_cast<int64_t>(base) + sval) : (base + uval);
    outNext = p;
    return true;
}

void parseEhFrameFdes(const uint8_t* ehData, size_t ehSize, uint64_t ehVaddr, uint64_t minVaddr,
                      std::unordered_map<uint32_t, uint32_t>& outFuncSizes) {
    if (!ehData || ehSize < 8) return;
    std::unordered_map<size_t, uint8_t> cieFdeEnc;
    size_t pos = 0;
    while (pos + 4 <= ehSize) {
        uint32_t len32 = 0;
        std::memcpy(&len32, ehData + pos, 4);
        if (len32 == 0) break;
        size_t hdrOff = pos + 4;
        uint64_t entryLen = len32;
        if (len32 == 0xFFFFFFFFu) {
            if (pos + 12 > ehSize) break;
            std::memcpy(&entryLen, ehData + pos + 4, 8);
            hdrOff = pos + 12;
        }
        if (entryLen < 4 || hdrOff + entryLen > ehSize) break;
        const uint8_t* p = ehData + hdrOff;
        const uint8_t* end = p + entryLen;
        uint32_t cieId = 0;
        std::memcpy(&cieId, p, 4);
        p += 4;

        if (cieId == 0) {
            // CIE
            uint8_t fdeEnc = 0x1Bu; // default pcrel|sdata4
            if (p < end) {
                uint8_t ver = *p++;
                const char* aug = reinterpret_cast<const char*>(p);
                while (p < end && *p != 0) ++p;
                if (p < end) ++p;
                if (ver >= 4 && p + 2 <= end) p += 2;
                (void)readUleb128(p, end, p); // code align
                (void)readSleb128(p, end, p); // data align
                if (ver == 1) { if (p < end) ++p; }
                else (void)readUleb128(p, end, p);
                if (aug[0] == 'z') {
                    uint64_t augLen = readUleb128(p, end, p);
                    const uint8_t* augEnd = (p + augLen <= end) ? (p + augLen) : end;
                    for (const char* a = aug + 1; *a && p < augEnd; ++a) {
                        if (*a == 'R') {
                            fdeEnc = *p++;
                        } else if (*a == 'L') {
                            ++p;
                        } else if (*a == 'P') {
                            uint8_t pEnc = *p++;
                            uint64_t dummy = 0;
                            if (!readEhEncodedPtr(pEnc, p, augEnd, 0, dummy, p)) break;
                        }
                    }
                }
            }
            cieFdeEnc[pos] = fdeEnc;
        } else {
            // FDE: ciePtr is offset back from the cieId field!
            size_t ciePos = (hdrOff >= cieId) ? (hdrOff - cieId) : SIZE_MAX;
            auto it = cieFdeEnc.find(ciePos);
            uint8_t fdeEnc = (it != cieFdeEnc.end()) ? it->second : 0x1Bu;
            uint64_t initLoc = 0, addrRange = 0;
            uint64_t locFieldVaddr = ehVaddr + static_cast<uint64_t>(p - ehData);
            if (readEhEncodedPtr(fdeEnc, p, end, locFieldVaddr, initLoc, p) &&
                readEhEncodedPtr(fdeEnc & 0x0Fu, p, end, 0, addrRange, p)) {
                if (initLoc >= minVaddr && addrRange >= 4 && (initLoc & 3u) == 0 && (addrRange & 3u) == 0) {
                    uint32_t rel = static_cast<uint32_t>(initLoc - minVaddr);
                    uint32_t sz = static_cast<uint32_t>(addrRange);
                    auto cur = outFuncSizes.find(rel);
                    if (cur == outFuncSizes.end() || sz > cur->second) {
                        outFuncSizes[rel] = sz;
                    }
                }
            }
        }
        pos = hdrOff + static_cast<size_t>(entryLen);
    }
}

ElfExecImage parseArm64Elf(const uint8_t* elfData, size_t elfSize) {
    ElfExecImage img{};
    if (!elfData || elfSize < sizeof(Elf64_Ehdr)) {
        img.error = "ELF buffer too small";
        return img;
    }
    Elf64_Ehdr eh{};
    std::memcpy(&eh, elfData, sizeof(eh));
    if (std::memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 ||
        eh.e_ident[EI_CLASS] != ELFCLASS64 ||
        eh.e_ident[EI_DATA] != ELFDATA2LSB ||
        eh.e_machine != EM_AARCH64) {
        img.error = "Not an AArch64 ELF64 little-endian binary";
        return img;
    }
    if (eh.e_phoff == 0 || eh.e_phnum == 0 ||
        eh.e_phoff + static_cast<uint64_t>(eh.e_phnum) * eh.e_phentsize > elfSize) {
        img.error = "Invalid program headers";
        return img;
    }

    // 1. Scan PT_LOAD segments to locate primary executable region.
    // Note: Large Unity/IL2CPP ELFs (e.g. Hearthstone libil2cpp.so) may have a primary 85+ MiB
    // PF_X .text segment followed by .data and a tiny 8 KiB trailing PF_X stub segment.
    // Spanning across the non-exec gap would hash 18+ MiB of zeros and fail to match Bionic's
    // live mmap of the primary PF_X segment! Always select the largest contiguous PF_X cluster.
    uint64_t minLoadVaddr = UINT64_MAX;
    std::vector<Elf64_Phdr> allExecPhdrs;
    for (uint16_t i = 0; i < eh.e_phnum; ++i) {
        Elf64_Phdr ph{};
        std::memcpy(&ph, elfData + eh.e_phoff + static_cast<size_t>(i) * eh.e_phentsize, sizeof(ph));
        if (ph.p_type != PT_LOAD) continue;
        if ((ph.p_vaddr & ~0xFFFULL) < minLoadVaddr) minLoadVaddr = ph.p_vaddr & ~0xFFFULL;
        if ((ph.p_flags & PF_X) && ph.p_filesz > 0) {
            allExecPhdrs.push_back(ph);
        }
    }
    if (allExecPhdrs.empty() || minLoadVaddr == UINT64_MAX) {
        img.error = "No executable PT_LOAD segment";
        return img;
    }
    std::sort(allExecPhdrs.begin(), allExecPhdrs.end(),
              [](const Elf64_Phdr& a, const Elf64_Phdr& b) { return a.p_vaddr < b.p_vaddr; });

    // Group adjacent PF_X segments (gap <= 64 KiB) and pick the cluster with largest total filesz.
    std::vector<Elf64_Phdr> execPhdrs;
    uint64_t bestTotalFilesz = 0;
    size_t idxPh = 0;
    while (idxPh < allExecPhdrs.size()) {
        std::vector<Elf64_Phdr> cluster;
        cluster.push_back(allExecPhdrs[idxPh]);
        uint64_t clusterHi = (allExecPhdrs[idxPh].p_vaddr + allExecPhdrs[idxPh].p_filesz + 0xFFFULL) & ~0xFFFULL;
        uint64_t clusterSz = allExecPhdrs[idxPh].p_filesz;
        ++idxPh;
        while (idxPh < allExecPhdrs.size()) {
            uint64_t nxtLo = allExecPhdrs[idxPh].p_vaddr & ~0xFFFULL;
            if (nxtLo > clusterHi + 65536ULL) break;
            cluster.push_back(allExecPhdrs[idxPh]);
            uint64_t nxtHi = (allExecPhdrs[idxPh].p_vaddr + allExecPhdrs[idxPh].p_filesz + 0xFFFULL) & ~0xFFFULL;
            if (nxtHi > clusterHi) clusterHi = nxtHi;
            clusterSz += allExecPhdrs[idxPh].p_filesz;
            ++idxPh;
        }
        if (clusterSz > bestTotalFilesz) {
            bestTotalFilesz = clusterSz;
            execPhdrs = std::move(cluster);
        }
    }

    uint64_t minExecVaddr = UINT64_MAX;
    uint64_t maxExecVaddr = 0;
    uint64_t maxExecRawVaddr = 0;
    for (const auto& ph : execPhdrs) {
        uint64_t lo = ph.p_vaddr & ~0xFFFULL;
        uint64_t rawHi = ph.p_vaddr + ph.p_filesz;
        uint64_t hi = (rawHi + 0xFFFULL) & ~0xFFFULL;
        if (lo < minExecVaddr) minExecVaddr = lo;
        if (rawHi > maxExecRawVaddr) maxExecRawVaddr = rawHi;
        if (hi > maxExecVaddr) maxExecVaddr = hi;
    }
    if (execPhdrs.empty() || maxExecVaddr <= minExecVaddr) {
        img.error = "No executable PT_LOAD segment";
        return img;
    }
    img.minVaddr = minLoadVaddr;
    img.execRelLo = minExecVaddr - minLoadVaddr;
    img.execRelHi = maxExecVaddr - minLoadVaddr;
    if (img.execRelHi - img.execRelLo > 512ULL * 1024ULL * 1024ULL) {
        img.error = "Executable segment exceeds 512 MiB limit";
        return img;
    }
    img.execBytes.assign(static_cast<size_t>(img.execRelHi - img.execRelLo), 0);
    for (const auto& ph : execPhdrs) {
        // Mirror Android Bionic linker64 mmap(p_vaddr & ~0xFFF, file_len, ..., fd, p_offset & ~0xFFF):
        // map the full page-aligned file slice so leading/trailing partial-page bytes match live RAM 100%.
        uint64_t fileLo = ph.p_offset & ~0xFFFULL;
        uint64_t fileHi = (ph.p_offset + ph.p_filesz + 0xFFFULL) & ~0xFFFULL;
        if (fileHi > elfSize) fileHi = elfSize;
        if (fileHi > fileLo) {
            size_t copyLen = static_cast<size_t>(fileHi - fileLo);
            size_t dstOff = static_cast<size_t>(((ph.p_vaddr & ~0xFFFULL) - minLoadVaddr) - img.execRelLo);
            if (dstOff < img.execBytes.size()) {
                size_t avail = img.execBytes.size() - dstOff;
                if (copyLen > avail) copyLen = avail;
                std::memcpy(img.execBytes.data() + dstOff, elfData + fileLo, copyLen);
            }
        }
    }
    // Bionic linker64 / ART ElfFileImpl passes unrounded len = (p_vaddr + p_filesz) - (p_vaddr & ~0xFFF)
    // to mmap(), and the kernel always maps at least 1 full 4 KiB page. Hash full 4096B when rawExecLen
    // fits in 1 page (e.g. compact speed-profile base.odex) so disk SHA-256 matches live guest mmap 100%!
    size_t rawExecLen = static_cast<size_t>(maxExecRawVaddr - minExecVaddr);
    if (rawExecLen < 4096u && img.execBytes.size() >= 4096u) rawExecLen = 4096u;
    if (rawExecLen > img.execBytes.size()) rawExecLen = img.execBytes.size();
    img.soSha256Hex = hashExecSegmentFast(img.execBytes.data(), rawExecLen);

    // 2. Parse Section Headers for .eh_frame, .dynsym/.symtab, .rela.plt/.plt
    std::unordered_map<uint32_t, uint32_t> funcSizes;
    std::unordered_map<uint32_t, std::string> funcNames;
    std::unordered_map<uint64_t, std::string> gotToSym;

    bool hasShdrs = (eh.e_shoff != 0 && eh.e_shnum > 0 && eh.e_shentsize >= sizeof(Elf64_Shdr) &&
                     eh.e_shoff + static_cast<uint64_t>(eh.e_shnum) * eh.e_shentsize <= elfSize);
    std::vector<Elf64_Shdr> shdrs;
    const char* shstrtab = nullptr;
    size_t shstrSize = 0;
    if (hasShdrs) {
        shdrs.resize(eh.e_shnum);
        for (uint16_t i = 0; i < eh.e_shnum; ++i) {
            std::memcpy(&shdrs[i], elfData + eh.e_shoff + static_cast<size_t>(i) * eh.e_shentsize, sizeof(Elf64_Shdr));
        }
        if (eh.e_shstrndx < eh.e_shnum &&
            shdrs[eh.e_shstrndx].sh_offset + shdrs[eh.e_shstrndx].sh_size <= elfSize) {
            shstrtab = reinterpret_cast<const char*>(elfData + shdrs[eh.e_shstrndx].sh_offset);
            shstrSize = shdrs[eh.e_shstrndx].sh_size;
        }
    }

    auto secName = [&](const Elf64_Shdr& sh) -> const char* {
        if (!shstrtab || sh.sh_name >= shstrSize) return "";
        return shstrtab + sh.sh_name;
    };

    const Elf64_Shdr* pltSec = nullptr;
    const Elf64_Shdr* rodataSec = nullptr;
    uint64_t oatexecVa = 0;
    uint64_t oatlastwordVa = 0;
    for (size_t i = 0; i < shdrs.size(); ++i) {
        const auto& sh = shdrs[i];
        const char* name = secName(sh);
        if (sh.sh_offset + sh.sh_size > elfSize) continue;

        if (std::strcmp(name, ".eh_frame") == 0) {
            parseEhFrameFdes(elfData + sh.sh_offset, sh.sh_size, sh.sh_addr, minLoadVaddr, funcSizes);
        } else if (std::strcmp(name, ".plt") == 0) {
            pltSec = &sh;
        } else if (std::strcmp(name, ".rodata") == 0) {
            rodataSec = &sh;
        } else if (sh.sh_type == SHT_DYNSYM || sh.sh_type == SHT_SYMTAB) {
            if (sh.sh_link < shdrs.size() && sh.sh_entsize >= sizeof(Elf64_Sym)) {
                const auto& strSh = shdrs[sh.sh_link];
                if (strSh.sh_offset + strSh.sh_size <= elfSize) {
                    const char* strs = reinterpret_cast<const char*>(elfData + strSh.sh_offset);
                    size_t nSyms = sh.sh_size / sh.sh_entsize;
                    for (size_t k = 0; k < nSyms; ++k) {
                        Elf64_Sym sym{};
                        std::memcpy(&sym, elfData + sh.sh_offset + k * sh.sh_entsize, sizeof(sym));
                        if (sym.st_shndx != SHN_UNDEF && sym.st_name < strSh.sh_size) {
                            const char* sn0 = strs + sym.st_name;
                            if (std::strcmp(sn0, "oatexec") == 0) oatexecVa = sym.st_value;
                            else if (std::strcmp(sn0, "oatlastword") == 0) oatlastwordVa = sym.st_value;
                        }
                        if (ELF64_ST_TYPE(sym.st_info) != STT_FUNC || sym.st_shndx == SHN_UNDEF) continue;
                        if (sym.st_value < minExecVaddr || sym.st_value >= maxExecVaddr) continue;
                        if ((sym.st_value & 3u) != 0) continue;
                        uint32_t rel = static_cast<uint32_t>(sym.st_value - minLoadVaddr);
                        if (sym.st_size >= 4 && (sym.st_size & 3u) == 0) {
                            auto it = funcSizes.find(rel);
                            if (it == funcSizes.end() || sym.st_size > it->second) {
                                funcSizes[rel] = static_cast<uint32_t>(sym.st_size);
                            }
                        }
                        if (sym.st_name < strSh.sh_size) {
                            const char* sn = strs + sym.st_name;
                            if (sn[0]) {
                                funcNames[rel] = sn;
                                AotLeafLibcKind lk = matchInlineLeafLibc(sn);
                                if (lk != AotLeafLibcKind::kNone) img.pltMap[rel] = lk;
                            }
                        }
                    }
                }
            }
        } else if (sh.sh_type == SHT_RELA && sh.sh_entsize >= sizeof(Elf64_Rela) &&
                   sh.sh_link < shdrs.size()) {
            const auto& symSh = shdrs[sh.sh_link];
            if (symSh.sh_link < shdrs.size() && symSh.sh_offset + symSh.sh_size <= elfSize) {
                const auto& strSh = shdrs[symSh.sh_link];
                if (strSh.sh_offset + strSh.sh_size <= elfSize) {
                    const char* strs = reinterpret_cast<const char*>(elfData + strSh.sh_offset);
                    size_t nSym = symSh.sh_size / sizeof(Elf64_Sym);
                    size_t nRel = sh.sh_size / sh.sh_entsize;
                    for (size_t k = 0; k < nRel; ++k) {
                        Elf64_Rela r{};
                        std::memcpy(&r, elfData + sh.sh_offset + k * sh.sh_entsize, sizeof(r));
                        uint32_t rtype = ELF64_R_TYPE(r.r_info);
                        uint32_t symIdx = ELF64_R_SYM(r.r_info);
                        if ((rtype == 1026u /* R_AARCH64_JUMP_SLOT */ ||
                             rtype == 1025u /* R_AARCH64_GLOB_DAT */) && symIdx < nSym) {
                            Elf64_Sym sym{};
                            std::memcpy(&sym, elfData + symSh.sh_offset + symIdx * sizeof(Elf64_Sym), sizeof(sym));
                            if (sym.st_name < strSh.sh_size) {
                                const char* sn = strs + sym.st_name;
                                if (sn[0]) gotToSym[r.r_offset - minLoadVaddr] = sn;
                            }
                        }
                    }
                }
            }
        }
    }

    // 3. Disassemble .plt stubs (ADRP x16, page; LDR x17, [x16, #off]; ADD; BR x17) -> pltMap
    if (pltSec && !gotToSym.empty() && pltSec->sh_addr >= minExecVaddr &&
        pltSec->sh_addr + pltSec->sh_size <= maxExecVaddr) {
        uint32_t pltStartRel = static_cast<uint32_t>(pltSec->sh_addr - minLoadVaddr);
        uint32_t pltSize = static_cast<uint32_t>(pltSec->sh_size);
        for (uint32_t off = 0; off + 16u <= pltSize; off += 4u) {
            uint32_t stubRel = pltStartRel + off;
            size_t bufOff = static_cast<size_t>(stubRel - img.execRelLo);
            if (bufOff + 16u > img.execBytes.size()) break;
            uint32_t w0 = 0, w1 = 0;
            std::memcpy(&w0, img.execBytes.data() + bufOff, 4);
            std::memcpy(&w1, img.execBytes.data() + bufOff + 4, 4);
            Arm64Insn i0 = decodeArm64Insn(w0, stubRel);
            Arm64Insn i1 = decodeArm64Insn(w1, stubRel + 4u);
            if (i0.op == Arm64Op::kAdr && i0.rd == 16 &&
                i1.op == Arm64Op::kLdrImm && i1.rn == 16 && i1.rd == 17) {
                uint64_t gotRel = i0.imm + i1.imm;
                auto git = gotToSym.find(gotRel);
                if (git != gotToSym.end()) {
                    AotLeafLibcKind lk = matchInlineLeafLibc(git->second.c_str());
                    if (lk != AotLeafLibcKind::kNone) {
                        img.pltMap[stubRel] = lk;
                    }
                }
            }
        }
    }

    // 3b. Android ART OAT (.odex) Method Discovery via OatQuickMethodHeader scan!
    // ART OAT ELF64 files have no .eh_frame and no per-method .dynsym symbols; every compiled
    // quick method in oatexec is 16-byte aligned and immediately preceded by a 4-byte
    // OatQuickMethodHeader (bit 30 = kIsCodeInfoMask, bits [29:0] = code_va - code_info_va).
    if (rodataSec && rodataSec->sh_size >= 64u &&
        rodataSec->sh_offset + rodataSec->sh_size <= elfSize &&
        std::memcmp(elfData + rodataSec->sh_offset, "oat\n", 4) == 0 &&
        oatexecVa >= minExecVaddr && oatexecVa < maxExecVaddr) {
        img.isArtOat = true;
        uint32_t oatDexFilesOff = 0u;
        std::memcpy(&oatDexFilesOff, elfData + rodataSec->sh_offset + 24u, 4);
        uint64_t ciLo = rodataSec->sh_addr + 64u;
        uint64_t ciHi = (oatDexFilesOff >= 64u && oatDexFilesOff <= rodataSec->sh_size)
                            ? (rodataSec->sh_addr + oatDexFilesOff)
                            : (rodataSec->sh_addr + rodataSec->sh_size);
        uint64_t scanLo = (oatexecVa + 16u + 15u) & ~15ULL;
        uint64_t scanHi = (oatlastwordVa > oatexecVa && oatlastwordVa <= maxExecVaddr)
                              ? oatlastwordVa : maxExecRawVaddr;
        std::vector<uint32_t> oatRels;
        for (uint64_t va = scanLo; va + 4u <= scanHi; va += 16u) {
            size_t bOff = static_cast<size_t>(va - minExecVaddr);
            if (bOff < 4u || bOff + 4u > img.execBytes.size()) break;
            uint32_t hdr = 0u, firstInsn = 0u;
            std::memcpy(&hdr, img.execBytes.data() + bOff - 4u, 4);
            std::memcpy(&firstInsn, img.execBytes.data() + bOff, 4);
            if ((hdr & 0xC0000000u) == 0x40000000u && firstInsn != 0u) {
                uint32_t relCi = hdr & 0x3FFFFFFFu;
                if (va > relCi) {
                    uint64_t ciVa = va - relCi;
                    if (ciVa >= ciLo && ciVa < ciHi) {
                        oatRels.push_back(static_cast<uint32_t>(va - minLoadVaddr));
                    }
                }
            }
        }
        for (size_t k = 0; k < oatRels.size(); ++k) {
            uint32_t rel = oatRels[k];
            uint32_t nextRel = (k + 1u < oatRels.size())
                                   ? (oatRels[k + 1u] - 4u)
                                   : static_cast<uint32_t>(scanHi - minLoadVaddr);
            if (nextRel <= rel) continue;
            uint32_t sz = (nextRel - rel) & ~3u;
            if (sz > 16384u) sz = 16384u;
            if (sz < 16u) continue;
            // Skip art_jni_trampoline stubs (contain str x16, [x19, #176] = 0xF9005A70 or
            // ldxr/stlxr + blr without a real compute loop) — they immediately exit to native C!
            size_t bOff = static_cast<size_t>(rel - img.execRelLo);
            bool isJniTramp = false;
            uint32_t nWords = sz >> 2;
            for (uint32_t wi = 0; wi < nWords && wi < 32u; ++wi) {
                uint32_t w = 0u;
                std::memcpy(&w, img.execBytes.data() + bOff + wi * 4u, 4);
                if (w == 0xF9005A70u) { isJniTramp = true; break; }
            }
            if (isJniTramp) continue;
            funcSizes[rel] = sz;
        }
    }

    // 4. Full-library BL imm26 scan to discover any internal leaf functions missing from .eh_frame
    std::set<uint32_t> blTargets;
    if (!img.isArtOat) {
        for (size_t off = 0; off + 4 <= img.execBytes.size(); off += 4) {
            uint32_t raw = 0;
            std::memcpy(&raw, img.execBytes.data() + off, 4);
            if ((raw & 0xFC000000u) == 0x94000000u) {
                int64_t imm26 = static_cast<int64_t>(raw & 0x03FFFFFFu);
                if (imm26 & 0x02000000LL) imm26 |= ~0x03FFFFFFLL;
                uint64_t curRel = img.execRelLo + off;
                int64_t tgt = static_cast<int64_t>(curRel) + (imm26 << 2);
                if (tgt >= static_cast<int64_t>(img.execRelLo) &&
                    tgt < static_cast<int64_t>(img.execRelHi) && (tgt & 3) == 0) {
                    uint32_t tgt32 = static_cast<uint32_t>(tgt);
                    // Ignore PLT stubs themselves
                    if (pltSec && tgt32 >= pltSec->sh_addr - minLoadVaddr &&
                        tgt32 < pltSec->sh_addr - minLoadVaddr + pltSec->sh_size) {
                        continue;
                    }
                    blTargets.insert(tgt32);
                }
            }
        }
    }

    // Collect sorted all start offsets
    std::set<uint32_t> allStarts;
    for (const auto& kv : funcSizes) allStarts.insert(kv.first);
    for (uint32_t t : blTargets) allStarts.insert(t);

    std::vector<uint32_t> starts(allStarts.begin(), allStarts.end());
    img.discoveredFuncs.reserve(starts.size());
    for (size_t idx = 0; idx < starts.size(); ++idx) {
        uint32_t rel = starts[idx];
        if (rel < img.execRelLo || rel >= img.execRelHi) continue;
        uint32_t sz = 0;
        auto sit = funcSizes.find(rel);
        if (sit != funcSizes.end()) {
            sz = sit->second;
        } else {
            uint32_t nextStart = (idx + 1 < starts.size())
                                     ? starts[idx + 1]
                                     : static_cast<uint32_t>(img.execRelHi);
            sz = nextStart - rel;
            if (sz > 4096u) sz = 4096u;
        }
        if (rel + sz > img.execRelHi) sz = static_cast<uint32_t>(img.execRelHi - rel);
        sz &= ~3u;
        if (sz < 4u) continue;
        FuncSliceInput f{};
        f.relOff = rel;
        f.byteSize = sz;
        f.code = img.execBytes.data() + (rel - img.execRelLo);
        auto nit = funcNames.find(rel);
        if (nit != funcNames.end()) f.name = nit->second;
        img.discoveredFuncs.push_back(std::move(f));
    }

    img.ok = true;
    return img;
}

// Shared BL imm26 call-site in-degree counter for static Hot-Chunk 0 ranking
std::unordered_map<uint32_t, uint32_t> countBlInDegrees(
    const uint8_t* codeData, size_t codeSize, uint32_t baseRelOff) {
    std::unordered_map<uint32_t, uint32_t> indeg;
    if (!codeData || codeSize < 4) return indeg;
    const uint64_t endRel = static_cast<uint64_t>(baseRelOff) + codeSize;
    for (size_t off = 0; off + 4 <= codeSize; off += 4) {
        uint32_t raw = 0;
        std::memcpy(&raw, codeData + off, 4);
        if ((raw & 0xFC000000u) == 0x94000000u) {
            int64_t imm26 = static_cast<int64_t>(raw & 0x03FFFFFFu);
            if (imm26 & 0x02000000LL) imm26 |= ~0x03FFFFFFLL;
            int64_t tgt = static_cast<int64_t>(baseRelOff + off) + (imm26 << 2);
            if (tgt >= static_cast<int64_t>(baseRelOff) &&
                tgt < static_cast<int64_t>(endRel) && (tgt & 3) == 0) {
                indeg[static_cast<uint32_t>(tgt)]++;
            }
        }
    }
    return indeg;
}

// Partition functions into Hot-Chunk 0 (runtime .hotprof + static BL in-degree Top-N)
// followed by address-sorted Chunks 1..K for spatial locality!
void compilePartitionedChunksWithHotChunk0(
    std::vector<FuncSliceInput>& allFuncs,
    const std::unordered_map<uint32_t, uint32_t>& blInDegree,
    const std::unordered_map<uint32_t, AotLeafLibcKind>& pltMap,
    const WasmAotCompileOptions& opts,
    AotLibraryResult& res) {
    std::sort(allFuncs.begin(), allFuncs.end(),
              [](const FuncSliceInput& a, const FuncSliceInput& b) { return a.relOff < b.relOff; });
    res.discoveredFuncs = static_cast<uint32_t>(allFuncs.size());

    // Build fast lookup from relOff -> index
    std::unordered_set<uint32_t> runtimeHotSet(opts.hotFuncRelOffs.begin(), opts.hotFuncRelOffs.end());

    // Optional large-library leaf-stub pruning (e.g. IL2CPP 200k-500k functions where ~60% are tiny
    // straight-line getters that execute ~25x faster in in-process MT-SB than over SPSC RPC).
    auto hasLoopOrHeavySimd = [](const uint8_t* code, uint32_t byteSize) -> bool {
        if (!code || byteSize < 16u) return false;
        uint32_t n = std::min<uint32_t>(byteSize >> 2, 2048u);
        uint32_t simdCnt = 0u;
        for (uint32_t k = 0; k < n; ++k) {
            uint32_t w = 0;
            std::memcpy(&w, code + k * 4u, sizeof(w));
            if ((w & 0xFC000000u) == 0x14000000u && (w & 0x02000000u) != 0u) return true; // backward B
            if (((w & 0xFF000010u) == 0x54000000u || (w & 0x7E000000u) == 0x34000000u) &&
                (w & 0x00800000u) != 0u) return true; // backward B.cc / CBZ / CBNZ
            if ((w & 0x7E000000u) == 0x36000000u && (w & 0x00040000u) != 0u) return true; // backward TBZ / TBNZ
            if ((w & 0x0E000000u) == 0x0E000000u && ++simdCnt >= 8u) return true;
        }
        return false;
    };
    std::vector<FuncSliceInput> workFuncs;
    if (opts.minFuncBytesForLargeLib > 0u && allFuncs.size() > 160000u) {
        // Mega-lib (e.g. 300 MiB unstripped libil2cpp.so): keep all profiled hot functions,
        // all loop/SIMD kernels >= minFuncBytesForLargeLib, and all substantial functions >= 192B.
        const uint32_t megaMinBytes = std::max<uint32_t>(opts.minFuncBytesForLargeLib, 192u);
        workFuncs.reserve(allFuncs.size() / 3u + 1024u);
        for (auto& f : allFuncs) {
            if (f.byteSize >= megaMinBytes ||
                runtimeHotSet.count(f.relOff) ||
                (f.byteSize >= opts.minFuncBytesForLargeLib && hasLoopOrHeavySimd(f.code, f.byteSize))) {
                workFuncs.push_back(std::move(f));
            }
        }
    } else if (opts.minFuncBytesForLargeLib > 0u && allFuncs.size() > 65536u) {
        workFuncs.reserve(allFuncs.size() / 2u + 1024u);
        for (auto& f : allFuncs) {
            if (f.byteSize >= opts.minFuncBytesForLargeLib || runtimeHotSet.count(f.relOff)) {
                workFuncs.push_back(std::move(f));
            }
        }
    } else {
        workFuncs = std::move(allFuncs);
    }

    const uint32_t perChunk = std::clamp<uint32_t>(opts.maxFuncsPerChunk, 16u, 512u);
    uint32_t chunkId = 0;

    auto emitChunk = [&](const std::vector<FuncSliceInput>& slice) {
        if (slice.empty()) return;
        if (opts.maxChunks > 0 && chunkId >= opts.maxChunks) return;
        AotChunkResult ch = compileChunkToWasm(chunkId, res.soSha256Hex, slice, pltMap, opts);
        if (ch.funcCount > 0 && !ch.wasmBytes.empty()) {
            res.compiledFuncs += ch.funcCount;
            res.totalFlags += ch.flagsTotal;
            res.eliminatedFlags += ch.flagsEliminated;
            res.totalSimdInsns += ch.simdInsns;
            res.totalAtomicInsns += ch.atomicInsns;
            res.totalIntraCalls += ch.intraDirectCalls;
            res.totalInlineLibc += ch.inlineLibcCalls;
            res.chunks.push_back(std::move(ch));
            ++chunkId;
        }
    };

    std::vector<uint8_t> taken(workFuncs.size(), 0u);

    // Hot-Chunk 0: aggregate up to hotChunkMaxFuncs hottest functions into a single lightweight
    // Wasm module so cold container start deserializes 1 chunk (~150ms) and hits full speed!
    if (opts.hotChunkMaxFuncs > 0u && workFuncs.size() > perChunk) {
        const uint32_t hotCap = std::clamp<uint32_t>(opts.hotChunkMaxFuncs, 16u, 512u);
        const uint32_t hotByteCap = (opts.maxChunkArm64Bytes > 0u) ? (opts.maxChunkArm64Bytes * 2u) : (384u * 1024u);
        std::unordered_map<uint32_t, size_t> relToIdx;
        relToIdx.reserve(workFuncs.size() * 2u);
        for (size_t i = 0; i < workFuncs.size(); ++i) relToIdx[workFuncs[i].relOff] = i;

        std::vector<FuncSliceInput> hotSlice;
        hotSlice.reserve(hotCap);
        uint32_t hotBytes = 0u;

        // Priority 1: Runtime-profiled hot relOffs (.hotprof) in hit-count priority order
        for (uint32_t r : opts.hotFuncRelOffs) {
            if (hotSlice.size() >= hotCap || hotBytes >= hotByteCap) break;
            auto it = relToIdx.find(r);
            if (it != relToIdx.end() && !taken[it->second]) {
                taken[it->second] = 1u;
                hotBytes += workFuncs[it->second].byteSize;
                hotSlice.push_back(workFuncs[it->second]);
            }
        }

        // Priority 2: Static call-graph BL in-degree ranking (substantive funcs >= 64B)
        if (hotSlice.size() < hotCap && hotBytes < hotByteCap && !blInDegree.empty()) {
            std::vector<std::pair<uint32_t, size_t>> ranked;
            ranked.reserve(std::min<size_t>(blInDegree.size(), workFuncs.size()));
            for (size_t i = 0; i < workFuncs.size(); ++i) {
                if (taken[i] || workFuncs[i].byteSize < 64u) continue;
                auto it = blInDegree.find(workFuncs[i].relOff);
                if (it != blInDegree.end() && it->second >= 2u) {
                    ranked.emplace_back(it->second, i);
                }
            }
            const size_t need = hotCap - hotSlice.size();
            if (ranked.size() > need) {
                std::partial_sort(ranked.begin(), ranked.begin() + need, ranked.end(),
                                  [](const auto& a, const auto& b) {
                                      if (a.first != b.first) return a.first > b.first;
                                      return a.second < b.second;
                                  });
                ranked.resize(need);
            } else {
                std::sort(ranked.begin(), ranked.end(),
                          [](const auto& a, const auto& b) {
                              if (a.first != b.first) return a.first > b.first;
                              return a.second < b.second;
                          });
            }
            for (const auto& pr : ranked) {
                if (hotSlice.size() >= hotCap) break;
                if (!hotSlice.empty() && hotBytes + workFuncs[pr.second].byteSize > hotByteCap) continue;
                taken[pr.second] = 1u;
                hotBytes += workFuncs[pr.second].byteSize;
                hotSlice.push_back(workFuncs[pr.second]);
            }
        }

        if (!hotSlice.empty()) {
            std::sort(hotSlice.begin(), hotSlice.end(),
                      [](const FuncSliceInput& a, const FuncSliceInput& b) { return a.relOff < b.relOff; });
            emitChunk(hotSlice);
        }
    }

    // Remaining chunks (1..K) in ascending relOff order with ARM64 byte budget cap to prevent
    // oversized >32 MiB Wasm chunks and guarantee fast <80ms per-chunk V8 deserialization.
    std::vector<FuncSliceInput> curSlice;
    curSlice.reserve(perChunk);
    uint32_t curBytes = 0u;
    const uint32_t byteCap = opts.maxChunkArm64Bytes;
    for (size_t i = 0; i < workFuncs.size(); ++i) {
        if (taken[i]) continue;
        if (!curSlice.empty() &&
            (curSlice.size() >= perChunk ||
             (byteCap > 0u && curBytes + workFuncs[i].byteSize > byteCap))) {
            if (opts.maxChunks > 0 && chunkId >= opts.maxChunks) break;
            emitChunk(curSlice);
            curSlice.clear();
            curBytes = 0u;
        }
        curSlice.push_back(workFuncs[i]);
        curBytes += workFuncs[i].byteSize;
    }
    if (!curSlice.empty() && (opts.maxChunks == 0 || chunkId < opts.maxChunks)) {
        emitChunk(curSlice);
    }

    res.skippedFuncs = (res.discoveredFuncs >= res.compiledFuncs)
                           ? (res.discoveredFuncs - res.compiledFuncs) : 0u;
    res.ok = !res.chunks.empty();
}

} // namespace

// =============================================================================
// Public API Implementations
// =============================================================================

bool extractInMemoryElfFuncRanges(const uint8_t* elfMemBase,
                                  size_t elfMemSpan,
                                  uint32_t execRelLo,
                                  uint32_t execRelHi,
                                  std::vector<std::pair<uint32_t, uint32_t>>& outFuncRanges) {
    outFuncRanges.clear();
    if (!elfMemBase || elfMemSpan < sizeof(Elf64_Ehdr) || execRelHi <= execRelLo) return false;

    Elf64_Ehdr eh{};
    std::memcpy(&eh, elfMemBase, sizeof(eh));
    if (std::memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 ||
        eh.e_ident[EI_CLASS] != ELFCLASS64 ||
        eh.e_ident[EI_DATA] != ELFDATA2LSB ||
        eh.e_machine != EM_AARCH64) {
        return false;
    }
    if (eh.e_phoff == 0 || eh.e_phnum == 0 || eh.e_phentsize < sizeof(Elf64_Phdr) ||
        eh.e_phoff + static_cast<uint64_t>(eh.e_phnum) * eh.e_phentsize > elfMemSpan) {
        return false;
    }

    constexpr uint32_t kPtGnuEhFrame = 0x6474e550u;
    uint64_t minLoadVaddr = UINT64_MAX;
    Elf64_Phdr ehFrameHdrPh{};
    bool hasEhFrameHdr = false;
    std::vector<Elf64_Phdr> loadPhdrs;
    for (uint16_t i = 0; i < eh.e_phnum; ++i) {
        Elf64_Phdr ph{};
        std::memcpy(&ph, elfMemBase + eh.e_phoff + static_cast<size_t>(i) * eh.e_phentsize, sizeof(ph));
        if (ph.p_type == PT_LOAD) {
            if ((ph.p_vaddr & ~0xFFFULL) < minLoadVaddr) minLoadVaddr = ph.p_vaddr & ~0xFFFULL;
            loadPhdrs.push_back(ph);
        } else if (ph.p_type == kPtGnuEhFrame && ph.p_memsz >= 12u) {
            ehFrameHdrPh = ph;
            hasEhFrameHdr = true;
        }
    }
    if (!hasEhFrameHdr || minLoadVaddr == UINT64_MAX) return false;

    // Validate .eh_frame_hdr lies within mapped memory span
    if (ehFrameHdrPh.p_vaddr < minLoadVaddr) return false;
    uint64_t hdrRel = ehFrameHdrPh.p_vaddr - minLoadVaddr;
    if (hdrRel + 12u > elfMemSpan) return false;
    size_t hdrAvail = std::min<size_t>(static_cast<size_t>(ehFrameHdrPh.p_memsz),
                                       elfMemSpan - static_cast<size_t>(hdrRel));
    const uint8_t* hdrPtr = elfMemBase + hdrRel;
    if (hdrPtr[0] != 1u) return false; // .eh_frame_hdr version must be 1

    uint8_t ehFramePtrEnc = hdrPtr[1];
    uint8_t fdeCountEnc = hdrPtr[2];
    uint8_t tableEnc = hdrPtr[3];
    const uint8_t* p = hdrPtr + 4;
    const uint8_t* hdrEnd = hdrPtr + hdrAvail;

    uint64_t ehFrameVaddr = 0;
    if (!readEhEncodedPtr(ehFramePtrEnc, p, hdrEnd, ehFrameHdrPh.p_vaddr + 4u,
                          ehFrameVaddr, p, ehFrameHdrPh.p_vaddr)) {
        return false;
    }
    uint64_t fdeCount = 0;
    if (fdeCountEnc != 0xFFu) {
        (void)readEhEncodedPtr(fdeCountEnc, p, hdrEnd,
                               ehFrameHdrPh.p_vaddr + static_cast<uint64_t>(p - hdrPtr),
                               fdeCount, p, ehFrameHdrPh.p_vaddr);
    }

    std::unordered_map<uint32_t, uint32_t> funcSizes;

    // Find enclosing PT_LOAD for .eh_frame and parse all CIE/FDE records (exact byte sizes!)
    if (ehFrameVaddr >= minLoadVaddr) {
        uint64_t ehRel = ehFrameVaddr - minLoadVaddr;
        uint64_t segEndRel = 0;
        for (const auto& lp : loadPhdrs) {
            if (ehFrameVaddr >= lp.p_vaddr && ehFrameVaddr < lp.p_vaddr + lp.p_memsz) {
                segEndRel = (lp.p_vaddr + lp.p_memsz) - minLoadVaddr;
                break;
            }
        }
        if (segEndRel == 0 || segEndRel > elfMemSpan) segEndRel = elfMemSpan;
        if (ehRel < segEndRel) {
            parseEhFrameFdes(elfMemBase + ehRel, static_cast<size_t>(segEndRel - ehRel),
                             ehFrameVaddr, minLoadVaddr, funcSizes);
        }
    }

    // Cross-check / augment via .eh_frame_hdr sorted search table (captures entries even if
    // .eh_frame has a terminator hole between linker input sections!)
    if (fdeCount > 0 && fdeCount <= 2000000u && tableEnc == 0x3Bu /* DW_EH_PE_datarel|sdata4 */) {
        size_t tableBytes = static_cast<size_t>(fdeCount) * 8u;
        if (p + tableBytes <= hdrEnd) {
            std::vector<uint32_t> hdrStarts;
            hdrStarts.reserve(static_cast<size_t>(fdeCount));
            for (uint64_t i = 0; i < fdeCount; ++i) {
                int32_t relLoc = 0;
                std::memcpy(&relLoc, p + i * 8u, 4);
                int64_t vaddr = static_cast<int64_t>(ehFrameHdrPh.p_vaddr) + relLoc;
                if (vaddr >= static_cast<int64_t>(minLoadVaddr)) {
                    uint64_t rel = static_cast<uint64_t>(vaddr) - minLoadVaddr;
                    if (rel >= execRelLo && rel < execRelHi && (rel & 3u) == 0u) {
                        hdrStarts.push_back(static_cast<uint32_t>(rel));
                    }
                }
            }
            for (size_t i = 0; i < hdrStarts.size(); ++i) {
                uint32_t rel = hdrStarts[i];
                if (funcSizes.find(rel) != funcSizes.end()) continue;
                uint32_t nxt = (i + 1 < hdrStarts.size()) ? hdrStarts[i + 1] : execRelHi;
                uint32_t sz = std::min<uint32_t>(nxt - rel, 16384u) & ~3u;
                if (sz >= 4u) funcSizes[rel] = sz;
            }
        }
    }

    outFuncRanges.reserve(funcSizes.size());
    for (const auto& kv : funcSizes) {
        uint32_t rel = kv.first;
        uint32_t sz = kv.second & ~3u;
        if (rel < execRelLo || rel >= execRelHi || sz < 4u) continue;
        if (rel + sz > execRelHi) sz = (execRelHi - rel) & ~3u;
        if (sz >= 4u) outFuncRanges.emplace_back(rel, sz);
    }
    std::sort(outFuncRanges.begin(), outFuncRanges.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    return !outFuncRanges.empty();
}

std::string computeElfContentSha256(const uint8_t* elfData, size_t elfSize) {
    ElfExecImage img = parseArm64Elf(elfData, elfSize);
    if (img.ok) return img.soSha256Hex;
    return hashExecSegmentFast(elfData, elfSize);
}

AotLibraryResult compileElfToPicWasmChunks(const uint8_t* elfData,
                                           size_t elfSize,
                                           const WasmAotCompileOptions& opts) {
    AotLibraryResult res{};
    ElfExecImage img = parseArm64Elf(elfData, elfSize);
    if (!img.ok) {
        res.error = img.error;
        return res;
    }

    res.soSha256Hex = img.soSha256Hex;
    res.execRangeLo = img.execRelLo;
    res.execRangeHi = img.execRelHi;
    res.pltResolved = static_cast<uint32_t>(img.pltMap.size());

    WasmAotCompileOptions localOpts = opts;
    localOpts.isArtOat = img.isArtOat;
    auto blInDegree = countBlInDegrees(
        img.execBytes.data(), img.execBytes.size(), static_cast<uint32_t>(img.execRelLo));
    compilePartitionedChunksWithHotChunk0(img.discoveredFuncs, blInDegree, img.pltMap, localOpts, res);
    if (!res.ok) res.error = "No compilable functions found in ELF";
    return res;
}

AotLibraryResult compileRawCodeToPicWasmChunks(
    const uint8_t* codeData,
    size_t codeSize,
    uint32_t baseRelOff,
    const std::vector<std::pair<uint32_t, uint32_t>>& funcRanges,
    const std::unordered_map<uint32_t, AotLeafLibcKind>& pltMap,
    const WasmAotCompileOptions& opts) {
    AotLibraryResult res{};
    if (!codeData || codeSize < 4) {
        res.error = "Raw code buffer too small";
        return res;
    }

    res.soSha256Hex = hashExecSegmentFast(codeData, codeSize);
    res.execRangeLo = baseRelOff;
    res.execRangeHi = baseRelOff + codeSize;
    res.pltResolved = static_cast<uint32_t>(pltMap.size());

    // Single-pass BL imm26 scan: discovers internal leaf functions AND computes call-site in-degree
    auto blInDegree = countBlInDegrees(codeData, codeSize, baseRelOff);

    std::unordered_map<uint32_t, uint32_t> exactSizes;
    exactSizes.reserve(funcRanges.size() + blInDegree.size());
    std::set<uint32_t> allStarts;
    if (!funcRanges.empty()) {
        for (const auto& pr : funcRanges) {
            uint32_t rel = pr.first;
            uint32_t sz = pr.second & ~3u;
            if (rel < baseRelOff || sz < 4u) continue;
            size_t off = rel - baseRelOff;
            if (off + sz > codeSize) sz = static_cast<uint32_t>(codeSize - off) & ~3u;
            if (sz < 4u) continue;
            auto it = exactSizes.find(rel);
            if (it == exactSizes.end() || sz > it->second) exactSizes[rel] = sz;
            allStarts.insert(rel);
        }
        // Augment .eh_frame table with any internal BL targets missing from .eh_frame (leaf helpers)
        for (const auto& kv : blInDegree) {
            allStarts.insert(kv.first);
        }
    } else {
        allStarts.insert(baseRelOff);
        for (const auto& kv : blInDegree) {
            allStarts.insert(kv.first);
        }
    }

    std::vector<uint32_t> svec(allStarts.begin(), allStarts.end());
    std::vector<FuncSliceInput> allFuncs;
    allFuncs.reserve(svec.size());
    const uint32_t endRel = static_cast<uint32_t>(baseRelOff + codeSize);
    for (size_t i = 0; i < svec.size(); ++i) {
        uint32_t rel = svec[i];
        if (rel < baseRelOff || rel >= endRel) continue;
        uint32_t sz = 0;
        auto sit = exactSizes.find(rel);
        if (sit != exactSizes.end()) {
            sz = sit->second;
        } else {
            uint32_t next = (i + 1 < svec.size()) ? svec[i + 1] : endRel;
            sz = std::min<uint32_t>(next - rel, opts.maxInsnsPerFunc * 4u) & ~3u;
        }
        if (rel + sz > endRel) sz = (endRel - rel) & ~3u;
        if (sz >= 4u) allFuncs.push_back({rel, sz, codeData + (rel - baseRelOff), ""});
    }

    compilePartitionedChunksWithHotChunk0(allFuncs, blInDegree, pltMap, opts, res);
    if (!res.ok) res.error = "No compilable functions in raw code buffer";
    return res;
}

// =============================================================================
// Compact Binary .aotmeta Serialization (< 1 ms startup mounting!)
// =============================================================================
namespace {
constexpr uint8_t kAotMetaMagic[8] = {'S', 'V', 'A', 'M', 'E', 'T', 'A', '1'};
void appendU32(std::vector<uint8_t>& out, uint32_t v) {
    uint8_t b[4]; std::memcpy(b, &v, 4); out.insert(out.end(), b, b + 4);
}
void appendU64(std::vector<uint8_t>& out, uint64_t v) {
    uint8_t b[8]; std::memcpy(b, &v, 8); out.insert(out.end(), b, b + 8);
}
bool readU32(const uint8_t* p, size_t len, size_t& off, uint32_t& v) {
    if (off + 4 > len) return false;
    std::memcpy(&v, p + off, 4); off += 4; return true;
}
bool readU64(const uint8_t* p, size_t len, size_t& off, uint64_t& v) {
    if (off + 8 > len) return false;
    std::memcpy(&v, p + off, 8); off += 8; return true;
}
} // namespace

std::vector<uint8_t> serializeAotLibraryMeta(const AotLibraryResult& lib) {
    std::vector<uint8_t> out;
    out.insert(out.end(), kAotMetaMagic, kAotMetaMagic + 8);
    appendU32(out, kWasmAotCompilerAbiVersion);
    // 64-byte ASCII soSha256Hex
    char hashBuf[64]{};
    std::memcpy(hashBuf, lib.soSha256Hex.data(), std::min<size_t>(lib.soSha256Hex.size(), 64));
    out.insert(out.end(), reinterpret_cast<uint8_t*>(hashBuf), reinterpret_cast<uint8_t*>(hashBuf) + 64);
    appendU64(out, lib.execRangeLo);
    appendU64(out, lib.execRangeHi);
    appendU32(out, static_cast<uint32_t>(lib.chunks.size()));

    std::vector<AotLibraryMeta::FuncEntry> funcs;
    for (const auto& ch : lib.chunks) {
        appendU32(out, ch.chunkId);
        char keyBuf[64]{};
        std::memcpy(keyBuf, ch.cacheKeyHex.data(), std::min<size_t>(ch.cacheKeyHex.size(), 64));
        out.insert(out.end(), reinterpret_cast<uint8_t*>(keyBuf), reinterpret_cast<uint8_t*>(keyBuf) + 64);
        appendU32(out, static_cast<uint32_t>(ch.wasmBytes.size()));
        appendU32(out, ch.funcCount);
        for (const auto& f : ch.funcs) {
            funcs.push_back({f.relOff, f.byteSize, ch.chunkId, f.tableIdx});
        }
    }
    std::sort(funcs.begin(), funcs.end(),
              [](const AotLibraryMeta::FuncEntry& a, const AotLibraryMeta::FuncEntry& b) {
                  return a.relOff < b.relOff;
              });
    appendU32(out, static_cast<uint32_t>(funcs.size()));
    for (const auto& f : funcs) {
        appendU32(out, f.relOff);
        appendU32(out, f.byteSize);
        appendU32(out, f.chunkId);
        appendU32(out, f.tableIdx);
    }
    return out;
}

bool deserializeAotLibraryMeta(const uint8_t* data, size_t len, AotLibraryMeta& out) {
    out = {};
    if (!data || len < 96 || std::memcmp(data, kAotMetaMagic, 8) != 0) return false;
    size_t off = 8;
    if (!readU32(data, len, off, out.abiVersion)) return false;
    if (out.abiVersion != kWasmAotCompilerAbiVersion) return false;
    if (off + 64 > len) return false;
    out.soSha256Hex.assign(reinterpret_cast<const char*>(data + off), 64);
    off += 64;
    if (!readU64(data, len, off, out.execRangeLo)) return false;
    if (!readU64(data, len, off, out.execRangeHi)) return false;
    uint32_t nChunks = 0;
    if (!readU32(data, len, off, nChunks) || nChunks > 65536u) return false;
    out.chunks.reserve(nChunks);
    for (uint32_t i = 0; i < nChunks; ++i) {
        AotLibraryMeta::ChunkMeta cm{};
        if (!readU32(data, len, off, cm.chunkId)) return false;
        if (off + 64 > len) return false;
        cm.cacheKeyHex.assign(reinterpret_cast<const char*>(data + off), 64);
        off += 64;
        if (!readU32(data, len, off, cm.wasmSize)) return false;
        if (!readU32(data, len, off, cm.funcCount)) return false;
        out.chunks.push_back(std::move(cm));
    }
    uint32_t nFuncs = 0;
    if (!readU32(data, len, off, nFuncs) || nFuncs > 2000000u) return false;
    if (off + static_cast<size_t>(nFuncs) * 16u > len) return false;
    out.funcs.reserve(nFuncs);
    for (uint32_t i = 0; i < nFuncs; ++i) {
        AotLibraryMeta::FuncEntry fe{};
        readU32(data, len, off, fe.relOff);
        readU32(data, len, off, fe.byteSize);
        readU32(data, len, off, fe.chunkId);
        readU32(data, len, off, fe.tableIdx);
        out.funcs.push_back(fe);
    }
    return true;
}

} // namespace arm64_jit
