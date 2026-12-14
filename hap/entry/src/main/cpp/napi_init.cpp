/* SPDX-License-Identifier: MIT */
#include "android_runtime.h"
#include "daemon_manager.h"
#include "host_benchmark.h"
#include "exec_tier_probe.h"
#include "shared_app_pool.h"
#include "xz_tiny.h"
#include "ohos_bridge/audio_bridge.h"
#include "ohos_bridge/gpu_bridge.h"
#include "ohos_bridge/input_bridge.h"
#include "ohos_bridge/sched_qos.h"
#include "ohos_bridge/surface_bridge.h"
#include "ohos_bridge/usb_bridge.h"

#include <ace/xcomponent/native_interface_xcomponent.h>
#include <arkui/ui_input_event.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <hilog/log.h>
#include <mutex>
#include <napi/native_api.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#undef LOG_TAG
#define LOG_TAG "SvboxNapi"

namespace {

// Linux input-event-codes.h constants (avoid macro collision with OH_NativeXComponent_KeyCode)
constexpr uint16_t kLinuxKeyBack = 158;
constexpr uint16_t kLinuxKeyHomepage = 172;
constexpr uint16_t kLinuxKeyAppSelect = 580;
constexpr uint16_t kLinuxKeyVolUp = 115;
constexpr uint16_t kLinuxKeyVolDown = 114;
constexpr uint16_t kLinuxKeyPower = 116;

std::string GetStringArg(napi_env env, napi_value val) {
    size_t len = 0;
    if (napi_get_value_string_utf8(env, val, nullptr, 0, &len) != napi_ok) {
        return "";
    }
    std::string out(len, '\0');
    napi_get_value_string_utf8(env, val, out.data(), len + 1, &len);
    return out;
}

int32_t GetInt32Arg(napi_env env, napi_value val, int32_t fallback) {
    int32_t out = fallback;
    if (napi_get_value_int32(env, val, &out) != napi_ok) {
        return fallback;
    }
    return out;
}

double GetDoubleArg(napi_env env, napi_value val, double fallback) {
    double out = fallback;
    if (napi_get_value_double(env, val, &out) != napi_ok) {
        return fallback;
    }
    return out;
}

bool GetBoolArg(napi_env env, napi_value val, bool fallback) {
    bool out = fallback;
    if (napi_get_value_bool(env, val, &out) != napi_ok) {
        return fallback;
    }
    return out;
}

std::mutex g_xcMu;
OH_NativeXComponent* g_xcBySlot[SVBOX_GFX_MAX_DISPLAYS] = {};
int32_t g_slotHz[SVBOX_GFX_MAX_DISPLAYS] = { 60, 60, 60, 60, 60, 60, 60, 60, 60 };

std::unordered_map<std::string, OH_NativeXComponent*> g_xcByKey;
std::unordered_map<std::string, int32_t> g_hzByKey;

// Parse XComponent ID:
//   "svbox_inst_<instanceId>__slot_<slot>" -> daemon-routed multi-instance surface
//   "svbox_display_<slot>"                 -> legacy single-instance surface
bool ParseXCTarget(OH_NativeXComponent* component, std::string& outInstId, int32_t& outSlot) {
    outInstId.clear();
    outSlot = 0;
    if (!component) return false;
    char idBuf[OH_XCOMPONENT_ID_LEN_MAX + 1] = {};
    uint64_t idSize = OH_XCOMPONENT_ID_LEN_MAX + 1;
    if (OH_NativeXComponent_GetXComponentId(component, idBuf, &idSize) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS) {
        return false;
    }
    const char* instPrefix = "svbox_inst_";
    const size_t iplen = std::strlen(instPrefix);
    if (std::strncmp(idBuf, instPrefix, iplen) == 0) {
        std::string rest(idBuf + iplen);
        size_t pos = rest.rfind("__slot_");
        if (pos != std::string::npos && pos > 0) {
            outInstId = rest.substr(0, pos);
            int32_t s = std::atoi(rest.c_str() + pos + 7);
            if (s >= 0 && s < SVBOX_GFX_MAX_DISPLAYS) outSlot = s;
            return true;
        }
    }
    const char* prefix = "svbox_display_";
    const size_t plen = std::strlen(prefix);
    if (std::strncmp(idBuf, prefix, plen) == 0) {
        int32_t slot = std::atoi(idBuf + plen);
        if (slot >= 0 && slot < SVBOX_GFX_MAX_DISPLAYS) outSlot = slot;
    }
    return false;
}

int32_t DisplaySlotFromXC(OH_NativeXComponent* component) {
    std::string instId;
    int32_t slot = 0;
    ParseXCTarget(component, instId, slot);
    return slot;
}

void ApplyExpectedFrameRateLocked(OH_NativeXComponent* component, int32_t hz) {
    if (!component) return;
    if (hz != 60 && hz != 90 && hz != 120) hz = 60;
    OH_NativeXComponent_ExpectedRateRange range = { 60, hz, hz };
    int32_t rc = OH_NativeXComponent_SetExpectedFrameRateRange(component, &range);
    OH_LOG_INFO(LOG_APP, "OH_NativeXComponent_SetExpectedFrameRateRange(60..%d, exp=%d) -> %d",
                hz, hz, rc);
}

void OnSurfaceCreatedCB(OH_NativeXComponent* component, void* window) {
    std::string instId;
    int32_t slot = 0;
    bool isDaemonTarget = ParseXCTarget(component, instId, slot);
    uint64_t w = 0, h = 0;
    OH_NativeXComponent_GetXComponentSize(component, window, &w, &h);
    if (isDaemonTarget) {
        std::string key = instId + "#" + std::to_string(slot);
        {
            std::lock_guard<std::mutex> lk(g_xcMu);
            g_xcByKey[key] = component;
            auto hit = g_hzByKey.find(key);
            int32_t hz = (hit != g_hzByKey.end()) ? hit->second : 120;
            ApplyExpectedFrameRateLocked(component, hz);
        }
        svbox_daemon::DaemonManager::Instance().OnXComponentSurfaceCreated(
            instId, slot, static_cast<OHNativeWindow*>(window),
            static_cast<int32_t>(w), static_cast<int32_t>(h));
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_xcMu);
        g_xcBySlot[slot] = component;
        int32_t hz = (slot == 0) ? AndroidRuntime::Instance().RefreshRate() : g_slotHz[slot];
        ApplyExpectedFrameRateLocked(component, hz);
    }
    InputBridge::Instance().SetDisplaySurfaceSize(slot, static_cast<int32_t>(w), static_cast<int32_t>(h));
    AndroidRuntime::Instance().OnDisplaySurfaceChanged(
        slot,
        static_cast<OHNativeWindow*>(window),
        static_cast<int32_t>(w),
        static_cast<int32_t>(h));
}

void OnSurfaceChangedCB(OH_NativeXComponent* component, void* window) {
    std::string instId;
    int32_t slot = 0;
    bool isDaemonTarget = ParseXCTarget(component, instId, slot);
    uint64_t w = 0, h = 0;
    OH_NativeXComponent_GetXComponentSize(component, window, &w, &h);
    if (isDaemonTarget) {
        svbox_daemon::DaemonManager::Instance().OnXComponentSurfaceChanged(
            instId, slot, static_cast<OHNativeWindow*>(window),
            static_cast<int32_t>(w), static_cast<int32_t>(h));
        return;
    }
    InputBridge::Instance().SetDisplaySurfaceSize(slot, static_cast<int32_t>(w), static_cast<int32_t>(h));
    AndroidRuntime::Instance().OnDisplaySurfaceChanged(
        slot,
        static_cast<OHNativeWindow*>(window),
        static_cast<int32_t>(w),
        static_cast<int32_t>(h));
}

void OnSurfaceDestroyedCB(OH_NativeXComponent* component, void* window) {
    std::string instId;
    int32_t slot = 0;
    bool isDaemonTarget = ParseXCTarget(component, instId, slot);
    if (isDaemonTarget) {
        std::string key = instId + "#" + std::to_string(slot);
        {
            std::lock_guard<std::mutex> lk(g_xcMu);
            auto it = g_xcByKey.find(key);
            if (it != g_xcByKey.end() && it->second == component) {
                g_xcByKey.erase(it);
            }
        }
        svbox_daemon::DaemonManager::Instance().OnXComponentSurfaceDestroyed(
            instId, slot, static_cast<OHNativeWindow*>(window));
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_xcMu);
        if (g_xcBySlot[slot] == component) {
            g_xcBySlot[slot] = nullptr;
        }
    }
    AndroidRuntime::Instance().OnDisplaySurfaceDestroyed(slot, static_cast<OHNativeWindow*>(window));
}

int MapOhosTouchType(OH_NativeXComponent_TouchEventType t) {
    switch (t) {
        case OH_NATIVEXCOMPONENT_DOWN: return 0;
        case OH_NATIVEXCOMPONENT_MOVE: return 1;
        case OH_NATIVEXCOMPONENT_UP: return 2;
        case OH_NATIVEXCOMPONENT_CANCEL: return 3;
        default: return -1;
    }
}

void DispatchTouchEventCB(OH_NativeXComponent* component, void* window) {
    std::string instId;
    int32_t slot = 0;
    bool isDaemonTarget = ParseXCTarget(component, instId, slot);
    OH_NativeXComponent_TouchEvent ev = {};
    if (OH_NativeXComponent_GetTouchEvent(component, window, &ev) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS) {
        return;
    }
    OH_NativeXComponent_EventSourceType srcType = OH_NATIVEXCOMPONENT_SOURCE_TYPE_UNKNOWN;
    if (OH_NativeXComponent_GetTouchEventSourceType(component, ev.id, &srcType) ==
            OH_NATIVEXCOMPONENT_RESULT_SUCCESS &&
        srcType == OH_NATIVEXCOMPONENT_SOURCE_TYPE_MOUSE) {
        return;
    }

    svbox_daemon::DaemonManager::TouchPoint dPts[10];
    InputBridge::TouchPointInput lPts[10];
    int32_t outCnt = 0;
    const uint32_t nPts = std::min<uint32_t>(ev.numPoints, OH_MAX_TOUCH_POINTS_NUMBER);

    for (uint32_t i = 0; i < nPts && outCnt < 10; ++i) {
        OH_NativeXComponent_TouchPointToolType toolType = OH_NATIVEXCOMPONENT_TOOL_TYPE_UNKNOWN;
        if (OH_NativeXComponent_GetTouchPointToolType(component, i, &toolType) ==
                OH_NATIVEXCOMPONENT_RESULT_SUCCESS &&
            toolType == OH_NATIVEXCOMPONENT_TOOL_TYPE_MOUSE) {
            continue;
        }
        const auto& tp = ev.touchPoints[i];
        int act = MapOhosTouchType(tp.type);
        if (act < 0) {
            act = MapOhosTouchType(ev.type);
        }
        if (act < 0) continue;
        // HarmonyOS marks non-changing fingers in multi-touch DOWN/UP frames as MOVE;
        // ensure the primary event pointer uses ev.type if tp.id matches ev.id.
        if (tp.id == ev.id) {
            int evAct = MapOhosTouchType(ev.type);
            if (evAct >= 0) act = evAct;
        }
        dPts[outCnt] = { tp.id, act, tp.x, tp.y };
        lPts[outCnt] = { tp.id, act, tp.x, tp.y };
        outCnt++;
    }

    if (outCnt == 0) {
        OH_NativeXComponent_TouchPointToolType toolType = OH_NATIVEXCOMPONENT_TOOL_TYPE_UNKNOWN;
        if (OH_NativeXComponent_GetTouchPointToolType(component, 0, &toolType) ==
                OH_NATIVEXCOMPONENT_RESULT_SUCCESS &&
            toolType == OH_NATIVEXCOMPONENT_TOOL_TYPE_MOUSE) {
            return;
        }
        int act = MapOhosTouchType(ev.type);
        if (act < 0) return;
        dPts[0] = { ev.id, act, ev.x, ev.y };
        lPts[0] = { ev.id, act, ev.x, ev.y };
        outCnt = 1;
    }

    const int64_t tsNs = ev.timeStamp;
    if (isDaemonTarget) {
        svbox_daemon::DaemonManager::Instance().SendTouchFrame(instId, slot, dPts, outCnt, tsNs);
        return;
    }
    InputBridge::Instance().InjectTouchFrameForDisplay(slot, lPts, outCnt, tsNs);
}

void DispatchMouseEventCB(OH_NativeXComponent* component, void* window) {
    std::string instId;
    int32_t slot = 0;
    bool isDaemonTarget = ParseXCTarget(component, instId, slot);
    OH_NativeXComponent_MouseEvent ev = {};
    if (OH_NativeXComponent_GetMouseEvent(component, window, &ev) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS) {
        return;
    }
    if (isDaemonTarget) {
        svbox_daemon::DaemonManager::Instance().SendMouse(
            instId, slot, static_cast<int32_t>(ev.action), static_cast<int32_t>(ev.button), ev.x, ev.y);
        return;
    }
    if (InputBridge::Instance().HandleKeymapMouse(
            slot,
            static_cast<int>(ev.action),
            static_cast<int>(ev.button),
            ev.x,
            ev.y)) {
        return;
    }
    InputBridge::Instance().InjectMouseForDisplay(
        slot,
        static_cast<int>(ev.action),
        static_cast<int>(ev.button),
        ev.x,
        ev.y);
}

void DispatchHoverEventCB(OH_NativeXComponent*, bool) {}

void DispatchAxisEventCB(OH_NativeXComponent* component, ArkUI_UIInputEvent* event,
                         ArkUI_UIInputEvent_Type type) {
    if (!component || !event || type != ARKUI_UIINPUTEVENT_TYPE_AXIS) return;
    std::string instId;
    int32_t slot = 0;
    bool isDaemonTarget = ParseXCTarget(component, instId, slot);
    float x = OH_ArkUI_PointerEvent_GetX(event);
    float y = OH_ArkUI_PointerEvent_GetY(event);
    float dx = static_cast<float>(OH_ArkUI_AxisEvent_GetHorizontalAxisValue(event));
    float dy = static_cast<float>(OH_ArkUI_AxisEvent_GetVerticalAxisValue(event));
    float pinch = static_cast<float>(OH_ArkUI_AxisEvent_GetPinchAxisScaleValue(event));
    int32_t action = OH_ArkUI_AxisEvent_GetAxisAction(event);
    int32_t srcType = OH_ArkUI_UIInputEvent_GetSourceType(event);
    if (isDaemonTarget) {
        svbox_daemon::DaemonManager::Instance().SendAxis(
            instId, slot, x, y, dx, dy, pinch, action, srcType);
        return;
    }
    InputBridge::Instance().InjectAxisForDisplay(slot, x, y, dx, dy, pinch, action, srcType);
}

