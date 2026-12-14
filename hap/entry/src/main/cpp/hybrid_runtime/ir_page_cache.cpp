/* SPDX-License-Identifier: MIT */
#include "hybrid_internal.h"
#include "hybrid_linker.h"

namespace svbox_hr {

constexpr uint32_t kIrPoolPages = 65536u; // 256 MiB of ARM64 code, demand-paged (~1 GiB virtual)
constexpr uint32_t kIrHtSets    = 16384u; // 8-way set associative = 131072 fast lock-free slots
constexpr uint32_t kIrHtWays    = 8u;

static HrLock g_ir_lock{};
static volatile uint32_t g_ir_epoch = 1u;
static IrPage* g_ir_pool = nullptr;
static uint32_t g_ir_pool_cap = 0u;
static uint32_t g_ir_pool_used = 0u;
static IrPage* g_ir_ht[kIrHtSets][kIrHtWays];
static IrPage* g_ir_overflow[kIrHtSets];

static inline uint8_t decSrcReg(uint32_t r, bool spOn31 = false) {
    return (r == 31u) ? (spOn31 ? 31u : 32u) : static_cast<uint8_t>(r);
}

static inline uint8_t decDstReg(uint32_t r, bool spOn31 = false) {
    return (r == 31u) ? (spOn31 ? 31u : 33u) : static_cast<uint8_t>(r);
}

void invalidateIrPages(uintptr_t lo, uintptr_t hi) {
    if (lo >= hi) return;
    lock_acquire(&g_ir_lock);
    uint64_t pLo = static_cast<uint64_t>(lo) & ~4095ULL;
    uint64_t pHi = (static_cast<uint64_t>(hi) + 4095ULL) & ~4095ULL;
    uint64_t pages = (pHi - pLo) >> 12;
    if (pages >= kIrHtSets) {
        for (uint32_t s = 0; s < kIrHtSets; ++s) {
            for (uint32_t w = 0; w < kIrHtWays; ++w) {
                __atomic_store_n(&g_ir_ht[s][w], static_cast<IrPage*>(nullptr), __ATOMIC_RELEASE);
            }
            __atomic_store_n(&g_ir_overflow[s], static_cast<IrPage*>(nullptr), __ATOMIC_RELEASE);
        }
    } else {
        for (uint64_t p = pLo; p < pHi; p += 4096ULL) {
            uint32_t s = static_cast<uint32_t>((p >> 12) ^ (p >> 26)) & (kIrHtSets - 1u);
            for (uint32_t w = 0; w < kIrHtWays; ++w) {
                IrPage* cur = g_ir_ht[s][w];
                if (cur && cur->pageVa == p) {
                    __atomic_store_n(&g_ir_ht[s][w], static_cast<IrPage*>(nullptr), __ATOMIC_RELEASE);
                }
            }
            // Clear overflow bucket if any matching page resides in it (rare; safe to drop chain)
            IrPage* ov = g_ir_overflow[s];
            while (ov) {
                if (ov->pageVa == p) {
                    __atomic_store_n(&g_ir_overflow[s], static_cast<IrPage*>(nullptr), __ATOMIC_RELEASE);
                    break;
                }
                ov = ov->overflowNext;
            }
        }
    }
    __atomic_fetch_add(&g_ir_epoch, 1u, __ATOMIC_RELEASE);
    bumpTrampCacheEpoch();
    lock_release(&g_ir_lock);
    superblockPackInvalidateRange(lo, hi);
}

static inline void setIr(IrInsn& out, IrOp op, uint8_t rd = 33, uint8_t rn = 32,
                         uint8_t rm = 32, uint8_t aux = 0, int64_t imm = 0,
                         uint8_t aux2 = 0, uint8_t aux3 = 0) {
    out.asmOp = static_cast<uint16_t>(op);
    out.rd = rd;
    out.rn = rn;
    out.rm = rm;
    out.aux = aux;
    out.aux2 = aux2;
    out.aux3 = aux3;
    out.imm = imm;
}

void decodeOneToIr(uint32_t raw, uint64_t pc, IrInsn& out) {
    switch ((raw >> 25) & 0xFu) {
    case 10u:
    case 11u: {
        // Pure NOP / YIELD / WFE / WFI / BTI (NOT PAC hints!)
        if ((raw & 0xFFFFF01Fu) == 0xD503201Fu) {
            switch (raw) {
                case 0xD503233Fu: case 0xD50323BFu: case 0xD503231Fu: case 0xD503239Fu:
                case 0xD503211Fu: case 0xD503219Fu: case 0xD503237Fu: case 0xD50323FFu:
                case 0xD503235Fu: case 0xD50323DFu: case 0xD503215Fu: case 0xD50321DFu:
                case 0xD50320FFu:
                    setIr(out, IR_FALLBACK);
                    return;
                default:
                    setIr(out, IR_NOP);
                    return;
            }
        }
        if ((raw & 0xFFFFF09Fu) == 0xD503309Fu || (raw & 0xFFFFF0FFu) == 0xD503305Fu) {
            setIr(out, IR_NOP);
            return;
        }
        // B / BL
        if ((raw & 0x7C000000u) == 0x14000000u) {
            bool isLink = (raw >> 31) != 0;
            int64_t off = sext(raw & 0x03FFFFFFu, 26) << 2;
            setIr(out, isLink ? IR_BL : IR_B, 33, 32, 32, 0, static_cast<int64_t>(pc) + off);
            return;
        }
        // B.cond
        if ((raw & 0xFF000010u) == 0x54000000u) {
            uint8_t cond = static_cast<uint8_t>(raw & 0xFu);
            int64_t off = sext(bits(raw, 23, 5), 19) << 2;
            setIr(out, IR_BCOND, 33, 32, cond, 0, static_cast<int64_t>(pc) + off);
            return;
        }
        // CBZ / CBNZ
        if ((raw & 0x7E000000u) == 0x34000000u) {
            bool is64 = (raw >> 31) != 0;
            bool nz = bits(raw, 24, 24) != 0;
            uint8_t rt = decSrcReg(raw & 31u);
            int64_t off = sext(bits(raw, 23, 5), 19) << 2;
            IrOp op = is64 ? (nz ? IR_CBNZ64 : IR_CBZ64) : (nz ? IR_CBNZ32 : IR_CBZ32);
            setIr(out, op, rt, 32, 32, 0, static_cast<int64_t>(pc) + off);
            return;
        }
        // TBZ / TBNZ
        if ((raw & 0x7E000000u) == 0x36000000u) {
            bool nz = bits(raw, 24, 24) != 0;
            uint8_t bit = static_cast<uint8_t>(((raw >> 31) << 5) | bits(raw, 23, 19));
            uint8_t rt = decSrcReg(raw & 31u);
            int64_t off = sext(bits(raw, 18, 5), 14) << 2;
            setIr(out, nz ? IR_TBNZ : IR_TBZ, rt, 32, 32, bit, static_cast<int64_t>(pc) + off);
            return;
        }
        // BR / BLR / RET
        if ((raw & 0xFE1FFC1Fu) == 0xD61F0000u) {
            uint32_t op = bits(raw, 22, 21);
            uint8_t rn = decSrcReg(bits(raw, 9, 5));
            if (op == 0u) setIr(out, IR_BR, 33, rn);
            else if (op == 1u) setIr(out, IR_BLR, 33, rn);
            else if (op == 2u) setIr(out, IR_RET, 33, rn);
            else setIr(out, IR_FALLBACK);
            return;
        }
        setIr(out, IR_FALLBACK);
        return;
    }

    case 8u:
    case 9u: {
        // ADR / ADRP
        if ((raw & 0x1F000000u) == 0x10000000u) {
            bool isPage = (raw >> 31) != 0;
            uint32_t immhi = bits(raw, 23, 5);
            uint32_t immlo = bits(raw, 30, 29);
            int64_t imm = sext((immhi << 2) | immlo, 21);
            uint64_t val = isPage ? ((pc & ~4095ULL) + static_cast<uint64_t>(imm << 12))
                                  : static_cast<uint64_t>(static_cast<int64_t>(pc) + imm);
            setIr(out, IR_MOV_IMM64, decDstReg(raw & 31u), 32, 32, isPage ? 1u : 0u, static_cast<int64_t>(val));
            return;
        }
        // ADD / SUB immediate
        if ((raw & 0x1F800000u) == 0x11000000u) {
            bool is64 = (raw >> 31) != 0;
            bool isSub = bits(raw, 30, 30) != 0;
            bool setF = bits(raw, 29, 29) != 0;
            uint64_t imm = static_cast<uint64_t>(bits(raw, 21, 10)) << (bits(raw, 22, 22) ? 12u : 0u);
            uint8_t rn = decSrcReg(bits(raw, 9, 5), true);
            uint8_t rd = decDstReg(raw & 31u, !setF);
            // MOV Xd, Xn (ADD Xd, Xn, #0)
            if (!isSub && !setF && imm == 0) {
                setIr(out, is64 ? IR_MOV_REG64 : IR_MOV_REG32, rd, 32, rn);
                return;
            }
            IrOp op;
            if (is64) op = setF ? (isSub ? IR_SUBS_IMM64 : IR_ADDS_IMM64) : (isSub ? IR_SUB_IMM64 : IR_ADD_IMM64);
            else      op = setF ? (isSub ? IR_SUBS_IMM32 : IR_ADDS_IMM32) : (isSub ? IR_SUB_IMM32 : IR_ADD_IMM32);
            setIr(out, op, rd, rn, 32, 0, static_cast<int64_t>(imm));
            return;
        }
        // MOVN / MOVZ / MOVK
        if ((raw & 0x1F800000u) == 0x12800000u) {
            bool is64 = (raw >> 31) != 0;
            uint32_t opc = bits(raw, 30, 29);
            uint32_t hw = bits(raw, 22, 21);
            uint64_t imm16 = bits(raw, 20, 5);
            uint32_t shift = hw * 16u;
            uint8_t rd = decDstReg(raw & 31u);
            if (opc == 0u) { // MOVN
                uint64_t v = ~(imm16 << shift);
                if (!is64) v = static_cast<uint32_t>(v);
                setIr(out, IR_MOV_IMM64, rd, 32, 32, 0, static_cast<int64_t>(v));
                return;
            } else if (opc == 2u) { // MOVZ
                uint64_t v = imm16 << shift;
                if (!is64) v = static_cast<uint32_t>(v);
                setIr(out, IR_MOV_IMM64, rd, 32, 32, 0, static_cast<int64_t>(v));
                return;
            } else if (opc == 3u) { // MOVK
                setIr(out, is64 ? IR_MOVK64 : IR_MOVK32, rd, decSrcReg(raw & 31u), 32,
                      static_cast<uint8_t>(shift), static_cast<int64_t>(imm16 << shift));
                return;
            }
            setIr(out, IR_FALLBACK);
            return;
        }
        // Logical immediate (AND/ORR/EOR/ANDS) — pre-decode bitmask ONCE!
        if ((raw & 0x1F800000u) == 0x12000000u) {
            bool is64 = (raw >> 31) != 0;
            uint32_t opc = bits(raw, 30, 29);
            uint64_t imm = decodeBitmask(bits(raw, 22, 22), bits(raw, 15, 10), bits(raw, 21, 16), is64);
            uint8_t rn = decSrcReg(bits(raw, 9, 5));
            uint8_t rd = decDstReg(raw & 31u, opc != 3u);
            static const IrOp kOps64[4] = { IR_AND_IMM64, IR_ORR_IMM64, IR_EOR_IMM64, IR_ANDS_IMM64 };
            static const IrOp kOps32[4] = { IR_AND_IMM32, IR_ORR_IMM32, IR_EOR_IMM32, IR_ANDS_IMM32 };
            setIr(out, is64 ? kOps64[opc] : kOps32[opc], rd, rn, 32, 0, static_cast<int64_t>(imm));
            return;
        }
        // UBFM / SBFM (common LSL, LSR, ASR, UBFX, SBFX, UXTB/H, SXTB/H/W)
        if ((raw & 0x1F800000u) == 0x13000000u) {
            bool is64 = (raw >> 31) != 0;
            uint32_t opc = bits(raw, 30, 29);
            uint32_t immr = bits(raw, 21, 16);
            uint32_t imms = bits(raw, 15, 10);
            uint8_t rn = decSrcReg(bits(raw, 9, 5));
            uint8_t rd = decDstReg(raw & 31u);
            uint32_t maxS = is64 ? 63u : 31u;
            if (opc == 2u) { // UBFM
                if (imms == maxS) { // LSR imm
                    setIr(out, is64 ? IR_LSR_IMM64 : IR_LSR_IMM32, rd, rn, 32, static_cast<uint8_t>(immr));
                    return;
                }
                if (imms + 1u == immr) { // LSL imm
                    setIr(out, is64 ? IR_LSL_IMM64 : IR_LSL_IMM32, rd, rn, 32, static_cast<uint8_t>((maxS + 1u) - immr));
                    return;
                }
                if (imms >= immr) { // UBFX (width = imms - immr + 1)
                    uint32_t width = imms - immr + 1u;
                    uint64_t mask = (width == 64u) ? ~0ULL : ((1ULL << width) - 1ULL);
                    setIr(out, is64 ? IR_UBFX64 : IR_UBFX32, rd, rn, 32, static_cast<uint8_t>(immr), static_cast<int64_t>(mask));
                    return;
                }
            } else if (opc == 0u) { // SBFM
                if (imms == maxS) { // ASR imm
                    setIr(out, is64 ? IR_ASR_IMM64 : IR_ASR_IMM32, rd, rn, 32, static_cast<uint8_t>(immr));
                    return;
                }
                if (imms >= immr) { // SBFX (width = imms - immr + 1)
                    uint32_t width = imms - immr + 1u;
                    uint32_t regW = is64 ? 64u : 32u;
                    uint8_t lshift = static_cast<uint8_t>(regW - (immr + width));
                    uint8_t rshift = static_cast<uint8_t>(regW - width);
                    setIr(out, is64 ? IR_SBFX64 : IR_SBFX32, rd, rn, rshift, lshift);
                    return;
                }
            }
            setIr(out, IR_FALLBACK);
            return;
        }
        setIr(out, IR_FALLBACK);
        return;
    }

    case 5u:
    case 13u: {
        // ADD / SUB shifted register
        if ((raw & 0x1F200000u) == 0x0B000000u) {
            bool is64 = (raw >> 31) != 0;
            bool isSub = bits(raw, 30, 30) != 0;
            bool setF = bits(raw, 29, 29) != 0;
            uint8_t stype = static_cast<uint8_t>(bits(raw, 23, 22));
            uint8_t rm = decSrcReg(bits(raw, 20, 16));
            uint8_t samt = static_cast<uint8_t>(bits(raw, 15, 10));
            uint8_t rn = decSrcReg(bits(raw, 9, 5));
            uint8_t rd = decDstReg(raw & 31u);
            if (samt == 0) {
                IrOp op;
                if (is64) op = setF ? (isSub ? IR_SUBS_REG64 : IR_ADDS_REG64) : (isSub ? IR_SUB_REG64 : IR_ADD_REG64);
                else      op = setF ? (isSub ? IR_SUBS_REG32 : IR_ADDS_REG32) : (isSub ? IR_SUB_REG32 : IR_ADD_REG32);
                setIr(out, op, rd, rn, rm);
                return;
            }
            if (is64) {
                IrOp op = setF ? (isSub ? IR_SUBS_SHREG64 : IR_ADDS_SHREG64) : (isSub ? IR_SUB_SHREG64 : IR_ADD_SHREG64);
                setIr(out, op, rd, rn, rm, static_cast<uint8_t>((stype << 6) | (samt & 63u)));
                return;
            }
            setIr(out, IR_FALLBACK);
            return;
        }
        // ADD / SUB extended register (64-bit)
        if ((raw & 0x1F200000u) == 0x0B200000u) {
            bool is64 = (raw >> 31) != 0;
            if (!is64) { setIr(out, IR_FALLBACK); return; }
            bool isSub = bits(raw, 30, 30) != 0;
            bool setF = bits(raw, 29, 29) != 0;
            uint8_t rm = decSrcReg(bits(raw, 20, 16));
            uint8_t opt = static_cast<uint8_t>(bits(raw, 15, 13));
            uint8_t imm3 = static_cast<uint8_t>(bits(raw, 12, 10));
            uint8_t rn = decSrcReg(bits(raw, 9, 5), true);
            uint8_t rd = decDstReg(raw & 31u, !setF);
            IrOp op = setF ? (isSub ? IR_SUBS_EXT64 : IR_ADDS_EXT64) : (isSub ? IR_SUB_EXT64 : IR_ADD_EXT64);
            setIr(out, op, rd, rn, rm, static_cast<uint8_t>((opt << 3) | (imm3 & 7u)));
            return;
        }
        // Logical shifted register (unshifted + shifted fast paths + MOV / MVN!)
        if ((raw & 0x1F000000u) == 0x0A000000u) {
            bool is64 = (raw >> 31) != 0;
            uint32_t opc = bits(raw, 30, 29);
            bool inv = bits(raw, 21, 21) != 0;
            uint8_t stype = static_cast<uint8_t>(bits(raw, 23, 22));
            uint8_t samt = static_cast<uint8_t>(bits(raw, 15, 10));
            uint8_t rm = decSrcReg(bits(raw, 20, 16));
            uint8_t rn = decSrcReg(bits(raw, 9, 5));
            uint8_t rd = decDstReg(raw & 31u);
            if (samt != 0) {
                if (!inv) {
                    if (is64) {
                        static const IrOp kSh64[4] = { IR_AND_SHREG64, IR_ORR_SHREG64, IR_EOR_SHREG64, IR_ANDS_SHREG64 };
                        setIr(out, kSh64[opc], rd, rn, rm, static_cast<uint8_t>((stype << 6) | (samt & 63u)));
                        return;
                    } else if (opc < 3u) {
                        static const IrOp kSh32[3] = { IR_AND_SHREG32, IR_ORR_SHREG32, IR_EOR_SHREG32 };
                        setIr(out, kSh32[opc], rd, rn, rm, static_cast<uint8_t>((stype << 6) | (samt & 31u)));
                        return;
                    }
                }
                setIr(out, IR_FALLBACK);
                return;
            }
            if (!inv) {
                // MOV Xd, Xm (ORR Xd, XZR, Xm)
                if (opc == 1u && rn == 32u) {
                    setIr(out, is64 ? IR_MOV_REG64 : IR_MOV_REG32, rd, 32, rm);
                    return;
                }
                static const IrOp kOps64[4] = { IR_AND_REG64, IR_ORR_REG64, IR_EOR_REG64, IR_ANDS_REG64 };
                static const IrOp kOps32[4] = { IR_AND_REG32, IR_ORR_REG32, IR_EOR_REG32, IR_ANDS_REG32 };
                setIr(out, is64 ? kOps64[opc] : kOps32[opc], rd, rn, rm);
                return;
            } else if (is64 && opc == 0u) {
                setIr(out, IR_BIC_REG64, rd, rn, rm);
                return;
            } else if (is64 && opc == 1u && rn == 32u) {
                setIr(out, IR_MVN_REG64, rd, 32, rm);
                return;
            }
            setIr(out, IR_FALLBACK);
            return;
        }
        // Conditional select (CSEL / CSINC / CSINV / CSNEG)
        if ((raw & 0x1FE00800u) == 0x1A800000u) {
            bool is64 = (raw >> 31) != 0;
            bool isInv = bits(raw, 30, 30) != 0;
            bool isInc = bits(raw, 10, 10) != 0;
            uint8_t rm = decSrcReg(bits(raw, 20, 16));
            uint8_t cond = static_cast<uint8_t>(bits(raw, 15, 12));
            uint8_t rn = decSrcReg(bits(raw, 9, 5));
            uint8_t rd = decDstReg(raw & 31u);
            if (is64) {
                IrOp op = isInv ? (isInc ? IR_CSNEG64 : IR_CSINV64) : (isInc ? IR_CSINC64 : IR_CSEL64);
                setIr(out, op, rd, rn, rm, cond);
                return;
            } else if (!isInv) {
                setIr(out, isInc ? IR_CSINC32 : IR_CSEL32, rd, rn, rm, cond);
                return;
            }
            setIr(out, IR_FALLBACK);
            return;
        }
        // Data-processing 2-source (UDIV/SDIV/LSLV/LSRV/ASRV)
        if ((raw & 0x5FE00000u) == 0x1AC00000u) {
            bool is64 = (raw >> 31) != 0;
            uint32_t op2 = bits(raw, 15, 10);
            uint8_t rm = decSrcReg(bits(raw, 20, 16));
            uint8_t rn = decSrcReg(bits(raw, 9, 5));
            uint8_t rd = decDstReg(raw & 31u);
            if (op2 == 2u) { setIr(out, is64 ? IR_UDIV64 : IR_UDIV32, rd, rn, rm); return; }
            if (op2 == 3u) { setIr(out, is64 ? IR_SDIV64 : IR_SDIV32, rd, rn, rm); return; }
            if (op2 == 8u) { setIr(out, is64 ? IR_LSLV64 : IR_LSLV32, rd, rn, rm); return; }
            if (op2 == 9u) { setIr(out, is64 ? IR_LSRV64 : IR_LSRV32, rd, rn, rm); return; }
            if (op2 == 10u) { setIr(out, is64 ? IR_ASRV64 : IR_ASRV32, rd, rn, rm); return; }
            setIr(out, IR_FALLBACK);
            return;
        }
        // MADD / MSUB (3-source)
        if ((raw & 0x1F000000u) == 0x1B000000u && bits(raw, 23, 21) == 0u) {
            bool is64 = (raw >> 31) != 0;
            bool o0 = bits(raw, 15, 15) != 0;
            uint8_t rm = decSrcReg(bits(raw, 20, 16));
            uint8_t ra = decSrcReg(bits(raw, 14, 10));
            uint8_t rn = decSrcReg(bits(raw, 9, 5));
            uint8_t rd = decDstReg(raw & 31u);
            IrOp op = is64 ? (o0 ? IR_MSUB64 : IR_MADD64) : (o0 ? IR_MSUB32 : IR_MADD32);
            setIr(out, op, rd, rn, rm, ra);
            return;
        }
        setIr(out, IR_FALLBACK);
        return;
    }

    case 4u:
    case 6u:
    case 12u:
    case 14u: {
        // Load/Store Pair (LDP / STP integer 64/32 + vector Q/D)
        if ((raw & 0x3A000000u) == 0x28000000u) {
            uint32_t opc = bits(raw, 31, 30);
            bool isVec = bits(raw, 26, 26) != 0;
            uint32_t idxMode = bits(raw, 24, 23); // 0=NP, 1=post, 2=signed, 3=pre
            bool isLoad = bits(raw, 22, 22) != 0;
            int64_t imm7 = sext(bits(raw, 21, 15), 7);
            if (isVec) {
                if ((idxMode == 0u || idxMode == 2u) && (opc == 1u || opc == 2u)) {
                    uint8_t rt = static_cast<uint8_t>(raw & 31u);
                    uint8_t rn = decSrcReg(bits(raw, 9, 5), true);
                    uint8_t rt2 = static_cast<uint8_t>(bits(raw, 14, 10));
                    int64_t off = imm7 * (opc == 2u ? 16 : 8);
                    IrOp op = (opc == 2u) ? (isLoad ? IR_LDPQ_IMM : IR_STPQ_IMM)
                                          : (isLoad ? IR_LDPD_IMM : IR_STPD_IMM);
                    setIr(out, op, rt, rn, rt2, 0, off);
                    return;
                }
                setIr(out, IR_FALLBACK);
                return;
            }
            if (opc == 1u || opc == 3u) { setIr(out, IR_FALLBACK); return; }
            bool is64 = (opc == 2u);
            int64_t off = imm7 * (is64 ? 8 : 4);
            uint8_t rt2 = isLoad ? decDstReg(bits(raw, 14, 10)) : decSrcReg(bits(raw, 14, 10));
            uint8_t rn = decSrcReg(bits(raw, 9, 5), true);
            uint8_t rt = isLoad ? decDstReg(raw & 31u) : decSrcReg(raw & 31u);
            IrOp op;
            if (is64) {
                if (isLoad) op = (idxMode == 1u) ? IR_LDP64_POST : (idxMode == 3u ? IR_LDP64_PRE : IR_LDP64);
                else        op = (idxMode == 1u) ? IR_STP64_POST : (idxMode == 3u ? IR_STP64_PRE : IR_STP64);
            } else {
                if (isLoad) op = (idxMode == 1u) ? IR_LDP32_POST : (idxMode == 3u ? IR_LDP32_PRE : IR_LDP32);
                else        op = (idxMode == 1u) ? IR_STP32_POST : (idxMode == 3u ? IR_STP32_PRE : IR_STP32);
            }
            setIr(out, op, rt, rn, rt2, 0, off);
            return;
        }
        // Load/Store Register (unsigned imm, unscaled/pre/post imm, reg offset)
        if ((raw & 0x3B000000u) == 0x39000000u ||
            (raw & 0x3B200000u) == 0x38000000u ||
            (raw & 0x3B200C00u) == 0x38200800u) {
            uint32_t sizeF = bits(raw, 31, 30);
            bool isVec = bits(raw, 26, 26) != 0;
            uint32_t opc = bits(raw, 23, 22);
            if (!isVec && sizeF == 3u && opc == 2u) { setIr(out, IR_NOP); return; } // PRFM
            uint8_t rn = decSrcReg(bits(raw, 9, 5), true);
            uint32_t rtRaw = raw & 31u;
            uint32_t memSz = 1u << sizeF;
            if (isVec && (opc & 2u)) {
                if (sizeF != 0u) { setIr(out, IR_FALLBACK); return; }
                memSz = 16u;
            }
            bool isLoad = isVec ? ((opc & 1u) != 0) : (opc != 0u);
            bool isUnsignedImm = ((raw & 0x3B000000u) == 0x39000000u);
            bool isRegOff = (!isUnsignedImm && bits(raw, 21, 21) == 1u && bits(raw, 11, 10) == 2u);

            if (isVec) {
                // Fast FP/SIMD unsigned-imm or unscaled load/store (Q/D/S)
                if (isRegOff) { setIr(out, IR_FALLBACK); return; }
                int64_t off = 0;
                if (isUnsignedImm) {
                    off = static_cast<int64_t>(bits(raw, 21, 10)) * static_cast<int64_t>(memSz);
                } else {
                    if (bits(raw, 11, 10) != 0u) { setIr(out, IR_FALLBACK); return; }
                    off = sext(bits(raw, 20, 12), 9);
                }
                IrOp op = IR_FALLBACK;
                if (memSz == 16u) op = isLoad ? IR_LDRQ_IMM : IR_STRQ_IMM;
                else if (memSz == 8u) op = isLoad ? IR_LDRD_IMM : IR_STRD_IMM;
                else if (memSz == 4u) op = isLoad ? IR_LDRS_IMM : IR_STRS_IMM;
                setIr(out, op, static_cast<uint8_t>(rtRaw), rn, 32, 0, off);
                return;
            }

            uint8_t rt = isLoad ? decDstReg(rtRaw) : decSrcReg(rtRaw);
            if (isRegOff) {
                if (opc >= 2u) { setIr(out, IR_FALLBACK); return; } // signed reg-off -> fallback
                uint8_t rm = decSrcReg(bits(raw, 20, 16));
                uint8_t opt = static_cast<uint8_t>(bits(raw, 15, 13));
                uint8_t sh = static_cast<uint8_t>(bits(raw, 12, 12) ? sizeF : 0u);
                uint8_t aux = static_cast<uint8_t>((opt << 3) | sh);
                IrOp op = IR_FALLBACK;
                if (sizeF == 3u) op = isLoad ? IR_LDR64_REG : IR_STR64_REG;
                else if (sizeF == 2u) op = isLoad ? IR_LDR32_REG : IR_STR32_REG;
                else if (sizeF == 1u) op = isLoad ? IR_LDR16_REG : IR_STR16_REG;
                else op = isLoad ? IR_LDR8_REG : IR_STR8_REG;
                setIr(out, op, rt, rn, rm, aux);
                return;
            }

            int64_t off = 0;
            uint32_t wb = 0;
            if (isUnsignedImm) {
                off = static_cast<int64_t>(bits(raw, 21, 10)) * static_cast<int64_t>(memSz);
            } else {
                off = sext(bits(raw, 20, 12), 9);
                wb = bits(raw, 11, 10); // 0=unscaled, 1=post, 3=pre
                if (wb == 2u) { setIr(out, IR_FALLBACK); return; }
            }
            if (wb != 0u) {
                if (opc >= 2u) { setIr(out, IR_FALLBACK); return; }
                if (sizeF == 3u) {
                    setIr(out, isLoad ? (wb == 1u ? IR_LDR64_POST : IR_LDR64_PRE)
                                      : (wb == 1u ? IR_STR64_POST : IR_STR64_PRE),
                          rt, rn, 32, 0, off);
                    return;
                }
                if (sizeF == 2u) {
                    setIr(out, isLoad ? (wb == 1u ? IR_LDR32_POST : IR_LDR32_PRE)
                                      : (wb == 1u ? IR_STR32_POST : IR_STR32_PRE),
                          rt, rn, 32, 0, off);
                    return;
                }
                setIr(out, IR_FALLBACK);
                return;
            }
            IrOp op = IR_FALLBACK;
            if (sizeF == 3u) op = isLoad ? IR_LDR64_IMM : IR_STR64_IMM;
            else if (sizeF == 2u) op = (opc == 0u) ? IR_STR32_IMM : (opc == 1u ? IR_LDR32_IMM : IR_LDRSW_IMM);
            else if (sizeF == 1u) op = (opc == 0u) ? IR_STR16_IMM : (opc == 1u ? IR_LDR16_IMM : (opc == 2u ? IR_LDRSH64_IMM : IR_LDRSH32_IMM));
            else                  op = (opc == 0u) ? IR_STR8_IMM  : (opc == 1u ? IR_LDR8_IMM  : (opc == 2u ? IR_LDRSB64_IMM : IR_LDRSB32_IMM));
            setIr(out, op, rt, rn, 32, 0, off);
            return;
        }
        // PC-relative literal load
        if ((raw & 0x3B000000u) == 0x18000000u) {
            uint32_t opc = bits(raw, 31, 30);
            bool isVec = bits(raw, 26, 26) != 0;
            if (isVec) { setIr(out, IR_FALLBACK); return; }
            if (opc == 3u) { setIr(out, IR_NOP); return; } // PRFM literal
            int64_t off = sext(bits(raw, 23, 5), 19) << 2;
            uint8_t rt = decDstReg(raw & 31u);
            IrOp op = (opc == 0u) ? IR_LDR32_LIT : (opc == 1u ? IR_LDR64_LIT : IR_LDRSW_LIT);
            setIr(out, op, rt, 32, 32, 0, static_cast<int64_t>(pc) + off);
            return;
        }
        setIr(out, IR_FALLBACK);
        return;
    }

    case 7u:
    case 15u: {
        // Phase 2: Native Hardware FP/SIMD Fast Ops (zero C++ fallback!)
        // 1. Scalar FP 2-source (FADD/FSUB/FMUL/FDIV S & D): 00011110_ftype_1_Rm_opcode_10_Rn_Rd
        if ((raw & 0xFF200C00u) == 0x1E200800u) {
            uint32_t ftype = bits(raw, 23, 22);
            uint32_t opc = bits(raw, 15, 12);
            if (ftype == 0u || ftype == 1u) {
                uint8_t rd = static_cast<uint8_t>(raw & 31u);
                uint8_t rn = static_cast<uint8_t>(bits(raw, 9, 5));
                uint8_t rm = static_cast<uint8_t>(bits(raw, 20, 16));
                IrOp op = IR_FALLBACK;
                if (opc == 0u)      op = (ftype == 0u) ? IR_FMUL_S : IR_FMUL_D;
                else if (opc == 1u) op = (ftype == 0u) ? IR_FDIV_S : IR_FDIV_D;
                else if (opc == 2u) op = (ftype == 0u) ? IR_FADD_S : IR_FADD_D;
                else if (opc == 3u) op = (ftype == 0u) ? IR_FSUB_S : IR_FSUB_D;
                if (op != IR_FALLBACK) {
                    setIr(out, op, rd, rn, rm);
                    return;
                }
            }
        }
        // 2. Scalar FP FMADD (S & D): 00011111_ftype_0_Rm_0_Ra_Rn_Rd
        if ((raw & 0xFF208000u) == 0x1F000000u) {
            uint32_t ftype = bits(raw, 23, 22);
            if (ftype == 0u || ftype == 1u) {
                uint8_t rd = static_cast<uint8_t>(raw & 31u);
                uint8_t rn = static_cast<uint8_t>(bits(raw, 9, 5));
                uint8_t rm = static_cast<uint8_t>(bits(raw, 20, 16));
                uint8_t ra = static_cast<uint8_t>(bits(raw, 14, 10));
                setIr(out, (ftype == 0u) ? IR_FMADD_S : IR_FMADD_D, rd, rn, rm, ra);
                return;
            }
        }
        // 3. Scalar FP FCMP (S & D, reg or #0.0): 00011110_ftype_1_Rm_00_1000_Rn_opc2
        if ((raw & 0xFF20FC07u) == 0x1E202000u) {
            uint32_t ftype = bits(raw, 23, 22);
            uint32_t opc2 = bits(raw, 4, 3);
            if ((ftype == 0u || ftype == 1u) && (opc2 == 0u || opc2 == 1u)) {
                uint8_t rn = static_cast<uint8_t>(bits(raw, 9, 5));
                uint8_t rm = static_cast<uint8_t>(bits(raw, 20, 16));
                setIr(out, (ftype == 0u) ? IR_FCMP_S : IR_FCMP_D, 33, rn, rm, static_cast<uint8_t>(opc2));
                return;
            }
        }
        // 4. Scalar FP FMOV (reg S & D): 00011110_ftype_1_000000_10000_Rn_Rd
        if ((raw & 0xFF3FFC00u) == 0x1E204000u) {
            uint32_t ftype = bits(raw, 23, 22);
            if (ftype == 0u || ftype == 1u) {
                uint8_t rd = static_cast<uint8_t>(raw & 31u);
                uint8_t rn = static_cast<uint8_t>(bits(raw, 9, 5));
                setIr(out, (ftype == 0u) ? IR_FMOV_S : IR_FMOV_D, rd, rn);
                return;
            }
        }
        // 5. NEON 4S FADD/FSUB/FMUL/FMLA & 16B ORR (MOV Vd.16B, Vn.16B)
        if ((raw & 0xFFE0FC00u) == 0x4E20D400u) { // FADD Vd.4S, Vn.4S, Vm.4S
            setIr(out, IR_FADD_4S, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)), static_cast<uint8_t>(bits(raw, 20, 16)));
            return;
        }
        if ((raw & 0xFFE0FC00u) == 0x4EA0D400u) { // FSUB Vd.4S, Vn.4S, Vm.4S
            setIr(out, IR_FSUB_4S, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)), static_cast<uint8_t>(bits(raw, 20, 16)));
            return;
        }
        if ((raw & 0xFFE0FC00u) == 0x6E20DC00u) { // FMUL Vd.4S, Vn.4S, Vm.4S
            setIr(out, IR_FMUL_4S, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)), static_cast<uint8_t>(bits(raw, 20, 16)));
            return;
        }
        if ((raw & 0xFFE0FC00u) == 0x4E20CC00u) { // FMLA Vd.4S, Vn.4S, Vm.4S
            setIr(out, IR_FMLA_4S, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)), static_cast<uint8_t>(bits(raw, 20, 16)));
            return;
        }
        if ((raw & 0xFFE0FC00u) == 0x4EA01C00u) { // ORR Vd.16B, Vn.16B, Vm.16B
            setIr(out, IR_ORR_16B, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)), static_cast<uint8_t>(bits(raw, 20, 16)));
            return;
        }
        if ((raw & 0xFFE0FC00u) == 0x6E201C00u) { // EOR Vd.16B, Vn.16B, Vm.16B
            setIr(out, IR_EOR_16B, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)), static_cast<uint8_t>(bits(raw, 20, 16)));
            return;
        }
        if ((raw & 0xFFE0FC00u) == 0x4E201C00u) { // AND Vd.16B, Vn.16B, Vm.16B
            setIr(out, IR_AND_16B, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)), static_cast<uint8_t>(bits(raw, 20, 16)));
            return;
        }
        if ((raw & 0xFFE0FC00u) == 0x4E208400u) { // ADD Vd.16B, Vn.16B, Vm.16B
            setIr(out, IR_ADD_16B, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)), static_cast<uint8_t>(bits(raw, 20, 16)));
            return;
        }
        if ((raw & 0xFFE0FC00u) == 0x6E208400u) { // SUB Vd.16B, Vn.16B, Vm.16B
            setIr(out, IR_SUB_16B, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)), static_cast<uint8_t>(bits(raw, 20, 16)));
            return;
        }
        if ((raw & 0xFFE0FC00u) == 0x4EA08400u) { // ADD Vd.4S, Vn.4S, Vm.4S
            setIr(out, IR_ADD_4S, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)), static_cast<uint8_t>(bits(raw, 20, 16)));
            return;
        }
        if ((raw & 0xFFFFFC00u) == 0x6E200800u) { // REV32 Vd.16B, Vn.16B
            setIr(out, IR_REV32_16B, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)));
            return;
        }
        // 6. ARMv8 Hardware Crypto (SHA-256 & AES) — direct-threaded zero-fallback!
        if ((raw & 0xFFE0FC00u) == 0x5E004000u) { // SHA256H Qd, Qn, Vm.4S
            setIr(out, IR_SHA256H, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)), static_cast<uint8_t>(bits(raw, 20, 16)));
            return;
        }
        if ((raw & 0xFFE0FC00u) == 0x5E005000u) { // SHA256H2 Qd, Qn, Vm.4S
            setIr(out, IR_SHA256H2, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)), static_cast<uint8_t>(bits(raw, 20, 16)));
            return;
        }
        if ((raw & 0xFFFFFC00u) == 0x5E282800u) { // SHA256SU0 Vd.4S, Vn.4S
            setIr(out, IR_SHA256SU0, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)));
            return;
        }
        if ((raw & 0xFFE0FC00u) == 0x5E006000u) { // SHA256SU1 Vd.4S, Vn.4S, Vm.4S
            setIr(out, IR_SHA256SU1, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)), static_cast<uint8_t>(bits(raw, 20, 16)));
            return;
        }
        if ((raw & 0xFFFFFC00u) == 0x4E284800u) { // AESE Vd.16B, Vn.16B
            setIr(out, IR_AESE, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)));
            return;
        }
        if ((raw & 0xFFFFFC00u) == 0x4E285800u) { // AESD Vd.16B, Vn.16B
            setIr(out, IR_AESD, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)));
            return;
        }
        if ((raw & 0xFFFFFC00u) == 0x4E286800u) { // AESMC Vd.16B, Vn.16B
            setIr(out, IR_AESMC, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)));
            return;
        }
        if ((raw & 0xFFFFFC00u) == 0x4E287800u) { // AESIMC Vd.16B, Vn.16B
            setIr(out, IR_AESIMC, static_cast<uint8_t>(raw & 31u),
                  static_cast<uint8_t>(bits(raw, 9, 5)));
            return;
        }
        setIr(out, IR_FALLBACK);
        return;
    }

    default:
        setIr(out, IR_FALLBACK);
        return;
    }
}

