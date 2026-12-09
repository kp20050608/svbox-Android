/* SPDX-License-Identifier: MIT */
#pragma once

#include <cstddef>
#include <cstdint>

namespace arm64_jit {

enum class ExitReason : uint32_t {
    kNone = 0,
    kStepLimit = 1,
    kSyscall = 2,
    kExited = 3,
    kFaultInvalidPc = 4,
    kFaultDecode = 5,
    kFaultMemory = 6,
    kCodeCacheInvalidate = 7,
    kBackendError = 8,
};

// Canonical ARM64 guest CPU register file.
// Exact byte offsets are shared directly between the freestanding assembly
// fast core, arm64_fp_simd fallback, and JSVM Wasm MultiMemory (Memory 1).
struct alignas(64) Arm64CpuState {
    uint64_t x[31] = {};      // offset 0..247:   X0..X30 (LR = x[30])
    uint64_t sp = 0;          // offset 248:      SP
    uint64_t pc = 0;          // offset 256:      PC
    uint32_t nzcv = 0;        // offset 264:      bits 31=N, 30=Z, 29=C, 28=V
    uint32_t exit_reason = 0; // offset 268:      ExitReason
    uint64_t tpidr_el0 = 0;   // offset 272:      TLS base (MRS/MSR TPIDR_EL0)
    uint64_t fault_addr = 0;  // offset 280:      Faulting VA or invalidated code VA
    uint32_t svc_imm = 0;     // offset 288:      SVC immediate (normally 0 on Linux)
    int32_t exit_code = 0;    // offset 292:      Process exit code
    uint64_t inst_count = 0;  // offset 296:      Total guest instructions executed
    uint64_t block_count = 0; // offset 304:      Total basic blocks executed
    uint64_t excl_addr = 0;   // offset 312:      LDXR/LDAXR exclusive monitor address
    uint64_t excl_val = 0;    // offset 320:      LDXR/LDAXR exclusive monitor value
    uint32_t excl_valid = 0;  // offset 328:      1 if exclusive monitor armed
    uint32_t fpsr = 0;        // offset 332:      FP status register
    uint32_t fpcr = 0;        // offset 336:      FP control register
    uint32_t _pad0 = 0;       // offset 340
    uint64_t _reserved[2] = {}; // offset 344..359
    alignas(16) uint8_t v[32][16] = {}; // offset 368..879: V0..V31 (128-bit NEON/FP)
};

static_assert(offsetof(Arm64CpuState, x) == 0, "x offset mismatch");
static_assert(offsetof(Arm64CpuState, sp) == 248, "sp offset mismatch");
static_assert(offsetof(Arm64CpuState, pc) == 256, "pc offset mismatch");
static_assert(offsetof(Arm64CpuState, nzcv) == 264, "nzcv offset mismatch");
static_assert(offsetof(Arm64CpuState, exit_reason) == 268, "exit_reason offset mismatch");
static_assert(offsetof(Arm64CpuState, tpidr_el0) == 272, "tpidr_el0 offset mismatch");
static_assert(offsetof(Arm64CpuState, v) == 368, "v offset mismatch");

constexpr uint32_t kFlagN = 1u << 31;
constexpr uint32_t kFlagZ = 1u << 30;
constexpr uint32_t kFlagC = 1u << 29;
constexpr uint32_t kFlagV = 1u << 28;

inline bool evalArm64Cond(uint32_t cond, uint32_t nzcv) {
    const bool N = (nzcv & kFlagN) != 0;
    const bool Z = (nzcv & kFlagZ) != 0;
    const bool C = (nzcv & kFlagC) != 0;
    const bool V = (nzcv & kFlagV) != 0;
    bool res = false;
    switch (cond & 0xEu) {
        case 0x0u: res = Z; break;                  // EQ / NE
        case 0x2u: res = C; break;                  // CS(HS) / CC(LO)
        case 0x4u: res = N; break;                  // MI / PL
        case 0x6u: res = V; break;                  // VS / VC
        case 0x8u: res = C && !Z; break;            // HI / LS
        case 0xAu: res = (N == V); break;           // GE / LT
        case 0xCu: res = !Z && (N == V); break;     // GT / LE
        case 0xEu: return true;                     // AL / NV
    }
    return (cond & 1u) ? !res : res;
}

} // namespace arm64_jit
