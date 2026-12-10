/* SPDX-License-Identifier: MIT */
/* Codec, Crypto & Full NEON SIMD [[clang::musttail]] Handler Suite.
 * Included directly inside musttail_engine.cpp anonymous namespace so every
 * handler compiles in the same -O3 translation unit with zero call overhead.
 *
 * Targets live-profiled hotspots from:
 *   - BoringSSL / QUIC (libcrypto.so, libignet.so): ADCS/SBCS, AES, PMULL, SHA256
 *   - Image & Video Codecs (libkntr.so AVIF/WebP, libijkffmpeg.so dav1d/HEVC/H264):
 *     MOVI Dd/H/MVNI, UXTL/SXTL/USHLL/SSHLL, SHRN/RSHRN/XTN/SQXTUN/SQXTN/UQXTN,
 *     SRSHR/URSHR/SSRA/USRA/SLI/SRI, SMLAL/UMLAL/SMULL/UMULL/SADDL/UADDL/SSUBL/USUBL,
 *     ADD/SUB/MUL/MLA/MLS/SMIN/SMAX/UMIN/UMAX/CM*, EXT, ZIP/UZP/TRN, REV, TBL, LD1/ST1/LD1R
 */

// ============================================================================
// 1. Multi-Precision Carry Arithmetic: ADC / ADCS / SBC / SBCS (BoringSSL!)
// ============================================================================
template <bool Is64, bool Sub, bool SetFlags>
static int h_adcs_sbcs(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t a = reg[op->rn];
    uint64_t b = reg[op->rm];
    uint64_t r = 0, outFlags = nzcv;
    if constexpr (Is64) {
        if constexpr (!Sub && !SetFlags) {
            __asm__("msr nzcv, %1\n adc %0, %2, %3\n" : "=&r"(r) : "r"(nzcv), "r"(a), "r"(b) : "cc");
        } else if constexpr (!Sub && SetFlags) {
            __asm__("msr nzcv, %2\n adcs %0, %3, %4\n mrs %1, nzcv\n"
                    : "=&r"(r), "=r"(outFlags) : "r"(nzcv), "r"(a), "r"(b) : "cc");
        } else if constexpr (Sub && !SetFlags) {
            __asm__("msr nzcv, %1\n sbc %0, %2, %3\n" : "=&r"(r) : "r"(nzcv), "r"(a), "r"(b) : "cc");
        } else {
            __asm__("msr nzcv, %2\n sbcs %0, %3, %4\n mrs %1, nzcv\n"
                    : "=&r"(r), "=r"(outFlags) : "r"(nzcv), "r"(a), "r"(b) : "cc");
        }
    } else {
        uint32_t r32 = 0;
        uint32_t a32 = static_cast<uint32_t>(a), b32 = static_cast<uint32_t>(b);
        if constexpr (!Sub && !SetFlags) {
            __asm__("msr nzcv, %1\n adc %w0, %w2, %w3\n" : "=&r"(r32) : "r"(nzcv), "r"(a32), "r"(b32) : "cc");
        } else if constexpr (!Sub && SetFlags) {
            __asm__("msr nzcv, %2\n adcs %w0, %w3, %w4\n mrs %1, nzcv\n"
                    : "=&r"(r32), "=r"(outFlags) : "r"(nzcv), "r"(a32), "r"(b32) : "cc");
        } else if constexpr (Sub && !SetFlags) {
            __asm__("msr nzcv, %1\n sbc %w0, %w2, %w3\n" : "=&r"(r32) : "r"(nzcv), "r"(a32), "r"(b32) : "cc");
        } else {
            __asm__("msr nzcv, %2\n sbcs %w0, %w3, %w4\n mrs %1, nzcv\n"
                    : "=&r"(r32), "=r"(outFlags) : "r"(nzcv), "r"(a32), "r"(b32) : "cc");
        }
        r = r32;
    }
    reg[op->rd] = r;
    SB_NEXT(outFlags);
}

// ============================================================================
// 2. ARMv8 Hardware Crypto (AES, PMULL, SHA-256)
// ============================================================================
template <uint8_t Kind>
// 0=AESE, 1=AESD, 2=AESMC, 3=AESIMC, 4=PMULL.1Q(lo), 5=PMULL2.1Q(hi),
// 6=SHA256H, 7=SHA256H2, 8=SHA256SU0, 9=SHA256SU1
static int h_crypto(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint8_t* vd = vregs + static_cast<size_t>(op->rd) * 16u;
    const uint8_t* vn = vregs + static_cast<size_t>(op->rn) * 16u;
    if constexpr (Kind <= 3) {
        uint8x16_t a = vld1q_u8(vd);
        uint8x16_t b = vld1q_u8(vn);
        uint8x16_t r;
        if constexpr (Kind == 0)      r = vaeseq_u8(a, b);
        else if constexpr (Kind == 1) r = vaesdq_u8(a, b);
        else if constexpr (Kind == 2) r = vaesmcq_u8(b);
        else                          r = vaesimcq_u8(b);
        vst1q_u8(vd, r);
    } else if constexpr (Kind == 4 || Kind == 5) {
        const uint8_t* vm = vregs + static_cast<size_t>(op->rm) * 16u;
        poly64_t a = reinterpret_cast<const UnalignedU64*>(vn + (Kind == 5 ? 8u : 0u))->v;
        poly64_t b = reinterpret_cast<const UnalignedU64*>(vm + (Kind == 5 ? 8u : 0u))->v;
        poly128_t r = vmull_p64(a, b);
        sb_memcpy(vd, &r, 16);
    } else if constexpr (Kind == 6 || Kind == 7) {
        const uint8_t* vm = vregs + static_cast<size_t>(op->rm) * 16u;
        uint32x4_t d = vld1q_u32(reinterpret_cast<const uint32_t*>(vd));
        uint32x4_t n = vld1q_u32(reinterpret_cast<const uint32_t*>(vn));
        uint32x4_t m = vld1q_u32(reinterpret_cast<const uint32_t*>(vm));
        uint32x4_t r = (Kind == 6) ? vsha256hq_u32(d, n, m) : vsha256h2q_u32(d, n, m);
        vst1q_u32(reinterpret_cast<uint32_t*>(vd), r);
    } else if constexpr (Kind == 8) {
        uint32x4_t d = vld1q_u32(reinterpret_cast<const uint32_t*>(vd));
        uint32x4_t n = vld1q_u32(reinterpret_cast<const uint32_t*>(vn));
        vst1q_u32(reinterpret_cast<uint32_t*>(vd), vsha256su0q_u32(d, n));
    } else if constexpr (Kind == 9) {
        const uint8_t* vm = vregs + static_cast<size_t>(op->rm) * 16u;
        uint32x4_t d = vld1q_u32(reinterpret_cast<const uint32_t*>(vd));
        uint32x4_t n = vld1q_u32(reinterpret_cast<const uint32_t*>(vn));
        uint32x4_t m = vld1q_u32(reinterpret_cast<const uint32_t*>(vm));
        vst1q_u32(reinterpret_cast<uint32_t*>(vd), vsha256su1q_u32(d, n, m));
    } else if constexpr (Kind == 10) { // SHA1H Sd, Sn
        uint32_t n = reinterpret_cast<const UnalignedU32*>(vn)->v;
        uint32_t r = vsha1h_u32(n);
        sb_memset(vd, 0, 16);
        reinterpret_cast<UnalignedU32*>(vd)->v = r;
    } else if constexpr (Kind == 11 || Kind == 12 || Kind == 13) { // SHA1C/SHA1P/SHA1M Qd, Sn, Vm.4S
        const uint8_t* vm = vregs + static_cast<size_t>(op->rm) * 16u;
        uint32x4_t d = vld1q_u32(reinterpret_cast<const uint32_t*>(vd));
        uint32_t n = reinterpret_cast<const UnalignedU32*>(vn)->v;
        uint32x4_t m = vld1q_u32(reinterpret_cast<const uint32_t*>(vm));
        uint32x4_t r;
        if constexpr (Kind == 11)      r = vsha1cq_u32(d, n, m);
        else if constexpr (Kind == 12) r = vsha1pq_u32(d, n, m);
        else                           r = vsha1mq_u32(d, n, m);
        vst1q_u32(reinterpret_cast<uint32_t*>(vd), r);
    } else if constexpr (Kind == 14) { // SHA1SU0 Vd.4S, Vn.4S, Vm.4S
        const uint8_t* vm = vregs + static_cast<size_t>(op->rm) * 16u;
        uint32x4_t d = vld1q_u32(reinterpret_cast<const uint32_t*>(vd));
        uint32x4_t n = vld1q_u32(reinterpret_cast<const uint32_t*>(vn));
        uint32x4_t m = vld1q_u32(reinterpret_cast<const uint32_t*>(vm));
        vst1q_u32(reinterpret_cast<uint32_t*>(vd), vsha1su0q_u32(d, n, m));
    } else { // Kind == 15: SHA1SU1 Vd.4S, Vn.4S
        uint32x4_t d = vld1q_u32(reinterpret_cast<const uint32_t*>(vd));
        uint32x4_t n = vld1q_u32(reinterpret_cast<const uint32_t*>(vn));
        vst1q_u32(reinterpret_cast<uint32_t*>(vd), vsha1su1q_u32(d, n));
    }
    SB_NEXT(nzcv);
}