// External hook for Phase 3 Layer B whole-loop recognizer (superblocks_loops.cpp)
void fuseLayerBLoops(IrInsn* insns, uint32_t maxInsns, uint64_t pageVa);

// Phase 2 Layer A: Greedy Micro-Trace Superblock Fusion Pass.
// CRITICAL INVARIANT: Never modifies slot i+1 or i+2, so any branch jumping into
// the middle of a fused superblock executes the exact single ARM64 instruction!
static void fuseLayerASuperblocks(IrInsn* insns, uint32_t maxInsns) {
    for (uint32_t i = 0; i < maxInsns; ++i) {
        IrInsn& a = insns[i];

        // ---- 3-instruction superblocks ----
        if (i + 2u < maxInsns) {
            const IrInsn& b = insns[i + 1u];
            const IrInsn& c = insns[i + 2u];

            // 1. Prologue: SUB sp, sp, #sz + STP x29, x30, [sp, #o] + ADD x29, sp, #o
            if (a.asmOp == IR_SUB_IMM64 && a.rd == 31u && a.rn == 31u &&
                a.imm > 0 && (a.imm & 15) == 0 && (a.imm >> 4) <= 255 &&
                b.asmOp == IR_STP64 && b.rd == 29u && b.rm == 30u && b.rn == 31u &&
                b.imm >= 0 && (b.imm & 7) == 0 && (b.imm >> 3) <= 255 &&
                c.asmOp == IR_ADD_IMM64 && c.rd == 29u && c.rn == 31u && c.imm == b.imm) {
                setIr(a, IR_SB_PROLOGUE_FP_LR,
                      static_cast<uint8_t>(a.imm >> 4),
                      static_cast<uint8_t>(b.imm >> 3),
                      32u, 1u /* has_add_fp */);
                continue;
            }
            // 2. Epilogue + RET: LDP x29, x30, [sp, #o] + ADD sp, sp, #sz + RET x30
            if (a.asmOp == IR_LDP64 && a.rd == 29u && a.rm == 30u && a.rn == 31u &&
                a.imm >= 0 && (a.imm & 7) == 0 && (a.imm >> 3) <= 255 &&
                b.asmOp == IR_ADD_IMM64 && b.rd == 31u && b.rn == 31u &&
                b.imm > 0 && (b.imm & 15) == 0 && (b.imm >> 4) <= 255 &&
                c.asmOp == IR_RET && c.rn == 30u) {
                setIr(a, IR_SB_EPILOGUE_RET,
                      static_cast<uint8_t>(b.imm >> 4),
                      static_cast<uint8_t>(a.imm >> 3));
                continue;
            }
            // 3. MOV Xd1, Xm1 + MOV Xd2, Xm2 + BL target (safe when d1 != m2)
            if (a.asmOp == IR_MOV_REG64 && b.asmOp == IR_MOV_REG64 && c.asmOp == IR_BL &&
                a.rd < 31u && b.rd < 31u) {
                setIr(a, IR_SB_MOV2_BL, a.rd, a.rm, b.rd, b.rm, c.imm);
                continue;
            }
        }

        // ---- 2-instruction superblocks ----
        if (i + 1u < maxInsns) {
            const IrInsn& b = insns[i + 1u];

            // 4. ADRP Xd, page + ADD Xd, Xd, #imm12 -> IR_MOV_IMM64_SKIP2
            if (a.asmOp == IR_MOV_IMM64 && a.aux == 1u && a.rd < 31u &&
                b.asmOp == IR_ADD_IMM64 && b.rd == a.rd && b.rn == a.rd) {
                a.asmOp = IR_MOV_IMM64_SKIP2;
                a.imm += b.imm;
                continue;
            }
            // 5. ADRP Xn, page + LDR64/32 Xd, [Xn, #off < 4096] -> IR_SB_ADRP_LDR64/32
            if (a.asmOp == IR_MOV_IMM64 && a.aux == 1u && a.rd < 31u &&
                (b.asmOp == IR_LDR64_IMM || b.asmOp == IR_LDR32_IMM) &&
                b.rn == a.rd && b.imm >= 0 && b.imm < 4096) {
                setIr(a, (b.asmOp == IR_LDR64_IMM) ? IR_SB_ADRP_LDR64 : IR_SB_ADRP_LDR32,
                      b.rd, a.rd, 32u, 0u, a.imm + b.imm);
                continue;
            }
            // 6. CMP/SUBS_IMM64/32 + B.cc (hardware flags -> direct b.cc!)
            if ((a.asmOp == IR_SUBS_IMM64 || a.asmOp == IR_SUBS_IMM32) && b.asmOp == IR_BCOND) {
                bool is64 = (a.asmOp == IR_SUBS_IMM64);
                if (a.rd == 33u) { // CMP (rd == XZR)
                    uint64_t uimm = static_cast<uint64_t>(a.imm);
                    if (uimm < 4096u) {
                        setIr(a, is64 ? IR_SB_CMP_IMM64_BCOND : IR_SB_CMP_IMM32_BCOND,
                              33u, a.rn, b.rm /* cond */, 0u /* shift */, b.imm,
                              static_cast<uint8_t>(uimm & 0xFFu),
                              static_cast<uint8_t>((uimm >> 8) & 0xFFu));
                        continue;
                    } else if ((uimm & 0xFFFull) == 0u && (uimm >> 12) < 4096u) {
                        uint32_t hi = static_cast<uint32_t>(uimm >> 12);
                        setIr(a, is64 ? IR_SB_CMP_IMM64_BCOND : IR_SB_CMP_IMM32_BCOND,
                              33u, a.rn, b.rm /* cond */, 12u /* shift */, b.imm,
                              static_cast<uint8_t>(hi & 0xFFu),
                              static_cast<uint8_t>((hi >> 8) & 0xFFu));
                        continue;
                    }
                } else if (a.imm >= 0 && a.imm <= 255) { // Countdown loop SUBS Xd, Xn, #imm8 + B.cc
                    setIr(a, is64 ? IR_SB_SUBS_IMM64_BCOND : IR_SB_SUBS_IMM32_BCOND,
                          a.rd, a.rn, b.rm /* cond */, static_cast<uint8_t>(a.imm), b.imm);
                    continue;
                }
            }
            // 7. CMP_REG64/32 + B.cc
            if ((a.asmOp == IR_SUBS_REG64 || a.asmOp == IR_SUBS_REG32) &&
                a.rd == 33u && b.asmOp == IR_BCOND) {
                setIr(a, (a.asmOp == IR_SUBS_REG64) ? IR_SB_CMP_REG64_BCOND : IR_SB_CMP_REG32_BCOND,
                      33u, a.rn, a.rm, b.rm /* cond */, b.imm);
                continue;
            }
            // 8. LDR64/32 + CBZ/CBNZ (Unity IL2CPP null-check #1 hotspot!)
            if (a.asmOp == IR_LDR64_IMM && (b.asmOp == IR_CBZ64 || b.asmOp == IR_CBNZ64) &&
                a.rd < 31u && b.rd == a.rd &&
                a.imm >= 0 && (a.imm & 7) == 0 && (a.imm >> 3) <= 255) {
                setIr(a, (b.asmOp == IR_CBZ64) ? IR_SB_LDR64_CBZ : IR_SB_LDR64_CBNZ,
                      a.rd, a.rn, 32u, static_cast<uint8_t>(a.imm >> 3), b.imm);
                continue;
            }
            if (a.asmOp == IR_LDR32_IMM && (b.asmOp == IR_CBZ32 || b.asmOp == IR_CBNZ32) &&
                a.rd < 31u && b.rd == a.rd &&
                a.imm >= 0 && (a.imm & 3) == 0 && (a.imm >> 2) <= 255) {
                setIr(a, (b.asmOp == IR_CBZ32) ? IR_SB_LDR32_CBZ : IR_SB_LDR32_CBNZ,
                      a.rd, a.rn, 32u, static_cast<uint8_t>(a.imm >> 2), b.imm);
                continue;
            }
            // 9. Pointer chain: LDR64 Xm, [Xn, #o1*8] + LDR64 Xd, [Xm, #o2*8]
            if (a.asmOp == IR_LDR64_IMM && b.asmOp == IR_LDR64_IMM &&
                a.rd < 31u && b.rn == a.rd &&
                a.imm >= 0 && (a.imm & 7) == 0 && (a.imm >> 3) <= 255 &&
                b.imm >= 0 && (b.imm & 7) == 0 && (b.imm >> 3) <= 255) {
                setIr(a, IR_SB_LDR64_LDR64, b.rd, a.rn, a.rd,
                      static_cast<uint8_t>(a.imm >> 3), 0,
                      static_cast<uint8_t>(b.imm >> 3));
                continue;
            }
            // 10. Consecutive struct stores: STR64 + STR64 (same base rn)
            if (a.asmOp == IR_STR64_IMM && b.asmOp == IR_STR64_IMM &&
                a.rn == b.rn &&
                a.imm >= 0 && (a.imm & 7) == 0 && (a.imm >> 3) <= 255 &&
                b.imm >= 0 && (b.imm & 7) == 0 && (b.imm >> 3) <= 255) {
                setIr(a, IR_SB_STR64_STR64, a.rd, a.rn, b.rd,
                      static_cast<uint8_t>(a.imm >> 3), 0,
                      static_cast<uint8_t>(b.imm >> 3));
                continue;
            }
            // 11. Consecutive STP64 + STP64 (same base rn; reads slot i+1 directly in handler!)
            if (a.asmOp == IR_STP64 && b.asmOp == IR_STP64 && a.rn == b.rn) {
                a.asmOp = IR_SB_STP64_STP64;
                continue;
            }
            // 12. Short prologue without ADD x29: SUB sp, sp, #sz + STP x29, x30, [sp, #o]
            if (a.asmOp == IR_SUB_IMM64 && a.rd == 31u && a.rn == 31u &&
                a.imm > 0 && (a.imm & 15) == 0 && (a.imm >> 4) <= 255 &&
                b.asmOp == IR_STP64 && b.rd == 29u && b.rm == 30u && b.rn == 31u &&
                b.imm >= 0 && (b.imm & 7) == 0 && (b.imm >> 3) <= 255) {
                setIr(a, IR_SB_PROLOGUE_FP_LR,
                      static_cast<uint8_t>(a.imm >> 4),
                      static_cast<uint8_t>(b.imm >> 3),
                      32u, 0u /* no add fp */);
                continue;
            }
            // 13. MOV Xd, Xm + BL target
            if (a.asmOp == IR_MOV_REG64 && b.asmOp == IR_BL && a.rd < 31u) {
                setIr(a, IR_SB_MOV_BL, a.rd, 32u, a.rm, 0u, b.imm);
                continue;
            }
        }
    }
}

