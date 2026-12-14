/* SPDX-License-Identifier: MIT */
#include "daemon_manager.h"
#include "android_runtime.h"
#include "exec_tier_probe.h"
#include "userspace_exec.h"
#include "ohos_bridge/audio_bridge.h"
#include "ohos_bridge/gpu_bridge.h"
#include "ohos_bridge/input_bridge.h"
#include "ohos_bridge/sched_qos.h"
#include "ohos_bridge/surface_bridge.h"

#include <AbilityKit/native_child_process.h>
#include <IPCKit/ipc_cparcel.h>
#include <IPCKit/ipc_cremote_object.h>
#include <hilog/log.h>
#include <native_window/external_window.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <errno.h>
#include <memory>
#include <mutex>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#undef LOG_DOMAIN
#undef LOG_TAG
#define LOG_DOMAIN 0x0000
#define LOG_TAG "SvboxDaemon"

namespace {

constexpr uint16_t kLinuxKeyBack = 158;
constexpr uint16_t kLinuxKeyHomepage = 172;
constexpr uint16_t kLinuxKeyAppSelect = 580;
constexpr uint16_t kLinuxKeyVolUp = 115;
constexpr uint16_t kLinuxKeyVolDown = 114;
constexpr uint16_t kLinuxKeyPower = 116;

constexpr uint32_t kCmdStart = 1;
constexpr uint32_t kCmdStop = 2;
constexpr uint32_t kCmdFastKill = 3;
constexpr uint32_t kCmdGetStatus = 4;
constexpr uint32_t kCmdAttachSurface = 5;
constexpr uint32_t kCmdResizeSurface = 6;
constexpr uint32_t kCmdDetachSurface = 7;
constexpr uint32_t kCmdSetVisible = 8;
constexpr uint32_t kCmdNotifyWindowActive = 9;
constexpr uint32_t kCmdSetRefreshRate = 10;
constexpr uint32_t kCmdSetMuted = 11;
constexpr uint32_t kCmdSetDisplay0Rot = 12;
constexpr uint32_t kCmdSetPaused = 13;
constexpr uint32_t kCmdAllocSlot = 14;
constexpr uint32_t kCmdReleaseSlot = 15;
constexpr uint32_t kCmdWmRpc = 16;
constexpr uint32_t kCmdPollWmEvents = 17;
constexpr uint32_t kCmdGetIconsDir = 18;
constexpr uint32_t kCmdGetImeState = 19;
constexpr uint32_t kCmdSetHostImeActive = 20;
constexpr uint32_t kCmdRunGuestCmd = 21;
constexpr uint32_t kCmdInstallApk = 22;
constexpr uint32_t kCmdInstallSharedPkg = 23;
constexpr uint32_t kCmdTouch = 24;
constexpr uint32_t kCmdMouse = 25;
constexpr uint32_t kCmdScroll = 26;
constexpr uint32_t kCmdOhosKey = 27;
constexpr uint32_t kCmdNavKey = 28;
constexpr uint32_t kCmdNormTouch = 29;
constexpr uint32_t kCmdSetKeymap = 30;
constexpr uint32_t kCmdReleaseAllKeys = 31;
constexpr uint32_t kCmdGetPid = 32;
constexpr uint32_t kCmdTouchFrame = 33;
constexpr uint32_t kCmdAxis = 34;

constexpr uint32_t kFastMagic = 0x5356494Eu; // 'SVIN'
constexpr uint16_t kFastTouchFrame = 1;
constexpr uint16_t kFastMouse = 2;
constexpr uint16_t kFastScroll = 3;
constexpr uint16_t kFastOhosKey = 4;
constexpr uint16_t kFastAxis = 5;

struct FastTouchPointWire {
    int32_t fingerId;
    int32_t action;
    float x;
    float y;
};

struct FastInputPacket {
    uint32_t magic;
    uint16_t kind;
    uint16_t count;
    int32_t slot;
    int32_t arg0; // button or keyCode or axisAction
    int32_t arg1; // action or down or sourceType
    float fx;
    float fy;
    float fz;
    float fx2;
    float fy2;
    int64_t timeStampNs;
    int64_t sentMonotonicNs;
    FastTouchPointWire pts[10];
};

int64_t NowMonotonicNs() {
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

std::string MakeFastInputSockPath(const std::string& tempDir, const std::string& instanceId) {
    std::string base = tempDir.empty() ? "/data/storage/el2/base/haps/entry/temp" : tempDir;
    std::string safeId;
    safeId.reserve(instanceId.size());
    for (char c : instanceId) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-') {
            safeId.push_back(c);
        }
    }
    if (safeId.empty()) safeId = "inst_0";
    if (safeId.size() > 24) safeId.resize(24);
    return base + "/svbox_fin_" + safeId + ".sock";
}

int32_t FloatToBits(float f) {
    int32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    return bits;
}

