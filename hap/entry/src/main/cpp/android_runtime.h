/* SPDX-License-Identifier: MIT */
#pragma once

#include "hybrid_jit_server.h"
#include "ohos_bridge/gpu_bridge.h"
#include "ohos_bridge/sched_qos.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <native_window/external_window.h>
#include <string>
#include <sys/types.h>
#include <thread>
#include <vector>

class AndroidRuntime {
public:
    static AndroidRuntime& Instance();

    std::string Start(const std::string& sandboxTempDir,
                      const std::string& svboxPath,
                      const std::string& androidDir,
                      const std::string& mode,
                      int32_t width,
                      int32_t height);

    std::string Stop();
    void FastKillForExit();
    int32_t ReapOrphans(const std::string& sandboxFilesDir = "");

    void SetResourceConfig(const std::string& profile,
                           const std::string& customCpuset,
                           uint32_t memLimitMb,
                           uint32_t diskLimitGb = 0,
                           uint32_t cpuCores = 0);
    void SetInstanceConfig(const std::string& instanceId,
                           const std::string& dataSubdir,
                           int32_t customDpi,
                           bool enableAudio,
                           bool enableRoot,
                           const std::string& brand,
                           const std::string& model,
                           int32_t adbPort,
                           bool enableGms = false,
                           const std::string& gmsMode = "",
                           const std::string& baseImageId = "",
                           bool useSharedApps = true);
    static std::string ListRunningInstancesJson(const std::string& sandboxTempDir);
    static std::string SendInstanceCtrl(const std::string& sandboxTempDir,
                                        const std::string& instanceId,
                                        const std::string& cmd,
                                        int timeoutMs = 15000);
    bool StopRequestedByCtrl() const { return stopRequestedByCtrl_.load(); }
    int32_t ActiveAdbPort() const { return adbPort_.load(); }
    std::string ActiveInstanceId() const;
    std::string DataSubdir() const;
    std::string ShareHostDir() const;
    void SetSandboxFiles(const std::string& filesDir);
    void SetGpuMode(const std::string& gpuMode);
    std::string GpuMode() const;
    void SetSyscallMode(const std::string& syscallMode);
    std::string SyscallMode() const;
    void SetArm32TranslatorMode(const std::string& mode);
    std::string Arm32TranslatorMode() const;
    std::string ActiveArm32Translator() const;

    struct Arm32TranslatorInfo {
        bool installed = false;
        std::string kind = "qemu";      // "tango" | "exagear" | "qemu"
        std::string name = "qemu-arm";  // "tango_translator" | "ubt_a32a64" | "qemu-arm"
        std::string version;
        std::string license;
        std::string path;
        int64_t sizeBytes = 0;
        std::string sha256Short;
        bool builtinQemuReady = false;
    };
    Arm32TranslatorInfo GetArm32TranslatorInfo(const std::string& filesDir) const;
    std::string InstallArm32TranslatorSync(const std::string& filesDir,
                                           const std::string& srcPath,
                                           const std::string& preferredName = "auto") const;
    std::string RemoveArm32TranslatorSync(const std::string& filesDir) const;
    bool UseGfxstream() const;
    void SetRefreshRate(int32_t hz);
    int32_t RefreshRate() const { return refreshRate_.load(); }
    int32_t DisplayWidth() const { return displayW_.load(); }
    int32_t DisplayHeight() const { return displayH_.load(); }
    int32_t Display0Rotation() const { return display0Rotation_.load(); }
    void OnSurfaceChanged(OHNativeWindow* window, int32_t w, int32_t h);
    void OnSurfaceDestroyed(OHNativeWindow* window = nullptr);
    void OnDisplaySurfaceChanged(int32_t displaySlot, OHNativeWindow* window, int32_t w, int32_t h);
    void OnDisplaySurfaceDestroyed(int32_t displaySlot, OHNativeWindow* window = nullptr);
    void SetDisplayVisible(int32_t displaySlot, bool visible);
    void OnWindowActiveChanged(int32_t displaySlot, bool active);
    void MaybeReassertForegroundAffinityAsync();
    std::string SetPaused(bool paused);
    void SetVisible(bool visible);
    std::string TrimMemory();
    bool RunGuestCmd(const std::string& shCmd, const std::string& outPath);
    std::string InstallApkSync(const std::string& guestApkPath);
    std::string InstallSharedPkgSync(const std::string& hostPkgDir);
    std::string GetGsfAndroidId(const std::string& filesDir, const std::string& dataSubdir) const;
    std::string ResetGmsPlayCacheSync();
    std::string ExportGsfIdentitySync(const std::string& filesDir,
                                      const std::string& dataSubdir,
                                      const std::string& outTarPath) const;
    std::string ImportGsfIdentitySync(const std::string& filesDir,
                                      const std::string& dataSubdir,
                                      const std::string& inTarPath) const;
    std::string AssembleGmsLayerSync(const std::string& stagingDir,
                                     const std::string& outDir) const;
    std::string ExtractZip64Sync(const std::string& zipPath,
                                 const std::string& outDir) const;
    std::string ExtractTarGzSync(const std::string& tarGzPath,
                                 const std::string& outDir) const;
    bool DumpProcs(const std::string& outPath);