// Fused ARMv8 Hardware Crypto Macro-Ops (Wave 2: eliminates per-insn musttail BR & vregs forwarding stalls)
static inline uint32x4_t sbLoadQ32(const uint8_t* vregs, uint8_t r) {
    return vld1q_u32(reinterpret_cast<const uint32_t*>(vregs + static_cast<size_t>(r) * 16u));
}
static inline void sbStoreQ32(uint8_t* vregs, uint8_t r, uint32x4_t v) {
    vst1q_u32(reinterpret_cast<uint32_t*>(vregs + static_cast<size_t>(r) * 16u), v);
}

// Fused 6-op SHA-256 step: ADD.4S + MOV.16B + SHA256SU1 + SHA256H + SHA256SU0 + SHA256H2
static int h_sha256_step6(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    const uint64_t p = op->imm64;
    const uint8_t d0 = op->rd, n0 = op->rn, m0 = op->rm;
    const uint8_t d1 = op->ra, n1 = op->aux;
    const uint8_t d2 = static_cast<uint8_t>(p & 0xFFu);
    const uint8_t n2 = static_cast<uint8_t>((p >> 8) & 0xFFu);
    const uint8_t m2 = static_cast<uint8_t>((p >> 16) & 0xFFu);
    const uint8_t d3 = static_cast<uint8_t>((p >> 24) & 0xFFu);
    const uint8_t n3 = static_cast<uint8_t>((p >> 32) & 0xFFu);
    const uint8_t m3 = static_cast<uint8_t>((p >> 40) & 0xFFu);
    const uint8_t d4 = op->aux2;
    const uint8_t n4 = static_cast<uint8_t>(op->aux16 & 0xFFu);
    const uint8_t d5 = static_cast<uint8_t>((p >> 48) & 0xFFu);
    const uint8_t n5 = static_cast<uint8_t>((p >> 56) & 0xFFu);
    const uint8_t m5 = static_cast<uint8_t>((op->aux16 >> 8) & 0xFFu);

    if (__builtin_expect(d3 == d1 && m3 == d0 && n3 == d5 && n5 == n1 && m5 == d0 &&
                         d0 != d1 && d0 != d2 && d0 != d4 && d0 != d5 &&
                         d1 != d2 && d1 != d4 && d1 != d5 &&
                         d2 != d4 && d2 != d5 && d4 != d5 &&
                         n1 != d0 && n1 != d2 && n1 != d4 && d2 != n4 && d0 != n4 && d1 != n4, 1)) {
        uint32x4_t kv = vaddq_u32(sbLoadQ32(vregs, n0), sbLoadQ32(vregs, m0));
        sbStoreQ32(vregs, d0, kv);
        uint32x4_t a0 = sbLoadQ32(vregs, n1);
        sbStoreQ32(vregs, d2, vsha256su1q_u32(sbLoadQ32(vregs, d2), sbLoadQ32(vregs, n2), sbLoadQ32(vregs, m2)));
        uint32x4_t a1 = sbLoadQ32(vregs, d5);
        sbStoreQ32(vregs, d3, vsha256hq_u32(a0, a1, kv));
        sbStoreQ32(vregs, d4, vsha256su0q_u32(sbLoadQ32(vregs, d4), sbLoadQ32(vregs, n4)));
        sbStoreQ32(vregs, d5, vsha256h2q_u32(a1, a0, kv));
        SB_NEXT(nzcv);
    }
    sbStoreQ32(vregs, d0, vaddq_u32(sbLoadQ32(vregs, n0), sbLoadQ32(vregs, m0)));
    sbStoreQ32(vregs, d1, sbLoadQ32(vregs, n1));
    sbStoreQ32(vregs, d2, vsha256su1q_u32(sbLoadQ32(vregs, d2), sbLoadQ32(vregs, n2), sbLoadQ32(vregs, m2)));
    sbStoreQ32(vregs, d3, vsha256hq_u32(sbLoadQ32(vregs, d3), sbLoadQ32(vregs, n3), sbLoadQ32(vregs, m3)));
    sbStoreQ32(vregs, d4, vsha256su0q_u32(sbLoadQ32(vregs, d4), sbLoadQ32(vregs, n4)));
    sbStoreQ32(vregs, d5, vsha256h2q_u32(sbLoadQ32(vregs, d5), sbLoadQ32(vregs, n5), sbLoadQ32(vregs, m5)));
    SB_NEXT(nzcv);
}

// Fused 5-op SHA-256 step: ADD.4S + MOV.16B + SHA256SU1 + SHA256H + SHA256H2
static int h_sha256_step5(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    const uint64_t p = op->imm64;
    const uint8_t d0 = op->rd, n0 = op->rn, m0 = op->rm;
    const uint8_t d1 = op->ra, n1 = op->aux;
    const uint8_t d2 = static_cast<uint8_t>(p & 0xFFu);
    const uint8_t n2 = static_cast<uint8_t>((p >> 8) & 0xFFu);
    const uint8_t m2 = static_cast<uint8_t>((p >> 16) & 0xFFu);
    const uint8_t d3 = static_cast<uint8_t>((p >> 24) & 0xFFu);
    const uint8_t n3 = static_cast<uint8_t>((p >> 32) & 0xFFu);
    const uint8_t m3 = static_cast<uint8_t>((p >> 40) & 0xFFu);
    const uint8_t d4 = static_cast<uint8_t>((p >> 48) & 0xFFu);
    const uint8_t n4 = static_cast<uint8_t>((p >> 56) & 0xFFu);
    const uint8_t m4 = op->aux2;
    sbStoreQ32(vregs, d0, vaddq_u32(sbLoadQ32(vregs, n0), sbLoadQ32(vregs, m0)));
    sbStoreQ32(vregs, d1, sbLoadQ32(vregs, n1));
    sbStoreQ32(vregs, d2, vsha256su1q_u32(sbLoadQ32(vregs, d2), sbLoadQ32(vregs, n2), sbLoadQ32(vregs, m2)));
    sbStoreQ32(vregs, d3, vsha256hq_u32(sbLoadQ32(vregs, d3), sbLoadQ32(vregs, n3), sbLoadQ32(vregs, m3)));
    sbStoreQ32(vregs, d4, vsha256h2q_u32(sbLoadQ32(vregs, d4), sbLoadQ32(vregs, n4), sbLoadQ32(vregs, m4)));
    SB_NEXT(nzcv);
}

// Fused 4-op SHA-256 round: ADD.4S + MOV.16B + SHA256H + SHA256H2
static int h_sha256_r4_mov(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    const uint64_t p = op->imm64;
    const uint8_t d0 = op->rd, n0 = op->rn, m0 = op->rm;
    const uint8_t d1 = op->ra, n1 = op->aux;
    const uint8_t d2 = static_cast<uint8_t>(p & 0xFFu);
    const uint8_t n2 = static_cast<uint8_t>((p >> 8) & 0xFFu);
    const uint8_t m2 = static_cast<uint8_t>((p >> 16) & 0xFFu);
    const uint8_t d3 = static_cast<uint8_t>((p >> 24) & 0xFFu);
    const uint8_t n3 = static_cast<uint8_t>((p >> 32) & 0xFFu);
    const uint8_t m3 = static_cast<uint8_t>((p >> 40) & 0xFFu);
    sbStoreQ32(vregs, d0, vaddq_u32(sbLoadQ32(vregs, n0), sbLoadQ32(vregs, m0)));
    sbStoreQ32(vregs, d1, sbLoadQ32(vregs, n1));
    sbStoreQ32(vregs, d2, vsha256hq_u32(sbLoadQ32(vregs, d2), sbLoadQ32(vregs, n2), sbLoadQ32(vregs, m2)));
    sbStoreQ32(vregs, d3, vsha256h2q_u32(sbLoadQ32(vregs, d3), sbLoadQ32(vregs, n3), sbLoadQ32(vregs, m3)));
    SB_NEXT(nzcv);
}

// Fused 3-op SHA-256 round: ADD.4S + SHA256H + SHA256H2
static int h_sha256_r3(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    const uint64_t p = op->imm64;
    const uint8_t d0 = op->rd, n0 = op->rn, m0 = op->rm;
    const uint8_t d1 = op->ra, n1 = op->aux, m1 = op->aux2;
    const uint8_t d2 = static_cast<uint8_t>(p & 0xFFu);
    const uint8_t n2 = static_cast<uint8_t>((p >> 8) & 0xFFu);
    const uint8_t m2 = static_cast<uint8_t>((p >> 16) & 0xFFu);
    sbStoreQ32(vregs, d0, vaddq_u32(sbLoadQ32(vregs, n0), sbLoadQ32(vregs, m0)));
    sbStoreQ32(vregs, d1, vsha256hq_u32(sbLoadQ32(vregs, d1), sbLoadQ32(vregs, n1), sbLoadQ32(vregs, m1)));
    sbStoreQ32(vregs, d2, vsha256h2q_u32(sbLoadQ32(vregs, d2), sbLoadQ32(vregs, n2), sbLoadQ32(vregs, m2)));
    SB_NEXT(nzcv);
}