float BitsToFloat(int32_t bits) {
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

void DispatchLocalNavKey(const std::string& key) {
    if (key == "back") InputBridge::Instance().TapLinuxKey(kLinuxKeyBack);
    else if (key == "home") InputBridge::Instance().TapLinuxKey(kLinuxKeyHomepage);
    else if (key == "recents") InputBridge::Instance().TapLinuxKey(kLinuxKeyAppSelect);
    else if (key == "vol_up") InputBridge::Instance().TapLinuxKey(kLinuxKeyVolUp);
    else if (key == "vol_down") InputBridge::Instance().TapLinuxKey(kLinuxKeyVolDown);
    else if (key == "power") InputBridge::Instance().TapLinuxKey(kLinuxKeyPower);
}

std::string BuildLocalStatusJson(const std::string& instanceId, bool syncTelemetry) {
    auto& rt = AndroidRuntime::Instance();
    bool useGfx = rt.UseGfxstream();
    uint64_t frames = useGfx ? GfxstreamBridge::Instance().FrameCount() : HwcRenderer::Instance().FrameCount();
    int32_t fps = useGfx ? GfxstreamBridge::Instance().Fps() : HwcRenderer::Instance().Fps();
    SchedQos::Telemetry tel = rt.GetTelemetry(syncTelemetry);
    std::string id = !instanceId.empty() ? instanceId : rt.ActiveInstanceId();
    std::ostringstream oss;
    oss << "{"
        << "\"instanceId\":\"" << JsonEscape(id) << "\","
        << "\"pid\":" << static_cast<int>(getpid()) << ","
        << "\"running\":" << (rt.IsRunning() ? "true" : "false") << ","
        << "\"paused\":" << (rt.IsPaused() ? "true" : "false") << ","
        << "\"wmAgentReady\":" << (rt.IsWmAgentReady() ? "true" : "false") << ","
        << "\"frames\":" << frames << ","
        << "\"fps\":" << fps << ","
        << "\"width\":" << rt.DisplayWidth() << ","
        << "\"height\":" << rt.DisplayHeight() << ","
        << "\"refreshRate\":" << rt.RefreshRate() << ","
        << "\"guestRotation\":" << rt.Display0Rotation() << ","
        << "\"gpuMode\":\"" << JsonEscape(rt.GpuMode()) << "\","
        << "\"gpuRenderer\":\"" << JsonEscape(GfxstreamBridge::Instance().RendererName()) << "\","
        << "\"executionMode\":\"" << JsonEscape(rt.ExecutionMode()) << "\","
        << "\"executionTier\":\"" << JsonEscape(rt.ExecutionTierId()) << "\","
        << "\"executionTierLabel\":\"" << JsonEscape(rt.ExecutionTierLabel()) << "\","
        << "\"executionTierDetail\":\"" << JsonEscape(rt.ExecutionTierDetail()) << "\","
        << "\"status\":\"" << JsonEscape(rt.StatusText()) << "\","
        << "\"cpuset\":\"" << JsonEscape(rt.ActiveCpuset()) << "\","
        << "\"muted\":" << (AudioBridge::Instance().IsMuted() ? "true" : "false") << ","
        << "\"activeProcs\":" << tel.activeProcs << ","
        << "\"containerRssMb\":" << tel.containerRssMb << ","
        << "\"hostRssMb\":" << tel.hostNativeRssMb << ","
        << "\"graphicsMemMb\":" << tel.graphicsMemMb << ","
        << "\"systemCpu\":" << tel.systemCpuPercent << ","
        << "\"appCpu\":" << tel.appCpuPercent
        << "}";
    return oss.str();
}

std::string BuildLocalImeStateJson() {
    auto st = AndroidRuntime::Instance().GetImeState();
    float tapX = -1.0f, tapY = -1.0f;
    InputBridge::Instance().GetLastPointerPos(st.slot, tapX, tapY);
    int32_t statsSlot = (st.cursorSlot >= 0) ? st.cursorSlot : st.slot;
    auto ds = AndroidRuntime::Instance().GetDisplayStats(statsSlot);
    std::ostringstream oss;
    oss << "{"
        << "\"seq\":" << st.seq << ","
        << "\"active\":" << (st.active ? "true" : "false") << ","
        << "\"slot\":" << st.slot << ","
        << "\"inputType\":" << st.inputType << ","
        << "\"imeOptions\":" << st.imeOptions << ","
        << "\"showView\":" << st.showView << ","
        << "\"cursorSeq\":" << st.cursorSeq << ","
        << "\"cursorSlot\":" << st.cursorSlot << ","
        << "\"cursorX\":" << st.cursorX << ","
        << "\"cursorY\":" << st.cursorY << ","
        << "\"cursorH\":" << st.cursorH << ","
        << "\"lastTapX\":" << static_cast<int32_t>(tapX) << ","
        << "\"lastTapY\":" << static_cast<int32_t>(tapY) << ","
        << "\"dispW\":" << ds.width << ","
        << "\"dispH\":" << ds.height << ","
        << "\"pkg\":\"" << JsonEscape(st.pkg) << "\""
        << "}";
    return oss.str();
}

void WriteStartConfigToParcel(OHIPCParcel* p, const svbox_daemon::StartConfig& c) {
    OH_IPCParcel_WriteString(p, c.instanceId.c_str());
    OH_IPCParcel_WriteString(p, c.dataSubdir.c_str());
    OH_IPCParcel_WriteInt32(p, c.dpi);
    OH_IPCParcel_WriteInt32(p, c.enableAudio ? 1 : 0);
    OH_IPCParcel_WriteInt32(p, c.enableRoot ? 1 : 0);
    OH_IPCParcel_WriteString(p, c.deviceBrand.c_str());
    OH_IPCParcel_WriteString(p, c.deviceModel.c_str());
    OH_IPCParcel_WriteInt32(p, c.adbPort);
    OH_IPCParcel_WriteInt32(p, c.enableGms ? 1 : 0);
    OH_IPCParcel_WriteString(p, c.gmsMode.c_str());
    OH_IPCParcel_WriteString(p, c.baseImageId.c_str());
    OH_IPCParcel_WriteInt32(p, c.useSharedApps ? 1 : 0);

    OH_IPCParcel_WriteString(p, c.profile.c_str());
    OH_IPCParcel_WriteString(p, c.customCpuset.c_str());
    OH_IPCParcel_WriteInt32(p, static_cast<int32_t>(c.memLimitMb));
    OH_IPCParcel_WriteInt32(p, static_cast<int32_t>(c.diskLimitGb));
    OH_IPCParcel_WriteInt32(p, static_cast<int32_t>(c.cpuCores));

    OH_IPCParcel_WriteString(p, c.gpuMode.c_str());
    OH_IPCParcel_WriteString(p, c.syscallMode.c_str());
    OH_IPCParcel_WriteString(p, c.arm32TranslatorMode.c_str());
    OH_IPCParcel_WriteString(p, c.executionMode.c_str());
    OH_IPCParcel_WriteInt32(p, c.refreshRate);

    OH_IPCParcel_WriteString(p, c.sandboxTempDir.c_str());
    OH_IPCParcel_WriteString(p, c.svboxPath.c_str());
    OH_IPCParcel_WriteString(p, c.androidDir.c_str());
    OH_IPCParcel_WriteString(p, c.bootMode.c_str());
    OH_IPCParcel_WriteInt32(p, c.width);
    OH_IPCParcel_WriteInt32(p, c.height);
}

std::string SafeReadStr(const OHIPCParcel* p) {
    const char* s = OH_IPCParcel_ReadString(p);
    return s ? std::string(s) : std::string();
}

int32_t SafeReadInt(const OHIPCParcel* p, int32_t def = 0) {
    int32_t v = def;
    if (OH_IPCParcel_ReadInt32(p, &v) != 0) return def;
    return v;
}

svbox_daemon::StartConfig ReadStartConfigFromParcel(const OHIPCParcel* p) {
    svbox_daemon::StartConfig c;
    c.instanceId = SafeReadStr(p);
    c.dataSubdir = SafeReadStr(p);
    c.dpi = SafeReadInt(p, 0);
    c.enableAudio = SafeReadInt(p, 1) != 0;
    c.enableRoot = SafeReadInt(p, 1) != 0;
    c.deviceBrand = SafeReadStr(p);
    c.deviceModel = SafeReadStr(p);
    c.adbPort = SafeReadInt(p, 0);
    c.enableGms = SafeReadInt(p, 0) != 0;
    c.gmsMode = SafeReadStr(p);
    c.baseImageId = SafeReadStr(p);
    c.useSharedApps = SafeReadInt(p, 1) != 0;

    c.profile = SafeReadStr(p);
    c.customCpuset = SafeReadStr(p);
    c.memLimitMb = static_cast<uint32_t>(std::max<int32_t>(0, SafeReadInt(p, 4096)));
    c.diskLimitGb = static_cast<uint32_t>(std::max<int32_t>(0, SafeReadInt(p, 32)));
    c.cpuCores = static_cast<uint32_t>(std::max<int32_t>(0, SafeReadInt(p, 4)));

    c.gpuMode = SafeReadStr(p);
    c.syscallMode = SafeReadStr(p);
    c.arm32TranslatorMode = SafeReadStr(p);
    c.executionMode = SafeReadStr(p);
    c.refreshRate = SafeReadInt(p, 60);

    c.sandboxTempDir = SafeReadStr(p);
    c.svboxPath = SafeReadStr(p);
    c.androidDir = SafeReadStr(p);
    c.bootMode = SafeReadStr(p);
    c.width = SafeReadInt(p, 720);
    c.height = SafeReadInt(p, 1280);
    return c;
}

std::string StartLocalRuntime(const svbox_daemon::StartConfig& c) {
    auto& rt = AndroidRuntime::Instance();
    rt.SetInstanceConfig(
        c.instanceId, c.dataSubdir, c.dpi, c.enableAudio, c.enableRoot,
        c.deviceBrand, c.deviceModel, c.adbPort, c.enableGms, c.gmsMode,
        c.baseImageId, c.useSharedApps);
    rt.SetResourceConfig(c.profile, c.customCpuset, c.memLimitMb, c.diskLimitGb, c.cpuCores);
    rt.SetGpuMode(c.gpuMode);
    rt.SetSyscallMode(c.syscallMode.empty() ? "adaptive" : c.syscallMode);
    rt.SetArm32TranslatorMode(c.arm32TranslatorMode.empty() ? "auto" : c.arm32TranslatorMode);
    rt.SetExecutionMode(c.executionMode.empty() ? "auto" : c.executionMode);
    rt.SetRefreshRate(c.refreshRate);
    std::string res = rt.Start(c.sandboxTempDir, c.svboxPath, c.androidDir, c.bootMode, c.width, c.height);
    // Start headless (display 0 invisible) until a viewer surface actually attaches.
    rt.SetDisplayVisible(0, false);
    return res;
}

// ==================== CHILD DAEMON PROCESS STATE ====================

std::mutex g_childLifeMu;
std::condition_variable g_childLifeCv;
bool g_childExitRequested = false;

std::mutex g_childWinMu;
OHNativeWindow* g_childWins[SVBOX_GFX_MAX_DISPLAYS] = {};
std::string g_childInstanceId;

std::atomic<bool> g_fastInStop{false};
int g_fastInFd = -1;
std::string g_fastInPath;
std::thread g_fastInThread;

void StopChildFastInputServer() {
    g_fastInStop.store(true);
    if (g_fastInFd >= 0) {
        shutdown(g_fastInFd, SHUT_RDWR);
        close(g_fastInFd);
        g_fastInFd = -1;
    }
    if (g_fastInThread.joinable()) {
        g_fastInThread.join();
    }
    if (!g_fastInPath.empty()) {
        unlink(g_fastInPath.c_str());
        g_fastInPath.clear();
    }
}

void StartChildFastInputServer(const std::string& sockPath) {
    StopChildFastInputServer();
    if (sockPath.empty() || sockPath.size() >= sizeof(sockaddr_un::sun_path)) return;
    unlink(sockPath.c_str());
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    int rcvBuf = 262144;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));
    struct sockaddr_un sa = {};
    sa.sun_family = AF_UNIX;
    std::strncpy(sa.sun_path, sockPath.c_str(), sizeof(sa.sun_path) - 1);
    if (bind(fd, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) < 0) {
        OH_LOG_WARN(LOG_APP, "FastInput bind(%{public}s) failed errno=%{public}d", sockPath.c_str(), errno);
        close(fd);
        return;
    }
    chmod(sockPath.c_str(), 0666);
    g_fastInFd = fd;
    g_fastInPath = sockPath;
    g_fastInStop.store(false);
    g_fastInThread = std::thread([fd]() {
        SchedQos::SetCurrentThreadQoS(SchedQos::Level::UserInteractive, "fast-input");
        uint64_t downSamples = 0;
        while (!g_fastInStop.load(std::memory_order_relaxed)) {
            FastInputPacket pkt = {};
            ssize_t r = recv(fd, &pkt, sizeof(pkt), 0);
            if (r < static_cast<ssize_t>(offsetof(FastInputPacket, pts))) {
                if (r < 0 && errno == EINTR) continue;
                if (g_fastInStop.load(std::memory_order_relaxed)) break;
                continue;
            }
            if (pkt.magic != kFastMagic) continue;
            if (pkt.kind == kFastTouchFrame) {
                int32_t cnt = std::min<int32_t>(pkt.count, 10);
                InputBridge::TouchPointInput pts[10];
                bool hasDown = false;
                for (int32_t i = 0; i < cnt; ++i) {
                    pts[i].fingerId = pkt.pts[i].fingerId;
                    pts[i].action = pkt.pts[i].action;
                    pts[i].x = pkt.pts[i].x;
                    pts[i].y = pkt.pts[i].y;
                    if (pts[i].action == 0) hasDown = true;
                }
                InputBridge::Instance().InjectTouchFrameForDisplay(pkt.slot, pts, cnt, pkt.timeStampNs);
                if (hasDown) {
                    downSamples++;
                    if (downSamples == 1 || (downSamples % 50 == 0)) {
                        int64_t latUs = (NowMonotonicNs() - pkt.sentMonotonicNs) / 1000LL;
                        OH_LOG_INFO(LOG_APP, "FastInput[%{public}s] slot=%{public}d pts=%{public}d ipc=%{public}lldus",
                                    g_childInstanceId.c_str(), pkt.slot, cnt, static_cast<long long>(latUs));
                    }
                }
            } else if (pkt.kind == kFastMouse) {
                if (!InputBridge::Instance().HandleKeymapMouse(pkt.slot, pkt.arg1, pkt.arg0, pkt.fx, pkt.fy)) {
                    InputBridge::Instance().InjectMouseForDisplay(pkt.slot, pkt.arg1, pkt.arg0, pkt.fx, pkt.fy);
                }
            } else if (pkt.kind == kFastScroll) {
                InputBridge::Instance().InjectScrollForDisplay(pkt.slot, pkt.fx, pkt.fy, pkt.fz);
            } else if (pkt.kind == kFastAxis) {
                InputBridge::Instance().InjectAxisForDisplay(
                    pkt.slot, pkt.fx, pkt.fy, pkt.fx2, pkt.fz, pkt.fy2, pkt.arg0, pkt.arg1);
            } else if (pkt.kind == kFastOhosKey) {
                bool down = pkt.arg1 != 0;
                if (!InputBridge::Instance().ShouldSuppressKeyForHostIme(pkt.slot, pkt.arg0, down)) {
                    bool imeActive = InputBridge::Instance().IsHostImeActive(pkt.slot);
                    if (imeActive || !InputBridge::Instance().HandleKeymapKey(pkt.slot, pkt.arg0, down)) {
                        InputBridge::Instance().InjectOhosKey(pkt.arg0, down);
                    }
                }
            }
        }
    });
    OH_LOG_INFO(LOG_APP, "FastInput DGRAM server ready: %{public}s", sockPath.c_str());
}

void ReleaseAllChildWindows() {
    std::lock_guard<std::mutex> lk(g_childWinMu);
    for (int i = 0; i < SVBOX_GFX_MAX_DISPLAYS; ++i) {
        if (g_childWins[i]) {
            AndroidRuntime::Instance().OnDisplaySurfaceDestroyed(i, g_childWins[i]);
            OH_NativeWindow_DestroyNativeWindow(g_childWins[i]);
            g_childWins[i] = nullptr;
        }
    }
}

