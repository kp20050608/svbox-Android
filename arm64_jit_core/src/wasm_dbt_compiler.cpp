/* SPDX-License-Identifier: MIT */
#include "arm64_jit_core/wasm_dbt_compiler.h"
#include "arm64_jit_core/arm64_decoder.h"

#include <algorithm>
#include <climits>
#include <cstring>
#include <unordered_map>

namespace arm64_jit {

namespace {

struct WasmBuf {
    std::vector<uint8_t> b;

    void u8(uint8_t v) { b.push_back(v); }
    void u32(uint32_t v) {
        do {
            uint8_t c = v & 0x7Fu;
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

    // Memory 1 (register file, memidx=1)
    void loadMem1I64(uint32_t off) { u8(0x29); u8(0x43); u8(0x01); u32(off); }
    void storeMem1I64(uint32_t off) { u8(0x37); u8(0x43); u8(0x01); u32(off); }
    void loadMem1I32(uint32_t off) { u8(0x28); u8(0x42); u8(0x01); u32(off); }
    void storeMem1I32(uint32_t off) { u8(0x36); u8(0x42); u8(0x01); u32(off); }
};

struct RegAllocator {
    // Locals layout in function:
    //   0: param arenaBaseLo (i32)
    //   1: param arenaBaseHi (i32)
    //   2: param arenaSize   (i32)
    //   3: bbIdx             (i32)
    //   4: budget            (i32)
    //   5: nzcv              (i32)  -- cached Guest NZCV
    //   6: tmpI32            (i32)
    //   7: tmpA              (i64)
    //   8: tmpB              (i64)
    //   9: tmpR              (i64)
    //  10: arenaBase         (i64)
    //  11..42: x[0..30] (31 x i64) + sp (1 x i64)
    static constexpr uint32_t kLocBbIdx     = 3;
    static constexpr uint32_t kLocBudget    = 4;
    static constexpr uint32_t kLocNzcv      = 5;
    static constexpr uint32_t kLocA         = 7;
    static constexpr uint32_t kLocB         = 8;
    static constexpr uint32_t kLocR         = 9;
    static constexpr uint32_t kLocArenaBase = 10;
    static constexpr uint32_t kLocRegBase   = 11; // 11..41 = X0..X30, 42 = SP

    static uint32_t xLocal(uint8_t r) { return kLocRegBase + r; }
    static uint32_t spLocal() { return kLocRegBase + 31u; }
};

static inline void emitGetX(WasmBuf& c, uint8_t reg, bool useSp) {
    if (reg == 31) {
        if (useSp) c.localGet(RegAllocator::spLocal());
        else c.i64Const(0);
        return;
    }
    c.localGet(RegAllocator::xLocal(reg));
}

static inline void emitSetXFromTop(WasmBuf& c, uint8_t reg, bool is64, bool useSp) {
    if (reg == 31 && !useSp) {
        c.u8(0x1A); // drop
        return;
    }
    if (!is64 && reg != 31) {
        c.i64Const(0xFFFFFFFFLL);
        c.u8(0x83); // i64.and
    }
    if (reg == 31) c.localSet(RegAllocator::spLocal());
    else c.localSet(RegAllocator::xLocal(reg));
}

static void emitSetLogicFlags(WasmBuf& c, bool is64, uint32_t locR) {
    // N = sign bit, Z = (r == 0), C = 0, V = 0
    c.localGet(locR);
    if (!is64) { c.i64Const(0xFFFFFFFFLL); c.u8(0x83); }
    c.i64Const(is64 ? 63 : 31);
    c.u8(0x88); // i64.shr_u
    c.u8(0xA7); // i32.wrap_i64
    c.i32Const(31);
    c.u8(0x74); // i32.shl -> N

    c.localGet(locR);
    if (!is64) { c.i64Const(0xFFFFFFFFLL); c.u8(0x83); }
    c.u8(0x50); // i64.eqz
    c.i32Const(30);
    c.u8(0x74); // i32.shl -> Z

    c.u8(0x72); // i32.or
    c.localSet(RegAllocator::kLocNzcv);
}

static void emitSetAddFlags(WasmBuf& c, bool is64, uint32_t locA, uint32_t locB, uint32_t locR) {
    if (!is64) {
        c.localGet(locA); c.i64Const(0xFFFFFFFFLL); c.u8(0x83); c.localSet(locA);
        c.localGet(locB); c.i64Const(0xFFFFFFFFLL); c.u8(0x83); c.localSet(locB);
        c.localGet(locR); c.i64Const(0xFFFFFFFFLL); c.u8(0x83); c.localSet(locR);
    }
    const int signShift = is64 ? 63 : 31;
    // N
    c.localGet(locR); c.i64Const(signShift); c.u8(0x88); c.u8(0xA7); c.i32Const(31); c.u8(0x74);
    // Z
    c.localGet(locR); c.u8(0x50); c.i32Const(30); c.u8(0x74); c.u8(0x72);
    // C: (r < a) unsigned
    if (!is64) {
        c.localGet(locA); c.localGet(locB); c.u8(0x7C);
        c.i64Const(32); c.u8(0x88); c.u8(0xA7);
        c.i32Const(1); c.u8(0x71);
    } else {
        c.localGet(locR); c.localGet(locA); c.u8(0x54); // i64.lt_u
    }
    c.i32Const(29); c.u8(0x74); c.u8(0x72);
    // V: (((a ^ r) & (b ^ r)) >> signShift) & 1
    c.localGet(locA); c.localGet(locR); c.u8(0x85);
    c.localGet(locB); c.localGet(locR); c.u8(0x85);
    c.u8(0x83);
    c.i64Const(signShift); c.u8(0x88); c.u8(0xA7);
    c.i32Const(1); c.u8(0x71);
    c.i32Const(28); c.u8(0x74); c.u8(0x72);
    c.localSet(RegAllocator::kLocNzcv);
}

static void emitSetSubFlags(WasmBuf& c, bool is64, uint32_t locA, uint32_t locB, uint32_t locR) {
    if (!is64) {
        c.localGet(locA); c.i64Const(0xFFFFFFFFLL); c.u8(0x83); c.localSet(locA);
        c.localGet(locB); c.i64Const(0xFFFFFFFFLL); c.u8(0x83); c.localSet(locB);
        c.localGet(locR); c.i64Const(0xFFFFFFFFLL); c.u8(0x83); c.localSet(locR);
    }
    const int signShift = is64 ? 63 : 31;
    // N
    c.localGet(locR); c.i64Const(signShift); c.u8(0x88); c.u8(0xA7); c.i32Const(31); c.u8(0x74);
    // Z
    c.localGet(locR); c.u8(0x50); c.i32Const(30); c.u8(0x74); c.u8(0x72);
    // C: (a >= b) unsigned (ARM64 SUB carry = NOT borrow)
    c.localGet(locA); c.localGet(locB); c.u8(0x5A); // i64.ge_u
    c.i32Const(29); c.u8(0x74); c.u8(0x72);
    // V: (((a ^ b) & (a ^ r)) >> signShift) & 1
    c.localGet(locA); c.localGet(locB); c.u8(0x85);
    c.localGet(locA); c.localGet(locR); c.u8(0x85);
    c.u8(0x83);
    c.i64Const(signShift); c.u8(0x88); c.u8(0xA7);
    c.i32Const(1); c.u8(0x71);
    c.i32Const(28); c.u8(0x74); c.u8(0x72);
    c.localSet(RegAllocator::kLocNzcv);
}

static void emitCondCheck(WasmBuf& c, uint8_t cond) {
    const uint32_t locNzcv = RegAllocator::kLocNzcv;
    const uint8_t base = cond & 0xEu;
    if (base == 0xEu) {
        c.i32Const(1);
        return;
    }
    switch (base) {
        case 0x0u: // Z
            c.localGet(locNzcv); c.i32Const(30); c.u8(0x76); c.i32Const(1); c.u8(0x71);
            break;
        case 0x2u: // C
            c.localGet(locNzcv); c.i32Const(29); c.u8(0x76); c.i32Const(1); c.u8(0x71);
            break;
        case 0x4u: // N
            c.localGet(locNzcv); c.i32Const(31); c.u8(0x76); c.i32Const(1); c.u8(0x71);
            break;
        case 0x6u: // V
            c.localGet(locNzcv); c.i32Const(28); c.u8(0x76); c.i32Const(1); c.u8(0x71);
            break;
        case 0x8u: // HI: C && !Z
            c.localGet(locNzcv); c.i32Const(29); c.u8(0x76); c.i32Const(1); c.u8(0x71);
            c.localGet(locNzcv); c.i32Const(30); c.u8(0x76); c.i32Const(1); c.u8(0x71); c.u8(0x45);
            c.u8(0x71);
            break;
        case 0xAu: // GE: N == V
            c.localGet(locNzcv); c.i32Const(31); c.u8(0x76); c.i32Const(1); c.u8(0x71);
            c.localGet(locNzcv); c.i32Const(28); c.u8(0x76); c.i32Const(1); c.u8(0x71);
            c.u8(0x46);
            break;
        case 0xCu: // GT: !Z && (N == V)
            c.localGet(locNzcv); c.i32Const(30); c.u8(0x76); c.i32Const(1); c.u8(0x71); c.u8(0x45);
            c.localGet(locNzcv); c.i32Const(31); c.u8(0x76); c.i32Const(1); c.u8(0x71);
            c.localGet(locNzcv); c.i32Const(28); c.u8(0x76); c.i32Const(1); c.u8(0x71);
            c.u8(0x46);
            c.u8(0x71);
            break;
    }
    if (cond & 1u) {
        c.u8(0x45); // i32.eqz (invert)
    }
}

static void emitShiftVal(WasmBuf& c, bool is64, uint8_t shiftType, uint8_t shiftAmt) {
    if (!is64) {
        c.i64Const(0xFFFFFFFFLL);
        c.u8(0x83);
    }
    if (shiftAmt == 0) return;
    if (shiftType == 0) { // LSL
        c.i64Const(shiftAmt);
        c.u8(0x86);
        if (!is64) { c.i64Const(0xFFFFFFFFLL); c.u8(0x83); }
    } else if (shiftType == 1) { // LSR
        c.i64Const(shiftAmt);
        c.u8(0x88);
    } else if (shiftType == 2) { // ASR
        if (!is64) {
            c.i64Const(32); c.u8(0x86);
            c.i64Const(32 + shiftAmt); c.u8(0x87);
            c.i64Const(0xFFFFFFFFLL); c.u8(0x83);
        } else {
            c.i64Const(shiftAmt); c.u8(0x87);
        }
    } else { // ROR
        if (!is64) {
            c.u8(0xA7);
            c.i32Const(shiftAmt);
            c.u8(0x78); // i32.rotr
            c.u8(0xAD); // i64.extend_i32_u
        } else {
            c.i64Const(shiftAmt);
            c.u8(0x8A); // i64.rotr
        }
    }
}

static void emitExtendVal(WasmBuf& c, uint8_t extType, uint8_t shiftAmt) {
    switch (extType) {
        case 0: c.i64Const(0xFFLL); c.u8(0x83); break;                  // UXTB
        case 1: c.i64Const(0xFFFFLL); c.u8(0x83); break;                // UXTH
        case 2: c.i64Const(0xFFFFFFFFLL); c.u8(0x83); break;            // UXTW
        case 3: break;                                                   // UXTX
        case 4: c.i64Const(56); c.u8(0x86); c.i64Const(56); c.u8(0x87); break; // SXTB
        case 5: c.i64Const(48); c.u8(0x86); c.i64Const(48); c.u8(0x87); break; // SXTH
        case 6: c.i64Const(32); c.u8(0x86); c.i64Const(32); c.u8(0x87); break; // SXTW
        case 7: break;                                                   // SXTX
    }
    if (shiftAmt > 0) {
        c.i64Const(shiftAmt);
        c.u8(0x86); // i64.shl
    }
}

static void emitFlushRegs(WasmBuf& c, const WasmDbtCompileOptions& opts,
                          uint32_t writtenMask, bool writtenSp, bool writtenNzcv) {
    for (uint32_t r = 0; r < 31; ++r) {
        if (writtenMask & (1u << r)) {
            c.i32Const(0);
            c.localGet(RegAllocator::xLocal(static_cast<uint8_t>(r)));
            c.storeMem1I64(opts.regXOff + r * 8u);
        }
    }
    if (writtenSp) {
        c.i32Const(0);
        c.localGet(RegAllocator::spLocal());
        c.storeMem1I64(opts.regSpOff);
    }
    if (writtenNzcv) {
        c.i32Const(0);
        c.localGet(RegAllocator::kLocNzcv);
        c.storeMem1I32(opts.regNzcvOff);
    }
}

static void emitBailoutReturn(WasmBuf& c, const WasmDbtCompileOptions& opts,
                              uint64_t bailPc, uint32_t status,
                              uint32_t writtenMask, bool writtenSp, bool writtenNzcv) {
    emitFlushRegs(c, opts, writtenMask, writtenSp, writtenNzcv);
    c.i32Const(0);
    c.i64Const(static_cast<int64_t>(bailPc));
    c.storeMem1I64(opts.regPcOff);
    c.i32Const(static_cast<int32_t>(status));
    c.u8(0x0F); // return
}

static bool isSupportedOp(const Arm64Insn& ins, uint64_t funcPc, uint64_t funcEnd,
                          const WasmDbtCompileOptions& opts) {
    switch (ins.op) {
        case Arm64Op::kNop:
        case Arm64Op::kAdr:
        case Arm64Op::kMovz:
        case Arm64Op::kMovn:
        case Arm64Op::kMovk:
        case Arm64Op::kAddImm:
        case Arm64Op::kSubImm:
        case Arm64Op::kAndImm:
        case Arm64Op::kOrrImm:
        case Arm64Op::kEorImm:
        case Arm64Op::kAddReg:
        case Arm64Op::kSubReg:
        case Arm64Op::kAddExt:
        case Arm64Op::kSubExt:
        case Arm64Op::kAndReg:
        case Arm64Op::kOrrReg:
        case Arm64Op::kEorReg:
        case Arm64Op::kAdc:
        case Arm64Op::kSbc:
        case Arm64Op::kMadd:
        case Arm64Op::kMsub:
        case Arm64Op::kSmaddl:
        case Arm64Op::kSmsubl:
        case Arm64Op::kUmaddl:
        case Arm64Op::kUmsubl:
        case Arm64Op::kUdiv:
        case Arm64Op::kSdiv:
        case Arm64Op::kLslv:
        case Arm64Op::kLsrv:
        case Arm64Op::kAsrv:
        case Arm64Op::kRorv:
        case Arm64Op::kClz:
        case Arm64Op::kRev:
        case Arm64Op::kCsel:
        case Arm64Op::kCsinc:
        case Arm64Op::kCsinv:
        case Arm64Op::kCsneg:
        case Arm64Op::kCcmpReg:
        case Arm64Op::kCcmnReg:
        case Arm64Op::kCcmpImm:
        case Arm64Op::kCcmnImm:
        case Arm64Op::kUbfm:
        case Arm64Op::kSbfm:
        case Arm64Op::kBfm:
        case Arm64Op::kExtr:
        case Arm64Op::kRet:
            return true;
        case Arm64Op::kMrs:
            return (opts.regTpidrOff != 0u && ins.imm == 0xDE82ULL); // MRS Xd, TPIDR_EL0
        case Arm64Op::kLdrImm:
        case Arm64Op::kStrImm:
        case Arm64Op::kLdrReg:
        case Arm64Op::kStrReg:
        case Arm64Op::kLdrLit:
            return (ins.memSize == 1 || ins.memSize == 2 || ins.memSize == 4 || ins.memSize == 8);
        case Arm64Op::kLdp:
        case Arm64Op::kStp:
            return (ins.memSize == 4 || ins.memSize == 8);
        case Arm64Op::kB:
        case Arm64Op::kBCond:
        case Arm64Op::kCbz:
        case Arm64Op::kCbnz:
        case Arm64Op::kTbz:
        case Arm64Op::kTbnz:
            return ((ins.imm - funcPc) & 3ULL) == 0 && funcEnd > funcPc;
        default:
            return false;
    }
}

static bool isBranchOp(Arm64Op op) {
    switch (op) {
        case Arm64Op::kB:
        case Arm64Op::kBCond:
        case Arm64Op::kCbz:
        case Arm64Op::kCbnz:
        case Arm64Op::kTbz:
        case Arm64Op::kTbnz:
        case Arm64Op::kRet:
            return true;
        default:
            return false;
    }
}

static void emitMemLoad(WasmBuf& body, const WasmDbtCompileOptions& opts,
                        uint64_t insPc, uint8_t memSize, bool memSigned,
                        uint32_t writtenMask, bool writtenSp, bool writtenNzcv) {
    // Expects guest VA in kLocB! Leaves loaded i64 value on stack.
    // Fast path: off = (va & 0x00FFFFFFFFFFFFFF) - arenaBase;
    // guard [0..0x2000) RPC header & prevent 64-bit wrap:
    //   out_of_arena = (off - 0x2000) > (zext(arenaSize) - 0x2000 - memSize)
    body.localGet(RegAllocator::kLocB);
    body.i64Const(0x00FFFFFFFFFFFFFFLL);
    body.u8(0x83);
    body.localGet(RegAllocator::kLocArenaBase);
    body.u8(0x7D); // off = va - arenaBase
    body.localTee(RegAllocator::kLocA);
    body.i64Const(0x2000LL);
    body.u8(0x7D); // off - 0x2000
    body.localGet(2); body.u8(0xAD); // zext(arenaSize)
    body.i64Const(0x2000LL + memSize);
    body.u8(0x7D); // arenaSize - 0x2000 - memSize
    body.u8(0x56); // i64.gt_u -> out of arena (or inside RPC header)?
    body.u8(0x04); body.u8(0x7E); // if (result i64)
    if (opts.useSlowMemImports) {
        // Call imported env.slow_load (func 0): (i64 va, i32 size, i32 signed) -> i64
        body.localGet(RegAllocator::kLocB);
        body.i32Const(memSize);
        body.i32Const(memSigned ? 1 : 0);
        body.u8(0x10); body.u32(0); // call 0 (env.slow_load)
        if (opts.pauseFlagOff != 0) {
            // Exact-PC side-exit if slow_load faulted/capped: preserves any prior in-arena stores!
            body.i32Const(0);
            body.loadMem1I32(opts.pauseFlagOff);
            body.u8(0x04); body.u8(0x40);
            emitBailoutReturn(body, opts, insPc, opts.statusPaused, writtenMask, writtenSp, writtenNzcv);
            body.u8(0x0B);
        }
    } else {
        emitBailoutReturn(body, opts, insPc, opts.statusPaused, writtenMask, writtenSp, writtenNzcv);
        body.i64Const(0); // unreachable placeholder for validation
    }
    body.u8(0x05); // else (in-arena fast path!)
    body.localGet(RegAllocator::kLocA); body.u8(0xA7); // i32 offset
    if (memSize == 1) { body.u8(memSigned ? 0x30 : 0x31); body.u8(0x00); body.u32(0); }
    else if (memSize == 2) { body.u8(memSigned ? 0x32 : 0x33); body.u8(0x00); body.u32(0); }
    else if (memSize == 4) { body.u8(memSigned ? 0x34 : 0x35); body.u8(0x00); body.u32(0); }
    else { body.u8(0x29); body.u8(0x00); body.u32(0); }
    body.u8(0x0B); // end if
}

static void emitMemStore(WasmBuf& body, const WasmDbtCompileOptions& opts,
                         uint64_t insPc, uint8_t memSize, uint32_t valLocal,
                         uint32_t writtenMask, bool writtenSp, bool writtenNzcv) {
    // Expects guest VA in kLocB and value in valLocal!
    body.localGet(RegAllocator::kLocB);
    body.i64Const(0x00FFFFFFFFFFFFFFLL);
    body.u8(0x83);
    body.localGet(RegAllocator::kLocArenaBase);
    body.u8(0x7D);
    body.localTee(RegAllocator::kLocA);
    body.i64Const(0x2000LL);
    body.u8(0x7D);
    body.localGet(2); body.u8(0xAD);
    body.i64Const(0x2000LL + memSize);
    body.u8(0x7D);
    body.u8(0x56); // i64.gt_u -> out of arena (or inside RPC header)?
    body.u8(0x04); body.u8(0x40); // if (void)
    if (opts.useSlowMemImports) {
        // Call imported env.slow_store (func 1): (i64 va, i64 val, i32 size) -> i32
        body.localGet(RegAllocator::kLocB);
        body.localGet(valLocal);
        body.i32Const(memSize);
        body.u8(0x10); body.u32(1); // call 1 (env.slow_store)
        body.u8(0x04); body.u8(0x40); // if != 0 -> exact-PC side-exit (never double-execute mem0 stores!)
        emitBailoutReturn(body, opts, insPc, opts.statusPaused, writtenMask, writtenSp, writtenNzcv);
        body.u8(0x0B);
    } else {
        emitBailoutReturn(body, opts, insPc, opts.statusPaused, writtenMask, writtenSp, writtenNzcv);
    }
    body.u8(0x05); // else (in-arena fast path!)
    body.localGet(RegAllocator::kLocA); body.u8(0xA7);
    body.localGet(valLocal);
    if (memSize == 1) { body.u8(0x3C); body.u8(0x00); body.u32(0); }
    else if (memSize == 2) { body.u8(0x3D); body.u8(0x00); body.u32(0); }
    else if (memSize == 4) { body.u8(0x3E); body.u8(0x00); body.u32(0); }
    else { body.u8(0x37); body.u8(0x00); body.u32(0); }
    body.u8(0x0B); // end if
}

} // namespace

WasmDbtCompileResult compileArm64FuncToWasm(uint64_t funcPc,
                                            const uint8_t* code,
                                            uint32_t codeLen,
                                            const WasmDbtCompileOptions& opts) {
    WasmDbtCompileResult res{};
    if (!code || codeLen < 4u || (codeLen & 3u) != 0) return res;
    uint32_t nInsns = codeLen / 4u;
    if (nInsns == 0 || nInsns > opts.maxInsns) return res;

    const uint64_t funcEnd = funcPc + codeLen;
    std::vector<Arm64Insn> insns;
    insns.reserve(nInsns > 128u ? 128u : nInsns);

    bool hasRet = false;
    bool hasMem = false;
    bool hasLoops = false;
    bool hasSideExits = false;
    bool spEscapes = false;
    bool fpIsSp = false;
    uint64_t totalSubSp = 0;
    uint64_t maxPosSpOff = 0;
    uint32_t maxReachIdx = 0u;
    uint32_t readMask = 0, writeMask = 0;
    bool readSp = false, writeSp = false;
    bool readNzcv = false, writeNzcv = false;

    std::vector<uint8_t> isLeader(nInsns, 0);
    std::vector<uint8_t> isSideExit(nInsns, 0);
    std::vector<std::pair<uint32_t, uint32_t>> backEdges;
    isLeader[0] = 1;

    auto markRead = [&](uint8_t r, bool sp31) {
        if (r < 31) readMask |= (1u << r);
        else if (sp31) readSp = true;
    };
    auto markWrite = [&](uint8_t r, bool sp31) {
        if (r < 31) writeMask |= (1u << r);
        else if (sp31) writeSp = true;
    };

    for (uint32_t i = 0; i < nInsns; ++i) {
        uint32_t raw = 0;
        std::memcpy(&raw, code + i * 4u, 4);
        Arm64Insn ins = decodeArm64Insn(raw, funcPc + i * 4ULL);
        insns.push_back(ins);

        if (!isSupportedOp(ins, funcPc, funcEnd, opts)) {
            if (i == 0u) return res; // entry instruction unsupported -> zero work, reject immediately
            isSideExit[i] = 1;
            hasSideExits = true;
            if (i + 1u < nInsns) isLeader[i + 1u] = 1;
            // Stop linear scan at unconditional side-exit (BR/tail-call) once all forward branches landed
            if (ins.op == Arm64Op::kBr && i >= maxReachIdx) {
                break;
            }
            continue;
        }

        if (ins.op == Arm64Op::kRet) {
            hasRet = true;
            markRead(ins.rn, false);
        }
        if (ins.op == Arm64Op::kLdrImm || ins.op == Arm64Op::kStrImm ||
            ins.op == Arm64Op::kLdrReg || ins.op == Arm64Op::kStrReg ||
            ins.op == Arm64Op::kLdrLit || ins.op == Arm64Op::kLdp ||
            ins.op == Arm64Op::kStp) {
            hasMem = true;
        }
        // Conservative register usage tracking (ensure all touched regs are loaded/flushed)
        switch (ins.op) {
            case Arm64Op::kNop: break;
            case Arm64Op::kMrs:
            case Arm64Op::kAdr:
            case Arm64Op::kMovz:
            case Arm64Op::kMovn:
                markWrite(ins.rd, false); break;
            case Arm64Op::kMovk:
                markRead(ins.rd, false); markWrite(ins.rd, false); break;
            case Arm64Op::kAddImm:
            case Arm64Op::kSubImm:
                markRead(ins.rn, true);
                markWrite(ins.rd, !ins.setFlags);
                if (ins.rn == 31 && !ins.setFlags) {
                    if (ins.rd == 31) {
                        if (ins.op == Arm64Op::kSubImm) totalSubSp += ins.imm;
                    } else if (ins.rd == 29) {
                        fpIsSp = true;
                    } else {
                        spEscapes = true;
                    }
                } else if (ins.rn == 29 && fpIsSp) {
                    spEscapes = true;
                }
                if (ins.setFlags) writeNzcv = true;
                break;
            case Arm64Op::kAndImm:
            case Arm64Op::kOrrImm:
            case Arm64Op::kEorImm:
                markRead(ins.rn, false);
                markWrite(ins.rd, !ins.setFlags);
                if (ins.rn == 29 && fpIsSp) spEscapes = true;
                if (ins.setFlags) writeNzcv = true;
                break;
            case Arm64Op::kAddReg:
            case Arm64Op::kSubReg:
            case Arm64Op::kAndReg:
            case Arm64Op::kOrrReg:
            case Arm64Op::kEorReg:
                markRead(ins.rn, false); markRead(ins.rm, false);
                markWrite(ins.rd, false);
                if (fpIsSp && (ins.rn == 29 || ins.rm == 29)) spEscapes = true;
                if (ins.setFlags) writeNzcv = true;
                break;
            case Arm64Op::kAddExt:
            case Arm64Op::kSubExt:
                markRead(ins.rn, true); markRead(ins.rm, false);
                markWrite(ins.rd, !ins.setFlags);
                if (ins.rn == 31) spEscapes = true; // dynamic SP adjustment/addressing
                if (fpIsSp && (ins.rn == 29 || ins.rm == 29)) spEscapes = true;
                if (ins.setFlags) writeNzcv = true;
                break;
            case Arm64Op::kAdc:
            case Arm64Op::kSbc:
                markRead(ins.rn, false); markRead(ins.rm, false);
                readNzcv = true;
                markWrite(ins.rd, false);
                if (ins.setFlags) writeNzcv = true;
                break;
            case Arm64Op::kMadd:
            case Arm64Op::kMsub:
            case Arm64Op::kSmaddl:
            case Arm64Op::kSmsubl:
            case Arm64Op::kUmaddl:
            case Arm64Op::kUmsubl:
                markRead(ins.rn, false); markRead(ins.rm, false); markRead(ins.ra, false);
                markWrite(ins.rd, false);
                break;
            case Arm64Op::kUdiv:
            case Arm64Op::kSdiv:
            case Arm64Op::kLslv:
            case Arm64Op::kLsrv:
            case Arm64Op::kAsrv:
            case Arm64Op::kRorv:
            case Arm64Op::kExtr:
                markRead(ins.rn, false); markRead(ins.rm, false);
                markWrite(ins.rd, false);
                break;
            case Arm64Op::kClz:
            case Arm64Op::kRev:
            case Arm64Op::kUbfm:
            case Arm64Op::kSbfm:
                markRead(ins.rn, false); markWrite(ins.rd, false);
                break;
            case Arm64Op::kBfm:
                markRead(ins.rn, false); markRead(ins.rd, false); markWrite(ins.rd, false);
                break;
            case Arm64Op::kCsel:
            case Arm64Op::kCsinc:
            case Arm64Op::kCsinv:
            case Arm64Op::kCsneg:
                markRead(ins.rn, false); markRead(ins.rm, false);
                readNzcv = true; markWrite(ins.rd, false);
                break;
            case Arm64Op::kCcmpReg:
            case Arm64Op::kCcmnReg:
                markRead(ins.rn, false); markRead(ins.rm, false);
                readNzcv = true; writeNzcv = true;
                break;
            case Arm64Op::kCcmpImm:
            case Arm64Op::kCcmnImm:
                markRead(ins.rn, false);
                readNzcv = true; writeNzcv = true;
                break;
            case Arm64Op::kLdrImm:
                markRead(ins.rn, true); markWrite(ins.rd, false);
                if (ins.writeback != 0) markWrite(ins.rn, true);
                if (ins.rn == 31 || (ins.rn == 29 && fpIsSp)) {
                    int64_t off = static_cast<int64_t>(ins.imm);
                    if (off < 0) totalSubSp += static_cast<uint64_t>(-off);
                    else if (static_cast<uint64_t>(off) + ins.memSize > maxPosSpOff) maxPosSpOff = static_cast<uint64_t>(off) + ins.memSize;
                }
                break;
            case Arm64Op::kStrImm:
                markRead(ins.rn, true); markRead(ins.rd, false);
                if (ins.writeback != 0) markWrite(ins.rn, true);
                if (fpIsSp && ins.rd == 29) spEscapes = true;
                if (ins.rn == 31 || (ins.rn == 29 && fpIsSp)) {
                    int64_t off = static_cast<int64_t>(ins.imm);
                    if (off < 0) totalSubSp += static_cast<uint64_t>(-off);
                    else if (static_cast<uint64_t>(off) + ins.memSize > maxPosSpOff) maxPosSpOff = static_cast<uint64_t>(off) + ins.memSize;
                }
                break;
            case Arm64Op::kLdrReg:
                markRead(ins.rn, true); markRead(ins.rm, false); markWrite(ins.rd, false);
                if (ins.rn == 31 || (fpIsSp && (ins.rn == 29 || ins.rm == 29))) spEscapes = true;
                break;
            case Arm64Op::kStrReg:
                markRead(ins.rn, true); markRead(ins.rm, false); markRead(ins.rd, false);
                if (ins.rn == 31 || (fpIsSp && (ins.rn == 29 || ins.rm == 29 || ins.rd == 29))) spEscapes = true;
                break;
            case Arm64Op::kLdrLit:
                markWrite(ins.rd, false);
                break;
            case Arm64Op::kLdp:
                markRead(ins.rn, true); markWrite(ins.rd, false); markWrite(ins.ra, false);
                if (ins.writeback != 0) markWrite(ins.rn, true);
                if (ins.rn == 31 || (ins.rn == 29 && fpIsSp)) {
                    int64_t off = static_cast<int64_t>(ins.imm);
                    if (off < 0) totalSubSp += static_cast<uint64_t>(-off);
                    else if (static_cast<uint64_t>(off) + 2u * ins.memSize > maxPosSpOff) maxPosSpOff = static_cast<uint64_t>(off) + 2u * ins.memSize;
                }
                break;
            case Arm64Op::kStp:
                markRead(ins.rn, true); markRead(ins.rd, false); markRead(ins.ra, false);
                if (ins.writeback != 0) markWrite(ins.rn, true);
                if (fpIsSp && (ins.rd == 29 || ins.ra == 29)) spEscapes = true;
                if (ins.rn == 31 || (ins.rn == 29 && fpIsSp)) {
                    int64_t off = static_cast<int64_t>(ins.imm);
                    if (off < 0) totalSubSp += static_cast<uint64_t>(-off);
                    else if (static_cast<uint64_t>(off) + 2u * ins.memSize > maxPosSpOff) maxPosSpOff = static_cast<uint64_t>(off) + 2u * ins.memSize;
                }
                break;
            case Arm64Op::kBCond:
                readNzcv = true;
                break;
            case Arm64Op::kCbz:
            case Arm64Op::kCbnz:
            case Arm64Op::kTbz:
            case Arm64Op::kTbnz:
                markRead(ins.rd, false);
                break;
            default:
                break;
        }

        if (isBranchOp(ins.op)) {
            bool isOutOfRange = false;
            if (ins.op != Arm64Op::kRet) {
                if (ins.imm >= funcPc && ins.imm < funcEnd) {
                    uint32_t tgt = static_cast<uint32_t>((ins.imm - funcPc) >> 2);
                    if (tgt < nInsns) {
                        isLeader[tgt] = 1;
                        if (tgt <= i) backEdges.push_back({tgt, i});
                        if (tgt > maxReachIdx) maxReachIdx = tgt;
                    }
                } else {
                    isOutOfRange = true;
                    hasSideExits = true;
                }
            }
            // Natural function-end trim: stop at terminating RET, backward B, or tail-call B
            // once all forward branches have landed.
            if ((ins.op == Arm64Op::kRet ||
                 (ins.op == Arm64Op::kB && (isOutOfRange || static_cast<uint32_t>((ins.imm - funcPc) >> 2) <= i))) &&
                i >= maxReachIdx) {
                break;
            }
            if (i + 1u < nInsns) {
                isLeader[i + 1u] = 1;
            }
        }
    }
    nInsns = static_cast<uint32_t>(insns.size());
    isLeader.resize(nInsns);
    isSideExit.resize(nInsns);

    // Reject if the entry basic block unconditionally hits a side-exit before any branch
    // (otherwise 100% of calls would waste an RPC round-trip only to immediately bail out).
    for (uint32_t k = 0; k < nInsns; ++k) {
        if (isSideExit[k]) return res;
        if (isBranchOp(insns[k].op)) break;
    }

    // Check if at least one backward-edge loop body [tgt .. src] is 100% clean (no side-exits inside!)
    for (const auto& be : backEdges) {
        if (be.second >= nInsns) continue;
        bool clean = true;
        for (uint32_t k = be.first; k <= be.second; ++k) {
            if (isSideExit[k]) { clean = false; break; }
        }
        if (clean) {
            hasLoops = true;
            break;
        }
    }
    if (!hasRet && !hasLoops) return res;
    if (hasSideExits && !hasLoops) return res; // Only allow partial-CFG side-exits when a clean loop exists!

    // Build basic block table
    struct BB {
        uint32_t startIdx;
        uint32_t endIdx; // exclusive
    };
    std::vector<BB> blocks;
    std::vector<uint32_t> insnToBb(nInsns, 0);
    for (uint32_t i = 0; i < nInsns; ) {
        uint32_t start = i;
        uint32_t bbId = static_cast<uint32_t>(blocks.size());
        insnToBb[i] = bbId;
        ++i;
        while (i < nInsns && !isLeader[i]) {
            insnToBb[i] = bbId;
            ++i;
        }
        blocks.push_back({start, i});
    }
    const uint32_t nBlocks = static_cast<uint32_t>(blocks.size());
    if (nBlocks > 512u) return res; // keep Wasm nesting depth well within V8 limits
    std::vector<uint8_t> isLoopHeader(nBlocks, 0);
    for (const auto& be : backEdges) {
        if (be.first < nInsns) isLoopHeader[insnToBb[be.first]] = 1;
    }

    // Function body construction
    WasmBuf body;
    // Locals:
    //   4 x i32 (locals 3..6: bbIdx, budget, nzcv, tmpI32)
    //   36 x i64 (locals 7..42: tmpA, tmpB, tmpR, arenaBase, x[0..30], sp)
    body.u32(2);
    body.u32(4); body.u8(0x7F);
    body.u32(36); body.u8(0x7E);

    // arenaBase = zext(arenaBaseLo) | (zext(arenaBaseHi) << 32)
    body.localGet(0); body.u8(0xAD);
    body.localGet(1); body.u8(0xAD); body.i64Const(32); body.u8(0x86);
    body.u8(0x84);
    body.localSet(RegAllocator::kLocArenaBase);

    // Load live-in registers from mem1 into Wasm locals (once per function call!)
    const uint32_t loadMask = readMask | writeMask;
    for (uint32_t r = 0; r < 31; ++r) {
        if (loadMask & (1u << r)) {
            body.i32Const(0);
            body.loadMem1I64(opts.regXOff + r * 8u);
            body.localSet(RegAllocator::xLocal(static_cast<uint8_t>(r)));
        }
    }
    if (readSp || writeSp) {
        body.i32Const(0);
        body.loadMem1I64(opts.regSpOff);
        body.localSet(RegAllocator::spLocal());
    }
    if (readNzcv || writeNzcv) {
        body.i32Const(0);
        body.loadMem1I32(opts.regNzcvOff);
        body.localSet(RegAllocator::kLocNzcv);
    }

    body.i32Const(0);
    body.localSet(RegAllocator::kLocBbIdx);
    body.i32Const(static_cast<int32_t>(opts.stepBudget));
    body.localSet(RegAllocator::kLocBudget);

    // Dispatch loop over Basic Blocks (1 br_table per BB, NOT per instruction!)
    body.u8(0x03); body.u8(0x40); // loop $L

    // Open (nBlocks + 1) nested blocks
    for (uint32_t b = 0; b <= nBlocks; ++b) {
        body.u8(0x02); body.u8(0x40);
    }
    body.localGet(RegAllocator::kLocBbIdx);
    body.u8(0x0E); // br_table
    body.u32(nBlocks);
    for (uint32_t b = 0; b <= nBlocks; ++b) {
        body.u32(b);
    }

    for (uint32_t b = 0; b < nBlocks; ++b) {
        body.u8(0x0B); // end block $bb_b
        const uint32_t loopDepth = nBlocks - b;
        const BB& bb = blocks[b];
        if (isLoopHeader[b]) {
            const uint64_t bbPc = funcPc + static_cast<uint64_t>(bb.startIdx) * 4ULL;
            body.localGet(RegAllocator::kLocBudget);
            body.i32Const(0);
            body.u8(0x4C); // i32.le_s
            body.u8(0x04); body.u8(0x40);
            emitBailoutReturn(body, opts, bbPc, opts.statusPaused, writeMask, writeSp, writeNzcv);
            body.u8(0x0B);
            if (opts.pauseFlagOff != 0) {
                body.i32Const(0);
                body.loadMem1I32(opts.pauseFlagOff);
                body.u8(0x04); body.u8(0x40);
                emitBailoutReturn(body, opts, bbPc, opts.statusPaused, writeMask, writeSp, writeNzcv);
                body.u8(0x0B);
            }
            body.localGet(RegAllocator::kLocBudget);
            body.i32Const(1);
            body.u8(0x6B);
            body.localSet(RegAllocator::kLocBudget);
        }
        bool terminated = false;

        for (uint32_t i = bb.startIdx; i < bb.endIdx; ++i) {
            const auto& ins = insns[i];
            const bool is64 = (ins.is64 != 0);

            if (isSideExit[i]) {
                emitBailoutReturn(body, opts, ins.pc, opts.statusPaused, writeMask, writeSp, writeNzcv);
                terminated = true;
                break;
            }

            switch (ins.op) {
                case Arm64Op::kNop:
                    break;
                case Arm64Op::kMrs:
                    body.i32Const(0);
                    body.loadMem1I64(opts.regTpidrOff);
                    emitSetXFromTop(body, ins.rd, true, false);
                    break;
                case Arm64Op::kAdr:
                    body.i64Const(static_cast<int64_t>(ins.imm));
                    emitSetXFromTop(body, ins.rd, true, false);
                    break;
                case Arm64Op::kMovz:
                    body.i64Const(static_cast<int64_t>(ins.imm << ins.shiftAmt));
                    emitSetXFromTop(body, ins.rd, is64, false);
                    break;
                case Arm64Op::kMovn: {
                    uint64_t v = ~(ins.imm << ins.shiftAmt);
                    if (!is64) v &= 0xFFFFFFFFULL;
                    body.i64Const(static_cast<int64_t>(v));
                    emitSetXFromTop(body, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kMovk: {
                    uint64_t mask = ~(0xFFFFULL << ins.shiftAmt);
                    uint64_t insBits = (ins.imm & 0xFFFFULL) << ins.shiftAmt;
                    emitGetX(body, ins.rd, false);
                    body.i64Const(static_cast<int64_t>(mask)); body.u8(0x83);
                    body.i64Const(static_cast<int64_t>(insBits)); body.u8(0x84);
                    emitSetXFromTop(body, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kAddImm:
                case Arm64Op::kSubImm: {
                    bool isSub = (ins.op == Arm64Op::kSubImm);
                    emitGetX(body, ins.rn, true);
                    if (ins.setFlags) body.localTee(RegAllocator::kLocA);
                    body.i64Const(static_cast<int64_t>(ins.imm));
                    if (ins.setFlags) body.localTee(RegAllocator::kLocB);
                    body.u8(isSub ? 0x7D : 0x7C);
                    if (ins.setFlags) body.localTee(RegAllocator::kLocR);
                    emitSetXFromTop(body, ins.rd, is64, !ins.setFlags);
                    if (ins.setFlags) {
                        if (isSub) emitSetSubFlags(body, is64, RegAllocator::kLocA, RegAllocator::kLocB, RegAllocator::kLocR);
                        else emitSetAddFlags(body, is64, RegAllocator::kLocA, RegAllocator::kLocB, RegAllocator::kLocR);
                    }
                    break;
                }
                case Arm64Op::kAndImm:
                case Arm64Op::kOrrImm:
                case Arm64Op::kEorImm: {
                    emitGetX(body, ins.rn, false);
                    body.i64Const(static_cast<int64_t>(ins.imm));
                    if (ins.op == Arm64Op::kAndImm) body.u8(0x83);
                    else if (ins.op == Arm64Op::kOrrImm) body.u8(0x84);
                    else body.u8(0x85);
                    if (ins.setFlags) body.localTee(RegAllocator::kLocR);
                    emitSetXFromTop(body, ins.rd, is64, !ins.setFlags);
                    if (ins.setFlags) emitSetLogicFlags(body, is64, RegAllocator::kLocR);
                    break;
                }
                case Arm64Op::kAddReg:
                case Arm64Op::kSubReg: {
                    bool isSub = (ins.op == Arm64Op::kSubReg);
                    emitGetX(body, ins.rn, false);
                    if (ins.setFlags) body.localTee(RegAllocator::kLocA);
                    emitGetX(body, ins.rm, false);
                    emitShiftVal(body, is64, ins.shiftType, ins.shiftAmt);
                    if (ins.setFlags) body.localTee(RegAllocator::kLocB);
                    body.u8(isSub ? 0x7D : 0x7C);
                    if (ins.setFlags) body.localTee(RegAllocator::kLocR);
                    emitSetXFromTop(body, ins.rd, is64, false);
                    if (ins.setFlags) {
                        if (isSub) emitSetSubFlags(body, is64, RegAllocator::kLocA, RegAllocator::kLocB, RegAllocator::kLocR);
                        else emitSetAddFlags(body, is64, RegAllocator::kLocA, RegAllocator::kLocB, RegAllocator::kLocR);
                    }
                    break;
                }
                case Arm64Op::kAddExt:
                case Arm64Op::kSubExt: {
                    bool isSub = (ins.op == Arm64Op::kSubExt);
                    emitGetX(body, ins.rn, true);
                    if (ins.setFlags) body.localTee(RegAllocator::kLocA);
                    emitGetX(body, ins.rm, false);
                    emitExtendVal(body, ins.extType, ins.shiftAmt);
                    if (ins.setFlags) body.localTee(RegAllocator::kLocB);
                    body.u8(isSub ? 0x7D : 0x7C);
                    if (ins.setFlags) body.localTee(RegAllocator::kLocR);
                    emitSetXFromTop(body, ins.rd, is64, !ins.setFlags);
                    if (ins.setFlags) {
                        if (isSub) emitSetSubFlags(body, is64, RegAllocator::kLocA, RegAllocator::kLocB, RegAllocator::kLocR);
                        else emitSetAddFlags(body, is64, RegAllocator::kLocA, RegAllocator::kLocB, RegAllocator::kLocR);
                    }
                    break;
                }
                case Arm64Op::kAndReg:
                case Arm64Op::kOrrReg:
                case Arm64Op::kEorReg: {
                    emitGetX(body, ins.rn, false);
                    emitGetX(body, ins.rm, false);
                    emitShiftVal(body, is64, ins.shiftType, ins.shiftAmt);
                    if (ins.invRm) { body.i64Const(-1); body.u8(0x85); }
                    if (ins.op == Arm64Op::kAndReg) body.u8(0x83);
                    else if (ins.op == Arm64Op::kOrrReg) body.u8(0x84);
                    else body.u8(0x85);
                    if (ins.setFlags) body.localTee(RegAllocator::kLocR);
                    emitSetXFromTop(body, ins.rd, is64, false);
                    if (ins.setFlags) emitSetLogicFlags(body, is64, RegAllocator::kLocR);
                    break;
                }
                case Arm64Op::kAdc:
                case Arm64Op::kSbc: {
                    bool isSub = (ins.op == Arm64Op::kSbc);
                    emitGetX(body, ins.rn, false);
                    if (!is64) { body.i64Const(0xFFFFFFFFLL); body.u8(0x83); }
                    body.localTee(RegAllocator::kLocA);
                    emitGetX(body, ins.rm, false);
                    if (!is64) { body.i64Const(0xFFFFFFFFLL); body.u8(0x83); }
                    body.localTee(RegAllocator::kLocB);
                    if (isSub) {
                        body.u8(0x7D); // a - b
                        body.localGet(RegAllocator::kLocNzcv); body.i32Const(29); body.u8(0x76); body.i32Const(1); body.u8(0x71);
                        body.u8(0x45); // !C
                        body.u8(0xAD);
                        body.u8(0x7D); // - !C
                    } else {
                        body.u8(0x7C); // a + b
                        body.localGet(RegAllocator::kLocNzcv); body.i32Const(29); body.u8(0x76); body.i32Const(1); body.u8(0x71);
                        body.u8(0xAD);
                        body.u8(0x7C); // + C
                    }
                    body.localTee(RegAllocator::kLocR);
                    emitSetXFromTop(body, ins.rd, is64, false);
                    if (ins.setFlags) {
                        if (isSub) emitSetSubFlags(body, is64, RegAllocator::kLocA, RegAllocator::kLocB, RegAllocator::kLocR);
                        else emitSetAddFlags(body, is64, RegAllocator::kLocA, RegAllocator::kLocB, RegAllocator::kLocR);
                    }
                    break;
                }
                case Arm64Op::kMadd:
                case Arm64Op::kMsub: {
                    emitGetX(body, ins.ra, false);
                    emitGetX(body, ins.rn, false);
                    emitGetX(body, ins.rm, false);
                    body.u8(0x7E); // i64.mul
                    body.u8(ins.op == Arm64Op::kMadd ? 0x7C : 0x7D);
                    emitSetXFromTop(body, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kSmaddl:
                case Arm64Op::kSmsubl:
                case Arm64Op::kUmaddl:
                case Arm64Op::kUmsubl: {
                    bool isSub = (ins.op == Arm64Op::kSmsubl || ins.op == Arm64Op::kUmsubl);
                    bool isSigned = (ins.op == Arm64Op::kSmaddl || ins.op == Arm64Op::kSmsubl);
                    emitGetX(body, ins.ra, false);
                    emitGetX(body, ins.rn, false);
                    body.u8(0xA7); body.u8(isSigned ? 0xAC : 0xAD);
                    emitGetX(body, ins.rm, false);
                    body.u8(0xA7); body.u8(isSigned ? 0xAC : 0xAD);
                    body.u8(0x7E);
                    body.u8(isSub ? 0x7D : 0x7C);
                    emitSetXFromTop(body, ins.rd, true, false);
                    break;
                }
                case Arm64Op::kUdiv:
                case Arm64Op::kSdiv: {
                    emitGetX(body, ins.rm, false);
                    if (!is64) { body.i64Const(0xFFFFFFFFLL); body.u8(0x83); }
                    body.localTee(RegAllocator::kLocB);
                    body.u8(0x50); // i64.eqz
                    body.u8(0x04); body.u8(0x7E);
                    body.i64Const(0);
                    body.u8(0x05);
                    if (!is64) {
                        if (ins.op == Arm64Op::kUdiv) {
                            emitGetX(body, ins.rn, false); body.u8(0xA7);
                            body.localGet(RegAllocator::kLocB); body.u8(0xA7);
                            body.u8(0x6E); body.u8(0xAD);
                        } else {
                            emitGetX(body, ins.rn, false); body.u8(0xA7); body.i32Const(static_cast<int32_t>(0x80000000u)); body.u8(0x46);
                            body.localGet(RegAllocator::kLocB); body.u8(0xA7); body.i32Const(-1); body.u8(0x46);
                            body.u8(0x71);
                            body.u8(0x04); body.u8(0x7E);
                            body.i64Const(0x80000000LL);
                            body.u8(0x05);
                            emitGetX(body, ins.rn, false); body.u8(0xA7);
                            body.localGet(RegAllocator::kLocB); body.u8(0xA7);
                            body.u8(0x6D); body.u8(0xAD);
                            body.u8(0x0B);
                        }
                    } else {
                        if (ins.op == Arm64Op::kUdiv) {
                            emitGetX(body, ins.rn, false);
                            body.localGet(RegAllocator::kLocB);
                            body.u8(0x80);
                        } else {
                            emitGetX(body, ins.rn, false); body.i64Const(INT64_MIN); body.u8(0x51);
                            body.localGet(RegAllocator::kLocB); body.i64Const(-1); body.u8(0x51);
                            body.u8(0x71);
                            body.u8(0x04); body.u8(0x7E);
                            body.i64Const(INT64_MIN);
                            body.u8(0x05);
                            emitGetX(body, ins.rn, false);
                            body.localGet(RegAllocator::kLocB);
                            body.u8(0x7F);
                            body.u8(0x0B);
                        }
                    }
                    body.u8(0x0B);
                    emitSetXFromTop(body, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kLslv:
                case Arm64Op::kLsrv:
                case Arm64Op::kAsrv:
                case Arm64Op::kRorv: {
                    if (!is64) {
                        emitGetX(body, ins.rn, false); body.u8(0xA7);
                        emitGetX(body, ins.rm, false); body.u8(0xA7);
                        if (ins.op == Arm64Op::kLslv) body.u8(0x74);
                        else if (ins.op == Arm64Op::kLsrv) body.u8(0x76);
                        else if (ins.op == Arm64Op::kAsrv) body.u8(0x75);
                        else body.u8(0x78);
                        body.u8(0xAD);
                    } else {
                        emitGetX(body, ins.rn, false);
                        emitGetX(body, ins.rm, false);
                        if (ins.op == Arm64Op::kLslv) body.u8(0x86);
                        else if (ins.op == Arm64Op::kLsrv) body.u8(0x88);
                        else if (ins.op == Arm64Op::kAsrv) body.u8(0x87);
                        else body.u8(0x8A);
                    }
                    emitSetXFromTop(body, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kClz:
                    if (!is64) {
                        emitGetX(body, ins.rn, false); body.u8(0xA7); body.u8(0x67); body.u8(0xAD);
                    } else {
                        emitGetX(body, ins.rn, false); body.u8(0x79);
                    }
                    emitSetXFromTop(body, ins.rd, is64, false);
                    break;
                case Arm64Op::kRev: {
                    // imm: 0=REV (32/64), 1=REV16, 2=REV32
                    emitGetX(body, ins.rn, false);
                    body.localSet(RegAllocator::kLocA);
                    if (ins.imm == 0 && !is64) {
                        // 32-bit byte swap
                        body.localGet(RegAllocator::kLocA); body.i64Const(0xFFLL); body.u8(0x83); body.i64Const(24); body.u8(0x86);
                        body.localGet(RegAllocator::kLocA); body.i64Const(0xFF00LL); body.u8(0x83); body.i64Const(8); body.u8(0x86); body.u8(0x84);
                        body.localGet(RegAllocator::kLocA); body.i64Const(0xFF0000LL); body.u8(0x83); body.i64Const(8); body.u8(0x88); body.u8(0x84);
                        body.localGet(RegAllocator::kLocA); body.i64Const(0xFF000000LL); body.u8(0x83); body.i64Const(24); body.u8(0x88); body.u8(0x84);
                    } else if (ins.imm == 0 && is64) {
                        // 64-bit byte swap
                        body.i64Const(0);
                        for (int k = 0; k < 8; ++k) {
                            body.localGet(RegAllocator::kLocA);
                            if (k > 0) { body.i64Const(k * 8); body.u8(0x88); }
                            body.i64Const(0xFFLL); body.u8(0x83);
                            int dstShift = (7 - k) * 8;
                            if (dstShift > 0) { body.i64Const(dstShift); body.u8(0x86); }
                            body.u8(0x84);
                        }
                    } else if (ins.imm == 1) {
                        // REV16
                        body.localGet(RegAllocator::kLocA); body.i64Const(static_cast<int64_t>(0x00FF00FF00FF00FFULL)); body.u8(0x83); body.i64Const(8); body.u8(0x86);
                        body.localGet(RegAllocator::kLocA); body.i64Const(static_cast<int64_t>(0xFF00FF00FF00FF00ULL)); body.u8(0x83); body.i64Const(8); body.u8(0x88);
                        body.u8(0x84);
                    } else {
                        // REV32
                        body.localGet(RegAllocator::kLocA); body.i64Const(static_cast<int64_t>(0x000000FF000000FFULL)); body.u8(0x83); body.i64Const(24); body.u8(0x86);
                        body.localGet(RegAllocator::kLocA); body.i64Const(static_cast<int64_t>(0x0000FF000000FF00ULL)); body.u8(0x83); body.i64Const(8); body.u8(0x86); body.u8(0x84);
                        body.localGet(RegAllocator::kLocA); body.i64Const(static_cast<int64_t>(0x00FF000000FF0000ULL)); body.u8(0x83); body.i64Const(8); body.u8(0x88); body.u8(0x84);
                        body.localGet(RegAllocator::kLocA); body.i64Const(static_cast<int64_t>(0xFF000000FF000000ULL)); body.u8(0x83); body.i64Const(24); body.u8(0x88); body.u8(0x84);
                    }
                    emitSetXFromTop(body, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kUbfm:
                case Arm64Op::kSbfm: {
                    const uint32_t width = is64 ? 64u : 32u;
                    const uint32_t r = ins.immr;
                    const uint32_t s = ins.imms;
                    const bool isSigned = (ins.op == Arm64Op::kSbfm);
                    emitGetX(body, ins.rn, false);
                    if (!is64) { body.i64Const(0xFFFFFFFFLL); body.u8(0x83); }
                    if (s >= r) {
                        uint32_t len = s - r + 1u;
                        if (r > 0) { body.i64Const(r); body.u8(0x88); }
                        if (len < 64u) {
                            if (isSigned) {
                                body.i64Const(static_cast<int64_t>(64u - len)); body.u8(0x86);
                                body.i64Const(static_cast<int64_t>(64u - len)); body.u8(0x87);
                            } else {
                                body.i64Const(static_cast<int64_t>((1ULL << len) - 1ULL)); body.u8(0x83);
                            }
                        }
                    } else {
                        uint32_t lshift = width - r;
                        uint32_t len = s + 1u;
                        if (isSigned) {
                            body.i64Const(static_cast<int64_t>(64u - len)); body.u8(0x86);
                            body.i64Const(static_cast<int64_t>(64u - len)); body.u8(0x87);
                            body.i64Const(static_cast<int64_t>(lshift)); body.u8(0x86);
                        } else {
                            uint64_t mask = (len >= 64u) ? ~0ULL : ((1ULL << len) - 1ULL);
                            body.i64Const(static_cast<int64_t>(mask)); body.u8(0x83);
                            body.i64Const(static_cast<int64_t>(lshift)); body.u8(0x86);
                        }
                    }
                    emitSetXFromTop(body, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kBfm: {
                    const uint32_t width = is64 ? 64u : 32u;
                    const uint32_t r = ins.immr;
                    const uint32_t s = ins.imms;
                    if (s >= r) {
                        // BFXIL: rd = (rd & ~mask) | ((rn >> r) & mask)
                        uint32_t len = s - r + 1u;
                        uint64_t mask = (len >= 64u) ? ~0ULL : ((1ULL << len) - 1ULL);
                        emitGetX(body, ins.rd, false);
                        body.i64Const(static_cast<int64_t>(~mask)); body.u8(0x83);
                        emitGetX(body, ins.rn, false);
                        if (r > 0) { body.i64Const(r); body.u8(0x88); }
                        body.i64Const(static_cast<int64_t>(mask)); body.u8(0x83);
                        body.u8(0x84);
                    } else {
                        // BFI: lsb = width - r, len = s + 1
                        uint32_t lsb = width - r;
                        uint32_t len = s + 1u;
                        uint64_t baseMask = (len >= 64u) ? ~0ULL : ((1ULL << len) - 1ULL);
                        uint64_t dstMask = baseMask << lsb;
                        emitGetX(body, ins.rd, false);
                        body.i64Const(static_cast<int64_t>(~dstMask)); body.u8(0x83);
                        emitGetX(body, ins.rn, false);
                        body.i64Const(static_cast<int64_t>(baseMask)); body.u8(0x83);
                        body.i64Const(lsb); body.u8(0x86);
                        body.u8(0x84);
                    }
                    emitSetXFromTop(body, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kExtr: {
                    const uint32_t width = is64 ? 64u : 32u;
                    const uint32_t sh = ins.shiftAmt;
                    if (sh == 0) {
                        emitGetX(body, ins.rm, false);
                    } else {
                        emitGetX(body, ins.rm, false);
                        if (!is64) { body.i64Const(0xFFFFFFFFLL); body.u8(0x83); }
                        body.i64Const(sh); body.u8(0x88);
                        emitGetX(body, ins.rn, false);
                        body.i64Const(width - sh); body.u8(0x86);
                        body.u8(0x84);
                    }
                    emitSetXFromTop(body, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kCsel:
                case Arm64Op::kCsinc:
                case Arm64Op::kCsinv:
                case Arm64Op::kCsneg: {
                    emitGetX(body, ins.rn, false);
                    emitGetX(body, ins.rm, false);
                    if (ins.op == Arm64Op::kCsinc) { body.i64Const(1); body.u8(0x7C); }
                    else if (ins.op == Arm64Op::kCsinv) { body.i64Const(-1); body.u8(0x85); }
                    else if (ins.op == Arm64Op::kCsneg) {
                        body.localSet(RegAllocator::kLocB); body.i64Const(0); body.localGet(RegAllocator::kLocB); body.u8(0x7D);
                    }
                    emitCondCheck(body, ins.cond);
                    body.u8(0x1B); // select
                    emitSetXFromTop(body, ins.rd, is64, false);
                    break;
                }
                case Arm64Op::kCcmpReg:
                case Arm64Op::kCcmnReg:
                case Arm64Op::kCcmpImm:
                case Arm64Op::kCcmnImm: {
                    bool isSub = (ins.op == Arm64Op::kCcmpReg || ins.op == Arm64Op::kCcmpImm);
                    bool isImm = (ins.op == Arm64Op::kCcmpImm || ins.op == Arm64Op::kCcmnImm);
                    emitCondCheck(body, ins.cond);
                    body.u8(0x04); body.u8(0x40); // if cond
                    emitGetX(body, ins.rn, false);
                    body.localTee(RegAllocator::kLocA);
                    if (isImm) body.i64Const(static_cast<int64_t>(ins.imm));
                    else emitGetX(body, ins.rm, false);
                    body.localTee(RegAllocator::kLocB);
                    body.u8(isSub ? 0x7D : 0x7C);
                    body.localSet(RegAllocator::kLocR);
                    if (isSub) emitSetSubFlags(body, is64, RegAllocator::kLocA, RegAllocator::kLocB, RegAllocator::kLocR);
                    else emitSetAddFlags(body, is64, RegAllocator::kLocA, RegAllocator::kLocB, RegAllocator::kLocR);
                    body.u8(0x05); // else: nzcv = nzcv_imm << 28
                    body.i32Const(static_cast<int32_t>(static_cast<uint32_t>(ins.extType & 0xFu) << 28));
                    body.localSet(RegAllocator::kLocNzcv);
                    body.u8(0x0B);
                    break;
                }
                case Arm64Op::kLdrImm:
                case Arm64Op::kStrImm: {
                    const int64_t off = static_cast<int64_t>(ins.imm);
                    emitGetX(body, ins.rn, true);
                    if (ins.writeback == 2) {
                        // Post-index: addr = base, then base += off
                        body.localSet(RegAllocator::kLocB);
                    } else {
                        if (off != 0) { body.i64Const(off); body.u8(0x7C); }
                        body.localSet(RegAllocator::kLocB);
                    }
                    if (ins.op == Arm64Op::kLdrImm) {
                        emitMemLoad(body, opts, ins.pc, ins.memSize, ins.memSigned != 0,
                                    writeMask, writeSp, writeNzcv);
                        emitSetXFromTop(body, ins.rd, is64 || ins.memSize == 8 || (ins.memSigned && is64), false);
                    } else {
                        emitGetX(body, ins.rd, false);
                        body.localSet(RegAllocator::kLocR);
                        emitMemStore(body, opts, ins.pc, ins.memSize, RegAllocator::kLocR,
                                     writeMask, writeSp, writeNzcv);
                    }
                    if (ins.writeback == 1) {
                        body.localGet(RegAllocator::kLocB);
                        emitSetXFromTop(body, ins.rn, true, true);
                    } else if (ins.writeback == 2) {
                        body.localGet(RegAllocator::kLocB);
                        body.i64Const(off); body.u8(0x7C);
                        emitSetXFromTop(body, ins.rn, true, true);
                    }
                    break;
                }
                case Arm64Op::kLdrReg:
                case Arm64Op::kStrReg: {
                    emitGetX(body, ins.rn, true);
                    emitGetX(body, ins.rm, false);
                    emitExtendVal(body, ins.extType, ins.shiftAmt);
                    body.u8(0x7C);
                    body.localSet(RegAllocator::kLocB);
                    if (ins.op == Arm64Op::kLdrReg) {
                        emitMemLoad(body, opts, ins.pc, ins.memSize, ins.memSigned != 0,
                                    writeMask, writeSp, writeNzcv);
                        emitSetXFromTop(body, ins.rd, is64 || ins.memSize == 8 || (ins.memSigned && is64), false);
                    } else {
                        emitGetX(body, ins.rd, false);
                        body.localSet(RegAllocator::kLocR);
                        emitMemStore(body, opts, ins.pc, ins.memSize, RegAllocator::kLocR,
                                     writeMask, writeSp, writeNzcv);
                    }
                    break;
                }
                case Arm64Op::kLdrLit: {
                    body.i64Const(static_cast<int64_t>(ins.imm));
                    body.localSet(RegAllocator::kLocB);
                    emitMemLoad(body, opts, ins.pc, ins.memSize, ins.memSigned != 0,
                                writeMask, writeSp, writeNzcv);
                    emitSetXFromTop(body, ins.rd, is64 || ins.memSize == 8, false);
                    break;
                }
                case Arm64Op::kLdp:
                case Arm64Op::kStp: {
                    const int64_t off = static_cast<int64_t>(ins.imm);
                    emitGetX(body, ins.rn, true);
                    if (ins.writeback == 2) {
                        body.localSet(RegAllocator::kLocB);
                    } else {
                        if (off != 0) { body.i64Const(off); body.u8(0x7C); }
                        body.localSet(RegAllocator::kLocB);
                    }
                    if (ins.op == Arm64Op::kLdp) {
                        // Load first into tmpR (avoid clobbering base if rd == rn!)
                        emitMemLoad(body, opts, ins.pc, ins.memSize, ins.memSigned != 0,
                                    writeMask, writeSp, writeNzcv);
                        body.localSet(RegAllocator::kLocR);
                        // Load second at addr + memSize
                        body.localGet(RegAllocator::kLocB);
                        body.i64Const(ins.memSize); body.u8(0x7C);
                        body.localSet(RegAllocator::kLocB);
                        emitMemLoad(body, opts, ins.pc, ins.memSize, ins.memSigned != 0,
                                    writeMask, writeSp, writeNzcv);
                        // Restore addr to original in kLocB if writeback needed
                        if (ins.writeback != 0) {
                            body.localGet(RegAllocator::kLocB);
                            body.i64Const(ins.memSize); body.u8(0x7D);
                            if (ins.writeback == 2) { body.i64Const(off); body.u8(0x7C); }
                            emitSetXFromTop(body, ins.rn, true, true);
                        }
                        emitSetXFromTop(body, ins.ra, is64 || ins.memSigned, false);
                        body.localGet(RegAllocator::kLocR);
                        emitSetXFromTop(body, ins.rd, is64 || ins.memSigned, false);
                    } else {
                        emitGetX(body, ins.rd, false);
                        body.localSet(RegAllocator::kLocR);
                        emitMemStore(body, opts, ins.pc, ins.memSize, RegAllocator::kLocR,
                                     writeMask, writeSp, writeNzcv);
                        body.localGet(RegAllocator::kLocB);
                        body.i64Const(ins.memSize); body.u8(0x7C);
                        body.localSet(RegAllocator::kLocB);
                        emitGetX(body, ins.ra, false);
                        body.localSet(RegAllocator::kLocR);
                        emitMemStore(body, opts, ins.pc, ins.memSize, RegAllocator::kLocR,
                                     writeMask, writeSp, writeNzcv);
                        if (ins.writeback != 0) {
                            body.localGet(RegAllocator::kLocB);
                            body.i64Const(ins.memSize); body.u8(0x7D);
                            if (ins.writeback == 2) { body.i64Const(off); body.u8(0x7C); }
                            emitSetXFromTop(body, ins.rn, true, true);
                        }
                    }
                    break;
                }
                case Arm64Op::kB: {
                    if (ins.imm >= funcPc && ins.imm < funcPc + static_cast<uint64_t>(nInsns) * 4ULL) {
                        uint32_t tgtBb = insnToBb[static_cast<uint32_t>((ins.imm - funcPc) >> 2)];
                        body.i32Const(static_cast<int32_t>(tgtBb));
                        body.localSet(RegAllocator::kLocBbIdx);
                    } else {
                        emitBailoutReturn(body, opts, ins.imm, opts.statusPaused, writeMask, writeSp, writeNzcv);
                    }
                    terminated = true;
                    break;
                }
                case Arm64Op::kBCond: {
                    uint32_t fallBb = (i + 1u < nInsns) ? insnToBb[i + 1u] : nBlocks;
                    if (ins.imm >= funcPc && ins.imm < funcPc + static_cast<uint64_t>(nInsns) * 4ULL) {
                        uint32_t tgtBb = insnToBb[static_cast<uint32_t>((ins.imm - funcPc) >> 2)];
                        body.i32Const(static_cast<int32_t>(tgtBb));
                        body.i32Const(static_cast<int32_t>(fallBb));
                        emitCondCheck(body, ins.cond);
                        body.u8(0x1B);
                        body.localSet(RegAllocator::kLocBbIdx);
                    } else {
                        emitCondCheck(body, ins.cond);
                        body.u8(0x04); body.u8(0x40); // if taken -> side-exit to ins.imm
                        emitBailoutReturn(body, opts, ins.imm, opts.statusPaused, writeMask, writeSp, writeNzcv);
                        body.u8(0x0B);
                        body.i32Const(static_cast<int32_t>(fallBb));
                        body.localSet(RegAllocator::kLocBbIdx);
                    }
                    terminated = true;
                    break;
                }
                case Arm64Op::kCbz:
                case Arm64Op::kCbnz: {
                    uint32_t fallBb = (i + 1u < nInsns) ? insnToBb[i + 1u] : nBlocks;
                    if (ins.imm >= funcPc && ins.imm < funcPc + static_cast<uint64_t>(nInsns) * 4ULL) {
                        uint32_t tgtBb = insnToBb[static_cast<uint32_t>((ins.imm - funcPc) >> 2)];
                        body.i32Const(static_cast<int32_t>(tgtBb));
                        body.i32Const(static_cast<int32_t>(fallBb));
                        emitGetX(body, ins.rd, false);
                        if (!is64) { body.i64Const(0xFFFFFFFFLL); body.u8(0x83); }
                        body.u8(0x50); // eqz
                        if (ins.op == Arm64Op::kCbnz) body.u8(0x45);
                        body.u8(0x1B);
                        body.localSet(RegAllocator::kLocBbIdx);
                    } else {
                        emitGetX(body, ins.rd, false);
                        if (!is64) { body.i64Const(0xFFFFFFFFLL); body.u8(0x83); }
                        body.u8(0x50); // eqz
                        if (ins.op == Arm64Op::kCbnz) body.u8(0x45);
                        body.u8(0x04); body.u8(0x40);
                        emitBailoutReturn(body, opts, ins.imm, opts.statusPaused, writeMask, writeSp, writeNzcv);
                        body.u8(0x0B);
                        body.i32Const(static_cast<int32_t>(fallBb));
                        body.localSet(RegAllocator::kLocBbIdx);
                    }
                    terminated = true;
                    break;
                }
                case Arm64Op::kTbz:
                case Arm64Op::kTbnz: {
                    uint32_t fallBb = (i + 1u < nInsns) ? insnToBb[i + 1u] : nBlocks;
                    if (ins.imm >= funcPc && ins.imm < funcPc + static_cast<uint64_t>(nInsns) * 4ULL) {
                        uint32_t tgtBb = insnToBb[static_cast<uint32_t>((ins.imm - funcPc) >> 2)];
                        body.i32Const(static_cast<int32_t>(tgtBb));
                        body.i32Const(static_cast<int32_t>(fallBb));
                        emitGetX(body, ins.rd, false);
                        body.i64Const(ins.shiftAmt); body.u8(0x88);
                        body.i64Const(1); body.u8(0x83);
                        body.u8(0x50);
                        if (ins.op == Arm64Op::kTbnz) body.u8(0x45);
                        body.u8(0x1B);
                        body.localSet(RegAllocator::kLocBbIdx);
                    } else {
                        emitGetX(body, ins.rd, false);
                        body.i64Const(ins.shiftAmt); body.u8(0x88);
                        body.i64Const(1); body.u8(0x83);
                        body.u8(0x50);
                        if (ins.op == Arm64Op::kTbnz) body.u8(0x45);
                        body.u8(0x04); body.u8(0x40);
                        emitBailoutReturn(body, opts, ins.imm, opts.statusPaused, writeMask, writeSp, writeNzcv);
                        body.u8(0x0B);
                        body.i32Const(static_cast<int32_t>(fallBb));
                        body.localSet(RegAllocator::kLocBbIdx);
                    }
                    terminated = true;
                    break;
                }
                case Arm64Op::kRet: {
                    emitFlushRegs(body, opts, writeMask, writeSp, writeNzcv);
                    body.i32Const(0);
                    emitGetX(body, ins.rn, false);
                    body.storeMem1I64(opts.regPcOff);
                    body.i32Const(static_cast<int32_t>(opts.statusOk));
                    body.u8(0x0F); // return statusOk
                    terminated = true;
                    break;
                }
                default:
                    return res;
            }
        }

        if (!terminated) {
            uint32_t fallBb = (bb.endIdx < nInsns) ? insnToBb[bb.endIdx] : nBlocks;
            body.i32Const(static_cast<int32_t>(fallBb));
            body.localSet(RegAllocator::kLocBbIdx);
        }
        body.u8(0x0C); body.u32(loopDepth); // br $L
    }

    // $default handler
    body.u8(0x0B); // end $default
    emitBailoutReturn(body, opts, funcEnd, opts.statusUnsupported, writeMask, writeSp, writeNzcv);
    body.u8(0x0B); // end loop $L
    body.i32Const(static_cast<int32_t>(opts.statusUnsupported));
    body.u8(0x0B); // end function

    // Assemble complete Wasm32 binary
    WasmBuf mod;
    mod.b = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};

    // Section 1: Type
    {
        WasmBuf s;
        if (opts.useSlowMemImports) {
            s.u32(3);
            // type 0: run(i32, i32, i32) -> i32
            s.u8(0x60); s.u32(3); s.u8(0x7F); s.u8(0x7F); s.u8(0x7F); s.u32(1); s.u8(0x7F);
            // type 1: slow_load(i64, i32, i32) -> i64
            s.u8(0x60); s.u32(3); s.u8(0x7E); s.u8(0x7F); s.u8(0x7F); s.u32(1); s.u8(0x7E);
            // type 2: slow_store(i64, i64, i32) -> i32
            s.u8(0x60); s.u32(3); s.u8(0x7E); s.u8(0x7E); s.u8(0x7F); s.u32(1); s.u8(0x7F);
        } else {
            s.u32(1);
            s.u8(0x60); s.u32(3); s.u8(0x7F); s.u8(0x7F); s.u8(0x7F); s.u32(1); s.u8(0x7F);
        }
        mod.section(1, s);
    }
    // Section 2: Import
    {
        WasmBuf s;
        auto emitMem0Import = [&]() {
            s.str("env"); s.str("mem0"); s.u8(0x02);
            if (opts.sharedMem0) {
                s.u8(0x03); // flags: has_max | shared
                s.u32(opts.mem0Pages);
                s.u32(opts.mem0Pages);
            } else {
                s.u8(0x00);
                s.u32(1);
            }
        };
        if (opts.useSlowMemImports) {
            s.u32(4);
            s.str("env"); s.str("slow_load");  s.u8(0x00); s.u32(1); // func idx 0
            s.str("env"); s.str("slow_store"); s.u8(0x00); s.u32(2); // func idx 1
            emitMem0Import();
            s.str("env"); s.str("mem1"); s.u8(0x02); s.u8(0x00); s.u32(1);
        } else {
            s.u32(2);
            emitMem0Import();
            s.str("env"); s.str("mem1"); s.u8(0x02); s.u8(0x00); s.u32(1);
        }
        mod.section(2, s);
    }
    // Section 3: Function (1 defined func of type 0)
    {
        WasmBuf s;
        s.u32(1); s.u32(0);
        mod.section(3, s);
    }
    // Section 7: Export ("run" -> func 0 or func 2)
    {
        WasmBuf s;
        s.u32(1); s.str("run"); s.u8(0x00); s.u32(opts.useSlowMemImports ? 2u : 0u);
        mod.section(7, s);
    }
    // Section 10: Code
    {
        WasmBuf s;
        s.u32(1);
        s.u32(static_cast<uint32_t>(body.b.size()));
        s.b.insert(s.b.end(), body.b.begin(), body.b.end());
        mod.section(10, s);
    }

    res.ok = true;
    res.insnCount = nInsns;
    res.blockCount = nBlocks;
    res.hasMemOps = hasMem;
    res.hasLoops = hasLoops;
    res.hasSideExits = hasSideExits;
    // Also mark spEscapes if stack frame depth or positive SP offset could ever exceed the
    // guaranteed staged-stack window ([-512 .. +512) inside the [-1024 .. +512) staged buffer)!
    if (totalSubSp > 512ULL || maxPosSpOff > 512ULL) {
        spEscapes = true;
    }
    res.spEscapes = spEscapes;
    res.wasmBytes = std::move(mod.b);
    return res;
}

} // namespace arm64_jit
