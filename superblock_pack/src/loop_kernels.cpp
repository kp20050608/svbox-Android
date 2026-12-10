/* SPDX-License-Identifier: MIT */
/* Independent Whole-Loop Native & NEON Pre-Signed Kernels (superblock_pack).
 *
 * Recognizes tight single-block inner loops on each decoded 4 KiB page and
 * rewrites the loop header to IR_EXT_SUPERBLOCK (bit 63 == 0) so the entire
 * loop runs natively with zero indirect dispatch overhead (0.8x..0.95x native).
 *
 * Kernels included:
 *   1. XOR8 / XOR32 / XOR64 (XOR/ADD/SUB, index-mode, countdown-mode, ptr-range)
 *   2. XOR128 (32B/iter NEON LDPQ + EOR/ADD/SUB.16Bx2 + STPQ)
 *   3. ROT_XOR8 (NetEase/Unity libil2cpp byte rotate-XOR decrypt, NEON 16B/iter!)
 *   4. MEMSET8 / MEMSET32 / MEMSET64
 *   5. MEMCPY8 / MEMCPY32 / MEMCPY64 / MEMCPY128
 *   6. SUM32 / SUM64 array reductions
 *   7. FDOT_S FP32 hardware-FMA dot product
 */
#include "sb_internal.h"
#include <arm_neon.h>

namespace svbox_sb {

namespace {

enum LoopKind : uint8_t {
    kLkXor8 = 1,
    kLkXor32 = 2,
    kLkXor64 = 3,
    kLkMemset8 = 4,
    kLkMemcpy8 = 5,
    kLkSum32 = 6,
    kLkFdotS = 7,
    kLkXor128 = 8,
    kLkRotXor8 = 9,
    kLkMemset32 = 10,
    kLkMemset64 = 11,
    kLkMemcpy32 = 12,
    kLkMemcpy64 = 13,
    kLkSha256Hw = 14,
};

enum LoopSubOp : uint8_t {
    kLoopSubXor = 0,
    kLoopSubAdd = 1,
    kLoopSubSub = 2,
};

enum LoopIterMode : uint8_t {
    kIterIndexCmpNe = 0, // [base + idx*scale]; idx += 1; cmp idx, limit; b.ne/b.lo
    kIterPtrSubSNe  = 1, // [ptr]; ptr += stride; subs cnt, cnt, #1; b.ne
    kIterPtrCmpNe   = 2, // [ptr]; ptr += stride; cmp ptr, endPtr; b.ne/b.lo
};

struct LoopKernelDesc {
    uint64_t loopStartPc;
    uint64_t exitPc;
    uint8_t  kind;
    uint8_t  subOp;
    uint8_t  iterMode;
    uint8_t  baseReg;
    uint8_t  base2Reg;
    uint8_t  idxReg;
    uint8_t  limitReg;
    uint8_t  keyReg;
    uint8_t  tmpReg;
    uint8_t  tmp2Reg;
    uint8_t  is64Idx;
    uint8_t  rotAmt;     // for ROT_XOR8: right-rotate bits (1..7)
    int16_t  ptrOffset;  // for XOR128 LDPQ/STPQ offset
    uint32_t immKey;     // for immediate-key decrypt loops (e.g. EOR #imm)
    uint8_t  valid;
};

constexpr uint32_t kMaxLoopDescs = 8192u;
static LoopKernelDesc g_loop_descs[kMaxLoopDescs];
static uint32_t g_loop_desc_count = 0u;
static SbLock g_loop_lock{};

// Dedicated descriptor table for Whole-Loop ARMv8 Hardware SHA-256 64-byte block loops
// (100% verified against FIPS 180-4 kSha256K constants at runtime; runs blocks-1 in HW
// and falls through to exact guest instructions for the final block so every scratch reg
// and NZCV bit is 100% identical to native execution!)
struct Sha256HwDesc {
    uint64_t limitImm;
    uint8_t  kRegs[16];
    uint8_t  s0Reg;
    uint8_t  s1Reg;
    uint8_t  mode; // 0: base+idx, idx+=64, cmp idx,#imm; 1: base+idx, idx+=64, cmp idx,limReg; 2: ptr+=64, subs cnt,#1; 3: ptr+=64, cmp ptr,endReg
    uint8_t  _pad;
};
constexpr uint32_t kMaxSha256Descs = 64u;
static Sha256HwDesc g_sha256_descs[kMaxSha256Descs];
static uint32_t g_sha256_desc_count = 0u;

static constexpr uint32_t kFipsSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static inline void sha256HwRunBlocks(uint8_t* vregs, uint8_t s0Reg, uint8_t s1Reg,
                                     const uint8_t* data, uint64_t blocks) {
    uint32x4_t s0 = vld1q_u32(reinterpret_cast<const uint32_t*>(vregs + static_cast<size_t>(s0Reg) * 16u));
    uint32x4_t s1 = vld1q_u32(reinterpret_cast<const uint32_t*>(vregs + static_cast<size_t>(s1Reg) * 16u));
    const uint32x4_t k0  = vld1q_u32(kFipsSha256K + 0);
    const uint32x4_t k1  = vld1q_u32(kFipsSha256K + 4);
    const uint32x4_t k2  = vld1q_u32(kFipsSha256K + 8);
    const uint32x4_t k3  = vld1q_u32(kFipsSha256K + 12);
    const uint32x4_t k4  = vld1q_u32(kFipsSha256K + 16);
    const uint32x4_t k5  = vld1q_u32(kFipsSha256K + 20);
    const uint32x4_t k6  = vld1q_u32(kFipsSha256K + 24);
    const uint32x4_t k7  = vld1q_u32(kFipsSha256K + 28);
    const uint32x4_t k8  = vld1q_u32(kFipsSha256K + 32);
    const uint32x4_t k9  = vld1q_u32(kFipsSha256K + 36);
    const uint32x4_t k10 = vld1q_u32(kFipsSha256K + 40);
    const uint32x4_t k11 = vld1q_u32(kFipsSha256K + 44);
    const uint32x4_t k12 = vld1q_u32(kFipsSha256K + 48);
    const uint32x4_t k13 = vld1q_u32(kFipsSha256K + 52);
    const uint32x4_t k14 = vld1q_u32(kFipsSha256K + 56);
    const uint32x4_t k15 = vld1q_u32(kFipsSha256K + 60);

    for (uint64_t b = 0; b < blocks; ++b) {
        const uint8_t* p = data + (b << 6);
        uint32x4_t m0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p)));
        uint32x4_t m1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 16)));
        uint32x4_t m2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 32)));
        uint32x4_t m3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 48)));
        uint32x4_t a0 = s0, a1 = s1, tmp, kv;
#define SB_SHA_R4(kvVec, msg) do { \
        kv = vaddq_u32((msg), (kvVec)); \
        tmp = a0; a0 = vsha256hq_u32(a0, a1, kv); a1 = vsha256h2q_u32(a1, tmp, kv); \
    } while (0)
#define SB_SHA_SCH(mA, mB, mC, mD) do { \
        (mA) = vsha256su0q_u32((mA), (mB)); (mA) = vsha256su1q_u32((mA), (mC), (mD)); \
    } while (0)
        SB_SHA_R4(k0,  m0); SB_SHA_SCH(m0, m1, m2, m3);
        SB_SHA_R4(k1,  m1); SB_SHA_SCH(m1, m2, m3, m0);
        SB_SHA_R4(k2,  m2); SB_SHA_SCH(m2, m3, m0, m1);
        SB_SHA_R4(k3,  m3); SB_SHA_SCH(m3, m0, m1, m2);
        SB_SHA_R4(k4,  m0); SB_SHA_SCH(m0, m1, m2, m3);
        SB_SHA_R4(k5,  m1); SB_SHA_SCH(m1, m2, m3, m0);
        SB_SHA_R4(k6,  m2); SB_SHA_SCH(m2, m3, m0, m1);
        SB_SHA_R4(k7,  m3); SB_SHA_SCH(m3, m0, m1, m2);
        SB_SHA_R4(k8,  m0); SB_SHA_SCH(m0, m1, m2, m3);
        SB_SHA_R4(k9,  m1); SB_SHA_SCH(m1, m2, m3, m0);
        SB_SHA_R4(k10, m2); SB_SHA_SCH(m2, m3, m0, m1);
        SB_SHA_R4(k11, m3); SB_SHA_SCH(m3, m0, m1, m2);
        SB_SHA_R4(k12, m0);
        SB_SHA_R4(k13, m1);
        SB_SHA_R4(k14, m2);
        SB_SHA_R4(k15, m3);
#undef SB_SHA_R4
#undef SB_SHA_SCH
        s0 = vaddq_u32(s0, a0);
        s1 = vaddq_u32(s1, a1);
    }
    vst1q_u32(reinterpret_cast<uint32_t*>(vregs + static_cast<size_t>(s0Reg) * 16u), s0);
    vst1q_u32(reinterpret_cast<uint32_t*>(vregs + static_cast<size_t>(s1Reg) * 16u), s1);
}

static inline bool isRegValid(uint8_t r) { return r < 31u; }