int OnDaemonRemoteRequest(uint32_t code, const OHIPCParcel* data, OHIPCParcel* reply, void* /*userData*/) {
    switch (code) {
        case kCmdGetPid: {
            if (reply) OH_IPCParcel_WriteInt32(reply, static_cast<int32_t>(getpid()));
            return 0;
        }
        case kCmdStart: {
            char vaConflict[256] = {};
            if (ReserveSvboxExecVaWindows(vaConflict, sizeof(vaConflict)) != 0) {
                OH_LOG_ERROR(LOG_APP,
                             "Daemon[%{public}s] pid=%{public}d VA window collision: %{public}s — requesting clean respawn",
                             ReadStartConfigFromParcel(data).instanceId.c_str(),
                             static_cast<int>(getpid()),
                             vaConflict[0] ? vaConflict : "<unknown>");
                std::string errMsg = std::string("ERR_VA_COLLISION:") + (vaConflict[0] ? vaConflict : "0x3f");
                if (reply) OH_IPCParcel_WriteString(reply, errMsg.c_str());
                {
                    std::lock_guard<std::mutex> lk(g_childLifeMu);
                    g_childExitRequested = true;
                }
                g_childLifeCv.notify_all();
                return 0;
            }
            svbox_daemon::StartConfig cfg = ReadStartConfigFromParcel(data);
            g_childInstanceId = cfg.instanceId;
            SchedQos::StartCoreTopologyProbeAsync();
            StartChildFastInputServer(MakeFastInputSockPath(cfg.sandboxTempDir, cfg.instanceId));
            std::string res = StartLocalRuntime(cfg);
            OH_LOG_WARN(LOG_APP, "Daemon[%{public}s] pid=%{public}d started: %{public}s",
                        cfg.instanceId.c_str(), static_cast<int>(getpid()), res.c_str());
            if (reply) OH_IPCParcel_WriteString(reply, res.c_str());
            return 0;
        }
        case kCmdStop: {
            OH_LOG_WARN(LOG_APP, "Daemon[%{public}s] pid=%{public}d stopping...",
                        g_childInstanceId.c_str(), static_cast<int>(getpid()));
            StopChildFastInputServer();
            ReleaseAllChildWindows();
            std::string res = AndroidRuntime::Instance().Stop();
            if (reply) OH_IPCParcel_WriteString(reply, res.c_str());
            {
                std::lock_guard<std::mutex> lk(g_childLifeMu);
                g_childExitRequested = true;
            }
            g_childLifeCv.notify_all();
            return 0;
        }
        case kCmdFastKill: {
            OH_LOG_WARN(LOG_APP, "Daemon[%{public}s] pid=%{public}d fast kill",
                        g_childInstanceId.c_str(), static_cast<int>(getpid()));
            StopChildFastInputServer();
            AndroidRuntime::Instance().FastKillForExit();
            {
                std::lock_guard<std::mutex> lk(g_childLifeMu);
                g_childExitRequested = true;
            }
            g_childLifeCv.notify_all();
            return 0;
        }
        case kCmdGetStatus: {
            bool syncTel = SafeReadInt(data, 0) != 0;
            std::string json = BuildLocalStatusJson(g_childInstanceId, syncTel);
            if (reply) OH_IPCParcel_WriteString(reply, json.c_str());
            return 0;
        }
        case kCmdAttachSurface: {
            int32_t slot = SafeReadInt(data, 0);
            int32_t w = SafeReadInt(data, 0);
            int32_t h = SafeReadInt(data, 0);
            OHNativeWindow* newWin = nullptr;
            int32_t rc = OH_NativeWindow_ReadFromParcel(const_cast<OHIPCParcel*>(data), &newWin);
            if (rc != 0 || !newWin || slot < 0 || slot >= SVBOX_GFX_MAX_DISPLAYS) {
                if (newWin) OH_NativeWindow_DestroyNativeWindow(newWin);
                if (reply) OH_IPCParcel_WriteInt32(reply, rc != 0 ? rc : -1);
                return 0;
            }
            OHNativeWindow* oldWin = nullptr;
            {
                std::lock_guard<std::mutex> lk(g_childWinMu);
                oldWin = g_childWins[slot];
                g_childWins[slot] = newWin;
            }
            InputBridge::Instance().SetDisplaySurfaceSize(slot, w, h);
            AndroidRuntime::Instance().OnDisplaySurfaceChanged(slot, newWin, w, h);
            AndroidRuntime::Instance().SetDisplayVisible(slot, true);
            if (oldWin && oldWin != newWin) {
                OH_NativeWindow_DestroyNativeWindow(oldWin);
            }
            OH_LOG_WARN(LOG_APP, "Daemon[%{public}s] AttachSurface slot=%{public}d %{public}dx%{public}d OK",
                        g_childInstanceId.c_str(), slot, w, h);
            if (reply) OH_IPCParcel_WriteInt32(reply, 0);
            return 0;
        }
        case kCmdResizeSurface: {
            int32_t slot = SafeReadInt(data, 0);
            int32_t w = SafeReadInt(data, 0);
            int32_t h = SafeReadInt(data, 0);
            if (slot >= 0 && slot < SVBOX_GFX_MAX_DISPLAYS) {
                OHNativeWindow* curWin = nullptr;
                {
                    std::lock_guard<std::mutex> lk(g_childWinMu);
                    curWin = g_childWins[slot];
                }
                InputBridge::Instance().SetDisplaySurfaceSize(slot, w, h);
                if (curWin) {
                    AndroidRuntime::Instance().OnDisplaySurfaceChanged(slot, curWin, w, h);
                }
            }
            if (reply) OH_IPCParcel_WriteInt32(reply, 0);
            return 0;
        }
        case kCmdDetachSurface: {
            int32_t slot = SafeReadInt(data, 0);
            if (slot >= 0 && slot < SVBOX_GFX_MAX_DISPLAYS) {
                OHNativeWindow* oldWin = nullptr;
                {
                    std::lock_guard<std::mutex> lk(g_childWinMu);
                    oldWin = g_childWins[slot];
                    g_childWins[slot] = nullptr;
                }
                AndroidRuntime::Instance().SetDisplayVisible(slot, false);
                if (oldWin) {
                    AndroidRuntime::Instance().OnDisplaySurfaceDestroyed(slot, oldWin);
                    OH_NativeWindow_DestroyNativeWindow(oldWin);
                }
                OH_LOG_WARN(LOG_APP, "Daemon[%{public}s] DetachSurface slot=%{public}d (container stays alive)",
                            g_childInstanceId.c_str(), slot);
            }
            if (reply) OH_IPCParcel_WriteInt32(reply, 0);
            return 0;
        }
        case kCmdSetVisible: {
            int32_t slot = SafeReadInt(data, 0);
            bool vis = SafeReadInt(data, 1) != 0;
            AndroidRuntime::Instance().SetDisplayVisible(slot, vis);
            return 0;
        }
        case kCmdNotifyWindowActive: {
            int32_t slot = SafeReadInt(data, 0);
            bool active = SafeReadInt(data, 1) != 0;
            AndroidRuntime::Instance().OnWindowActiveChanged(slot, active);
            return 0;
        }
        case kCmdSetRefreshRate: {
            int32_t slot = SafeReadInt(data, 0);
            int32_t hz = SafeReadInt(data, 60);
            if (slot == 0) {
                AndroidRuntime::Instance().SetRefreshRate(hz);
            } else {
                GfxstreamBridge::Instance().SetRefreshRate(hz);
            }
            return 0;
        }
        case kCmdSetMuted: {
            bool muted = SafeReadInt(data, 0) != 0;
            AudioBridge::Instance().SetMuted(muted);
            return 0;
        }
        case kCmdSetDisplay0Rot: {
            int32_t rot = SafeReadInt(data, 0);
            InputBridge::Instance().SetDisplay0Rotation(rot);
            return 0;
        }
        case kCmdSetPaused: {
            bool paused = SafeReadInt(data, 0) != 0;
            std::string res = AndroidRuntime::Instance().SetPaused(paused);
            if (reply) OH_IPCParcel_WriteString(reply, res.c_str());
            return 0;
        }
        case kCmdAllocSlot: {
            std::string pkg = SafeReadStr(data);
            int32_t slot = AndroidRuntime::Instance().AllocDisplaySlotForPkg(pkg);
            if (reply) OH_IPCParcel_WriteInt32(reply, slot);
            return 0;
        }
        case kCmdReleaseSlot: {
            int32_t slot = SafeReadInt(data, -1);
            if (slot >= 1) {
                AndroidRuntime::Instance().ReleaseDisplaySlot(slot);
            }
            return 0;
        }
        case kCmdWmRpc: {
            std::string cmd = SafeReadStr(data);
            int32_t timeoutMs = SafeReadInt(data, 15000);
            std::string resp = AndroidRuntime::Instance().WmRpc(cmd, timeoutMs);
            if (reply) OH_IPCParcel_WriteString(reply, resp.c_str());
            return 0;
        }
        case kCmdPollWmEvents: {
            std::string ev = AndroidRuntime::Instance().PollWmEventsJson();
            if (reply) OH_IPCParcel_WriteString(reply, ev.c_str());
            return 0;
        }
        case kCmdGetIconsDir: {
            std::string dir = AndroidRuntime::Instance().IconsHostDir();
            if (reply) OH_IPCParcel_WriteString(reply, dir.c_str());
            return 0;
        }
        case kCmdGetImeState: {
            std::string json = BuildLocalImeStateJson();
            if (reply) OH_IPCParcel_WriteString(reply, json.c_str());
            return 0;
        }
        case kCmdSetHostImeActive: {
            int32_t slot = SafeReadInt(data, 0);
            bool active = SafeReadInt(data, 0) != 0;
            InputBridge::Instance().SetHostImeActive(slot, active);
            return 0;
        }
        case kCmdRunGuestCmd: {
            std::string sh = SafeReadStr(data);
            std::string outPath = SafeReadStr(data);
            bool ok = AndroidRuntime::Instance().RunGuestCmd(sh, outPath);
            if (reply) OH_IPCParcel_WriteInt32(reply, ok ? 1 : 0);
            return 0;
        }
        case kCmdInstallApk: {
            std::string apk = SafeReadStr(data);
            std::string res = AndroidRuntime::Instance().InstallApkSync(apk);
            if (reply) OH_IPCParcel_WriteString(reply, res.c_str());
            return 0;
        }
        case kCmdInstallSharedPkg: {
            std::string dir = SafeReadStr(data);
            std::string res = AndroidRuntime::Instance().InstallSharedPkgSync(dir);
            if (reply) OH_IPCParcel_WriteString(reply, res.c_str());
            return 0;
        }
        case kCmdTouch: {
            int32_t slot = SafeReadInt(data, 0);
            int32_t fingerId = SafeReadInt(data, 0);
            int32_t action = SafeReadInt(data, 0);
            float x = BitsToFloat(SafeReadInt(data, 0));
            float y = BitsToFloat(SafeReadInt(data, 0));
            InputBridge::Instance().InjectTouchForDisplay(slot, fingerId, action, x, y);
            return 0;
        }
        case kCmdTouchFrame: {
            int32_t slot = SafeReadInt(data, 0);
            int32_t cnt = std::clamp<int32_t>(SafeReadInt(data, 0), 0, 10);
            int32_t tsLo = SafeReadInt(data, 0);
            int32_t tsHi = SafeReadInt(data, 0);
            int64_t tsNs = (static_cast<int64_t>(static_cast<uint32_t>(tsHi)) << 32) |
                           static_cast<int64_t>(static_cast<uint32_t>(tsLo));
            InputBridge::TouchPointInput pts[10];
            for (int32_t i = 0; i < cnt; ++i) {
                pts[i].fingerId = SafeReadInt(data, 0);
                pts[i].action = SafeReadInt(data, 1);
                pts[i].x = BitsToFloat(SafeReadInt(data, 0));
                pts[i].y = BitsToFloat(SafeReadInt(data, 0));
            }
            if (cnt > 0) {
                InputBridge::Instance().InjectTouchFrameForDisplay(slot, pts, cnt, tsNs);
            }
            return 0;
        }
        case kCmdMouse: {
            int32_t slot = SafeReadInt(data, 0);
            int32_t action = SafeReadInt(data, 0);
            int32_t button = SafeReadInt(data, 0);
            float x = BitsToFloat(SafeReadInt(data, 0));
            float y = BitsToFloat(SafeReadInt(data, 0));
            if (!InputBridge::Instance().HandleKeymapMouse(slot, action, button, x, y)) {
                InputBridge::Instance().InjectMouseForDisplay(slot, action, button, x, y);
            }
            return 0;
        }
        case kCmdScroll: {
            int32_t slot = SafeReadInt(data, 0);
            float x = BitsToFloat(SafeReadInt(data, 0));
            float y = BitsToFloat(SafeReadInt(data, 0));
            float dy = BitsToFloat(SafeReadInt(data, 0));
            InputBridge::Instance().InjectScrollForDisplay(slot, x, y, dy);
            return 0;
        }
        case kCmdAxis: {
            int32_t slot = SafeReadInt(data, 0);
            float x = BitsToFloat(SafeReadInt(data, 0));
            float y = BitsToFloat(SafeReadInt(data, 0));
            float dx = BitsToFloat(SafeReadInt(data, 0));
            float dy = BitsToFloat(SafeReadInt(data, 0));
            float pinch = BitsToFloat(SafeReadInt(data, 0));
            int32_t axisAction = SafeReadInt(data, 0);
            int32_t sourceType = SafeReadInt(data, 0);
            InputBridge::Instance().InjectAxisForDisplay(slot, x, y, dx, dy, pinch, axisAction, sourceType);
            return 0;
        }
        case kCmdOhosKey: {
            int32_t slot = SafeReadInt(data, 0);
            int32_t keyCode = SafeReadInt(data, 0);
            bool down = SafeReadInt(data, 0) != 0;
            if (!InputBridge::Instance().ShouldSuppressKeyForHostIme(slot, keyCode, down)) {
                bool imeActive = InputBridge::Instance().IsHostImeActive(slot);
                if (imeActive || !InputBridge::Instance().HandleKeymapKey(slot, keyCode, down)) {
                    InputBridge::Instance().InjectOhosKey(keyCode, down);
                }
            }
            return 0;
        }
        case kCmdNavKey: {
            std::string key = SafeReadStr(data);
            DispatchLocalNavKey(key);
            return 0;
        }
        case kCmdNormTouch: {
            int32_t slot = SafeReadInt(data, 0);
            int32_t fingerId = SafeReadInt(data, 0);
            int32_t action = SafeReadInt(data, 0);
            float nx = BitsToFloat(SafeReadInt(data, 0));
            float ny = BitsToFloat(SafeReadInt(data, 0));
            InputBridge::Instance().InjectNormalizedTouch(slot, fingerId, action, nx, ny);
            return 0;
        }
        case kCmdSetKeymap: {
            int32_t slot = SafeReadInt(data, 0);
            bool enabled = SafeReadInt(data, 0) != 0;
            std::string rules = SafeReadStr(data);
            InputBridge::Instance().SetKeymapConfig(slot, enabled, rules);
            return 0;
        }
        case kCmdReleaseAllKeys: {
            InputBridge::Instance().ReleaseAllKeys();
            return 0;
        }
        default:
            return 0;
    }
}