    // Multi-window / WM Agent RPC & slot management
    bool IsWmAgentReady() const { return wmAgentReady_.load(); }
    std::string IconsHostDir() const;
    std::string WmRpc(const std::string& cmd, int timeoutMs = 15000);
    int32_t AllocDisplaySlotForPkg(const std::string& pkg);
    int32_t FindDisplaySlotForPkg(const std::string& pkg) const;
    void ReleaseDisplaySlot(int32_t slot);
    std::string PollWmEventsJson();
    SvboxGfxDisplayStats GetDisplayStats(int32_t displaySlot) const;

    struct ImeState {
        uint64_t seq = 0;
        bool active = false;
        int32_t slot = 0;
        int32_t inputType = 0;
        int32_t imeOptions = 0;
        int32_t showView = 0;
        uint64_t cursorSeq = 0;
        int32_t cursorSlot = 0;
        int32_t cursorX = -1;
        int32_t cursorY = -1;
        int32_t cursorH = 24;
        std::string pkg;
    };
    ImeState GetImeState() const;

    bool IsRunning() const { return running_.load(); }
    bool IsPaused() const { return paused_.load(); }
    std::string StatusText() const;
    void SetExecutionMode(const std::string& mode);
    std::string ExecutionMode() const;
    std::string ExecutionTierId() const;
    std::string ExecutionTierLabel() const;
    std::string ExecutionTierDetail() const;
    bool IsFortAvailable() const;
    bool IsShieldLocked() const;
    std::string GetHybridJitStatsJson() const;
    std::string SendAotControlCommand(const std::string& cmd) const;
    std::string Profile() const;
    std::string ActiveCpuset() const;
    uint32_t MemLimitMb() const { return memLimitMb_.load(); }
    uint32_t DiskLimitGb() const { return diskLimitGb_.load(); }
    bool IsGmsEnabled() const { return enableGms_.load(); }
    std::string GmsMode() const;
    bool IsGmsAvailable() const;
    bool IsMicrogAvailable() const;
    SchedQos::Telemetry GetTelemetry(bool allowRefresh = true);

private:
    AndroidRuntime() = default;
    void PulseGuestRefreshRate();
    void FlushGuestStateBeforeStop();
    void ReapBootAnimation();
    void StartOrphanReaper(const std::string& pgidFile);
    void StopOrphanReaper(bool cleanShutdown);
    void RecordSpawnedPgidLocked(pid_t pid);
    void BootWorker(std::string mode, int32_t width, int32_t height);
    void LmkdLoop(std::string sockPath);
    void LogdwLoop(std::string sockPath, std::string outPath);
    void DnsProxyLoop(int listenFd);
    void WmEventLoop(std::string sockPath);
    pid_t SpawnWmAgentProcess(const std::string& logDir);
    bool TryRespawnWmAgentIfDead();
    void StartHostCtrlServer();
    void StopHostCtrlServer();
    void HostCtrlLoop();
    void WriteHostStateSnapshot();
    bool SleepCancelableMs(int totalMs) const;
    bool WaitForConditionMs(int maxMs, const std::function<bool()>& pred) const;
    void SetStatus(const std::string& s);
    pid_t Spawn(const std::vector<std::string>& argv,
                bool nullStdio,
                const std::string& logPath = "",
                const std::vector<int>& keepFds = {});
    std::vector<std::string> BaseSvboxArgs(bool includeStorageSubmounts = true) const;

    mutable std::mutex mu_;
    std::mutex procMu_;
    std::mutex stopMu_;
    std::mutex wmEventThreadMu_;
    std::atomic<bool> running_{false};
    std::atomic<bool> paused_{false};
    std::string status_ = "Idle";
    std::string profile_ = "perf";
    std::string gpuMode_ = "vulkan";
    std::string activeGpuMode_ = "vulkan";
    std::string syscallMode_ = "adaptive";
    std::string activeSyscallMode_ = "adaptive";
    std::string arm32TranslatorMode_ = "auto";
    std::string activeArm32Translator_ = "qemu";
    std::string activeInstanceId_ = "inst_0";
    std::string baseImageId_ = "redroid14";
    std::string dataSubdir_ = "userdata14";
    std::string deviceBrand_;
    std::string deviceModel_;
    std::atomic<int32_t> customDpi_{0};
    std::atomic<bool> enableAudio_{true};
    std::atomic<bool> enableRoot_{true};
    std::atomic<bool> enableGms_{false};
    std::string gmsMode_ = "none";
    std::atomic<int32_t> adbPort_{5555};
    std::string customCpuset_;
    std::string activeCpuset_;
    int32_t activeNice_ = 0x7fffffff;
    std::string activeSched_;
    std::atomic<uint32_t> memLimitMb_{4096};
    std::atomic<uint32_t> targetCpuCores_{0};
    std::atomic<uint32_t> diskLimitGb_{64};
    std::atomic<uint32_t> diskLimitMb_{59100};
    std::atomic<uint32_t> rootDiskMb_{1900};
    std::atomic<uint32_t> diskUsedMb_{0};
    std::atomic<int32_t> refreshRate_{60};
    std::atomic<int32_t> displayW_{720};
    std::atomic<int32_t> displayH_{1280};
    std::atomic<int32_t> display0Rotation_{0};

