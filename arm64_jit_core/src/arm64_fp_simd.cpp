#include "arm64_jit_core/arm64_fp_simd.h"
#ifdef SVBOX_HYBRID_BRIDGE_FREESTANDING
#include "svbox_freestanding_math.h"
#else

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#endif

namespace arm64_jit {

namespace {

inline float fp16ToFp32(uint16_t h) {
    uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t frac = h & 0x03FFu;
    uint32_t u = 0;
    if (exp == 0u) {
        if (frac == 0u) {
            u = sign;
        } else {
            int e = -14;
            while ((frac & 0x0400u) == 0u) { frac <<= 1; --e; }
            frac &= 0x03FFu;
            u = sign | (static_cast<uint32_t>(e + 127) << 23) | (frac << 13);
        }
    } else if (exp == 31u) {
        u = sign | 0x7F800000u | (frac << 13);
    } else {
        u = sign | ((exp + 112u) << 23) | (frac << 13);
    }
    float f = 0.0f;
    std::memcpy(&f, &u, 4);
    return f;
}

inline uint16_t fp32ToFp16(float f) {
    uint32_t u = 0;
    std::memcpy(&u, &f, 4);
    uint16_t sign = static_cast<uint16_t>((u >> 16) & 0x8000u);
    int exp = static_cast<int>((u >> 23) & 0xFFu) - 127;
    uint32_t frac = u & 0x007FFFFFu;
    if (exp == 128) {
        return static_cast<uint16_t>(sign | 0x7C00u | (frac ? 0x0200u | static_cast<uint16_t>(frac >> 13) : 0u));
    }
    if (exp > 15) return static_cast<uint16_t>(sign | 0x7C00u);
    if (exp < -24) return sign;
    if (exp < -14) {
        uint32_t m = (0x00800000u | frac) >> static_cast<uint32_t>(-14 - exp + 13);
        return static_cast<uint16_t>(sign | (m & 0x03FFu));
    }
    uint32_t h = static_cast<uint32_t>((exp + 15) << 10) | (frac >> 13);
    if ((frac & 0x1000u) && ((frac & 0x0FFFu) || (h & 1u))) ++h;
    return static_cast<uint16_t>(sign | h);
}

inline uint64_t satSigned( __int128 v, int bitsW) {
    __int128 lo = -(static_cast<__int128>(1) << (bitsW - 1));
    __int128 hi = (static_cast<__int128>(1) << (bitsW - 1)) - 1;
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return static_cast<uint64_t>(v);
}

inline uint64_t satUnsigned( __int128 v, int bitsW) {
    if (v < 0) return 0ULL;
    unsigned __int128 hi = (bitsW >= 64) ? ~static_cast<unsigned __int128>(0)
                                         : ((static_cast<unsigned __int128>(1) << bitsW) - 1);
    unsigned __int128 uv = static_cast<unsigned __int128>(v);
    if (uv > hi) uv = hi;
    return static_cast<uint64_t>(uv);
}

inline uint64_t sqdmulhElem(int64_t a, int64_t b, int bitsW, bool round) {
    __int128 p = static_cast<__int128>(a) * static_cast<__int128>(b) * 2;
    if (round) p += (static_cast<__int128>(1) << (bitsW - 1));
    return satSigned(p >> bitsW, bitsW);
}

inline uint32_t bits(uint32_t v, int hi, int lo) {
    return (v >> lo) & ((1u << (hi - lo + 1)) - 1u);
}

inline uint64_t readX(const Arm64CpuState& cpu, uint8_t r, bool is64) {
    if (r == 31) return 0;
    return is64 ? cpu.x[r] : static_cast<uint32_t>(cpu.x[r]);
}

inline void writeX(Arm64CpuState& cpu, uint8_t r, uint64_t v, bool is64) {
    if (r == 31) return;
    cpu.x[r] = is64 ? v : static_cast<uint32_t>(v);
}

inline uint64_t readSp(const Arm64CpuState& cpu, uint8_t r) {
    return (r == 31) ? cpu.sp : cpu.x[r];
}

inline void writeSp(Arm64CpuState& cpu, uint8_t r, uint64_t v) {
    if (r == 31) cpu.sp = v;
    else cpu.x[r] = v;
}

inline float readF32(const Arm64CpuState& cpu, uint8_t r) {
    float f = 0.0f;
    std::memcpy(&f, cpu.v[r], 4);
    return f;
}

inline void writeF32(Arm64CpuState& cpu, uint8_t r, float f) {
    std::memset(cpu.v[r], 0, 16);
    std::memcpy(cpu.v[r], &f, 4);
}

inline double readF64(const Arm64CpuState& cpu, uint8_t r) {
    double d = 0.0;
    std::memcpy(&d, cpu.v[r], 8);
    return d;
}

inline void writeF64(Arm64CpuState& cpu, uint8_t r, double d) {
    std::memset(cpu.v[r], 0, 16);
    std::memcpy(cpu.v[r], &d, 8);
}

inline uint64_t readU64Elem(const uint8_t v[16], int elemSize, int idx) {
    uint64_t res = 0;
    std::memcpy(&res, v + idx * elemSize, static_cast<size_t>(elemSize));
    return res;
}

inline int64_t readS64Elem(const uint8_t v[16], int elemSize, int idx) {
    uint64_t u = readU64Elem(v, elemSize, idx);
    switch (elemSize) {
        case 1: return static_cast<int8_t>(u);
        case 2: return static_cast<int16_t>(u);
        case 4: return static_cast<int32_t>(u);
        default: return static_cast<int64_t>(u);
    }
}

inline void writeElem(uint8_t v[16], int elemSize, int idx, uint64_t val) {
    std::memcpy(v + idx * elemSize, &val, static_cast<size_t>(elemSize));
}

// IEEE-754 expand ARMv8 8-bit FP immediate
double expandFpImm64(uint32_t imm8) {
    uint64_t sign = (imm8 >> 7) & 1u;
    uint64_t b6 = (imm8 >> 6) & 1u;
    uint64_t expRest = (imm8 >> 4) & 3u;
    uint64_t frac = imm8 & 0xFu;
    uint64_t exp = ((b6 ^ 1u) << 10) | (b6 ? 0x3FCULL : 0ULL) | expRest;
    uint64_t raw = (sign << 63) | (exp << 52) | (frac << 48);
    double d = 0.0;
    std::memcpy(&d, &raw, 8);
    return d;
}

float expandFpImm32(uint32_t imm8) {
    uint32_t sign = (imm8 >> 7) & 1u;
    uint32_t b6 = (imm8 >> 6) & 1u;
    uint32_t expRest = (imm8 >> 4) & 3u;
    uint32_t frac = imm8 & 0xFu;
    uint32_t exp = ((b6 ^ 1u) << 7) | (b6 ? 0x7Cu : 0u) | expRest;
    uint32_t raw = (sign << 31) | (exp << 23) | (frac << 19);
    float f = 0.0f;
    std::memcpy(&f, &raw, 4);
    return f;
}

uint32_t fpCompareFlags(double a, double b) {
    if (std::isnan(a) || std::isnan(b)) {
        return kFlagC | kFlagV; // unordered: NZCV = 0011
    }
    if (a == b) return kFlagZ | kFlagC;       // equal: NZCV = 0110
    if (a < b)  return kFlagN;                // less:  NZCV = 1000
    return kFlagC;                            // greater: NZCV = 0010
}

double roundFpMode(double x, uint32_t rmode) {
    switch (rmode) {
        case 0: return std::nearbyint(x); // N (ties to even)
        case 1: return std::ceil(x);      // P (+inf)
        case 2: return std::floor(x);     // M (-inf)
        case 3: return std::trunc(x);     // Z (zero)
        case 4: return std::round(x);     // A (ties away)
        default: return std::trunc(x);
    }
}

uint64_t fpToInt(double x, bool isSigned, bool is64, uint32_t rmode) {
    if (std::isnan(x)) return 0;
    double r = roundFpMode(x, rmode);
    if (isSigned) {
        if (is64) {
            if (r >= 9223372036854775808.0) return static_cast<uint64_t>(INT64_MAX);
            if (r <= -9223372036854775808.0) return static_cast<uint64_t>(INT64_MIN);
            return static_cast<uint64_t>(static_cast<int64_t>(r));
        } else {
            if (r >= 2147483647.0) return static_cast<uint32_t>(INT32_MAX);
            if (r <= -2147483648.0) return static_cast<uint32_t>(INT32_MIN);
            return static_cast<uint32_t>(static_cast<int32_t>(r));
        }
    } else {
        if (r <= 0.0) return 0;
        if (is64) {
            if (r >= 18446744073709551616.0) return UINT64_MAX;
            return static_cast<uint64_t>(r);
        } else {
            if (r >= 4294967295.0) return UINT32_MAX;
            return static_cast<uint32_t>(r);
        }
    }
}

inline uint8_t* fpTranslateMem(uint8_t* memBase, size_t memLimit,
                               uint64_t addr, size_t len) {
    addr &= 0x00FFFFFFFFFFFFFFULL; // ARMv8-A EL0 Top-Byte Ignore (TBI0)
#ifdef SVBOX_HYBRID_BRIDGE_FREESTANDING
    (void)memBase;
    (void)memLimit;
    (void)len;
    return reinterpret_cast<uint8_t*>(addr);
#else
    if (memBase == nullptr && memLimit == 0) {
        return reinterpret_cast<uint8_t*>(addr);
    }
    if (__builtin_expect(addr > 0 && addr < memLimit && len <= memLimit - addr, 1)) {
        return memBase + addr;
    }
    return nullptr;
#endif
}

// =========================================================================
// ASIMD Load/Store Structures (LD1/ST1/LD1R)
// =========================================================================
bool tryExecAsimdLdSt(Arm64CpuState& cpu, uint8_t* memBase, size_t memLimit,
                      uint32_t raw, bool checkOnly, bool& handled) {
    handled = false;
    // LD1/ST1 multiple structures: bits[31]=0, [29:24]=001100, [21]=0
    // post-index:                  bits[31]=0, [29:24]=001100, [21]=1 (bit 23=1)
    if ((raw & 0xBFBF0000u) == 0x0C000000u || (raw & 0xBFA00000u) == 0x0C800000u) {
        const uint32_t Q = bits(raw, 30, 30);
        const uint32_t L = bits(raw, 22, 22);
        const uint32_t post = bits(raw, 23, 23);
        const uint32_t rm = bits(raw, 20, 16);
        const uint32_t opcode = bits(raw, 15, 12);
        const uint32_t size = bits(raw, 11, 10);
        const uint32_t rn = bits(raw, 9, 5);
        const uint32_t rt = bits(raw, 4, 0);

        // Identify LD1/ST1 multiple (opcode: 7=1reg, 10=2reg, 6=3reg, 2=4reg)
        // Also LD2/ST2 (opcode 8), LD3/ST3 (opcode 4), LD4/ST4 (opcode 0)
        int nregs = 0;
        bool interleaved = false;
        switch (opcode) {
            case 0x7u: nregs = 1; break;
            case 0xAu: nregs = 2; break;
            case 0x6u: nregs = 3; break;
            case 0x2u: nregs = 4; break;
            case 0x8u: nregs = 2; interleaved = true; break;
            case 0x4u: nregs = 3; interleaved = true; break;
            case 0x0u: nregs = 4; interleaved = true; break;
            default: return true;
        }
        handled = true;
        if (checkOnly) return true;

        const size_t regBytes = Q ? 16u : 8u;
        const size_t elemSize = 1u << size;
        const size_t totalBytes = regBytes * static_cast<size_t>(nregs);
        uint64_t addr = readSp(cpu, static_cast<uint8_t>(rn));
        uint8_t* hostPtr = fpTranslateMem(memBase, memLimit, addr, totalBytes);
        if (!hostPtr) {
            cpu.fault_addr = addr;
            cpu.exit_reason = static_cast<uint32_t>(ExitReason::kFaultMemory);
            return false;
        }

        if (!interleaved) {
            for (int i = 0; i < nregs; ++i) {
                uint8_t r = static_cast<uint8_t>((rt + i) & 31u);
                if (L) {
                    std::memset(cpu.v[r], 0, 16);
                    std::memcpy(cpu.v[r], hostPtr + i * regBytes, regBytes);
                } else {
                    std::memcpy(hostPtr + i * regBytes, cpu.v[r], regBytes);
                }
            }
        } else {
            size_t elemsPerReg = regBytes / elemSize;
            if (L) {
                for (int i = 0; i < nregs; ++i) std::memset(cpu.v[(rt + i) & 31u], 0, 16);
            }
            size_t off = 0;
            for (size_t e = 0; e < elemsPerReg; ++e) {
                for (int i = 0; i < nregs; ++i) {
                    uint8_t r = static_cast<uint8_t>((rt + i) & 31u);
                    if (L) {
                        std::memcpy(cpu.v[r] + e * elemSize, hostPtr + off, elemSize);
                    } else {
                        std::memcpy(hostPtr + off, cpu.v[r] + e * elemSize, elemSize);
                    }
                    off += elemSize;
                }
            }
        }

        if (post) {
            uint64_t inc = (rm == 31) ? totalBytes : readX(cpu, static_cast<uint8_t>(rm), true);
            writeSp(cpu, static_cast<uint8_t>(rn), addr + inc);
        }
        return true;
    }

    // LD1R / LD2R / LD3R / LD4R (load single structure and replicate) & LD1/ST1 single lane
    // bits[31]=0, [29:24]=001101
    if ((raw & 0xBF000000u) == 0x0D000000u) {
        const uint32_t Q = bits(raw, 30, 30);
        const uint32_t post = bits(raw, 23, 23);
        const uint32_t L = bits(raw, 22, 22);
        const uint32_t R = bits(raw, 21, 21);
        const uint32_t rm = bits(raw, 20, 16);
        const uint32_t opcode = bits(raw, 15, 13);
        const uint32_t S = bits(raw, 12, 12);
        const uint32_t size = bits(raw, 11, 10);
        const uint32_t rn = bits(raw, 9, 5);
        const uint32_t rt = bits(raw, 4, 0);

        if (L == 1 && (opcode == 6u || opcode == 7u)) {
            // LD1R (op=6,R=0), LD2R (op=6,R=1), LD3R (op=7,R=0), LD4R (op=7,R=1)
            int nregs = ((opcode & 1u) ? 2 : 0) + (R ? 2 : 1);
            handled = true;
            if (checkOnly) return true;

            size_t elemSize = 1u << size;
            size_t regBytes = Q ? 16u : 8u;
            size_t totalBytes = elemSize * static_cast<size_t>(nregs);
            uint64_t addr = readSp(cpu, static_cast<uint8_t>(rn));
            uint8_t* hostPtr = fpTranslateMem(memBase, memLimit, addr, totalBytes);
            if (!hostPtr) {
                cpu.fault_addr = addr;
                cpu.exit_reason = static_cast<uint32_t>(ExitReason::kFaultMemory);
                return false;
            }
            for (int i = 0; i < nregs; ++i) {
                uint8_t r = static_cast<uint8_t>((rt + i) & 31u);
                std::memset(cpu.v[r], 0, 16);
                for (size_t off = 0; off < regBytes; off += elemSize) {
                    std::memcpy(cpu.v[r] + off, hostPtr + i * elemSize, elemSize);
                }
            }
            if (post) {
                uint64_t inc = (rm == 31) ? totalBytes : readX(cpu, static_cast<uint8_t>(rm), true);
                writeSp(cpu, static_cast<uint8_t>(rn), addr + inc);
            }
            return true;
        }

        // LD1/ST1..LD4/ST4 single lane: opcode bits[15:13] in 0..5
        if (opcode <= 5u) {
            const uint32_t opBase = opcode & ~1u;
            const int nregs = ((opcode & 1u) ? 2 : 0) + (R ? 2 : 1);
            size_t elemSize = 1;
            int lane = 0;
            if (opBase == 0u) {
                elemSize = 1;
                lane = static_cast<int>((Q << 3) | (S << 2) | size);
            } else if (opBase == 2u) {
                if (size & 1u) return true;
                elemSize = 2;
                lane = static_cast<int>((Q << 2) | (S << 1) | (size >> 1));
            } else {
                if ((size & 1u) == 0u) {
                    if (size == 2u) return true;
                    elemSize = 4;
                    lane = static_cast<int>((Q << 1) | S);
                } else {
                    if (S != 0u || size != 1u) return true;
                    elemSize = 8;
                    lane = static_cast<int>(Q);
                }
            }
            handled = true;
            if (checkOnly) return true;

            const size_t totalBytes = elemSize * static_cast<size_t>(nregs);
            uint64_t addr = readSp(cpu, static_cast<uint8_t>(rn));
            uint8_t* hostPtr = fpTranslateMem(memBase, memLimit, addr, totalBytes);
            if (!hostPtr) {
                cpu.fault_addr = addr;
                cpu.exit_reason = static_cast<uint32_t>(ExitReason::kFaultMemory);
                return false;
            }
            for (int i = 0; i < nregs; ++i) {
                uint8_t r = static_cast<uint8_t>((rt + i) & 31u);
                if (L) {
                    std::memcpy(cpu.v[r] + lane * elemSize, hostPtr + i * elemSize, elemSize);
                } else {
                    std::memcpy(hostPtr + i * elemSize, cpu.v[r] + lane * elemSize, elemSize);
                }
            }
            if (post) {
                uint64_t inc = (rm == 31) ? totalBytes : readX(cpu, static_cast<uint8_t>(rm), true);
                writeSp(cpu, static_cast<uint8_t>(rn), addr + inc);
            }
            return true;
        }
    }
    return true;
}

// =========================================================================
// Scalar Floating-Point Instructions (op0 = x111, bit28 = 0, bit24 = 1 -> 0x1E..)
// =========================================================================
bool tryExecScalarFp(Arm64CpuState& cpu, uint32_t raw, bool checkOnly, bool& handled) {
    handled = false;
    // Scalar FP data processing: bits[28:24] = 11110 (0x1E) and bit[30] = 0
    if ((raw & 0x5F000000u) != 0x1E000000u) return true;

    const uint32_t sf = bits(raw, 31, 31);
    const uint32_t S = bits(raw, 29, 29);
    const uint32_t ftype = bits(raw, 23, 22); // 0=S(32), 1=D(64), 2=D[1] for FMOV
    const uint32_t b21 = bits(raw, 21, 21);
    const uint8_t rd = static_cast<uint8_t>(bits(raw, 4, 0));
    const uint8_t rn = static_cast<uint8_t>(bits(raw, 9, 5));
    const uint8_t rm = static_cast<uint8_t>(bits(raw, 20, 16));
    const uint8_t ra = static_cast<uint8_t>(bits(raw, 14, 10));

    // 1. FP 3-source: FMADD / FMSUB / FNMADD / FNMSUB (bit24=1 -> 0x1F000000 handled below)

    // 2a. Conversion between FP and fixed-point: S=0, b21=0, scale=bits[15:10]
    if (S == 0 && b21 == 0 && (ftype == 0u || ftype == 1u)) {
        const uint32_t rmode = bits(raw, 20, 19);
        const uint32_t opcode = bits(raw, 18, 16);
        const uint32_t scale = bits(raw, 15, 10);
        const int fbits = 64 - static_cast<int>(scale);
        const bool is64Gpr = (sf != 0);
        if (rmode == 0u && (opcode == 2u || opcode == 3u)) {
            // SCVTF (opcode=2) / UCVTF (opcode=3) fixed-point -> FP
            handled = true;
            if (checkOnly) return true;
            uint64_t src = readX(cpu, rn, is64Gpr);
            double dv = 0.0;
            if (opcode == 2u) {
                dv = is64Gpr ? static_cast<double>(static_cast<int64_t>(src))
                             : static_cast<double>(static_cast<int32_t>(src));
            } else {
                dv = is64Gpr ? static_cast<double>(src)
                             : static_cast<double>(static_cast<uint32_t>(src));
            }
            dv = std::ldexp(dv, -fbits);
            if (ftype == 0u) writeF32(cpu, rd, static_cast<float>(dv));
            else writeF64(cpu, rd, dv);
            return true;
        }
        if (rmode == 3u && (opcode == 0u || opcode == 1u)) {
            // FCVTZS (opcode=0) / FCVTZU (opcode=1) FP -> fixed-point
            handled = true;
            if (checkOnly) return true;
            double v = (ftype == 0u) ? static_cast<double>(readF32(cpu, rn)) : readF64(cpu, rn);
            v = std::ldexp(v, fbits);
            writeX(cpu, rd, fpToInt(v, opcode == 0u, is64Gpr, 3u), is64Gpr);
            return true;
        }
    }

    // 2. Conversion between FP and integer (including FMOV GPR<->FP): b21=1, bits[15:10]=000000
    if (S == 0 && b21 == 1 && bits(raw, 15, 10) == 0u) {
        const uint32_t rmode = bits(raw, 20, 19);
        const uint32_t opcode = bits(raw, 18, 16);
        const bool is64Gpr = (sf != 0);

        if (opcode == 6u && (rmode == 0u || rmode == 1u)) {
            // FMOV GPR <- FP (S, D, or Vn.D[1])
            handled = true;
            if (checkOnly) return true;
            if (ftype == 0 && rmode == 0) {
                uint32_t u = 0; std::memcpy(&u, cpu.v[rn], 4);
                writeX(cpu, rd, u, false);
            } else if (ftype == 1 && rmode == 0) {
                uint64_t u = 0; std::memcpy(&u, cpu.v[rn], 8);
                writeX(cpu, rd, u, true);
            } else if (ftype == 2 && rmode == 1) {
                uint64_t u = 0; std::memcpy(&u, cpu.v[rn] + 8, 8);
                writeX(cpu, rd, u, true);
            }
            return true;
        }
        if (opcode == 7u && (rmode == 0u || rmode == 1u)) {
            // FMOV FP <- GPR (S, D, or Vd.D[1])
            handled = true;
            if (checkOnly) return true;
            if (ftype == 0 && rmode == 0) {
                uint32_t u = static_cast<uint32_t>(readX(cpu, rn, false));
                std::memset(cpu.v[rd], 0, 16);
                std::memcpy(cpu.v[rd], &u, 4);
            } else if (ftype == 1 && rmode == 0) {
                uint64_t u = readX(cpu, rn, true);
                std::memset(cpu.v[rd], 0, 16);
                std::memcpy(cpu.v[rd], &u, 8);
            } else if (ftype == 2 && rmode == 1) {
                uint64_t u = readX(cpu, rn, true);
                std::memcpy(cpu.v[rd] + 8, &u, 8);
            }
            return true;
        }
        if ((opcode == 2u || opcode == 3u) && rmode == 0u && (ftype == 0u || ftype == 1u)) {
            // SCVTF (opcode=2) / UCVTF (opcode=3)
            handled = true;
            if (checkOnly) return true;
            uint64_t src = readX(cpu, rn, is64Gpr);
            double dv = 0.0;
            if (opcode == 2u) {
                dv = is64Gpr ? static_cast<double>(static_cast<int64_t>(src))
                             : static_cast<double>(static_cast<int32_t>(src));
            } else {
                dv = is64Gpr ? static_cast<double>(src)
                             : static_cast<double>(static_cast<uint32_t>(src));
            }
            if (ftype == 0u) writeF32(cpu, rd, static_cast<float>(dv));
            else writeF64(cpu, rd, dv);
            return true;
        }
        if ((opcode == 0u || opcode == 1u || opcode == 4u || opcode == 5u) &&
            (ftype == 0u || ftype == 1u)) {
            // FCVTNS/U (rmode=0,op=0/1), FCVTPS/U (rmode=1), FCVTMS/U (rmode=2),
            // FCVTZS/U (rmode=3), FCVTAS/U (rmode=0,op=4/5)
            handled = true;
            if (checkOnly) return true;
            double v = (ftype == 0u) ? static_cast<double>(readF32(cpu, rn)) : readF64(cpu, rn);
            bool isSigned = ((opcode & 1u) == 0u);
            uint32_t effMode = (opcode >= 4u) ? 4u : rmode;
            writeX(cpu, rd, fpToInt(v, isSigned, is64Gpr, effMode), is64Gpr);
            return true;
        }
    }

    // 3. FP Data-Processing (1 source): sf=0, S=0, b21=1, bits[14:10]=10000
    if (sf == 0 && S == 0 && b21 == 1 && bits(raw, 14, 10) == 0x10u &&
        (ftype == 0u || ftype == 1u || ftype == 3u)) {
        const uint32_t opcode = bits(raw, 20, 15);
        if (ftype == 3u && opcode != 0x04u && opcode != 0x05u) {
            return true;
        }
        handled = true;
        if (checkOnly) return true;
        double v = 0.0;
        if (ftype == 0u) v = static_cast<double>(readF32(cpu, rn));
        else if (ftype == 1u) v = readF64(cpu, rn);
        else {
            uint16_t h = 0; std::memcpy(&h, cpu.v[rn], 2);
            v = static_cast<double>(fp16ToFp32(h));
        }
        if (opcode == 0x00u) { // FMOV reg
            if (ftype == 0u) writeF32(cpu, rd, readF32(cpu, rn));
            else writeF64(cpu, rd, readF64(cpu, rn));
            return true;
        }
        if (opcode == 0x01u) { // FABS
            if (ftype == 0u) writeF32(cpu, rd, std::fabs(readF32(cpu, rn)));
            else writeF64(cpu, rd, std::fabs(v));
            return true;
        }
        if (opcode == 0x02u) { // FNEG
            if (ftype == 0u) writeF32(cpu, rd, -readF32(cpu, rn));
            else writeF64(cpu, rd, -v);
            return true;
        }
        if (opcode == 0x03u) { // FSQRT
            if (ftype == 0u) writeF32(cpu, rd, std::sqrt(readF32(cpu, rn)));
            else writeF64(cpu, rd, std::sqrt(v));
            return true;
        }
        if (opcode == 0x04u) { // FCVT S <- D/H
            writeF32(cpu, rd, static_cast<float>(v));
            return true;
        }
        if (opcode == 0x05u) { // FCVT D <- S/H
            writeF64(cpu, rd, v);
            return true;
        }
        if (opcode == 0x07u) { // FCVT H <- S/D
            uint16_t h = fp32ToFp16(static_cast<float>(v));
            std::memset(cpu.v[rd], 0, 16);
            std::memcpy(cpu.v[rd], &h, 2);
            return true;
        }
        if (opcode >= 0x08u && opcode <= 0x0Fu) { // FRINTN/P/M/Z/A/X/I
            uint32_t rmMode = (opcode == 0x0Cu) ? 4u : ((opcode >= 0x0Eu) ? 0u : (opcode & 3u));
            double r = roundFpMode(v, rmMode);
            if (ftype == 0u) writeF32(cpu, rd, static_cast<float>(r));
            else writeF64(cpu, rd, r);
            return true;
        }
        handled = false;
        return true;
    }

    // 4. FP Compare: sf=0, S=0, b21=1, bits[13:10]=1000
    if (sf == 0 && S == 0 && b21 == 1 && bits(raw, 13, 10) == 0x8u && (ftype == 0u || ftype == 1u)) {
        const uint32_t opc = bits(raw, 4, 3);
        handled = true;
        if (checkOnly) return true;
        double a = (ftype == 0u) ? static_cast<double>(readF32(cpu, rn)) : readF64(cpu, rn);
        double b = (opc & 1u) ? 0.0 : ((ftype == 0u) ? static_cast<double>(readF32(cpu, rm)) : readF64(cpu, rm));
        cpu.nzcv = fpCompareFlags(a, b);
        return true;
    }

    // 5. FP Conditional Compare: sf=0, S=0, b21=1, bits[11:10]=01
    if (sf == 0 && S == 0 && b21 == 1 && bits(raw, 11, 10) == 0x1u && (ftype == 0u || ftype == 1u)) {
        handled = true;
        if (checkOnly) return true;
        uint32_t cond = bits(raw, 15, 12);
        if (evalArm64Cond(cond, cpu.nzcv)) {
            double a = (ftype == 0u) ? static_cast<double>(readF32(cpu, rn)) : readF64(cpu, rn);
            double b = (ftype == 0u) ? static_cast<double>(readF32(cpu, rm)) : readF64(cpu, rm);
            cpu.nzcv = fpCompareFlags(a, b);
        } else {
            cpu.nzcv = bits(raw, 3, 0) << 28;
        }
        return true;
    }

    // 6. FP Conditional Select: sf=0, S=0, b21=1, bits[11:10]=11
    if (sf == 0 && S == 0 && b21 == 1 && bits(raw, 11, 10) == 0x3u && (ftype == 0u || ftype == 1u)) {
        handled = true;
        if (checkOnly) return true;
        uint32_t cond = bits(raw, 15, 12);
        uint8_t src = evalArm64Cond(cond, cpu.nzcv) ? rn : rm;
        if (ftype == 0u) writeF32(cpu, rd, readF32(cpu, src));
        else writeF64(cpu, rd, readF64(cpu, src));
        return true;
    }

    // 7. FP Immediate: FMOV Sd/Dd, #imm8 (sf=0, S=0, b21=1, bits[12:10]=100)
    if (sf == 0 && S == 0 && b21 == 1 && bits(raw, 12, 10) == 0x4u && bits(raw, 9, 5) == 0u &&
        (ftype == 0u || ftype == 1u)) {
        handled = true;
        if (checkOnly) return true;
        uint32_t imm8 = bits(raw, 20, 13);
        if (ftype == 0u) writeF32(cpu, rd, expandFpImm32(imm8));
        else writeF64(cpu, rd, expandFpImm64(imm8));
        return true;
    }

    // 8. FP Data-Processing (2 source): sf=0, S=0, b21=1, bits[11:10]=10
    if (sf == 0 && S == 0 && b21 == 1 && bits(raw, 11, 10) == 0x2u && (ftype == 0u || ftype == 1u)) {
        const uint32_t opcode = bits(raw, 15, 12);
        if (opcode <= 8u) {
            handled = true;
            if (checkOnly) return true;
            if (ftype == 0u) {
                float a = readF32(cpu, rn), b = readF32(cpu, rm), r = 0.0f;
                switch (opcode) {
                    case 0: r = a * b; break;
                    case 1: r = a / b; break;
                    case 2: r = a + b; break;
                    case 3: r = a - b; break;
                    case 4: r = (std::isnan(a) || std::isnan(b)) ? std::numeric_limits<float>::quiet_NaN() : std::fmax(a, b); break;
                    case 5: r = (std::isnan(a) || std::isnan(b)) ? std::numeric_limits<float>::quiet_NaN() : std::fmin(a, b); break;
                    case 6: r = std::fmax(a, b); break;
                    case 7: r = std::fmin(a, b); break;
                    case 8: r = -(a * b); break;
                }
                writeF32(cpu, rd, r);
            } else {
                double a = readF64(cpu, rn), b = readF64(cpu, rm), r = 0.0;
                switch (opcode) {
                    case 0: r = a * b; break;
                    case 1: r = a / b; break;
                    case 2: r = a + b; break;
                    case 3: r = a - b; break;
                    case 4: r = (std::isnan(a) || std::isnan(b)) ? std::numeric_limits<double>::quiet_NaN() : std::fmax(a, b); break;
                    case 5: r = (std::isnan(a) || std::isnan(b)) ? std::numeric_limits<double>::quiet_NaN() : std::fmin(a, b); break;
                    case 6: r = std::fmax(a, b); break;
                    case 7: r = std::fmin(a, b); break;
                    case 8: r = -(a * b); break;
                }
                writeF64(cpu, rd, r);
            }
            return true;
        }
    }

    (void)ra;
    return true;
}

bool tryExecFp3Src(Arm64CpuState& cpu, uint32_t raw, bool checkOnly, bool& handled) {
    handled = false;
    // FMADD / FMSUB / FNMADD / FNMSUB: bits[31:24] == 0x1F
    if ((raw & 0xFF000000u) != 0x1F000000u) return true;
    const uint32_t ftype = bits(raw, 23, 22);
    if (ftype != 0u && ftype != 1u) return true;
    handled = true;
    if (checkOnly) return true;

    const uint32_t o1 = bits(raw, 21, 21);
    const uint32_t o0 = bits(raw, 15, 15);
    const uint8_t rd = static_cast<uint8_t>(bits(raw, 4, 0));
    const uint8_t rn = static_cast<uint8_t>(bits(raw, 9, 5));
    const uint8_t ra = static_cast<uint8_t>(bits(raw, 14, 10));
    const uint8_t rm = static_cast<uint8_t>(bits(raw, 20, 16));

    if (ftype == 0u) {
        float a = readF32(cpu, ra), n = readF32(cpu, rn), m = readF32(cpu, rm);
        if (o1) a = -a;
        float prod = (o0 ^ o1) ? -(n * m) : (n * m);
        writeF32(cpu, rd, a + prod);
    } else {
        double a = readF64(cpu, ra), n = readF64(cpu, rn), m = readF64(cpu, rm);
        if (o1) a = -a;
        double prod = (o0 ^ o1) ? -(n * m) : (n * m);
        writeF64(cpu, rd, a + prod);
    }
    return true;
}

// =========================================================================
// Advanced SIMD (NEON) Data Processing (op0 = x111)
// =========================================================================
bool tryExecAsimdDp(Arm64CpuState& cpu, uint32_t raw, bool checkOnly, bool& handled) {
    handled = false;
    const uint32_t Q = bits(raw, 30, 30);
    const uint32_t U = bits(raw, 29, 29);
    const uint8_t rd = static_cast<uint8_t>(bits(raw, 4, 0));
    const uint8_t rn = static_cast<uint8_t>(bits(raw, 9, 5));
    const uint8_t rm = static_cast<uint8_t>(bits(raw, 20, 16));
    const int totalBytes = Q ? 16 : 8;

    // ---------------------------------------------------------------------
    // A. ASIMD Modified Immediate: MOVI / MVNI / ORR(imm) / BIC(imm) / FMOV(imm)
    //    bit31=0, bits[28:19] = 0111100000 (0x0F000400 pattern: bits[28:23]=011110, bit10=1)
    // ---------------------------------------------------------------------
    if (bits(raw, 31, 31) == 0u && bits(raw, 28, 23) == 0x1Eu &&
        bits(raw, 22, 19) == 0u && bits(raw, 10, 10) == 1u) {
        const uint32_t op = U;
        const uint32_t cmode = bits(raw, 15, 12);
        const uint32_t abc = bits(raw, 18, 16);
        const uint32_t defgh = bits(raw, 9, 5);
        const uint32_t imm8 = (abc << 5) | defgh;
        handled = true;
        if (checkOnly) return true;

        uint64_t imm64 = 0;
        bool isOrr = false, isBic = false;
        if (op == 0) {
            if ((cmode & 0x9u) == 0x0u) { // MOVI 32-bit shifted
                uint32_t v = imm8 << ((cmode >> 1) * 8);
                imm64 = (static_cast<uint64_t>(v) << 32) | v;
            } else if ((cmode & 0x9u) == 0x1u) { // ORR 32-bit
                uint32_t v = imm8 << ((cmode >> 1) * 8);
                imm64 = (static_cast<uint64_t>(v) << 32) | v;
                isOrr = true;
            } else if ((cmode & 0xDu) == 0x8u) { // MOVI 16-bit
                uint16_t v = static_cast<uint16_t>(imm8 << ((cmode & 2u) ? 8 : 0));
                uint32_t w = (static_cast<uint32_t>(v) << 16) | v;
                imm64 = (static_cast<uint64_t>(w) << 32) | w;
            } else if ((cmode & 0xDu) == 0x9u) { // ORR 16-bit
                uint16_t v = static_cast<uint16_t>(imm8 << ((cmode & 2u) ? 8 : 0));
                uint32_t w = (static_cast<uint32_t>(v) << 16) | v;
                imm64 = (static_cast<uint64_t>(w) << 32) | w;
                isOrr = true;
            } else if ((cmode & 0xEu) == 0xCu) { // MOVI 32-bit shifting ones
                uint32_t sh = (cmode & 1u) ? 16u : 8u;
                uint32_t v = (imm8 << sh) | ((1u << sh) - 1u);
                imm64 = (static_cast<uint64_t>(v) << 32) | v;
            } else if (cmode == 0xEu) { // MOVI 8-bit
                uint64_t b = imm8;
                imm64 = b * 0x0101010101010101ULL;
            } else if (cmode == 0xFu) { // FMOV 32-bit
                float f = expandFpImm32(imm8);
                uint32_t w = 0; std::memcpy(&w, &f, 4);
                imm64 = (static_cast<uint64_t>(w) << 32) | w;
            }
        } else { // op == 1
            if ((cmode & 0x9u) == 0x0u) { // MVNI 32-bit
                uint32_t v = ~(imm8 << ((cmode >> 1) * 8));
                imm64 = (static_cast<uint64_t>(v) << 32) | v;
            } else if ((cmode & 0x9u) == 0x1u) { // BIC 32-bit
                uint32_t v = imm8 << ((cmode >> 1) * 8);
                imm64 = (static_cast<uint64_t>(v) << 32) | v;
                isBic = true;
            } else if ((cmode & 0xDu) == 0x8u) { // MVNI 16-bit
                uint16_t v = static_cast<uint16_t>(~(imm8 << ((cmode & 2u) ? 8 : 0)));
                uint32_t w = (static_cast<uint32_t>(v) << 16) | v;
                imm64 = (static_cast<uint64_t>(w) << 32) | w;
            } else if ((cmode & 0xDu) == 0x9u) { // BIC 16-bit
                uint16_t v = static_cast<uint16_t>(imm8 << ((cmode & 2u) ? 8 : 0));
                uint32_t w = (static_cast<uint32_t>(v) << 16) | v;
                imm64 = (static_cast<uint64_t>(w) << 32) | w;
                isBic = true;
            } else if ((cmode & 0xEu) == 0xCu) { // MVNI 32-bit shifting ones
                uint32_t sh = (cmode & 1u) ? 16u : 8u;
                uint32_t v = ~((imm8 << sh) | ((1u << sh) - 1u));
                imm64 = (static_cast<uint64_t>(v) << 32) | v;
            } else if (cmode == 0xEu) { // MOVI 64-bit (each bit of imm8 -> 0xFF or 0x00 byte)
                uint64_t v = 0;
                for (int b = 0; b < 8; ++b) {
                    if (imm8 & (1u << b)) v |= (0xFFULL << (b * 8));
                }
                imm64 = v;
            } else if (cmode == 0xFu) { // FMOV 64-bit
                double d = expandFpImm64(imm8);
                std::memcpy(&imm64, &d, 8);
            }
        }

        uint64_t lo = 0, hi = 0;
        std::memcpy(&lo, cpu.v[rd], 8);
        std::memcpy(&hi, cpu.v[rd] + 8, 8);
        if (isOrr) {
            lo |= imm64;
            hi = Q ? (hi | imm64) : 0;
        } else if (isBic) {
            lo &= ~imm64;
            hi = Q ? (hi & ~imm64) : 0;
        } else {
            lo = imm64;
            hi = Q ? imm64 : 0;
        }
        std::memcpy(cpu.v[rd], &lo, 8);
        std::memcpy(cpu.v[rd] + 8, &hi, 8);
        return true;
    }

    // ---------------------------------------------------------------------
    // B. ASIMD Copy (DUP elem/gen, INS elem/gen, UMOV, SMOV)
    //    bits[31]=0, [28:21]=01110000, [10]=1 (0x0E000400)
    //    Scalar DUP: bits[31:21]=01011110000 (0x5E000400)
    // ---------------------------------------------------------------------
    if (((raw & 0x9F200400u) == 0x0E000400u) || ((raw & 0xFFE0FC00u) == 0x5E000400u)) {
        const uint32_t imm5 = bits(raw, 20, 16);
        const uint32_t imm4 = bits(raw, 14, 11);
        const uint32_t op = bits(raw, 29, 29);
        const bool isScalarDup = ((raw & 0xFFE0FC00u) == 0x5E000400u);
        if (imm5 == 0) return true;
        int elemSize = 1, idx = 0;
        if (imm5 & 1u) { elemSize = 1; idx = static_cast<int>(imm5 >> 1); }
        else if (imm5 & 2u) { elemSize = 2; idx = static_cast<int>(imm5 >> 2); }
        else if (imm5 & 4u) { elemSize = 4; idx = static_cast<int>(imm5 >> 3); }
        else if (imm5 & 8u) { elemSize = 8; idx = static_cast<int>(imm5 >> 4); }
        else return true;

        if (isScalarDup) {
            handled = true;
            if (checkOnly) return true;
            uint64_t v = readU64Elem(cpu.v[rn], elemSize, idx);
            std::memset(cpu.v[rd], 0, 16);
            writeElem(cpu.v[rd], elemSize, 0, v);
            return true;
        }
        if (op == 0 && bits(raw, 15, 11) == 0u) { // DUP (element)
            handled = true;
            if (checkOnly) return true;
            uint64_t v = readU64Elem(cpu.v[rn], elemSize, idx);
            uint8_t out[16] = {};
            for (int off = 0; off < totalBytes; off += elemSize) {
                std::memcpy(out + off, &v, static_cast<size_t>(elemSize));
            }
            std::memcpy(cpu.v[rd], out, 16);
            return true;
        }
        if (op == 0 && bits(raw, 15, 11) == 1u) { // DUP (general)
            handled = true;
            if (checkOnly) return true;
            uint64_t v = readX(cpu, rn, true);
            uint8_t out[16] = {};
            for (int off = 0; off < totalBytes; off += elemSize) {
                std::memcpy(out + off, &v, static_cast<size_t>(elemSize));
            }
            std::memcpy(cpu.v[rd], out, 16);
            return true;
        }
        if (op == 0 && bits(raw, 15, 11) == 3u) { // INS (general)
            handled = true;
            if (checkOnly) return true;
            uint64_t v = readX(cpu, rn, true);
            writeElem(cpu.v[rd], elemSize, idx, v);
            return true;
        }
        if (op == 0 && (bits(raw, 15, 11) == 5u || bits(raw, 15, 11) == 7u)) { // SMOV (5) / UMOV (7)
            handled = true;
            if (checkOnly) return true;
            bool isSigned = (bits(raw, 15, 11) == 5u);
            uint64_t v = isSigned ? static_cast<uint64_t>(readS64Elem(cpu.v[rn], elemSize, idx))
                                  : readU64Elem(cpu.v[rn], elemSize, idx);
            writeX(cpu, rd, v, Q != 0);
            return true;
        }
        if (op == 1 && bits(raw, 15, 15) == 0u) { // INS (element)
            handled = true;
            if (checkOnly) return true;
            int srcIdx = 0;
            if (elemSize == 1) srcIdx = static_cast<int>(imm4 & 15u);
            else if (elemSize == 2) srcIdx = static_cast<int>((imm4 >> 1) & 7u);
            else if (elemSize == 4) srcIdx = static_cast<int>((imm4 >> 2) & 3u);
            else srcIdx = static_cast<int>((imm4 >> 3) & 1u);
            uint64_t v = readU64Elem(cpu.v[rn], elemSize, srcIdx);
            writeElem(cpu.v[rd], elemSize, idx, v);
            return true;
        }
    }

    // ---------------------------------------------------------------------
    // C. ASIMD Across Lanes (UADDLV, SADDLV, ADDV, UMINV, UMAXV, SMINV, SMAXV)
    //    bits[31]=0, [28:24]=01110, [21:17]=11000, [11:10]=10
    // ---------------------------------------------------------------------
    // ---------------------------------------------------------------------
    // C0. ASIMD Scalar Pairwise (ADDP, FADDP, FMAXP, FMINP, FMAXNMP, FMINNMP)
    //     bits[31:30]=01, U=[29], [28:24]=11110, size=[23:22], [21:17]=11000, [11:10]=10
    // ---------------------------------------------------------------------
    if ((raw & 0xDF3E0C00u) == 0x5E300800u) {
        const uint32_t size = bits(raw, 23, 22);
        const uint32_t opcode = bits(raw, 16, 12);
        if (U == 0 && size == 3u && opcode == 0x1Bu) { // ADDP Dd, Vn.2D
            handled = true;
            if (checkOnly) return true;
            uint64_t a = readU64Elem(cpu.v[rn], 8, 0);
            uint64_t b = readU64Elem(cpu.v[rn], 8, 1);
            std::memset(cpu.v[rd], 0, 16);
            writeElem(cpu.v[rd], 8, 0, a + b);
            return true;
        }
        if (U == 1 && (opcode == 0x0Cu || opcode == 0x0Du || opcode == 0x0Fu)) {
            const bool isMin = (size & 2u) != 0;
            const bool isD = (size & 1u) != 0;
            if (!(isMin && opcode == 0x0Du)) {
                handled = true;
                if (checkOnly) return true;
                if (isD) {
                    double a = 0.0, b = 0.0;
                    std::memcpy(&a, cpu.v[rn] + 0, 8);
                    std::memcpy(&b, cpu.v[rn] + 8, 8);
                    double r = 0.0;
                    if (opcode == 0x0Du) r = a + b;
                    else if (opcode == 0x0Cu) {
                        if (std::isnan(a)) r = b;
                        else if (std::isnan(b)) r = a;
                        else r = isMin ? std::fmin(a, b) : std::fmax(a, b);
                    } else {
                        r = (std::isnan(a) || std::isnan(b)) ? (a + b) : (isMin ? std::fmin(a, b) : std::fmax(a, b));
                    }
                    writeF64(cpu, rd, r);
                } else {
                    float a = 0.0f, b = 0.0f;
                    std::memcpy(&a, cpu.v[rn] + 0, 4);
                    std::memcpy(&b, cpu.v[rn] + 4, 4);
                    float r = 0.0f;
                    if (opcode == 0x0Du) r = a + b;
                    else if (opcode == 0x0Cu) {
                        if (std::isnan(a)) r = b;
                        else if (std::isnan(b)) r = a;
                        else r = isMin ? std::fmin(a, b) : std::fmax(a, b);
                    } else {
                        r = (std::isnan(a) || std::isnan(b)) ? (a + b) : (isMin ? std::fmin(a, b) : std::fmax(a, b));
                    }
                    writeF32(cpu, rd, r);
                }
                return true;
            }
        }
    }

    // ---------------------------------------------------------------------
    // C. ASIMD Across-Lanes (SADDLV/UADDLV/ADDV/SMAXV/UMAXV/SMINV/UMINV/FMAXV/FMINV)
    // ---------------------------------------------------------------------
    if ((raw & 0x9F3E0C00u) == 0x0E300800u) {
        const uint32_t size = bits(raw, 23, 22);
        const uint32_t opcode = bits(raw, 16, 12);
        if (opcode == 0x0Cu || opcode == 0x0Fu) {
            // FMAXNMV(U=0,sz=0,op=C) / FMAXV(U=0,sz=0,op=F) / FMINNMV(U=0,sz=2,op=C) / FMINV(U=0,sz=2,op=F)
            if (U == 0 && (size == 0u || size == 2u)) {
                handled = true;
                if (checkOnly) return true;
                bool isMin = (size == 2u);
                int nLanes = totalBytes / 4;
                float r = 0.0f;
                std::memcpy(&r, cpu.v[rn], 4);
                for (int i = 1; i < nLanes; ++i) {
                    float x = 0.0f;
                    std::memcpy(&x, cpu.v[rn] + i * 4, 4);
                    if (opcode == 0x0Cu) {
                        if (std::isnan(r)) r = x;
                        else if (!std::isnan(x)) r = isMin ? std::fmin(r, x) : std::fmax(r, x);
                    } else {
                        r = (std::isnan(r) || std::isnan(x)) ? (r + x) : (isMin ? std::fmin(r, x) : std::fmax(r, x));
                    }
                }
                writeF32(cpu, rd, r);
                return true;
            }
        }
        if (size > 2u) return true;
        int elemSize = 1 << size;
        int lanes = totalBytes / elemSize;
        if (opcode == 0x03u || opcode == 0x0Au || opcode == 0x1Au || opcode == 0x1Bu) {
            // 0x03: SADDLV(U=0) / UADDLV(U=1)
            // 0x0A: SMAXV(U=0)  / UMAXV(U=1)
            // 0x1A: SMINV(U=0)  / UMINV(U=1)
            // 0x1B: ADDV(U=0)
            handled = true;
            if (checkOnly) return true;
            uint64_t res = 0;
            int resSize = elemSize;
            if (opcode == 0x03u) {
                resSize = elemSize * 2;
                if (U) {
                    uint64_t sum = 0;
                    for (int i = 0; i < lanes; ++i) sum += readU64Elem(cpu.v[rn], elemSize, i);
                    res = sum;
                } else {
                    int64_t sum = 0;
                    for (int i = 0; i < lanes; ++i) sum += readS64Elem(cpu.v[rn], elemSize, i);
                    res = static_cast<uint64_t>(sum);
                }
            } else if (opcode == 0x1Bu) {
                uint64_t sum = 0;
                for (int i = 0; i < lanes; ++i) sum += readU64Elem(cpu.v[rn], elemSize, i);
                res = sum;
            } else if (opcode == 0x0Au) {
                if (U) {
                    uint64_t m = readU64Elem(cpu.v[rn], elemSize, 0);
                    for (int i = 1; i < lanes; ++i) m = std::max(m, readU64Elem(cpu.v[rn], elemSize, i));
                    res = m;
                } else {
                    int64_t m = readS64Elem(cpu.v[rn], elemSize, 0);
                    for (int i = 1; i < lanes; ++i) m = std::max(m, readS64Elem(cpu.v[rn], elemSize, i));
                    res = static_cast<uint64_t>(m);
                }
            } else if (opcode == 0x1Au) {
                if (U) {
                    uint64_t m = readU64Elem(cpu.v[rn], elemSize, 0);
                    for (int i = 1; i < lanes; ++i) m = std::min(m, readU64Elem(cpu.v[rn], elemSize, i));
                    res = m;
                } else {
                    int64_t m = readS64Elem(cpu.v[rn], elemSize, 0);
                    for (int i = 1; i < lanes; ++i) m = std::min(m, readS64Elem(cpu.v[rn], elemSize, i));
                    res = static_cast<uint64_t>(m);
                }
            }
            std::memset(cpu.v[rd], 0, 16);
            writeElem(cpu.v[rd], resSize, 0, res);
            return true;
        }
    }

    // ---------------------------------------------------------------------
    // D. ASIMD 2-Reg Misc (CNT, NOT, RBIT, CLZ, ABS, NEG, REV*, CM* #0, XTN, SHLL, FCVT/FABS/FNEG)
    //    bits[31]=0, [28:24]=01110, [21:17]=10000, [11:10]=10
    // ---------------------------------------------------------------------
    if ((raw & 0x9F3E0C00u) == 0x0E200800u) {
        const uint32_t size = bits(raw, 23, 22);
        const uint32_t opcode = bits(raw, 16, 12);
        const int elemSize = 1 << size;
        const int lanes = totalBytes / elemSize;
        uint8_t out[16] = {};

        auto finish = [&]() { std::memcpy(cpu.v[rd], out, 16); return true; };

        if (U == 0 && opcode == 0x05u && size == 0u) { // CNT
            handled = true; if (checkOnly) return true;
            for (int i = 0; i < totalBytes; ++i) out[i] = static_cast<uint8_t>(__builtin_popcount(cpu.v[rn][i]));
            return finish();
        }
        if ((opcode == 0x02u || opcode == 0x06u) && size <= 2u) {
            // SADDLP(U=0,op=2) / UADDLP(U=1,op=2) / SADALP(U=0,op=6) / UADALP(U=1,op=6)
            handled = true; if (checkOnly) return true;
            int dstElem = elemSize * 2;
            int outLanes = totalBytes / dstElem;
            for (int i = 0; i < outLanes; ++i) {
                uint64_t sum = 0;
                if (U) {
                    sum = readU64Elem(cpu.v[rn], elemSize, 2 * i) +
                          readU64Elem(cpu.v[rn], elemSize, 2 * i + 1);
                } else {
                    sum = static_cast<uint64_t>(readS64Elem(cpu.v[rn], elemSize, 2 * i) +
                                                readS64Elem(cpu.v[rn], elemSize, 2 * i + 1));
                }
                if (opcode == 0x06u) sum += readU64Elem(cpu.v[rd], dstElem, i);
                writeElem(out, dstElem, i, sum);
            }
            return finish();
        }
        if (U == 1 && opcode == 0x05u && size == 0u) { // NOT / MVN
            handled = true; if (checkOnly) return true;
            for (int i = 0; i < totalBytes; ++i) out[i] = static_cast<uint8_t>(~cpu.v[rn][i]);
            return finish();
        }
        if (U == 1 && opcode == 0x05u && size == 1u) { // RBIT
            handled = true; if (checkOnly) return true;
            for (int i = 0; i < totalBytes; ++i) {
                uint8_t b = cpu.v[rn][i], r = 0;
                for (int k = 0; k < 8; ++k) { r = static_cast<uint8_t>((r << 1) | (b & 1u)); b >>= 1; }
                out[i] = r;
            }
            return finish();
        }
        if (opcode == 0x03u) { // SUQADD (U=0) / USQADD (U=1)
            handled = true; if (checkOnly) return true;
            const int bitsW = elemSize * 8;
            for (int i = 0; i < lanes; ++i) {
                uint64_t res = 0;
                if (U == 0) { // signed(dst) + unsigned(src) -> sat signed
                    __int128 s = static_cast<__int128>(readS64Elem(cpu.v[rd], elemSize, i)) +
                                 static_cast<__int128>(readU64Elem(cpu.v[rn], elemSize, i));
                    __int128 maxS = (bitsW == 64) ? static_cast<__int128>(INT64_MAX) : ((static_cast<__int128>(1) << (bitsW - 1)) - 1);
                    __int128 minS = (bitsW == 64) ? static_cast<__int128>(INT64_MIN) : -(static_cast<__int128>(1) << (bitsW - 1));
                    if (s > maxS) s = maxS;
                    if (s < minS) s = minS;
                    res = static_cast<uint64_t>(static_cast<int64_t>(s));
                } else { // unsigned(dst) + signed(src) -> sat unsigned
                    __int128 s = static_cast<__int128>(readU64Elem(cpu.v[rd], elemSize, i)) +
                                 static_cast<__int128>(readS64Elem(cpu.v[rn], elemSize, i));
                    __int128 maxU = (bitsW == 64) ? static_cast<__int128>(UINT64_MAX) : ((static_cast<__int128>(1) << bitsW) - 1);
                    if (s < 0) s = 0;
                    if (s > maxU) s = maxU;
                    res = static_cast<uint64_t>(s);
                }
                writeElem(out, elemSize, i, res);
            }
            return finish();
        }
        if (opcode == 0x07u) { // SQABS (U=0) / SQNEG (U=1)
            handled = true; if (checkOnly) return true;
            const int bitsW = elemSize * 8;
            const int64_t minS = (bitsW == 64) ? INT64_MIN : -(1LL << (bitsW - 1));
            const int64_t maxS = (bitsW == 64) ? INT64_MAX : ((1LL << (bitsW - 1)) - 1);
            for (int i = 0; i < lanes; ++i) {
                int64_t s = readS64Elem(cpu.v[rn], elemSize, i);
                int64_t r = (s == minS) ? maxS : (U ? -s : (s < 0 ? -s : s));
                writeElem(out, elemSize, i, static_cast<uint64_t>(r));
            }
            return finish();
        }
        if (U == 0 && opcode == 0x04u && size <= 2u) { // CLS
            handled = true; if (checkOnly) return true;
            const int bitsW = elemSize * 8;
            for (int i = 0; i < lanes; ++i) {
                uint64_t v = readU64Elem(cpu.v[rn], elemSize, i);
                uint64_t sign = (v >> (bitsW - 1)) & 1ULL;
                int c = 0;
                for (int b = bitsW - 2; b >= 0; --b) {
                    if (((v >> b) & 1ULL) != sign) break;
                    ++c;
                }
                writeElem(out, elemSize, i, static_cast<uint64_t>(c));
            }
            return finish();
        }
        if (U == 1 && opcode == 0x04u) { // CLZ
            handled = true; if (checkOnly) return true;
            for (int i = 0; i < lanes; ++i) {
                uint64_t v = readU64Elem(cpu.v[rn], elemSize, i);
                int c = 0;
                for (int b = elemSize * 8 - 1; b >= 0; --b) {
                    if (v & (1ULL << b)) break;
                    ++c;
                }
                writeElem(out, elemSize, i, static_cast<uint64_t>(c));
            }
            return finish();
        }
        if ((U == 0 && opcode == 0x00u) || (U == 1 && opcode == 0x00u) || (U == 0 && opcode == 0x01u)) {
            // REV64 (U=0,op=0), REV32 (U=1,op=0), REV16 (U=0,op=1)
            handled = true; if (checkOnly) return true;
            int chunk = (opcode == 1) ? 2 : (U ? 4 : 8);
            for (int base = 0; base < totalBytes; base += chunk) {
                int cnt = chunk / elemSize;
                for (int j = 0; j < cnt; ++j) {
                    std::memcpy(out + base + j * elemSize,
                                cpu.v[rn] + base + (cnt - 1 - j) * elemSize,
                                static_cast<size_t>(elemSize));
                }
            }
            return finish();
        }
        if (opcode == 0x0Bu) { // ABS (U=0) / NEG (U=1)
            handled = true; if (checkOnly) return true;
            for (int i = 0; i < lanes; ++i) {
                int64_t s = readS64Elem(cpu.v[rn], elemSize, i);
                int64_t r = U ? -s : (s < 0 ? -s : s);
                writeElem(out, elemSize, i, static_cast<uint64_t>(r));
            }
            return finish();
        }
        if ((U == 0 && (opcode == 0x08u || opcode == 0x09u || opcode == 0x0Au)) ||
            (U == 1 && (opcode == 0x08u || opcode == 0x09u))) {
            // CMGT #0 (U=0,op=8), CMEQ #0 (U=0,op=9), CMLT #0 (U=0,op=A), CMGE #0 (U=1,op=8), CMLE #0 (U=1,op=9)
            handled = true; if (checkOnly) return true;
            for (int i = 0; i < lanes; ++i) {
                int64_t s = readS64Elem(cpu.v[rn], elemSize, i);
                bool cond = false;
                if (U == 0 && opcode == 0x08u) cond = (s > 0);
                else if (U == 0 && opcode == 0x09u) cond = (s == 0);
                else if (U == 0 && opcode == 0x0Au) cond = (s < 0);
                else if (U == 1 && opcode == 0x08u) cond = (s >= 0);
                else if (U == 1 && opcode == 0x09u) cond = (s <= 0);
                writeElem(out, elemSize, i, cond ? ~0ULL : 0ULL);
            }
            return finish();
        }
        if (U == 0 && opcode == 0x12u && size <= 2u) { // XTN / XTN2
            handled = true; if (checkOnly) return true;
            int dstElem = 1 << size;
            int srcElem = dstElem * 2;
            int n = 8 / dstElem;
            if (Q) std::memcpy(out, cpu.v[rd], 8);
            for (int i = 0; i < n; ++i) {
                uint64_t v = readU64Elem(cpu.v[rn], srcElem, i);
                writeElem(out + (Q ? 8 : 0), dstElem, i, v);
            }
            return finish();
        }
        if (opcode == 0x0Fu && (size == 2u || size == 3u)) { // FABS (U=0) / FNEG (U=1)
            handled = true; if (checkOnly) return true;
            if (size == 2u) {
                int n = totalBytes / 4;
                for (int i = 0; i < n; ++i) {
                    float f = 0; std::memcpy(&f, cpu.v[rn] + i * 4, 4);
                    f = U ? -f : std::fabs(f);
                    std::memcpy(out + i * 4, &f, 4);
                }
            } else {
                for (int i = 0; i < 2; ++i) {
                    double d = 0; std::memcpy(&d, cpu.v[rn] + i * 8, 8);
                    d = U ? -d : std::fabs(d);
                    std::memcpy(out + i * 8, &d, 8);
                }
            }
            return finish();
        }
        if ((opcode == 0x0Cu || opcode == 0x0Du || (U == 0 && opcode == 0x0Eu)) && (size == 2u || size == 3u)) {
            // FCMGT(U=0,0x0C) / FCMGE(U=1,0x0C) / FCMEQ(U=0,0x0D) / FCMLE(U=1,0x0D) / FCMLT(U=0,0x0E) #0.0
            handled = true; if (checkOnly) return true;
            if (size == 2u) {
                int n = totalBytes / 4;
                for (int i = 0; i < n; ++i) {
                    float f = 0.0f; std::memcpy(&f, cpu.v[rn] + i * 4, 4);
                    bool c = false;
                    if (opcode == 0x0Cu) c = U ? (f >= 0.0f) : (f > 0.0f);
                    else if (opcode == 0x0Du) c = U ? (f <= 0.0f) : (f == 0.0f);
                    else c = (f < 0.0f);
                    uint32_t m = c ? 0xFFFFFFFFu : 0u;
                    std::memcpy(out + i * 4, &m, 4);
                }
            } else {
                for (int i = 0; i < 2; ++i) {
                    double d = 0.0; std::memcpy(&d, cpu.v[rn] + i * 8, 8);
                    bool c = false;
                    if (opcode == 0x0Cu) c = U ? (d >= 0.0) : (d > 0.0);
                    else if (opcode == 0x0Du) c = U ? (d <= 0.0) : (d == 0.0);
                    else c = (d < 0.0);
                    uint64_t m = c ? ~0ULL : 0ULL;
                    std::memcpy(out + i * 8, &m, 8);
                }
            }
            return finish();
        }
        if (U == 1 && opcode == 0x1Fu && (size == 2u || size == 3u)) { // FSQRT
            handled = true; if (checkOnly) return true;
            if (size == 2u) {
                int n = totalBytes / 4;
                for (int i = 0; i < n; ++i) {
                    float f = 0; std::memcpy(&f, cpu.v[rn] + i * 4, 4);
                    f = std::sqrt(f);
                    std::memcpy(out + i * 4, &f, 4);
                }
            } else {
                for (int i = 0; i < 2; ++i) {
                    double d = 0; std::memcpy(&d, cpu.v[rn] + i * 8, 8);
                    d = std::sqrt(d);
                    std::memcpy(out + i * 8, &d, 8);
                }
            }
            return finish();
        }
        if (U == 1 && opcode == 0x13u && size <= 2u) { // SHLL / SHLL2 (shift left long by element width)
            handled = true; if (checkOnly) return true;
            int srcElem = 1 << size;
            int dstElem = srcElem * 2;
            int lanes = 8 / srcElem;
            const uint8_t* src = cpu.v[rn] + (Q ? 8 : 0);
            int shiftBits = srcElem * 8;
            for (int i = 0; i < lanes; ++i) {
                uint64_t v = readU64Elem(src, srcElem, i);
                writeElem(out, dstElem, i, v << shiftBits);
            }
            return finish();
        }
        if (((U == 0 && opcode == 0x14u) || (U == 1 && (opcode == 0x12u || opcode == 0x14u))) && size <= 2u) {
            // SQXTN/SQXTN2 (U=0,op=14), SQXTUN/SQXTUN2 (U=1,op=12), UQXTN/UQXTN2 (U=1,op=14)
            handled = true; if (checkOnly) return true;
            int dstElem = 1 << size;
            int srcElem = dstElem * 2;
            int lanes = 8 / dstElem;
            int dstBits = dstElem * 8;
            if (Q) std::memcpy(out, cpu.v[rd], 8);
            for (int i = 0; i < lanes; ++i) {
                uint64_t r = 0;
                if (U == 0) { // SQXTN
                    r = satSigned(readS64Elem(cpu.v[rn], srcElem, i), dstBits);
                } else if (opcode == 0x12u) { // SQXTUN
                    r = satUnsigned(readS64Elem(cpu.v[rn], srcElem, i), dstBits);
                } else { // UQXTN
                    r = satUnsigned(static_cast<__int128>(readU64Elem(cpu.v[rn], srcElem, i)), dstBits);
                }
                writeElem(out + (Q ? 8 : 0), dstElem, i, r);
            }
            return finish();
        }
        if (U == 0 && opcode == 0x17u && (size == 0u || size == 1u)) {
            // FCVTL / FCVTL2 (size=0: fp16->fp32, size=1: fp32->fp64)
            handled = true; if (checkOnly) return true;
            const uint8_t* src = cpu.v[rn] + (Q ? 8 : 0);
            if (size == 0u) {
                for (int i = 0; i < 4; ++i) {
                    uint16_t h = 0; std::memcpy(&h, src + i * 2, 2);
                    float f = fp16ToFp32(h);
                    std::memcpy(out + i * 4, &f, 4);
                }
            } else {
                for (int i = 0; i < 2; ++i) {
                    float f = 0; std::memcpy(&f, src + i * 4, 4);
                    double d = static_cast<double>(f);
                    std::memcpy(out + i * 8, &d, 8);
                }
            }
            return finish();
        }
        if (U == 0 && opcode == 0x16u && (size == 0u || size == 1u)) {
            // FCVTN / FCVTN2 (size=0: fp32->fp16, size=1: fp64->fp32)
            handled = true; if (checkOnly) return true;
            if (Q) std::memcpy(out, cpu.v[rd], 8);
            uint8_t* dst = out + (Q ? 8 : 0);
            if (size == 0u) {
                for (int i = 0; i < 4; ++i) {
                    float f = 0; std::memcpy(&f, cpu.v[rn] + i * 4, 4);
                    uint16_t h = fp32ToFp16(f);
                    std::memcpy(dst + i * 2, &h, 2);
                }
            } else {
                for (int i = 0; i < 2; ++i) {
                    double d = 0; std::memcpy(&d, cpu.v[rn] + i * 8, 8);
                    float f = static_cast<float>(d);
                    std::memcpy(dst + i * 4, &f, 4);
                }
            }
            return finish();
        }
        if ((opcode == 0x18u || opcode == 0x19u) && (size <= 3u)) {
            // Vector FRINTN(U=0,sz<2,18), FRINTM(U=0,sz<2,19), FRINTP(U=0,sz>=2,18),
            //        FRINTZ(U=0,sz>=2,19), FRINTA(U=1,sz<2,18), FRINTX(U=1,sz<2,19), FRINTI(U=1,sz>=2,19)
            if (!(U == 1 && opcode == 0x18u && size >= 2u)) {
                handled = true; if (checkOnly) return true;
                bool is64Lane = (size & 1u) != 0u;
                auto applyRint = [&](double v) -> double {
                    if (U == 0 && size < 2u && opcode == 0x18u) return std::nearbyint(v);
                    if (U == 0 && size < 2u && opcode == 0x19u) return std::floor(v);
                    if (U == 0 && size >= 2u && opcode == 0x18u) return std::ceil(v);
                    if (U == 0 && size >= 2u && opcode == 0x19u) return std::trunc(v);
                    if (U == 1 && size < 2u && opcode == 0x18u) return std::round(v);
                    return std::nearbyint(v);
                };
                if (!is64Lane) {
                    int n = totalBytes / 4;
                    for (int i = 0; i < n; ++i) {
                        float f = 0.0f; std::memcpy(&f, cpu.v[rn] + i * 4, 4);
                        float r = static_cast<float>(applyRint(static_cast<double>(f)));
                        std::memcpy(out + i * 4, &r, 4);
                    }
                } else {
                    for (int i = 0; i < 2; ++i) {
                        double d = 0.0; std::memcpy(&d, cpu.v[rn] + i * 8, 8);
                        double r = applyRint(d);
                        std::memcpy(out + i * 8, &r, 8);
                    }
                }
                return finish();
            }
        }
        if (opcode == 0x1Du && (size == 2u || size == 3u)) {
            // Vector FRECPE (U=0, size=2:S / 3:D) / FRSQRTE (U=1, size=2:S / 3:D)
            if (size == 3u && !Q) {
                // 64-bit 1D form is invalid for vector FRECPE/FRSQRTE
            } else {
                handled = true; if (checkOnly) return true;
                if (size == 2u) {
                    int n = totalBytes / 4;
                    for (int i = 0; i < n; ++i) {
                        float f = 0.0f, r = 0.0f;
                        std::memcpy(&f, cpu.v[rn] + i * 4, 4);
#if defined(__aarch64__)
                        if (U == 0) __asm__("frecpe %s0, %s1" : "=w"(r) : "w"(f));
                        else        __asm__("frsqrte %s0, %s1" : "=w"(r) : "w"(f));
#else
                        r = (U == 0) ? (1.0f / f) : (1.0f / std::sqrt(f));
#endif
                        std::memcpy(out + i * 4, &r, 4);
                    }
                } else {
                    for (int i = 0; i < 2; ++i) {
                        double d = 0.0, r = 0.0;
                        std::memcpy(&d, cpu.v[rn] + i * 8, 8);
#if defined(__aarch64__)
                        if (U == 0) __asm__("frecpe %d0, %d1" : "=w"(r) : "w"(d));
                        else        __asm__("frsqrte %d0, %d1" : "=w"(r) : "w"(d));
#else
                        r = (U == 0) ? (1.0 / d) : (1.0 / std::sqrt(d));
#endif
                        std::memcpy(out + i * 8, &r, 8);
                    }
                }
                return finish();
            }
        }
        if (((opcode == 0x1Du && size <= 1u) || opcode == 0x1Au || opcode == 0x1Bu || (opcode == 0x1Cu && size <= 1u)) && (size <= 3u)) {
            // SCVTF(U=0,1D,sz<=1) / UCVTF(U=1,1D,sz<=1) / FCVTNS/U(1A,0/1) / FCVTPS/U(1A,2/3) /
            // FCVTMS/U(1B,0/1) / FCVTZS/U(1B,2/3) / FCVTAS/U(1C,0/1)
            bool is64Lane = (size & 1u) != 0u;
            uint32_t rmode = 3u;
            if (opcode == 0x1Au) rmode = (size >= 2u) ? 1u : 0u;
            else if (opcode == 0x1Bu) rmode = (size >= 2u) ? 3u : 2u;
            else if (opcode == 0x1Cu) rmode = 4u;
            handled = true; if (checkOnly) return true;
            if (!is64Lane) {
                int n = totalBytes / 4;
                for (int i = 0; i < n; ++i) {
                    if (opcode == 0x1Du) {
                        uint32_t u = 0; std::memcpy(&u, cpu.v[rn] + i * 4, 4);
                        float f = U ? static_cast<float>(u) : static_cast<float>(static_cast<int32_t>(u));
                        std::memcpy(out + i * 4, &f, 4);
                    } else {
                        float f = 0; std::memcpy(&f, cpu.v[rn] + i * 4, 4);
                        uint32_t u = static_cast<uint32_t>(fpToInt(f, U == 0, false, rmode));
                        std::memcpy(out + i * 4, &u, 4);
                    }
                }
            } else {
                for (int i = 0; i < 2; ++i) {
                    if (opcode == 0x1Du) {
                        uint64_t u = 0; std::memcpy(&u, cpu.v[rn] + i * 8, 8);
                        double d = U ? static_cast<double>(u) : static_cast<double>(static_cast<int64_t>(u));
                        std::memcpy(out + i * 8, &d, 8);
                    } else {
                        double d = 0; std::memcpy(&d, cpu.v[rn] + i * 8, 8);
                        uint64_t u = fpToInt(d, U == 0, true, rmode);
                        std::memcpy(out + i * 8, &u, 8);
                    }
                }
            }
            return finish();
        }
    }

    // ---------------------------------------------------------------------
    // E. ASIMD 3-Same (Bitwise, Add/Sub/Mul/Min/Max, Pairwise, Compare, Shift, FP)
    //    bits[31]=0, [28:24]=01110, [21]=1, [10]=1
    // ---------------------------------------------------------------------
    if ((raw & 0x9F200400u) == 0x0E200400u) {
        const uint32_t size = bits(raw, 23, 22);
        const uint32_t opcode = bits(raw, 15, 11);
        const int elemSize = 1 << size;
        const int lanes = totalBytes / elemSize;
        uint8_t out[16] = {};
        auto finish = [&]() { std::memcpy(cpu.v[rd], out, 16); return true; };

        // Bitwise logical (opcode == 0x03)
        if (opcode == 0x03u) {
            handled = true; if (checkOnly) return true;
            for (int i = 0; i < totalBytes; ++i) {
                uint8_t a = cpu.v[rn][i], b = cpu.v[rm][i], d = cpu.v[rd][i];
                if (U == 0) {
                    if (size == 0) out[i] = a & b;        // AND
                    else if (size == 1) out[i] = a & ~b;  // BIC
                    else if (size == 2) out[i] = a | b;   // ORR
                    else out[i] = a | ~b;                 // ORN
                } else {
                    if (size == 0) out[i] = a ^ b;        // EOR
                    else if (size == 1) out[i] = (a & d) | (b & ~d); // BSL
                    else if (size == 2) out[i] = (a & b) | (d & ~b); // BIT
                    else out[i] = (a & ~b) | (d & b);     // BIF
                }
            }
            return finish();
        }

        // Integer 3-same ops
        switch (opcode) {
            case 0x10u: // ADD (U=0) / SUB (U=1)
                handled = true; if (checkOnly) return true;
                for (int i = 0; i < lanes; ++i) {
                    uint64_t a = readU64Elem(cpu.v[rn], elemSize, i);
                    uint64_t b = readU64Elem(cpu.v[rm], elemSize, i);
                    writeElem(out, elemSize, i, U ? (a - b) : (a + b));
                }
                return finish();

            case 0x13u: // MUL (U=0) / PMUL (U=1)
                if (U == 0 && size <= 2u) {
                    handled = true; if (checkOnly) return true;
                    for (int i = 0; i < lanes; ++i) {
                        uint64_t a = readU64Elem(cpu.v[rn], elemSize, i);
                        uint64_t b = readU64Elem(cpu.v[rm], elemSize, i);
                        writeElem(out, elemSize, i, a * b);
                    }
                    return finish();
                }
                break;

            case 0x12u: // MLA (U=0) / MLS (U=1)
                if (size <= 2u) {
                    handled = true; if (checkOnly) return true;
                    for (int i = 0; i < lanes; ++i) {
                        uint64_t acc = readU64Elem(cpu.v[rd], elemSize, i);
                        uint64_t a = readU64Elem(cpu.v[rn], elemSize, i);
                        uint64_t b = readU64Elem(cpu.v[rm], elemSize, i);
                        writeElem(out, elemSize, i, U ? (acc - a * b) : (acc + a * b));
                    }
                    return finish();
                }
                break;

            case 0x0Cu: // SMAX (U=0) / UMAX (U=1)
            case 0x0Du: // SMIN (U=0) / UMIN (U=1)
                if (size <= 2u) {
                    handled = true; if (checkOnly) return true;
                    bool isMin = (opcode == 0x0Du);
                    for (int i = 0; i < lanes; ++i) {
                        if (U) {
                            uint64_t a = readU64Elem(cpu.v[rn], elemSize, i);
                            uint64_t b = readU64Elem(cpu.v[rm], elemSize, i);
                            writeElem(out, elemSize, i, isMin ? std::min(a, b) : std::max(a, b));
                        } else {
                            int64_t a = readS64Elem(cpu.v[rn], elemSize, i);
                            int64_t b = readS64Elem(cpu.v[rm], elemSize, i);
                            writeElem(out, elemSize, i, static_cast<uint64_t>(isMin ? std::min(a, b) : std::max(a, b)));
                        }
                    }
                    return finish();
                }
                break;

            case 0x0Eu: // SABD (U=0) / UABD (U=1)
                if (size <= 2u) {
                    handled = true; if (checkOnly) return true;
                    for (int i = 0; i < lanes; ++i) {
                        if (U) {
                            uint64_t a = readU64Elem(cpu.v[rn], elemSize, i);
                            uint64_t b = readU64Elem(cpu.v[rm], elemSize, i);
                            writeElem(out, elemSize, i, a > b ? (a - b) : (b - a));
                        } else {
                            int64_t a = readS64Elem(cpu.v[rn], elemSize, i);
                            int64_t b = readS64Elem(cpu.v[rm], elemSize, i);
                            int64_t d = a - b;
                            writeElem(out, elemSize, i, static_cast<uint64_t>(d < 0 ? -d : d));
                        }
                    }
                    return finish();
                }
                break;

            case 0x17u: // ADDP (U=0)
                if (U == 0) {
                    handled = true; if (checkOnly) return true;
                    int half = lanes / 2;
                    for (int i = 0; i < half; ++i) {
                        uint64_t a = readU64Elem(cpu.v[rn], elemSize, i * 2);
                        uint64_t b = readU64Elem(cpu.v[rn], elemSize, i * 2 + 1);
                        writeElem(out, elemSize, i, a + b);
                        uint64_t c = readU64Elem(cpu.v[rm], elemSize, i * 2);
                        uint64_t d = readU64Elem(cpu.v[rm], elemSize, i * 2 + 1);
                        writeElem(out, elemSize, half + i, c + d);
                    }
                    return finish();
                }
                break;

            case 0x14u: // SMAXP (U=0) / UMAXP (U=1)
            case 0x15u: // SMINP (U=0) / UMINP (U=1)
                if (size <= 2u) {
                    handled = true; if (checkOnly) return true;
                    bool isMin = (opcode == 0x15u);
                    int half = lanes / 2;
                    auto pick = [&](const uint8_t* reg, int idx) -> uint64_t {
                        if (U) {
                            uint64_t a = readU64Elem(reg, elemSize, idx * 2);
                            uint64_t b = readU64Elem(reg, elemSize, idx * 2 + 1);
                            return isMin ? std::min(a, b) : std::max(a, b);
                        } else {
                            int64_t a = readS64Elem(reg, elemSize, idx * 2);
                            int64_t b = readS64Elem(reg, elemSize, idx * 2 + 1);
                            return static_cast<uint64_t>(isMin ? std::min(a, b) : std::max(a, b));
                        }
                    };
                    for (int i = 0; i < half; ++i) {
                        writeElem(out, elemSize, i, pick(cpu.v[rn], i));
                        writeElem(out, elemSize, half + i, pick(cpu.v[rm], i));
                    }
                    return finish();
                }
                break;

            case 0x00u: // SHADD (U=0) / UHADD (U=1)
            case 0x02u: // SRHADD (U=0) / URHADD (U=1)
            case 0x04u: // SHSUB (U=0) / UHSUB (U=1)
                if (size <= 2u) {
                    handled = true; if (checkOnly) return true;
                    bool isSub = (opcode == 0x04u);
                    bool round = (opcode == 0x02u);
                    for (int i = 0; i < lanes; ++i) {
                        uint64_t res = 0;
                        if (U) {
                            unsigned __int128 a = readU64Elem(cpu.v[rn], elemSize, i);
                            unsigned __int128 b = readU64Elem(cpu.v[rm], elemSize, i);
                            if (isSub) {
                                __int128 d = static_cast<__int128>(a) - static_cast<__int128>(b);
                                res = static_cast<uint64_t>(d >> 1);
                            } else {
                                res = static_cast<uint64_t>((a + b + (round ? 1u : 0u)) >> 1);
                            }
                        } else {
                            __int128 a = readS64Elem(cpu.v[rn], elemSize, i);
                            __int128 b = readS64Elem(cpu.v[rm], elemSize, i);
                            __int128 v = isSub ? (a - b) : (a + b + (round ? 1 : 0));
                            res = static_cast<uint64_t>(v >> 1);
                        }
                        writeElem(out, elemSize, i, res);
                    }
                    return finish();
                }
                break;

            case 0x01u: // SQADD (U=0) / UQADD (U=1)
            case 0x05u: // SQSUB (U=0) / UQSUB (U=1)
                handled = true; if (checkOnly) return true;
                for (int i = 0; i < lanes; ++i) {
                    int bitsW = elemSize * 8;
                    bool isSub = (opcode == 0x05u);
                    uint64_t res = 0;
                    if (U) {
                        __int128 a = static_cast<__int128>(readU64Elem(cpu.v[rn], elemSize, i));
                        __int128 b = static_cast<__int128>(readU64Elem(cpu.v[rm], elemSize, i));
                        res = satUnsigned(isSub ? (a - b) : (a + b), bitsW);
                    } else {
                        __int128 a = static_cast<__int128>(readS64Elem(cpu.v[rn], elemSize, i));
                        __int128 b = static_cast<__int128>(readS64Elem(cpu.v[rm], elemSize, i));
                        res = satSigned(isSub ? (a - b) : (a + b), bitsW);
                    }
                    writeElem(out, elemSize, i, res);
                }
                return finish();

            case 0x16u: // SQDMULH (U=0) / SQRDMULH (U=1)
                if (size == 1u || size == 2u) {
                    handled = true; if (checkOnly) return true;
                    int bitsW = elemSize * 8;
                    for (int i = 0; i < lanes; ++i) {
                        int64_t a = readS64Elem(cpu.v[rn], elemSize, i);
                        int64_t b = readS64Elem(cpu.v[rm], elemSize, i);
                        writeElem(out, elemSize, i, sqdmulhElem(a, b, bitsW, U != 0));
                    }
                    return finish();
                }
                break;

            case 0x11u: // CMTST (U=0) / CMEQ (U=1)
            case 0x06u: // CMGT (U=0)  / CMHI (U=1)
            case 0x07u: // CMGE (U=0)  / CMHS (U=1)
                handled = true; if (checkOnly) return true;
                for (int i = 0; i < lanes; ++i) {
                    bool cond = false;
                    if (opcode == 0x11u) {
                        uint64_t a = readU64Elem(cpu.v[rn], elemSize, i);
                        uint64_t b = readU64Elem(cpu.v[rm], elemSize, i);
                        cond = U ? (a == b) : ((a & b) != 0);
                    } else if (opcode == 0x06u) {
                        cond = U ? (readU64Elem(cpu.v[rn], elemSize, i) > readU64Elem(cpu.v[rm], elemSize, i))
                                 : (readS64Elem(cpu.v[rn], elemSize, i) > readS64Elem(cpu.v[rm], elemSize, i));
                    } else {
                        cond = U ? (readU64Elem(cpu.v[rn], elemSize, i) >= readU64Elem(cpu.v[rm], elemSize, i))
                                 : (readS64Elem(cpu.v[rn], elemSize, i) >= readS64Elem(cpu.v[rm], elemSize, i));
                    }
                    writeElem(out, elemSize, i, cond ? ~0ULL : 0ULL);
                }
                return finish();

            case 0x08u: // SSHL (U=0) / USHL (U=1)
            case 0x09u: // SQSHL (U=0) / UQSHL (U=1)
            case 0x0Au: // SRSHL (U=0) / URSHL (U=1)
            case 0x0Bu: // SQRSHL (U=0) / UQRSHL (U=1)
                handled = true; if (checkOnly) return true;
                {
                    bool isSat = (opcode == 0x09u || opcode == 0x0Bu);
                    bool isRnd = (opcode == 0x0Au || opcode == 0x0Bu);
                    int bitsW = elemSize * 8;
                    for (int i = 0; i < lanes; ++i) {
                        int8_t sh = static_cast<int8_t>(readU64Elem(cpu.v[rm], elemSize, i) & 0xFFu);
                        uint64_t res = 0;
                        if (sh >= 0) {
                            if (isSat) {
                                if (U) {
                                    unsigned __int128 u = readU64Elem(cpu.v[rn], elemSize, i);
                                    if (u == 0) res = 0;
                                    else if (sh >= bitsW) res = (bitsW == 64 ? ~0ULL : ((1ULL << bitsW) - 1ULL));
                                    else res = satUnsigned(static_cast<__int128>(u << sh), bitsW);
                                } else {
                                    __int128 s = readS64Elem(cpu.v[rn], elemSize, i);
                                    if (s == 0) res = 0;
                                    else if (sh >= bitsW) res = satSigned(s > 0 ? (static_cast<__int128>(1) << 120) : -(static_cast<__int128>(1) << 120), bitsW);
                                    else res = satSigned(s << sh, bitsW);
                                }
                            } else {
                                res = (sh >= bitsW) ? 0ULL : (readU64Elem(cpu.v[rn], elemSize, i) << sh);
                            }
                        } else {
                            int rsh = -sh;
                            if (U) {
                                unsigned __int128 u = readU64Elem(cpu.v[rn], elemSize, i);
                                if (rsh > bitsW) {
                                    res = 0ULL;
                                } else if (rsh == bitsW) {
                                    res = (isRnd && (u & (static_cast<unsigned __int128>(1) << (bitsW - 1)))) ? 1ULL : 0ULL;
                                } else {
                                    if (isRnd) u += (static_cast<unsigned __int128>(1) << (rsh - 1));
                                    u >>= rsh;
                                    res = isSat ? satUnsigned(static_cast<__int128>(u), bitsW) : static_cast<uint64_t>(u);
                                }
                            } else {
                                __int128 s = readS64Elem(cpu.v[rn], elemSize, i);
                                if (rsh >= bitsW) {
                                    res = isRnd ? 0ULL : static_cast<uint64_t>(s < 0 ? -1LL : 0LL);
                                } else {
                                    if (isRnd) s += (static_cast<__int128>(1) << (rsh - 1));
                                    s >>= rsh;
                                    res = isSat ? satSigned(s, bitsW) : static_cast<uint64_t>(s);
                                }
                            }
                        }
                        writeElem(out, elemSize, i, res);
                    }
                }
                return finish();

            // Vector FP 3-same:
            //   0x18: FMAXNM(U=0,sz<2), FMINNM(U=0,sz>=2), FMAXNMP(U=1,sz<2), FMINNMP(U=1,sz>=2)
            //   0x19: FMLA(U=0,sz<2), FMLS(U=0,sz>=2), FMULX(U=1,sz<2)
            //   0x1A: FADD(U=0,sz<2), FSUB(U=0,sz>=2), FADDP(U=1,sz<2), FABD(U=1,sz>=2)
            //   0x1B: FMUL(U=1,sz<2)
            //   0x1C: FCMEQ(U=0,sz<2), FCMGE(U=1,sz<2), FCMGT(U=1,sz>=2)
            //   0x1D: FACGE(U=1,sz<2), FACGT(U=1,sz>=2)
            //   0x1E: FMAX(U=0,sz<2), FMIN(U=0,sz>=2), FMAXP(U=1,sz<2), FMINP(U=1,sz>=2)
            //   0x1F: FRECPS(U=0,sz<2), FRSQRTS(U=0,sz>=2), FDIV(U=1,sz<2)
            case 0x18u: case 0x19u: case 0x1Au: case 0x1Bu:
            case 0x1Cu: case 0x1Du: case 0x1Eu: case 0x1Fu: {
                bool is64Lane = (size & 1u) != 0u;
                bool szHi = (size & 2u) != 0u;
                if (is64Lane && !Q) break;
                bool isPairwise = (U == 1) && (opcode == 0x18u || (opcode == 0x1Au && !szHi) || opcode == 0x1Eu);
                bool isCmp = (opcode == 0x1Cu || opcode == 0x1Du);
                handled = true; if (checkOnly) return true;
                auto applyFp = [&](double a, double b, double acc, uint64_t& cmpOut) -> double {
                    cmpOut = 0;
                    if (opcode == 0x18u) return szHi ? std::fmin(a, b) : std::fmax(a, b);
                    if (opcode == 0x19u && U == 0) return szHi ? (acc - a * b) : (acc + a * b);
                    if (opcode == 0x19u && U == 1 && !szHi) {
                        if ((a == 0.0 && std::isinf(b)) || (std::isinf(a) && b == 0.0)) {
                            return (std::signbit(a) != std::signbit(b)) ? -2.0 : 2.0;
                        }
                        return a * b;
                    }
                    if (opcode == 0x1Au && U == 0) return szHi ? (a - b) : (a + b);
                    if (opcode == 0x1Au && U == 1) return szHi ? std::fabs(a - b) : (a + b);
                    if (opcode == 0x1Bu && U == 1 && !szHi) return a * b;
                    if (opcode == 0x1Cu) {
                        bool c = (U == 0) ? (a == b) : (szHi ? (a > b) : (a >= b));
                        cmpOut = c ? ~0ULL : 0ULL;
                        return 0.0;
                    }
                    if (opcode == 0x1Du) {
                        bool c = szHi ? (std::fabs(a) > std::fabs(b)) : (std::fabs(a) >= std::fabs(b));
                        cmpOut = c ? ~0ULL : 0ULL;
                        return 0.0;
                    }
                    if (opcode == 0x1Eu) {
                        if (std::isnan(a) || std::isnan(b)) return std::numeric_limits<double>::quiet_NaN();
                        return szHi ? std::fmin(a, b) : std::fmax(a, b);
                    }
                    if (opcode == 0x1Fu && U == 0) {
#if defined(__aarch64__)
                        if (!is64Lane) {
                            float fa = static_cast<float>(a), fb = static_cast<float>(b), fr = 0.0f;
                            if (szHi) __asm__("frsqrts %s0, %s1, %s2" : "=w"(fr) : "w"(fa), "w"(fb));
                            else      __asm__("frecps %s0, %s1, %s2" : "=w"(fr) : "w"(fa), "w"(fb));
                            return static_cast<double>(fr);
                        } else {
                            double dr = 0.0;
                            if (szHi) __asm__("frsqrts %d0, %d1, %d2" : "=w"(dr) : "w"(a), "w"(b));
                            else      __asm__("frecps %d0, %d1, %d2" : "=w"(dr) : "w"(a), "w"(b));
                            return dr;
                        }
#else
                        return szHi ? ((3.0 - a * b) * 0.5) : (2.0 - a * b);
#endif
                    }
                    if (opcode == 0x1Fu && U == 1 && !szHi) return a / b;
                    return a;
                };
                if (!is64Lane) {
                    int n = totalBytes / 4;
                    if (isPairwise) {
                        int half = n / 2;
                        for (int i = 0; i < n; ++i) {
                            const uint8_t* src = (i < half) ? cpu.v[rn] : cpu.v[rm];
                            int j = (i < half) ? (i * 2) : ((i - half) * 2);
                            float a = 0, b = 0;
                            std::memcpy(&a, src + j * 4, 4);
                            std::memcpy(&b, src + (j + 1) * 4, 4);
                            uint64_t cm = 0;
                            float r = static_cast<float>(applyFp(a, b, 0.0, cm));
                            std::memcpy(out + i * 4, &r, 4);
                        }
                    } else {
                        for (int i = 0; i < n; ++i) {
                            float a = 0, b = 0, acc = 0;
                            std::memcpy(&a, cpu.v[rn] + i * 4, 4);
                            std::memcpy(&b, cpu.v[rm] + i * 4, 4);
                            std::memcpy(&acc, cpu.v[rd] + i * 4, 4);
                            uint64_t cm = 0;
                            float r = static_cast<float>(applyFp(a, b, acc, cm));
                            if (isCmp) { uint32_t u = static_cast<uint32_t>(cm); std::memcpy(out + i * 4, &u, 4); }
                            else std::memcpy(out + i * 4, &r, 4);
                        }
                    }
                } else {
                    if (isPairwise) {
                        for (int i = 0; i < 2; ++i) {
                            const uint8_t* src = (i == 0) ? cpu.v[rn] : cpu.v[rm];
                            double a = 0, b = 0;
                            std::memcpy(&a, src, 8);
                            std::memcpy(&b, src + 8, 8);
                            uint64_t cm = 0;
                            double r = applyFp(a, b, 0.0, cm);
                            std::memcpy(out + i * 8, &r, 8);
                        }
                    } else {
                        for (int i = 0; i < 2; ++i) {
                            double a = 0, b = 0, acc = 0;
                            std::memcpy(&a, cpu.v[rn] + i * 8, 8);
                            std::memcpy(&b, cpu.v[rm] + i * 8, 8);
                            std::memcpy(&acc, cpu.v[rd] + i * 8, 8);
                            uint64_t cm = 0;
                            double r = applyFp(a, b, acc, cm);
                            if (isCmp) std::memcpy(out + i * 8, &cm, 8);
                            else std::memcpy(out + i * 8, &r, 8);
                        }
                    }
                }
                return finish();
            }
            default: break;
        }
    }

    // ---------------------------------------------------------------------
    // F. ASIMD Shift by Immediate (SHL, USHR, SSHR, SHRN/SHRN2, USHLL/SSHLL, SLI, SRI, USRA, SSRA)
    //    bits[31]=0, [28:23]=011110, [10]=1, immh != 0 (bits[22:19] != 0)
    //    Scalar shift by immediate: bits[31:29]=010/011, [28:23]=111110, [10]=1, immh != 0
    // ---------------------------------------------------------------------
    if (((raw & 0x9F800400u) == 0x0F000400u || (raw & 0xDF800400u) == 0x5F000400u) &&
        bits(raw, 22, 19) != 0u) {
        const bool isScalar = ((raw & 0xDF800400u) == 0x5F000400u);
        const uint32_t immh = bits(raw, 22, 19);
        const uint32_t immb = bits(raw, 18, 16);
        const uint32_t opcode = bits(raw, 15, 11);

        int esizeBits = 8;
        if (immh & 8u) esizeBits = 64;
        else if (immh & 4u) esizeBits = 32;
        else if (immh & 2u) esizeBits = 16;
        else esizeBits = 8;

        const int elemSize = esizeBits / 8;
        const uint32_t immhb = (immh << 3) | immb;
        const int rshift = (esizeBits * 2) - static_cast<int>(immhb);
        const int lshift = static_cast<int>(immhb) - esizeBits;

        uint8_t out[16] = {};
        auto finish = [&]() { std::memcpy(cpu.v[rd], out, 16); return true; };

        auto rshiftRound = [&](uint64_t uval, int64_t sval, bool isUnsigned, bool round, int sh) -> uint64_t {
            if (sh <= 0) return isUnsigned ? uval : static_cast<uint64_t>(sval);
            if (isUnsigned) {
                unsigned __int128 x = static_cast<unsigned __int128>(uval);
                if (round) x += (static_cast<unsigned __int128>(1) << (sh - 1));
                return static_cast<uint64_t>(x >> sh);
            } else {
                __int128 x = static_cast<__int128>(sval);
                if (round) x += (static_cast<__int128>(1) << (sh - 1));
                return static_cast<uint64_t>(x >> sh);
            }
        };

        if (isScalar && esizeBits == 64) {
            if (opcode == 0x00u || opcode == 0x02u || opcode == 0x04u || opcode == 0x06u || opcode == 0x0Au) {
                handled = true; if (checkOnly) return true;
                uint64_t v = 0; std::memcpy(&v, cpu.v[rn], 8);
                uint64_t r = 0;
                if (opcode == 0x0Au) {
                    r = v << lshift; // SHL
                } else {
                    bool round = (opcode == 0x04u || opcode == 0x06u);
                    bool accum = (opcode == 0x02u || opcode == 0x06u);
                    r = rshiftRound(v, static_cast<int64_t>(v), U != 0, round, rshift);
                    if (accum) {
                        uint64_t acc = 0; std::memcpy(&acc, cpu.v[rd], 8);
                        r += acc;
                    }
                }
                std::memcpy(out, &r, 8);
                return finish();
            }
        }

        if (!isScalar) {
            int lanes = totalBytes / elemSize;
            if (opcode == 0x0Au && U == 0) { // SHL
                handled = true; if (checkOnly) return true;
                for (int i = 0; i < lanes; ++i) {
                    writeElem(out, elemSize, i, readU64Elem(cpu.v[rn], elemSize, i) << lshift);
                }
                return finish();
            }
            if (opcode == 0x00u || opcode == 0x02u || opcode == 0x04u || opcode == 0x06u) {
                // SSHR/USHR (0x00), SSRA/USRA (0x02), SRSHR/URSHR (0x04), SRSRA/URSRA (0x06)
                handled = true; if (checkOnly) return true;
                bool round = (opcode == 0x04u || opcode == 0x06u);
                bool accum = (opcode == 0x02u || opcode == 0x06u);
                for (int i = 0; i < lanes; ++i) {
                    uint64_t s = rshiftRound(readU64Elem(cpu.v[rn], elemSize, i),
                                             readS64Elem(cpu.v[rn], elemSize, i),
                                             U != 0, round, rshift);
                    if (accum) s += readU64Elem(cpu.v[rd], elemSize, i);
                    writeElem(out, elemSize, i, s);
                }
                return finish();
            }
            if (opcode == 0x08u && U == 1) { // SRI
                handled = true; if (checkOnly) return true;
                for (int i = 0; i < lanes; ++i) {
                    uint64_t dst = readU64Elem(cpu.v[rd], elemSize, i);
                    uint64_t src = readU64Elem(cpu.v[rn], elemSize, i);
                    uint64_t mask = (esizeBits == 64 ? ~0ULL : ((1ULL << esizeBits) - 1ULL)) >> rshift;
                    writeElem(out, elemSize, i, (dst & ~mask) | ((src >> rshift) & mask));
                }
                return finish();
            }
            if (opcode == 0x0Au && U == 1) { // SLI
                handled = true; if (checkOnly) return true;
                for (int i = 0; i < lanes; ++i) {
                    uint64_t dst = readU64Elem(cpu.v[rd], elemSize, i);
                    uint64_t src = readU64Elem(cpu.v[rn], elemSize, i);
                    uint64_t mask = ((1ULL << lshift) - 1ULL);
                    writeElem(out, elemSize, i, (dst & mask) | (src << lshift));
                }
                return finish();
            }
            if (opcode == 0x0Cu && U == 1) { // SQSHLU (signed saturating shift left unsigned)
                handled = true; if (checkOnly) return true;
                for (int i = 0; i < lanes; ++i) {
                    __int128 s = static_cast<__int128>(readS64Elem(cpu.v[rn], elemSize, i));
                    uint64_t r = (s <= 0) ? 0ULL : satUnsigned(s << lshift, esizeBits);
                    writeElem(out, elemSize, i, r);
                }
                return finish();
            }
            if (opcode == 0x0Eu) { // SQSHL (U=0) / UQSHL (U=1) immediate
                handled = true; if (checkOnly) return true;
                for (int i = 0; i < lanes; ++i) {
                    uint64_t r = 0;
                    if (U == 0) {
                        __int128 s = static_cast<__int128>(readS64Elem(cpu.v[rn], elemSize, i));
                        r = satSigned(s << lshift, esizeBits);
                    } else {
                        unsigned __int128 u = static_cast<unsigned __int128>(readU64Elem(cpu.v[rn], elemSize, i));
                        unsigned __int128 maxU = (esizeBits == 64) ? ~static_cast<unsigned __int128>(0)
                                                                   : ((static_cast<unsigned __int128>(1) << esizeBits) - 1u);
                        unsigned __int128 shv = u << lshift;
                        r = static_cast<uint64_t>(shv > maxU ? maxU : shv);
                    }
                    writeElem(out, elemSize, i, r);
                }
                return finish();
            }
            if ((opcode == 0x10u || opcode == 0x11u || opcode == 0x12u || opcode == 0x13u) && esizeBits <= 32) {
                // SHRN/RSHRN (U=0,op=10/11), SQSHRUN/SQRSHRUN (U=1,op=10/11),
                // SQSHRN/SQRSHRN (U=0,op=12/13), UQSHRN/UQRSHRN (U=1,op=12/13)
                handled = true; if (checkOnly) return true;
                int dstElem = elemSize;
                int srcElem = elemSize * 2;
                int n = 8 / dstElem;
                int dstBits = dstElem * 8;
                if (Q) std::memcpy(out, cpu.v[rd], 8);
                bool round = (opcode == 0x11u || opcode == 0x13u);
                for (int i = 0; i < n; ++i) {
                    uint64_t r = 0;
                    if (U == 0 && (opcode == 0x10u || opcode == 0x11u)) { // SHRN / RSHRN
                        uint64_t v = readU64Elem(cpu.v[rn], srcElem, i);
                        r = rshiftRound(v, static_cast<int64_t>(v), true, round, rshift);
                    } else if (U == 1 && (opcode == 0x10u || opcode == 0x11u)) { // SQSHRUN / SQRSHRUN
                        __int128 x = static_cast<__int128>(readS64Elem(cpu.v[rn], srcElem, i));
                        if (round && rshift > 0) x += (static_cast<__int128>(1) << (rshift - 1));
                        r = satUnsigned(x >> rshift, dstBits);
                    } else if (U == 0) { // SQSHRN / SQRSHRN
                        __int128 x = static_cast<__int128>(readS64Elem(cpu.v[rn], srcElem, i));
                        if (round && rshift > 0) x += (static_cast<__int128>(1) << (rshift - 1));
                        r = satSigned(x >> rshift, dstBits);
                    } else { // UQSHRN / UQRSHRN
                        unsigned __int128 x = static_cast<unsigned __int128>(readU64Elem(cpu.v[rn], srcElem, i));
                        if (round && rshift > 0) x += (static_cast<unsigned __int128>(1) << (rshift - 1));
                        r = satUnsigned(static_cast<__int128>(x >> rshift), dstBits);
                    }
                    writeElem(out + (Q ? 8 : 0), dstElem, i, r);
                }
                return finish();
            }
            if ((opcode == 0x1Cu || opcode == 0x1Fu) && (esizeBits == 32 || esizeBits == 64)) {
                // Vector fixed-point SCVTF/UCVTF (0x1C) & FCVTZS/FCVTZU (0x1F)
                handled = true; if (checkOnly) return true;
                double scale = std::ldexp(1.0, rshift);
                if (esizeBits == 32) {
                    for (int i = 0; i < lanes; ++i) {
                        if (opcode == 0x1Cu) {
                            double v = U ? static_cast<double>(readU64Elem(cpu.v[rn], 4, i))
                                         : static_cast<double>(readS64Elem(cpu.v[rn], 4, i));
                            float f = static_cast<float>(v / scale);
                            std::memcpy(out + i * 4, &f, 4);
                        } else {
                            float f = 0; std::memcpy(&f, cpu.v[rn] + i * 4, 4);
                            uint32_t u = static_cast<uint32_t>(fpToInt(static_cast<double>(f) * scale, U == 0, false, 3));
                            std::memcpy(out + i * 4, &u, 4);
                        }
                    }
                } else {
                    for (int i = 0; i < lanes; ++i) {
                        if (opcode == 0x1Cu) {
                            double v = U ? static_cast<double>(readU64Elem(cpu.v[rn], 8, i))
                                         : static_cast<double>(readS64Elem(cpu.v[rn], 8, i));
                            double d = v / scale;
                            std::memcpy(out + i * 8, &d, 8);
                        } else {
                            double d = 0; std::memcpy(&d, cpu.v[rn] + i * 8, 8);
                            uint64_t u = fpToInt(d * scale, U == 0, true, 3);
                            std::memcpy(out + i * 8, &u, 8);
                        }
                    }
                }
                return finish();
            }
            if (opcode == 0x14u && esizeBits <= 32) { // SSHLL/SSHLL2 (U=0), USHLL/USHLL2 (U=1)
                handled = true; if (checkOnly) return true;
                int srcElem = elemSize;
                int dstElem = elemSize * 2;
                int n = 8 / srcElem;
                const uint8_t* srcBase = cpu.v[rn] + (Q ? 8 : 0);
                for (int i = 0; i < n; ++i) {
                    uint64_t v = U ? readU64Elem(srcBase, srcElem, i)
                                   : static_cast<uint64_t>(readS64Elem(srcBase, srcElem, i));
                    writeElem(out, dstElem, i, v << lshift);
                }
                return finish();
            }
        }
    }

    // ---------------------------------------------------------------------
    // G. ASIMD Extract: EXT Vd, Vn, Vm, #imm4
    //    bits[31]=0, [29:21]=001110000, [15]=0, [10]=0 (0x2E000000)
    // ---------------------------------------------------------------------
    if ((raw & 0xBFE08400u) == 0x2E000000u) {
        handled = true; if (checkOnly) return true;
        int imm4 = static_cast<int>(bits(raw, 14, 11));
        uint8_t tmp[32];
        std::memcpy(tmp, cpu.v[rn], static_cast<size_t>(totalBytes));
        std::memcpy(tmp + totalBytes, cpu.v[rm], static_cast<size_t>(totalBytes));
        uint8_t out[16] = {};
        std::memcpy(out, tmp + imm4, static_cast<size_t>(totalBytes));
        std::memcpy(cpu.v[rd], out, 16);
        return true;
    }

    // ---------------------------------------------------------------------
    // H. ASIMD Permute: UZP1(1), TRN1(2), ZIP1(3), UZP2(5), TRN2(6), ZIP2(7)
    //    bits[31]=0, [29:24]=001110, [21]=0, [15]=0, [11:10]=10
    // ---------------------------------------------------------------------
    if ((raw & 0xBF208C00u) == 0x0E000800u) {
        const uint32_t size = bits(raw, 23, 22);
        const uint32_t op = bits(raw, 14, 12);
        if (op >= 1u && op <= 7u && op != 4u) {
            handled = true; if (checkOnly) return true;
            int elemSize = 1 << size;
            int lanes = totalBytes / elemSize;
            uint8_t out[16] = {};
            if (op == 1u || op == 5u) { // UZP1 / UZP2
                int part = (op == 5u) ? 1 : 0;
                int half = lanes / 2;
                for (int i = 0; i < half; ++i) {
                    writeElem(out, elemSize, i, readU64Elem(cpu.v[rn], elemSize, 2 * i + part));
                    writeElem(out, elemSize, half + i, readU64Elem(cpu.v[rm], elemSize, 2 * i + part));
                }
            } else if (op == 2u || op == 6u) { // TRN1 / TRN2
                int part = (op == 6u) ? 1 : 0;
                int pairs = lanes / 2;
                for (int i = 0; i < pairs; ++i) {
                    writeElem(out, elemSize, 2 * i, readU64Elem(cpu.v[rn], elemSize, 2 * i + part));
                    writeElem(out, elemSize, 2 * i + 1, readU64Elem(cpu.v[rm], elemSize, 2 * i + part));
                }
            } else { // ZIP1(3) / ZIP2(7)
                int base = (op == 7u) ? (lanes / 2) : 0;
                int pairs = lanes / 2;
                for (int i = 0; i < pairs; ++i) {
                    writeElem(out, elemSize, 2 * i, readU64Elem(cpu.v[rn], elemSize, base + i));
                    writeElem(out, elemSize, 2 * i + 1, readU64Elem(cpu.v[rm], elemSize, base + i));
                }
            }
            std::memcpy(cpu.v[rd], out, 16);
            return true;
        }
    }

    // ---------------------------------------------------------------------
    // I. ASIMD Table Lookup: TBL / TBX
    //    bits[31]=0, [29:21]=001110000, [15]=0, [11:10]=00
    // ---------------------------------------------------------------------
    if ((raw & 0xBFE08C00u) == 0x0E000000u) {
        handled = true; if (checkOnly) return true;
        int len = static_cast<int>(bits(raw, 14, 13)) + 1;
        bool isTbx = (bits(raw, 12, 12) != 0u);
        uint8_t table[64];
        for (int t = 0; t < len; ++t) {
            std::memcpy(table + t * 16, cpu.v[(rn + t) & 31u], 16);
        }
        uint8_t out[16] = {};
        if (isTbx) std::memcpy(out, cpu.v[rd], static_cast<size_t>(totalBytes));
        for (int i = 0; i < totalBytes; ++i) {
            uint8_t idx = cpu.v[rm][i];
            if (idx < len * 16) out[i] = table[idx];
            else if (!isTbx) out[i] = 0;
        }
        std::memcpy(cpu.v[rd], out, 16);
        return true;
    }

    // ---------------------------------------------------------------------
    // J. Scalar Pairwise ADDP Dd, Vn.2D (0x5EF1B800)
    // ---------------------------------------------------------------------
    if ((raw & 0xFFFFFC00u) == 0x5EF1B800u) {
        handled = true; if (checkOnly) return true;
        uint64_t a = 0, b = 0;
        std::memcpy(&a, cpu.v[rn], 8);
        std::memcpy(&b, cpu.v[rn] + 8, 8);
        uint64_t sum = a + b;
        std::memset(cpu.v[rd], 0, 16);
        std::memcpy(cpu.v[rd], &sum, 8);
        return true;
    }

    // ---------------------------------------------------------------------
    // K. ASIMD Three Different (SADDL/UADDL/SADDW/UADDW/SSUBL/USUBL/SSUBW/USUBW/
    //    SMULL/UMULL/SMLAL/UMLAL/SMLSL/UMLSL/SABDL/UABDL/SABAL/UABAL/PMULL/PMULL2)
    //    bits[31]=0, [28:24]=01110, [21]=1, [11:10]=00
    // ---------------------------------------------------------------------
    if ((raw & 0x9F200C00u) == 0x0E200000u) {
        const uint32_t size = bits(raw, 23, 22);
        const uint32_t opcode = bits(raw, 15, 12);
        if (opcode == 0xEu && U == 0 && (size == 0u || size == 3u)) {
            // PMULL / PMULL2 (polynomial multiply long over GF(2))
            handled = true; if (checkOnly) return true;
            uint8_t out[16] = {};
            const uint8_t* srcN = cpu.v[rn] + (Q ? 8 : 0);
            const uint8_t* srcM = cpu.v[rm] + (Q ? 8 : 0);
            if (size == 0u) {
                for (int i = 0; i < 8; ++i) {
                    uint16_t a = srcN[i], b = srcM[i], p = 0;
                    for (int bit = 0; bit < 8; ++bit) {
                        if (b & (1u << bit)) p ^= static_cast<uint16_t>(a << bit);
                    }
                    std::memcpy(out + i * 2, &p, 2);
                }
            } else {
                uint64_t a = 0, b = 0;
                std::memcpy(&a, srcN, 8);
                std::memcpy(&b, srcM, 8);
                unsigned __int128 p = 0, aa = a;
                for (int bit = 0; bit < 64; ++bit) {
                    if (b & (1ULL << bit)) p ^= (aa << bit);
                }
                std::memcpy(out, &p, 16);
            }
            std::memcpy(cpu.v[rd], out, 16);
            return true;
        }
        if (size <= 2u && (opcode == 0x4u || opcode == 0x6u)) {
            // ADDHN/ADDHN2 (U=0,op=4), RADDHN/RADDHN2 (U=1,op=4),
            // SUBHN/SUBHN2 (U=0,op=6), RSUBHN/RSUBHN2 (U=1,op=6)
            handled = true; if (checkOnly) return true;
            const int dstElem = 1 << size;
            const int srcElem = dstElem * 2;
            const int lanes = 8 / dstElem;
            const int shiftBits = dstElem * 8;
            uint8_t out[16] = {};
            if (Q) std::memcpy(out, cpu.v[rd], 8);
            const unsigned __int128 roundConst = U ? (static_cast<unsigned __int128>(1) << (shiftBits - 1)) : 0;
            for (int i = 0; i < lanes; ++i) {
                unsigned __int128 a = readU64Elem(cpu.v[rn], srcElem, i);
                unsigned __int128 b = readU64Elem(cpu.v[rm], srcElem, i);
                unsigned __int128 val = (opcode == 0x4u) ? (a + b) : (a - b);
                val += roundConst;
                uint64_t r = static_cast<uint64_t>(val >> shiftBits);
                writeElem(out + (Q ? 8 : 0), dstElem, i, r);
            }
            std::memcpy(cpu.v[rd], out, 16);
            return true;
        }
        if (size <= 2u && (opcode == 0x0u || opcode == 0x1u || opcode == 0x2u || opcode == 0x3u ||
                           opcode == 0x5u || opcode == 0x7u || opcode == 0x8u || opcode == 0xAu ||
                           opcode == 0xCu)) {
            handled = true; if (checkOnly) return true;
            const int srcElem = 1 << size;
            const int dstElem = srcElem * 2;
            const int lanes = 8 / srcElem;
            const uint8_t* srcN = cpu.v[rn] + (Q ? 8 : 0);
            const uint8_t* srcM = cpu.v[rm] + (Q ? 8 : 0);
            uint8_t out[16] = {};

            for (int i = 0; i < lanes; ++i) {
                uint64_t res = 0;
                if (U) {
                    uint64_t a = (opcode == 1u || opcode == 3u)
                                     ? readU64Elem(cpu.v[rn], dstElem, i)
                                     : readU64Elem(srcN, srcElem, i);
                    uint64_t b = readU64Elem(srcM, srcElem, i);
                    uint64_t acc = readU64Elem(cpu.v[rd], dstElem, i);
                    switch (opcode) {
                        case 0x0u: case 0x1u: res = a + b; break;
                        case 0x2u: case 0x3u: res = a - b; break;
                        case 0x5u: res = acc + (a > b ? (a - b) : (b - a)); break;
                        case 0x7u: res = (a > b ? (a - b) : (b - a)); break;
                        case 0x8u: res = acc + a * b; break;
                        case 0xAu: res = acc - a * b; break;
                        case 0xCu: res = a * b; break;
                    }
                } else {
                    int64_t a = (opcode == 1u || opcode == 3u)
                                    ? readS64Elem(cpu.v[rn], dstElem, i)
                                    : readS64Elem(srcN, srcElem, i);
                    int64_t b = readS64Elem(srcM, srcElem, i);
                    int64_t acc = readS64Elem(cpu.v[rd], dstElem, i);
                    int64_t r = 0;
                    switch (opcode) {
                        case 0x0u: case 0x1u: r = a + b; break;
                        case 0x2u: case 0x3u: r = a - b; break;
                        case 0x5u: r = acc + (a > b ? (a - b) : (b - a)); break;
                        case 0x7u: r = (a > b ? (a - b) : (b - a)); break;
                        case 0x8u: r = acc + a * b; break;
                        case 0xAu: r = acc - a * b; break;
                        case 0xCu: r = a * b; break;
                    }
                    res = static_cast<uint64_t>(r);
                }
                writeElem(out, dstElem, i, res);
            }
            std::memcpy(cpu.v[rd], out, 16);
            return true;
        }
    }

    // ---------------------------------------------------------------------
    // L. ASIMD Vector x Indexed Element (MUL/MLA/MLS/SMULL/UMULL/SMLAL/UMLAL/FMUL/FMLA/FMLS)
    //    bits[31]=0, [28:24]=01111, [10]=0
    // ---------------------------------------------------------------------
    if ((raw & 0x9F000400u) == 0x0F000000u) {
        const uint32_t size = bits(raw, 23, 22);
        const uint32_t L = bits(raw, 21, 21);
        const uint32_t M = bits(raw, 20, 20);
        const uint32_t opcode = bits(raw, 15, 12);
        const uint32_t H = bits(raw, 11, 11);
        const uint8_t rmIdxReg = static_cast<uint8_t>((size == 1u) ? bits(raw, 19, 16)
                                                                   : ((M << 4) | bits(raw, 19, 16)));
        int elemIdx = 0;
        if (size == 1u) elemIdx = static_cast<int>((H << 2) | (L << 1) | M);
        else if (size == 2u) elemIdx = static_cast<int>((H << 1) | L);
        else if (size == 3u) elemIdx = static_cast<int>(H);

        // Integer MUL(8), MLA(0), MLS(4)
        if ((opcode == 0x8u || opcode == 0x0u || opcode == 0x4u) && (size == 1u || size == 2u) &&
            (opcode != 0x8u || U == 0)) {
            handled = true; if (checkOnly) return true;
            int elemSize = 1 << size;
            int lanes = totalBytes / elemSize;
            uint64_t b = readU64Elem(cpu.v[rmIdxReg], elemSize, elemIdx);
            uint8_t out[16] = {};
            for (int i = 0; i < lanes; ++i) {
                uint64_t a = readU64Elem(cpu.v[rn], elemSize, i);
                uint64_t acc = readU64Elem(cpu.v[rd], elemSize, i);
                uint64_t r = (opcode == 0x8u) ? (a * b) : (opcode == 0x0u ? (acc + a * b) : (acc - a * b));
                writeElem(out, elemSize, i, r);
            }
            std::memcpy(cpu.v[rd], out, 16);
            return true;
        }
        // Long SMULL/UMULL(10), SMLAL/UMLAL(2), SMLSL/UMLSL(6)
        if ((opcode == 0xAu || opcode == 0x2u || opcode == 0x6u) && (size == 1u || size == 2u)) {
            handled = true; if (checkOnly) return true;
            int srcElem = 1 << size;
            int dstElem = srcElem * 2;
            int lanes = 8 / srcElem;
            const uint8_t* srcN = cpu.v[rn] + (Q ? 8 : 0);
            uint8_t out[16] = {};
            for (int i = 0; i < lanes; ++i) {
                if (U) {
                    uint64_t a = readU64Elem(srcN, srcElem, i);
                    uint64_t b = readU64Elem(cpu.v[rmIdxReg], srcElem, elemIdx);
                    uint64_t acc = readU64Elem(cpu.v[rd], dstElem, i);
                    uint64_t r = (opcode == 0xAu) ? (a * b) : (opcode == 0x2u ? (acc + a * b) : (acc - a * b));
                    writeElem(out, dstElem, i, r);
                } else {
                    int64_t a = readS64Elem(srcN, srcElem, i);
                    int64_t b = readS64Elem(cpu.v[rmIdxReg], srcElem, elemIdx);
                    int64_t acc = readS64Elem(cpu.v[rd], dstElem, i);
                    int64_t r = (opcode == 0xAu) ? (a * b) : (opcode == 0x2u ? (acc + a * b) : (acc - a * b));
                    writeElem(out, dstElem, i, static_cast<uint64_t>(r));
                }
            }
            std::memcpy(cpu.v[rd], out, 16);
            return true;
        }
        // SQDMULH(0xC) / SQRDMULH(0xD) by element
        if ((opcode == 0xCu || opcode == 0xDu) && (size == 1u || size == 2u) && U == 0) {
            handled = true; if (checkOnly) return true;
            int elemSize = 1 << size;
            int bitsW = elemSize * 8;
            int lanes = totalBytes / elemSize;
            int64_t b = readS64Elem(cpu.v[rmIdxReg], elemSize, elemIdx);
            uint8_t out[16] = {};
            for (int i = 0; i < lanes; ++i) {
                int64_t a = readS64Elem(cpu.v[rn], elemSize, i);
                writeElem(out, elemSize, i, sqdmulhElem(a, b, bitsW, opcode == 0xDu));
            }
            std::memcpy(cpu.v[rd], out, 16);
            return true;
        }
        // FP FMUL(9), FMLA(1), FMLS(5)
        if ((opcode == 0x9u || opcode == 0x1u || opcode == 0x5u) && (size == 2u || size == 3u) && U == 0) {
            handled = true; if (checkOnly) return true;
            uint8_t out[16] = {};
            if (size == 2u) {
                float b = 0; std::memcpy(&b, cpu.v[rmIdxReg] + elemIdx * 4, 4);
                int n = totalBytes / 4;
                for (int i = 0; i < n; ++i) {
                    float a = 0, acc = 0;
                    std::memcpy(&a, cpu.v[rn] + i * 4, 4);
                    std::memcpy(&acc, cpu.v[rd] + i * 4, 4);
                    float r = (opcode == 0x9u) ? (a * b) : (opcode == 0x1u ? (acc + a * b) : (acc - a * b));
                    std::memcpy(out + i * 4, &r, 4);
                }
            } else {
                double b = 0; std::memcpy(&b, cpu.v[rmIdxReg] + elemIdx * 8, 8);
                for (int i = 0; i < 2; ++i) {
                    double a = 0, acc = 0;
                    std::memcpy(&a, cpu.v[rn] + i * 8, 8);
                    std::memcpy(&acc, cpu.v[rd] + i * 8, 8);
                    double r = (opcode == 0x9u) ? (a * b) : (opcode == 0x1u ? (acc + a * b) : (acc - a * b));
                    std::memcpy(out + i * 8, &r, 8);
                }
            }
            std::memcpy(cpu.v[rd], out, 16);
            return true;
        }
    }

    // Advanced SIMD scalar x indexed element (FMUL/FMLA/FMLS/SQDMULH/SQRDMULH)
    // bits[31]=0, [30]=1, [28:24]=11111, [10]=0 -> (raw & 0xDF000400) == 0x5F000000
    if ((raw & 0xDF000400u) == 0x5F000000u) {
        const uint32_t size = bits(raw, 23, 22);
        const uint32_t L = bits(raw, 21, 21);
        const uint32_t M = bits(raw, 20, 20);
        const uint32_t opcode = bits(raw, 15, 12);
        const uint32_t H = bits(raw, 11, 11);
        const uint8_t rmIdxReg = static_cast<uint8_t>((size == 1u) ? bits(raw, 19, 16)
                                                                   : ((M << 4) | bits(raw, 19, 16)));
        int elemIdx = 0;
        if (size == 1u) elemIdx = static_cast<int>((H << 2) | (L << 1) | M);
        else if (size == 2u) elemIdx = static_cast<int>((H << 1) | L);
        else if (size == 3u) elemIdx = static_cast<int>(H);

        if ((opcode == 0x9u || opcode == 0x1u || opcode == 0x5u) && (size == 2u || size == 3u) && U == 0) {
            handled = true; if (checkOnly) return true;
            uint8_t out[16] = {};
            if (size == 2u) {
                float a = 0, b = 0, acc = 0;
                std::memcpy(&a, cpu.v[rn], 4);
                std::memcpy(&b, cpu.v[rmIdxReg] + elemIdx * 4, 4);
                std::memcpy(&acc, cpu.v[rd], 4);
                float r = (opcode == 0x9u) ? (a * b) : (opcode == 0x1u ? (acc + a * b) : (acc - a * b));
                std::memcpy(out, &r, 4);
            } else {
                double a = 0, b = 0, acc = 0;
                std::memcpy(&a, cpu.v[rn], 8);
                std::memcpy(&b, cpu.v[rmIdxReg] + elemIdx * 8, 8);
                std::memcpy(&acc, cpu.v[rd], 8);
                double r = (opcode == 0x9u) ? (a * b) : (opcode == 0x1u ? (acc + a * b) : (acc - a * b));
                std::memcpy(out, &r, 8);
            }
            std::memcpy(cpu.v[rd], out, 16);
            return true;
        }
        if ((opcode == 0xCu || opcode == 0xDu) && (size == 1u || size == 2u) && U == 0) {
            handled = true; if (checkOnly) return true;
            int elemSize = 1 << size;
            int64_t a = readS64Elem(cpu.v[rn], elemSize, 0);
            int64_t b = readS64Elem(cpu.v[rmIdxReg], elemSize, elemIdx);
            uint8_t out[16] = {};
            writeElem(out, elemSize, 0, sqdmulhElem(a, b, elemSize * 8, opcode == 0xDu));
            std::memcpy(cpu.v[rd], out, 16);
            return true;
        }
    }

    // Advanced SIMD scalar three-same (integer & FP)
    if ((raw & 0xDF200400u) == 0x5E200400u) {
        uint32_t U = (raw >> 29) & 1u;
        uint32_t size = (raw >> 22) & 3u;
        uint32_t b23 = (raw >> 23) & 1u;
        uint32_t sz = (raw >> 22) & 1u;
        uint32_t rm = (raw >> 16) & 31u;
        uint32_t opcode = (raw >> 11) & 31u;
        uint32_t rn = (raw >> 5) & 31u;
        uint32_t rd = raw & 31u;

        // Scalar integer three-same: ADD/SUB(0x10), CMGT/HI(0x06), CMGE/HS(0x07),
        // CMEQ/CMTST(0x11), SSHL/USHL(0x08), SQADD/UQADD(0x01), SQSUB/UQSUB(0x05), SQDMULH/SQRDMULH(0x16)
        bool intMatch =
            (size == 3u && (opcode == 0x06u || opcode == 0x07u || opcode == 0x08u ||
                            opcode == 0x10u || opcode == 0x11u)) ||
            (opcode == 0x01u || opcode == 0x05u) ||
            ((size == 1u || size == 2u) && opcode == 0x16u);
        if (intMatch) {
            handled = true;
            if (checkOnly) return true;
            int elemSize = 1 << size;
            int bitsW = elemSize * 8;
            uint8_t out[16] = {};
            uint64_t res = 0;
            if (opcode == 0x10u) {
                uint64_t a = readU64Elem(cpu.v[rn], 8, 0), b = readU64Elem(cpu.v[rm], 8, 0);
                res = U ? (a - b) : (a + b);
            } else if (opcode == 0x06u) {
                bool c = U ? (readU64Elem(cpu.v[rn], 8, 0) > readU64Elem(cpu.v[rm], 8, 0))
                           : (readS64Elem(cpu.v[rn], 8, 0) > readS64Elem(cpu.v[rm], 8, 0));
                res = c ? ~0ULL : 0ULL;
            } else if (opcode == 0x07u) {
                bool c = U ? (readU64Elem(cpu.v[rn], 8, 0) >= readU64Elem(cpu.v[rm], 8, 0))
                           : (readS64Elem(cpu.v[rn], 8, 0) >= readS64Elem(cpu.v[rm], 8, 0));
                res = c ? ~0ULL : 0ULL;
            } else if (opcode == 0x11u) {
                uint64_t a = readU64Elem(cpu.v[rn], 8, 0), b = readU64Elem(cpu.v[rm], 8, 0);
                bool c = U ? (a == b) : ((a & b) != 0);
                res = c ? ~0ULL : 0ULL;
            } else if (opcode == 0x08u) {
                int8_t sh = static_cast<int8_t>(readU64Elem(cpu.v[rm], 8, 0) & 0xFFu);
                if (sh >= 0) res = (sh >= 64) ? 0ULL : (readU64Elem(cpu.v[rn], 8, 0) << sh);
                else {
                    int rsh = -sh;
                    if (U) res = (rsh >= 64) ? 0ULL : (readU64Elem(cpu.v[rn], 8, 0) >> rsh);
                    else { int64_t s = readS64Elem(cpu.v[rn], 8, 0); res = static_cast<uint64_t>(rsh >= 64 ? (s < 0 ? -1LL : 0LL) : (s >> rsh)); }
                }
            } else if (opcode == 0x01u || opcode == 0x05u) {
                bool isSub = (opcode == 0x05u);
                if (U) {
                    __int128 a = static_cast<__int128>(readU64Elem(cpu.v[rn], elemSize, 0));
                    __int128 b = static_cast<__int128>(readU64Elem(cpu.v[rm], elemSize, 0));
                    res = satUnsigned(isSub ? (a - b) : (a + b), bitsW);
                } else {
                    __int128 a = static_cast<__int128>(readS64Elem(cpu.v[rn], elemSize, 0));
                    __int128 b = static_cast<__int128>(readS64Elem(cpu.v[rm], elemSize, 0));
                    res = satSigned(isSub ? (a - b) : (a + b), bitsW);
                }
            } else if (opcode == 0x16u) {
                res = sqdmulhElem(readS64Elem(cpu.v[rn], elemSize, 0),
                                  readS64Elem(cpu.v[rm], elemSize, 0), bitsW, U != 0);
            }
            writeElem(out, elemSize, 0, res);
            std::memcpy(cpu.v[rd], out, 16);
            return true;
        }

        bool match =
            (U == 1 && b23 == 1 && opcode == 0x1Au) || // FABD
            (U == 0 && b23 == 0 && opcode == 0x1Bu) || // FMULX
            (U == 0 && b23 == 0 && opcode == 0x1Cu) || // FCMEQ
            (U == 1 && opcode == 0x1Cu) ||             // FCMGE / FCMGT
            (U == 1 && opcode == 0x1Du) ||             // FACGE / FACGT
            (U == 0 && opcode == 0x1Fu);               // FRECPS / FRSQRTS
        if (match) {
            handled = true;
            if (checkOnly) return true;
            uint8_t out[16] = {};
            if (sz == 0) {
                float a = 0.0f, b = 0.0f;
                std::memcpy(&a, cpu.v[rn], 4);
                std::memcpy(&b, cpu.v[rm], 4);
                if (opcode == 0x1Au) { // FABD
                    float r = std::fabs(a - b);
                    std::memcpy(out, &r, 4);
                } else if (opcode == 0x1Bu) { // FMULX
                    float r = a * b;
                    std::memcpy(out, &r, 4);
                } else if (opcode == 0x1Cu) {
                    bool c = (U == 0) ? (a == b) : (b23 ? (a > b) : (a >= b));
                    uint32_t m = c ? 0xFFFFFFFFu : 0u;
                    std::memcpy(out, &m, 4);
                } else if (opcode == 0x1Du) {
                    bool c = b23 ? (std::fabs(a) > std::fabs(b)) : (std::fabs(a) >= std::fabs(b));
                    uint32_t m = c ? 0xFFFFFFFFu : 0u;
                    std::memcpy(out, &m, 4);
                } else { // FRECPS / FRSQRTS
                    float r = 0.0f;
#if defined(__aarch64__)
                    if (b23) __asm__("frsqrts %s0, %s1, %s2" : "=w"(r) : "w"(a), "w"(b));
                    else     __asm__("frecps %s0, %s1, %s2" : "=w"(r) : "w"(a), "w"(b));
#else
                    r = b23 ? ((3.0f - a * b) * 0.5f) : (2.0f - a * b);
#endif
                    std::memcpy(out, &r, 4);
                }
            } else {
                double a = 0.0, b = 0.0;
                std::memcpy(&a, cpu.v[rn], 8);
                std::memcpy(&b, cpu.v[rm], 8);
                if (opcode == 0x1Au) { // FABD
                    double r = std::fabs(a - b);
                    std::memcpy(out, &r, 8);
                } else if (opcode == 0x1Bu) { // FMULX
                    double r = a * b;
                    std::memcpy(out, &r, 8);
                } else if (opcode == 0x1Cu) {
                    bool c = (U == 0) ? (a == b) : (b23 ? (a > b) : (a >= b));
                    uint64_t m = c ? ~0ULL : 0ULL;
                    std::memcpy(out, &m, 8);
                } else if (opcode == 0x1Du) {
                    bool c = b23 ? (std::fabs(a) > std::fabs(b)) : (std::fabs(a) >= std::fabs(b));
                    uint64_t m = c ? ~0ULL : 0ULL;
                    std::memcpy(out, &m, 8);
                } else {
                    double r = 0.0;
#if defined(__aarch64__)
                    if (b23) __asm__("frsqrts %d0, %d1, %d2" : "=w"(r) : "w"(a), "w"(b));
                    else     __asm__("frecps %d0, %d1, %d2" : "=w"(r) : "w"(a), "w"(b));
#else
                    r = b23 ? ((3.0 - a * b) * 0.5) : (2.0 - a * b);
#endif
                    std::memcpy(out, &r, 8);
                }
            }
            std::memcpy(cpu.v[rd], out, 16);
            return true;
        }
    }

    // Advanced SIMD scalar two-register miscellaneous (SCVTF, UCVTF, FCVT*S/U, FCM* #0.0, ABS, NEG, CM* #0)
    if ((raw & 0xDF3E0C00u) == 0x5E200800u) {
        uint32_t U = (raw >> 29) & 1u;
        uint32_t size = (raw >> 22) & 3u;
        uint32_t opcode = (raw >> 12) & 31u;
        uint32_t rn = (raw >> 5) & 31u;
        uint32_t rd = raw & 31u;
        uint8_t out[16] = {};
        auto finish = [&]() { std::memcpy(cpu.v[rd], out, 16); return true; };

        // SCVTF(U=0) / UCVTF(U=1): opcode=0x1D, size=0(S) or 1(D)
        if (opcode == 0x1Du && (size == 0u || size == 1u)) {
            handled = true; if (checkOnly) return true;
            if (size == 0u) {
                uint32_t u = 0; std::memcpy(&u, cpu.v[rn], 4);
                float f = U ? static_cast<float>(u) : static_cast<float>(static_cast<int32_t>(u));
                std::memcpy(out, &f, 4);
            } else {
                uint64_t u = 0; std::memcpy(&u, cpu.v[rn], 8);
                double d = U ? static_cast<double>(u) : static_cast<double>(static_cast<int64_t>(u));
                std::memcpy(out, &d, 8);
            }
            return finish();
        }
        // Scalar FRECPE(U=0) / FRSQRTE(U=1): opcode=0x1D, size=2(S) or 3(D)
        if (opcode == 0x1Du && (size == 2u || size == 3u)) {
            handled = true; if (checkOnly) return true;
            if (size == 2u) {
                float f = 0.0f, r = 0.0f; std::memcpy(&f, cpu.v[rn], 4);
#if defined(__aarch64__)
                if (U == 0) __asm__("frecpe %s0, %s1" : "=w"(r) : "w"(f));
                else        __asm__("frsqrte %s0, %s1" : "=w"(r) : "w"(f));
#else
                r = (U == 0) ? (1.0f / f) : (1.0f / std::sqrt(f));
#endif
                std::memcpy(out, &r, 4);
            } else {
                double d = 0.0, r = 0.0; std::memcpy(&d, cpu.v[rn], 8);
#if defined(__aarch64__)
                if (U == 0) __asm__("frecpe %d0, %d1" : "=w"(r) : "w"(d));
                else        __asm__("frsqrte %d0, %d1" : "=w"(r) : "w"(d));
#else
                r = (U == 0) ? (1.0 / d) : (1.0 / std::sqrt(d));
#endif
                std::memcpy(out, &r, 8);
            }
            return finish();
        }
        // Scalar FRECPX: U=0, opcode=0x1F, size=2(S) or 3(D)
        if (U == 0 && opcode == 0x1Fu && (size == 2u || size == 3u)) {
            handled = true; if (checkOnly) return true;
            if (size == 2u) {
                float f = 0.0f, r = 0.0f; std::memcpy(&f, cpu.v[rn], 4);
#if defined(__aarch64__)
                __asm__("frecpx %s0, %s1" : "=w"(r) : "w"(f));
#else
                r = f;
#endif
                std::memcpy(out, &r, 4);
            } else {
                double d = 0.0, r = 0.0; std::memcpy(&d, cpu.v[rn], 8);
#if defined(__aarch64__)
                __asm__("frecpx %d0, %d1" : "=w"(r) : "w"(d));
#else
                r = d;
#endif
                std::memcpy(out, &r, 8);
            }
            return finish();
        }
        // FCVTNS/U(0x1A,sz=0/1), FCVTMS/U(0x1B,sz=0/1), FCVTAS/U(0x1C,sz=0/1),
        // FCVTPS/U(0x1A,sz=2/3), FCVTZS/U(0x1B,sz=2/3)
        if ((opcode == 0x1Au || opcode == 0x1Bu || (opcode == 0x1Cu && size <= 1u))) {
            handled = true; if (checkOnly) return true;
            bool is64Lane = (size & 1u) != 0u;
            uint32_t rmode = 0;
            if (opcode == 0x1Au) rmode = (size >= 2u) ? 1u : 0u;      // P : N
            else if (opcode == 0x1Bu) rmode = (size >= 2u) ? 3u : 2u; // Z : M
            else rmode = 4u;                                          // A
            if (!is64Lane) {
                float f = 0.0f; std::memcpy(&f, cpu.v[rn], 4);
                uint32_t u = static_cast<uint32_t>(fpToInt(f, U == 0, false, rmode));
                std::memcpy(out, &u, 4);
            } else {
                double d = 0.0; std::memcpy(&d, cpu.v[rn], 8);
                uint64_t u = fpToInt(d, U == 0, true, rmode);
                std::memcpy(out, &u, 8);
            }
            return finish();
        }
        // Scalar FCMGT/GE/EQ/LE/LT #0.0 (size=2:S, size=3:D)
        if ((opcode == 0x0Cu || opcode == 0x0Du || (U == 0 && opcode == 0x0Eu)) && (size == 2u || size == 3u)) {
            handled = true; if (checkOnly) return true;
            if (size == 2u) {
                float f = 0.0f; std::memcpy(&f, cpu.v[rn], 4);
                bool c = (opcode == 0x0Cu) ? (U ? (f >= 0.0f) : (f > 0.0f))
                       : (opcode == 0x0Du) ? (U ? (f <= 0.0f) : (f == 0.0f))
                                           : (f < 0.0f);
                uint32_t m = c ? 0xFFFFFFFFu : 0u;
                std::memcpy(out, &m, 4);
            } else {
                double d = 0.0; std::memcpy(&d, cpu.v[rn], 8);
                bool c = (opcode == 0x0Cu) ? (U ? (d >= 0.0) : (d > 0.0))
                       : (opcode == 0x0Du) ? (U ? (d <= 0.0) : (d == 0.0))
                                           : (d < 0.0);
                uint64_t m = c ? ~0ULL : 0ULL;
                std::memcpy(out, &m, 8);
            }
            return finish();
        }
        // Scalar SUQADD/USQADD (opcode 0x03) & SQABS/SQNEG (opcode 0x07) — all element sizes 8/16/32/64
        if (opcode == 0x03u || opcode == 0x07u) {
            handled = true; if (checkOnly) return true;
            const int elemSize = 1 << size;
            const int bitsW = elemSize * 8;
            uint64_t res = 0;
            if (opcode == 0x03u) {
                if (U == 0) {
                    __int128 s = static_cast<__int128>(readS64Elem(cpu.v[rd], elemSize, 0)) +
                                 static_cast<__int128>(readU64Elem(cpu.v[rn], elemSize, 0));
                    __int128 maxS = (bitsW == 64) ? static_cast<__int128>(INT64_MAX) : ((static_cast<__int128>(1) << (bitsW - 1)) - 1);
                    __int128 minS = (bitsW == 64) ? static_cast<__int128>(INT64_MIN) : -(static_cast<__int128>(1) << (bitsW - 1));
                    if (s > maxS) s = maxS;
                    if (s < minS) s = minS;
                    res = static_cast<uint64_t>(static_cast<int64_t>(s));
                } else {
                    __int128 s = static_cast<__int128>(readU64Elem(cpu.v[rd], elemSize, 0)) +
                                 static_cast<__int128>(readS64Elem(cpu.v[rn], elemSize, 0));
                    __int128 maxU = (bitsW == 64) ? static_cast<__int128>(UINT64_MAX) : ((static_cast<__int128>(1) << bitsW) - 1);
                    if (s < 0) s = 0;
                    if (s > maxU) s = maxU;
                    res = static_cast<uint64_t>(s);
                }
            } else {
                const int64_t minS = (bitsW == 64) ? INT64_MIN : -(1LL << (bitsW - 1));
                const int64_t maxS = (bitsW == 64) ? INT64_MAX : ((1LL << (bitsW - 1)) - 1);
                int64_t s = readS64Elem(cpu.v[rn], elemSize, 0);
                int64_t r = (s == minS) ? maxS : (U ? -s : (s < 0 ? -s : s));
                res = static_cast<uint64_t>(r);
            }
            writeElem(out, elemSize, 0, res);
            return finish();
        }
        // Scalar 64-bit integer ABS/NEG(0x0B) & CM* #0 (0x08/0x09/0x0A)
        if (size == 3u && (opcode == 0x0Bu || opcode == 0x08u || opcode == 0x09u || (U == 0 && opcode == 0x0Au))) {
            handled = true; if (checkOnly) return true;
            int64_t sv = 0; std::memcpy(&sv, cpu.v[rn], 8);
            uint64_t res = 0;
            if (opcode == 0x0Bu) {
                res = U ? static_cast<uint64_t>(-sv) : static_cast<uint64_t>(sv < 0 ? -sv : sv);
            } else if (opcode == 0x08u) {
                res = (U ? (sv >= 0) : (sv > 0)) ? ~0ULL : 0ULL;
            } else if (opcode == 0x09u) {
                res = (U ? (sv <= 0) : (sv == 0)) ? ~0ULL : 0ULL;
            } else {
                res = (sv < 0) ? ~0ULL : 0ULL;
            }
            std::memcpy(out, &res, 8);
            return finish();
        }
    }

    return true;
}

} // namespace

bool isSupportedFpSimdInsn(uint32_t raw) {
    Arm64CpuState dummy{};
    bool handled = false;
    tryExecAsimdLdSt(dummy, nullptr, 0, raw, true, handled);
    if (handled) return true;
    tryExecScalarFp(dummy, raw, true, handled);
    if (handled) return true;
    tryExecFp3Src(dummy, raw, true, handled);
    if (handled) return true;
    tryExecAsimdDp(dummy, raw, true, handled);
    return handled;
}

bool execArm64FpSimd(Arm64CpuState& cpu, uint8_t* memBase, size_t memLimit,
                     uint32_t raw, uint64_t /*pc*/) {
    bool handled = false;
    if (!tryExecAsimdLdSt(cpu, memBase, memLimit, raw, false, handled)) return false;
    if (handled) return true;
    if (!tryExecScalarFp(cpu, raw, false, handled)) return false;
    if (handled) return true;
    if (!tryExecFp3Src(cpu, raw, false, handled)) return false;
    if (handled) return true;
    if (!tryExecAsimdDp(cpu, raw, false, handled)) return false;
    if (handled) return true;

    cpu.fault_addr = raw;
    cpu.exit_reason = static_cast<uint32_t>(ExitReason::kFaultDecode);
    return false;
}

} // namespace arm64_jit