// ==================== PARENT-SIDE DAEMON MANAGER STATE ====================

struct SurfaceOp {
    enum Kind { Attach, Resize, Detach } kind = Attach;
    int32_t slot = 0;
    OHNativeWindow* win = nullptr; // owned ref for Attach
    int32_t w = 0;
    int32_t h = 0;
};

struct DaemonEntry {
    std::string instanceId;
    bool isLocal = false;
    OHIPCRemoteProxy* proxy = nullptr;
    pid_t childPid = 0;
    std::atomic<bool> alive{true};
    std::atomic<bool> autoHealing{false};
    svbox_daemon::StartConfig startCfg;
    std::atomic<int> fastInFd{-1};
    std::string fastInPath;

    void ConnectFastInput(const std::string& path) {
        fastInPath = path;
        if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) return;
        int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) return;
        int sndBuf = 262144;
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndBuf, sizeof(sndBuf));
        struct sockaddr_un sa = {};
        sa.sun_family = AF_UNIX;
        std::strncpy(sa.sun_path, path.c_str(), sizeof(sa.sun_path) - 1);
        if (connect(fd, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) == 0) {
            int old = fastInFd.exchange(fd);
            if (old >= 0) close(old);
        } else {
            close(fd);
        }
    }

    bool TrySendFastPacket(const FastInputPacket& pkt, size_t len) {
        int fd = fastInFd.load(std::memory_order_acquire);
        if (fd < 0) return false;
        ssize_t w = send(fd, &pkt, len, MSG_DONTWAIT | MSG_NOSIGNAL);
        return w == static_cast<ssize_t>(len);
    }

    // Ordered per-daemon surface worker so Attach/Resize/Detach never block ArkUI
    // and never reorder against each other.
    std::mutex opMu;
    std::condition_variable opCv;
    std::deque<SurfaceOp> opQueue;
    bool workerStop = false;
    std::thread worker;

    void StartWorker() {
        worker = std::thread([this]() {
            while (true) {
                SurfaceOp op;
                {
                    std::unique_lock<std::mutex> lk(opMu);
                    opCv.wait(lk, [this]() { return workerStop || !opQueue.empty(); });
                    if (workerStop && opQueue.empty()) break;
                    op = opQueue.front();
                    opQueue.pop_front();
                }
                if (alive.load()) {
                    ExecuteSurfaceOp(op);
                }
                if (op.win) {
                    OH_NativeWindow_NativeObjectUnreference(op.win);
                }
            }
        });
    }

    void ExecuteSurfaceOp(const SurfaceOp& op) {
        if (isLocal) {
            if (op.kind == SurfaceOp::Attach && op.win) {
                InputBridge::Instance().SetDisplaySurfaceSize(op.slot, op.w, op.h);
                AndroidRuntime::Instance().OnDisplaySurfaceChanged(op.slot, op.win, op.w, op.h);
                AndroidRuntime::Instance().SetDisplayVisible(op.slot, true);
            } else if (op.kind == SurfaceOp::Resize) {
                InputBridge::Instance().SetDisplaySurfaceSize(op.slot, op.w, op.h);
            } else if (op.kind == SurfaceOp::Detach) {
                AndroidRuntime::Instance().SetDisplayVisible(op.slot, false);
                AndroidRuntime::Instance().OnDisplaySurfaceDestroyed(op.slot, nullptr);
            }
            return;
        }
        if (!proxy) return;
        OH_IPC_MessageOption syncOpt{OH_IPC_REQUEST_MODE_SYNC, 0, nullptr};
        OHIPCParcel* req = OH_IPCParcel_Create();
        OHIPCParcel* rep = OH_IPCParcel_Create();
        if (op.kind == SurfaceOp::Attach && op.win) {
            OH_IPCParcel_WriteInt32(req, op.slot);
            OH_IPCParcel_WriteInt32(req, op.w);
            OH_IPCParcel_WriteInt32(req, op.h);
            if (OH_NativeWindow_WriteToParcel(op.win, req) == 0) {
                int rc = OH_IPCRemoteProxy_SendRequest(proxy, kCmdAttachSurface, req, rep, &syncOpt);
                if (rc != 0) {
                    OH_LOG_WARN(LOG_APP, "AttachSurface[%{public}s] slot=%{public}d IPC err=%{public}d",
                                instanceId.c_str(), op.slot, rc);
                }
            }
        } else if (op.kind == SurfaceOp::Resize) {
            OH_IPCParcel_WriteInt32(req, op.slot);
            OH_IPCParcel_WriteInt32(req, op.w);
            OH_IPCParcel_WriteInt32(req, op.h);
            OH_IPCRemoteProxy_SendRequest(proxy, kCmdResizeSurface, req, rep, &syncOpt);
        } else if (op.kind == SurfaceOp::Detach) {
            OH_IPCParcel_WriteInt32(req, op.slot);
            OH_IPCRemoteProxy_SendRequest(proxy, kCmdDetachSurface, req, rep, &syncOpt);
        }
        OH_IPCParcel_Destroy(req);
        OH_IPCParcel_Destroy(rep);
    }

    void StopWorkerAndDestroy() {
        {
            std::lock_guard<std::mutex> lk(opMu);
            workerStop = true;
            while (!opQueue.empty()) {
                if (opQueue.front().win) {
                    OH_NativeWindow_NativeObjectUnreference(opQueue.front().win);
                }
                opQueue.pop_front();
            }
        }
        opCv.notify_all();
        if (worker.joinable()) worker.join();
        int ffd = fastInFd.exchange(-1);
        if (ffd >= 0) {
            close(ffd);
        }
        if (proxy) {
            OH_IPCRemoteProxy_Destroy(proxy);
            proxy = nullptr;
        }
    }

    ~DaemonEntry() {
        StopWorkerAndDestroy();
    }
};

struct ActiveSurface {
    OHNativeWindow* win = nullptr;
    int32_t w = 0;
    int32_t h = 0;
};