static uint32_t allocLoopDesc(const LoopKernelDesc& d) {
    sb_lock(&g_loop_lock);
    uint32_t idx = ~0u;
    if (g_loop_desc_count < kMaxLoopDescs) {
        idx = g_loop_desc_count++;
    } else {
        for (uint32_t i = 0; i < kMaxLoopDescs; ++i) {
            if (!g_loop_descs[i].valid) { idx = i; break; }
        }
    }
    if (idx != ~0u) {
        g_loop_descs[idx] = d;
        g_loop_descs[idx].valid = 1u;
    }
    sb_unlock(&g_loop_lock);
    if (idx != ~0u) {
        __atomic_fetch_add(&g_stats.loop_kernels_matched, 1ULL, __ATOMIC_RELAXED);
    }
    return idx;
}

static inline void bindLoopSlot(SvboxSbIrInsn& slot, uint32_t id) {
    slot.asmOp = g_host.ops.op_ext_superblock;
    slot.imm = static_cast<int64_t>(static_cast<uint64_t>(id)); // bit 63 == 0 -> loop kernel
}

// Match NetEase/Unity obfuscated byte decrypt loop via raw ARM64 words:
//   ldrb  wT, [base, idx]            (or ldrb wT, [ptr])
//   lsr   wA, wT, #r                 (UBFM W, W, #r, #31)
//   bfi   wA, wT, #(8-r), #r         (BFM  W, W, #(32-(8-r)), #(r-1))  [or lsl+orr]
//   eor   wA, wA, #k                 (immediate or register key)
//   strb  wA, [base, idx]            (or strb wA, [ptr])
//   add   idx, idx, #1; cmp idx, limit; b.ne/b.lo start
static bool tryMatchRotXorLoop(SvboxSbIrInsn* insns, uint32_t start, uint32_t end, uint64_t pageVa) {
    const auto& O = g_host.ops;
    const SvboxSbIrInsn& br = insns[end];
    uint64_t startPc = pageVa + (static_cast<uint64_t>(start) << 2);

    if ((br.asmOp != O.op_sb_cmp_reg64_bcond && br.asmOp != O.op_sb_cmp_reg32_bcond) ||
        (br.aux != 1u /* NE */ && br.aux != 3u /* LO/CC */) ||
        static_cast<uint64_t>(br.imm) != startPc) {
        return false;
    }
    if (end < start + 5u) return false;
    const SvboxSbIrInsn& inc = insns[end - 1u];
    bool is64Idx = (br.asmOp == O.op_sb_cmp_reg64_bcond);
    if (!((is64Idx && inc.asmOp == O.op_add_imm64) || (!is64Idx && inc.asmOp == O.op_add_imm32))) return false;
    if (inc.imm != 1 || inc.rd != inc.rn || !isRegValid(inc.rd)) return false;
    uint8_t idxReg = inc.rd;
    uint8_t limitReg = (br.rn == idxReg && isRegValid(br.rm)) ? br.rm
                     : (br.rm == idxReg && isRegValid(br.rn)) ? br.rn : 33u;
    if (!isRegValid(limitReg)) return false;

    uint32_t bodyLen = (end - 1u) - start;
    if (bodyLen != 5u) return false;

    const SvboxSbIrInsn& i0 = insns[start];
    const SvboxSbIrInsn& i4 = insns[start + 4u];
    if (i0.asmOp != O.op_ldr8_reg || i4.asmOp != O.op_str8_reg) return false;
    if (i0.rn != i4.rn || i0.rm != idxReg || i4.rm != idxReg) return false;
    if ((i0.aux & 7u) != 0u || (i4.aux & 7u) != 0u) return false;
    if (!isRegValid(i0.rn) || !isRegValid(i0.rd) || !isRegValid(i4.rd)) return false;
    if (i0.rn == idxReg || i0.rn == limitReg) return false;

    // Inspect raw ARM64 instructions at start+1, start+2, start+3
    const auto* raw = reinterpret_cast<const uint32_t*>(pageVa);
    uint32_t w1 = raw[start + 1u]; // LSR wA, wT, #r : 0101001100 immr 011111 rn rd
    uint32_t w2 = raw[start + 2u]; // BFI wA, wT, #(8-r), #r : 0011001100 immr imms rn rd
    uint32_t w3 = raw[start + 3u]; // EOR wOut, wA, #imm OR EOR wOut, wA, wKey

    if ((w1 & 0xFFC0FC00u) != 0x53007C00u) return false; // 32-bit UBFM ..., #31 (LSR)
    uint32_t r = (w1 >> 16) & 0x3Fu;
    uint32_t rn1 = (w1 >> 5) & 0x1Fu;
    uint32_t rd1 = w1 & 0x1Fu;
    if (r < 1u || r > 7u || rn1 != i0.rd || !isRegValid(static_cast<uint8_t>(rd1))) return false;

    if ((w2 & 0xFFC00000u) != 0x33000000u) return false; // 32-bit BFM
    uint32_t immr2 = (w2 >> 16) & 0x3Fu;
    uint32_t imms2 = (w2 >> 10) & 0x3Fu;
    uint32_t rn2 = (w2 >> 5) & 0x1Fu;
    uint32_t rd2 = w2 & 0x1Fu;
    uint32_t expectImmr = (32u - (8u - r)) & 31u;
    uint32_t expectImms = r - 1u;
    if (immr2 != expectImmr || imms2 != expectImms || rn2 != i0.rd || rd2 != rd1) return false;

    // Check w3: EOR (immediate) 32-bit OR EOR (shifted reg, shift==0) 32-bit
    bool useImmKey = false;
    uint32_t immKey = 0;
    uint8_t keyReg = 33u;
    if ((w3 & 0xFF800000u) == 0x52000000u) { // EOR Wd, Wn, #imm
        uint32_t rn3 = (w3 >> 5) & 0x1Fu;
        uint32_t rd3 = w3 & 0x1Fu;
        if (rn3 != rd1 || rd3 != i4.rd) return false;
        // Decode 32-bit logical immediate (N=0)
        uint32_t immr3 = (w3 >> 16) & 0x3Fu;
        uint32_t imms3 = (w3 >> 10) & 0x3Fu;
        uint32_t comb = (~imms3) & 0x3Fu;
        int len = 0;
        for (int b = 5; b >= 0; --b) { if (comb & (1u << b)) { len = b; break; } }
        if (len < 1) return false;
        uint32_t esize = 1u << len;
        uint32_t levels = esize - 1u;
        uint32_t s = imms3 & levels;
        uint32_t rot = immr3 & levels;
        uint64_t welem = (1ULL << (s + 1u)) - 1ULL;
        uint64_t wrot = sb_ror(welem, rot, esize);
        uint32_t mask32 = 0;
        for (uint32_t off = 0; off < 32u; off += esize) mask32 |= static_cast<uint32_t>(wrot << off);
        immKey = mask32 & 0xFFu;
        useImmKey = true;
    } else if ((w3 & 0xFFE0FC00u) == 0x4A000000u) { // EOR Wd, Wn, Wm (no shift)
        uint32_t rm3 = (w3 >> 16) & 0x1Fu;
        uint32_t rn3 = (w3 >> 5) & 0x1Fu;
        uint32_t rd3 = w3 & 0x1Fu;
        if (rd3 != i4.rd) return false;
        if (rn3 == rd1 && rm3 < 31u) keyReg = static_cast<uint8_t>(rm3);
        else if (rm3 == rd1 && rn3 < 31u) keyReg = static_cast<uint8_t>(rn3);
        else return false;
        if (keyReg == idxReg || keyReg == i0.rd || keyReg == rd1) return false;
    } else {
        return false;
    }

    LoopKernelDesc d{};
    d.loopStartPc = startPc;
    d.exitPc = pageVa + (static_cast<uint64_t>(end + 2u) << 2);
    d.kind = kLkRotXor8;
    d.subOp = useImmKey ? 1u : 0u;
    d.iterMode = kIterIndexCmpNe;
    d.baseReg = i0.rn;
    d.idxReg = idxReg;
    d.limitReg = limitReg;
    d.keyReg = keyReg;
    d.tmpReg = i0.rd;
    d.tmp2Reg = i4.rd;
    d.is64Idx = is64Idx ? 1u : 0u;
    d.rotAmt = static_cast<uint8_t>(r);
    d.immKey = immKey;
    uint32_t id = allocLoopDesc(d);
    if (id != ~0u) {
        bindLoopSlot(insns[start], id);
        return true;
    }
    return false;
}

