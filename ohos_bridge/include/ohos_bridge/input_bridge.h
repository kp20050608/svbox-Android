/* SPDX-License-Identifier: MIT */
/* Virtual Linux evdev input bridge for svbox (--vdev ...:chr):
 *   /dev/input/event0 : multi-touch touchscreen
 *   /dev/input/event1 : keyboard
 *   /dev/input/event2 : standard Linux gamepad (Xbox 360 layout + OHOS GameControllerKit hook) */
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class InputBridge {
public:
    static InputBridge& Instance();

    static constexpr int kMaxSecondaryDisplays = 8;

    void Start(const std::string& touchSockPath,
               const std::string& kbdSockPath,
               int32_t displayW,
               int32_t displayH,
               const std::string& gamepadSockPath = "",
               bool mapEscToBack = true);
    void StartSecondaryTouch(int displaySlot, const std::string& sockPath);
    void Stop();

    void SetSurfaceSize(int32_t surfaceW, int32_t surfaceH);
    void SetDisplaySurfaceSize(int displaySlot, int32_t surfaceW, int32_t surfaceH);

    struct TouchPointInput {
        int32_t fingerId = 0;
        int32_t action = 1; // 0=down, 1=move, 2=up, 3=cancel
        float x = 0.0f;
        float y = 0.0f;
    };

    // Touch: action 0=down, 1=move, 2=up, 3=cancel
    void InjectTouch(int32_t fingerId, int action, float x, float y);
    void InjectTouchForDisplay(int displaySlot, int32_t fingerId, int action, float x, float y);
    // Atomic multi-touch frame: updates all touch points and emits a single SYN_REPORT
    void InjectTouchFrameForDisplay(int displaySlot, const TouchPointInput* pts, int count,
                                    int64_t timeStampNs = 0);
    // Normalized [0..1] multi-finger touch injection for PC keymapping & macro automation
    void InjectNormalizedTouch(int displaySlot, int32_t fingerId, int action, float nx, float ny);
    // Per-display PC key/mouse mapping runtime (rulesSpec: newline-delimited dpad/tap/rmb entries)
    void SetKeymapConfig(int displaySlot, bool enabled, const std::string& rulesSpec);
    bool IsKeymapEnabled(int displaySlot) const;
    bool HandleKeymapKey(int displaySlot, int32_t ohosKeyCode, bool down);
    bool HandleKeymapMouse(int displaySlot, int action, int button, float x, float y);
    // Mouse: action 1=press, 2=release, 3=move, 4=cancel; button 1=left, 2=right, 4=middle
    void InjectMouse(int action, int button, float x, float y);
    void InjectMouseForDisplay(int displaySlot, int action, int button, float x, float y);
    // Scroll wheel & trackpad axis (vertical/horizontal scroll + two-finger pinch zoom)
    using ScrollInjectFn = std::function<void(int displaySlot, float nx, float ny, float vscroll, float hscroll)>;
    void SetScrollInjectCallback(ScrollInjectFn fn);
    void InjectScroll(float x, float y, float deltaY);
    void InjectScrollForDisplay(int displaySlot, float x, float y, float deltaY);
    // axisAction: 0=none, 1=begin, 2=update, 3=end, 4=cancel; sourceType: 1=mouse, 2=touchscreen, 3=touchpad
    void InjectAxisForDisplay(int displaySlot, float x, float y,
                              float deltaX, float deltaY, float pinchScale,
                              int axisAction, int sourceType);
    // HarmonyOS OH_NativeXComponent_KeyCode -> Linux KEY_*
    void InjectOhosKey(int32_t ohosKeyCode, bool down);
    // Release any Linux keys currently marked pressed in virtual evdev (prevents stuck keys on blur/stop)
    void ReleaseAllKeys();
    // WSA-style shared host IME active state (suppresses game touch keymaps while typing in Android)
    void SetHostImeActive(int displaySlot, bool active);
    bool IsHostImeActive(int displaySlot) const;
    bool ShouldSuppressKeyForHostIme(int displaySlot, int32_t ohosKeyCode, bool down);
    // Display 0 logical rotation (0=0°, 1=90° CCW, 2=180°, 3=270°) for normalized overlay touch mapping
    void SetDisplay0Rotation(int rotation);
    int Display0Rotation() const { return display0Rotation_.load(); }
    // Last pointer down coordinate in XComponent local px (for positioning HarmonyOS IME candidate bar)
    void GetLastPointerPos(int displaySlot, float& outX, float& outY) const;
    // Direct Linux evdev KEY_* injection
    void InjectLinuxKey(uint16_t linuxKey, bool down);
    void TapLinuxKey(uint16_t linuxKey);

    // Standard Linux Gamepad (/dev/input/event2) injection
    // btn: Linux BTN_SOUTH..BTN_THUMBR / BTN_DPAD_*
    void InjectGamepadButton(uint16_t linuxBtn, bool down);
    // axis: ABS_X/ABS_Y/ABS_RX/ABS_RY [-32768..32767], ABS_Z/ABS_RZ [0..255], ABS_HAT0X/Y [-1..1]
    void InjectGamepadAxis(uint16_t linuxAbs, int32_t value);
    // Convenience batch update for sticks/triggers/dpad
    void InjectGamepadFrame(const std::vector<std::pair<uint16_t, int32_t>>& absEvents,
                            const std::vector<std::pair<uint16_t, bool>>& btnEvents);

    bool HasTouchClient() const { return touchClients_.load() > 0; }
    bool HasKbdClient() const { return kbdClients_.load() > 0; }
    bool HasGamepadClient() const { return gamepadClients_.load() > 0; }
    bool GameControllerKitActive() const { return gckActive_.load(); }
    uint64_t EventCount() const { return eventsSent_.load(); }

private:
    InputBridge() = default;

    enum class DevKind { Touch = 0, Keyboard = 1, Gamepad = 2 };

    struct EvdevServer {
        DevKind kind = DevKind::Touch;
        int displaySlot = 0; // 0 = primary, 1..8 = secondary touch displays
        std::string sockPath;
        int listenFd = -1;
        std::thread thread;
        std::mutex clientsMu;
        std::vector<int> streamFds;
    };

    struct TouchChannelState {
        std::mutex mu;
        std::atomic<int32_t> surfaceW{720};
        std::atomic<int32_t> surfaceH{1280};
        bool mouseLeftDown = false;
        int64_t lastMouseDownUs = 0;
        int lastMouseAx = -1;
        int lastMouseAy = -1;
        int32_t nextTrackingId = 1;
        int32_t slotFinger[10] = { -1,-1,-1,-1,-1,-1,-1,-1,-1,-1 };
        int32_t slotTrack[10] = { -1,-1,-1,-1,-1,-1,-1,-1,-1,-1 };
    };

    void RunServer(EvdevServer* srv);
    void HandleVdevConn(EvdevServer* srv, int fd);
    void BroadcastEvents(EvdevServer* srv, const void* data, size_t bytes);
    void TryAttachGameControllerKit();
    void DetachGameControllerKit();
    int MapCoordX(float x) const;
    int MapCoordY(float y) const;
    int MapSecondaryCoord(float coord, int32_t surfaceSpan) const;
    uint16_t MapOhosKeyToLinux(int32_t ohosKeyCode) const;

    std::atomic<bool> running_{false};
    std::atomic<bool> mapEscToBack_{true};
    std::atomic<int32_t> displayW_{720};
    std::atomic<int32_t> displayH_{1280};
    std::atomic<int32_t> surfaceW_{720};
    std::atomic<int32_t> surfaceH_{1280};
    std::atomic<int32_t> display0Rotation_{0};
    std::atomic<bool> hostImeActive_[kMaxSecondaryDisplays + 1]{};
    std::atomic<bool> hostCtrlHeld_{false};
    std::atomic<bool> hostAltHeld_{false};
    std::atomic<float> lastPtrX_[kMaxSecondaryDisplays + 1]{};
    std::atomic<float> lastPtrY_[kMaxSecondaryDisplays + 1]{};
    std::atomic<int32_t> touchClients_{0};
    std::atomic<int32_t> kbdClients_{0};
    std::atomic<int32_t> gamepadClients_{0};
    std::atomic<bool> gckActive_{false};
    std::atomic<uint64_t> eventsSent_{0};

    EvdevServer touchSrv_;
    EvdevServer kbdSrv_;
    EvdevServer gamepadSrv_;
    EvdevServer secondaryTouchSrvs_[kMaxSecondaryDisplays];
    TouchChannelState secondaryTouchState_[kMaxSecondaryDisplays];

    void* gckHandle_ = nullptr;

    std::mutex touchStateMu_;
    bool mouseLeftDown_ = false;
    int64_t lastMouseDownUs_ = 0;
    int lastMouseAx_ = -1;
    int lastMouseAy_ = -1;
    int32_t nextTrackingId_ = 1;
    int32_t slotFinger_[10] = { -1,-1,-1,-1,-1,-1,-1,-1,-1,-1 };
    int32_t slotTrack_[10] = { -1,-1,-1,-1,-1,-1,-1,-1,-1,-1 };

    struct KeymapDpad {
        bool present = false;
        int32_t upKey = 2039;    // W
        int32_t downKey = 2035;  // S
        int32_t leftKey = 2017;  // A
        int32_t rightKey = 2020; // D
        float cx = 0.17f;
        float cy = 0.74f;
        float radius = 0.11f;
        bool heldUp = false;
        bool heldDown = false;
        bool heldLeft = false;
        bool heldRight = false;
        bool fingerActive = false;
    };

    struct KeymapTap {
        int32_t keyCode = 0;
        float nx = 0.5f;
        float ny = 0.5f;
        int32_t fingerId = 501;
        bool held = false;
    };

    struct KeymapRmbMove {
        bool present = false;
        float cx = 0.17f;
        float cy = 0.74f;
        float radius = 0.11f;
        bool direct = false;
        bool held = false;
    };

    struct KeymapSlotState {
        bool enabled = false;
        KeymapDpad dpad;
        std::vector<KeymapTap> taps;
        KeymapRmbMove rmb;
    };

    mutable std::mutex keymapMu_;
    KeymapSlotState keymaps_[kMaxSecondaryDisplays + 1];

    std::mutex gamepadStateMu_;
    int32_t gamepadAbs_[64] = {};

    static constexpr size_t kMaxLinuxKeyCode = 768;
    std::mutex kbdStateMu_;
    bool evdevKeyDown_[kMaxLinuxKeyCode] = {};

    std::mutex scrollCbMu_;
    ScrollInjectFn scrollInjectFn_;

    struct PinchState {
        bool active = false;
        float cx = 0.0f;
        float cy = 0.0f;
        float baseRadius = 80.0f;
    };
    std::mutex pinchMu_;
    PinchState pinchState_[kMaxSecondaryDisplays + 1];
};