std::string SurfaceKey(const std::string& instanceId, int32_t slot) {
    return instanceId + "#" + std::to_string(slot);
}

std::mutex g_mgrMu;
std::unordered_map<std::string, std::shared_ptr<DaemonEntry>> g_daemons;
std::unordered_map<std::string, ActiveSurface> g_surfaces;
struct AutoHealState {
    int count = 0;
    std::chrono::steady_clock::time_point lastTs{};
};
std::unordered_map<std::string, AutoHealState> g_autoHeal;
std::string g_defaultInstanceId = "inst_0";

// Serialized spawn handshake for OH_Ability_CreateNativeChildProcess
std::mutex g_spawnSerializeMu;
std::mutex g_spawnCbMu;
std::condition_variable g_spawnCbCv;
bool g_spawnDone = false;
int g_spawnErr = -1;
OHIPCRemoteProxy* g_spawnProxy = nullptr;

void OnNativeChildProcessStartedCB(int errCode, OHIPCRemoteProxy* remoteProxy) {
    {
        std::lock_guard<std::mutex> lk(g_spawnCbMu);
        g_spawnErr = errCode;
        g_spawnProxy = remoteProxy;
        g_spawnDone = true;
    }
    g_spawnCbCv.notify_all();
}

std::shared_ptr<DaemonEntry> LookupDaemon(const std::string& instanceId) {
    std::lock_guard<std::mutex> lk(g_mgrMu);
    std::string id = instanceId.empty() ? g_defaultInstanceId : instanceId;
    auto it = g_daemons.find(id);
    if (it != g_daemons.end() && it->second && it->second->alive.load()) {
        return it->second;
    }
    return nullptr;
}

bool SendSync(const std::shared_ptr<DaemonEntry>& d, uint32_t code,
              OHIPCParcel* req, OHIPCParcel* rep) {
    if (!d || d->isLocal || !d->proxy || !d->alive.load()) return false;
    OH_IPC_MessageOption opt{OH_IPC_REQUEST_MODE_SYNC, 0, nullptr};
    int rc = OH_IPCRemoteProxy_SendRequest(d->proxy, code, req, rep, &opt);
    if (rc != 0) {
        if (rc == 1901002 || rc == -1) {
            d->alive.store(false);
        }
        return false;
    }
    return true;
}

void SendAsync(const std::shared_ptr<DaemonEntry>& d, uint32_t code, OHIPCParcel* req) {
    if (!d || d->isLocal || !d->proxy || !d->alive.load()) return;
    OH_IPC_MessageOption opt{OH_IPC_REQUEST_MODE_ASYNC, 0, nullptr};
    int rc = OH_IPCRemoteProxy_SendRequest(d->proxy, code, req, nullptr, &opt);
    if (rc == 1901002) {
        d->alive.store(false);
    }
}

} // namespace

// ==================== NATIVE CHILD PROCESS ENTRYPOINTS ====================

extern "C" {

__attribute__((visibility("default")))
OHIPCRemoteStub* NativeChildProcess_OnConnect() {
    char vaConflict[256] = {};
    int vaRc = ReserveSvboxExecVaWindows(vaConflict, sizeof(vaConflict));
    OH_LOG_WARN(LOG_APP, "NativeChildProcess_OnConnect pid=%{public}d vaReserve=%{public}s%{public}s",
                static_cast<int>(getpid()),
                vaRc == 0 ? "OK" : "COLLISION:",
                vaRc == 0 ? "" : vaConflict);
    return OH_IPCRemoteStub_Create("svbox.daemon.v1", OnDaemonRemoteRequest, nullptr, nullptr);
}

__attribute__((visibility("default")))
void NativeChildProcess_MainProc() {
    OH_LOG_WARN(LOG_APP, "NativeChildProcess_MainProc entered pid=%{public}d", static_cast<int>(getpid()));
    std::unique_lock<std::mutex> lk(g_childLifeMu);
    g_childLifeCv.wait(lk, []() { return g_childExitRequested; });
    OH_LOG_WARN(LOG_APP, "NativeChildProcess_MainProc exiting pid=%{public}d", static_cast<int>(getpid()));
}

} // extern "C"

// ==================== DAEMON MANAGER IMPLEMENTATION ====================

