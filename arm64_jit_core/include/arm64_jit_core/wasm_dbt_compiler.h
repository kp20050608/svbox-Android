/* SPDX-License-Identifier: MIT */
/* Unified ARM64 -> Wasm32 MultiMemory Basic-Block CFG DBT Compiler.
 *
 * Emits a self-contained Wasm32 module:
 *   import env.mem0 (memory 0: guest shared memfd arena)
 *   import env.mem1 (memory 1: guest CPU register file)
 *   [optional if useSlowMemImports=true]:
 *     import env.slow_load  (i64 addr, i32 size, i32 isSigned) -> i64
 *     import env.slow_store (i64 addr, i64 val, i32 size) -> i32 (0=ok, !=0 fault)
 *   export run(arenaBaseLo: i32, arenaBaseHi: i32, arenaSize: i32) -> i32
 */
#pragma once

#include <cstdint>
#include <vector>

namespace arm64_jit {

struct WasmDbtCompileOptions {
    uint32_t regXOff = 0;           // byte offset of x[0] in mem1
    uint32_t regSpOff = 248;        // byte offset of sp in mem1
    uint32_t regPcOff = 256;        // byte offset of pc in mem1
    uint32_t regNzcvOff = 264;      // byte offset of nzcv in mem1
    uint32_t pauseFlagOff = 0;      // if != 0, byte offset in mem1 of u32 pause_flag checked on backedges
    uint32_t regTpidrOff = 0;       // if != 0, byte offset in mem1 of u64 tpidr_el0 (for MRS TPIDR_EL0)
    uint32_t statusOk = 1;          // return value on normal RET
    uint32_t statusUnsupported = 3; // return value on budget/OOB/unsupported bailout
    uint32_t statusPaused = 4;      // return value when pause_flag != 0 or clean side-exit
    uint32_t maxInsns = 2048;       // max ARM64 instructions per compiled function
    uint32_t stepBudget = 4000000;  // basic-block execution budget before yielding
    bool useSlowMemImports = false; // emit env.slow_load/slow_store fallback for out-of-arena pointers
    bool sharedMem0 = false;        // emit env.mem0 with Wasm shared memory limits (0x03 min max)
    uint32_t mem0Pages = 65536;     // Wasm pages for shared mem0 (65536 = 4 GiB)
};

struct WasmDbtCompileResult {
    bool ok = false;
    uint32_t insnCount = 0;
    uint32_t blockCount = 0;
    bool hasMemOps = false;
    bool hasLoops = false;
    bool hasSideExits = false;
    bool spEscapes = false;
    std::vector<uint8_t> wasmBytes;
};

// Compile an ARM64 function in [funcPc, funcPc + codeLen) into a Wasm32 module.
WasmDbtCompileResult compileArm64FuncToWasm(uint64_t funcPc,
                                            const uint8_t* code,
                                            uint32_t codeLen,
                                            const WasmDbtCompileOptions& opts = {});

} // namespace arm64_jit