static std::atomic<bool> g_xcCtrlLeftDown{false};
static std::atomic<bool> g_xcCtrlRightDown{false};
static std::atomic<bool> g_xcSwallowVUp{false};
static std::mutex g_ctrlVMu;
static std::unordered_map<int32_t, napi_threadsafe_function> g_ctrlVHandlers;

static void CallCtrlVJs(napi_env env, napi_value jsCb, void*, void* data) {
    if (!env || !jsCb) return;
    int32_t slot = static_cast<int32_t>(reinterpret_cast<intptr_t>(data));
    napi_value arg = nullptr;
    napi_create_int32(env, slot, &arg);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    napi_call_function(env, undef, jsCb, 1, &arg, nullptr);
}

static bool TriggerCtrlVHandler(int32_t slot) {
    std::lock_guard<std::mutex> lk(g_ctrlVMu);
    auto it = g_ctrlVHandlers.find(slot);
    if (it == g_ctrlVHandlers.end() || !it->second) {
        return false;
    }
    napi_status st = napi_call_threadsafe_function(
        it->second,
        reinterpret_cast<void*>(static_cast<intptr_t>(slot)),
        napi_tsfn_nonblocking);
    return st == napi_ok;
}

napi_value SetCtrlVHandlerNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    bool ok = false;
    if (argc >= 2) {
        int32_t slot = GetInt32Arg(env, args[0], 0);
        napi_valuetype vt = napi_undefined;
        napi_typeof(env, args[1], &vt);
        if (vt == napi_function) {
            napi_value resName = nullptr;
            napi_create_string_utf8(env, "svbox_ctrl_v", NAPI_AUTO_LENGTH, &resName);
            napi_threadsafe_function tsfn = nullptr;
            if (napi_create_threadsafe_function(
                    env, args[1], nullptr, resName, 0, 1,
                    nullptr, nullptr, nullptr, CallCtrlVJs, &tsfn) == napi_ok && tsfn) {
                napi_threadsafe_function old = nullptr;
                {
                    std::lock_guard<std::mutex> lk(g_ctrlVMu);
                    auto it = g_ctrlVHandlers.find(slot);
                    if (it != g_ctrlVHandlers.end()) {
                        old = it->second;
                    }
                    g_ctrlVHandlers[slot] = tsfn;
                }
                if (old) {
                    napi_release_threadsafe_function(old, napi_tsfn_release);
                }
                ok = true;
            }
        }
    }
    napi_value out = nullptr;
    napi_get_boolean(env, ok, &out);
    return out;
}

napi_value ClearCtrlVHandlerNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t slot = argc > 0 ? GetInt32Arg(env, args[0], 0) : 0;
    napi_threadsafe_function old = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_ctrlVMu);
        auto it = g_ctrlVHandlers.find(slot);
        if (it != g_ctrlVHandlers.end()) {
            old = it->second;
            g_ctrlVHandlers.erase(it);
        }
    }
    if (old) {
        napi_release_threadsafe_function(old, napi_tsfn_release);
    }
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

void OnBlurEventCB(OH_NativeXComponent* component, void*) {
    g_xcCtrlLeftDown.store(false);
    g_xcCtrlRightDown.store(false);
    g_xcSwallowVUp.store(false);
    std::string instId;
    int32_t slot = 0;
    if (ParseXCTarget(component, instId, slot)) {
        svbox_daemon::DaemonManager::Instance().ReleaseAllKeys(instId);
        return;
    }
    InputBridge::Instance().ReleaseAllKeys();
}

bool DispatchKeyEventCB(OH_NativeXComponent* component, void*) {
    std::string instId;
    int32_t slot = 0;
    bool isDaemonTarget = ParseXCTarget(component, instId, slot);
    OH_NativeXComponent_KeyEvent* kev = nullptr;
    if (OH_NativeXComponent_GetKeyEvent(component, &kev) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS || !kev) {
        return false;
    }
    OH_NativeXComponent_KeyAction act = OH_NATIVEXCOMPONENT_KEY_ACTION_UNKNOWN;
    OH_NativeXComponent_KeyCode code = KEY_UNKNOWN;
    OH_NativeXComponent_GetKeyEventAction(kev, &act);
    OH_NativeXComponent_GetKeyEventCode(kev, &code);
    if (act == OH_NATIVEXCOMPONENT_KEY_ACTION_DOWN || act == OH_NATIVEXCOMPONENT_KEY_ACTION_UP) {
        bool down = (act == OH_NATIVEXCOMPONENT_KEY_ACTION_DOWN);
        int32_t kcode = static_cast<int32_t>(code);
        if (kcode == 2072 /* KEYCODE_CTRL_LEFT */) {
            g_xcCtrlLeftDown.store(down);
        } else if (kcode == 2073 /* KEYCODE_CTRL_RIGHT */) {
            g_xcCtrlRightDown.store(down);
        } else if (kcode == 2038 /* KEYCODE_V */) {
            if (down && (g_xcCtrlLeftDown.load() || g_xcCtrlRightDown.load())) {
                if (TriggerCtrlVHandler(slot)) {
                    g_xcSwallowVUp.store(true);
                    OH_LOG_INFO(LOG_APP, "DispatchKeyEventCB intercepted Ctrl+V slot=%{public}d", slot);
                    return true;
                }
            } else if (!down && g_xcSwallowVUp.exchange(false)) {
                return true;
            }
        }
        if (isDaemonTarget) {
            svbox_daemon::DaemonManager::Instance().SendOhosKey(instId, slot, kcode, down);
            return true;
        }
        bool imeActive = InputBridge::Instance().IsHostImeActive(slot);
        // Never fire game touch keymaps while typing in an Android text field.
        if (!imeActive) {
            if (InputBridge::Instance().HandleKeymapKey(slot, kcode, down)) {
                return true;
            }
        }
        // HarmonyOS Stage 3 (post-IME): any key reaching here was NOT consumed by the host IME
        // (e.g. physical digits 0-9, passwords, numbers, OTP, English direct keys, symbols).
        InputBridge::Instance().InjectOhosKey(kcode, down);
        return true;
    }
    return false;
}

static OH_NativeXComponent_Callback g_xcCallback = {
    OnSurfaceCreatedCB,
    OnSurfaceChangedCB,
    OnSurfaceDestroyedCB,
    DispatchTouchEventCB,
};

static OH_NativeXComponent_MouseEvent_Callback g_mouseCallback = {
    DispatchMouseEventCB,
    DispatchHoverEventCB,
};