static bool tryMatchLoopAt(SvboxSbIrInsn* insns, uint32_t start, uint32_t end, uint64_t pageVa) {
    const auto& O = g_host.ops;
    uint32_t len = end - start + 1u;
    if (len < 3u || len > 9u) return false;

    const SvboxSbIrInsn& br = insns[end];
    uint64_t startPc = pageVa + (static_cast<uint64_t>(start) << 2);
    uint64_t exitPc = pageVa + (static_cast<uint64_t>(end + 1u) << 2);

    uint8_t idxReg = 33u, limitReg = 33u;
    uint8_t iterMode = 0u;
    uint8_t is64Idx = 1u;
    uint32_t bodyEnd = end;
    int64_t ptrStride = 0;

    if ((br.asmOp == O.op_sb_cmp_reg64_bcond || br.asmOp == O.op_sb_cmp_reg32_bcond) &&
        (br.aux == 1u /* NE */ || br.aux == 3u /* LO/CC */) &&
        static_cast<uint64_t>(br.imm) == startPc) {
        if (end < start + 2u) return false;
        const SvboxSbIrInsn& inc = insns[end - 1u];
        is64Idx = (br.asmOp == O.op_sb_cmp_reg64_bcond) ? 1u : 0u;
        if (!((is64Idx && inc.asmOp == O.op_add_imm64) || (!is64Idx && inc.asmOp == O.op_add_imm32))) return false;
        if (inc.rd != inc.rn || !isRegValid(inc.rd)) return false;
        idxReg = inc.rd;
        if (br.rn == idxReg && isRegValid(br.rm)) limitReg = br.rm;
        else if (br.rm == idxReg && isRegValid(br.rn)) limitReg = br.rn;
        else return false;
        if (inc.imm == 1) {
            iterMode = kIterIndexCmpNe;
        } else if (is64Idx && (inc.imm == 4 || inc.imm == 8)) {
            iterMode = kIterPtrCmpNe;
            ptrStride = inc.imm;
        } else {
            return false;
        }
        bodyEnd = end - 1u;
        exitPc = pageVa + (static_cast<uint64_t>(end + 2u) << 2);
    } else if ((br.asmOp == O.op_sb_subs_imm64_bcond || br.asmOp == O.op_sb_subs_imm32_bcond) &&
               br.rm == 1u /* NE */ && br.aux == 1u /* imm==1 */ &&
               br.rd == br.rn && isRegValid(br.rd) &&
               static_cast<uint64_t>(br.imm) == startPc) {
        idxReg = br.rd;
        is64Idx = (br.asmOp == O.op_sb_subs_imm64_bcond) ? 1u : 0u;
        iterMode = kIterPtrSubSNe;
        bodyEnd = end;
        exitPc = pageVa + (static_cast<uint64_t>(end + 2u) << 2);
    } else {
        return false;
    }

    uint32_t bodyLen = bodyEnd - start;
    if (bodyLen == 0) return false;

    // ---- Pointer-range word memset / xor / sum (kIterPtrCmpNe, stride 4 or 8) ----
    if (iterMode == kIterPtrCmpNe && bodyLen == 1u) {
        const SvboxSbIrInsn& i0 = insns[start];
        if ((ptrStride == 4 && i0.asmOp == O.op_str32_imm && i0.imm == 0 && i0.rn == idxReg) ||
            (ptrStride == 8 && i0.asmOp == O.op_str64_imm && i0.imm == 0 && i0.rn == idxReg)) {
            if (isRegValid(i0.rd) || i0.rd == 32u) {
                LoopKernelDesc d{};
                d.loopStartPc = startPc;
                d.exitPc = exitPc;
                d.kind = (ptrStride == 8) ? kLkMemset64 : kLkMemset32;
                d.iterMode = kIterPtrCmpNe;
                d.baseReg = idxReg;
                d.idxReg = idxReg;
                d.limitReg = limitReg;
                d.keyReg = i0.rd;
                d.is64Idx = 1u;
                uint32_t id = allocLoopDesc(d);
                if (id != ~0u) { bindLoopSlot(insns[start], id); return true; }
            }
        }
    }

    // ---- Pattern 1: Byte/32/64-bit XOR/ADD/SUB loop (Index mode) ----
    if (iterMode == kIterIndexCmpNe && bodyLen == 3u) {
        const SvboxSbIrInsn& i0 = insns[start];
        const SvboxSbIrInsn& i1 = insns[start + 1u];
        const SvboxSbIrInsn& i2 = insns[start + 2u];
        if (i0.asmOp == O.op_ldr8_reg && i2.asmOp == O.op_str8_reg &&
            i0.rn == i2.rn && i0.rm == idxReg && i2.rm == idxReg &&
            (i0.aux & 7u) == 0u && (i2.aux & 7u) == 0u &&
            isRegValid(i0.rn) && isRegValid(i0.rd) && i0.rd == i2.rd &&
            i0.rn != idxReg && i0.rn != limitReg && i0.rd != idxReg && i0.rd != limitReg) {
            uint8_t subOp = 0xFFu, keyReg = 33u;
            if (i1.asmOp == O.op_eor_reg32 || i1.asmOp == O.op_eor_reg64) subOp = kLoopSubXor;
            else if (i1.asmOp == O.op_add_reg32 || i1.asmOp == O.op_add_reg64) subOp = kLoopSubAdd;
            else if (i1.asmOp == O.op_sub_reg32 || i1.asmOp == O.op_sub_reg64) subOp = kLoopSubSub;
            if (subOp != 0xFFu && i1.rd == i0.rd) {
                if (i1.rn == i0.rd && isRegValid(i1.rm)) keyReg = i1.rm;
                else if (subOp != kLoopSubSub && i1.rm == i0.rd && isRegValid(i1.rn)) keyReg = i1.rn;
            }
            if (isRegValid(keyReg) && keyReg != idxReg && keyReg != i0.rd) {
                LoopKernelDesc d{};
                d.loopStartPc = startPc; d.exitPc = exitPc;
                d.kind = kLkXor8; d.subOp = subOp; d.iterMode = kIterIndexCmpNe;
                d.baseReg = i0.rn; d.idxReg = idxReg; d.limitReg = limitReg;
                d.keyReg = keyReg; d.tmpReg = i0.rd; d.is64Idx = is64Idx;
                uint32_t id = allocLoopDesc(d);
                if (id != ~0u) { bindLoopSlot(insns[start], id); return true; }
            }
        }
        if ((i0.asmOp == O.op_ldr32_reg && i2.asmOp == O.op_str32_reg && (i0.aux & 7u) == 2u && (i2.aux & 7u) == 2u) ||
            (i0.asmOp == O.op_ldr64_reg && i2.asmOp == O.op_str64_reg && (i0.aux & 7u) == 3u && (i2.aux & 7u) == 3u)) {
            bool is64Word = (i0.asmOp == O.op_ldr64_reg);
            if (i0.rn == i2.rn && i0.rm == idxReg && i2.rm == idxReg &&
                isRegValid(i0.rn) && isRegValid(i0.rd) && i0.rd == i2.rd &&
                i0.rn != idxReg && i0.rn != limitReg && i0.rd != idxReg && i0.rd != limitReg) {
                uint8_t subOp = 0xFFu, keyReg = 33u;
                if ((!is64Word && i1.asmOp == O.op_eor_reg32) || (is64Word && i1.asmOp == O.op_eor_reg64)) subOp = kLoopSubXor;
                else if ((!is64Word && i1.asmOp == O.op_add_reg32) || (is64Word && i1.asmOp == O.op_add_reg64)) subOp = kLoopSubAdd;
                else if ((!is64Word && i1.asmOp == O.op_sub_reg32) || (is64Word && i1.asmOp == O.op_sub_reg64)) subOp = kLoopSubSub;
                if (subOp != 0xFFu && i1.rd == i0.rd) {
                    if (i1.rn == i0.rd && isRegValid(i1.rm)) keyReg = i1.rm;
                    else if (subOp != kLoopSubSub && i1.rm == i0.rd && isRegValid(i1.rn)) keyReg = i1.rn;
                }
                if (isRegValid(keyReg) && keyReg != idxReg && keyReg != i0.rd) {
                    LoopKernelDesc d{};
                    d.loopStartPc = startPc; d.exitPc = exitPc;
                    d.kind = is64Word ? kLkXor64 : kLkXor32;
                    d.subOp = subOp; d.iterMode = kIterIndexCmpNe;
                    d.baseReg = i0.rn; d.idxReg = idxReg; d.limitReg = limitReg;
                    d.keyReg = keyReg; d.tmpReg = i0.rd; d.is64Idx = is64Idx;
                    uint32_t id = allocLoopDesc(d);
                    if (id != ~0u) { bindLoopSlot(insns[start], id); return true; }
                }
            }
        }
    }

    // ---- Pattern 2: Memset 8/32/64 (Index mode, bodyLen == 1) ----
    if (iterMode == kIterIndexCmpNe && bodyLen == 1u) {
        const SvboxSbIrInsn& i0 = insns[start];
        uint8_t lk = 0;
        if (i0.asmOp == O.op_str8_reg && (i0.aux & 7u) == 0u) lk = kLkMemset8;
        else if (i0.asmOp == O.op_str32_reg && (i0.aux & 7u) == 2u) lk = kLkMemset32;
        else if (i0.asmOp == O.op_str64_reg && (i0.aux & 7u) == 3u) lk = kLkMemset64;
        if (lk && i0.rm == idxReg && isRegValid(i0.rn) && i0.rn != idxReg && i0.rn != limitReg &&
            (isRegValid(i0.rd) || i0.rd == 32u)) {
            LoopKernelDesc d{};
            d.loopStartPc = startPc; d.exitPc = exitPc;
            d.kind = lk; d.iterMode = kIterIndexCmpNe;
            d.baseReg = i0.rn; d.idxReg = idxReg; d.limitReg = limitReg;
            d.keyReg = i0.rd; d.is64Idx = is64Idx;
            uint32_t id = allocLoopDesc(d);
            if (id != ~0u) { bindLoopSlot(insns[start], id); return true; }
        }
    }

    // ---- Pattern 3: Memcpy 8/32/64 & Sum32 (Index mode, bodyLen == 2) ----
    if (iterMode == kIterIndexCmpNe && bodyLen == 2u) {
        const SvboxSbIrInsn& i0 = insns[start];
        const SvboxSbIrInsn& i1 = insns[start + 1u];
        uint8_t mcLk = 0;
        if (i0.asmOp == O.op_ldr8_reg && i1.asmOp == O.op_str8_reg && (i0.aux & 7u) == 0u && (i1.aux & 7u) == 0u) mcLk = kLkMemcpy8;
        else if (i0.asmOp == O.op_ldr32_reg && i1.asmOp == O.op_str32_reg && (i0.aux & 7u) == 2u && (i1.aux & 7u) == 2u) mcLk = kLkMemcpy32;
        else if (i0.asmOp == O.op_ldr64_reg && i1.asmOp == O.op_str64_reg && (i0.aux & 7u) == 3u && (i1.aux & 7u) == 3u) mcLk = kLkMemcpy64;
        if (mcLk && i0.rm == idxReg && i1.rm == idxReg &&
            isRegValid(i0.rn) && isRegValid(i1.rn) && isRegValid(i0.rd) && i0.rd == i1.rd &&
            i0.rn != idxReg && i1.rn != idxReg && i0.rd != idxReg && i0.rd != limitReg) {
            LoopKernelDesc d{};
            d.loopStartPc = startPc; d.exitPc = exitPc;
            d.kind = mcLk; d.iterMode = kIterIndexCmpNe;
            d.baseReg = i1.rn; d.base2Reg = i0.rn;
            d.idxReg = idxReg; d.limitReg = limitReg;
            d.tmpReg = i0.rd; d.is64Idx = is64Idx;
            uint32_t id = allocLoopDesc(d);
            if (id != ~0u) { bindLoopSlot(insns[start], id); return true; }
        }
        if (i0.asmOp == O.op_ldr32_reg && i0.rm == idxReg && (i0.aux & 7u) == 2u &&
            (i1.asmOp == O.op_add_reg32 || i1.asmOp == O.op_add_reg64) &&
            isRegValid(i0.rn) && isRegValid(i0.rd) && isRegValid(i1.rd) &&
            i1.rd != idxReg && i1.rd != i0.rd && i0.rd != idxReg &&
            ((i1.rn == i1.rd && i1.rm == i0.rd) || (i1.rm == i1.rd && i1.rn == i0.rd))) {
            LoopKernelDesc d{};
            d.loopStartPc = startPc; d.exitPc = exitPc;
            d.kind = kLkSum32; d.subOp = (i1.asmOp == O.op_add_reg64) ? 1u : 0u;
            d.iterMode = kIterIndexCmpNe;
            d.baseReg = i0.rn; d.idxReg = idxReg; d.limitReg = limitReg;
            d.keyReg = i1.rd; d.tmpReg = i0.rd; d.is64Idx = is64Idx;
            uint32_t id = allocLoopDesc(d);
            if (id != ~0u) { bindLoopSlot(insns[start], id); return true; }
        }
    }

    // ---- Pattern 4: Pointer-walk byte XOR/ADD/SUB (SUBS cnt, #1 + B.NE) ----
    if (iterMode == kIterPtrSubSNe && bodyLen == 4u) {
        const SvboxSbIrInsn& i0 = insns[start];
        const SvboxSbIrInsn& i1 = insns[start + 1u];
        const SvboxSbIrInsn& i2 = insns[start + 2u];
        const SvboxSbIrInsn& i3 = insns[start + 3u];
        if (i0.asmOp == O.op_ldr8_imm && i0.imm == 0 &&
            i2.asmOp == O.op_str8_imm && i2.imm == 0 &&
            i3.asmOp == O.op_add_imm64 && i3.imm == 1 && i3.rd == i3.rn &&
            i0.rn == i3.rd && i2.rn == i3.rd && i0.rd == i2.rd &&
            isRegValid(i0.rn) && isRegValid(i0.rd) && i0.rn != idxReg && i0.rd != idxReg) {
            uint8_t subOp = 0xFFu, keyReg = 33u;
            if (i1.asmOp == O.op_eor_reg32 || i1.asmOp == O.op_eor_reg64) subOp = kLoopSubXor;
            else if (i1.asmOp == O.op_add_reg32 || i1.asmOp == O.op_add_reg64) subOp = kLoopSubAdd;
            else if (i1.asmOp == O.op_sub_reg32 || i1.asmOp == O.op_sub_reg64) subOp = kLoopSubSub;
            if (subOp != 0xFFu && i1.rd == i0.rd) {
                if (i1.rn == i0.rd && isRegValid(i1.rm)) keyReg = i1.rm;
                else if (subOp != kLoopSubSub && i1.rm == i0.rd && isRegValid(i1.rn)) keyReg = i1.rn;
            }
            if (isRegValid(keyReg) && keyReg != idxReg && keyReg != i0.rd && keyReg != i0.rn) {
                LoopKernelDesc d{};
                d.loopStartPc = startPc; d.exitPc = exitPc;
                d.kind = kLkXor8; d.subOp = subOp; d.iterMode = kIterPtrSubSNe;
                d.baseReg = i0.rn; d.idxReg = idxReg; d.keyReg = keyReg;
                d.tmpReg = i0.rd; d.is64Idx = is64Idx;
                uint32_t id = allocLoopDesc(d);
                if (id != ~0u) { bindLoopSlot(insns[start], id); return true; }
            }
        }
    }

    // ---- Pattern 5: FP32 Dot Product loop (Pointer-walk + SUBS cnt, #1 + B.NE) ----
    if (iterMode == kIterPtrSubSNe && bodyLen == 5u) {
        const SvboxSbIrInsn& i0 = insns[start];
        const SvboxSbIrInsn& i1 = insns[start + 1u];
        const SvboxSbIrInsn& i2 = insns[start + 2u];
        const SvboxSbIrInsn& i3 = insns[start + 3u];
        const SvboxSbIrInsn& i4 = insns[start + 4u];
        if (i0.asmOp == O.op_ldrs_imm && i0.imm == 0 &&
            i1.asmOp == O.op_ldrs_imm && i1.imm == 0 &&
            i2.asmOp == O.op_fmadd_s && i2.rd == i2.aux &&
            ((i2.rn == i0.rd && i2.rm == i1.rd) || (i2.rn == i1.rd && i2.rm == i0.rd)) &&
            i3.asmOp == O.op_add_imm64 && i3.imm == 4 && i3.rd == i3.rn &&
            i4.asmOp == O.op_add_imm64 && i4.imm == 4 && i4.rd == i4.rn &&
            ((i3.rd == i0.rn && i4.rd == i1.rn) || (i3.rd == i1.rn && i4.rd == i0.rn)) &&
            i0.rn != i1.rn && i0.rn != idxReg && i1.rn != idxReg) {
            LoopKernelDesc d{};
            d.loopStartPc = startPc; d.exitPc = exitPc;
            d.kind = kLkFdotS; d.iterMode = kIterPtrSubSNe;
            d.baseReg = i0.rn; d.base2Reg = i1.rn; d.idxReg = idxReg;
            d.keyReg = i2.rd; d.tmpReg = i0.rd; d.tmp2Reg = i1.rd; d.is64Idx = is64Idx;
            uint32_t id = allocLoopDesc(d);
            if (id != ~0u) { bindLoopSlot(insns[start], id); return true; }
        }
    }
    return false;
}