// Fused 2-op AES round: AESE+AESMC (Enc=true) or AESD+AESIMC (Enc=false)
template <bool Enc>
static int h_aes_round_pair(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint8_t* vd0 = vregs + static_cast<size_t>(op->rd) * 16u;
    const uint8_t* vn0 = vregs + static_cast<size_t>(op->rn) * 16u;
    uint8_t* vd1 = vregs + static_cast<size_t>(op->rm) * 16u;
    uint8x16_t s = Enc ? vaeseq_u8(vld1q_u8(vd0), vld1q_u8(vn0))
                       : vaesdq_u8(vld1q_u8(vd0), vld1q_u8(vn0));
    if (vd1 == vd0) {
        s = Enc ? vaesmcq_u8(s) : vaesimcq_u8(s);
        vst1q_u8(vd1, s);
    } else {
        vst1q_u8(vd0, s);
        vst1q_u8(vd1, Enc ? vaesmcq_u8(s) : vaesimcq_u8(s));
    }
    SB_NEXT(nzcv);
}

// Fused 2-op ADD.4S + ADD.4S
static int h_vadd4s_pair(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    sbStoreQ32(vregs, op->rd, vaddq_u32(sbLoadQ32(vregs, op->rn), sbLoadQ32(vregs, op->rm)));
    sbStoreQ32(vregs, op->ra, vaddq_u32(sbLoadQ32(vregs, op->aux), sbLoadQ32(vregs, op->aux2)));
    SB_NEXT(nzcv);
}

// ============================================================================
// 2b. Hearthstone Top-Fallback NEON Ops: 64-bit ADD/SUB/MUL, REV64/32/16, EXT
// ============================================================================
template <uint8_t Op>
// 0=ADD.8B, 1=SUB.8B, 2=ADD.4H, 3=SUB.4H, 4=ADD.2S, 5=SUB.2S, 6=MUL.2S, 7=MUL.4H, 8=MUL.8H
static int h_vint_64_extra(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint8_t* vd = vregs + static_cast<size_t>(op->rd) * 16u;
    const uint8_t* vn = vregs + static_cast<size_t>(op->rn) * 16u;
    const uint8_t* vm = vregs + static_cast<size_t>(op->rm) * 16u;
    if constexpr (Op == 8) {
        uint16x8_t r = vmulq_u16(vld1q_u16(reinterpret_cast<const uint16_t*>(vn)),
                                 vld1q_u16(reinterpret_cast<const uint16_t*>(vm)));
        vst1q_u16(reinterpret_cast<uint16_t*>(vd), r);
    } else {
        uint64_t out64 = 0ULL;
        if constexpr (Op == 0) {
            uint8x8_t r = vadd_u8(vld1_u8(vn), vld1_u8(vm));
            sb_memcpy(&out64, &r, 8);
        } else if constexpr (Op == 1) {
            uint8x8_t r = vsub_u8(vld1_u8(vn), vld1_u8(vm));
            sb_memcpy(&out64, &r, 8);
        } else if constexpr (Op == 2) {
            uint16x4_t r = vadd_u16(vld1_u16(reinterpret_cast<const uint16_t*>(vn)),
                                    vld1_u16(reinterpret_cast<const uint16_t*>(vm)));
            sb_memcpy(&out64, &r, 8);
        } else if constexpr (Op == 3) {
            uint16x4_t r = vsub_u16(vld1_u16(reinterpret_cast<const uint16_t*>(vn)),
                                    vld1_u16(reinterpret_cast<const uint16_t*>(vm)));
            sb_memcpy(&out64, &r, 8);
        } else if constexpr (Op == 4) {
            uint32x2_t r = vadd_u32(vld1_u32(reinterpret_cast<const uint32_t*>(vn)),
                                    vld1_u32(reinterpret_cast<const uint32_t*>(vm)));
            sb_memcpy(&out64, &r, 8);
        } else if constexpr (Op == 5) {
            uint32x2_t r = vsub_u32(vld1_u32(reinterpret_cast<const uint32_t*>(vn)),
                                    vld1_u32(reinterpret_cast<const uint32_t*>(vm)));
            sb_memcpy(&out64, &r, 8);
        } else if constexpr (Op == 6) {
            uint32x2_t r = vmul_u32(vld1_u32(reinterpret_cast<const uint32_t*>(vn)),
                                    vld1_u32(reinterpret_cast<const uint32_t*>(vm)));
            sb_memcpy(&out64, &r, 8);
        } else {
            uint16x4_t r = vmul_u16(vld1_u16(reinterpret_cast<const uint16_t*>(vn)),
                                    vld1_u16(reinterpret_cast<const uint16_t*>(vm)));
            sb_memcpy(&out64, &r, 8);
        }
        storeD64(vregs, op->rd, out64);
    }
    SB_NEXT(nzcv);
}

template <uint8_t Mode, bool IsQ>
// Mode: 0=REV64.B, 1=REV64.H, 2=REV64.S, 3=REV32.B, 4=REV32.H, 5=REV16.B
static int h_vrev(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint8_t* vd = vregs + static_cast<size_t>(op->rd) * 16u;
    const uint8_t* vn = vregs + static_cast<size_t>(op->rn) * 16u;
    if constexpr (IsQ) {
        if constexpr (Mode == 0)      vst1q_u8(vd, vrev64q_u8(vld1q_u8(vn)));
        else if constexpr (Mode == 1) vst1q_u16(reinterpret_cast<uint16_t*>(vd), vrev64q_u16(vld1q_u16(reinterpret_cast<const uint16_t*>(vn))));
        else if constexpr (Mode == 2) vst1q_u32(reinterpret_cast<uint32_t*>(vd), vrev64q_u32(vld1q_u32(reinterpret_cast<const uint32_t*>(vn))));
        else if constexpr (Mode == 3) vst1q_u8(vd, vrev32q_u8(vld1q_u8(vn)));
        else if constexpr (Mode == 4) vst1q_u16(reinterpret_cast<uint16_t*>(vd), vrev32q_u16(vld1q_u16(reinterpret_cast<const uint16_t*>(vn))));
        else                          vst1q_u8(vd, vrev16q_u8(vld1q_u8(vn)));
    } else {
        uint64_t out64 = 0ULL;
        if constexpr (Mode == 0)      { uint8x8_t r = vrev64_u8(vld1_u8(vn)); sb_memcpy(&out64, &r, 8); }
        else if constexpr (Mode == 1) { uint16x4_t r = vrev64_u16(vld1_u16(reinterpret_cast<const uint16_t*>(vn))); sb_memcpy(&out64, &r, 8); }
        else if constexpr (Mode == 2) { uint32x2_t r = vrev64_u32(vld1_u32(reinterpret_cast<const uint32_t*>(vn))); sb_memcpy(&out64, &r, 8); }
        else if constexpr (Mode == 3) { uint8x8_t r = vrev32_u8(vld1_u8(vn)); sb_memcpy(&out64, &r, 8); }
        else if constexpr (Mode == 4) { uint16x4_t r = vrev32_u16(vld1_u16(reinterpret_cast<const uint16_t*>(vn))); sb_memcpy(&out64, &r, 8); }
        else                          { uint8x8_t r = vrev16_u8(vld1_u8(vn)); sb_memcpy(&out64, &r, 8); }
        storeD64(vregs, op->rd, out64);
    }
    SB_NEXT(nzcv);
}

template <bool IsQ>
static int h_vext(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint8_t* vd = vregs + static_cast<size_t>(op->rd) * 16u;
    const uint8_t* vn = vregs + static_cast<size_t>(op->rn) * 16u;
    const uint8_t* vm = vregs + static_cast<size_t>(op->rm) * 16u;
    uint32_t idx = op->aux2;
    if constexpr (IsQ) {
        uint8_t tmp[32];
        sb_memcpy(tmp, vn, 16);
        sb_memcpy(tmp + 16, vm, 16);
        sb_memcpy(vd, tmp + (idx & 15u), 16);
    } else {
        uint8_t tmp[16];
        sb_memcpy(tmp, vn, 8);
        sb_memcpy(tmp + 8, vm, 8);
        uint64_t out64 = 0ULL;
        sb_memcpy(&out64, tmp + (idx & 7u), 8);
        storeD64(vregs, op->rd, out64);
    }
    SB_NEXT(nzcv);
}

static int h_vdup_2s_gpr(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint64_t w = static_cast<uint32_t>(reg[op->rn]);
    storeD64(vregs, op->rd, w | (w << 32));
    SB_NEXT(nzcv);
}

