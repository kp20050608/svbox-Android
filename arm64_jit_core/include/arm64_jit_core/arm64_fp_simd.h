/* SPDX-License-Identifier: MIT */
#pragma once

#include "arm64_jit_core/cpu_state.h"
#include <cstddef>
#include <cstdint>

namespace arm64_jit {

// Returns true if `raw` is a supported ARM64 Scalar FP or ASIMD/NEON instruction
// (including ASIMD LD1/ST1/LD1R memory structures).
bool isSupportedFpSimdInsn(uint32_t raw);

// Executes a decoded ARM64 Scalar FP or ASIMD/NEON instruction on `cpu` and guest memory.
// When compiled with SVBOX_HYBRID_BRIDGE_FREESTANDING (or when memBase==nullptr && memLimit==0),
// guest addresses are dereferenced directly in the shared 64-bit address space.
// Returns true on success; on memory fault sets cpu.fault_addr & cpu.exit_reason=kFaultMemory
// and returns false; on decode fault sets cpu.fault_addr=raw & kFaultDecode and returns false.
bool execArm64FpSimd(Arm64CpuState& cpu, uint8_t* memBase, size_t memLimit,
                     uint32_t raw, uint64_t pc);

} // namespace arm64_jit
