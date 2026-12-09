#include "arm64_jit_core/arm64_decoder.h"
#include "arm64_jit_core/arm64_fp_simd.h"

#include <cstring>

namespace arm64_jit {

namespace {

inline uint32_t bits(uint32_t v, int hi, int lo) {
    return (v >> lo) & ((1u << (hi - lo + 1)) - 1u);
}

inline int64_t signExtend(uint64_t v, int width) {
    uint64_t signBit = 1ULL << (width - 1);
    uint64_t mask = (width == 64) ? ~0ULL : ((1ULL << width) - 1ULL);
    v &= mask;
    return static_cast<int64_t>((v ^ signBit) - signBit);
}

inline uint64_t ror64(uint64_t v, unsigned s, unsigned width) {
    if (width == 64) {
        s &= 63u;
        return s ? ((v >> s) | (v << (64u - s))) : v;
    }
    uint64_t mask = (1ULL << width) - 1ULL;
    v &= mask;
    s %= width;
    return ((v >> s) | (v << (width - s))) & mask;
}

// ARM Architecture Reference Manual DecodeBitMasks(immN, imms, immr)
bool decodeLogicalImm(uint32_t N, uint32_t immr, uint32_t imms, bool is64, uint64_t& out) {
    uint32_t combined = (N << 6) | (~imms & 0x3Fu);
    int len = -1;
    for (int i = 6; i >= 1; --i) {
        if (combined & (1u << i)) { len = i; break; }
    }
    if (len < 1) return false;
    uint32_t esize = 1u << len;
    if (!is64 && esize > 32) return false;
    uint32_t levels = esize - 1u;
    uint32_t s = imms & levels;
    uint32_t r = immr & levels;
    if (s == levels) return false; // all-ones reserved
    uint64_t welem = (s + 1 == 64) ? ~0ULL : ((1ULL << (s + 1)) - 1ULL);
    uint64_t elem = ror64(welem, r, esize);
    uint64_t res = 0;
    for (uint32_t shift = 0; shift < (is64 ? 64u : 32u); shift += esize) {
        res |= (elem << shift);
    }
    out = is64 ? res : (res & 0xFFFFFFFFULL);
    return true;
}

} // namespace

bool isBlockTerminator(Arm64Op op) {
    switch (op) {
        case Arm64Op::kB:
        case Arm64Op::kBl:
        case Arm64Op::kBCond:
        case Arm64Op::kCbz:
        case Arm64Op::kCbnz:
        case Arm64Op::kTbz:
        case Arm64Op::kTbnz:
        case Arm64Op::kBr:
        case Arm64Op::kBlr:
        case Arm64Op::kRet:
        case Arm64Op::kSvc:
        case Arm64Op::kIcIvau:
            return true;
        default:
            return false;
    }
}

Arm64Insn decodeArm64Insn(uint32_t raw, uint64_t pc) {
    Arm64Insn ins{};
    ins.pc = pc;
    ins.raw = raw;
    ins.op = Arm64Op::kInvalid;

    const uint32_t op0 = bits(raw, 28, 25);

    // =========================================================================
    // 1. Data Processing -- Immediate (op0 = 100x)
    // =========================================================================
    if ((op0 & 0xEu) == 0x8u) {
        const uint32_t op1 = bits(raw, 25, 23);
        const uint32_t sf = bits(raw, 31, 31);
        ins.is64 = static_cast<uint8_t>(sf);
        ins.rd = static_cast<uint8_t>(bits(raw, 4, 0));
        ins.rn = static_cast<uint8_t>(bits(raw, 9, 5));

        if ((op1 & 0x6u) == 0x0u) {
            // PC-rel addressing: ADR / ADRP
            int64_t imm = signExtend((static_cast<uint64_t>(bits(raw, 23, 5)) << 2) | bits(raw, 30, 29), 21);
            ins.op = Arm64Op::kAdr;
            ins.is64 = 1;
            if (sf) {
                ins.imm = (pc & ~0xFFFULL) + static_cast<uint64_t>(imm << 12);
            } else {
                ins.imm = pc + static_cast<uint64_t>(imm);
            }
            return ins;
        }
        if ((op1 & 0x6u) == 0x2u) {
            // Add/subtract (immediate)
            const uint32_t isSub = bits(raw, 30, 30);
            const uint32_t S = bits(raw, 29, 29);
            const uint32_t sh = bits(raw, 22, 22);
            uint64_t imm12 = bits(raw, 21, 10);
            if (sh) imm12 <<= 12;
            ins.op = isSub ? Arm64Op::kSubImm : Arm64Op::kAddImm;
            ins.setFlags = static_cast<uint8_t>(S);
            ins.imm = imm12;
            return ins;
        }
        if (op1 == 0x4u) {
            // Logical (immediate): AND / ORR / EOR / ANDS
            const uint32_t opc = bits(raw, 30, 29);
            const uint32_t N = bits(raw, 22, 22);
            const uint32_t immr = bits(raw, 21, 16);
            const uint32_t imms = bits(raw, 15, 10);
            uint64_t mask = 0;
            if (!decodeLogicalImm(N, immr, imms, sf != 0, mask)) return ins;
            ins.imm = mask;
            if (opc == 0) ins.op = Arm64Op::kAndImm;
            else if (opc == 1) ins.op = Arm64Op::kOrrImm;
            else if (opc == 2) ins.op = Arm64Op::kEorImm;
            else { ins.op = Arm64Op::kAndImm; ins.setFlags = 1; }
            return ins;
        }
        if (op1 == 0x5u) {
            // Move wide (immediate): MOVN / MOVZ / MOVK
            const uint32_t opc = bits(raw, 30, 29);
            const uint32_t hw = bits(raw, 22, 21);
            if (!sf && hw >= 2) return ins;
            ins.imm = bits(raw, 20, 5);
            ins.shiftAmt = static_cast<uint8_t>(hw * 16u);
            if (opc == 0) ins.op = Arm64Op::kMovn;
            else if (opc == 2) ins.op = Arm64Op::kMovz;
            else if (opc == 3) ins.op = Arm64Op::kMovk;
            return ins;
        }
        if (op1 == 0x6u) {
            // Bitfield: SBFM / BFM / UBFM
            const uint32_t opc = bits(raw, 30, 29);
            ins.immr = static_cast<uint8_t>(bits(raw, 21, 16));
            ins.imms = static_cast<uint8_t>(bits(raw, 15, 10));
            if (opc == 0) ins.op = Arm64Op::kSbfm;
            else if (opc == 1) ins.op = Arm64Op::kBfm;
            else if (opc == 2) ins.op = Arm64Op::kUbfm;
            return ins;
        }
        if (op1 == 0x7u) {
            // Extract: EXTR
            ins.op = Arm64Op::kExtr;
            ins.rm = static_cast<uint8_t>(bits(raw, 20, 16));
            ins.shiftAmt = static_cast<uint8_t>(bits(raw, 15, 10));
            return ins;
        }
        return ins;
    }

    // =========================================================================
    // 2. Branches, Exception Generating & System Instructions (op0 = 101x)
    // =========================================================================
    if ((op0 & 0xEu) == 0xAu) {
        const uint32_t op1 = bits(raw, 31, 29);
        const uint32_t op2 = bits(raw, 25, 22);

        // Conditional branch (immediate): B.cond
        if (op1 == 0x2u && (raw & (1u << 25)) == 0 && (raw & (1u << 24)) == 0) {
            int64_t off = signExtend(bits(raw, 23, 5), 19) << 2;
            ins.op = Arm64Op::kBCond;
            ins.cond = static_cast<uint8_t>(bits(raw, 3, 0));
            ins.imm = pc + static_cast<uint64_t>(off);
            return ins;
        }
        // Exception generation (SVC / BRK / HLT)
        if (op1 == 0x6u && (op2 & 0xCu) == 0x0u && bits(raw, 25, 24) == 0x0u) {
            const uint32_t opc = bits(raw, 23, 21);
            const uint32_t ll = bits(raw, 1, 0);
            if (opc == 0 && ll == 1) {
                ins.op = Arm64Op::kSvc;
                ins.imm = bits(raw, 20, 5);
                return ins;
            }
            if (opc == 1 && ll == 0) {
                ins.op = Arm64Op::kNop; // BRK treated gracefully
                return ins;
            }
        }
        // System instructions (NOP, HINT, Barriers, MRS, MSR, SYS IC/DC)
        if (op1 == 0x6u && bits(raw, 25, 22) == 0x4u) {
            // Hints (NOP, YIELD, WFE, WFI, SEV, BTI, PACIASP, AUTIASP, etc.)
            if ((raw & 0xFFFFF01Fu) == 0xD503201Fu) {
                ins.op = Arm64Op::kNop;
                return ins;
            }
            // CLREX (0xD503305F | CRm<<8)
            if ((raw & 0xFFFFF0FFu) == 0xD503305Fu) {
                ins.op = Arm64Op::kClrex;
                return ins;
            }
            // Barriers: DSB / DMB / ISB
            if ((raw & 0xFFFFF01Fu) == 0xD503301Fu || (raw & 0xFFFFF09Fu) == 0xD503309Fu) {
                ins.op = Arm64Op::kNop;
                return ins;
            }
            const uint32_t L = bits(raw, 21, 21);
            const uint32_t sysOp0 = bits(raw, 20, 19);
            const uint32_t sysOp1 = bits(raw, 18, 16);
            const uint32_t crn = bits(raw, 15, 12);
            const uint32_t crm = bits(raw, 11, 8);
            const uint32_t sysOp2 = bits(raw, 7, 5);
            const uint32_t rt = bits(raw, 4, 0);

            if (sysOp0 == 1 && L == 0) {
                // SYS: IC IVAU (op1=3, CRn=7, CRm=5, op2=1)
                if (sysOp1 == 3 && crn == 7 && crm == 5 && sysOp2 == 1) {
                    ins.op = Arm64Op::kIcIvau;
                    ins.rd = static_cast<uint8_t>(rt);
                    return ins;
                }
                // SYS: DC ZVA (op1=3, CRn=7, CRm=4, op2=1)
                if (sysOp1 == 3 && crn == 7 && crm == 4 && sysOp2 == 1) {
                    ins.op = Arm64Op::kDcZva;
                    ins.rd = static_cast<uint8_t>(rt);
                    return ins;
                }
                // DC CVAU / DC CIVAC / DC CVAC -> NOP on coherent host
                ins.op = Arm64Op::kNop;
                return ins;
            }
            if (sysOp0 >= 2) {
                uint32_t regId = (sysOp0 << 14) | (sysOp1 << 11) | (crn << 7) | (crm << 3) | sysOp2;
                ins.op = L ? Arm64Op::kMrs : Arm64Op::kMsr;
                ins.rd = static_cast<uint8_t>(rt);
                ins.imm = regId;
                return ins;
            }
            ins.op = Arm64Op::kNop;
            return ins;
        }
        // Unconditional branch (register): BR / BLR / RET / RETAA / RETAB
        if (op1 == 0x6u && bits(raw, 25, 25) == 1u) {
            const uint32_t opc = bits(raw, 24, 21);
            ins.rn = static_cast<uint8_t>(bits(raw, 9, 5));
            if (opc == 0) { ins.op = Arm64Op::kBr; return ins; }
            if (opc == 1) { ins.op = Arm64Op::kBlr; return ins; }
            if (opc == 2) { ins.op = Arm64Op::kRet; return ins; }
            return ins;
        }
        // Unconditional branch (immediate): B / BL
        if ((op1 & 0x3u) == 0x0u) {
            int64_t off = signExtend(bits(raw, 25, 0), 26) << 2;
            ins.op = bits(raw, 31, 31) ? Arm64Op::kBl : Arm64Op::kB;
            ins.imm = pc + static_cast<uint64_t>(off);
            return ins;
        }
        // Compare and branch (immediate): CBZ / CBNZ
        if ((op1 & 0x3u) == 0x1u && bits(raw, 25, 25) == 0u) {
            int64_t off = signExtend(bits(raw, 23, 5), 19) << 2;
            ins.op = bits(raw, 24, 24) ? Arm64Op::kCbnz : Arm64Op::kCbz;
            ins.is64 = static_cast<uint8_t>(bits(raw, 31, 31));
            ins.rd = static_cast<uint8_t>(bits(raw, 4, 0));
            ins.imm = pc + static_cast<uint64_t>(off);
            return ins;
        }
        // Test and branch (immediate): TBZ / TBNZ
        if ((op1 & 0x3u) == 0x1u && bits(raw, 25, 25) == 1u) {
            int64_t off = signExtend(bits(raw, 18, 5), 14) << 2;
            uint32_t bitPos = (bits(raw, 31, 31) << 5) | bits(raw, 23, 19);
            ins.op = bits(raw, 24, 24) ? Arm64Op::kTbnz : Arm64Op::kTbz;
            ins.is64 = 1;
            ins.rd = static_cast<uint8_t>(bits(raw, 4, 0));
            ins.shiftAmt = static_cast<uint8_t>(bitPos);
            ins.imm = pc + static_cast<uint64_t>(off);
            return ins;
        }
        return ins;
    }

    // =========================================================================
    // 3. Loads and Stores (op0 = x1x0)
    // =========================================================================
    if ((op0 & 0x5u) == 0x4u) {
        const uint32_t op1 = bits(raw, 29, 28);
        const uint32_t V = bits(raw, 26, 26);
        const uint32_t op2 = bits(raw, 24, 23);
        const uint32_t size = bits(raw, 31, 30);
        ins.rd = static_cast<uint8_t>(bits(raw, 4, 0));
        ins.rn = static_cast<uint8_t>(bits(raw, 9, 5));

        // 3a. Load register (literal): LDR Wt/Xt/LDRSW/St/Dt/Qt
        if (op1 == 0x1u && (op2 & 0x2u) == 0u) {
            int64_t off = signExtend(bits(raw, 23, 5), 19) << 2;
            ins.imm = pc + static_cast<uint64_t>(off);
            if (V == 0) {
                ins.op = Arm64Op::kLdrLit;
                if (size == 0) { ins.memSize = 4; ins.is64 = 0; }
                else if (size == 1) { ins.memSize = 8; ins.is64 = 1; }
                else if (size == 2) { ins.memSize = 4; ins.is64 = 1; ins.memSigned = 1; }
                else { ins.op = Arm64Op::kNop; } // PRFM literal
            } else {
                if (size <= 2u) {
                    ins.op = Arm64Op::kLdrVecLit;
                    ins.memSize = static_cast<uint8_t>(4u << size); // 4=S, 8=D, 16=Q
                }
            }
            return ins;
        }

        // 3b. Load/Store Exclusive & Ordered (LDXR/STXR/LDXP/STXP/LDAR/STLR/CAS)
        if (op1 == 0x0u && V == 0 && bits(raw, 24, 24) == 0u) {
            const uint32_t o2 = bits(raw, 23, 23);
            const uint32_t L = bits(raw, 22, 22);
            const uint32_t o1 = bits(raw, 21, 21);
            const uint32_t o0 = bits(raw, 15, 15);
            ins.memSize = static_cast<uint8_t>(1u << size);
            ins.is64 = (size == 3) ? 1 : 0;
            ins.rm = static_cast<uint8_t>(bits(raw, 20, 16)); // Rs for STXR/STXP/CAS
            ins.ra = static_cast<uint8_t>(bits(raw, 14, 10)); // Rt2 for LDXP/STXP
            if (o2 == 0 && o1 == 0) {
                // LDXR / LDAXR / STXR / STLXR
                ins.op = L ? Arm64Op::kLdxr : Arm64Op::kStxr;
                return ins;
            }
            if (o2 == 0 && o1 == 1 && (size == 2 || size == 3)) {
                // LDXP / LDAXP / STXP / STLXP
                ins.op = L ? Arm64Op::kLdxp : Arm64Op::kStxp;
                return ins;
            }
            if (o2 == 1 && o1 == 0 && o0 == 1) {
                // LDAR / STLR / LDLAR / STLLR
                ins.op = L ? Arm64Op::kLdar : Arm64Op::kStlr;
                return ins;
            }
            if (o2 == 1 && o1 == 1) {
                // CAS / CASA / CASL / CASAL (LSE)
                ins.op = Arm64Op::kCas;
                return ins;
            }
            return ins;
        }

        // 3b2. ASIMD Load/Store Multiple/Single Structures (LD1/ST1/LD1R)
        if (op1 == 0x0u && V == 1) {
            if (isSupportedFpSimdInsn(raw)) {
                ins.op = Arm64Op::kFpSimd;
                return ins;
            }
            return ins;
        }

        // 3c. Load/Store Pair (LDP / STP / LDNP / STNP)
        if (op1 == 0x2u) {
            const uint32_t L = bits(raw, 22, 22);
            const uint32_t mode = bits(raw, 24, 23); // 0=no-alloc, 1=post, 2=signed-off, 3=pre
            int64_t imm7 = signExtend(bits(raw, 21, 15), 7);
            ins.ra = static_cast<uint8_t>(bits(raw, 14, 10)); // Rt2
            if (mode == 1) ins.writeback = 2; // post-index
            else if (mode == 3) ins.writeback = 1; // pre-index
            else ins.writeback = 0;

            if (V == 0) {
                uint32_t scale = (size == 2) ? 3u : 2u;
                ins.memSize = static_cast<uint8_t>(1u << scale);
                ins.is64 = (size == 2 || size == 1) ? 1 : 0;
                ins.memSigned = (size == 1 && L) ? 1 : 0; // LDPSW
                ins.imm = static_cast<uint64_t>(imm7 << scale);
                ins.op = L ? Arm64Op::kLdp : Arm64Op::kStp;
                return ins;
            } else {
                uint32_t scale = size + 2u; // 4, 8, 16 bytes
                ins.memSize = static_cast<uint8_t>(1u << scale);
                ins.imm = static_cast<uint64_t>(imm7 << scale);
                ins.op = L ? Arm64Op::kLdpVec : Arm64Op::kStpVec;
                return ins;
            }
        }

        // 3d. Load/Store Register (Unsigned imm, Unscaled, Pre/Post-index, Register offset, Atomic)
        if (op1 == 0x3u) {
            const uint32_t opc = bits(raw, 23, 22);
            if (V == 0) {
                // Check LSE Atomic memory ops FIRST (before opc==3 && size==3 check, because
                // LDADDAL/SWPAL have A=1,R=1 in bits[23:22] == 3 with size == 3!)
                if (bits(raw, 24, 24) == 0u && bits(raw, 21, 21) == 1u && bits(raw, 11, 10) == 0u) {
                    ins.rm = static_cast<uint8_t>(bits(raw, 20, 16)); // Rs
                    ins.memSize = static_cast<uint8_t>(1u << size);
                    ins.is64 = (size == 3) ? 1 : 0;
                    if (bits(raw, 15, 15) == 0u) {
                        // LDADD(0)/LDCLR(1)/LDEOR(2)/LDSET(3)/LDSMAX(4)/LDSMIN(5)/LDUMAX(6)/LDUMIN(7)
                        ins.extType = static_cast<uint8_t>(bits(raw, 14, 12));
                        ins.op = Arm64Op::kLdadd;
                        return ins;
                    }
                    if (bits(raw, 15, 12) == 0x8u) {
                        // SWP / SWPA / SWPL / SWPAL
                        ins.extType = 8;
                        ins.op = Arm64Op::kLdadd;
                        return ins;
                    }
                    return ins;
                }
                // Determine load/store, size, signedness
                bool isLoad = false;
                uint8_t msz = static_cast<uint8_t>(1u << size);
                uint8_t msigned = 0;
                uint8_t d64 = (size == 3) ? 1 : 0;
                if (opc == 0) { isLoad = false; }
                else if (opc == 1) { isLoad = true; }
                else if (opc == 2) {
                    if (size == 3) {
                        ins.op = Arm64Op::kNop; // PRFM
                        return ins;
                    }
                    isLoad = true; msigned = 1; d64 = 1;
                } else { // opc == 3
                    if (size == 3) return ins;
                    isLoad = true; msigned = 1; d64 = 0;
                }
                ins.memSize = msz;
                ins.memSigned = msigned;
                ins.is64 = d64;

                if (bits(raw, 24, 24) == 1u) {
                    // Unsigned offset
                    uint64_t imm12 = bits(raw, 21, 10);
                    ins.imm = imm12 << size;
                    ins.writeback = 0;
                    ins.op = isLoad ? Arm64Op::kLdrImm : Arm64Op::kStrImm;
                    return ins;
                }
                if (bits(raw, 21, 21) == 0u) {
                    // Unscaled (00), Post-index (01), Pre-index (11)
                    const uint32_t sub = bits(raw, 11, 10);
                    int64_t imm9 = signExtend(bits(raw, 20, 12), 9);
                    ins.imm = static_cast<uint64_t>(imm9);
                    if (sub == 0 || sub == 2) ins.writeback = 0;
                    else if (sub == 1) ins.writeback = 2;
                    else ins.writeback = 1;
                    ins.op = isLoad ? Arm64Op::kLdrImm : Arm64Op::kStrImm;
                    return ins;
                }
                // bit 21 == 1: Register offset
                const uint32_t sub = bits(raw, 11, 10);
                if (sub == 2u) {
                    // Register offset: LDR/STR Rt, [Rn, Rm, ext #S]
                    ins.rm = static_cast<uint8_t>(bits(raw, 20, 16));
                    ins.extType = static_cast<uint8_t>(bits(raw, 15, 13));
                    ins.shiftAmt = static_cast<uint8_t>(bits(raw, 12, 12) ? size : 0u);
                    ins.op = isLoad ? Arm64Op::kLdrReg : Arm64Op::kStrReg;
                    return ins;
                }
            } else {
                // SIMD/FP single register load/store (1/2/4/8/16 bytes)
                bool isLoad = (opc & 1u) != 0;
                uint32_t scale = size + ((opc & 2u) ? 4u : 0u);
                if (scale > 4) return ins;
                ins.memSize = static_cast<uint8_t>(1u << scale);
                if (bits(raw, 24, 24) == 1u) {
                    ins.imm = static_cast<uint64_t>(bits(raw, 21, 10)) << scale;
                    ins.writeback = 0;
                    ins.op = isLoad ? Arm64Op::kLdrVecImm : Arm64Op::kStrVecImm;
                    return ins;
                }
                if (bits(raw, 21, 21) == 0u) {
                    const uint32_t sub = bits(raw, 11, 10);
                    ins.imm = static_cast<uint64_t>(signExtend(bits(raw, 20, 12), 9));
                    if (sub == 0) ins.writeback = 0;
                    else if (sub == 1) ins.writeback = 2;
                    else if (sub == 3) ins.writeback = 1;
                    else return ins;
                    ins.op = isLoad ? Arm64Op::kLdrVecImm : Arm64Op::kStrVecImm;
                    return ins;
                }
                if (bits(raw, 21, 21) == 1u && bits(raw, 11, 10) == 2u) {
                    // SIMD/FP Register offset: LDR/STR Bt/Ht/St/Dt/Qt, [Rn, Rm, ext #S]
                    ins.rm = static_cast<uint8_t>(bits(raw, 20, 16));
                    ins.extType = static_cast<uint8_t>(bits(raw, 15, 13));
                    ins.shiftAmt = static_cast<uint8_t>(bits(raw, 12, 12) ? scale : 0u);
                    ins.op = isLoad ? Arm64Op::kLdrVecReg : Arm64Op::kStrVecReg;
                    return ins;
                }
            }
        }
        return ins;
    }

    // =========================================================================
    // 4. Data Processing -- Register (op0 = x101)
    // =========================================================================
    if ((op0 & 0x7u) == 0x5u) {
        const uint32_t sf = bits(raw, 31, 31);
        const uint32_t op1 = bits(raw, 28, 28);
        const uint32_t op2 = bits(raw, 24, 21);
        ins.is64 = static_cast<uint8_t>(sf);
        ins.rd = static_cast<uint8_t>(bits(raw, 4, 0));
        ins.rn = static_cast<uint8_t>(bits(raw, 9, 5));
        ins.rm = static_cast<uint8_t>(bits(raw, 20, 16));

        if (op1 == 0u) {
            if ((op2 & 0x8u) == 0u) {
                // Logical (shifted register): AND/BIC/ORR/ORN/EOR/EON/ANDS/BICS
                const uint32_t opc = bits(raw, 30, 29);
                ins.shiftType = static_cast<uint8_t>(bits(raw, 23, 22));
                ins.invRm = static_cast<uint8_t>(bits(raw, 21, 21));
                ins.shiftAmt = static_cast<uint8_t>(bits(raw, 15, 10));
                if (opc == 0) ins.op = Arm64Op::kAndReg;
                else if (opc == 1) ins.op = Arm64Op::kOrrReg;
                else if (opc == 2) ins.op = Arm64Op::kEorReg;
                else { ins.op = Arm64Op::kAndReg; ins.setFlags = 1; }
                return ins;
            }
            if ((op2 & 0x9u) == 0x8u) {
                // Add/subtract (shifted register)
                ins.op = bits(raw, 30, 30) ? Arm64Op::kSubReg : Arm64Op::kAddReg;
                ins.setFlags = static_cast<uint8_t>(bits(raw, 29, 29));
                ins.shiftType = static_cast<uint8_t>(bits(raw, 23, 22));
                ins.shiftAmt = static_cast<uint8_t>(bits(raw, 15, 10));
                return ins;
            }
            if ((op2 & 0x9u) == 0x9u) {
                // Add/subtract (extended register)
                ins.op = bits(raw, 30, 30) ? Arm64Op::kSubExt : Arm64Op::kAddExt;
                ins.setFlags = static_cast<uint8_t>(bits(raw, 29, 29));
                ins.extType = static_cast<uint8_t>(bits(raw, 15, 13));
                ins.shiftAmt = static_cast<uint8_t>(bits(raw, 12, 10));
                return ins;
            }
        } else {
            // op1 == 1
            if (op2 == 0x0u && bits(raw, 15, 10) == 0u) {
                // Add/subtract with carry: ADC / ADCS / SBC / SBCS
                ins.op = bits(raw, 30, 30) ? Arm64Op::kSbc : Arm64Op::kAdc;
                ins.setFlags = static_cast<uint8_t>(bits(raw, 29, 29));
                return ins;
            }
            if (op2 == 0x2u) {
                // Conditional compare (register / immediate)
                const uint32_t isSub = bits(raw, 30, 30);
                const uint32_t isImm = bits(raw, 11, 11);
                ins.cond = static_cast<uint8_t>(bits(raw, 15, 12));
                ins.imm = bits(raw, 3, 0); // nzcv fallback value
                if (isImm) {
                    ins.rm = static_cast<uint8_t>(bits(raw, 20, 16)); // imm5
                    ins.op = isSub ? Arm64Op::kCcmpImm : Arm64Op::kCcmnImm;
                } else {
                    ins.op = isSub ? Arm64Op::kCcmpReg : Arm64Op::kCcmnReg;
                }
                return ins;
            }
            if (op2 == 0x4u) {
                // Conditional select: CSEL / CSINC / CSINV / CSNEG
                const uint32_t isSub = bits(raw, 30, 30);
                const uint32_t o2 = bits(raw, 10, 10);
                ins.cond = static_cast<uint8_t>(bits(raw, 15, 12));
                if (!isSub && !o2) ins.op = Arm64Op::kCsel;
                else if (!isSub && o2) ins.op = Arm64Op::kCsinc;
                else if (isSub && !o2) ins.op = Arm64Op::kCsinv;
                else ins.op = Arm64Op::kCsneg;
                return ins;
            }
            if (op2 == 0x6u) {
                const uint32_t S = bits(raw, 29, 29);
                const uint32_t is1Src = bits(raw, 30, 30);
                const uint32_t opcode = bits(raw, 15, 10);
                if (!S && !is1Src) {
                    // Data processing (2 source): UDIV/SDIV/LSLV/LSRV/ASRV/RORV
                    if (opcode == 2) ins.op = Arm64Op::kUdiv;
                    else if (opcode == 3) ins.op = Arm64Op::kSdiv;
                    else if (opcode == 8) ins.op = Arm64Op::kLslv;
                    else if (opcode == 9) ins.op = Arm64Op::kLsrv;
                    else if (opcode == 10) ins.op = Arm64Op::kAsrv;
                    else if (opcode == 11) ins.op = Arm64Op::kRorv;
                    else if (opcode >= 16 && opcode <= 23) {
                        ins.op = Arm64Op::kCrc32;
                        ins.imm = opcode - 16;
                    }
                    return ins;
                }
                if (!S && is1Src) {
                    // Data processing (1 source): RBIT / REV16 / REV32 / REV / CLZ
                    if (opcode == 0) { ins.op = Arm64Op::kRbit; return ins; }
                    if (opcode == 1) { ins.op = Arm64Op::kRev; ins.imm = 1; return ins; }
                    if (opcode == 2) { ins.op = Arm64Op::kRev; ins.imm = sf ? 2 : 0; return ins; }
                    if (opcode == 3) { ins.op = Arm64Op::kRev; ins.imm = 0; return ins; }
                    if (opcode == 4) { ins.op = Arm64Op::kClz; return ins; }
                }
            }
            if ((op2 & 0x8u) == 0x8u) {
                // Data processing (3 source): MADD / MSUB / SMADDL / UMADDL / SMULH / UMULH
                const uint32_t op31 = bits(raw, 23, 21);
                const uint32_t o0 = bits(raw, 15, 15);
                ins.ra = static_cast<uint8_t>(bits(raw, 14, 10));
                if (op31 == 0) ins.op = o0 ? Arm64Op::kMsub : Arm64Op::kMadd;
                else if (op31 == 1 && sf) ins.op = o0 ? Arm64Op::kSmsubl : Arm64Op::kSmaddl;
                else if (op31 == 2 && sf && !o0) ins.op = Arm64Op::kSmulh;
                else if (op31 == 5 && sf) ins.op = o0 ? Arm64Op::kUmsubl : Arm64Op::kUmaddl;
                else if (op31 == 6 && sf && !o0) ins.op = Arm64Op::kUmulh;
                return ins;
            }
        }
        return ins;
    }

    // =========================================================================
    // 5. Scalar FP & Advanced SIMD (NEON) Data Processing (op0 = x111)
    // =========================================================================
    if ((op0 & 0x7u) == 0x7u) {
        ins.rd = static_cast<uint8_t>(bits(raw, 4, 0));
        ins.rn = static_cast<uint8_t>(bits(raw, 9, 5));
        ins.rm = static_cast<uint8_t>(bits(raw, 20, 16));
        // Fast path for MOVI #0 and ORR Vmov (zero-overhead in Tier 3)
        if ((raw & 0xBFFFFFE0u) == 0x0F000400u || (raw & 0xBFFFFFE0u) == 0x2F00E400u) {
            ins.op = Arm64Op::kDupVec;
            ins.rn = 31;
            ins.memSize = 1;
            return ins;
        }
        if ((raw & 0xBFE0FC00u) == 0x0EA01C00u && ins.rn == ins.rm) {
            ins.op = Arm64Op::kVecMov;
            return ins;
        }
        // Full Scalar FP & ASIMD dispatcher
        if (isSupportedFpSimdInsn(raw)) {
            ins.op = Arm64Op::kFpSimd;
            return ins;
        }
    }

    return ins;
}

} // namespace arm64_jit