__attribute__((noinline)) IrPage* getOrDecodeIrPage(uint64_t pc, uint64_t rangeHi) {
    uint64_t pageVa = pc & ~4095ULL;
    uint32_t s = static_cast<uint32_t>((pageVa >> 12) ^ (pageVa >> 26)) & (kIrHtSets - 1u);
    for (uint32_t w = 0; w < kIrHtWays; ++w) {
        IrPage* cached = __atomic_load_n(&g_ir_ht[s][w], __ATOMIC_ACQUIRE);
        if (cached && cached->pageVa == pageVa) return cached;
    }
    IrPage* ov = __atomic_load_n(&g_ir_overflow[s], __ATOMIC_ACQUIRE);
    while (ov) {
        if (ov->pageVa == pageVa) return ov;
        ov = ov->overflowNext;
    }

    lock_acquire(&g_ir_lock);
    int freeWay = -1;
    for (uint32_t w = 0; w < kIrHtWays; ++w) {
        IrPage* cached = g_ir_ht[s][w];
        if (cached && cached->pageVa == pageVa) {
            lock_release(&g_ir_lock);
            return cached;
        }
        if (!cached && freeWay < 0) freeWay = static_cast<int>(w);
    }
    for (IrPage* cur = g_ir_overflow[s]; cur != nullptr; cur = cur->overflowNext) {
        if (cur->pageVa == pageVa) {
            lock_release(&g_ir_lock);
            return cur;
        }
    }
    if (!g_ir_pool && g_api && g_api->raw_syscall) {
        static constexpr uint32_t kTryCaps[] = { kIrPoolPages, 32768u, 16384u };
        for (uint32_t tryCap : kTryCaps) {
            size_t totalBytes = static_cast<size_t>(tryCap) * sizeof(IrPage);
            long mem = g_api->raw_syscall(__NR_mmap, 0, static_cast<long>(totalBytes),
                                          3 /* PROT_READ|PROT_WRITE */,
                                          0x22 /* MAP_PRIVATE|MAP_ANONYMOUS */, -1, 0);
            if (mem > 0 && static_cast<unsigned long>(mem) < static_cast<unsigned long>(-4095)) {
                g_ir_pool = reinterpret_cast<IrPage*>(mem);
                g_ir_pool_cap = tryCap;
                break;
            }
        }
    }
    if (!g_ir_pool || g_ir_pool_used >= g_ir_pool_cap) {
        lock_release(&g_ir_lock);
        return nullptr;
    }
    IrPage* page = &g_ir_pool[g_ir_pool_used++];
    page->pageVa = pageVa;
    page->epoch = g_ir_epoch;
    page->overflowNext = nullptr;

    uint32_t maxInsns = 1024u;
    if (rangeHi > pageVa && rangeHi < pageVa + 4096ULL) {
        maxInsns = static_cast<uint32_t>((rangeHi - pageVa) >> 2);
    }
    const auto* code = reinterpret_cast<const uint32_t*>(pageVa);
    for (uint32_t i = 0; i < maxInsns; ++i) {
        decodeOneToIr(code[i], pageVa + (static_cast<uint64_t>(i) << 2), page->insns[i]);
    }
    for (uint32_t i = maxInsns; i <= 1024u; ++i) {
        setIr(page->insns[i], IR_PAGE_END);
    }
    // Phase 2 Layer A: Parameterized Micro-Trace Superblock Fusion Pass
    fuseLayerASuperblocks(page->insns, maxInsns);
    // Independent superblock_pack (libsvbox_superblocks.so): Whole-Loop Kernels + [[clang::musttail]] Block Engine
    superblockPackOptimizePage(page->insns, maxInsns, pageVa, pageVa, pageVa + (static_cast<uint64_t>(maxInsns) << 2));
    // Scheme B-Inner: tag verified static-primitive Android 14 ART JNI stubs (sub sp, sp, #imm)
    // so speed-compiled .odex loops hit the same PureLeaf fast-path as signed libart.so callers!
    const uintptr_t effRangeHi = (rangeHi > pageVa)
        ? static_cast<uintptr_t>(rangeHi)
        : static_cast<uintptr_t>(pageVa + (static_cast<uint64_t>(maxInsns) << 2));
    for (uint32_t i = 0; i < maxInsns; ++i) {
        if ((code[i] & 0xFFC003FFu) == 0xD10003FFu) {
            uint64_t stubPc = pageVa + (static_cast<uint64_t>(i) << 2);
            if (isStaticPrimitiveArtJniStub(stubPc, static_cast<uintptr_t>(pageVa), effRangeHi)) {
                uint32_t imm12 = (code[i] >> 10) & 0xFFFu;
                uint32_t shift = (code[i] >> 22) & 1u;
                setIr(page->insns[i], IR_ART_FAST_JNI, 31, 31, 0, 0,
                      static_cast<int64_t>(shift ? (imm12 << 12) : imm12));
            }
        }
    }
    if (freeWay >= 0) {
        __atomic_store_n(&g_ir_ht[s][static_cast<uint32_t>(freeWay)], page, __ATOMIC_RELEASE);
    } else {
        // Zero-leak overflow chain: never evict an active IrPage or re-decode its superblocks!
        page->overflowNext = g_ir_overflow[s];
        __atomic_store_n(&g_ir_overflow[s], page, __ATOMIC_RELEASE);
    }
    lock_release(&g_ir_lock);
    return page;
}

} // namespace svbox_hr
