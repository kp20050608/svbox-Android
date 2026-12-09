/* SPDX-License-Identifier: MIT */
#pragma once

#include <cstdint>
#include <vector>

namespace arm64_jit {

enum class Arm64Op : uint16_t {
    kInvalid = 0,
    kNop,

    // Data processing - immediate / address
    kAdr,       // rd = imm (pre-resolved PC + off or page(PC) + off)
    kAddImm,    // rd = rn(sp) + imm (with optional S -> NZCV)
    kSubImm,    // rd = rn(sp) - imm (with optional S -> NZCV)
    kAndImm,    // rd = rn & imm (optional S)
    kOrrImm,    // rd = rn | imm
    kEorImm,    // rd = rn ^ imm
    kMovz,      // rd = imm << shift
    kMovn,      // rd = ~(imm << shift)
    kMovk,      // rd = (rd & ~(0xffff << shift)) | (imm << shift)
    kUbfm,      // bitfield unsigned (covers LSL/LSR/UXTB/UXTH/UXTW/UBFX)
    kSbfm,      // bitfield signed (covers ASR/SXTB/SXTH/SXTW/SBFX)
    kBfm,       // bitfield insert/move (BFI/BFXIL)
    kExtr,      // extract register (EXTR / ROR imm)

    // Data processing - register
    kAddReg,    // rd = rn + shift(rm)
    kSubReg,    // rd = rn - shift(rm)
    kAddExt,    // rd = rn(sp) + ext(rm) << shift
    kSubExt,    // rd = rn(sp) - ext(rm) << shift
    kAdc,       // rd = rn + rm + C
    kSbc,       // rd = rn - rm - !C
    kAndReg,    // rd = rn & shift(rm) (negate rm if invRm)
    kOrrReg,    // rd = rn | shift(rm) (negate rm if invRm)
    kEorReg,    // rd = rn ^ shift(rm) (negate rm if invRm)
    kMadd,      // rd = ra + rn * rm
    kMsub,      // rd = ra - rn * rm
    kSmaddl,    // xd = xa + sext32(wn) * sext32(wm)
    kSmsubl,    // xd = xa - sext32(wn) * sext32(wm)
    kUmaddl,    // xd = xa + zext32(wn) * zext32(wm)
    kUmsubl,    // xd = xa - zext32(wn) * zext32(wm)
    kSmulh,     // xd = high64(sext128(xn) * sext128(xm))
    kUmulh,     // xd = high64(zext128(xn) * zext128(xm))
    kUdiv,      // rd = rn / rm (unsigned, 0 on div0)
    kSdiv,      // rd = rn / rm (signed, 0 on div0)
    kLslv,      // rd = rn << (rm & mask)
    kLsrv,      // rd = rn >> (rm & mask)
    kAsrv,      // rd = (signed)rn >> (rm & mask)
    kRorv,      // rd = ror(rn, rm & mask)
    kCrc32,     // wd = crc32[c](wn, rm) (imm = 0..3: B/H/W/X, 4..7: CB/CH/CW/CX)
    kClz,       // rd = clz(rn)
    kRbit,      // rd = bitreverse(rn)
    kRev,       // byte-swap (imm = 0:REV, 1:REV16, 2:REV32)
    kCsel,      // rd = cond ? rn : rm
    kCsinc,     // rd = cond ? rn : (rm + 1)
    kCsinv,     // rd = cond ? rn : ~rm
    kCsneg,     // rd = cond ? rn : -rm
    kCcmpReg,   // cond ? sub_flags(rn, rm) : nzcv = imm
    kCcmnReg,   // cond ? add_flags(rn, rm) : nzcv = imm
    kCcmpImm,   // cond ? sub_flags(rn, imm5) : nzcv = nzcv_imm
    kCcmnImm,   // cond ? add_flags(rn, imm5) : nzcv = nzcv_imm

    // Memory loads & stores
    kLdrImm,    // rd = mem[rn(sp) + imm] (pre/post/unsigned/unscaled)
    kStrImm,    // mem[rn(sp) + imm] = rd
    kLdrReg,    // rd = mem[rn(sp) + ext(rm) << shift]
    kStrReg,    // mem[rn(sp) + ext(rm) << shift] = rd
    kLdrLit,    // rd = mem[imm] (PC-relative literal)
    kLdp,       // rd, ra = mem[rn(sp) + imm]
    kStp,       // mem[rn(sp) + imm] = rd, ra
    kLdxr,      // exclusive load + arm monitor (LDXR/LDAXR)
    kStxr,      // exclusive store (rm = status, rd = val, rn = addr)
    kLdxp,      // exclusive load pair (LDXP/LDAXP)
    kStxp,      // exclusive store pair (STXP/STLXP)
    kClrex,     // clear exclusive monitor
    kLdar,      // load-acquire (LDAR/LDARB/LDARH)
    kStlr,      // store-release (STLR/STLRB/STLRH)
    kCas,       // compare-and-swap (LSE CAS/CASA/CASL/CASAL)
    kLdadd,     // atomic fetch-add/clr/eor/set/swp (LSE)