napi_value StartContainerNapi(napi_env env, napi_callback_info info) {
    size_t argc = 6;
    napi_value args[6] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc < 6) {
        napi_value err = nullptr;
        napi_create_string_utf8(env, "Expected 6 arguments", NAPI_AUTO_LENGTH, &err);
        return err;
    }
    std::string tempDir = GetStringArg(env, args[0]);
    std::string svboxPath = GetStringArg(env, args[1]);
    std::string androidDir = GetStringArg(env, args[2]);
    std::string mode = GetStringArg(env, args[3]);
    int32_t w = GetInt32Arg(env, args[4], 720);
    int32_t h = GetInt32Arg(env, args[5], 1280);

    std::string res = AndroidRuntime::Instance().Start(tempDir, svboxPath, androidDir, mode, w, h);
    napi_value out = nullptr;
    napi_create_string_utf8(env, res.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

napi_value AttachHwcSocketNapi(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string sockPath = argc > 0 ? GetStringArg(env, args[0]) : "";
    int32_t w = argc > 1 ? GetInt32Arg(env, args[1], 720) : 720;
    int32_t h = argc > 2 ? GetInt32Arg(env, args[2], 1280) : 1280;
    HwcRenderer::Instance().Start(sockPath, w, h);
    napi_value out = nullptr;
    napi_create_string_utf8(env, "Attached", NAPI_AUTO_LENGTH, &out);
    return out;
}

napi_value StopContainerNapi(napi_env env, napi_callback_info) {
    std::string res = AndroidRuntime::Instance().Stop();
    napi_value out = nullptr;
    napi_create_string_utf8(env, res.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

struct StopAsyncCtx {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    std::string result;
};

napi_value StopContainerAsyncNapi(napi_env env, napi_callback_info) {
    auto* ctx = new StopAsyncCtx();
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value name = nullptr;
    napi_create_string_utf8(env, "stopContainerAsync", NAPI_AUTO_LENGTH, &name);
    napi_create_async_work(
        env, nullptr, name,
        [](napi_env, void* data) {
            auto* c = static_cast<StopAsyncCtx*>(data);
            c->result = AndroidRuntime::Instance().Stop();
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<StopAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(env, c->result.c_str(), NAPI_AUTO_LENGTH, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value FastKillContainerNapi(napi_env env, napi_callback_info) {
    AndroidRuntime::Instance().FastKillForExit();
    napi_value out = nullptr;
    napi_get_undefined(env, &out);
    return out;
}

napi_value ReapOrphansNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string filesDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    int32_t count = AndroidRuntime::Instance().ReapOrphans(filesDir);
    napi_value out = nullptr;
    napi_create_int32(env, count, &out);
    return out;
}

napi_value SendNavKeyNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string key = argc > 0 ? GetStringArg(env, args[0]) : "";
    if (key == "back") InputBridge::Instance().TapLinuxKey(kLinuxKeyBack);
    else if (key == "home") InputBridge::Instance().TapLinuxKey(kLinuxKeyHomepage);
    else if (key == "recents") InputBridge::Instance().TapLinuxKey(kLinuxKeyAppSelect);
    else if (key == "vol_up") InputBridge::Instance().TapLinuxKey(kLinuxKeyVolUp);
    else if (key == "vol_down") InputBridge::Instance().TapLinuxKey(kLinuxKeyVolDown);
    else if (key == "power") InputBridge::Instance().TapLinuxKey(kLinuxKeyPower);
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value SendScrollNapi(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    float x = argc > 0 ? static_cast<float>(GetDoubleArg(env, args[0], 360.0)) : 360.0f;
    float y = argc > 1 ? static_cast<float>(GetDoubleArg(env, args[1], 640.0)) : 640.0f;
    float dy = argc > 2 ? static_cast<float>(GetDoubleArg(env, args[2], 0.0)) : 0.0f;
    InputBridge::Instance().InjectScroll(x, y, dy);
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value SetResourceConfigNapi(napi_env env, napi_callback_info info) {
    size_t argc = 5;
    napi_value args[5] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string profile = argc > 0 ? GetStringArg(env, args[0]) : "perf";
    std::string cpuset = argc > 1 ? GetStringArg(env, args[1]) : "";
    int32_t memMb = argc > 2 ? GetInt32Arg(env, args[2], 4096) : 4096;
    int32_t diskGb = argc > 3 ? GetInt32Arg(env, args[3], 0) : 0;
    int32_t cpuCores = argc > 4 ? GetInt32Arg(env, args[4], 0) : 0;
    AndroidRuntime::Instance().SetResourceConfig(
        profile, cpuset,
        static_cast<uint32_t>(memMb > 0 ? memMb : 4096),
        static_cast<uint32_t>(diskGb > 0 ? diskGb : 0),
        static_cast<uint32_t>(cpuCores > 0 ? cpuCores : 0));
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value SetGpuModeNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string gpuMode = argc > 0 ? GetStringArg(env, args[0]) : "vulkan";
    AndroidRuntime::Instance().SetGpuMode(gpuMode);
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value SetSyscallModeNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string syscallMode = argc > 0 ? GetStringArg(env, args[0]) : "adaptive";
    AndroidRuntime::Instance().SetSyscallMode(syscallMode);
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value SetArm32TranslatorModeNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string mode = argc > 0 ? GetStringArg(env, args[0]) : "auto";
    AndroidRuntime::Instance().SetArm32TranslatorMode(mode);
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value SetExecutionModeNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string mode = argc > 0 ? GetStringArg(env, args[0]) : "auto";
    AndroidRuntime::Instance().SetExecutionMode(mode);
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value GetExecutionModeNapi(napi_env env, napi_callback_info) {
    std::string mode = AndroidRuntime::Instance().ExecutionMode();
    napi_value out = nullptr;
    napi_create_string_utf8(env, mode.c_str(), mode.size(), &out);
    return out;
}

napi_value GetHybridJitStatsNapi(napi_env env, napi_callback_info) {
    std::string json = AndroidRuntime::Instance().GetHybridJitStatsJson();
    napi_value out = nullptr;
    napi_create_string_utf8(env, json.c_str(), json.size(), &out);
    return out;
}

napi_value SendAotControlCommandNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string cmd = argc > 0 ? GetStringArg(env, args[0]) : "status";
    std::string json = AndroidRuntime::Instance().SendAotControlCommand(cmd);
    napi_value out = nullptr;
    napi_create_string_utf8(env, json.c_str(), json.size(), &out);
    return out;
}

napi_value SetRefreshRateNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t hz = argc > 0 ? GetInt32Arg(env, args[0], 60) : 60;
    if (hz != 30 && hz != 45 && hz != 60 && hz != 90 && hz != 120) hz = 60;
    AndroidRuntime::Instance().SetRefreshRate(hz);
    {
        std::lock_guard<std::mutex> lk(g_xcMu);
        g_slotHz[0] = hz;
        ApplyExpectedFrameRateLocked(g_xcBySlot[0], hz);
    }
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value SetDisplayRefreshRateNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t slot = argc > 0 ? GetInt32Arg(env, args[0], 0) : 0;
    int32_t hz = argc > 1 ? GetInt32Arg(env, args[1], 60) : 60;
    if (hz != 30 && hz != 45 && hz != 60 && hz != 90 && hz != 120) hz = 60;
    if (slot == 0) {
        AndroidRuntime::Instance().SetRefreshRate(hz);
    }
    if (slot >= 0 && slot < SVBOX_GFX_MAX_DISPLAYS) {
        int32_t maxHz = hz;
        {
            std::lock_guard<std::mutex> lk(g_xcMu);
            g_slotHz[slot] = hz;
            ApplyExpectedFrameRateLocked(g_xcBySlot[slot], hz);
            for (int i = 0; i < SVBOX_GFX_MAX_DISPLAYS; ++i) {
                if (g_xcBySlot[i] && g_slotHz[i] > maxHz) maxHz = g_slotHz[i];
            }
        }
        // Keep host gfxstream VSync at least as high as the fastest active window
        if (maxHz > AndroidRuntime::Instance().RefreshRate()) {
            AndroidRuntime::Instance().SetRefreshRate(maxHz);
        }
    }
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value SetDisplayVisibleNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t slot = argc > 0 ? GetInt32Arg(env, args[0], 0) : 0;
    bool visible = argc > 1 ? GetBoolArg(env, args[1], true) : true;
    AndroidRuntime::Instance().SetDisplayVisible(slot, visible);
    if (visible && slot >= 0 && slot < SVBOX_GFX_MAX_DISPLAYS) {
        std::lock_guard<std::mutex> lk(g_xcMu);
        if (g_xcBySlot[slot]) {
            int32_t hz = (slot == 0) ? AndroidRuntime::Instance().RefreshRate() : g_slotHz[slot];
            ApplyExpectedFrameRateLocked(g_xcBySlot[slot], hz);
        }
    }
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value NotifyWindowActiveNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t slot = argc > 0 ? GetInt32Arg(env, args[0], 0) : 0;
    bool active = argc > 1 ? GetBoolArg(env, args[1], true) : true;
    if (active && slot >= 0 && slot < SVBOX_GFX_MAX_DISPLAYS) {
        std::lock_guard<std::mutex> lk(g_xcMu);
        if (g_xcBySlot[slot]) {
            int32_t hz = (slot == 0) ? AndroidRuntime::Instance().RefreshRate() : g_slotHz[slot];
            ApplyExpectedFrameRateLocked(g_xcBySlot[slot], hz);
        }
    }
    AndroidRuntime::Instance().OnWindowActiveChanged(slot, active);
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value SendDisplayScrollNapi(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value args[4] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t slot = argc > 0 ? GetInt32Arg(env, args[0], 0) : 0;
    float x = argc > 1 ? static_cast<float>(GetDoubleArg(env, args[1], 360.0)) : 360.0f;
    float y = argc > 2 ? static_cast<float>(GetDoubleArg(env, args[2], 640.0)) : 640.0f;
    float dy = argc > 3 ? static_cast<float>(GetDoubleArg(env, args[3], 0.0)) : 0.0f;
    InputBridge::Instance().InjectScrollForDisplay(slot, x, y, dy);
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value IsWmAgentReadyNapi(napi_env env, napi_callback_info) {
    napi_value out = nullptr;
    napi_get_boolean(env, AndroidRuntime::Instance().IsWmAgentReady(), &out);
    return out;
}

napi_value GetIconsDirNapi(napi_env env, napi_callback_info) {
    std::string dir = AndroidRuntime::Instance().IconsHostDir();
    napi_value out = nullptr;
    napi_create_string_utf8(env, dir.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

napi_value WmRpcNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string cmd = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string res = AndroidRuntime::Instance().WmRpc(cmd, 15000);
    napi_value out = nullptr;
    napi_create_string_utf8(env, res.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

struct WmRpcAsyncCtx {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    std::string cmd;
    std::string result;
};

void WmRpcAsyncExecute(napi_env, void* data) {
    auto* ctx = static_cast<WmRpcAsyncCtx*>(data);
    ctx->result = AndroidRuntime::Instance().WmRpc(ctx->cmd, 25000);
}

void WmRpcAsyncComplete(napi_env env, napi_status, void* data) {
    auto* ctx = static_cast<WmRpcAsyncCtx*>(data);
    napi_value val = nullptr;
    napi_create_string_utf8(env, ctx->result.c_str(), NAPI_AUTO_LENGTH, &val);
    napi_resolve_deferred(env, ctx->deferred, val);
    napi_delete_async_work(env, ctx->work);
    delete ctx;
}

napi_value WmRpcAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new WmRpcAsyncCtx();
    ctx->cmd = argc > 0 ? GetStringArg(env, args[0]) : "";
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value resName = nullptr;
    napi_create_string_utf8(env, "svbox_wm_rpc", NAPI_AUTO_LENGTH, &resName);
    napi_create_async_work(env, nullptr, resName, WmRpcAsyncExecute, WmRpcAsyncComplete, ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value AllocDisplaySlotNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string pkg = argc > 0 ? GetStringArg(env, args[0]) : "";
    int32_t slot = AndroidRuntime::Instance().AllocDisplaySlotForPkg(pkg);
    napi_value out = nullptr;
    napi_create_int32(env, slot, &out);
    return out;
}

napi_value FindDisplaySlotNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string pkg = argc > 0 ? GetStringArg(env, args[0]) : "";
    int32_t slot = AndroidRuntime::Instance().FindDisplaySlotForPkg(pkg);
    napi_value out = nullptr;
    napi_create_int32(env, slot, &out);
    return out;
}

napi_value ReleaseDisplaySlotNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t slot = argc > 0 ? GetInt32Arg(env, args[0], -1) : -1;
    AndroidRuntime::Instance().ReleaseDisplaySlot(slot);
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value PollWmEventsNapi(napi_env env, napi_callback_info) {
    std::string json = AndroidRuntime::Instance().PollWmEventsJson();
    napi_value out = nullptr;
    napi_create_string_utf8(env, json.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

napi_value GetDisplayStatsNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t slot = argc > 0 ? GetInt32Arg(env, args[0], 0) : 0;
    auto ds = AndroidRuntime::Instance().GetDisplayStats(slot);
    napi_value obj = nullptr;
    napi_create_object(env, &obj);
    auto setI32 = [&](const char* k, int32_t v) {
        napi_value nv = nullptr;
        napi_create_int32(env, v, &nv);
        napi_set_named_property(env, obj, k, nv);
    };
    auto setI64 = [&](const char* k, int64_t v) {
        napi_value nv = nullptr;
        napi_create_int64(env, v, &nv);
        napi_set_named_property(env, obj, k, nv);
    };
    setI32("displaySlot", ds.displaySlot);
    setI32("attached", ds.attached);
    setI32("visible", ds.visible);
    setI32("width", ds.width);
    setI32("height", ds.height);
    setI64("framesPosted", static_cast<int64_t>(ds.framesPosted));
    setI32("fps", ds.fps);
    setI64("topBarColor", static_cast<int64_t>(ds.topBarColor));
    return obj;
}

napi_value SetPausedNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    bool paused = argc > 0 ? GetBoolArg(env, args[0], false) : false;
    std::string res = AndroidRuntime::Instance().SetPaused(paused);
    napi_value out = nullptr;
    napi_create_string_utf8(env, res.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

napi_value TrimMemoryNapi(napi_env env, napi_callback_info /*info*/) {
    std::string res = AndroidRuntime::Instance().TrimMemory();
    napi_value out = nullptr;
    napi_create_string_utf8(env, res.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

napi_value SaveRawSnapshotNapi(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value args[4] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    bool ok = false;
    if (argc >= 4) {
        std::string path = GetStringArg(env, args[0]);
        uint32_t w = static_cast<uint32_t>(GetInt32Arg(env, args[1], 0));
        uint32_t h = static_cast<uint32_t>(GetInt32Arg(env, args[2], 0));
        void* data = nullptr;
        size_t len = 0;
        if (!path.empty() && w > 0 && h > 0 &&
            napi_get_arraybuffer_info(env, args[3], &data, &len) == napi_ok &&
            data && len >= static_cast<size_t>(w) * h * 4) {
            FILE* fp = fopen(path.c_str(), "wb");
            if (fp) {
                uint32_t hdr[2] = { w, h };
                fwrite(hdr, sizeof(uint32_t), 2, fp);
                fwrite(data, 1, static_cast<size_t>(w) * h * 4, fp);
                fclose(fp);
                ok = true;
            }
        }
    }
    napi_value out = nullptr;
    napi_get_boolean(env, ok, &out);
    return out;
}

napi_value SetVisibleNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    bool visible = argc > 0 ? GetBoolArg(env, args[0], true) : true;
    AndroidRuntime::Instance().SetVisible(visible);
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value RunGuestCmdNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string cmd = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string outPath = argc > 1 ? GetStringArg(env, args[1]) : "";
    bool ok = AndroidRuntime::Instance().RunGuestCmd(cmd, outPath);
    napi_value out = nullptr;
    napi_get_boolean(env, ok, &out);
    return out;
}

napi_value DumpProcsNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string outPath = argc > 0 ? GetStringArg(env, args[0]) : "";
    bool ok = AndroidRuntime::Instance().DumpProcs(outPath);
    napi_value out = nullptr;
    napi_get_boolean(env, ok, &out);
    return out;
}

napi_value InjectTapNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    float x = argc > 0 ? static_cast<float>(GetDoubleArg(env, args[0], 0.0)) : 0.0f;
    float y = argc > 1 ? static_cast<float>(GetDoubleArg(env, args[1], 0.0)) : 0.0f;
    std::thread([x, y]() {
        InputBridge::Instance().InjectTouch(0, 0, x, y);
        usleep(45000);
        InputBridge::Instance().InjectTouch(0, 2, x, y);
    }).detach();
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value InjectNormTouchNapi(napi_env env, napi_callback_info info) {
    size_t argc = 5;
    napi_value args[5] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t slot = argc > 0 ? GetInt32Arg(env, args[0], 0) : 0;
    int32_t fingerId = argc > 1 ? GetInt32Arg(env, args[1], 520) : 520;
    int32_t action = argc > 2 ? GetInt32Arg(env, args[2], 0) : 0;
    float nx = argc > 3 ? static_cast<float>(GetDoubleArg(env, args[3], 0.5)) : 0.5f;
    float ny = argc > 4 ? static_cast<float>(GetDoubleArg(env, args[4], 0.5)) : 0.5f;
    InputBridge::Instance().InjectNormalizedTouch(slot, fingerId, action, nx, ny);
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value SetKeymapConfigNapi(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t slot = argc > 0 ? GetInt32Arg(env, args[0], 0) : 0;
    bool enabled = argc > 1 ? GetBoolArg(env, args[1], false) : false;
    std::string spec = argc > 2 ? GetStringArg(env, args[2]) : "";
    InputBridge::Instance().SetKeymapConfig(slot, enabled, spec);
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value InjectGamepadButtonNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t btn = argc > 0 ? GetInt32Arg(env, args[0], 0) : 0;
    bool down = argc > 1 ? GetBoolArg(env, args[1], false) : false;
    if (btn > 0 && btn < 65536) {
        InputBridge::Instance().InjectGamepadButton(static_cast<uint16_t>(btn), down);
    }
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value InjectGamepadAxisNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t axis = argc > 0 ? GetInt32Arg(env, args[0], -1) : -1;
    int32_t val = argc > 1 ? GetInt32Arg(env, args[1], 0) : 0;
    if (axis >= 0 && axis < 64) {
        InputBridge::Instance().InjectGamepadAxis(static_cast<uint16_t>(axis), val);
    }
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

// --- Multi-Instance Storage & Lifecycle Helpers ---
bool IsSafeSubdir(const std::string& s) {
    if (s.empty() || s[0] == '/') return false;
    if (s.find("..") != std::string::npos) return false;
    return true;
}

bool MkdirPLocal(const std::string& path) {
    if (path.empty()) return false;
    std::string cur;
    for (size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if (path[i] == '/' && cur.size() > 1) {
            mkdir(cur.c_str(), 0755);
        }
    }
    return mkdir(cur.c_str(), 0755) == 0 || errno == EEXIST;
}

uint64_t SumDirBytes(const std::string& root) {
    uint64_t total = 0;
    std::vector<std::string> stack;
    stack.push_back(root);
    while (!stack.empty()) {
        std::string cur = std::move(stack.back());
        stack.pop_back();
        struct stat st = {};
        if (lstat(cur.c_str(), &st) != 0) continue;
        if (S_ISREG(st.st_mode)) {
            total += static_cast<uint64_t>(st.st_size);
        } else if (S_ISDIR(st.st_mode)) {
            DIR* d = opendir(cur.c_str());
            if (!d) continue;
            while (struct dirent* e = readdir(d)) {
                if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
                stack.push_back(cur + "/" + e->d_name);
            }
            closedir(d);
        }
    }
    return total;
}

uint64_t RemoveTreeBytes(const std::string& path, bool keepRootDir = false) {
    struct stat st = {};
    if (lstat(path.c_str(), &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) {
        uint64_t sz = S_ISREG(st.st_mode) ? static_cast<uint64_t>(st.st_size) : 0;
        unlink(path.c_str());
        return sz;
    }
    uint64_t freed = 0;
    DIR* d = opendir(path.c_str());
    if (d) {
        while (struct dirent* e = readdir(d)) {
            if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
            freed += RemoveTreeBytes(path + "/" + e->d_name, false);
        }
        closedir(d);
    }
    if (!keepRootDir) {
        rmdir(path.c_str());
    }
    return freed;
}

bool CopyFileRaw(const std::string& src, const std::string& dst, mode_t mode) {
    int inFd = open(src.c_str(), O_RDONLY | O_CLOEXEC);
    if (inFd < 0) return false;
    int outFd = open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode & 0777);
    if (outFd < 0) {
        close(inFd);
        return false;
    }
    char buf[131072];
    ssize_t n = 0;
    bool ok = true;
    while ((n = read(inFd, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(outFd, buf + off, static_cast<size_t>(n - off));
            if (w <= 0) { ok = false; break; }
            off += w;
        }
        if (!ok) break;
    }
    close(outFd);
    close(inFd);
    return ok;
}

bool CopyTreeRecursive(const std::string& src, const std::string& dst) {
    struct stat st = {};
    if (lstat(src.c_str(), &st) != 0) return false;
    if (S_ISLNK(st.st_mode)) {
        char linkBuf[4096];
        ssize_t ln = readlink(src.c_str(), linkBuf, sizeof(linkBuf) - 1);
        if (ln >= 0) {
            linkBuf[ln] = '\0';
            unlink(dst.c_str());
            symlink(linkBuf, dst.c_str());
        }
        return true;
    }
    if (S_ISREG(st.st_mode)) {
        return CopyFileRaw(src, dst, st.st_mode);
    }
    if (S_ISDIR(st.st_mode)) {
        if (!MkdirPLocal(dst)) return false;
        DIR* d = opendir(src.c_str());
        if (!d) return false;
        while (struct dirent* e = readdir(d)) {
            if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
            CopyTreeRecursive(src + "/" + e->d_name, dst + "/" + e->d_name);
        }
        closedir(d);
        return true;
    }
    return true;
}

int RunTarCmd(const std::vector<std::string>& args) {
    const char* tarBin = (access("/usr/bin/tar", X_OK) == 0) ? "/usr/bin/tar"
                       : (access("/bin/tar", X_OK) == 0 ? "/bin/tar" : "/system/bin/tar");
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        std::vector<char*> cargs;
        cargs.push_back(const_cast<char*>(tarBin));
        for (const auto& a : args) cargs.push_back(const_cast<char*>(a.c_str()));
        cargs.push_back(nullptr);
        int devNull = open("/dev/null", O_RDWR);
        if (devNull >= 0) {
            dup2(devNull, 0);
            dup2(devNull, 1);
            dup2(devNull, 2);
            if (devNull > 2) close(devNull);
        }
        execv(tarBin, cargs.data());
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

napi_value SetInstanceConfigNapi(napi_env env, napi_callback_info info) {
    size_t argc = 12;
    napi_value args[12] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string id = argc > 0 ? GetStringArg(env, args[0]) : "inst_0";
    std::string subdir = argc > 1 ? GetStringArg(env, args[1]) : "userdata14";
    int32_t dpi = argc > 2 ? GetInt32Arg(env, args[2], 0) : 0;
    bool audio = argc > 3 ? GetBoolArg(env, args[3], true) : true;
    bool root = argc > 4 ? GetBoolArg(env, args[4], true) : true;
    std::string brand = argc > 5 ? GetStringArg(env, args[5]) : "";
    std::string model = argc > 6 ? GetStringArg(env, args[6]) : "";
    int32_t adbPort = argc > 7 ? GetInt32Arg(env, args[7], 5555) : 5555;
    bool enableGms = argc > 8 ? GetBoolArg(env, args[8], false) : false;
    std::string gmsMode = argc > 9 ? GetStringArg(env, args[9]) : "";
    std::string baseImageId = argc > 10 ? GetStringArg(env, args[10]) : "";
    bool useSharedApps = argc > 11 ? GetBoolArg(env, args[11], true) : true;
    AndroidRuntime::Instance().SetInstanceConfig(
        id, subdir, dpi, audio, root, brand, model, adbPort, enableGms, gmsMode, baseImageId, useSharedApps);
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value ListRunningInstancesNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string tempDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string json = AndroidRuntime::ListRunningInstancesJson(tempDir);
    napi_value out = nullptr;
    napi_create_string_utf8(env, json.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

napi_value IsStopRequestedByCtrlNapi(napi_env env, napi_callback_info) {
    napi_value out = nullptr;
    napi_get_boolean(env, AndroidRuntime::Instance().StopRequestedByCtrl(), &out);
    return out;
}

struct SendInstanceCtrlWork {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    std::string tempDir;
    std::string instanceId;
    std::string cmd;
    int timeoutMs = 15000;
    std::string result;
};

napi_value SendInstanceCtrlAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value args[4] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* w = new SendInstanceCtrlWork();
    w->tempDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    w->instanceId = argc > 1 ? GetStringArg(env, args[1]) : "";
    w->cmd = argc > 2 ? GetStringArg(env, args[2]) : "";
    w->timeoutMs = argc > 3 ? GetInt32Arg(env, args[3], 15000) : 15000;

    napi_value promise = nullptr;
    napi_create_promise(env, &w->deferred, &promise);
    napi_value resName = nullptr;
    napi_create_string_utf8(env, "SendInstanceCtrlAsync", NAPI_AUTO_LENGTH, &resName);
    napi_create_async_work(
        env, nullptr, resName,
        [](napi_env, void* data) {
            auto* ww = static_cast<SendInstanceCtrlWork*>(data);
            ww->result = AndroidRuntime::SendInstanceCtrl(ww->tempDir, ww->instanceId, ww->cmd, ww->timeoutMs);
        },
        [](napi_env e, napi_status, void* data) {
            auto* ww = static_cast<SendInstanceCtrlWork*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(e, ww->result.c_str(), NAPI_AUTO_LENGTH, &val);
            napi_resolve_deferred(e, ww->deferred, val);
            napi_delete_async_work(e, ww->work);
            delete ww;
        },
        w, &w->work);
    napi_queue_async_work(env, w->work);
    return promise;
}

struct SharedAppAddWork {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    std::string filesDir;
    std::string srcPath;
    std::string hintLabel;
    std::string result;
};

napi_value AddSharedAppAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* w = new SharedAppAddWork();
    w->filesDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    w->srcPath = argc > 1 ? GetStringArg(env, args[1]) : "";
    w->hintLabel = argc > 2 ? GetStringArg(env, args[2]) : "";

    napi_value promise = nullptr;
    napi_create_promise(env, &w->deferred, &promise);
    napi_value resName = nullptr;
    napi_create_string_utf8(env, "AddSharedAppAsync", NAPI_AUTO_LENGTH, &resName);
    napi_create_async_work(
        env, nullptr, resName,
        [](napi_env, void* data) {
            auto* ww = static_cast<SharedAppAddWork*>(data);
            ww->result = SharedAppPool::AddFromPackageFile(ww->filesDir, ww->srcPath, ww->hintLabel);
        },
        [](napi_env e, napi_status, void* data) {
            auto* ww = static_cast<SharedAppAddWork*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(e, ww->result.c_str(), NAPI_AUTO_LENGTH, &val);
            napi_resolve_deferred(e, ww->deferred, val);
            napi_delete_async_work(e, ww->work);
            delete ww;
        },
        w, &w->work);
    napi_queue_async_work(env, w->work);
    return promise;
}

struct ShareFromInstWork {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    std::string filesDir;
    std::string dataSubdir;
    std::string pkg;
    std::string hintLabel;
    std::string result;
};

napi_value ShareInstanceAppAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value args[4] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* w = new ShareFromInstWork();
    w->filesDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    w->dataSubdir = argc > 1 ? GetStringArg(env, args[1]) : "";
    w->pkg = argc > 2 ? GetStringArg(env, args[2]) : "";
    w->hintLabel = argc > 3 ? GetStringArg(env, args[3]) : "";

    napi_value promise = nullptr;
    napi_create_promise(env, &w->deferred, &promise);
    napi_value resName = nullptr;
    napi_create_string_utf8(env, "ShareInstanceAppAsync", NAPI_AUTO_LENGTH, &resName);
    napi_create_async_work(
        env, nullptr, resName,
        [](napi_env, void* data) {
            auto* ww = static_cast<ShareFromInstWork*>(data);
            ww->result = SharedAppPool::ShareFromInstance(ww->filesDir, ww->dataSubdir, ww->pkg, ww->hintLabel);
        },
        [](napi_env e, napi_status, void* data) {
            auto* ww = static_cast<ShareFromInstWork*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(e, ww->result.c_str(), NAPI_AUTO_LENGTH, &val);
            napi_resolve_deferred(e, ww->deferred, val);
            napi_delete_async_work(e, ww->work);
            delete ww;
        },
        w, &w->work);
    napi_queue_async_work(env, w->work);
    return promise;
}

napi_value RemoveSharedAppNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string filesDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string pkg = argc > 1 ? GetStringArg(env, args[1]) : "";
    std::string r = SharedAppPool::Remove(filesDir, pkg);
    napi_value out = nullptr;
    napi_create_string_utf8(env, r.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

napi_value ListSharedAppsNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string filesDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string r = SharedAppPool::ListJson(filesDir);
    napi_value out = nullptr;
    napi_create_string_utf8(env, r.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

napi_value ListInstanceUserAppsNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string filesDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string dataSubdir = argc > 1 ? GetStringArg(env, args[1]) : "";
    std::string r = SharedAppPool::ListInstanceUserAppsJson(filesDir, dataSubdir);
    napi_value out = nullptr;
    napi_create_string_utf8(env, r.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

napi_value GetSharedPkgDirNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string filesDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string pkg = argc > 1 ? GetStringArg(env, args[1]) : "";
    std::string r = SharedAppPool::GetSharedPkgDir(filesDir, pkg);
    napi_value out = nullptr;
    napi_create_string_utf8(env, r.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

napi_value GetActiveInstanceIdNapi(napi_env env, napi_callback_info) {
    std::string id = AndroidRuntime::Instance().ActiveInstanceId();
    napi_value out = nullptr;
    napi_create_string_utf8(env, id.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

napi_value GetInstanceDiskMbNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string baseDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string subdir = argc > 1 ? GetStringArg(env, args[1]) : "";
    double mb = 0.0;
    if (!baseDir.empty() && IsSafeSubdir(subdir)) {
        uint64_t bytes = SumDirBytes(baseDir + "/" + subdir);
        mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
    }
    napi_value out = nullptr;
    napi_create_double(env, mb, &out);
    return out;
}

struct DiskMbAsyncCtx {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    std::string targetPath;
    bool isClean = false;
    std::string subdir;
    double resultMb = 0.0;
};

napi_value GetInstanceDiskMbAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string baseDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string subdir = argc > 1 ? GetStringArg(env, args[1]) : "";
    auto* ctx = new DiskMbAsyncCtx();
    if (!baseDir.empty() && IsSafeSubdir(subdir)) {
        ctx->targetPath = baseDir + "/" + subdir;
    }
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value name = nullptr;
    napi_create_string_utf8(env, "svbox_disk_mb_async", NAPI_AUTO_LENGTH, &name);
    napi_create_async_work(
        env, nullptr, name,
        [](napi_env, void* data) {
            auto* c = static_cast<DiskMbAsyncCtx*>(data);
            if (!c->targetPath.empty()) {
                uint64_t bytes = SumDirBytes(c->targetPath);
                c->resultMb = static_cast<double>(bytes) / (1024.0 * 1024.0);
            }
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<DiskMbAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_create_double(env, c->resultMb, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value CleanInstanceCacheAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string baseDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string subdir = argc > 1 ? GetStringArg(env, args[1]) : "";
    auto* ctx = new DiskMbAsyncCtx();
    ctx->isClean = true;
    ctx->subdir = subdir;
    if (!baseDir.empty() && IsSafeSubdir(subdir)) {
        ctx->targetPath = baseDir + "/" + subdir;
    }
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value name = nullptr;
    napi_create_string_utf8(env, "svbox_clean_cache_async", NAPI_AUTO_LENGTH, &name);
    napi_create_async_work(
        env, nullptr, name,
        [](napi_env, void* data) {
            auto* c = static_cast<DiskMbAsyncCtx*>(data);
            if (c->targetPath.empty()) return;
            auto& rt = AndroidRuntime::Instance();
            if (rt.IsRunning() && rt.DataSubdir() == c->subdir) {
                c->resultMb = -1.0;
                return;
            }
            uint64_t freed = 0;
            freed += RemoveTreeBytes(c->targetPath + "/data/tombstones", true);
            freed += RemoveTreeBytes(c->targetPath + "/data/anr", true);
            freed += RemoveTreeBytes(c->targetPath + "/data/system/dropbox", true);
            DIR* d = opendir((c->targetPath + "/data/data").c_str());
            if (d) {
                while (struct dirent* e = readdir(d)) {
                    if (e->d_name[0] == '.') continue;
                    std::string pkgDir = c->targetPath + "/data/data/" + e->d_name;
                    freed += RemoveTreeBytes(pkgDir + "/cache", true);
                    freed += RemoveTreeBytes(pkgDir + "/code_cache", true);
                }
                closedir(d);
            }
            c->resultMb = static_cast<double>(freed) / (1024.0 * 1024.0);
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<DiskMbAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_create_double(env, c->resultMb, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value CleanInstanceCacheNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string baseDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string subdir = argc > 1 ? GetStringArg(env, args[1]) : "";
    double freedMb = 0.0;
    if (!baseDir.empty() && IsSafeSubdir(subdir)) {
        auto& rt = AndroidRuntime::Instance();
        if (rt.IsRunning() && rt.DataSubdir() == subdir) {
            napi_value out = nullptr;
            napi_create_double(env, -1.0, &out);
            return out;
        }
        std::string root = baseDir + "/" + subdir;
        uint64_t freed = 0;
        freed += RemoveTreeBytes(root + "/data/tombstones", true);
        freed += RemoveTreeBytes(root + "/data/anr", true);
        freed += RemoveTreeBytes(root + "/data/system/dropbox", true);
        // Clean per-app cache & code_cache dirs under /data/data (preserve /data/cache system dir)
        DIR* d = opendir((root + "/data/data").c_str());
        if (d) {
            while (struct dirent* e = readdir(d)) {
                if (e->d_name[0] == '.') continue;
                std::string pkgDir = root + "/data/data/" + e->d_name;
                freed += RemoveTreeBytes(pkgDir + "/cache", true);
                freed += RemoveTreeBytes(pkgDir + "/code_cache", true);
            }
            closedir(d);
        }
        freedMb = static_cast<double>(freed) / (1024.0 * 1024.0);
    }
    napi_value out = nullptr;
    napi_create_double(env, freedMb, &out);
    return out;
}

napi_value DeleteInstanceDataNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string baseDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string subdir = argc > 1 ? GetStringArg(env, args[1]) : "";
    bool ok = false;
    if (!baseDir.empty() && IsSafeSubdir(subdir)) {
        auto& rt = AndroidRuntime::Instance();
        if (!rt.IsRunning() || rt.DataSubdir() != subdir) {
            RemoveTreeBytes(baseDir + "/" + subdir, false);
            ok = true;
        }
    }
    napi_value out = nullptr;
    napi_get_boolean(env, ok, &out);
    return out;
}

struct CloneAsyncCtx {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    std::string srcPath;
    std::string dstPath;
    bool ok = false;
};

void CloneAsyncExec(napi_env, void* data) {
    auto* ctx = static_cast<CloneAsyncCtx*>(data);
    struct stat st = {};
    if (stat(ctx->srcPath.c_str(), &st) != 0) {
        // Source hasn't been booted yet — just create empty dir
        ctx->ok = MkdirPLocal(ctx->dstPath);
    } else {
        ctx->ok = CopyTreeRecursive(ctx->srcPath, ctx->dstPath);
    }
}

void CloneAsyncDone(napi_env env, napi_status, void* data) {
    auto* ctx = static_cast<CloneAsyncCtx*>(data);
    napi_value v = nullptr;
    napi_get_boolean(env, ctx->ok, &v);
    napi_resolve_deferred(env, ctx->deferred, v);
    napi_delete_async_work(env, ctx->work);
    delete ctx;
}

napi_value CloneInstanceAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string baseDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string srcSub = argc > 1 ? GetStringArg(env, args[1]) : "";
    std::string dstSub = argc > 2 ? GetStringArg(env, args[2]) : "";
    auto* ctx = new CloneAsyncCtx();
    if (!baseDir.empty() && IsSafeSubdir(srcSub) && IsSafeSubdir(dstSub)) {
        ctx->srcPath = baseDir + "/" + srcSub;
        ctx->dstPath = baseDir + "/" + dstSub;
    }
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value name = nullptr;
    napi_create_string_utf8(env, "svbox_clone_inst", NAPI_AUTO_LENGTH, &name);
    napi_create_async_work(env, nullptr, name, CloneAsyncExec, CloneAsyncDone, ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

struct BackupAsyncCtx {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    bool isRestore = false;
    bool compress = true;
    std::string baseDir;
    std::string subdir;
    std::string tarPath;
    std::string result;
};

void BackupAsyncExec(napi_env, void* data) {
    auto* ctx = static_cast<BackupAsyncCtx*>(data);
    if (ctx->baseDir.empty() || !IsSafeSubdir(ctx->subdir) || ctx->tarPath.empty()) {
        ctx->result = "ERR:参数无效";
        return;
    }
    if (!ctx->isRestore) {
        std::string fullDir = ctx->baseDir + "/" + ctx->subdir;
        struct stat st = {};
        if (stat(fullDir.c_str(), &st) != 0) {
            ctx->result = "ERR:该实例尚未初始化数据目录";
            return;
        }
        auto slash = ctx->tarPath.find_last_of('/');
        if (slash != std::string::npos) {
            MkdirPLocal(ctx->tarPath.substr(0, slash));
        }
        std::string flags = ctx->compress ? "-czf" : "-cf";
        int rc = RunTarCmd({ flags, ctx->tarPath, "-C", fullDir, "." });
        ctx->result = (rc == 0) ? ("OK:" + ctx->tarPath) : ("ERR:tar 退出码 " + std::to_string(rc));
    } else {
        struct stat st = {};
        if (stat(ctx->tarPath.c_str(), &st) != 0) {
            ctx->result = "ERR:备份文件不存在";
            return;
        }
        std::string fullDir = ctx->baseDir + "/" + ctx->subdir;
        RemoveTreeBytes(fullDir, false);
        MkdirPLocal(fullDir);
        bool isGz = (ctx->tarPath.size() >= 3 &&
                     ctx->tarPath.compare(ctx->tarPath.size() - 3, 3, ".gz") == 0);
        int rc = RunTarCmd({ isGz ? "-xzf" : "-xf", ctx->tarPath, "-C", fullDir });
        ctx->result = (rc == 0) ? "OK" : ("ERR:还原失败 (tar=" + std::to_string(rc) + ")");
    }
}

void BackupAsyncDone(napi_env env, napi_status, void* data) {
    auto* ctx = static_cast<BackupAsyncCtx*>(data);
    napi_value v = nullptr;
    napi_create_string_utf8(env, ctx->result.c_str(), NAPI_AUTO_LENGTH, &v);
    napi_resolve_deferred(env, ctx->deferred, v);
    napi_delete_async_work(env, ctx->work);
    delete ctx;
}

napi_value BackupInstanceAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value args[4] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new BackupAsyncCtx();
    ctx->isRestore = false;
    ctx->baseDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    ctx->subdir = argc > 1 ? GetStringArg(env, args[1]) : "";
    ctx->tarPath = argc > 2 ? GetStringArg(env, args[2]) : "";
    ctx->compress = argc > 3 ? GetBoolArg(env, args[3], true) : true;
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value name = nullptr;
    napi_create_string_utf8(env, "svbox_backup_inst", NAPI_AUTO_LENGTH, &name);
    napi_create_async_work(env, nullptr, name, BackupAsyncExec, BackupAsyncDone, ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value RestoreInstanceAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new BackupAsyncCtx();
    ctx->isRestore = true;
    ctx->baseDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    ctx->subdir = argc > 1 ? GetStringArg(env, args[1]) : "";
    ctx->tarPath = argc > 2 ? GetStringArg(env, args[2]) : "";
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value name = nullptr;
    napi_create_string_utf8(env, "svbox_restore_inst", NAPI_AUTO_LENGTH, &name);
    napi_create_async_work(env, nullptr, name, BackupAsyncExec, BackupAsyncDone, ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value ListBackupFilesNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string dir = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::vector<std::string> files;
    if (!dir.empty()) {
        DIR* d = opendir(dir.c_str());
        if (d) {
            while (struct dirent* e = readdir(d)) {
                if (e->d_name[0] == '.') continue;
                std::string fn(e->d_name);
                if (fn.find(".tar") != std::string::npos) {
                    files.push_back(fn);
                }
            }
            closedir(d);
            std::sort(files.begin(), files.end(), std::greater<std::string>());
        }
    }
    napi_value arr = nullptr;
    napi_create_array_with_length(env, files.size(), &arr);
    for (size_t i = 0; i < files.size(); ++i) {
        napi_value s = nullptr;
        napi_create_string_utf8(env, files[i].c_str(), NAPI_AUTO_LENGTH, &s);
        napi_set_element(env, arr, static_cast<uint32_t>(i), s);
    }
    return arr;
}

napi_value EnsureDirNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string dir = argc > 0 ? GetStringArg(env, args[0]) : "";
    bool ok = !dir.empty() && MkdirPLocal(dir);
    napi_value out = nullptr;
    napi_get_boolean(env, ok, &out);
    return out;
}

napi_value GetStatusNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    const bool includeTelemetry = (argc > 0) ? GetBoolArg(env, args[0], true) : true;

    napi_value obj = nullptr;
    napi_create_object(env, &obj);

    auto setBool = [&](const char* k, bool v) {
        napi_value nv = nullptr;
        napi_get_boolean(env, v, &nv);
        napi_set_named_property(env, obj, k, nv);
    };
    auto setI32 = [&](const char* k, int32_t v) {
        napi_value nv = nullptr;
        napi_create_int32(env, v, &nv);
        napi_set_named_property(env, obj, k, nv);
    };
    auto setI64 = [&](const char* k, int64_t v) {
        napi_value nv = nullptr;
        napi_create_int64(env, v, &nv);
        napi_set_named_property(env, obj, k, nv);
    };
    auto setDouble = [&](const char* k, double v) {
        napi_value nv = nullptr;
        napi_create_double(env, v, &nv);
        napi_set_named_property(env, obj, k, nv);
    };
    auto setStr = [&](const char* k, const std::string& v) {
        napi_value nv = nullptr;
        napi_create_string_utf8(env, v.c_str(), NAPI_AUTO_LENGTH, &nv);
        napi_set_named_property(env, obj, k, nv);
    };

    auto& rt = AndroidRuntime::Instance();
    auto& hwc = HwcRenderer::Instance();
    auto& gfx = GfxstreamBridge::Instance();
    auto& inp = InputBridge::Instance();
    auto& aud = AudioBridge::Instance();
    rt.MaybeReassertForegroundAffinityAsync();
    auto tel = rt.GetTelemetry(includeTelemetry);
    auto topo = SchedQos::GetCoreTopology();
    const bool useGfx = rt.UseGfxstream();

    setBool("running", rt.IsRunning());
    setStr("executionMode", rt.ExecutionMode());
    setStr("executionTier", rt.ExecutionTierId());
    setStr("executionTierLabel", rt.ExecutionTierLabel());
    setStr("executionTierDetail", rt.ExecutionTierDetail());
    setBool("fortAvailable", rt.IsFortAvailable());
    setBool("shieldLocked", rt.IsShieldLocked());
    setBool("paused", rt.IsPaused());
    setBool("connected", useGfx ? gfx.IsConnected() : hwc.IsConnected());
    setBool("wmAgentReady", rt.IsWmAgentReady());
    setBool("gmsAvailable", rt.IsGmsAvailable());
    setBool("microgAvailable", rt.IsMicrogAvailable());
    setBool("gmsEnabled", rt.IsGmsEnabled());
    setStr("gmsMode", rt.GmsMode());
    setBool("vsyncActive", useGfx ? gfx.IsActive() : hwc.UsingNativeVsync());
    setBool("inputReady", inp.HasTouchClient() || inp.HasKbdClient());
    setBool("gamepadReady", inp.HasGamepadClient());
    setBool("gameControllerKit", inp.GameControllerKitActive());
    setI64("usbTransfers", static_cast<int64_t>(UsbBridge::Instance().UsbTransfers()));
    setBool("audioActive", aud.IsActive());
    setI64("frames", static_cast<int64_t>(useGfx ? gfx.FrameCount() : hwc.FrameCount()));
    setI32("width", useGfx ? gfx.FrameWidth() : hwc.FrameWidth());
    setI32("height", useGfx ? gfx.FrameHeight() : hwc.FrameHeight());
    setI32("displayRotation", rt.Display0Rotation());
    setI32("fps", useGfx ? gfx.Fps() : hwc.Fps());
    setI32("refreshRate", rt.RefreshRate());
    setDouble("cpuPercent", tel.systemCpuPercent);
    setI32("memMb", static_cast<int32_t>(tel.containerRssMb));
    setI32("hostMemMb", static_cast<int32_t>(tel.hostNativeRssMb));
    setI32("gfxMemMb", static_cast<int32_t>(tel.graphicsMemMb));
    setI32("memLimitMb", static_cast<int32_t>(rt.MemLimitMb()));
    setI32("activeProcs", static_cast<int32_t>(tel.activeProcs));
    setI32("hostCpuCores", topo.totalCores);
    setStr("profile", rt.Profile());
    setStr("gpuMode", rt.GpuMode());
    setStr("syscallMode", rt.SyscallMode());
    setStr("arm32TranslatorMode", rt.Arm32TranslatorMode());
    setStr("arm32TranslatorActive", rt.ActiveArm32Translator());
    setStr("gpuRenderer", useGfx ? gfx.RendererName() : "SwiftShader (CPU)");
    setStr("cpuset", rt.ActiveCpuset());
    setStr("topology", topo.summary);
    setStr("statusText", rt.StatusText());
    setStr("activeInstanceId", rt.ActiveInstanceId());
    setStr("shareDir", rt.ShareHostDir());
    return obj;
}

struct InstallApkAsyncCtx {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    std::string guestApkPath;
    std::string result;
};

napi_value InstallLocalApkAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new InstallApkAsyncCtx();
    ctx->guestApkPath = argc > 0 ? GetStringArg(env, args[0]) : "";

    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value resName = nullptr;
    napi_create_string_utf8(env, "svbox_install_apk", NAPI_AUTO_LENGTH, &resName);
    napi_create_async_work(
        env, nullptr, resName,
        [](napi_env, void* data) {
            auto* c = static_cast<InstallApkAsyncCtx*>(data);
            c->result = AndroidRuntime::Instance().InstallApkSync(c->guestApkPath);
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<InstallApkAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(env, c->result.c_str(), NAPI_AUTO_LENGTH, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value GetImeStateNapi(napi_env env, napi_callback_info) {
    auto st = AndroidRuntime::Instance().GetImeState();
    float tapX = -1.0f, tapY = -1.0f;
    InputBridge::Instance().GetLastPointerPos(st.slot, tapX, tapY);
    napi_value obj = nullptr;
    napi_create_object(env, &obj);
    auto setI32 = [&](const char* k, int32_t v) {
        napi_value nv = nullptr;
        napi_create_int32(env, v, &nv);
        napi_set_named_property(env, obj, k, nv);
    };
    auto setI64 = [&](const char* k, int64_t v) {
        napi_value nv = nullptr;
        napi_create_int64(env, v, &nv);
        napi_set_named_property(env, obj, k, nv);
    };
    auto setBool = [&](const char* k, bool v) {
        napi_value nv = nullptr;
        napi_get_boolean(env, v, &nv);
        napi_set_named_property(env, obj, k, nv);
    };
    auto setStr = [&](const char* k, const std::string& v) {
        napi_value nv = nullptr;
        napi_create_string_utf8(env, v.c_str(), NAPI_AUTO_LENGTH, &nv);
        napi_set_named_property(env, obj, k, nv);
    };
    setI64("seq", static_cast<int64_t>(st.seq));
    setBool("active", st.active);
    setI32("slot", st.slot);
    setI32("inputType", st.inputType);
    setI32("imeOptions", st.imeOptions);
    setI32("showView", st.showView);
    setI64("cursorSeq", static_cast<int64_t>(st.cursorSeq));
    setI32("cursorSlot", st.cursorSlot);
    setI32("cursorX", st.cursorX);
    setI32("cursorY", st.cursorY);
    setI32("cursorH", st.cursorH);
    setI32("lastTapX", static_cast<int32_t>(tapX));
    setI32("lastTapY", static_cast<int32_t>(tapY));
    setStr("pkg", st.pkg);
    return obj;
}

napi_value SetHostImeActiveNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t slot = argc > 0 ? GetInt32Arg(env, args[0], 0) : 0;
    bool active = argc > 1 ? GetBoolArg(env, args[1], false) : false;
    InputBridge::Instance().SetHostImeActive(slot, active);
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value SetDisplay0RotationNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t rot = argc > 0 ? GetInt32Arg(env, args[0], 0) : 0;
    InputBridge::Instance().SetDisplay0Rotation(rot);
    napi_value out = nullptr;
    napi_get_boolean(env, true, &out);
    return out;
}

napi_value GetGsfAndroidIdNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string filesDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string dataSubdir = argc > 1 ? GetStringArg(env, args[1]) : "";
    std::string gsfId = AndroidRuntime::Instance().GetGsfAndroidId(filesDir, dataSubdir);
    napi_value out = nullptr;
    napi_create_string_utf8(env, gsfId.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

struct ResetGmsAsyncCtx {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    std::string result;
};

napi_value ResetGmsPlayCacheAsyncNapi(napi_env env, napi_callback_info /*info*/) {
    napi_value promise = nullptr;
    auto* ctx = new ResetGmsAsyncCtx();
    if (napi_create_promise(env, &ctx->deferred, &promise) != napi_ok) {
        delete ctx;
        return nullptr;
    }
    napi_value workName = nullptr;
    napi_create_string_utf8(env, "ResetGmsPlayCacheAsync", NAPI_AUTO_LENGTH, &workName);
    napi_create_async_work(
        env, nullptr, workName,
        [](napi_env /*env*/, void* data) {
            auto* c = static_cast<ResetGmsAsyncCtx*>(data);
            c->result = AndroidRuntime::Instance().ResetGmsPlayCacheSync();
        },
        [](napi_env env, napi_status /*status*/, void* data) {
            auto* c = static_cast<ResetGmsAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(env, c->result.c_str(), NAPI_AUTO_LENGTH, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

struct GsfIdAsyncCtx {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    bool isImport = false;
    std::string filesDir;
    std::string dataSubdir;
    std::string tarPath;
    std::string result;
};

napi_value ExportGsfIdentityAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new GsfIdAsyncCtx();
    ctx->isImport = false;
    ctx->filesDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    ctx->dataSubdir = argc > 1 ? GetStringArg(env, args[1]) : "";
    ctx->tarPath = argc > 2 ? GetStringArg(env, args[2]) : "";
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value name = nullptr;
    napi_create_string_utf8(env, "svbox_export_gsf", NAPI_AUTO_LENGTH, &name);
    napi_create_async_work(
        env, nullptr, name,
        [](napi_env, void* data) {
            auto* c = static_cast<GsfIdAsyncCtx*>(data);
            c->result = AndroidRuntime::Instance().ExportGsfIdentitySync(c->filesDir, c->dataSubdir, c->tarPath);
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<GsfIdAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(env, c->result.c_str(), NAPI_AUTO_LENGTH, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value ImportGsfIdentityAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new GsfIdAsyncCtx();
    ctx->isImport = true;
    ctx->filesDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    ctx->dataSubdir = argc > 1 ? GetStringArg(env, args[1]) : "";
    ctx->tarPath = argc > 2 ? GetStringArg(env, args[2]) : "";
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value name = nullptr;
    napi_create_string_utf8(env, "svbox_import_gsf", NAPI_AUTO_LENGTH, &name);
    napi_create_async_work(
        env, nullptr, name,
        [](napi_env, void* data) {
            auto* c = static_cast<GsfIdAsyncCtx*>(data);
            c->result = AndroidRuntime::Instance().ImportGsfIdentitySync(c->filesDir, c->dataSubdir, c->tarPath);
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<GsfIdAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(env, c->result.c_str(), NAPI_AUTO_LENGTH, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value ListGsfBackupFilesNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string dir = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::vector<std::string> files;
    if (!dir.empty()) {
        DIR* d = opendir(dir.c_str());
        if (d) {
            while (struct dirent* e = readdir(d)) {
                if (e->d_name[0] == '.') continue;
                std::string fn(e->d_name);
                if (fn.rfind("gsf_id_", 0) == 0 && fn.find(".tar") != std::string::npos) {
                    files.push_back(fn);
                }
            }
            closedir(d);
            std::sort(files.begin(), files.end(), std::greater<std::string>());
        }
    }
    napi_value arr = nullptr;
    napi_create_array_with_length(env, files.size(), &arr);
    for (size_t i = 0; i < files.size(); ++i) {
        napi_value s = nullptr;
        napi_create_string_utf8(env, files[i].c_str(), NAPI_AUTO_LENGTH, &s);
        napi_set_element(env, arr, static_cast<uint32_t>(i), s);
    }
    return arr;
}

napi_value GetPathSizeMbAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new DiskMbAsyncCtx();
    ctx->targetPath = argc > 0 ? GetStringArg(env, args[0]) : "";
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value name = nullptr;
    napi_create_string_utf8(env, "svbox_path_size_mb", NAPI_AUTO_LENGTH, &name);
    napi_create_async_work(
        env, nullptr, name,
        [](napi_env, void* data) {
            auto* c = static_cast<DiskMbAsyncCtx*>(data);
            if (!c->targetPath.empty() && c->targetPath.find("..") == std::string::npos) {
                uint64_t bytes = SumDirBytes(c->targetPath);
                c->resultMb = static_cast<double>(bytes) / (1024.0 * 1024.0);
            }
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<DiskMbAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_create_double(env, c->resultMb, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

struct DeletePathAsyncCtx {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    std::string targetPath;
    bool ok = false;
};

static bool IsManagedDeletablePath(const std::string& p) {
    if (p.empty() || p[0] != '/' || p.find("..") != std::string::npos) return false;
    if (p.find("/rootfs14") != std::string::npos) return false;
    if (p.find("/image_cache/") != std::string::npos) return true;
    if (p.find("/images/") != std::string::npos) return true;
    if (p.find("/gms_cache/") != std::string::npos) return true;
    if (p.size() >= 12 && p.compare(p.size() - 12, 12, "/gms_layer14") == 0) return true;
    if (p.size() >= 15 && p.compare(p.size() - 15, 15, "/microg_layer14") == 0) return true;
    auto slash = p.find_last_of('/');
    if (slash != std::string::npos) {
        std::string fn = p.substr(slash + 1);
        if (fn.rfind("gsf_id_", 0) == 0 && fn.find(".tar") != std::string::npos) return true;
    }
    return false;
}

napi_value DeleteManagedPathAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new DeletePathAsyncCtx();
    ctx->targetPath = argc > 0 ? GetStringArg(env, args[0]) : "";
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value name = nullptr;
    napi_create_string_utf8(env, "svbox_delete_managed_path", NAPI_AUTO_LENGTH, &name);
    napi_create_async_work(
        env, nullptr, name,
        [](napi_env, void* data) {
            auto* c = static_cast<DeletePathAsyncCtx*>(data);
            if (!IsManagedDeletablePath(c->targetPath)) {
                c->ok = false;
                return;
            }
            struct stat st = {};
            if (lstat(c->targetPath.c_str(), &st) != 0) {
                c->ok = true;
                return;
            }
            RemoveTreeBytes(c->targetPath, false);
            c->ok = (lstat(c->targetPath.c_str(), &st) != 0);
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<DeletePathAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_get_boolean(env, c->ok, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

struct AssembleGmsAsyncCtx {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    std::string stagingDir;
    std::string outDir;
    std::string result;
};

napi_value AssembleGmsLayerAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new AssembleGmsAsyncCtx();
    ctx->stagingDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    ctx->outDir = argc > 1 ? GetStringArg(env, args[1]) : "";
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value name = nullptr;
    napi_create_string_utf8(env, "svbox_assemble_gms", NAPI_AUTO_LENGTH, &name);
    napi_create_async_work(
        env, nullptr, name,
        [](napi_env, void* data) {
            auto* c = static_cast<AssembleGmsAsyncCtx*>(data);
            c->result = AndroidRuntime::Instance().AssembleGmsLayerSync(c->stagingDir, c->outDir);
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<AssembleGmsAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(env, c->result.c_str(), NAPI_AUTO_LENGTH, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

struct ExtractArchiveAsyncCtx {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    std::string archivePath;
    std::string outDir;
    bool isTarGz = false;
    std::string result;
};

static napi_value ExtractArchiveAsyncCommon(napi_env env, napi_callback_info info, bool isTarGz) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new ExtractArchiveAsyncCtx();
    ctx->archivePath = argc > 0 ? GetStringArg(env, args[0]) : "";
    ctx->outDir = argc > 1 ? GetStringArg(env, args[1]) : "";
    ctx->isTarGz = isTarGz;
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value name = nullptr;
    napi_create_string_utf8(env, isTarGz ? "svbox_extract_targz" : "svbox_extract_zip64",
                            NAPI_AUTO_LENGTH, &name);
    napi_create_async_work(
        env, nullptr, name,
        [](napi_env, void* data) {
            auto* c = static_cast<ExtractArchiveAsyncCtx*>(data);
            c->result = c->isTarGz
                ? AndroidRuntime::Instance().ExtractTarGzSync(c->archivePath, c->outDir)
                : AndroidRuntime::Instance().ExtractZip64Sync(c->archivePath, c->outDir);
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<ExtractArchiveAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(env, c->result.c_str(), NAPI_AUTO_LENGTH, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value ExtractZip64AsyncNapi(napi_env env, napi_callback_info info) {
    return ExtractArchiveAsyncCommon(env, info, false);
}

napi_value ExtractTarGzAsyncNapi(napi_env env, napi_callback_info info) {
    return ExtractArchiveAsyncCommon(env, info, true);
}

napi_value GetArm32TranslatorInfoNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string filesDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    auto st = AndroidRuntime::Instance().GetArm32TranslatorInfo(filesDir);

    napi_value obj = nullptr;
    napi_create_object(env, &obj);
    auto setBool = [&](const char* k, bool v) {
        napi_value nv = nullptr;
        napi_get_boolean(env, v, &nv);
        napi_set_named_property(env, obj, k, nv);
    };
    auto setI64 = [&](const char* k, int64_t v) {
        napi_value nv = nullptr;
        napi_create_int64(env, v, &nv);
        napi_set_named_property(env, obj, k, nv);
    };
    auto setStr = [&](const char* k, const std::string& v) {
        napi_value nv = nullptr;
        napi_create_string_utf8(env, v.c_str(), NAPI_AUTO_LENGTH, &nv);
        napi_set_named_property(env, obj, k, nv);
    };
    setBool("installed", st.installed);
    setStr("kind", st.kind);
    setStr("name", st.name);
    setStr("version", st.version);
    setStr("license", st.license);
    setStr("path", st.path);
    setI64("sizeBytes", st.sizeBytes);
    setStr("sha256Short", st.sha256Short);
    setBool("builtinQemuReady", st.builtinQemuReady);
    return obj;
}

struct TranslatorOpAsyncCtx {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    std::string filesDir;
    std::string srcPath;
    std::string preferredName;
    bool removeMode = false;
    std::string result;
};

napi_value InstallArm32TranslatorAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new TranslatorOpAsyncCtx();
    ctx->filesDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    ctx->srcPath = argc > 1 ? GetStringArg(env, args[1]) : "";
    ctx->preferredName = argc > 2 ? GetStringArg(env, args[2]) : "auto";
    ctx->removeMode = false;

    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value name = nullptr;
    napi_create_string_utf8(env, "svbox_install_translator", NAPI_AUTO_LENGTH, &name);
    napi_create_async_work(
        env, nullptr, name,
        [](napi_env, void* data) {
            auto* c = static_cast<TranslatorOpAsyncCtx*>(data);
            c->result = AndroidRuntime::Instance().InstallArm32TranslatorSync(
                c->filesDir, c->srcPath, c->preferredName);
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<TranslatorOpAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(env, c->result.c_str(), NAPI_AUTO_LENGTH, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value RemoveArm32TranslatorAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new TranslatorOpAsyncCtx();
    ctx->filesDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    ctx->removeMode = true;

    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value name = nullptr;
    napi_create_string_utf8(env, "svbox_remove_translator", NAPI_AUTO_LENGTH, &name);
    napi_create_async_work(
        env, nullptr, name,
        [](napi_env, void* data) {
            auto* c = static_cast<TranslatorOpAsyncCtx*>(data);
            c->result = AndroidRuntime::Instance().RemoveArm32TranslatorSync(c->filesDir);
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<TranslatorOpAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(env, c->result.c_str(), NAPI_AUTO_LENGTH, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

struct DecompressXzAsyncCtx {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    std::vector<uint8_t> input;
    std::vector<uint8_t> output;
    std::string err;
    bool ok = false;
};

napi_value DecompressXzAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new DecompressXzAsyncCtx();
    if (argc > 0) {
        bool isAb = false;
        napi_is_arraybuffer(env, args[0], &isAb);
        if (isAb) {
            void* ptr = nullptr;
            size_t len = 0;
            if (napi_get_arraybuffer_info(env, args[0], &ptr, &len) == napi_ok && ptr && len > 0) {
                ctx->input.assign(static_cast<uint8_t*>(ptr), static_cast<uint8_t*>(ptr) + len);
            }
        } else {
            bool isTa = false;
            napi_is_typedarray(env, args[0], &isTa);
            if (isTa) {
                napi_typedarray_type ttype;
                size_t len = 0, byteOff = 0;
                void* ptr = nullptr;
                napi_value ab = nullptr;
                if (napi_get_typedarray_info(env, args[0], &ttype, &len, &ptr, &ab, &byteOff) == napi_ok && ptr && len > 0) {
                    ctx->input.assign(static_cast<uint8_t*>(ptr), static_cast<uint8_t*>(ptr) + len);
                }
            }
        }
    }

    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value name = nullptr;
    napi_create_string_utf8(env, "svbox_decompress_xz", NAPI_AUTO_LENGTH, &name);
    napi_create_async_work(
        env, nullptr, name,
        [](napi_env, void* data) {
            auto* c = static_cast<DecompressXzAsyncCtx*>(data);
            if (c->input.empty()) {
                c->ok = false;
                c->err = "Empty XZ input buffer";
                return;
            }
            c->ok = svbox::DecompressXz(c->input.data(), c->input.size(), c->output, c->err);
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<DecompressXzAsyncCtx*>(data);
            if (c->ok) {
                void* dst = nullptr;
                napi_value ab = nullptr;
                napi_create_arraybuffer(env, c->output.size(), &dst, &ab);
                if (dst && !c->output.empty()) {
                    std::memcpy(dst, c->output.data(), c->output.size());
                }
                napi_resolve_deferred(env, c->deferred, ab);
            } else {
                napi_value msg = nullptr;
                napi_value errObj = nullptr;
                napi_create_string_utf8(env, c->err.c_str(), NAPI_AUTO_LENGTH, &msg);
                napi_create_error(env, nullptr, msg, &errObj);
                napi_reject_deferred(env, c->deferred, errObj);
            }
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value GetHostCapabilityNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string filesDir = argc > 0 ? GetStringArg(env, args[0]) : "";
    SchedQos::HostCapability cap = SchedQos::ProbeHostCapability(filesDir);
    napi_value obj = nullptr;
    napi_create_object(env, &obj);
    auto setI32 = [&](const char* k, int32_t v) {
        napi_value nv = nullptr;
        napi_create_int32(env, v, &nv);
        napi_set_named_property(env, obj, k, nv);
    };
    auto setU32 = [&](const char* k, uint32_t v) {
        napi_value nv = nullptr;
        napi_create_uint32(env, v, &nv);
        napi_set_named_property(env, obj, k, nv);
    };
    auto setBool = [&](const char* k, bool v) {
        napi_value nv = nullptr;
        napi_get_boolean(env, v, &nv);
        napi_set_named_property(env, obj, k, nv);
    };
    auto setStr = [&](const char* k, const std::string& v) {
        napi_value nv = nullptr;
        napi_create_string_utf8(env, v.c_str(), NAPI_AUTO_LENGTH, &nv);
        napi_set_named_property(env, obj, k, nv);
    };
    setI32("totalCores", cap.totalCores);
    setI32("bigCores", cap.bigCores);
    setI32("mediumCores", cap.mediumCores);
    setI32("littleCores", cap.littleCores);
    setI32("maxGuestCores", cap.maxGuestCores);
    setU32("memTotalMb", cap.memTotalMb);
    setU32("memAvailableMb", cap.memAvailableMb);
    setU32("safeMemBudgetMb", cap.safeMemBudgetMb);
    {
        auto ti = svbox_phone::DetectExecutionTier(true);
        setStr("executionMode", ti.requestedMode);
        setStr("executionTier", ti.id);
        setStr("executionTierLabel", ti.label);
        setStr("executionTierDetail", ti.detail);
        setBool("wasmCacheEnabled", ti.wasmCacheEnabled);
        setBool("tier1HwAvailable", ti.tier1HwAvailable);
        setBool("wcmAvailable", ti.wcmAvailable);
        setBool("tier2HwAvailable", ti.fortAvailable);
        setBool("phoneTargetBuild", ti.phoneTargetBuild);
    }
    setU32("maxSingleInstanceMemMb", cap.maxSingleInstanceMemMb);
    setU32("freeDiskMb", cap.freeDiskMb);
    setBool("vulkanSupported", cap.vulkanSupported);
    setBool("allowNativeResolution", cap.allowNativeResolution);
    setStr("perfTier", cap.perfTier);
    return obj;
}

// ==================== HEADLESS DAEMON MANAGER NAPI ====================

std::string GetObjStrProp(napi_env env, napi_value obj, const char* key, const std::string& def = "") {
    napi_value val = nullptr;
    if (napi_get_named_property(env, obj, key, &val) != napi_ok || !val) return def;
    napi_valuetype vt = napi_undefined;
    if (napi_typeof(env, val, &vt) != napi_ok || vt != napi_string) return def;
    return GetStringArg(env, val);
}

int32_t GetObjIntProp(napi_env env, napi_value obj, const char* key, int32_t def = 0) {
    napi_value val = nullptr;
    if (napi_get_named_property(env, obj, key, &val) != napi_ok || !val) return def;
    return GetInt32Arg(env, val, def);
}

bool GetObjBoolProp(napi_env env, napi_value obj, const char* key, bool def = false) {
    napi_value val = nullptr;
    if (napi_get_named_property(env, obj, key, &val) != napi_ok || !val) return def;
    return GetBoolArg(env, val, def);
}

struct DaemonStartCtx {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    svbox_daemon::StartConfig cfg;
    std::string result;
};

napi_value DaemonStartAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new DaemonStartCtx();
    if (argc >= 1 && args[0]) {
        napi_value o = args[0];
        ctx->cfg.instanceId = GetObjStrProp(env, o, "instanceId", "inst_0");
        ctx->cfg.dataSubdir = GetObjStrProp(env, o, "dataSubdir", "userdata14");
        ctx->cfg.dpi = GetObjIntProp(env, o, "dpi", 0);
        ctx->cfg.enableAudio = GetObjBoolProp(env, o, "enableAudio", true);
        ctx->cfg.enableRoot = GetObjBoolProp(env, o, "enableRoot", true);
        ctx->cfg.deviceBrand = GetObjStrProp(env, o, "deviceBrand", "");
        ctx->cfg.deviceModel = GetObjStrProp(env, o, "deviceModel", "");
        ctx->cfg.adbPort = GetObjIntProp(env, o, "adbPort", 0);
        ctx->cfg.enableGms = GetObjBoolProp(env, o, "enableGms", false);
        ctx->cfg.gmsMode = GetObjStrProp(env, o, "gmsMode", "");
        ctx->cfg.baseImageId = GetObjStrProp(env, o, "baseImageId", "redroid14");
        ctx->cfg.useSharedApps = GetObjBoolProp(env, o, "useSharedApps", true);
        ctx->cfg.profile = GetObjStrProp(env, o, "profile", "balanced");
        ctx->cfg.customCpuset = GetObjStrProp(env, o, "customCpuset", "");
        ctx->cfg.memLimitMb = static_cast<uint32_t>(std::max<int32_t>(0, GetObjIntProp(env, o, "memLimitMb", 4096)));
        ctx->cfg.diskLimitGb = static_cast<uint32_t>(std::max<int32_t>(0, GetObjIntProp(env, o, "diskLimitGb", 32)));
        ctx->cfg.cpuCores = static_cast<uint32_t>(std::max<int32_t>(0, GetObjIntProp(env, o, "cpuCores", 4)));
        ctx->cfg.gpuMode = GetObjStrProp(env, o, "gpuMode", "vulkan");
        ctx->cfg.syscallMode = GetObjStrProp(env, o, "syscallMode", "adaptive");
        ctx->cfg.arm32TranslatorMode = GetObjStrProp(env, o, "arm32TranslatorMode", "auto");
        ctx->cfg.executionMode = GetObjStrProp(env, o, "executionMode", "auto");
        ctx->cfg.refreshRate = GetObjIntProp(env, o, "refreshRate", 60);
        ctx->cfg.sandboxTempDir = GetObjStrProp(env, o, "sandboxTempDir", "");
        ctx->cfg.svboxPath = GetObjStrProp(env, o, "svboxPath", "");
        ctx->cfg.androidDir = GetObjStrProp(env, o, "androidDir", "");
        ctx->cfg.bootMode = GetObjStrProp(env, o, "bootMode", "full");
        ctx->cfg.width = GetObjIntProp(env, o, "width", 720);
        ctx->cfg.height = GetObjIntProp(env, o, "height", 1280);
    }
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value workName = nullptr;
    napi_create_string_utf8(env, "daemon_start", NAPI_AUTO_LENGTH, &workName);
    napi_create_async_work(
        env, nullptr, workName,
        [](napi_env, void* data) {
            auto* c = static_cast<DaemonStartCtx*>(data);
            c->result = svbox_daemon::DaemonManager::Instance().StartInstance(c->cfg);
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<DaemonStartCtx*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(env, c->result.c_str(), NAPI_AUTO_LENGTH, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

struct DaemonStrAsyncCtx {
    napi_async_work work = nullptr;
    napi_deferred deferred = nullptr;
    std::string instId;
    std::string arg1;
    std::string arg2;
    int32_t intArg = 0;
    std::string result;
    bool boolResult = false;
};

napi_value DaemonStopAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new DaemonStrAsyncCtx();
    ctx->instId = argc > 0 ? GetStringArg(env, args[0]) : "";
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value workName = nullptr;
    napi_create_string_utf8(env, "daemon_stop", NAPI_AUTO_LENGTH, &workName);
    napi_create_async_work(
        env, nullptr, workName,
        [](napi_env, void* data) {
            auto* c = static_cast<DaemonStrAsyncCtx*>(data);
            c->result = svbox_daemon::DaemonManager::Instance().StopInstance(c->instId);
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<DaemonStrAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(env, c->result.c_str(), NAPI_AUTO_LENGTH, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value DaemonFastKillAllNapi(napi_env env, napi_callback_info) {
    svbox_daemon::DaemonManager::Instance().FastKillAll();
    napi_value out = nullptr;
    napi_get_undefined(env, &out);
    return out;
}

napi_value DaemonIsRunningNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string id = argc > 0 ? GetStringArg(env, args[0]) : "";
    napi_value out = nullptr;
    napi_get_boolean(env, svbox_daemon::DaemonManager::Instance().IsRunning(id), &out);
    return out;
}

napi_value DaemonGetStatusNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string id = argc > 0 ? GetStringArg(env, args[0]) : "";
    bool syncTel = argc > 1 ? GetBoolArg(env, args[1], false) : false;
    std::string json = svbox_daemon::DaemonManager::Instance().GetStatusJson(id, syncTel);
    napi_value out = nullptr;
    napi_create_string_utf8(env, json.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

napi_value DaemonListRunningNapi(napi_env env, napi_callback_info) {
    std::string json = svbox_daemon::DaemonManager::Instance().ListRunningJson();
    napi_value out = nullptr;
    napi_create_string_utf8(env, json.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

napi_value DaemonWmRpcAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new DaemonStrAsyncCtx();
    ctx->instId = argc > 0 ? GetStringArg(env, args[0]) : "";
    ctx->arg1 = argc > 1 ? GetStringArg(env, args[1]) : "";
    ctx->intArg = argc > 2 ? GetInt32Arg(env, args[2], 15000) : 15000;
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value workName = nullptr;
    napi_create_string_utf8(env, "daemon_wm_rpc", NAPI_AUTO_LENGTH, &workName);
    napi_create_async_work(
        env, nullptr, workName,
        [](napi_env, void* data) {
            auto* c = static_cast<DaemonStrAsyncCtx*>(data);
            c->result = svbox_daemon::DaemonManager::Instance().WmRpc(c->instId, c->arg1, c->intArg);
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<DaemonStrAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(env, c->result.c_str(), NAPI_AUTO_LENGTH, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value DaemonPollWmEventsNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string id = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string ev = svbox_daemon::DaemonManager::Instance().PollWmEventsJson(id);
    napi_value out = nullptr;
    napi_create_string_utf8(env, ev.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

napi_value DaemonAllocDisplaySlotNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string id = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string pkg = argc > 1 ? GetStringArg(env, args[1]) : "";
    int32_t slot = svbox_daemon::DaemonManager::Instance().AllocDisplaySlot(id, pkg);
    napi_value out = nullptr;
    napi_create_int32(env, slot, &out);
    return out;
}

napi_value DaemonReleaseDisplaySlotNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string id = argc > 0 ? GetStringArg(env, args[0]) : "";
    int32_t slot = argc > 1 ? GetInt32Arg(env, args[1], -1) : -1;
    svbox_daemon::DaemonManager::Instance().ReleaseDisplaySlot(id, slot);
    napi_value out = nullptr;
    napi_get_undefined(env, &out);
    return out;
}

napi_value DaemonSetDisplayVisibleNapi(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string id = argc > 0 ? GetStringArg(env, args[0]) : "";
    int32_t slot = argc > 1 ? GetInt32Arg(env, args[1], 0) : 0;
    bool vis = argc > 2 ? GetBoolArg(env, args[2], true) : true;
    svbox_daemon::DaemonManager::Instance().SetDisplayVisible(id, slot, vis);
    napi_value out = nullptr;
    napi_get_undefined(env, &out);
    return out;
}

napi_value DaemonNotifyWindowActiveNapi(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string id = argc > 0 ? GetStringArg(env, args[0]) : "";
    int32_t slot = argc > 1 ? GetInt32Arg(env, args[1], 0) : 0;
    bool active = argc > 2 ? GetBoolArg(env, args[2], true) : true;
    svbox_daemon::DaemonManager::Instance().NotifyWindowActive(id, slot, active);
    napi_value out = nullptr;
    napi_get_undefined(env, &out);
    return out;
}

napi_value DaemonSetRefreshRateNapi(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string id = argc > 0 ? GetStringArg(env, args[0]) : "";
    int32_t slot = argc > 1 ? GetInt32Arg(env, args[1], 0) : 0;
    int32_t hz = argc > 2 ? GetInt32Arg(env, args[2], 60) : 60;
    {
        std::string key = id + "#" + std::to_string(slot);
        std::lock_guard<std::mutex> lk(g_xcMu);
        g_hzByKey[key] = hz;
        auto it = g_xcByKey.find(key);
        if (it != g_xcByKey.end() && it->second) {
            ApplyExpectedFrameRateLocked(it->second, hz);
        }
    }
    svbox_daemon::DaemonManager::Instance().SetRefreshRate(id, slot, hz);
    napi_value out = nullptr;
    napi_get_undefined(env, &out);
    return out;
}

napi_value DaemonSetMutedNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string id = argc > 0 ? GetStringArg(env, args[0]) : "";
    bool muted = argc > 1 ? GetBoolArg(env, args[1], false) : false;
    svbox_daemon::DaemonManager::Instance().SetMuted(id, muted);
    napi_value out = nullptr;
    napi_get_undefined(env, &out);
    return out;
}

napi_value DaemonSendNavKeyNapi(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string id = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string key = argc > 1 ? GetStringArg(env, args[1]) : "";
    int32_t slot = argc > 2 ? GetInt32Arg(env, args[2], 0) : 0;
    svbox_daemon::DaemonManager::Instance().SendNavKey(id, slot, key);
    napi_value out = nullptr;
    napi_get_undefined(env, &out);
    return out;
}

napi_value DaemonSendScrollNapi(napi_env env, napi_callback_info info) {
    size_t argc = 5;
    napi_value args[5] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string id = argc > 0 ? GetStringArg(env, args[0]) : "";
    int32_t slot = argc > 1 ? GetInt32Arg(env, args[1], 0) : 0;
    float x = argc > 2 ? static_cast<float>(GetDoubleArg(env, args[2], 0.0)) : 0.0f;
    float y = argc > 3 ? static_cast<float>(GetDoubleArg(env, args[3], 0.0)) : 0.0f;
    float dy = argc > 4 ? static_cast<float>(GetDoubleArg(env, args[4], 0.0)) : 0.0f;
    svbox_daemon::DaemonManager::Instance().SendScroll(id, slot, x, y, dy);
    napi_value out = nullptr;
    napi_get_undefined(env, &out);
    return out;
}

napi_value DaemonSetDisplay0RotationNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string id = argc > 0 ? GetStringArg(env, args[0]) : "";
    int32_t rot = argc > 1 ? GetInt32Arg(env, args[1], 0) : 0;
    svbox_daemon::DaemonManager::Instance().SetDisplay0Rotation(id, rot);
    napi_value out = nullptr;
    napi_get_undefined(env, &out);
    return out;
}

napi_value DaemonSetPausedAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new DaemonStrAsyncCtx();
    ctx->instId = argc > 0 ? GetStringArg(env, args[0]) : "";
    ctx->intArg = (argc > 1 && GetBoolArg(env, args[1], false)) ? 1 : 0;
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value workName = nullptr;
    napi_create_string_utf8(env, "daemon_pause", NAPI_AUTO_LENGTH, &workName);
    napi_create_async_work(
        env, nullptr, workName,
        [](napi_env, void* data) {
            auto* c = static_cast<DaemonStrAsyncCtx*>(data);
            c->result = svbox_daemon::DaemonManager::Instance().SetPaused(c->instId, c->intArg != 0);
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<DaemonStrAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(env, c->result.c_str(), NAPI_AUTO_LENGTH, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value DaemonInstallApkAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new DaemonStrAsyncCtx();
    ctx->instId = argc > 0 ? GetStringArg(env, args[0]) : "";
    ctx->arg1 = argc > 1 ? GetStringArg(env, args[1]) : "";
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value workName = nullptr;
    napi_create_string_utf8(env, "daemon_install_apk", NAPI_AUTO_LENGTH, &workName);
    napi_create_async_work(
        env, nullptr, workName,
        [](napi_env, void* data) {
            auto* c = static_cast<DaemonStrAsyncCtx*>(data);
            c->result = svbox_daemon::DaemonManager::Instance().InstallApkSync(c->instId, c->arg1);
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<DaemonStrAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(env, c->result.c_str(), NAPI_AUTO_LENGTH, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value DaemonRunGuestCmdAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new DaemonStrAsyncCtx();
    ctx->instId = argc > 0 ? GetStringArg(env, args[0]) : "";
    ctx->arg1 = argc > 1 ? GetStringArg(env, args[1]) : "";
    ctx->arg2 = argc > 2 ? GetStringArg(env, args[2]) : "";
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value workName = nullptr;
    napi_create_string_utf8(env, "daemon_guest_cmd", NAPI_AUTO_LENGTH, &workName);
    napi_create_async_work(
        env, nullptr, workName,
        [](napi_env, void* data) {
            auto* c = static_cast<DaemonStrAsyncCtx*>(data);
            c->boolResult = svbox_daemon::DaemonManager::Instance().RunGuestCmd(c->instId, c->arg1, c->arg2);
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<DaemonStrAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_get_boolean(env, c->boolResult, &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value DaemonSetKeymapNapi(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value args[4] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string id = argc > 0 ? GetStringArg(env, args[0]) : "";
    int32_t slot = argc > 1 ? GetInt32Arg(env, args[1], 0) : 0;
    bool enabled = argc > 2 ? GetBoolArg(env, args[2], false) : false;
    std::string rules = argc > 3 ? GetStringArg(env, args[3]) : "";
    svbox_daemon::DaemonManager::Instance().SetKeymapConfig(id, slot, enabled, rules);
    napi_value out = nullptr;
    napi_get_undefined(env, &out);
    return out;
}

napi_value DaemonInjectNormTouchNapi(napi_env env, napi_callback_info info) {
    size_t argc = 6;
    napi_value args[6] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string id = argc > 0 ? GetStringArg(env, args[0]) : "";
    int32_t slot = argc > 1 ? GetInt32Arg(env, args[1], 0) : 0;
    int32_t fingerId = argc > 2 ? GetInt32Arg(env, args[2], 0) : 0;
    int32_t action = argc > 3 ? GetInt32Arg(env, args[3], 0) : 0;
    float nx = argc > 4 ? static_cast<float>(GetDoubleArg(env, args[4], 0.5)) : 0.5f;
    float ny = argc > 5 ? static_cast<float>(GetDoubleArg(env, args[5], 0.5)) : 0.5f;
    svbox_daemon::DaemonManager::Instance().SendNormalizedTouch(id, slot, fingerId, action, nx, ny);
    napi_value out = nullptr;
    napi_get_undefined(env, &out);
    return out;
}

napi_value DaemonSetHostImeActiveNapi(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string id = argc > 0 ? GetStringArg(env, args[0]) : "";
    int32_t slot = argc > 1 ? GetInt32Arg(env, args[1], 0) : 0;
    bool active = argc > 2 ? GetBoolArg(env, args[2], false) : false;
    svbox_daemon::DaemonManager::Instance().SetHostImeActive(id, slot, active);
    napi_value out = nullptr;
    napi_get_undefined(env, &out);
    return out;
}

napi_value DaemonGetImeStateNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string id = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string json = svbox_daemon::DaemonManager::Instance().GetImeStateJson(id);
    napi_value out = nullptr;
    napi_create_string_utf8(env, json.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

napi_value RunHostBenchmarkAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new DaemonStrAsyncCtx();
    ctx->arg1 = argc > 0 ? GetStringArg(env, args[0]) : "/tmp";
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value resName = nullptr;
    napi_create_string_utf8(env, "RunHostBenchmark", NAPI_AUTO_LENGTH, &resName);
    napi_create_async_work(
        env, nullptr, resName,
        [](napi_env, void* data) {
            auto* c = static_cast<DaemonStrAsyncCtx*>(data);
            c->result = svbox_bench::RunHostBenchmarkJson(c->arg1);
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<DaemonStrAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(env, c->result.c_str(), c->result.size(), &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value ProbeHostEnvAndFeaturesAsyncNapi(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    auto* ctx = new DaemonStrAsyncCtx();
    ctx->arg1 = argc > 0 ? GetStringArg(env, args[0]) : "";
    ctx->arg2 = argc > 1 ? GetStringArg(env, args[1]) : "/tmp";
    napi_value promise = nullptr;
    napi_create_promise(env, &ctx->deferred, &promise);
    napi_value resName = nullptr;
    napi_create_string_utf8(env, "ProbeHostEnvAndFeatures", NAPI_AUTO_LENGTH, &resName);
    napi_create_async_work(
        env, nullptr, resName,
        [](napi_env, void* data) {
            auto* c = static_cast<DaemonStrAsyncCtx*>(data);
            c->result = svbox_bench::ProbeHostEnvAndFeaturesJson(c->arg1, c->arg2);
        },
        [](napi_env env, napi_status, void* data) {
            auto* c = static_cast<DaemonStrAsyncCtx*>(data);
            napi_value val = nullptr;
            napi_create_string_utf8(env, c->result.c_str(), c->result.size(), &val);
            napi_resolve_deferred(env, c->deferred, val);
            napi_delete_async_work(env, c->work);
            delete c;
        },
        ctx, &ctx->work);
    napi_queue_async_work(env, ctx->work);
    return promise;
}

napi_value DaemonGetIconsDirNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string id = argc > 0 ? GetStringArg(env, args[0]) : "";
    std::string dir = svbox_daemon::DaemonManager::Instance().GetIconsDir(id);
    napi_value out = nullptr;
    napi_create_string_utf8(env, dir.c_str(), NAPI_AUTO_LENGTH, &out);
    return out;
}

napi_value SetSandboxFilesNapi(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 1) {
        AndroidRuntime::Instance().SetSandboxFiles(GetStringArg(env, args[0]));
    }
    napi_value out = nullptr;
    napi_get_undefined(env, &out);
    return out;
}

napi_value DaemonSendAxisNapi(napi_env env, napi_callback_info info) {
    size_t argc = 9;
    napi_value args[9] = {};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 7) {
        std::string instId = GetStringArg(env, args[0]);
        int32_t slot = GetInt32Arg(env, args[1], 0);
        float x = static_cast<float>(GetDoubleArg(env, args[2], 0.0));
        float y = static_cast<float>(GetDoubleArg(env, args[3], 0.0));
        float dx = static_cast<float>(GetDoubleArg(env, args[4], 0.0));
        float dy = static_cast<float>(GetDoubleArg(env, args[5], 0.0));
        float pinch = static_cast<float>(GetDoubleArg(env, args[6], 0.0));
        int32_t action = argc >= 8 ? GetInt32Arg(env, args[7], 0) : 0;
        int32_t srcType = argc >= 9 ? GetInt32Arg(env, args[8], 1) : 1;
        svbox_daemon::DaemonManager::Instance().SendAxis(
            instId, slot, x, y, dx, dy, pinch, action, srcType);
    }
    napi_value out = nullptr;
    napi_get_undefined(env, &out);
    return out;
}

napi_value Init(napi_env env, napi_value exports) {
    SchedQos::StartCoreTopologyProbeAsync();

    napi_property_descriptor desc[] = {
        { "startContainer", nullptr, StartContainerNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "attachHwcSocket", nullptr, AttachHwcSocketNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "stopContainer", nullptr, StopContainerNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "stopContainerAsync", nullptr, StopContainerAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "fastKillContainer", nullptr, FastKillContainerNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "reapOrphans", nullptr, ReapOrphansNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "sendNavKey", nullptr, SendNavKeyNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "sendScroll", nullptr, SendScrollNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setResourceConfig", nullptr, SetResourceConfigNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setInstanceConfig", nullptr, SetInstanceConfigNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getActiveInstanceId", nullptr, GetActiveInstanceIdNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getInstanceDiskMb", nullptr, GetInstanceDiskMbNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getInstanceDiskMbAsync", nullptr, GetInstanceDiskMbAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "cleanInstanceCache", nullptr, CleanInstanceCacheNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "cleanInstanceCacheAsync", nullptr, CleanInstanceCacheAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "cloneInstanceAsync", nullptr, CloneInstanceAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "deleteInstanceData", nullptr, DeleteInstanceDataNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "backupInstanceAsync", nullptr, BackupInstanceAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "restoreInstanceAsync", nullptr, RestoreInstanceAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "listBackupFiles", nullptr, ListBackupFilesNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "listGsfBackupFiles", nullptr, ListGsfBackupFilesNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "exportGsfIdentityAsync", nullptr, ExportGsfIdentityAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "importGsfIdentityAsync", nullptr, ImportGsfIdentityAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getPathSizeMbAsync", nullptr, GetPathSizeMbAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "deleteManagedPathAsync", nullptr, DeleteManagedPathAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "assembleGmsLayerAsync", nullptr, AssembleGmsLayerAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "extractZip64Async", nullptr, ExtractZip64AsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "extractTarGzAsync", nullptr, ExtractTarGzAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "ensureDir", nullptr, EnsureDirNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setGpuMode", nullptr, SetGpuModeNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setSyscallMode", nullptr, SetSyscallModeNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setArm32TranslatorMode", nullptr, SetArm32TranslatorModeNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setExecutionMode", nullptr, SetExecutionModeNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getExecutionMode", nullptr, GetExecutionModeNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getHybridJitStats", nullptr, GetHybridJitStatsNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "sendAotControlCommand", nullptr, SendAotControlCommandNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getArm32TranslatorInfo", nullptr, GetArm32TranslatorInfoNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "installArm32TranslatorAsync", nullptr, InstallArm32TranslatorAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "removeArm32TranslatorAsync", nullptr, RemoveArm32TranslatorAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "decompressXzAsync", nullptr, DecompressXzAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setRefreshRate", nullptr, SetRefreshRateNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setDisplayRefreshRate", nullptr, SetDisplayRefreshRateNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setDisplayVisible", nullptr, SetDisplayVisibleNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "sendDisplayScroll", nullptr, SendDisplayScrollNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "isWmAgentReady", nullptr, IsWmAgentReadyNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getIconsDir", nullptr, GetIconsDirNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "wmRpc", nullptr, WmRpcNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "wmRpcAsync", nullptr, WmRpcAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "allocDisplaySlot", nullptr, AllocDisplaySlotNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "findDisplaySlot", nullptr, FindDisplaySlotNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "releaseDisplaySlot", nullptr, ReleaseDisplaySlotNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "pollWmEvents", nullptr, PollWmEventsNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getDisplayStats", nullptr, GetDisplayStatsNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setPaused", nullptr, SetPausedNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "trimMemory", nullptr, TrimMemoryNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setVisible", nullptr, SetVisibleNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "saveRawSnapshot", nullptr, SaveRawSnapshotNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "runGuestCmd", nullptr, RunGuestCmdNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "installLocalApkAsync", nullptr, InstallLocalApkAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getGsfAndroidId", nullptr, GetGsfAndroidIdNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "resetGmsPlayCacheAsync", nullptr, ResetGmsPlayCacheAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "dumpProcs", nullptr, DumpProcsNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "injectTap", nullptr, InjectTapNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "injectNormTouch", nullptr, InjectNormTouchNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setKeymapConfig", nullptr, SetKeymapConfigNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "injectGamepadButton", nullptr, InjectGamepadButtonNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "injectGamepadAxis", nullptr, InjectGamepadAxisNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getImeState", nullptr, GetImeStateNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setHostImeActive", nullptr, SetHostImeActiveNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setDisplay0Rotation", nullptr, SetDisplay0RotationNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "notifyWindowActive", nullptr, NotifyWindowActiveNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setCtrlVHandler", nullptr, SetCtrlVHandlerNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "clearCtrlVHandler", nullptr, ClearCtrlVHandlerNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getStatus", nullptr, GetStatusNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getHostCapability", nullptr, GetHostCapabilityNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "listRunningInstances", nullptr, ListRunningInstancesNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "sendInstanceCtrlAsync", nullptr, SendInstanceCtrlAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "isStopRequestedByCtrl", nullptr, IsStopRequestedByCtrlNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "addSharedAppAsync", nullptr, AddSharedAppAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "shareInstanceAppAsync", nullptr, ShareInstanceAppAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "removeSharedApp", nullptr, RemoveSharedAppNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "listSharedApps", nullptr, ListSharedAppsNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "listInstanceUserApps", nullptr, ListInstanceUserAppsNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getSharedPkgDir", nullptr, GetSharedPkgDirNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        // Headless NativeChildProcess Daemon Manager API
        { "daemonStartAsync", nullptr, DaemonStartAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonStopAsync", nullptr, DaemonStopAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonFastKillAll", nullptr, DaemonFastKillAllNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonIsRunning", nullptr, DaemonIsRunningNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonGetStatus", nullptr, DaemonGetStatusNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonListRunning", nullptr, DaemonListRunningNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonWmRpcAsync", nullptr, DaemonWmRpcAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonPollWmEvents", nullptr, DaemonPollWmEventsNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonAllocDisplaySlot", nullptr, DaemonAllocDisplaySlotNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonReleaseDisplaySlot", nullptr, DaemonReleaseDisplaySlotNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonSetDisplayVisible", nullptr, DaemonSetDisplayVisibleNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonNotifyWindowActive", nullptr, DaemonNotifyWindowActiveNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonSetRefreshRate", nullptr, DaemonSetRefreshRateNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonSetMuted", nullptr, DaemonSetMutedNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonSendNavKey", nullptr, DaemonSendNavKeyNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonSendScroll", nullptr, DaemonSendScrollNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonSendAxis", nullptr, DaemonSendAxisNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setSandboxFiles", nullptr, SetSandboxFilesNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonSetDisplay0Rotation", nullptr, DaemonSetDisplay0RotationNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonSetPausedAsync", nullptr, DaemonSetPausedAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonInstallApkAsync", nullptr, DaemonInstallApkAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonRunGuestCmdAsync", nullptr, DaemonRunGuestCmdAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonSetKeymap", nullptr, DaemonSetKeymapNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonInjectNormTouch", nullptr, DaemonInjectNormTouchNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonSetHostImeActive", nullptr, DaemonSetHostImeActiveNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonGetImeState", nullptr, DaemonGetImeStateNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "daemonGetIconsDir", nullptr, DaemonGetIconsDirNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "runHostBenchmarkAsync", nullptr, RunHostBenchmarkAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "probeHostEnvAndFeaturesAsync", nullptr, ProbeHostEnvAndFeaturesAsyncNapi, nullptr, nullptr, nullptr, napi_default, nullptr },
    };
    napi_define_properties(env, exports, sizeof(desc) / sizeof(desc[0]), desc);

    napi_value xcVal = nullptr;
    if (napi_get_named_property(env, exports, OH_NATIVE_XCOMPONENT_OBJ, &xcVal) == napi_ok && xcVal) {
        OH_NativeXComponent* nativeXC = nullptr;
        if (napi_unwrap(env, xcVal, reinterpret_cast<void**>(&nativeXC)) == napi_ok && nativeXC) {
            OH_NativeXComponent_RegisterCallback(nativeXC, &g_xcCallback);
            OH_NativeXComponent_RegisterMouseEventCallback(nativeXC, &g_mouseCallback);
            OH_NativeXComponent_RegisterUIInputEventCallback(nativeXC, DispatchAxisEventCB, ARKUI_UIINPUTEVENT_TYPE_AXIS);
            OH_NativeXComponent_RegisterKeyEventCallbackWithResult(nativeXC, DispatchKeyEventCB);
            OH_NativeXComponent_RegisterBlurEventCallback(nativeXC, OnBlurEventCB);
            OH_LOG_INFO(LOG_APP, "Registered OH_NativeXComponent Surface + Touch + Mouse + Axis + Key + Blur callbacks");
        }
    }
    return exports;
}

static napi_module g_entryModule = {
    .nm_version = 1,
    .nm_flags = 0,
    .nm_filename = nullptr,
    .nm_register_func = Init,
    .nm_modname = "entry",
    .nm_priv = nullptr,
    .reserved = { 0 },
};

} // namespace

extern "C" __attribute__((constructor)) void RegisterEntryModule(void) {
    napi_module_register(&g_entryModule);
}
