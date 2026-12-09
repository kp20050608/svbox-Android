/* SPDX-License-Identifier: MIT */
/* Host Native Benchmark + Hardware Feature Matrix + Runtime Environment Probe (phone-probe integrated) */
#pragma once

#include <string>

namespace svbox_bench {

// Runs apples-to-apples Host Native microbenchmarks (64 MiB SHA-256 CPU, 1024 MiB RAM/pipe,
// 64 MiB seq write/read + 100 small-file I/O, and optional EGL/GLES offscreen micro-bench)
// and returns a compact JSON string. Safe to execute on a worker thread (zero UI blocking).
std::string RunHostBenchmarkJson(const std::string& tempDir);

// Runs comprehensive Host CPU/GPU feature detection (ARM64 HWCAP/HWCAP2, core topology,
// EGL/GLES3/Vulkan caps) AND integrated phone-probe runtime environment diagnostics
// (T1 WCM/PR_HM_JIT, T1S Signed-HSP, T2 JSVM Wasm/FORT, T3 Zero-JIT, seccomp/memfd/uffd/IPC).
// Returns a compact JSON string. Safe on PC, Tablet, and 0-ACL Phone (API 23+).
std::string ProbeHostEnvAndFeaturesJson(const std::string& filesDir, const std::string& tempDir);

} // namespace svbox_bench
