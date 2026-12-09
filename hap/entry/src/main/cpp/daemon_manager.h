/* SPDX-License-Identifier: MIT */
/* Headless NativeChildProcess container daemon manager & OHIPC surface/input router.
 * Decouples Android container lifecycle from UI windows:
 *   - On PC/2in1 and Tablet: each running Android instance lives in its own headless
 *     NativeChildProcess (zero UI, full CPU & pids headroom). Any XComponent in the
 *     main process (Manager Multi-Open Wall, standalone EmulatorWindowAbility, or
 *     Fusion AppWindowAbility) attaches/detaches its OHNativeWindow zero-copy via
 *     OH_NativeWindow_WriteToParcel / ReadFromParcel over OHIPC Binder.
 *   - On Phone/Foldable (where NativeChildProcess returns 801): transparently falls
 *     back to in-process AndroidRuntime::Instance() behind the exact same API. */
#pragma once

#include <cstdint>
#include <native_window/external_window.h>
#include <string>
#include <vector>

namespace svbox_daemon {

struct StartConfig {
    std::string instanceId;
    std::string dataSubdir;
    int32_t dpi = 0;
    bool enableAudio = true;
    bool enableRoot = true;
    std::string deviceBrand;
    std::string deviceModel;
    int32_t adbPort = 0;
    bool enableGms = false;
    std::string gmsMode;
    std::string baseImageId;
    bool useSharedApps = true;

    std::string profile = "balanced";
    std::string customCpuset;
    uint32_t memLimitMb = 4096;
    uint32_t diskLimitGb = 32;
    uint32_t cpuCores = 4;

    std::string gpuMode = "vulkan";
    std::string syscallMode = "adaptive";
    std::string arm32TranslatorMode = "auto";
    std::string executionMode = "auto";
    int32_t refreshRate = 60;

    std::string sandboxTempDir;
    std::string svboxPath;
    std::string androidDir;
    std::string bootMode = "full";
    int32_t width = 720;
    int32_t height = 1280;
};

class DaemonManager {
public:
    static DaemonManager& Instance();

    // Start (or reuse if already running) a headless container daemon for instanceId.
    // Thread-safe; blocking call intended for async NAPI worker thread.
    std::string StartInstance(const StartConfig& cfg);

    // Gracefully stop a running container daemon and terminate its child process.
    std::string StopInstance(const std::string& instanceId);

    // Immediately terminate all running child daemons (used on full app exit).
    void FastKillAll();

    bool IsRunning(const std::string& instanceId) const;
    std::string DefaultInstanceId() const;
    void SetDefaultInstanceId(const std::string& instanceId);

    // Status & telemetry queries (JSON formatted)
    std::string GetStatusJson(const std::string& instanceId, bool syncTelemetry = false);
    std::string ListRunningJson();

    // Surface attach / resize / detach (from main-process XComponent callbacks)
    void OnXComponentSurfaceCreated(const std::string& instanceId, int32_t slot,
                                    OHNativeWindow* window, int32_t w, int32_t h);
    void OnXComponentSurfaceChanged(const std::string& instanceId, int32_t slot,
                                    OHNativeWindow* window, int32_t w, int32_t h);
    void OnXComponentSurfaceDestroyed(const std::string& instanceId, int32_t slot,
                                      OHNativeWindow* window);

    // Control & Display RPCs
    void SetDisplayVisible(const std::string& instanceId, int32_t slot, bool visible);
    void NotifyWindowActive(const std::string& instanceId, int32_t slot, bool active);
    void SetRefreshRate(const std::string& instanceId, int32_t slot, int32_t hz);
    void SetMuted(const std::string& instanceId, bool muted);
    void SetDisplay0Rotation(const std::string& instanceId, int32_t rot);
    std::string SetPaused(const std::string& instanceId, bool paused);

    // WM Agent & Multi-Window slot management
    int32_t AllocDisplaySlot(const std::string& instanceId, const std::string& pkg);
    void ReleaseDisplaySlot(const std::string& instanceId, int32_t slot);
    std::string WmRpc(const std::string& instanceId, const std::string& cmd, int32_t timeoutMs = 15000);
    std::string PollWmEventsJson(const std::string& instanceId);
    std::string GetIconsDir(const std::string& instanceId);
    std::string GetImeStateJson(const std::string& instanceId);
    void SetHostImeActive(const std::string& instanceId, int32_t slot, bool active);

    // Guest commands & APK install
    bool RunGuestCmd(const std::string& instanceId, const std::string& shCmd, const std::string& outPath);
    std::string InstallApkSync(const std::string& instanceId, const std::string& guestApkPath);
    std::string InstallSharedPkgSync(const std::string& instanceId, const std::string& hostPkgDir);

    // Non-blocking async input forwarding (dedicated zero-OHIPC fast DGRAM channel)
    struct TouchPoint {
        int32_t fingerId = 0;
        int32_t action = 1; // 0=down, 1=move, 2=up, 3=cancel
        float x = 0.0f;
        float y = 0.0f;
    };
    void SendTouchFrame(const std::string& instanceId, int32_t slot,
                        const TouchPoint* pts, int32_t count, int64_t timeStampNs = 0);
    void SendTouch(const std::string& instanceId, int32_t slot, int32_t fingerId,
                   int32_t action, float x, float y);
    void SendMouse(const std::string& instanceId, int32_t slot, int32_t action,
                   int32_t button, float x, float y);
    void SendScroll(const std::string& instanceId, int32_t slot, float x, float y, float deltaY);
    void SendAxis(const std::string& instanceId, int32_t slot, float x, float y,
                  float deltaX, float deltaY, float pinchScale, int32_t axisAction, int32_t sourceType);
    void SendOhosKey(const std::string& instanceId, int32_t slot, int32_t keyCode, bool down);
    void SendNavKey(const std::string& instanceId, int32_t slot, const std::string& key);
    void SendText(const std::string& instanceId, int32_t slot, const std::string& text);
    void SendNormalizedTouch(const std::string& instanceId, int32_t slot, int32_t fingerId,
                             int32_t action, float nx, float ny);
    void SetKeymapConfig(const std::string& instanceId, int32_t slot, bool enabled,
                         const std::string& rulesSpec);
    void ReleaseAllKeys(const std::string& instanceId);

private:
    DaemonManager() = default;
    void EnqueueSurfaceAttach(const std::string& instanceId, int32_t slot,
                              OHNativeWindow* window, int32_t w, int32_t h);
    void EnqueueSurfaceResize(const std::string& instanceId, int32_t slot,
                              int32_t w, int32_t h);
    void EnqueueSurfaceDetach(const std::string& instanceId, int32_t slot);
    void ReattachPendingSurfaces(const std::string& instanceId);
};

} // namespace svbox_daemon
