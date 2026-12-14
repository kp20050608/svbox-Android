/* SPDX-License-Identifier: MIT */
/* Host-side Hybrid JIT Server (HarmonyOS OH_JSVM FORT Wasm + WasmDiskCache).
 * Serves guest libsvbox_hybrid_bridge.so processes over AF_UNIX + SCM_RIGHTS memfd + futex:
 *   - L2-B: Source-compiled Wasm32 codecs/hashes (crc32, adler32, LZ4, XXH64/32, FNV1a64)
 *   - L3  : Hot ARM64 -> Wasm32 DBT compiled on OH_JSVM FORT + persistent WasmDiskCache
 *   - Telemetry & strict-mode exec_deny.log parser for UI notifications / benchmarks. */
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <thread>
#include <vector>

namespace svbox_hybrid {

struct HybridJitConfig {
    std::string sockPath;           // e.g. <runBase>/ipc/hybrid_jit.sock
    std::string aotCtlSockPath;     // e.g. <runBase>/ipc/aot_ctl.sock (manual/UI background AOT control)
    std::string aotStatusPath;      // e.g. <runBase>/ipc/aot_status.json (live JSON progress)
    std::string wasmLibsDir;        // e.g. <filesDir>/wasm_libs
    std::string wasmCacheDir;       // e.g. <dataBase>/cache/hybrid_wcache
    std::string aotSnapshotDir;     // e.g. <dataBase>/cache/aot_decrypted_snapshots (Timing B)
    std::string androidDataDir;     // e.g. <dataBase>/data (host view of Android /data/app)
    std::string gmsLayerDir;        // e.g. <filesDir>/gms_layer14 or microg_layer14 (GMS/Play AOT)
    std::string signedManifestPath; // e.g. <runBase>/signed_ro_file_map.tsv (skip L1/L2-A libs)
    std::string execDenyLogPath;    // e.g. <logDir>/exec_deny.log
    bool inProcess = false;         // true for standalone unit tests; false = isolated fork() worker
};

struct HybridJitStats {
    bool running = false;
    bool fortAvailable = false;
    bool l2bReady = false;
    bool mem0Shared = false;
    uint32_t workerCount = 0;
    uint64_t sessionsConnected = 0;
    uint64_t l2bCalls = 0;
    uint64_t l2bExecNs = 0;
    uint64_t l3CompiledFuncs = 0;
    uint64_t l3AsyncSubmits = 0;
    uint64_t l3DbtCalls = 0;
    uint64_t l3CacheHits = 0;
    uint64_t l3ExecNs = 0;
    uint64_t l3InterpCalls = 0;
    uint64_t spscCalls = 0;
    uint64_t spscSpinHits = 0;
    // Phase 4/5 PIC Wasm AOT telemetry
    uint64_t aotMountedLibs = 0;
    uint64_t aotCompiledLibs = 0;
    uint64_t aotCompiledChunks = 0;
    uint64_t aotCompiledFuncs = 0;
    uint64_t aotCalls = 0;
    uint64_t aotCacheHits = 0;
    uint64_t aotCrossChunkCalls = 0;
    uint64_t aotExecNs = 0;
    uint64_t aotLoadNs = 0;
    uint64_t aotSnapshotsSaved = 0;
    bool aotPrecompileActive = false;
    uint32_t aotProgressPct = 0;
    uint32_t aotOverallPct = 0;
    uint32_t aotQueuePending = 0;
    uint32_t aotBatchTotal = 0;
    uint32_t aotBatchDone = 0;
    uint32_t aotCurrentChunkDone = 0;
    uint32_t aotCurrentChunkTotal = 0;
    std::string aotCurrentTask;
    uint64_t deniedCount = 0;
    std::string lastDeniedLib;
    std::vector<std::string> deniedLibs;
    std::string detail;
};

struct HybridJitSharedStats {
    std::atomic<uint32_t> ready{0};
    std::atomic<uint32_t> stopFlag{0};
    std::atomic<uint32_t> fortAvailable{0};
    std::atomic<uint32_t> l2bReady{0};
    std::atomic<uint32_t> mem0Shared{0};
    std::atomic<uint32_t> workerCount{0};
    std::atomic<uint64_t> sessionsConnected{0};
    std::atomic<uint64_t> l2bCalls{0};
    std::atomic<uint64_t> l2bExecNs{0};
    std::atomic<uint64_t> l3CompiledFuncs{0};
    std::atomic<uint64_t> l3AsyncSubmits{0};
    std::atomic<uint64_t> l3DbtCalls{0};
    std::atomic<uint64_t> l3CacheHits{0};
    std::atomic<uint64_t> l3ExecNs{0};
    std::atomic<uint64_t> l3InterpCalls{0};
    std::atomic<uint64_t> spscCalls{0};
    std::atomic<uint64_t> spscSpinHits{0};
    // Phase 4/5 PIC Wasm AOT shared atomics
    std::atomic<uint64_t> aotMountedLibs{0};
    std::atomic<uint64_t> aotCompiledLibs{0};
    std::atomic<uint64_t> aotCompiledChunks{0};
    std::atomic<uint64_t> aotCompiledFuncs{0};
    std::atomic<uint64_t> aotCalls{0};
    std::atomic<uint64_t> aotCacheHits{0};
    std::atomic<uint64_t> aotCrossChunkCalls{0};
    std::atomic<uint64_t> aotExecNs{0};
    std::atomic<uint64_t> aotLoadNs{0};
    std::atomic<uint64_t> aotSnapshotsSaved{0};
    std::atomic<uint32_t> aotPrecompileActive{0};
    std::atomic<uint32_t> aotProgressPct{0};
    std::atomic<uint32_t> aotOverallPct{0};
    std::atomic<uint32_t> aotQueuePending{0};
    std::atomic<uint32_t> aotBatchTotal{0};
    std::atomic<uint32_t> aotBatchDone{0};
    std::atomic<uint32_t> aotCurrentChunkDone{0};
    std::atomic<uint32_t> aotCurrentChunkTotal{0};
    std::atomic<uint32_t> aotCancelFlag{0};
    char aotCurrentTask[128]{};
    char detail[256]{};
};

class HybridJitServer {
public:
    HybridJitServer() = default;
    ~HybridJitServer();

    HybridJitServer(const HybridJitServer&) = delete;
    HybridJitServer& operator=(const HybridJitServer&) = delete;

    bool Start(const HybridJitConfig& cfg);
    void Stop();
    bool IsRunning() const;

    HybridJitStats GetStats() const;
    std::string GetStatsJson() const;

    // Phase 4/5: Send a control command to the background AOT precompiler daemon
    // ("compile-pkg <pkg>", "compile-all", "compile-so <path>", "status", "list", "clear").
    std::string SendAotControlCommand(const std::string& cmd) const;

    // Parse exec_deny.log independently (useful in strict / Shield mode even when server is not started).
    static void ParseDenyLog(const std::string& denyLogPath,
                             uint64_t& outCount,
                             std::string& outLastLib,
                             std::vector<std::string>& outLibs);

private:
    void RunServerLoop(int listenFd, HybridJitConfig cfg, HybridJitSharedStats* stats);

    mutable std::mutex mu_;
    HybridJitConfig cfg_;
    HybridJitSharedStats* sharedStats_ = nullptr;
    int listenFd_ = -1;
    pid_t serverPid_ = -1;
    std::thread inProcThread_;
    bool running_ = false;
};

} // namespace svbox_hybrid