    // SIMD / FP load/store & execution
    kLdrVecImm, // v[rd] = mem[rn(sp) + imm] (memSize = 1/2/4/8/16)
    kStrVecImm, // mem[rn(sp) + imm] = v[rd]
    kLdrVecReg, // v[rd] = mem[rn(sp) + ext(rm) << shift]
    kStrVecReg, // mem[rn(sp) + ext(rm) << shift] = v[rd]
    kLdrVecLit, // v[rd] = mem[imm] (PC-relative literal S/D/Q)
    kLdpVec,    // v[rd], v[ra] = mem[rn(sp) + imm]
    kStpVec,    // mem[rn(sp) + imm] = v[rd], v[ra]
    kDupVec,    // v[rd] = broadcast(rn) or movi 0
    kVecMov,    // v[rd] = v[rn] (ORR Vd.16B, Vn.16B, Vn.16B)
    kFpSimd,    // Scalar FP + ASIMD/NEON + LD1/ST1 (dispatched to arm64_fp_simd.cpp)

    // Control flow (block terminators)
    kB,         // pc = imm
    kBl,        // x30 = pc + 4; pc = imm
    kBCond,     // pc = cond ? imm : pc + 4
    kCbz,       // pc = (rt == 0) ? imm : pc + 4
    kCbnz,      // pc = (rt != 0) ? imm : pc + 4
    kTbz,       // pc = ((rt >> shiftAmt) & 1) == 0 ? imm : pc + 4
    kTbnz,      // pc = ((rt >> shiftAmt) & 1) != 0 ? imm : pc + 4
    kBr,        // pc = x[rn]
    kBlr,       // x30 = pc + 4; pc = x[rn]
    kRet,       // pc = x[rn] (default x30)

    // System & Barriers
    kSvc,       // Linux syscall (svc #imm)
    kMrs,       // rd = sysreg (imm encodes sysreg id)
    kMsr,       // sysreg = rd
    kIcIvau,    // instruction cache invalidate -> flush translation cache!
    kDcZva,     // zero 64-byte cache line at x[rd]
};

struct Arm64Insn {
    uint64_t pc = 0;
    uint64_t imm = 0;
    uint32_t raw = 0;
    Arm64Op op = Arm64Op::kInvalid;
    uint8_t rd = 31;
    uint8_t rn = 31;
    uint8_t rm = 31;
    uint8_t ra = 31;
    uint8_t is64 = 1;
    uint8_t setFlags = 0;
    uint8_t shiftType = 0; // 0=LSL, 1=LSR, 2=ASR, 3=ROR
    uint8_t shiftAmt = 0;
    uint8_t cond = 0;
    uint8_t extType = 0;   // 0..7 UXTB..SXTX; or immr/imms/atomic subop
    uint8_t memSize = 8;   // 1, 2, 4, 8, 16
    uint8_t memSigned = 0; // 1 = sign-extend load
    uint8_t writeback = 0; // 0 = offset, 1 = pre-index, 2 = post-index
    uint8_t invRm = 0;     // 1 = BIC/ORN/EON
    uint8_t immr = 0;      // for UBFM/SBFM/BFM
    uint8_t imms = 0;      // for UBFM/SBFM/BFM
};

constexpr uint32_t kSysRegNzcv     = 0xDA10u; // op0=3,op1=3,CRn=4,CRm=2,op2=0
constexpr uint32_t kSysRegTpidrEl0 = 0xDE82u; // op0=3,op1=3,CRn=13,CRm=0,op2=2
constexpr uint32_t kSysRegCntfrqEl0 = 0xDF00u;
constexpr uint32_t kSysRegCntvctEl0 = 0xDF02u;
constexpr uint32_t kSysRegDczidEl0 = 0xD807u;

Arm64Insn decodeArm64Insn(uint32_t raw, uint64_t pc);
bool isBlockTerminator(Arm64Op op);

} // namespace arm64_jit