namespace svbox_daemon {

DaemonManager& DaemonManager::Instance() {
    static DaemonManager inst;
    return inst;
}

std::string DaemonManager::DefaultInstanceId() const {
    std::lock_guard<std::mutex> lk(g_mgrMu);
    return g_defaultInstanceId;
}

void DaemonManager::SetDefaultInstanceId(const std::string& instanceId) {
    if (instanceId.empty()) return;
    std::lock_guard<std::mutex> lk(g_mgrMu);
    g_defaultInstanceId = instanceId;
}

bool DaemonManager::IsRunning(const std::string& instanceId) const {
    auto d = LookupDaemon(instanceId);
    if (!d) return false;
    if (d->isLocal) return AndroidRuntime::Instance().IsRunning();
    return d->alive.load();
}

std::string DaemonManager::StartInstance(const StartConfig& cfg) {
    const std::string id = cfg.instanceId.empty() ? "inst_0" : cfg.instanceId;
    if (auto existing = LookupDaemon(id)) {
        ReattachPendingSurfaces(id);
        return "Already running (" + id + ")";
    }

    // Apply requested execution mode ("native" | "hybrid_jit") BEFORE deciding child-process strategy.
    svbox_phone::SetExecutionMode(cfg.executionMode.empty() ? "native" : cfg.executionMode);

    // Spawn a dedicated headless NativeChildProcess (PC / Tablet Tier 1).
    // Retry transparently if appspawn ASLR placed a protected kernel/device VMA
    // ([vdso]/[shmm]/[kshare]//dev/*) inside svbox's fixed 0x3f_0000_0000 window.
    int spawnErr = -1;
    for (int vaAttempt = 0; vaAttempt < 4; ++vaAttempt) {
        OHIPCRemoteProxy* proxy = nullptr;
        spawnErr = -1;
        {
            std::lock_guard<std::mutex> serLk(g_spawnSerializeMu);
            {
                std::lock_guard<std::mutex> cbLk(g_spawnCbMu);
                g_spawnDone = false;
                g_spawnErr = -1;
                g_spawnProxy = nullptr;
            }
            int initRc = OH_Ability_CreateNativeChildProcess("libentry.so", OnNativeChildProcessStartedCB);
            if (initRc == 0) {
                std::unique_lock<std::mutex> cbLk(g_spawnCbMu);
                if (g_spawnCbCv.wait_for(cbLk, std::chrono::seconds(8), []() { return g_spawnDone; })) {
                    spawnErr = g_spawnErr;
                    proxy = g_spawnProxy;
                }
            } else {
                spawnErr = initRc;
            }
        }

        if (spawnErr != 0 || proxy == nullptr) {
            break;
        }

        auto entry = std::make_shared<DaemonEntry>();
        entry->instanceId = id;
        entry->isLocal = false;
        entry->startCfg = cfg;
        entry->proxy = proxy;
        entry->StartWorker();

        // Query child PID
        OHIPCParcel* pReq = OH_IPCParcel_Create();
        OHIPCParcel* pRep = OH_IPCParcel_Create();
        if (SendSync(entry, kCmdGetPid, pReq, pRep)) {
            entry->childPid = static_cast<pid_t>(SafeReadInt(pRep, 0));
        }
        OH_IPCParcel_Destroy(pReq);
        OH_IPCParcel_Destroy(pRep);

        // Start Android container inside headless child daemon
        OHIPCParcel* req = OH_IPCParcel_Create();
        OHIPCParcel* rep = OH_IPCParcel_Create();
        WriteStartConfigToParcel(req, cfg);
        std::string res = "Failed to start daemon";
        if (SendSync(entry, kCmdStart, req, rep)) {
            res = SafeReadStr(rep);
        }
        OH_IPCParcel_Destroy(req);
        OH_IPCParcel_Destroy(rep);

        if (res.rfind("ERR_VA_COLLISION:", 0) == 0 && vaAttempt < 3) {
            OH_LOG_WARN(LOG_APP,
                        "Daemon[%{public}s] pid=%{public}d hit VA collision (%{public}s); respawning fresh child (%{public}d/3)",
                        id.c_str(), static_cast<int>(entry->childPid), res.c_str(), vaAttempt + 1);
            entry->alive.store(false);
            entry->StopWorkerAndDestroy();
            continue;
        }

        entry->ConnectFastInput(MakeFastInputSockPath(cfg.sandboxTempDir, id));
        {
            std::lock_guard<std::mutex> lk(g_mgrMu);
            g_daemons[id] = entry;
            g_defaultInstanceId = id;
        }
        ReattachPendingSurfaces(id);
        OH_LOG_WARN(LOG_APP, "Started remote NativeChildProcess daemon[%{public}s] pid=%{public}d -> %{public}s",
                    id.c_str(), static_cast<int>(entry->childPid), res.c_str());
        return res;
    }

    auto entry = std::make_shared<DaemonEntry>();
    entry->instanceId = id;

    // Fallback to in-process single-container mode (Phone / Foldable where NativeChildProcess returns 801)
    OH_LOG_WARN(LOG_APP, "NativeChildProcess unavailable (err=%{public}d), falling back to local runtime for %{public}s",
                spawnErr, id.c_str());
    entry->isLocal = true;
    entry->childPid = getpid();
    entry->StartWorker();
    std::string res = StartLocalRuntime(cfg);
    {
        std::lock_guard<std::mutex> lk(g_mgrMu);
        g_daemons[id] = entry;
        g_defaultInstanceId = id;
    }
    ReattachPendingSurfaces(id);
    return res;
}

std::string DaemonManager::StopInstance(const std::string& instanceId) {
    std::shared_ptr<DaemonEntry> entry;
    {
        std::lock_guard<std::mutex> lk(g_mgrMu);
        auto it = g_daemons.find(instanceId);
        if (it != g_daemons.end()) {
            entry = it->second;
            g_daemons.erase(it);
        }
    }
    if (!entry) return "Not running";

    std::string res = "Stopped";
    if (entry->isLocal) {
        res = AndroidRuntime::Instance().Stop();
    } else if (entry->proxy && entry->alive.load()) {
        OHIPCParcel* req = OH_IPCParcel_Create();
        OHIPCParcel* rep = OH_IPCParcel_Create();
        if (SendSync(entry, kCmdStop, req, rep)) {
            res = SafeReadStr(rep);
        }
        OH_IPCParcel_Destroy(req);
        OH_IPCParcel_Destroy(rep);
    }
    entry->alive.store(false);
    entry->StopWorkerAndDestroy();
    return res;
}

void DaemonManager::FastKillAll() {
    std::vector<std::shared_ptr<DaemonEntry>> all;
    {
        std::lock_guard<std::mutex> lk(g_mgrMu);
        for (auto& kv : g_daemons) {
            if (kv.second) all.push_back(kv.second);
        }
        g_daemons.clear();
    }
    for (auto& e : all) {
        if (e->isLocal) {
            AndroidRuntime::Instance().FastKillForExit();
        } else if (e->proxy && e->alive.load()) {
            OHIPCParcel* req = OH_IPCParcel_Create();
            SendAsync(e, kCmdFastKill, req);
            OH_IPCParcel_Destroy(req);
        }
        e->alive.store(false);
    }
}

std::string DaemonManager::GetStatusJson(const std::string& instanceId, bool syncTelemetry) {
    auto d = LookupDaemon(instanceId);
    if (!d) {
        return std::string("{\"instanceId\":\"") + JsonEscape(instanceId) + "\",\"running\":false}";
    }
    if (d->isLocal) {
        return BuildLocalStatusJson(d->instanceId, syncTelemetry);
    }
    OHIPCParcel* req = OH_IPCParcel_Create();
    OHIPCParcel* rep = OH_IPCParcel_Create();
    OH_IPCParcel_WriteInt32(req, syncTelemetry ? 1 : 0);
    std::string out = std::string("{\"instanceId\":\"") + JsonEscape(d->instanceId) + "\",\"running\":false}";
    if (SendSync(d, kCmdGetStatus, req, rep)) {
        out = SafeReadStr(rep);
    }
    OH_IPCParcel_Destroy(req);
    OH_IPCParcel_Destroy(rep);
    if (out.find("ERR_UEXEC_RESPAWN:") != std::string::npos) {
        bool allowHeal = false;
        int attemptNum = 0;
        {
            std::lock_guard<std::mutex> lk(g_mgrMu);
            auto& hs = g_autoHeal[d->instanceId];
            auto now = std::chrono::steady_clock::now();
            if (hs.count > 0 &&
                std::chrono::duration_cast<std::chrono::seconds>(now - hs.lastTs).count() > 60) {
                hs.count = 0;
            }
            if (hs.count < 2) {
                if (!d->autoHealing.exchange(true)) {
                    hs.count++;
                    hs.lastTs = now;
                    allowHeal = true;
                    attemptNum = hs.count;
                } else {
                    // Already healing in background thread
                    return std::string("{\"instanceId\":\"") + JsonEscape(d->instanceId) +
                           "\",\"running\":true,\"wmAgentReady\":false,\"status\":\"正在自动恢复系统核心...\"}";
                }
            }
        }
        if (allowHeal) {
            std::string healId = d->instanceId;
            svbox_daemon::StartConfig healCfg = d->startCfg;
            OH_LOG_WARN(LOG_APP,
                        "Daemon[%{public}s] pid=%{public}d hit uexec boot exit; auto-healing with fresh child (%{public}d/2)",
                        healId.c_str(), static_cast<int>(d->childPid), attemptNum);
            std::thread([healId, healCfg]() {
                DaemonManager::Instance().StopInstance(healId);
                DaemonManager::Instance().StartInstance(healCfg);
            }).detach();
            return std::string("{\"instanceId\":\"") + JsonEscape(d->instanceId) +
                   "\",\"running\":true,\"wmAgentReady\":false,\"status\":\"正在自动恢复系统核心...\"}";
        }
        // Budget exhausted — surface normal user-facing error
        size_t pos = out.find("ERR_UEXEC_RESPAWN:");
        if (pos != std::string::npos) {
            size_t endQ = out.find('"', pos);
            if (endQ != std::string::npos) {
                out.replace(pos, endQ - pos, "Zygote64 启动异常退出，请点击重启设备");
            }
        }
    }
    return out;
}

std::string DaemonManager::ListRunningJson() {
    std::vector<std::shared_ptr<DaemonEntry>> entries;
    std::vector<std::string> deadIds;
    {
        std::lock_guard<std::mutex> lk(g_mgrMu);
        for (auto& kv : g_daemons) {
            if (kv.second && kv.second->alive.load()) {
                entries.push_back(kv.second);
            } else {
                deadIds.push_back(kv.first);
            }
        }
        for (const auto& dead : deadIds) {
            g_daemons.erase(dead);
        }
    }
    std::ostringstream oss;
    oss << "[";
    bool first = true;
    for (auto& d : entries) {
        std::string st = GetStatusJson(d->instanceId, false);
        if (st.find("\"running\":true") == std::string::npos) {
            continue;
        }
        if (!first) oss << ",";
        first = false;
        oss << st;
    }
    oss << "]";
    return oss.str();
}

void DaemonManager::EnqueueSurfaceAttach(const std::string& instanceId, int32_t slot,
                                         OHNativeWindow* window, int32_t w, int32_t h) {
    auto d = LookupDaemon(instanceId);
    if (!d || !window) return;
    OH_NativeWindow_NativeObjectReference(window);
    SurfaceOp op;
    op.kind = SurfaceOp::Attach;
    op.slot = slot;
    op.win = window;
    op.w = w;
    op.h = h;
    {
        std::lock_guard<std::mutex> lk(d->opMu);
        d->opQueue.push_back(op);
    }
    d->opCv.notify_one();
}

void DaemonManager::EnqueueSurfaceResize(const std::string& instanceId, int32_t slot,
                                         int32_t w, int32_t h) {
    auto d = LookupDaemon(instanceId);
    if (!d) return;
    SurfaceOp op;
    op.kind = SurfaceOp::Resize;
    op.slot = slot;
    op.w = w;
    op.h = h;
    {
        std::lock_guard<std::mutex> lk(d->opMu);
        d->opQueue.push_back(op);
    }
    d->opCv.notify_one();
}

void DaemonManager::EnqueueSurfaceDetach(const std::string& instanceId, int32_t slot) {
    auto d = LookupDaemon(instanceId);
    if (!d) return;
    SurfaceOp op;
    op.kind = SurfaceOp::Detach;
    op.slot = slot;
    {
        std::lock_guard<std::mutex> lk(d->opMu);
        d->opQueue.push_back(op);
    }
    d->opCv.notify_one();
}

void DaemonManager::ReattachPendingSurfaces(const std::string& instanceId) {
    struct Pending { int32_t slot; OHNativeWindow* win; int32_t w; int32_t h; };
    std::vector<Pending> list;
    const std::string prefix = instanceId + "#";
    {
        std::lock_guard<std::mutex> lk(g_mgrMu);
        for (auto& kv : g_surfaces) {
            if (kv.first.rfind(prefix, 0) == 0 && kv.second.win) {
                int32_t slot = std::atoi(kv.first.c_str() + prefix.size());
                OH_NativeWindow_NativeObjectReference(kv.second.win);
                list.push_back({slot, kv.second.win, kv.second.w, kv.second.h});
            }
        }
    }
    for (auto& p : list) {
        EnqueueSurfaceAttach(instanceId, p.slot, p.win, p.w, p.h);
        OH_NativeWindow_NativeObjectUnreference(p.win);
    }
}

void DaemonManager::OnXComponentSurfaceCreated(const std::string& instanceId, int32_t slot,
                                               OHNativeWindow* window, int32_t w, int32_t h) {
    if (!window) return;
    const std::string id = instanceId.empty() ? DefaultInstanceId() : instanceId;
    const std::string key = SurfaceKey(id, slot);
    OHNativeWindow* oldWin = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mgrMu);
        auto it = g_surfaces.find(key);
        if (it != g_surfaces.end()) {
            oldWin = it->second.win;
        }
        OH_NativeWindow_NativeObjectReference(window);
        g_surfaces[key] = {window, w, h};
    }
    if (oldWin) {
        OH_NativeWindow_NativeObjectUnreference(oldWin);
    }
    EnqueueSurfaceAttach(id, slot, window, w, h);
}

void DaemonManager::OnXComponentSurfaceChanged(const std::string& instanceId, int32_t slot,
                                               OHNativeWindow* window, int32_t w, int32_t h) {
    if (!window) return;
    const std::string id = instanceId.empty() ? DefaultInstanceId() : instanceId;
    const std::string key = SurfaceKey(id, slot);
    bool isNewWindow = false;
    OHNativeWindow* oldWin = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mgrMu);
        auto it = g_surfaces.find(key);
        if (it == g_surfaces.end() || it->second.win != window) {
            isNewWindow = true;
            if (it != g_surfaces.end()) oldWin = it->second.win;
            OH_NativeWindow_NativeObjectReference(window);
            g_surfaces[key] = {window, w, h};
        } else {
            it->second.w = w;
            it->second.h = h;
        }
    }
    if (oldWin) {
        OH_NativeWindow_NativeObjectUnreference(oldWin);
    }
    if (isNewWindow) {
        EnqueueSurfaceAttach(id, slot, window, w, h);
    } else {
        EnqueueSurfaceResize(id, slot, w, h);
    }
}

void DaemonManager::OnXComponentSurfaceDestroyed(const std::string& instanceId, int32_t slot,
                                                 OHNativeWindow* window) {
    const std::string id = instanceId.empty() ? DefaultInstanceId() : instanceId;
    const std::string key = SurfaceKey(id, slot);
    OHNativeWindow* removed = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mgrMu);
        auto it = g_surfaces.find(key);
        if (it == g_surfaces.end()) return;
        // Guard against race when migrating live surface from Multi-Open Wall <-> Standalone Window
        if (window != nullptr && it->second.win != window) return;
        removed = it->second.win;
        g_surfaces.erase(it);
    }
    if (removed) {
        OH_NativeWindow_NativeObjectUnreference(removed);
    }
    EnqueueSurfaceDetach(id, slot);
}

void DaemonManager::SetDisplayVisible(const std::string& instanceId, int32_t slot, bool visible) {
    auto d = LookupDaemon(instanceId);
    if (!d) return;
    if (d->isLocal) {
        AndroidRuntime::Instance().SetDisplayVisible(slot, visible);
        return;
    }
    OHIPCParcel* req = OH_IPCParcel_Create();
    OH_IPCParcel_WriteInt32(req, slot);
    OH_IPCParcel_WriteInt32(req, visible ? 1 : 0);
    SendAsync(d, kCmdSetVisible, req);
    OH_IPCParcel_Destroy(req);
}