    OHNativeWindow* surfaceWindow_ = nullptr;
    OHNativeWindow* secondaryWindow_[9] = {};
    int32_t surfaceW_ = 0;
    int32_t surfaceH_ = 0;

    std::vector<pid_t> pids_;
    std::vector<int> ownedFds_;
    std::thread bootThread_;
    std::thread artdThread_;
    std::thread swcodecThread_;
    std::thread hwcodecThread_;
    std::thread lmkdThread_;
    std::thread logdwThread_;
    std::thread dnsThread_;
    std::thread scrollThread_;
    int dnsListenFd_ = -1;

    struct PendingScroll {
        bool pending = false;
        float nx = 0.5f;
        float ny = 0.5f;
        float vscroll = 0.0f;
        float hscroll = 0.0f;
    };
    std::mutex scrollMu_;
    std::condition_variable scrollCv_;
    PendingScroll pendingScroll_[9];
    bool scrollThreadStop_ = false;
    void QueueScrollInject(int displaySlot, float nx, float ny, float vscroll, float hscroll);
    void ScrollInjectLoop();

    std::string sandboxFiles_;
    std::string runBase_;
    std::string dataBase_;
    std::string rootUpper_;
    std::string injectLayer_;
    std::string gmsLayerDir_;
    std::string microgLayerDir_;
    std::string shareHostDir_;
    std::string svboxPath_;
    std::string signedPayloadPath_;
    std::string signedHspLibsDir_;
    std::string signedManifestSrc_;
    std::string signedRoFileMapPath_;
    std::string execDenyLogPath_;
    std::string hybridRpcSockPath_;
    std::atomic<bool> activeHybridJit_{false};
    std::atomic<bool> activeHybridInterpreterOnly_{false};
    svbox_hybrid::HybridJitServer hybridJitServer_;
    std::string qemuArmPath_;
    std::string arm32BinfmtFlags_ = "H0";
    bool arm32UsesCompat32_ = false;
    std::string netSockPath_;
    std::string procCmdline_;
    std::string audioHalPath_;
    std::string audioHal32Path_;
    std::string audioSvcPath_;
    std::string cameraSvcPath_;
    std::string sensorsSvcPath_;
    std::string gpuGuestDir_;
    std::string gpuGuest32Dir_;
    bool has32Bit_ = false;
    std::string androidDir_;
    std::string rootfs_;

    std::atomic<bool> wmAgentReady_{false};
    std::atomic<pid_t> wmAgentPid_{-1};
    std::atomic<int> wmAgentRespawns_{0};
    std::string wmAgentLogDir_;
    std::mutex wmAgentRespawnMu_;
    std::atomic<pid_t> bootanimPid_{-1};
    std::atomic<pid_t> zygotePid_{-1};
    std::atomic<pid_t> zygote32Pid_{-1};
    int reaperWriteFd_ = -1;
    pid_t reaperPid_ = -1;
    std::string pgidFilePath_;
    std::atomic<uint32_t> visibleDisplayMask_{0};
    std::atomic<uint32_t> activeDisplayMask_{0};
    std::atomic<uint64_t> hideSeq_{0};
    std::atomic<uint64_t> fgBoostSeq_{0};
    std::atomic<bool> wasHiddenOrBg_{false};
    std::atomic<bool> pendingRefreshPulse_{false};
    std::atomic<int64_t> inactiveSinceMs_{0};
    std::atomic<int64_t> lastRefreshPulseMs_{0};
    std::atomic<bool> trimBusy_{false};
    std::string wmSockPath_;
    std::string iconsHostDir_;
    std::thread wmEventThread_;
    std::mutex wmEventMu_;
    std::vector<std::string> wmEventQueue_;
    mutable std::mutex imeStateMu_;
    ImeState imeState_;
    mutable std::mutex slotMapMu_;
    std::string slotPkg_[9];

    // Multi-instance isolation & cross-process host control hub
    std::atomic<bool> useSharedApps_{true};
    std::string sharedAppsLayerDir_;
    std::string instanceTag_ = "inst_0";
    std::string hostStatePath_;
    std::string hostCtrlSockPath_;
    int hostCtrlListenFd_ = -1;
    std::thread hostCtrlThread_;
    std::atomic<bool> hostCtrlStop_{false};
    std::atomic<bool> stopRequestedByCtrl_{false};
};