template <uint8_t Kind, uint8_t ElemSz, bool IsQ>
// Kind: 0=UZP1, 1=TRN1, 2=UZP2, 3=TRN2; ElemSz: 0=B, 1=H, 2=S
static int h_vpermute(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    uint8_t* vd = vregs + static_cast<size_t>(op->rd) * 16u;
    const uint8_t* vn = vregs + static_cast<size_t>(op->rn) * 16u;
    const uint8_t* vm = vregs + static_cast<size_t>(op->rm) * 16u;
    if constexpr (IsQ) {
        if constexpr (ElemSz == 0) {
            uint8x16_t a = vld1q_u8(vn), b = vld1q_u8(vm);
            uint8x16_t r = (Kind == 0) ? vuzp1q_u8(a, b) : (Kind == 1) ? vtrn1q_u8(a, b)
                         : (Kind == 2) ? vuzp2q_u8(a, b) : vtrn2q_u8(a, b);
            vst1q_u8(vd, r);
        } else if constexpr (ElemSz == 1) {
            uint16x8_t a = vld1q_u16(reinterpret_cast<const uint16_t*>(vn));
            uint16x8_t b = vld1q_u16(reinterpret_cast<const uint16_t*>(vm));
            uint16x8_t r = (Kind == 0) ? vuzp1q_u16(a, b) : (Kind == 1) ? vtrn1q_u16(a, b)
                         : (Kind == 2) ? vuzp2q_u16(a, b) : vtrn2q_u16(a, b);
            vst1q_u16(reinterpret_cast<uint16_t*>(vd), r);
        } else {
            uint32x4_t a = vld1q_u32(reinterpret_cast<const uint32_t*>(vn));
            uint32x4_t b = vld1q_u32(reinterpret_cast<const uint32_t*>(vm));
            uint32x4_t r = (Kind == 0) ? vuzp1q_u32(a, b) : (Kind == 1) ? vtrn1q_u32(a, b)
                         : (Kind == 2) ? vuzp2q_u32(a, b) : vtrn2q_u32(a, b);
            vst1q_u32(reinterpret_cast<uint32_t*>(vd), r);
        }
    } else {
        uint64_t out64 = 0ULL;
        if constexpr (ElemSz == 0) {
            uint8x8_t a = vld1_u8(vn), b = vld1_u8(vm);
            uint8x8_t r = (Kind == 0) ? vuzp1_u8(a, b) : (Kind == 1) ? vtrn1_u8(a, b)
                        : (Kind == 2) ? vuzp2_u8(a, b) : vtrn2_u8(a, b);
            sb_memcpy(&out64, &r, 8);
        } else if constexpr (ElemSz == 1) {
            uint16x4_t a = vld1_u16(reinterpret_cast<const uint16_t*>(vn));
            uint16x4_t b = vld1_u16(reinterpret_cast<const uint16_t*>(vm));
            uint16x4_t r = (Kind == 0) ? vuzp1_u16(a, b) : (Kind == 1) ? vtrn1_u16(a, b)
                         : (Kind == 2) ? vuzp2_u16(a, b) : vtrn2_u16(a, b);
            sb_memcpy(&out64, &r, 8);
        } else {
            uint32x2_t a = vld1_u32(reinterpret_cast<const uint32_t*>(vn));
            uint32x2_t b = vld1_u32(reinterpret_cast<const uint32_t*>(vm));
            uint32x2_t r = (Kind == 0) ? vuzp1_u32(a, b) : (Kind == 1) ? vtrn1_u32(a, b)
                         : (Kind == 2) ? vuzp2_u32(a, b) : vtrn2_u32(a, b);
            sb_memcpy(&out64, &r, 8);
        }
        storeD64(vregs, op->rd, out64);
    }
    SB_NEXT(nzcv);
}

static SbHandler pickVpermuteFn(uint8_t kind, uint8_t elemSz, bool isQ) {
#define CASE_VP(K, E) case ((K) * 3 + (E)): return isQ ? h_vpermute<K, E, true> : h_vpermute<K, E, false>
    switch (kind * 3u + elemSz) {
        CASE_VP(0,0); CASE_VP(0,1); CASE_VP(0,2);
        CASE_VP(1,0); CASE_VP(1,1); CASE_VP(1,2);
        CASE_VP(2,0); CASE_VP(2,1); CASE_VP(2,2);
        CASE_VP(3,0); CASE_VP(3,1); CASE_VP(3,2);
        default: return nullptr;
    }
#undef CASE_VP
}

// ============================================================================
// 3. Scalar MOVI Dd (#imm64), MOVI.4H/8H, MVNI.2S/4S/4H/8H
// ============================================================================
template <uint8_t Mode> // 0=MOVI_D64, 1=MOVI_8H, 2=MOVI_4H
static int h_vmovi_ext(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    if constexpr (Mode == 0) {
        storeD64(vregs, op->rd, op->imm64);
    } else if constexpr (Mode == 1) {
        vst1q_u16(reinterpret_cast<uint16_t*>(vregs + op->rd * 16u), vdupq_n_u16(static_cast<uint16_t>(op->imm64)));
    } else {
        uint64_t h = static_cast<uint16_t>(op->imm64);
        uint64_t v = h | (h << 16) | (h << 32) | (h << 48);
        storeD64(vregs, op->rd, v);
    }
    SB_NEXT(nzcv);
}

// ============================================================================
// 4. NEON Widen (USHLL/SSHLL/UXTL/SXTL) & Narrow (SHRN/RSHRN/SQSHRN/UQSHRN/SQSHRUN/XTN/SQXTUN/SQXTN/UQXTN)
// ============================================================================
template <uint8_t ElemSz, bool Unsigned, bool IsHigh>
// ElemSz: 0=8->16, 1=16->32, 2=32->64
static int h_vwiden_shl(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    const uint8_t* src = vregs + static_cast<size_t>(op->rn) * 16u + (IsHigh ? 8u : 0u);
    uint8_t* dst = vregs + static_cast<size_t>(op->rd) * 16u;
    const uint8_t sh = op->aux2;
    if constexpr (ElemSz == 0) {
        uint16_t tmp[8];
        for (int i = 0; i < 8; ++i) {
            uint16_t w = Unsigned ? static_cast<uint16_t>(src[i])
                                  : static_cast<uint16_t>(static_cast<int16_t>(static_cast<int8_t>(src[i])));
            tmp[i] = static_cast<uint16_t>(w << sh);
        }
        sb_memcpy(dst, tmp, 16);
    } else if constexpr (ElemSz == 1) {
        uint32_t tmp[4];
        for (int i = 0; i < 4; ++i) {
            uint16_t h = reinterpret_cast<const UnalignedU16*>(src + i * 2)->v;
            uint32_t w = Unsigned ? static_cast<uint32_t>(h)
                                  : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(h)));
            tmp[i] = w << sh;
        }
        sb_memcpy(dst, tmp, 16);
    } else {
        uint64_t tmp[2];
        for (int i = 0; i < 2; ++i) {
            uint32_t s = reinterpret_cast<const UnalignedU32*>(src + i * 4)->v;
            uint64_t w = Unsigned ? static_cast<uint64_t>(s)
                                  : static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(s)));
            tmp[i] = w << sh;
        }
        sb_memcpy(dst, tmp, 16);
    }
    SB_NEXT(nzcv);
}

static inline uint64_t satSigned(int64_t v, int64_t lo, int64_t hi) {
    if (v < lo) return static_cast<uint64_t>(lo);
    if (v > hi) return static_cast<uint64_t>(hi);
    return static_cast<uint64_t>(v);
}