void DaemonManager::NotifyWindowActive(const std::string& instanceId, int32_t slot, bool active) {
    auto d = LookupDaemon(instanceId);
    if (!d) return;
    if (d->isLocal) {
        AndroidRuntime::Instance().OnWindowActiveChanged(slot, active);
        return;
    }
    OHIPCParcel* req = OH_IPCParcel_Create();
    OH_IPCParcel_WriteInt32(req, slot);
    OH_IPCParcel_WriteInt32(req, active ? 1 : 0);
    SendAsync(d, kCmdNotifyWindowActive, req);
    OH_IPCParcel_Destroy(req);
}

void DaemonManager::SetRefreshRate(const std::string& instanceId, int32_t slot, int32_t hz) {
    auto d = LookupDaemon(instanceId);
    if (!d) return;
    if (d->isLocal) {
        if (slot == 0) AndroidRuntime::Instance().SetRefreshRate(hz);
        else GfxstreamBridge::Instance().SetRefreshRate(hz);
        return;
    }
    OHIPCParcel* req = OH_IPCParcel_Create();
    OH_IPCParcel_WriteInt32(req, slot);
    OH_IPCParcel_WriteInt32(req, hz);
    SendAsync(d, kCmdSetRefreshRate, req);
    OH_IPCParcel_Destroy(req);
}

void DaemonManager::SetMuted(const std::string& instanceId, bool muted) {
    auto d = LookupDaemon(instanceId);
    if (!d) return;
    if (d->isLocal) {
        AudioBridge::Instance().SetMuted(muted);
        return;
    }
    OHIPCParcel* req = OH_IPCParcel_Create();
    OH_IPCParcel_WriteInt32(req, muted ? 1 : 0);
    SendAsync(d, kCmdSetMuted, req);
    OH_IPCParcel_Destroy(req);
}

void DaemonManager::SetDisplay0Rotation(const std::string& instanceId, int32_t rot) {
    auto d = LookupDaemon(instanceId);
    if (!d) return;
    if (d->isLocal) {
        InputBridge::Instance().SetDisplay0Rotation(rot);
        return;
    }
    OHIPCParcel* req = OH_IPCParcel_Create();
    OH_IPCParcel_WriteInt32(req, rot);
    SendAsync(d, kCmdSetDisplay0Rot, req);
    OH_IPCParcel_Destroy(req);
}

std::string DaemonManager::SetPaused(const std::string& instanceId, bool paused) {
    auto d = LookupDaemon(instanceId);
    if (!d) return "Not running";
    if (d->isLocal) return AndroidRuntime::Instance().SetPaused(paused);
    OHIPCParcel* req = OH_IPCParcel_Create();
    OHIPCParcel* rep = OH_IPCParcel_Create();
    OH_IPCParcel_WriteInt32(req, paused ? 1 : 0);
    std::string out = "Error";
    if (SendSync(d, kCmdSetPaused, req, rep)) out = SafeReadStr(rep);
    OH_IPCParcel_Destroy(req);
    OH_IPCParcel_Destroy(rep);
    return out;
}

int32_t DaemonManager::AllocDisplaySlot(const std::string& instanceId, const std::string& pkg) {
    auto d = LookupDaemon(instanceId);
    if (!d) return -1;
    if (d->isLocal) return AndroidRuntime::Instance().AllocDisplaySlotForPkg(pkg);
    OHIPCParcel* req = OH_IPCParcel_Create();
    OHIPCParcel* rep = OH_IPCParcel_Create();
    OH_IPCParcel_WriteString(req, pkg.c_str());
    int32_t slot = -1;
    if (SendSync(d, kCmdAllocSlot, req, rep)) slot = SafeReadInt(rep, -1);
    OH_IPCParcel_Destroy(req);
    OH_IPCParcel_Destroy(rep);
    return slot;
}

void DaemonManager::ReleaseDisplaySlot(const std::string& instanceId, int32_t slot) {
    auto d = LookupDaemon(instanceId);
    if (!d || slot < 1) return;
    if (d->isLocal) {
        AndroidRuntime::Instance().ReleaseDisplaySlot(slot);
        return;
    }
    OHIPCParcel* req = OH_IPCParcel_Create();
    OH_IPCParcel_WriteInt32(req, slot);
    SendAsync(d, kCmdReleaseSlot, req);
    OH_IPCParcel_Destroy(req);
}

std::string DaemonManager::WmRpc(const std::string& instanceId, const std::string& cmd, int32_t timeoutMs) {
    auto d = LookupDaemon(instanceId);
    if (!d) return "{\"ok\":false,\"error\":\"daemon not running\"}";
    if (d->isLocal) return AndroidRuntime::Instance().WmRpc(cmd, timeoutMs);
    OHIPCParcel* req = OH_IPCParcel_Create();
    OHIPCParcel* rep = OH_IPCParcel_Create();
    OH_IPCParcel_WriteString(req, cmd.c_str());
    OH_IPCParcel_WriteInt32(req, timeoutMs);
    std::string out = "{\"ok\":false,\"error\":\"ipc failed\"}";
    if (SendSync(d, kCmdWmRpc, req, rep)) out = SafeReadStr(rep);
    OH_IPCParcel_Destroy(req);
    OH_IPCParcel_Destroy(rep);
    return out;
}

std::string DaemonManager::PollWmEventsJson(const std::string& instanceId) {
    auto d = LookupDaemon(instanceId);
    if (!d) return "[]";
    if (d->isLocal) return AndroidRuntime::Instance().PollWmEventsJson();
    OHIPCParcel* req = OH_IPCParcel_Create();
    OHIPCParcel* rep = OH_IPCParcel_Create();
    std::string out = "[]";
    if (SendSync(d, kCmdPollWmEvents, req, rep)) out = SafeReadStr(rep);
    OH_IPCParcel_Destroy(req);
    OH_IPCParcel_Destroy(rep);
    return out;
}

std::string DaemonManager::GetIconsDir(const std::string& instanceId) {
    auto d = LookupDaemon(instanceId);
    if (!d) return "";
    if (d->isLocal) return AndroidRuntime::Instance().IconsHostDir();
    OHIPCParcel* req = OH_IPCParcel_Create();
    OHIPCParcel* rep = OH_IPCParcel_Create();
    std::string out;
    if (SendSync(d, kCmdGetIconsDir, req, rep)) out = SafeReadStr(rep);
    OH_IPCParcel_Destroy(req);
    OH_IPCParcel_Destroy(rep);
    return out;
}

std::string DaemonManager::GetImeStateJson(const std::string& instanceId) {
    auto d = LookupDaemon(instanceId);
    if (!d) return "{\"active\":false}";
    if (d->isLocal) return BuildLocalImeStateJson();
    OHIPCParcel* req = OH_IPCParcel_Create();
    OHIPCParcel* rep = OH_IPCParcel_Create();
    std::string out = "{\"active\":false}";
    if (SendSync(d, kCmdGetImeState, req, rep)) out = SafeReadStr(rep);
    OH_IPCParcel_Destroy(req);
    OH_IPCParcel_Destroy(rep);
    return out;
}

void DaemonManager::SetHostImeActive(const std::string& instanceId, int32_t slot, bool active) {
    auto d = LookupDaemon(instanceId);
    if (!d) return;
    if (d->isLocal) {
        InputBridge::Instance().SetHostImeActive(slot, active);
        return;
    }
    OHIPCParcel* req = OH_IPCParcel_Create();
    OH_IPCParcel_WriteInt32(req, slot);
    OH_IPCParcel_WriteInt32(req, active ? 1 : 0);
    SendAsync(d, kCmdSetHostImeActive, req);
    OH_IPCParcel_Destroy(req);
}

bool DaemonManager::RunGuestCmd(const std::string& instanceId, const std::string& shCmd, const std::string& outPath) {
    auto d = LookupDaemon(instanceId);
    if (!d) return false;
    if (d->isLocal) return AndroidRuntime::Instance().RunGuestCmd(shCmd, outPath);
    OHIPCParcel* req = OH_IPCParcel_Create();
    OHIPCParcel* rep = OH_IPCParcel_Create();
    OH_IPCParcel_WriteString(req, shCmd.c_str());
    OH_IPCParcel_WriteString(req, outPath.c_str());
    bool ok = false;
    if (SendSync(d, kCmdRunGuestCmd, req, rep)) ok = SafeReadInt(rep, 0) != 0;
    OH_IPCParcel_Destroy(req);
    OH_IPCParcel_Destroy(rep);
    return ok;
}

std::string DaemonManager::InstallApkSync(const std::string& instanceId, const std::string& guestApkPath) {
    auto d = LookupDaemon(instanceId);
    if (!d) return "ERROR: daemon not running";
    if (d->isLocal) return AndroidRuntime::Instance().InstallApkSync(guestApkPath);
    OHIPCParcel* req = OH_IPCParcel_Create();
    OHIPCParcel* rep = OH_IPCParcel_Create();
    OH_IPCParcel_WriteString(req, guestApkPath.c_str());
    std::string out = "ERROR: ipc failed";
    if (SendSync(d, kCmdInstallApk, req, rep)) out = SafeReadStr(rep);
    OH_IPCParcel_Destroy(req);
    OH_IPCParcel_Destroy(rep);
    return out;
}

std::string DaemonManager::InstallSharedPkgSync(const std::string& instanceId, const std::string& hostPkgDir) {
    auto d = LookupDaemon(instanceId);
    if (!d) return "ERROR: daemon not running";
    if (d->isLocal) return AndroidRuntime::Instance().InstallSharedPkgSync(hostPkgDir);
    OHIPCParcel* req = OH_IPCParcel_Create();
    OHIPCParcel* rep = OH_IPCParcel_Create();
    OH_IPCParcel_WriteString(req, hostPkgDir.c_str());
    std::string out = "ERROR: ipc failed";
    if (SendSync(d, kCmdInstallSharedPkg, req, rep)) out = SafeReadStr(rep);
    OH_IPCParcel_Destroy(req);
    OH_IPCParcel_Destroy(rep);
    return out;
}