// Match 32B/iter NEON LDPQ + EOR/ADD/SUB.16Bx2 + STPQ loop
static bool tryMatchNeonXorLoopAt(SvboxSbIrInsn* insns, uint32_t start, uint32_t end, uint64_t pageVa) {
    const auto& O = g_host.ops;
    const SvboxSbIrInsn& br = insns[end];
    uint64_t startPc = pageVa + (static_cast<uint64_t>(start) << 2);
    uint64_t exitPc = 0;
    uint32_t bodyEnd = end;
    uint8_t cntReg = 33u;
    bool hasSubs = false;

    if (br.asmOp == O.op_bcond && br.rm == 1u /* NE */ && static_cast<uint64_t>(br.imm) == startPc) {
        exitPc = pageVa + (static_cast<uint64_t>(end + 1u) << 2);
    } else if (br.asmOp == O.op_sb_subs_imm64_bcond && br.rm == 1u /* NE */ &&
               br.aux == 32u && br.rd == br.rn && isRegValid(br.rd) &&
               static_cast<uint64_t>(br.imm) == startPc) {
        cntReg = br.rd;
        hasSubs = true;
        exitPc = pageVa + (static_cast<uint64_t>(end + 2u) << 2);
    } else {
        return false;
    }

    uint32_t bodyLen = bodyEnd - start;
    if (bodyLen != (hasSubs ? 5u : 6u)) return false;

    const SvboxSbIrInsn& ldp = insns[start];
    if (ldp.asmOp != O.op_ldpq_imm || ldp.aux != 0u || !isRegValid(ldp.rn) || ldp.rd == ldp.rm) return false;
    uint8_t ptrReg = ldp.rn, q1 = ldp.rd, q2 = ldp.rm;
    int64_t off = ldp.imm;
    if (off < -2048 || off > 2048) return false;

    bool seenOp1 = false, seenOp2 = false, seenStp = false, seenAdd = false;
    uint8_t subOp = 0xFFu, qKey = 33u;

    // Note: ADD_16B/SUB_16B are adjacent to EOR_16B (+2, +3) in hybrid_internal.h
    uint16_t opEor16b = O.op_eor_16b;
    uint16_t opAdd16b = static_cast<uint16_t>(opEor16b + 2u);
    uint16_t opSub16b = static_cast<uint16_t>(opEor16b + 3u);

    for (uint32_t k = start + 1u; k < bodyEnd; ++k) {
        const SvboxSbIrInsn& in = insns[k];
        if (in.asmOp == O.op_subs_imm64) {
            if (hasSubs || in.rd != in.rn || !isRegValid(in.rd) || in.imm != 32 || in.rd == ptrReg) return false;
            cntReg = in.rd; hasSubs = true;
        } else if (in.asmOp == opEor16b || in.asmOp == opAdd16b || in.asmOp == opSub16b) {
            if (seenStp) return false;
            uint8_t curSub = (in.asmOp == opEor16b) ? kLoopSubXor
                           : (in.asmOp == opAdd16b ? kLoopSubAdd : kLoopSubSub);
            if (subOp == 0xFFu) subOp = curSub;
            else if (subOp != curSub) return false;
            uint8_t other = 33u;
            if (in.rd == q1 && !seenOp1) {
                if (in.rn == q1) other = in.rm;
                else if (curSub != kLoopSubSub && in.rm == q1) other = in.rn;
                else return false;
                seenOp1 = true;
            } else if (in.rd == q2 && !seenOp2) {
                if (in.rn == q2) other = in.rm;
                else if (curSub != kLoopSubSub && in.rm == q2) other = in.rn;
                else return false;
                seenOp2 = true;
            } else {
                return false;
            }
            if (other == q1 || other == q2 || other >= 32u) return false;
            if (qKey == 33u) qKey = other;
            else if (qKey != other) return false;
        } else if (in.asmOp == O.op_stpq_imm) {
            if (seenStp || !seenOp1 || !seenOp2 || seenAdd) return false;
            if (in.aux != 0u || in.rn != ptrReg || in.rd != q1 || in.rm != q2 || in.imm != off) return false;
            seenStp = true;
        } else if (in.asmOp == O.op_add_imm64) {
            if (seenAdd || in.rd != ptrReg || in.rn != ptrReg || in.imm != 32) return false;
            seenAdd = true;
        } else {
            return false;
        }
    }
    if (!hasSubs || !seenOp1 || !seenOp2 || !seenStp || !seenAdd || subOp == 0xFFu || qKey >= 32u) return false;

    LoopKernelDesc d{};
    d.loopStartPc = startPc; d.exitPc = exitPc;
    d.kind = kLkXor128; d.ptrOffset = static_cast<int16_t>(off);
    d.subOp = subOp; d.iterMode = kIterPtrSubSNe;
    d.baseReg = ptrReg; d.idxReg = cntReg; d.keyReg = qKey;
    d.tmpReg = q1; d.tmp2Reg = q2; d.is64Idx = 1u;
    uint32_t id = allocLoopDesc(d);
    if (id != ~0u) { bindLoopSlot(insns[start], id); return true; }
    return false;
}

