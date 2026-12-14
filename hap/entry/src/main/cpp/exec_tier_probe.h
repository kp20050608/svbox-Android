/* SPDX-License-Identifier: MIT */
/* Two-Mode Hardware Capability & Execution Tier Probe for SVBox Android HAP:
 *   - native     : PC/Tablet WCM 1.0x native, or Phone 0-WCM Signed-HSP 1.0x strict zero-JIT
 *   - hybrid_jit : Phone 0-WCM Signed-HSP 1.0x + Tiered Hybrid Linker + Pre-Signed Superblocks
 *                  + Async FORT OH_JSVM Wasm JIT & WasmCache */
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace svbox_phone {

enum class ExecutionTier : int32_t {
    kTier1Native = 1,    // PC/Tablet with ALLOW_WRITABLE_CODE_MEMORY / PR_HM_JIT
    kTier1SignedHsp = 4, // Phone 0-WCM Signed-HSP Native (strict zero-JIT or hybrid_jit)
};

struct SignedHspPaths {
    bool available = false;
    std::string loaderPath;
    std::string payloadPath;
    std::string hspLibsDir;
    std::string detail;
};

struct TierInfo {
    ExecutionTier tier = ExecutionTier::kTier1Native;
    std::string id;                       // "tier1_native" | "tier1s_signed_hsp" | "hybrid_jit" | "no_accel"
    std::string label;                    // Human-readable badge label
    std::string detail;                   // Probe diagnostic detail
    std::string requestedMode = "native"; // "native" | "hybrid_jit" | "no_accel" | "native_wcm"
    bool wasmCacheEnabled = true;
    bool tier1HwAvailable = false;
    bool wcmAvailable = false;
    bool fortAvailable = false;
    bool hybridJitActive = false;
    bool hybridInterpreterOnly = false;
    bool shieldLocked = false;
    bool phoneTargetBuild = false;
};

std::string NormalizeExecutionMode(const std::string& mode);
void SetExecutionMode(const std::string& mode);
std::string GetExecutionMode();

// Fast (< 5ms cached) hardware capability & active execution tier probe.
TierInfo DetectExecutionTier(bool probeFortIfUnused = false);

bool ShouldUseSignedHspNative();
bool ShouldUseHybridJit();
bool IsFortAvailable(std::string* reasonOut = nullptr);
SignedHspPaths GetSignedHspPaths();

// Inside a fork()'d child process: if argv[0] is svbox-propd / svbox-binderd / svbox-netd,
// directly enters the compiled-in C library main and _exit()s (zero UserspaceExec / zero PROT_EXEC).
bool TryExecBuiltinDaemonInChild(const std::vector<std::string>& argv);

} // namespace svbox_phone