void DaemonManager::SendTouchFrame(const std::string& instanceId, int32_t slot,
                                   const TouchPoint* pts, int32_t count, int64_t timeStampNs) {
    if (!pts || count <= 0) return;
    if (count > 10) count = 10;
    auto d = LookupDaemon(instanceId);
    if (!d) return;
    if (d->isLocal) {
        InputBridge::TouchPointInput loc[10];
        for (int32_t i = 0; i < count; ++i) {
            loc[i].fingerId = pts[i].fingerId;
            loc[i].action = pts[i].action;
            loc[i].x = pts[i].x;
            loc[i].y = pts[i].y;
        }
        InputBridge::Instance().InjectTouchFrameForDisplay(slot, loc, count, timeStampNs);
        return;
    }
    FastInputPacket pkt = {};
    pkt.magic = kFastMagic;
    pkt.kind = kFastTouchFrame;
    pkt.count = static_cast<uint16_t>(count);
    pkt.slot = slot;
    pkt.timeStampNs = timeStampNs;
    pkt.sentMonotonicNs = NowMonotonicNs();
    for (int32_t i = 0; i < count; ++i) {
        pkt.pts[i].fingerId = pts[i].fingerId;
        pkt.pts[i].action = pts[i].action;
        pkt.pts[i].x = pts[i].x;
        pkt.pts[i].y = pts[i].y;
    }
    const size_t bytes = offsetof(FastInputPacket, pts) +
                         static_cast<size_t>(count) * sizeof(FastTouchPointWire);
    if (d->TrySendFastPacket(pkt, bytes)) {
        return;
    }
    OHIPCParcel* req = OH_IPCParcel_Create();
    OH_IPCParcel_WriteInt32(req, slot);
    OH_IPCParcel_WriteInt32(req, count);
    OH_IPCParcel_WriteInt32(req, static_cast<int32_t>(static_cast<uint64_t>(timeStampNs) & 0xffffffffull));
    OH_IPCParcel_WriteInt32(req, static_cast<int32_t>((static_cast<uint64_t>(timeStampNs) >> 32) & 0xffffffffull));
    for (int32_t i = 0; i < count; ++i) {
        OH_IPCParcel_WriteInt32(req, pts[i].fingerId);
        OH_IPCParcel_WriteInt32(req, pts[i].action);
        OH_IPCParcel_WriteInt32(req, FloatToBits(pts[i].x));
        OH_IPCParcel_WriteInt32(req, FloatToBits(pts[i].y));
    }
    SendAsync(d, kCmdTouchFrame, req);
    OH_IPCParcel_Destroy(req);
}

void DaemonManager::SendTouch(const std::string& instanceId, int32_t slot, int32_t fingerId,
                              int32_t action, float x, float y) {
    TouchPoint pt{ fingerId, action, x, y };
    SendTouchFrame(instanceId, slot, &pt, 1, 0);
}

void DaemonManager::SendMouse(const std::string& instanceId, int32_t slot, int32_t action,
                              int32_t button, float x, float y) {
    auto d = LookupDaemon(instanceId);
    if (!d) return;
    if (d->isLocal) {
        if (!InputBridge::Instance().HandleKeymapMouse(slot, action, button, x, y)) {
            InputBridge::Instance().InjectMouseForDisplay(slot, action, button, x, y);
        }
        return;
    }
    FastInputPacket pkt = {};
    pkt.magic = kFastMagic;
    pkt.kind = kFastMouse;
    pkt.slot = slot;
    pkt.arg0 = button;
    pkt.arg1 = action;
    pkt.fx = x;
    pkt.fy = y;
    pkt.sentMonotonicNs = NowMonotonicNs();
    if (d->TrySendFastPacket(pkt, offsetof(FastInputPacket, pts))) {
        return;
    }
    OHIPCParcel* req = OH_IPCParcel_Create();
    OH_IPCParcel_WriteInt32(req, slot);
    OH_IPCParcel_WriteInt32(req, action);
    OH_IPCParcel_WriteInt32(req, button);
    OH_IPCParcel_WriteInt32(req, FloatToBits(x));
    OH_IPCParcel_WriteInt32(req, FloatToBits(y));
    SendAsync(d, kCmdMouse, req);
    OH_IPCParcel_Destroy(req);
}

void DaemonManager::SendScroll(const std::string& instanceId, int32_t slot, float x, float y, float deltaY) {
    auto d = LookupDaemon(instanceId);
    if (!d) return;
    if (d->isLocal) {
        InputBridge::Instance().InjectScrollForDisplay(slot, x, y, deltaY);
        return;
    }
    FastInputPacket pkt = {};
    pkt.magic = kFastMagic;
    pkt.kind = kFastScroll;
    pkt.slot = slot;
    pkt.fx = x;
    pkt.fy = y;
    pkt.fz = deltaY;
    pkt.sentMonotonicNs = NowMonotonicNs();
    if (d->TrySendFastPacket(pkt, offsetof(FastInputPacket, pts))) {
        return;
    }
    OHIPCParcel* req = OH_IPCParcel_Create();
    OH_IPCParcel_WriteInt32(req, slot);
    OH_IPCParcel_WriteInt32(req, FloatToBits(x));
    OH_IPCParcel_WriteInt32(req, FloatToBits(y));
    OH_IPCParcel_WriteInt32(req, FloatToBits(deltaY));
    SendAsync(d, kCmdScroll, req);
    OH_IPCParcel_Destroy(req);
}

void DaemonManager::SendAxis(const std::string& instanceId, int32_t slot, float x, float y,
                             float deltaX, float deltaY, float pinchScale,
                             int32_t axisAction, int32_t sourceType) {
    auto d = LookupDaemon(instanceId);
    if (!d) return;
    if (d->isLocal) {
        InputBridge::Instance().InjectAxisForDisplay(
            slot, x, y, deltaX, deltaY, pinchScale, axisAction, sourceType);
        return;
    }
    FastInputPacket pkt = {};
    pkt.magic = kFastMagic;
    pkt.kind = kFastAxis;
    pkt.slot = slot;
    pkt.arg0 = axisAction;
    pkt.arg1 = sourceType;
    pkt.fx = x;
    pkt.fy = y;
    pkt.fz = deltaY;
    pkt.fx2 = deltaX;
    pkt.fy2 = pinchScale;
    pkt.sentMonotonicNs = NowMonotonicNs();
    if (d->TrySendFastPacket(pkt, offsetof(FastInputPacket, pts))) {
        return;
    }
    OHIPCParcel* req = OH_IPCParcel_Create();
    OH_IPCParcel_WriteInt32(req, slot);
    OH_IPCParcel_WriteInt32(req, FloatToBits(x));
    OH_IPCParcel_WriteInt32(req, FloatToBits(y));
    OH_IPCParcel_WriteInt32(req, FloatToBits(deltaX));
    OH_IPCParcel_WriteInt32(req, FloatToBits(deltaY));
    OH_IPCParcel_WriteInt32(req, FloatToBits(pinchScale));
    OH_IPCParcel_WriteInt32(req, axisAction);
    OH_IPCParcel_WriteInt32(req, sourceType);
    SendAsync(d, kCmdAxis, req);
    OH_IPCParcel_Destroy(req);
}

void DaemonManager::SendOhosKey(const std::string& instanceId, int32_t slot, int32_t keyCode, bool down) {
    auto d = LookupDaemon(instanceId);
    if (!d) return;
    if (d->isLocal) {
        if (!InputBridge::Instance().ShouldSuppressKeyForHostIme(slot, keyCode, down)) {
            bool imeActive = InputBridge::Instance().IsHostImeActive(slot);
            if (imeActive || !InputBridge::Instance().HandleKeymapKey(slot, keyCode, down)) {
                InputBridge::Instance().InjectOhosKey(keyCode, down);
            }
        }
        return;
    }
    FastInputPacket pkt = {};
    pkt.magic = kFastMagic;
    pkt.kind = kFastOhosKey;
    pkt.slot = slot;
    pkt.arg0 = keyCode;
    pkt.arg1 = down ? 1 : 0;
    pkt.sentMonotonicNs = NowMonotonicNs();
    if (d->TrySendFastPacket(pkt, offsetof(FastInputPacket, pts))) {
        return;
    }
    OHIPCParcel* req = OH_IPCParcel_Create();
    OH_IPCParcel_WriteInt32(req, slot);
    OH_IPCParcel_WriteInt32(req, keyCode);
    OH_IPCParcel_WriteInt32(req, down ? 1 : 0);
    SendAsync(d, kCmdOhosKey, req);
    OH_IPCParcel_Destroy(req);
}

void DaemonManager::SendNavKey(const std::string& instanceId, int32_t /*slot*/, const std::string& key) {
    auto d = LookupDaemon(instanceId);
    if (!d) return;
    if (d->isLocal) {
        DispatchLocalNavKey(key);
        return;
    }
    OHIPCParcel* req = OH_IPCParcel_Create();
    OH_IPCParcel_WriteString(req, key.c_str());
    SendAsync(d, kCmdNavKey, req);
    OH_IPCParcel_Destroy(req);
}

void DaemonManager::SendText(const std::string& instanceId, int32_t slot, const std::string& text) {
    if (text.empty()) return;
    // Use WmRpc INPUT_TEXT_B64 or INPUT_TEXT on the target daemon
    WmRpc(instanceId, "INPUT_TEXT " + std::to_string(slot) + " " + text, 3000);
}

void DaemonManager::SendNormalizedTouch(const std::string& instanceId, int32_t slot, int32_t fingerId,
                                        int32_t action, float nx, float ny) {
    auto d = LookupDaemon(instanceId);
    if (!d) return;
    if (d->isLocal) {
        InputBridge::Instance().InjectNormalizedTouch(slot, fingerId, action, nx, ny);
        return;
    }
    OHIPCParcel* req = OH_IPCParcel_Create();
    OH_IPCParcel_WriteInt32(req, slot);
    OH_IPCParcel_WriteInt32(req, fingerId);
    OH_IPCParcel_WriteInt32(req, action);
    OH_IPCParcel_WriteInt32(req, FloatToBits(nx));
    OH_IPCParcel_WriteInt32(req, FloatToBits(ny));
    SendAsync(d, kCmdNormTouch, req);
    OH_IPCParcel_Destroy(req);
}

void DaemonManager::SetKeymapConfig(const std::string& instanceId, int32_t slot, bool enabled,
                                    const std::string& rulesSpec) {
    auto d = LookupDaemon(instanceId);
    if (!d) return;
    if (d->isLocal) {
        InputBridge::Instance().SetKeymapConfig(slot, enabled, rulesSpec);
        return;
    }
    OHIPCParcel* req = OH_IPCParcel_Create();
    OH_IPCParcel_WriteInt32(req, slot);
    OH_IPCParcel_WriteInt32(req, enabled ? 1 : 0);
    OH_IPCParcel_WriteString(req, rulesSpec.c_str());
    SendAsync(d, kCmdSetKeymap, req);
    OH_IPCParcel_Destroy(req);
}

void DaemonManager::ReleaseAllKeys(const std::string& instanceId) {
    auto d = LookupDaemon(instanceId);
    if (!d) return;
    if (d->isLocal) {
        InputBridge::Instance().ReleaseAllKeys();
        return;
    }
    OHIPCParcel* req = OH_IPCParcel_Create();
    SendAsync(d, kCmdReleaseAllKeys, req);
    OH_IPCParcel_Destroy(req);
}

} // namespace svbox_daemon