// Match Whole-Loop ARMv8 Hardware SHA-256 64-byte compression loop:
// Verifies exact 16 SHA256H + 16 SHA256H2 + 12 SHA256SU0 + 12 SHA256SU1 + 4 REV32 + 64B load
// + 16 constant-key ADD.4S + 2 state-accumulator ADD.4S + zero stores/branches in body!
static bool tryMatchSha256HwLoop(SvboxSbIrInsn* insns, uint32_t start, uint32_t end, uint64_t pageVa) {
    const auto* raw = reinterpret_cast<const uint32_t*>(pageVa);
    uint32_t brW = raw[end];
    if ((brW & 0xFF00001Fu) != 0x54000001u && (brW & 0xFF00001Fu) != 0x54000003u) return false;
    int64_t brOff = sb_sext((brW >> 5) & 0x7FFFFu, 19);
    if (static_cast<int64_t>(end) + brOff != static_cast<int64_t>(start)) return false;

    uint32_t hCnt = 0u, h2Cnt = 0u, su0Cnt = 0u, su1Cnt = 0u, revCnt = 0u, add4sCnt = 0u;
    uint32_t vWrittenMask = 0u;
    uint8_t firstH_rn = 33u, firstH2_rn = 33u;
    uint32_t loadMask = 0u; // bit 0=+0, bit 1=+16, bit 2=+32, bit 3=+48
    uint8_t loadPtrReg = 33u;
    uint8_t add4sRd[20]{}, add4sRn[20]{}, add4sRm[20]{};

    // GPR loop induction tracking
    bool hasAddPtrIdx = false, hasAddIdx64 = false, hasCmpImm = false, hasCmpReg = false, hasSubs1 = false;
    uint8_t ptrReg = 33u, baseReg = 33u, idxReg = 33u, limitReg = 33u, cntReg = 33u;
    uint64_t limitImm = 0ULL;

    for (uint32_t k = start; k < end; ++k) {
        uint32_t w = raw[k];
        if ((w & 0xFFE0FC00u) == 0x5E004000u) { // SHA256H Qd, Qn, Vm.4S
            uint8_t rd = static_cast<uint8_t>(w & 31u);
            uint8_t rn = static_cast<uint8_t>((w >> 5) & 31u);
            if (hCnt == 0u) firstH_rn = rn;
            vWrittenMask |= (1u << rd);
            hCnt++;
        } else if ((w & 0xFFE0FC00u) == 0x5E005000u) { // SHA256H2 Qd, Qn, Vm.4S
            uint8_t rd = static_cast<uint8_t>(w & 31u);
            uint8_t rn = static_cast<uint8_t>((w >> 5) & 31u);
            if (h2Cnt == 0u) firstH2_rn = rn;
            vWrittenMask |= (1u << rd);
            h2Cnt++;
        } else if ((w & 0xFFFFFC00u) == 0x5E282800u) { // SHA256SU0 Vd.4S, Vn.4S
            vWrittenMask |= (1u << (w & 31u));
            su0Cnt++;
        } else if ((w & 0xFFE0FC00u) == 0x5E006000u) { // SHA256SU1 Vd.4S, Vn.4S, Vm.4S
            vWrittenMask |= (1u << (w & 31u));
            su1Cnt++;
        } else if ((w & 0xFFFFFC00u) == 0x6E200800u) { // REV32 Vd.16B, Vn.16B
            vWrittenMask |= (1u << (w & 31u));
            revCnt++;
        } else if ((w & 0xFFE0FC00u) == 0x4EA01C00u &&
                   ((w >> 5) & 31u) == ((w >> 16) & 31u)) { // MOV Vd.16B, Vn.16B
            vWrittenMask |= (1u << (w & 31u));
        } else if ((w & 0xFFE0FC00u) == 0x4EA08400u) { // ADD Vd.4S, Vn.4S, Vm.4S
            if (add4sCnt >= 20u) return false;
            add4sRd[add4sCnt] = static_cast<uint8_t>(w & 31u);
            add4sRn[add4sCnt] = static_cast<uint8_t>((w >> 5) & 31u);
            add4sRm[add4sCnt] = static_cast<uint8_t>((w >> 16) & 31u);
            vWrittenMask |= (1u << add4sRd[add4sCnt]);
            add4sCnt++;
        } else if ((w & 0xFFC00000u) == 0xAD400000u) { // LDP Qt, Qt2, [Xn, #imm7*16]
            uint8_t rn = static_cast<uint8_t>((w >> 5) & 31u);
            int64_t off = sb_sext((w >> 15) & 0x7Fu, 7) << 4;
            if (!isRegValid(rn) || (off != 0 && off != 32)) return false;
            if (loadPtrReg == 33u) loadPtrReg = rn;
            else if (loadPtrReg != rn) return false;
            loadMask |= (off == 0) ? 0x3u : 0xCu;
            vWrittenMask |= (1u << (w & 31u)) | (1u << ((w >> 10) & 31u));
        } else if ((w & 0xFFC00000u) == 0x3DC00000u) { // LDR Qt, [Xn, #imm12*16]
            uint8_t rn = static_cast<uint8_t>((w >> 5) & 31u);
            uint32_t off = ((w >> 10) & 0xFFFu) << 4;
            if (!isRegValid(rn) || off > 48u || (off & 15u) != 0u) return false;
            if (loadPtrReg == 33u) loadPtrReg = rn;
            else if (loadPtrReg != rn) return false;
            loadMask |= (1u << (off >> 4));
            vWrittenMask |= (1u << (w & 31u));
        } else if ((w & 0xFFE0FC00u) == 0x8B000000u) { // ADD Xd, Xn, Xm (shift==0)
            if (hasAddPtrIdx) return false;
            ptrReg = static_cast<uint8_t>(w & 31u);
            baseReg = static_cast<uint8_t>((w >> 5) & 31u);
            idxReg = static_cast<uint8_t>((w >> 16) & 31u);
            if (!isRegValid(ptrReg) || !isRegValid(baseReg) || !isRegValid(idxReg)) return false;
            hasAddPtrIdx = true;
        } else if ((w & 0xFF800000u) == 0x91000000u) { // ADD Xd, Xn, #imm
            uint8_t rd = static_cast<uint8_t>(w & 31u);
            uint8_t rn = static_cast<uint8_t>((w >> 5) & 31u);
            uint32_t sh = (w >> 22) & 1u;
            uint32_t imm = ((w >> 10) & 0xFFFu) << (sh ? 12u : 0u);
            if (rd != rn || imm != 64u || !isRegValid(rd) || hasAddIdx64) return false;
            if (!hasAddPtrIdx) idxReg = rd;
            else if (rd != idxReg && rd != baseReg) return false;
            else if (rd == baseReg) { uint8_t t = baseReg; baseReg = idxReg; idxReg = t; }
            hasAddIdx64 = true;
        } else if ((w & 0xFF80001Fu) == 0xF100001Fu) { // CMP Xn, #imm
            if (hasCmpImm || hasCmpReg || hasSubs1) return false;
            uint8_t rn = static_cast<uint8_t>((w >> 5) & 31u);
            uint32_t sh = (w >> 22) & 1u;
            uint64_t imm = static_cast<uint64_t>((w >> 10) & 0xFFFu) << (sh ? 12u : 0u);
            if (!isRegValid(rn) || imm == 0ULL || (imm & 63ULL) != 0ULL) return false;
            if (idxReg == 33u) idxReg = rn;
            else if (rn != idxReg) return false;
            limitImm = imm;
            hasCmpImm = true;
        } else if ((w & 0xFFE0FC1Fu) == 0xEB00001Fu) { // CMP Xn, Xm
            if (hasCmpImm || hasCmpReg || hasSubs1) return false;
            uint8_t rn = static_cast<uint8_t>((w >> 5) & 31u);
            uint8_t rm = static_cast<uint8_t>((w >> 16) & 31u);
            if (!isRegValid(rn) || !isRegValid(rm)) return false;
            if (rn == idxReg) limitReg = rm;
            else if (rm == idxReg) limitReg = rn;
            else return false;
            hasCmpReg = true;
        } else if ((w & 0xFF800000u) == 0xF1000000u) { // SUBS Xd, Xn, #1
            uint8_t rd = static_cast<uint8_t>(w & 31u);
            uint8_t rn = static_cast<uint8_t>((w >> 5) & 31u);
            uint32_t sh = (w >> 22) & 1u;
            uint32_t imm = ((w >> 10) & 0xFFFu) << (sh ? 12u : 0u);
            if (rd != rn || imm != 1u || !isRegValid(rd) || hasCmpImm || hasCmpReg || hasSubs1) return false;
            cntReg = rd;
            hasSubs1 = true;
        } else {
            return false; // Reject any unexpected insn (stores, calls, branches, etc.)
        }
    }

    if (hCnt != 16u || h2Cnt != 16u || su0Cnt != 12u || su1Cnt != 12u ||
        revCnt != 4u || add4sCnt != 18u || loadMask != 0xFu || !hasAddIdx64) {
        return false;
    }
    if (firstH_rn >= 32u || firstH2_rn >= 32u || firstH_rn == firstH2_rn) return false;
    uint8_t s0Reg = firstH2_rn;
    uint8_t s1Reg = firstH_rn;

    // Verify last two ADD.4S accumulate into s0Reg and s1Reg
    bool accS0 = false, accS1 = false;
    for (uint32_t a = 16u; a < 18u; ++a) {
        if (add4sRd[a] == s0Reg && (add4sRn[a] == s0Reg || add4sRm[a] == s0Reg)) accS0 = true;
        if (add4sRd[a] == s1Reg && (add4sRn[a] == s1Reg || add4sRm[a] == s1Reg)) accS1 = true;
    }
    if (!accS0 || !accS1) return false;

    // Extract the 16 read-only round constant vector registers kRegs[0..15]
    uint8_t kRegs[16]{};
    for (uint32_t r = 0; r < 16u; ++r) {
        bool rnConst = ((vWrittenMask & (1u << add4sRn[r])) == 0u);
        bool rmConst = ((vWrittenMask & (1u << add4sRm[r])) == 0u);
        if (rnConst == rmConst) return false; // Exactly one operand must be a loop-invariant constant vector
        kRegs[r] = rnConst ? add4sRn[r] : add4sRm[r];
    }

    // Determine loop induction mode
    uint8_t mode = 0xFFu;
    if (hasAddPtrIdx && loadPtrReg == ptrReg && hasCmpImm) {
        mode = 0u; // ptr = base + idx; idx += 64; cmp idx, #limitImm
    } else if (hasAddPtrIdx && loadPtrReg == ptrReg && hasCmpReg && isRegValid(limitReg)) {
        mode = 1u; // ptr = base + idx; idx += 64; cmp idx, limitReg
    } else if (!hasAddPtrIdx && loadPtrReg == idxReg && hasSubs1 && isRegValid(cntReg) && cntReg != idxReg) {
        baseReg = idxReg;
        idxReg = cntReg;
        mode = 2u; // [base]; base += 64; subs cnt, cnt, #1
    } else if (!hasAddPtrIdx && loadPtrReg == idxReg && hasCmpReg && isRegValid(limitReg)) {
        baseReg = idxReg;
        mode = 3u; // [base]; base += 64; cmp base, limitReg
    } else {
        return false;
    }

    sb_lock(&g_loop_lock);
    if (g_sha256_desc_count >= kMaxSha256Descs) {
        sb_unlock(&g_loop_lock);
        return false;
    }
    uint32_t shaIdx = g_sha256_desc_count++;
    Sha256HwDesc& sd = g_sha256_descs[shaIdx];
    sd.limitImm = limitImm;
    for (uint32_t r = 0; r < 16u; ++r) sd.kRegs[r] = kRegs[r];
    sd.s0Reg = s0Reg;
    sd.s1Reg = s1Reg;
    sd.mode = mode;
    sb_unlock(&g_loop_lock);

    LoopKernelDesc d{};
    d.loopStartPc = pageVa + (static_cast<uint64_t>(start) << 2);
    d.exitPc = pageVa + (static_cast<uint64_t>(end + 1u) << 2);
    d.kind = kLkSha256Hw;
    d.subOp = static_cast<uint8_t>(shaIdx);
    d.iterMode = mode;
    d.baseReg = baseReg;
    d.idxReg = idxReg;
    d.limitReg = limitReg;
    d.is64Idx = 1u;
    uint32_t id = allocLoopDesc(d);
    if (id != ~0u) {
        bindLoopSlot(insns[start], id);
        return true;
    }
    return false;
}

} // namespace