template <uint8_t ElemSz, uint8_t Mode, bool IsHigh>
// ElemSz: 0=16->8, 1=32->16, 2=64->32
// Mode: 0=SHRN/XTN, 1=RSHRN, 2=SQSHRUN/SQXTUN, 3=SQRSHRUN, 4=SQSHRN/SQXTN, 5=SQRSHRN, 6=UQSHRN/UQXTN, 7=UQRSHRN
static int h_vnarrow(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    const uint8_t* src = vregs + static_cast<size_t>(op->rn) * 16u;
    uint8_t* dst = vregs + static_cast<size_t>(op->rd) * 16u;
    const uint8_t sh = op->aux2; // 0 for XTN/SQXTUN/SQXTN/UQXTN
    constexpr bool kRound = (Mode == 1 || Mode == 3 || Mode == 5 || Mode == 7);
    const uint64_t rbias = (kRound && sh > 0) ? (1ULL << (sh - 1u)) : 0ULL;
    uint8_t out8[8];
    if constexpr (ElemSz == 0) {
        for (int i = 0; i < 8; ++i) {
            uint16_t raw = reinterpret_cast<const UnalignedU16*>(src + i * 2)->v;
            uint8_t res;
            if constexpr (Mode == 0 || Mode == 1) {
                res = static_cast<uint8_t>((static_cast<uint32_t>(raw) + static_cast<uint32_t>(rbias)) >> sh);
            } else if constexpr (Mode == 2 || Mode == 3) {
                int64_t sv = (static_cast<int64_t>(static_cast<int16_t>(raw)) + static_cast<int64_t>(rbias)) >> sh;
                res = static_cast<uint8_t>(satSigned(sv, 0, 255));
            } else if constexpr (Mode == 4 || Mode == 5) {
                int64_t sv = (static_cast<int64_t>(static_cast<int16_t>(raw)) + static_cast<int64_t>(rbias)) >> sh;
                res = static_cast<uint8_t>(static_cast<int8_t>(satSigned(sv, -128, 127)));
            } else {
                uint64_t uv = (static_cast<uint64_t>(raw) + rbias) >> sh;
                res = static_cast<uint8_t>(uv > 255ULL ? 255ULL : uv);
            }
            out8[i] = res;
        }
    } else if constexpr (ElemSz == 1) {
        for (int i = 0; i < 4; ++i) {
            uint32_t raw = reinterpret_cast<const UnalignedU32*>(src + i * 4)->v;
            uint16_t res;
            if constexpr (Mode == 0 || Mode == 1) {
                res = static_cast<uint16_t>((static_cast<uint64_t>(raw) + rbias) >> sh);
            } else if constexpr (Mode == 2 || Mode == 3) {
                int64_t sv = (static_cast<int64_t>(static_cast<int32_t>(raw)) + static_cast<int64_t>(rbias)) >> sh;
                res = static_cast<uint16_t>(satSigned(sv, 0, 65535));
            } else if constexpr (Mode == 4 || Mode == 5) {
                int64_t sv = (static_cast<int64_t>(static_cast<int32_t>(raw)) + static_cast<int64_t>(rbias)) >> sh;
                res = static_cast<uint16_t>(static_cast<int16_t>(satSigned(sv, -32768, 32767)));
            } else {
                uint64_t uv = (static_cast<uint64_t>(raw) + rbias) >> sh;
                res = static_cast<uint16_t>(uv > 65535ULL ? 65535ULL : uv);
            }
            reinterpret_cast<UnalignedU16*>(out8 + i * 2)->v = res;
        }
    } else {
        for (int i = 0; i < 2; ++i) {
            uint64_t raw = reinterpret_cast<const UnalignedU64*>(src + i * 8)->v;
            uint32_t res;
            if constexpr (Mode == 0 || Mode == 1) {
                if (sh == 0) res = static_cast<uint32_t>(raw);
                else {
                    __uint128_t v = static_cast<__uint128_t>(raw) + rbias;
                    res = static_cast<uint32_t>(v >> sh);
                }
            } else if constexpr (Mode == 2 || Mode == 3) {
                __int128 sv = (static_cast<__int128>(static_cast<int64_t>(raw)) + static_cast<__int128>(rbias)) >> sh;
                res = (sv < 0) ? 0u : (sv > 0xFFFFFFFFLL ? 0xFFFFFFFFu : static_cast<uint32_t>(sv));
            } else if constexpr (Mode == 4 || Mode == 5) {
                __int128 sv = (static_cast<__int128>(static_cast<int64_t>(raw)) + static_cast<__int128>(rbias)) >> sh;
                res = (sv < -2147483648LL) ? 0x80000000u : (sv > 2147483647LL ? 0x7FFFFFFFu : static_cast<uint32_t>(static_cast<int32_t>(sv)));
            } else {
                __uint128_t uv = (static_cast<__uint128_t>(raw) + rbias) >> sh;
                res = (uv > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : static_cast<uint32_t>(uv);
            }
            reinterpret_cast<UnalignedU32*>(out8 + i * 4)->v = res;
        }
    }
    if constexpr (!IsHigh) {
        reinterpret_cast<UnalignedU64*>(dst)->v = reinterpret_cast<const UnalignedU64*>(out8)->v;
        reinterpret_cast<UnalignedU64*>(dst + 8u)->v = 0ULL;
    } else {
        reinterpret_cast<UnalignedU64*>(dst + 8u)->v = reinterpret_cast<const UnalignedU64*>(out8)->v;
    }
    SB_NEXT(nzcv);
}

static SbHandler pickVnarrowFn(uint8_t elemSz, uint8_t mode, bool isHigh) {
#define CASE_VN(E, M) \
    case ((E) * 8 + (M)): return isHigh ? h_vnarrow<E, M, true> : h_vnarrow<E, M, false>
    switch (elemSz * 8u + mode) {
        CASE_VN(0,0); CASE_VN(0,1); CASE_VN(0,2); CASE_VN(0,3); CASE_VN(0,4); CASE_VN(0,5); CASE_VN(0,6); CASE_VN(0,7);
        CASE_VN(1,0); CASE_VN(1,1); CASE_VN(1,2); CASE_VN(1,3); CASE_VN(1,4); CASE_VN(1,5); CASE_VN(1,6); CASE_VN(1,7);
        CASE_VN(2,0); CASE_VN(2,1); CASE_VN(2,2); CASE_VN(2,3); CASE_VN(2,4); CASE_VN(2,5); CASE_VN(2,6); CASE_VN(2,7);
        default: return nullptr;
    }
#undef CASE_VN
}

// ============================================================================
// 5. NEON Shift+Round / Shift+Accumulate / Shift-Insert (SRSHR/URSHR/SSRA/USRA/SRSRA/URSRA/SLI/SRI)
// ============================================================================
template <uint8_t Op, uint8_t ElemSz, bool IsQ>
// Op: 0=SRSHR, 1=URSHR, 2=SSRA, 3=USRA, 4=SRSRA, 5=URSRA, 6=SLI, 7=SRI
static int h_vshift_ra(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    const uint8_t sh = op->aux2;
    const uint8_t* src = vregs + static_cast<size_t>(op->rn) * 16u;
    uint8_t* dst = vregs + static_cast<size_t>(op->rd) * 16u;
    constexpr bool kRound = (Op == 0 || Op == 1 || Op == 4 || Op == 5);
    constexpr bool kAcc   = (Op == 2 || Op == 3 || Op == 4 || Op == 5);
    constexpr bool kUns   = (Op == 1 || Op == 3 || Op == 5);
    auto doLane = [&](uint64_t uval, int64_t sval, uint64_t dval, uint8_t bits) -> uint64_t {
        if constexpr (Op == 6) { // SLI
            uint64_t mask = (sh == 0) ? 0ULL : ((1ULL << sh) - 1ULL);
            return (dval & mask) | (uval << sh);
        } else if constexpr (Op == 7) { // SRI
            uint64_t keep = (sh >= bits) ? ~0ULL : (~0ULL << (bits - sh));
            uint64_t r = (sh >= bits) ? 0ULL : (uval >> sh);
            return (dval & keep) | r;
        } else if constexpr (kUns) {
            __uint128_t v = uval;
            if constexpr (kRound) v += (static_cast<__uint128_t>(1) << (sh - 1u));
            uint64_t r = static_cast<uint64_t>(v >> sh);
            return kAcc ? (dval + r) : r;
        } else {
            __int128 v = sval;
            if constexpr (kRound) v += (static_cast<__int128>(1) << (sh - 1u));
            int64_t r = static_cast<int64_t>(v >> sh);
            return kAcc ? (dval + static_cast<uint64_t>(r)) : static_cast<uint64_t>(r);
        }
    };
    if constexpr (ElemSz == 0) {
        constexpr int N = IsQ ? 16 : 8;
        uint8_t tmp[16] = {};
        for (int i = 0; i < N; ++i) tmp[i] = static_cast<uint8_t>(doLane(src[i], static_cast<int8_t>(src[i]), dst[i], 8));
        sb_memcpy(dst, tmp, 16);
    } else if constexpr (ElemSz == 1) {
        constexpr int N = IsQ ? 8 : 4;
        uint16_t tmp[8] = {};
        for (int i = 0; i < N; ++i) {
            uint16_t s = reinterpret_cast<const UnalignedU16*>(src + i * 2)->v;
            uint16_t d = reinterpret_cast<const UnalignedU16*>(dst + i * 2)->v;
            tmp[i] = static_cast<uint16_t>(doLane(s, static_cast<int16_t>(s), d, 16));
        }
        sb_memcpy(dst, tmp, 16);
    } else if constexpr (ElemSz == 2) {
        constexpr int N = IsQ ? 4 : 2;
        uint32_t tmp[4] = {};
        for (int i = 0; i < N; ++i) {
            uint32_t s = reinterpret_cast<const UnalignedU32*>(src + i * 4)->v;
            uint32_t d = reinterpret_cast<const UnalignedU32*>(dst + i * 4)->v;
            tmp[i] = static_cast<uint32_t>(doLane(s, static_cast<int32_t>(s), d, 32));
        }
        sb_memcpy(dst, tmp, 16);
    } else {
        uint64_t tmp[2] = {};
        for (int i = 0; i < 2; ++i) {
            uint64_t s = reinterpret_cast<const UnalignedU64*>(src + i * 8)->v;
            uint64_t d = reinterpret_cast<const UnalignedU64*>(dst + i * 8)->v;
            tmp[i] = doLane(s, static_cast<int64_t>(s), d, 64);
        }
        sb_memcpy(dst, tmp, 16);
    }
    SB_NEXT(nzcv);
}

static SbHandler pickVshiftRaFn(uint8_t opk, uint8_t elemSz, bool isQ) {
#define CASE_VRA(O, E) \
    case ((O) * 4 + (E)): return isQ ? h_vshift_ra<O, E, true> : h_vshift_ra<O, E, false>
    switch (opk * 4u + elemSz) {
        CASE_VRA(0,0); CASE_VRA(0,1); CASE_VRA(0,2); CASE_VRA(0,3);
        CASE_VRA(1,0); CASE_VRA(1,1); CASE_VRA(1,2); CASE_VRA(1,3);
        CASE_VRA(2,0); CASE_VRA(2,1); CASE_VRA(2,2); CASE_VRA(2,3);
        CASE_VRA(3,0); CASE_VRA(3,1); CASE_VRA(3,2); CASE_VRA(3,3);
        CASE_VRA(4,0); CASE_VRA(4,1); CASE_VRA(4,2); CASE_VRA(4,3);
        CASE_VRA(5,0); CASE_VRA(5,1); CASE_VRA(5,2); CASE_VRA(5,3);
        CASE_VRA(6,0); CASE_VRA(6,1); CASE_VRA(6,2); CASE_VRA(6,3);
        CASE_VRA(7,0); CASE_VRA(7,1); CASE_VRA(7,2); CASE_VRA(7,3);
        default: return nullptr;
    }
#undef CASE_VRA
}

// ============================================================================
// 6. Guarded NEON Structure Load/Store: LD1 / ST1 (1..4 regs) & LD1R
// ============================================================================
template <bool IsLoad, bool IsQ, uint8_t Wb> // Wb: 0=no-wb, 1=post-imm, 2=post-reg
static int h_vld1_st1(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    const uint64_t base = reg[op->rn];
    const uint32_t nregs = op->aux; // 1..4
    constexpr uint32_t kBytes = IsQ ? 16u : 8u;
    const uint32_t total = nregs * kBytes;
    SB_MEM_GUARD(base);
    SB_MEM_GUARD(base + total - 1u);

    uint64_t p = base;
    for (uint32_t k = 0; k < nregs; ++k) {
        uint8_t* vr = vregs + static_cast<size_t>((op->rd + k) & 31u) * 16u;
        if constexpr (IsLoad) {
            uint64_t lo = reinterpret_cast<const UnalignedU64*>(p)->v;
            uint64_t hi = IsQ ? reinterpret_cast<const UnalignedU64*>(p + 8u)->v : 0ULL;
            reinterpret_cast<UnalignedU64*>(vr)->v = lo;
            reinterpret_cast<UnalignedU64*>(vr + 8u)->v = hi;
        } else {
            reinterpret_cast<UnalignedU64*>(p)->v = reinterpret_cast<const UnalignedU64*>(vr)->v;
            if constexpr (IsQ) {
                reinterpret_cast<UnalignedU64*>(p + 8u)->v = reinterpret_cast<const UnalignedU64*>(vr + 8u)->v;
            }
        }
        p += kBytes;
    }

    if constexpr (Wb == 1)      reg[op->rn] = base + total;
    else if constexpr (Wb == 2) reg[op->rn] = base + reg[op->rm];
    SB_NEXT(nzcv);
}

template <uint8_t Size, bool IsQ, uint8_t Wb>
static int h_vld1r(uint64_t* reg, uint8_t* vregs, const SbOp* op, uint64_t nzcv, SbRunState* st) {
    const uint64_t base = reg[op->rn];
    constexpr uint32_t kBytes = 1u << Size;
    SB_MEM_GUARD(base);
    uint8_t* vr = vregs + static_cast<size_t>(op->rd) * 16u;
    if constexpr (Size == 0) {
        uint8_t b = *reinterpret_cast<const uint8_t*>(base);
        uint64_t w = static_cast<uint64_t>(b) * 0x0101010101010101ULL;
        reinterpret_cast<UnalignedU64*>(vr)->v = w;
        reinterpret_cast<UnalignedU64*>(vr + 8u)->v = IsQ ? w : 0ULL;
    } else if constexpr (Size == 1) {
        uint64_t h = reinterpret_cast<const UnalignedU16*>(base)->v;
        uint64_t w = h | (h << 16) | (h << 32) | (h << 48);
        reinterpret_cast<UnalignedU64*>(vr)->v = w;
        reinterpret_cast<UnalignedU64*>(vr + 8u)->v = IsQ ? w : 0ULL;
    } else if constexpr (Size == 2) {
        uint64_t s = reinterpret_cast<const UnalignedU32*>(base)->v;
        uint64_t w = s | (s << 32);
        reinterpret_cast<UnalignedU64*>(vr)->v = w;
        reinterpret_cast<UnalignedU64*>(vr + 8u)->v = IsQ ? w : 0ULL;
    } else {
        uint64_t d = reinterpret_cast<const UnalignedU64*>(base)->v;
        reinterpret_cast<UnalignedU64*>(vr)->v = d;
        reinterpret_cast<UnalignedU64*>(vr + 8u)->v = IsQ ? d : 0ULL;
    }
    if constexpr (Wb == 1)      reg[op->rn] = base + kBytes;
    else if constexpr (Wb == 2) reg[op->rn] = base + reg[op->rm];
    SB_NEXT(nzcv);
}

static SbHandler pickLd1St1Fn(bool isLoad, bool isQ, uint8_t wb) {
    if (isLoad) {
        if (isQ) return (wb == 0) ? h_vld1_st1<true, true, 0> : (wb == 1) ? h_vld1_st1<true, true, 1> : h_vld1_st1<true, true, 2>;
        return          (wb == 0) ? h_vld1_st1<true, false, 0> : (wb == 1) ? h_vld1_st1<true, false, 1> : h_vld1_st1<true, false, 2>;
    } else {
        if (isQ) return (wb == 0) ? h_vld1_st1<false, true, 0> : (wb == 1) ? h_vld1_st1<false, true, 1> : h_vld1_st1<false, true, 2>;
        return          (wb == 0) ? h_vld1_st1<false, false, 0> : (wb == 1) ? h_vld1_st1<false, false, 1> : h_vld1_st1<false, false, 2>;
    }
}

static SbHandler pickLd1rFn(uint8_t sz, bool isQ, uint8_t wb) {
#define CASE_L1R(S, Q) \
    case ((S) * 2 + (Q ? 1 : 0)): return (wb==0)?h_vld1r<S,Q,0>:(wb==1)?h_vld1r<S,Q,1>:h_vld1r<S,Q,2>
    switch (sz * 2u + (isQ ? 1u : 0u)) {
        CASE_L1R(0, false); CASE_L1R(0, true);
        CASE_L1R(1, false); CASE_L1R(1, true);
        CASE_L1R(2, false); CASE_L1R(2, true);
        CASE_L1R(3, false); CASE_L1R(3, true);
        default: return nullptr;
    }
#undef CASE_L1R
}

// ============================================================================
// Decoder Extension: called from decodeRawToSbOp for Codec / Crypto / NEON ops
// ============================================================================
static DecodeResult decodeCodecCryptoNeon(uint32_t w, uint16_t idxInPage, SbOp& out, bool& isFpOrRareOut) {
    // 1. ADC / ADCS / SBC / SBCS (BoringSSL libcrypto / libignet 6.81M-hit fb_top2!)
    if ((w & 0x1FE0FC00u) == 0x1A000000u) {
        bool is64 = (w >> 31) != 0;
        bool sub  = ((w >> 30) & 1u) != 0;
        bool sf   = ((w >> 29) & 1u) != 0;
        isFpOrRareOut = true;
        out.rd = regWrite(w & 31u, false);
        out.rn = regRead((w >> 5) & 31u, false);
        out.rm = regRead((w >> 16) & 31u, false);
        if (is64) out.fn = sub ? (sf ? h_adcs_sbcs<true,true,true> : h_adcs_sbcs<true,true,false>)
                               : (sf ? h_adcs_sbcs<true,false,true> : h_adcs_sbcs<true,false,false>);
        else      out.fn = sub ? (sf ? h_adcs_sbcs<false,true,true> : h_adcs_sbcs<false,true,false>)
                               : (sf ? h_adcs_sbcs<false,false,true> : h_adcs_sbcs<false,false,false>);
        return kDecNormal;
    }

    // 2. ARMv8 Hardware Crypto: AES / PMULL / SHA-256
    out.rd = static_cast<uint8_t>(w & 31u);
    out.rn = static_cast<uint8_t>((w >> 5) & 31u);
    out.rm = static_cast<uint8_t>((w >> 16) & 31u);
    if ((w & 0xFFFFFC00u) == 0x4E284800u) { isFpOrRareOut = true; out.fn = h_crypto<0>; return kDecNormal; } // AESE
    if ((w & 0xFFFFFC00u) == 0x4E285800u) { isFpOrRareOut = true; out.fn = h_crypto<1>; return kDecNormal; } // AESD
    if ((w & 0xFFFFFC00u) == 0x4E286800u) { isFpOrRareOut = true; out.fn = h_crypto<2>; return kDecNormal; } // AESMC
    if ((w & 0xFFFFFC00u) == 0x4E287800u) { isFpOrRareOut = true; out.fn = h_crypto<3>; return kDecNormal; } // AESIMC
    if ((w & 0xBFE0FC00u) == 0x0EE0E000u) { // PMULL / PMULL2 (64x64->128)
        isFpOrRareOut = true;
        out.fn = ((w >> 30) & 1u) ? h_crypto<5> : h_crypto<4>;
        return kDecNormal;
    }
    if ((w & 0xFFE0FC00u) == 0x5E004000u) { isFpOrRareOut = true; out.fn = h_crypto<6>; return kDecNormal; } // SHA256H
    if ((w & 0xFFE0FC00u) == 0x5E005000u) { isFpOrRareOut = true; out.fn = h_crypto<7>; return kDecNormal; } // SHA256H2
    if ((w & 0xFFFFFC00u) == 0x5E282800u) { isFpOrRareOut = true; out.fn = h_crypto<8>; return kDecNormal; } // SHA256SU0
    if ((w & 0xFFE0FC00u) == 0x5E006000u) { isFpOrRareOut = true; out.fn = h_crypto<9>; return kDecNormal; } // SHA256SU1
    // ARMv8 Hardware Crypto: SHA-1 (Bilibili 85%+ of remaining fallbacks!)
    if ((w & 0xFFFFFC00u) == 0x5E280800u) { isFpOrRareOut = true; out.fn = h_crypto<10>; return kDecNormal; } // SHA1H
    if ((w & 0xFFE0FC00u) == 0x5E000000u) { isFpOrRareOut = true; out.fn = h_crypto<11>; return kDecNormal; } // SHA1C
    if ((w & 0xFFE0FC00u) == 0x5E001000u) { isFpOrRareOut = true; out.fn = h_crypto<12>; return kDecNormal; } // SHA1P
    if ((w & 0xFFE0FC00u) == 0x5E002000u) { isFpOrRareOut = true; out.fn = h_crypto<13>; return kDecNormal; } // SHA1M
    if ((w & 0xFFE0FC00u) == 0x5E003000u) { isFpOrRareOut = true; out.fn = h_crypto<14>; return kDecNormal; } // SHA1SU0
    if ((w & 0xFFFFFC00u) == 0x5E281800u) { isFpOrRareOut = true; out.fn = h_crypto<15>; return kDecNormal; } // SHA1SU1

    // 2b. 64-bit NEON ADD/SUB/MUL (Hearthstone fb_top1 3.20M: ADD.2S 0x0ea18401!)
    if ((w & 0xFFE0FC00u) == 0x0E208400u) { isFpOrRareOut = true; out.fn = h_vint_64_extra<0>; return kDecNormal; } // ADD.8B
    if ((w & 0xFFE0FC00u) == 0x2E208400u) { isFpOrRareOut = true; out.fn = h_vint_64_extra<1>; return kDecNormal; } // SUB.8B
    if ((w & 0xFFE0FC00u) == 0x0E608400u) { isFpOrRareOut = true; out.fn = h_vint_64_extra<2>; return kDecNormal; } // ADD.4H
    if ((w & 0xFFE0FC00u) == 0x2E608400u) { isFpOrRareOut = true; out.fn = h_vint_64_extra<3>; return kDecNormal; } // SUB.4H
    if ((w & 0xFFE0FC00u) == 0x0EA08400u) { isFpOrRareOut = true; out.fn = h_vint_64_extra<4>; return kDecNormal; } // ADD.2S
    if ((w & 0xFFE0FC00u) == 0x2EA08400u) { isFpOrRareOut = true; out.fn = h_vint_64_extra<5>; return kDecNormal; } // SUB.2S
    if ((w & 0xFFE0FC00u) == 0x0EA09C00u) { isFpOrRareOut = true; out.fn = h_vint_64_extra<6>; return kDecNormal; } // MUL.2S
    if ((w & 0xFFE0FC00u) == 0x0E609C00u) { isFpOrRareOut = true; out.fn = h_vint_64_extra<7>; return kDecNormal; } // MUL.4H
    if ((w & 0xFFE0FC00u) == 0x4E609C00u) { isFpOrRareOut = true; out.fn = h_vint_64_extra<8>; return kDecNormal; } // MUL.8H

    // 2c. NEON REV64 / REV32 / REV16 (Hearthstone fb_top2 2.66M: REV64.4S 0x4ea00801!)
    if ((w & 0xBF3FFC00u) == 0x0E200800u) { // REV64 (sz=0:B, 1:H, 2:S)
        uint32_t sz = (w >> 22) & 3u;
        bool isQ = ((w >> 30) & 1u) != 0;
        if (sz <= 2u) {
            isFpOrRareOut = true;
            if (sz == 0u)      out.fn = isQ ? h_vrev<0,true> : h_vrev<0,false>;
            else if (sz == 1u) out.fn = isQ ? h_vrev<1,true> : h_vrev<1,false>;
            else               out.fn = isQ ? h_vrev<2,true> : h_vrev<2,false>;
            return kDecNormal;
        }
    }
    if ((w & 0xBF3FFC00u) == 0x2E200800u) { // REV32 (sz=0:B, 1:H)
        uint32_t sz = (w >> 22) & 3u;
        bool isQ = ((w >> 30) & 1u) != 0;
        if (sz <= 1u) {
            isFpOrRareOut = true;
            out.fn = (sz == 0u) ? (isQ ? h_vrev<3,true> : h_vrev<3,false>)
                                : (isQ ? h_vrev<4,true> : h_vrev<4,false>);
            return kDecNormal;
        }
    }
    if ((w & 0xBF3FFC00u) == 0x0E201800u) { // REV16 (sz=0:B)
        uint32_t sz = (w >> 22) & 3u;
        bool isQ = ((w >> 30) & 1u) != 0;
        if (sz == 0u) {
            isFpOrRareOut = true;
            out.fn = isQ ? h_vrev<5,true> : h_vrev<5,false>;
            return kDecNormal;
        }
    }

    // 2d. NEON EXT Vd.8B/16B, Vn, Vm, #imm4 (Hearthstone fb_top3 2.00M: 0x6e114251!)
    if ((w & 0xBFE08400u) == 0x2E000000u) {
        bool isQ = ((w >> 30) & 1u) != 0;
        uint32_t imm4 = (w >> 11) & 0xFu;
        if (isQ || (imm4 & 8u) == 0u) {
            isFpOrRareOut = true;
            out.aux2 = static_cast<uint8_t>(imm4);
            out.fn = isQ ? h_vext<true> : h_vext<false>;
            return kDecNormal;
        }
    }

    // 2e. DUP.2S Vd, Wn (Hearthstone fb_top3 713K: 0x0e040d21!)
    if ((w & 0xFFFFFC00u) == 0x0E040C00u) {
        isFpOrRareOut = true;
        out.rn = regRead((w >> 5) & 31u, false);
        out.fn = h_vdup_2s_gpr;
        return kDecNormal;
    }

    // 2f. UZP1 / TRN1 / UZP2 / TRN2 (Hearthstone fb_top5 290K: uzp1 v19.4s = 0x4e911a33!)
    // Encoding: 0 Q 0 01110 size 0 Rm 0 opc(14:12) 10 Rn Rd
    // opc: 1=UZP1, 2=TRN1, 5=UZP2, 6=TRN2
    if ((w & 0xBF208C00u) == 0x0E000800u) {
        uint32_t sz  = (w >> 22) & 3u;
        uint32_t opc = (w >> 12) & 7u;
        bool isQ = ((w >> 30) & 1u) != 0;
        if (sz <= 2u && (opc == 1u || opc == 2u || opc == 5u || opc == 6u)) {
            uint8_t kind = (opc == 1u) ? 0u : (opc == 2u) ? 1u : (opc == 5u) ? 2u : 3u;
            isFpOrRareOut = true;
            out.fn = pickVpermuteFn(kind, static_cast<uint8_t>(sz), isQ);
            return kDecNormal;
        }
    }

    // 2g. XTN / XTN2 (Hearthstone fb_top6 286K: xtn v18.2s, v18.2d = 0x0ea12a52!)
    // Encoding: 0 Q 0 01110 size 100001 001010 Rn Rd
    if ((w & 0xBF3FFC00u) == 0x0E212800u) {
        uint32_t sz = (w >> 22) & 3u;
        bool isQ = ((w >> 30) & 1u) != 0;
        if (sz <= 2u) {
            isFpOrRareOut = true;
            out.aux2 = 0u;
            out.fn = pickVnarrowFn(static_cast<uint8_t>(sz), 0u, isQ);
            return kDecNormal;
        }
    }

    // 3. Guarded NEON Structure LD1 / ST1 (1..4 regs, offset / post-imm / post-reg) & LD1R
    if ((w & 0xBF200000u) == 0x0C000000u) {
        bool post = ((w >> 23) & 1u) != 0;
        uint32_t rm = (w >> 16) & 31u;
        if (post || rm == 0u) {
            uint32_t opc = (w >> 12) & 0xFu;
            uint8_t nregs = (opc == 7u) ? 1u : (opc == 10u) ? 2u : (opc == 6u) ? 3u : (opc == 2u) ? 4u : 0u;
            if (nregs != 0u) {
                bool isLoad = ((w >> 22) & 1u) != 0;
                bool isQ = ((w >> 30) & 1u) != 0;
                uint8_t wb = !post ? 0u : ((rm == 31u) ? 1u : 2u);
                isFpOrRareOut = true;
                out.rn = regRead((w >> 5) & 31u, true);
                out.rm = (wb == 2u) ? regRead(rm, false) : 32u;
                out.aux = nregs;
                out.aux16 = idxInPage;
                out.fn = pickLd1St1Fn(isLoad, isQ, wb);
                return kDecNormal;
            }
        }
    }
    if ((w & 0xBF60F000u) == 0x0D40C000u) { // LD1R (no-offset & post-index)
        bool post = ((w >> 23) & 1u) != 0;
        uint32_t rm = (w >> 16) & 31u;
        if (post || rm == 0u) {
            bool isQ = ((w >> 30) & 1u) != 0;
            uint8_t sz = static_cast<uint8_t>((w >> 10) & 3u);
            uint8_t wb = !post ? 0u : ((rm == 31u) ? 1u : 2u);
            isFpOrRareOut = true;
            out.rn = regRead((w >> 5) & 31u, true);
            out.rm = (wb == 2u) ? regRead(rm, false) : 32u;
            out.aux16 = idxInPage;
            out.fn = pickLd1rFn(sz, isQ, wb);
            return kDecNormal;
        }
    }

    // 4. Scalar MOVI Dd (#imm64 — Bilibili 23.36M-hit fb_top1!), MOVI.4H/8H, MVNI.2S/4S/4H/8H
    if ((w & 0xFFF8FC00u) == 0x2F00E400u) { // MOVI Dd, #imm64
        isFpOrRareOut = true;
        uint32_t imm8 = (((w >> 16) & 7u) << 5) | ((w >> 5) & 0x1Fu);
        uint64_t mask64 = 0ULL;
        for (uint32_t b = 0; b < 8u; ++b) {
            if ((imm8 >> b) & 1u) mask64 |= (0xFFULL << (b * 8u));
        }
        out.imm64 = mask64;
        out.fn = h_vmovi_ext<0>;
        return kDecNormal;
    }
    if ((w & 0xBFF8DC00u) == 0x0F008400u) { // MOVI.4H / MOVI.8H
        isFpOrRareOut = true;
        bool isQ = ((w >> 30) & 1u) != 0;
        uint32_t imm8 = (((w >> 16) & 7u) << 5) | ((w >> 5) & 0x1Fu);
        uint32_t sh = ((w >> 13) & 1u) * 8u;
        out.imm64 = static_cast<uint64_t>(imm8 << sh);
        out.fn = isQ ? h_vmovi_ext<1> : h_vmovi_ext<2>;
        return kDecNormal;
    }
    if ((w & 0xBFF89C00u) == 0x2F000400u) { // MVNI.2S / MVNI.4S
        isFpOrRareOut = true;
        bool isQ = ((w >> 30) & 1u) != 0;
        uint32_t imm8 = (((w >> 16) & 7u) << 5) | ((w >> 5) & 0x1Fu);
        uint32_t sh = ((w >> 13) & 3u) * 8u;
        out.imm64 = static_cast<uint32_t>(~(imm8 << sh));
        out.fn = isQ ? h_vdup_mov<11> : h_vdup_mov<12>;
        return kDecNormal;
    }
    if ((w & 0xBFF8DC00u) == 0x2F008400u) { // MVNI.4H / MVNI.8H
        isFpOrRareOut = true;
        bool isQ = ((w >> 30) & 1u) != 0;
        uint32_t imm8 = (((w >> 16) & 7u) << 5) | ((w >> 5) & 0x1Fu);
        uint32_t sh = ((w >> 13) & 1u) * 8u;
        out.imm64 = static_cast<uint16_t>(~(imm8 << sh));
        out.fn = isQ ? h_vmovi_ext<1> : h_vmovi_ext<2>;
        return kDecNormal;
    }

    // 5. NEON Shift Immediate extensions: USHLL/SSHLL/UXTL/SXTL, SHRN/RSHRN/SQSHRN/UQSHRN/SQSHRUN,
    //    SRSHR/URSHR/SSRA/USRA/SRSRA/URSRA/SLI/SRI
    if ((w & 0x9F800400u) == 0x0F000400u) {
        uint32_t immh = (w >> 19) & 0xFu;
        if (immh != 0u) {
            bool isQ = ((w >> 30) & 1u) != 0;
            bool isU = ((w >> 29) & 1u) != 0;
            uint32_t imm7 = (immh << 3) | ((w >> 16) & 7u);
            uint32_t opc = (w >> 11) & 0x1Fu;
            uint8_t elemSz = (immh == 1u) ? 0u : (immh <= 3u) ? 1u : (immh <= 7u) ? 2u : 3u;
            // USHLL / SSHLL / UXTL / SXTL (Hearthstone 6.96M-hit 0x2f10a4a5!)
            if (opc == 20u && elemSz <= 2u) {
                isFpOrRareOut = true;
                out.aux2 = static_cast<uint8_t>(imm7 - (8u << elemSz));
                if (elemSz == 0)      out.fn = isU ? (isQ ? h_vwiden_shl<0,true,true> : h_vwiden_shl<0,true,false>)
                                                   : (isQ ? h_vwiden_shl<0,false,true> : h_vwiden_shl<0,false,false>);
                else if (elemSz == 1) out.fn = isU ? (isQ ? h_vwiden_shl<1,true,true> : h_vwiden_shl<1,true,false>)
                                                   : (isQ ? h_vwiden_shl<1,false,true> : h_vwiden_shl<1,false,false>);
                else                  out.fn = isU ? (isQ ? h_vwiden_shl<2,true,true> : h_vwiden_shl<2,true,false>)
                                                   : (isQ ? h_vwiden_shl<2,false,true> : h_vwiden_shl<2,false,false>);
                return kDecNormal;
            }
            // SHRN/RSHRN/SQSHRUN/SQRSHRUN/SQSHRN/SQRSHRN/UQSHRN/UQRSHRN
            if (opc >= 16u && opc <= 19u && elemSz <= 2u) {
                isFpOrRareOut = true;
                out.aux2 = static_cast<uint8_t>((16u << elemSz) - imm7);
                uint8_t mode = 0u;
                if (opc == 16u) mode = isU ? 2u : 0u;
                else if (opc == 17u) mode = isU ? 3u : 1u;
                else if (opc == 18u) mode = isU ? 6u : 4u;
                else                 mode = isU ? 7u : 5u;
                out.fn = pickVnarrowFn(elemSz, mode, isQ);
                return kDecNormal;
            }
            // SRSHR/URSHR/SSRA/USRA/SRSRA/URSRA/SLI/SRI
            if (!(elemSz == 3u && !isQ)) {
                uint32_t top = 16u << elemSz;
                if (opc == 2u) { // SSRA / USRA
                    isFpOrRareOut = true; out.aux2 = static_cast<uint8_t>(top - imm7);
                    out.fn = pickVshiftRaFn(isU ? 3u : 2u, elemSz, isQ); return kDecNormal;
                }
                if (opc == 4u) { // SRSHR / URSHR
                    isFpOrRareOut = true; out.aux2 = static_cast<uint8_t>(top - imm7);
                    out.fn = pickVshiftRaFn(isU ? 1u : 0u, elemSz, isQ); return kDecNormal;
                }
                if (opc == 6u) { // SRSRA / URSRA
                    isFpOrRareOut = true; out.aux2 = static_cast<uint8_t>(top - imm7);
                    out.fn = pickVshiftRaFn(isU ? 5u : 4u, elemSz, isQ); return kDecNormal;
                }
                if (opc == 8u && isU) { // SRI
                    isFpOrRareOut = true; out.aux2 = static_cast<uint8_t>(top - imm7);
                    out.fn = pickVshiftRaFn(7u, elemSz, isQ); return kDecNormal;
                }
                if (opc == 10u && isU) { // SLI
                    isFpOrRareOut = true; out.aux2 = static_cast<uint8_t>(imm7 - (8u << elemSz));
                    out.fn = pickVshiftRaFn(6u, elemSz, isQ); return kDecNormal;
                }
            }
        }
    }

    return kDecUnsup;
}