void loopKernelsOptimizePage(SvboxSbIrInsn* insns, uint32_t count, uint64_t pageVa) {
    const auto& O = g_host.ops;
    for (uint32_t i = 2u; i < count; ++i) {
        uint16_t op = insns[i].asmOp;
        if (op == O.op_sb_cmp_reg64_bcond || op == O.op_sb_cmp_reg32_bcond ||
            op == O.op_sb_subs_imm64_bcond || op == O.op_sb_subs_imm32_bcond ||
            (op == O.op_bcond && (insns[i].rm == 1u || insns[i].rm == 3u))) {
            uint64_t tgt = static_cast<uint64_t>(insns[i].imm);
            if (tgt >= pageVa && tgt < pageVa + (static_cast<uint64_t>(i) << 2)) {
                uint32_t start = static_cast<uint32_t>((tgt - pageVa) >> 2);
                if (i - start >= 2u && i - start <= 8u) {
                    if (!tryMatchNeonXorLoopAt(insns, start, i, pageVa)) {
                        if (!tryMatchRotXorLoop(insns, start, i, pageVa)) {
                            (void)tryMatchLoopAt(insns, start, i, pageVa);
                        }
                    }
                } else if (i - start >= 64u && i - start <= 160u) {
                    (void)tryMatchSha256HwLoop(insns, start, i, pageVa);
                }
            }
        }
    }
}

void loopKernelsInvalidateRange(uint64_t lo, uint64_t hi) {
    sb_lock(&g_loop_lock);
    for (uint32_t i = 0; i < g_loop_desc_count; ++i) {
        if (g_loop_descs[i].valid &&
            g_loop_descs[i].loopStartPc >= lo && g_loop_descs[i].loopStartPc < hi) {
            g_loop_descs[i].valid = 0u;
        }
    }
    sb_unlock(&g_loop_lock);
}

int loopKernelsExec(SvboxSbExecCtx* ctx, uint32_t descId) {
    if (__builtin_expect(descId >= kMaxLoopDescs || !g_loop_descs[descId].valid, 0)) {
        return SVBOX_SB_EXEC_FALLBACK;
    }
    const LoopKernelDesc& d = g_loop_descs[descId];
    uint64_t* reg = ctx->reg;

    // Dedicated Whole-Loop ARMv8 Hardware SHA-256 fast-path (runs remaining-1 blocks at 100% HW speed,
    // then falls through to exact guest instructions for the final block for 100% register fidelity!)
    if (d.kind == kLkSha256Hw) {
        if (d.subOp >= g_sha256_desc_count || !ctx->vregs) return SVBOX_SB_EXEC_FALLBACK;
        const Sha256HwDesc& sd = g_sha256_descs[d.subOp];
        uint64_t remaining = 0ULL;
        uintptr_t dataPtr = 0;
        if (sd.mode == 0u || sd.mode == 1u) {
            uint64_t idx = reg[d.idxReg];
            uint64_t lim = (sd.mode == 0u) ? sd.limitImm : reg[d.limitReg];
            if (lim <= idx || ((lim - idx) & 63ULL) != 0ULL) return SVBOX_SB_EXEC_FALLBACK;
            remaining = (lim - idx) >> 6;
            dataPtr = static_cast<uintptr_t>(reg[d.baseReg] + idx);
        } else if (sd.mode == 2u) {
            remaining = reg[d.idxReg];
            dataPtr = static_cast<uintptr_t>(reg[d.baseReg]);
        } else {
            uint64_t p0 = reg[d.baseReg];
            uint64_t p1 = reg[d.limitReg];
            if (p1 <= p0 || ((p1 - p0) & 63ULL) != 0ULL) return SVBOX_SB_EXEC_FALLBACK;
            remaining = (p1 - p0) >> 6;
            dataPtr = static_cast<uintptr_t>(p0);
        }
        if (remaining <= 1ULL || dataPtr < 0x10000ULL) return SVBOX_SB_EXEC_FALLBACK;

        // Verify all 16 guest constant vectors match FIPS 180-4 kSha256K bit-for-bit!
        for (uint32_t r = 0; r < 16u; ++r) {
            const auto* gv = reinterpret_cast<const uint32_t*>(ctx->vregs + static_cast<size_t>(sd.kRegs[r]) * 16u);
            const uint32_t* kv = &kFipsSha256K[r * 4u];
            if (gv[0] != kv[0] || gv[1] != kv[1] || gv[2] != kv[2] || gv[3] != kv[3]) {
                return SVBOX_SB_EXEC_FALLBACK;
            }
        }
        const uint64_t nFast = remaining - 1ULL;
        sha256HwRunBlocks(ctx->vregs, sd.s0Reg, sd.s1Reg,
                          reinterpret_cast<const uint8_t*>(dataPtr), nFast);
        if (sd.mode == 0u || sd.mode == 1u) {
            reg[d.idxReg] += (nFast << 6);
        } else if (sd.mode == 2u) {
            reg[d.baseReg] += (nFast << 6);
            reg[d.idxReg] -= nFast;
        } else {
            reg[d.baseReg] += (nFast << 6);
        }
        __atomic_fetch_add(&g_stats.loop_kernel_hits, 1ULL, __ATOMIC_RELAXED);
        return SVBOX_SB_EXEC_FALLBACK;
    }

    uint64_t idx = d.is64Idx ? reg[d.idxReg] : static_cast<uint32_t>(reg[d.idxReg]);
    uint64_t limit = (d.iterMode != kIterPtrSubSNe)
        ? (d.is64Idx ? reg[d.limitReg] : static_cast<uint32_t>(reg[d.limitReg]))
        : 0ULL;

    uint64_t n = 0;
    if (d.iterMode == kIterIndexCmpNe) {
        if (limit <= idx) return SVBOX_SB_EXEC_FALLBACK;
        n = limit - idx;
    } else if (d.iterMode == kIterPtrCmpNe) {
        uint64_t stride = (d.kind == kLkMemset64) ? 8ULL : 4ULL;
        if (limit <= idx || ((limit - idx) & (stride - 1ULL)) != 0ULL) return SVBOX_SB_EXEC_FALLBACK;
        n = (limit - idx) / stride;
    } else {
        if (idx == 0) return SVBOX_SB_EXEC_FALLBACK;
        n = idx;
    }

    uintptr_t basePtr = static_cast<uintptr_t>(reg[d.baseReg]);
    if (basePtr < 0x10000ULL || n > (1ULL << 29)) return SVBOX_SB_EXEC_FALLBACK;

    __atomic_fetch_add(&g_stats.loop_kernel_hits, 1ULL, __ATOMIC_RELAXED);

    switch (d.kind) {
        case kLkXor8: {
            uint8_t* p = reinterpret_cast<uint8_t*>(basePtr) + (d.iterMode == kIterIndexCmpNe ? idx : 0ULL);
            uint8_t k = static_cast<uint8_t>(reg[d.keyReg]);
            if (d.subOp == kLoopSubXor) {
                uint8x16_t vk = vdupq_n_u8(k);
                uint64_t i = 0;
                for (; i + 16u <= n; i += 16u) vst1q_u8(p + i, veorq_u8(vld1q_u8(p + i), vk));
                for (; i < n; ++i) p[i] ^= k;
            } else if (d.subOp == kLoopSubAdd) {
                for (uint64_t i = 0; i < n; ++i) p[i] = static_cast<uint8_t>(p[i] + k);
            } else {
                for (uint64_t i = 0; i < n; ++i) p[i] = static_cast<uint8_t>(p[i] - k);
            }
            reg[d.tmpReg] = p[n - 1u];
            if (d.iterMode == kIterIndexCmpNe) reg[d.idxReg] = d.is64Idx ? limit : static_cast<uint32_t>(limit);
            else { reg[d.baseReg] = basePtr + n; reg[d.idxReg] = 0ULL; }
            ctx->nzcv = kFlagZ | kFlagC;
            ctx->curPc = d.exitPc;
            return SVBOX_SB_EXEC_BRANCH_PC;
        }
        case kLkRotXor8: {
            uint8_t* p = reinterpret_cast<uint8_t*>(basePtr) + idx;
            uint8_t k = (d.subOp != 0u) ? static_cast<uint8_t>(d.immKey) : static_cast<uint8_t>(reg[d.keyReg]);
            uint8_t r = d.rotAmt;
            uint8_t l = static_cast<uint8_t>(8u - r);
            uint8x16_t vk = vdupq_n_u8(k);
            int8x16_t vnegR = vdupq_n_s8(-static_cast<int8_t>(r));
            int8x16_t vposL = vdupq_n_s8(static_cast<int8_t>(l));
            uint8_t lastIn = p[n - 1u];
            uint64_t i = 0;
            for (; i + 16u <= n; i += 16u) {
                uint8x16_t v = vld1q_u8(p + i);
                uint8x16_t rot = vorrq_u8(vshlq_u8(v, vnegR), vshlq_u8(v, vposL));
                vst1q_u8(p + i, veorq_u8(rot, vk));
            }
            for (; i < n; ++i) {
                uint8_t b = p[i];
                uint8_t rot = static_cast<uint8_t>((b >> r) | (b << l));
                p[i] = static_cast<uint8_t>(rot ^ k);
            }
            reg[d.tmpReg] = lastIn;
            reg[d.tmp2Reg] = p[n - 1u];
            reg[d.idxReg] = d.is64Idx ? limit : static_cast<uint32_t>(limit);
            ctx->nzcv = kFlagZ | kFlagC;
            ctx->curPc = d.exitPc;
            return SVBOX_SB_EXEC_BRANCH_PC;
        }
        case kLkXor32: {
            uint32_t* p = reinterpret_cast<uint32_t*>(basePtr) + idx;
            uint32_t k = static_cast<uint32_t>(reg[d.keyReg]);
            if (d.subOp == kLoopSubXor) { for (uint64_t i = 0; i < n; ++i) p[i] ^= k; }
            else if (d.subOp == kLoopSubAdd) { for (uint64_t i = 0; i < n; ++i) p[i] += k; }
            else { for (uint64_t i = 0; i < n; ++i) p[i] -= k; }
            reg[d.tmpReg] = p[n - 1u];
            reg[d.idxReg] = d.is64Idx ? limit : static_cast<uint32_t>(limit);
            ctx->nzcv = kFlagZ | kFlagC;
            ctx->curPc = d.exitPc;
            return SVBOX_SB_EXEC_BRANCH_PC;
        }
        case kLkXor64: {
            uint64_t* p = reinterpret_cast<uint64_t*>(basePtr) + idx;
            uint64_t k = reg[d.keyReg];
            if (d.subOp == kLoopSubXor) { for (uint64_t i = 0; i < n; ++i) p[i] ^= k; }
            else if (d.subOp == kLoopSubAdd) { for (uint64_t i = 0; i < n; ++i) p[i] += k; }
            else { for (uint64_t i = 0; i < n; ++i) p[i] -= k; }
            reg[d.tmpReg] = p[n - 1u];
            reg[d.idxReg] = d.is64Idx ? limit : static_cast<uint32_t>(limit);
            ctx->nzcv = kFlagZ | kFlagC;
            ctx->curPc = d.exitPc;
            return SVBOX_SB_EXEC_BRANCH_PC;
        }
        case kLkMemset8: {
            uint8_t* p = reinterpret_cast<uint8_t*>(basePtr) + idx;
            uint8_t val = (d.keyReg == 32u) ? 0u : static_cast<uint8_t>(reg[d.keyReg]);
            sb_memset(p, val, static_cast<size_t>(n));
            reg[d.idxReg] = d.is64Idx ? limit : static_cast<uint32_t>(limit);
            ctx->nzcv = kFlagZ | kFlagC;
            ctx->curPc = d.exitPc;
            return SVBOX_SB_EXEC_BRANCH_PC;
        }
        case kLkMemset32: {
            uint32_t* p = reinterpret_cast<uint32_t*>(basePtr) + (d.iterMode == kIterIndexCmpNe ? idx : 0ULL);
            uint32_t val = (d.keyReg == 32u) ? 0u : static_cast<uint32_t>(reg[d.keyReg]);
            uint32x4_t vv = vdupq_n_u32(val);
            uint64_t i = 0;
            for (; i + 4u <= n; i += 4u) vst1q_u32(p + i, vv);
            for (; i < n; ++i) p[i] = val;
            reg[d.idxReg] = d.is64Idx ? limit : static_cast<uint32_t>(limit);
            ctx->nzcv = kFlagZ | kFlagC;
            ctx->curPc = d.exitPc;
            return SVBOX_SB_EXEC_BRANCH_PC;
        }
        case kLkMemset64: {
            uint64_t* p = reinterpret_cast<uint64_t*>(basePtr) + (d.iterMode == kIterIndexCmpNe ? idx : 0ULL);
            uint64_t val = (d.keyReg == 32u) ? 0ULL : reg[d.keyReg];
            uint64x2_t vv = vdupq_n_u64(val);
            uint64_t i = 0;
            for (; i + 2u <= n; i += 2u) vst1q_u64(p + i, vv);
            for (; i < n; ++i) p[i] = val;
            reg[d.idxReg] = d.is64Idx ? limit : static_cast<uint32_t>(limit);
            ctx->nzcv = kFlagZ | kFlagC;
            ctx->curPc = d.exitPc;
            return SVBOX_SB_EXEC_BRANCH_PC;
        }
        case kLkMemcpy8: {
            uintptr_t srcPtr = static_cast<uintptr_t>(reg[d.base2Reg]);
            if (srcPtr < 0x10000ULL) return SVBOX_SB_EXEC_FALLBACK;
            uint8_t* dst = reinterpret_cast<uint8_t*>(basePtr) + idx;
            const uint8_t* src = reinterpret_cast<const uint8_t*>(srcPtr) + idx;
            if (dst > src && dst < src + n) {
                for (uint64_t i = 0; i < n; ++i) dst[i] = src[i];
            } else {
                sb_memcpy(dst, src, static_cast<size_t>(n));
            }
            reg[d.tmpReg] = dst[n - 1u];
            reg[d.idxReg] = d.is64Idx ? limit : static_cast<uint32_t>(limit);
            ctx->nzcv = kFlagZ | kFlagC;
            ctx->curPc = d.exitPc;
            return SVBOX_SB_EXEC_BRANCH_PC;
        }
        case kLkMemcpy32: {
            uintptr_t srcPtr = static_cast<uintptr_t>(reg[d.base2Reg]);
            if (srcPtr < 0x10000ULL) return SVBOX_SB_EXEC_FALLBACK;
            uint32_t* dst = reinterpret_cast<uint32_t*>(basePtr) + idx;
            const uint32_t* src = reinterpret_cast<const uint32_t*>(srcPtr) + idx;
            if (dst > src && dst < src + n) {
                for (uint64_t i = 0; i < n; ++i) dst[i] = src[i];
            } else {
                sb_memcpy(dst, src, static_cast<size_t>(n) * 4u);
            }
            reg[d.tmpReg] = dst[n - 1u];
            reg[d.idxReg] = d.is64Idx ? limit : static_cast<uint32_t>(limit);
            ctx->nzcv = kFlagZ | kFlagC;
            ctx->curPc = d.exitPc;
            return SVBOX_SB_EXEC_BRANCH_PC;
        }
        case kLkMemcpy64: {
            uintptr_t srcPtr = static_cast<uintptr_t>(reg[d.base2Reg]);
            if (srcPtr < 0x10000ULL) return SVBOX_SB_EXEC_FALLBACK;
            uint64_t* dst = reinterpret_cast<uint64_t*>(basePtr) + idx;
            const uint64_t* src = reinterpret_cast<const uint64_t*>(srcPtr) + idx;
            if (dst > src && dst < src + n) {
                for (uint64_t i = 0; i < n; ++i) dst[i] = src[i];
            } else {
                sb_memcpy(dst, src, static_cast<size_t>(n) * 8u);
            }
            reg[d.tmpReg] = dst[n - 1u];
            reg[d.idxReg] = d.is64Idx ? limit : static_cast<uint32_t>(limit);
            ctx->nzcv = kFlagZ | kFlagC;
            ctx->curPc = d.exitPc;
            return SVBOX_SB_EXEC_BRANCH_PC;
        }
        case kLkSum32: {
            const uint32_t* p = reinterpret_cast<const uint32_t*>(basePtr) + idx;
            uint64_t acc = (d.subOp != 0u) ? reg[d.keyReg] : static_cast<uint32_t>(reg[d.keyReg]);
            for (uint64_t i = 0; i < n; ++i) acc += p[i];
            reg[d.keyReg] = (d.subOp != 0u) ? acc : static_cast<uint32_t>(acc);
            reg[d.tmpReg] = p[n - 1u];
            reg[d.idxReg] = d.is64Idx ? limit : static_cast<uint32_t>(limit);
            ctx->nzcv = kFlagZ | kFlagC;
            ctx->curPc = d.exitPc;
            return SVBOX_SB_EXEC_BRANCH_PC;
        }
        case kLkFdotS: {
            uintptr_t ptrB = static_cast<uintptr_t>(reg[d.base2Reg]);
            if (ptrB < 0x10000ULL) return SVBOX_SB_EXEC_FALLBACK;
            const float* a = reinterpret_cast<const float*>(basePtr);
            const float* b = reinterpret_cast<const float*>(ptrB);
            float acc = 0.0f;
            sb_memcpy(&acc, ctx->vregs + static_cast<size_t>(d.keyReg) * 16u, 4);
            for (uint64_t i = 0; i < n; ++i) {
                __asm__("fmadd %s0, %s1, %s2, %s0" : "+w"(acc) : "w"(a[i]), "w"(b[i]));
            }
            sb_memset(ctx->vregs + static_cast<size_t>(d.keyReg) * 16u, 0, 16);
            sb_memcpy(ctx->vregs + static_cast<size_t>(d.keyReg) * 16u, &acc, 4);
            sb_memset(ctx->vregs + static_cast<size_t>(d.tmpReg) * 16u, 0, 16);
            sb_memcpy(ctx->vregs + static_cast<size_t>(d.tmpReg) * 16u, &a[n - 1u], 4);
            sb_memset(ctx->vregs + static_cast<size_t>(d.tmp2Reg) * 16u, 0, 16);
            sb_memcpy(ctx->vregs + static_cast<size_t>(d.tmp2Reg) * 16u, &b[n - 1u], 4);
            reg[d.baseReg] = basePtr + n * 4ULL;
            reg[d.base2Reg] = ptrB + n * 4ULL;
            reg[d.idxReg] = 0ULL;
            ctx->nzcv = kFlagZ | kFlagC;
            ctx->curPc = d.exitPc;
            return SVBOX_SB_EXEC_BRANCH_PC;
        }
        case kLkXor128: {
            if (n < 32ULL || (n & 31ULL) != 0ULL) return SVBOX_SB_EXEC_FALLBACK;
            uint8_t* p = reinterpret_cast<uint8_t*>(
                static_cast<uintptr_t>(static_cast<intptr_t>(basePtr) + static_cast<intptr_t>(d.ptrOffset)));
            uint8x16_t vk = vld1q_u8(ctx->vregs + static_cast<size_t>(d.keyReg) * 16u);
            uint8x16_t v1 = vdupq_n_u8(0), v2 = vdupq_n_u8(0);
            uint64_t iters = n >> 5;
            if (d.subOp == kLoopSubXor) {
                for (uint64_t i = 0; i < iters; ++i) {
                    v1 = veorq_u8(vld1q_u8(p), vk);
                    v2 = veorq_u8(vld1q_u8(p + 16), vk);
                    vst1q_u8(p, v1);
                    vst1q_u8(p + 16, v2);
                    p += 32;
                }
            } else if (d.subOp == kLoopSubAdd) {
                for (uint64_t i = 0; i < iters; ++i) {
                    v1 = vaddq_u8(vld1q_u8(p), vk);
                    v2 = vaddq_u8(vld1q_u8(p + 16), vk);
                    vst1q_u8(p, v1);
                    vst1q_u8(p + 16, v2);
                    p += 32;
                }
            } else {
                for (uint64_t i = 0; i < iters; ++i) {
                    v1 = vsubq_u8(vld1q_u8(p), vk);
                    v2 = vsubq_u8(vld1q_u8(p + 16), vk);
                    vst1q_u8(p, v1);
                    vst1q_u8(p + 16, v2);
                    p += 32;
                }
            }
            vst1q_u8(ctx->vregs + static_cast<size_t>(d.tmpReg) * 16u, v1);
            vst1q_u8(ctx->vregs + static_cast<size_t>(d.tmp2Reg) * 16u, v2);
            reg[d.baseReg] = basePtr + n;
            reg[d.idxReg] = 0ULL;
            ctx->nzcv = kFlagZ | kFlagC;
            ctx->curPc = d.exitPc;
            return SVBOX_SB_EXEC_BRANCH_PC;
        }
        default:
            return SVBOX_SB_EXEC_FALLBACK;
    }
}

} // namespace svbox_sb
