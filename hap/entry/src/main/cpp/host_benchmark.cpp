/* SPDX-License-Identifier: MIT */
#include "host_benchmark.h"
#include "bench_core.h"

#include "ohos_bridge/sched_qos.h"
#include "exec_tier_probe.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sstream>
#include <sys/auxv.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace svbox_bench {

svbox_bench_core::BenchResult RunHostIdenticalSuite(const char* ioBaseDir, int hwSha2);

namespace {

double NowMs() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration<double, std::milli>(clock::now().time_since_epoch()).count();
}

std::string JsonEsc(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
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
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

// ==================== Host GPU Probe (dlopen EGL/GLES3 + Vulkan) ====================

struct HostGpuCaps {
    bool eglAvailable = false;
    std::string eglVersion;
    std::string glesVendor;
    std::string glesRenderer;
    std::string glesVersion;
    std::string glslVersion;
    int maxTextureSize = 0;
    int maxSamples = 0;
    bool astcLdr = false;
    bool etc2 = false;
    bool floatTex = false;
    bool eglImageExt = false;
    double offscreenFrameMs = 0.0;

    bool vulkanAvailable = false;
    std::string vulkanApiVersion;
    std::string vulkanDeviceName;
    std::string vulkanDriverVersion;
    std::string vulkanDeviceType;
    int vulkanExtCount = 0;
    bool vkSwapchain = false;
    bool vkExternalMem = false;
    bool vkTimelineSem = false;
    bool vkDescIndexing = false;
};

HostGpuCaps ProbeHostGpu(bool runMicroBench) {
    HostGpuCaps g;

    // 1. EGL + GLES3 via dlopen
    void* eglLib = dlopen("libEGL.so", RTLD_LAZY | RTLD_LOCAL);
    void* glLib = dlopen("libGLESv3.so", RTLD_LAZY | RTLD_LOCAL);
    if (eglLib && glLib) {
        using EGLDisplay = void*;
        using EGLConfig = void*;
        using EGLContext = void*;
        using EGLSurface = void*;
        using EGLint = int32_t;
        using EGLBoolean = unsigned int;

        auto pGetDisplay = reinterpret_cast<EGLDisplay(*)(void*)>(dlsym(eglLib, "eglGetDisplay"));
        auto pInitialize = reinterpret_cast<EGLBoolean(*)(EGLDisplay, EGLint*, EGLint*)>(dlsym(eglLib, "eglInitialize"));
        auto pQueryString = reinterpret_cast<const char*(*)(EGLDisplay, EGLint)>(dlsym(eglLib, "eglQueryString"));
        auto pChooseConfig = reinterpret_cast<EGLBoolean(*)(EGLDisplay, const EGLint*, EGLConfig*, EGLint, EGLint*)>(dlsym(eglLib, "eglChooseConfig"));
        auto pCreatePbuf = reinterpret_cast<EGLSurface(*)(EGLDisplay, EGLConfig, const EGLint*)>(dlsym(eglLib, "eglCreatePbufferSurface"));
        auto pCreateCtx = reinterpret_cast<EGLContext(*)(EGLDisplay, EGLConfig, EGLContext, const EGLint*)>(dlsym(eglLib, "eglCreateContext"));
        auto pMakeCurrent = reinterpret_cast<EGLBoolean(*)(EGLDisplay, EGLSurface, EGLSurface, EGLContext)>(dlsym(eglLib, "eglMakeCurrent"));
        auto pDestroySurf = reinterpret_cast<EGLBoolean(*)(EGLDisplay, EGLSurface)>(dlsym(eglLib, "eglDestroySurface"));
        auto pDestroyCtx = reinterpret_cast<EGLBoolean(*)(EGLDisplay, EGLContext)>(dlsym(eglLib, "eglDestroyContext"));
        auto pTerminate = reinterpret_cast<EGLBoolean(*)(EGLDisplay)>(dlsym(eglLib, "eglTerminate"));

        auto pGlGetString = reinterpret_cast<const unsigned char*(*)(uint32_t)>(dlsym(glLib, "glGetString"));
        auto pGlGetIntegerv = reinterpret_cast<void(*)(uint32_t, int32_t*)>(dlsym(glLib, "glGetIntegerv"));
        auto pGlClearColor = reinterpret_cast<void(*)(float, float, float, float)>(dlsym(glLib, "glClearColor"));
        auto pGlClear = reinterpret_cast<void(*)(uint32_t)>(dlsym(glLib, "glClear"));
        auto pGlFinish = reinterpret_cast<void(*)()>(dlsym(glLib, "glFinish"));

        if (pGetDisplay && pInitialize && pChooseConfig && pCreatePbuf && pCreateCtx && pMakeCurrent) {
            EGLDisplay dpy = pGetDisplay(nullptr);
            EGLint maj = 0, min = 0;
            if (dpy && pInitialize(dpy, &maj, &min)) {
                g.eglAvailable = true;
                const char* ev = pQueryString ? pQueryString(dpy, 0x3054 /*EGL_VERSION*/) : nullptr;
                g.eglVersion = ev ? ev : (std::to_string(maj) + "." + std::to_string(min));

                const EGLint cfgAttribs[] = {
                    0x3033 /*EGL_SURFACE_TYPE*/, 0x0001 /*EGL_PBUFFER_BIT*/,
                    0x3040 /*EGL_RENDERABLE_TYPE*/, 0x0040 /*EGL_OPENGL_ES3_BIT*/,
                    0x3024 /*EGL_RED_SIZE*/, 8,
                    0x3023 /*EGL_GREEN_SIZE*/, 8,
                    0x3022 /*EGL_BLUE_SIZE*/, 8,
                    0x3021 /*EGL_ALPHA_SIZE*/, 8,
                    0x3038 /*EGL_NONE*/
                };
                EGLConfig cfg = nullptr;
                EGLint numCfg = 0;
                if (pChooseConfig(dpy, cfgAttribs, &cfg, 1, &numCfg) && numCfg > 0) {
                    const EGLint pbAttribs[] = { 0x3057 /*WIDTH*/, 256, 0x3056 /*HEIGHT*/, 256, 0x3038 };
                    const EGLint ctxAttribs[] = { 0x3098 /*EGL_CONTEXT_CLIENT_VERSION*/, 3, 0x3038 };
                    EGLSurface surf = pCreatePbuf(dpy, cfg, pbAttribs);
                    EGLContext ctx = pCreateCtx(dpy, cfg, nullptr, ctxAttribs);
                    if (surf && ctx && pMakeCurrent(dpy, surf, surf, ctx)) {
                        if (pGlGetString) {
                            auto s = [&](uint32_t e) -> std::string {
                                const unsigned char* r = pGlGetString(e);
                                return r ? reinterpret_cast<const char*>(r) : "";
                            };
                            g.glesVendor = s(0x1F00);
                            g.glesRenderer = s(0x1F01);
                            g.glesVersion = s(0x1F02);
                            g.glslVersion = s(0x8B8C);
                            std::string exts = s(0x1F03);
                            g.astcLdr = exts.find("ASTC_ldr") != std::string::npos ||
                                        exts.find("astc_ldr") != std::string::npos;
                            g.etc2 = g.glesVersion.find("3.") != std::string::npos;
                            g.floatTex = exts.find("texture_float") != std::string::npos ||
                                         exts.find("color_buffer_float") != std::string::npos;
                            g.eglImageExt = exts.find("EGL_image_external") != std::string::npos;
                        }
                        if (pGlGetIntegerv) {
                            int32_t v = 0;
                            pGlGetIntegerv(0x0D33 /*GL_MAX_TEXTURE_SIZE*/, &v);
                            g.maxTextureSize = v;
                            v = 0;
                            pGlGetIntegerv(0x8D57 /*GL_MAX_SAMPLES*/, &v);
                            g.maxSamples = v;
                        }
                        if (runMicroBench && pGlClearColor && pGlClear && pGlFinish) {
                            // Warmup + 60-pass offscreen clear/sync timing
                            pGlClearColor(0.1f, 0.2f, 0.3f, 1.0f);
                            pGlClear(0x00004000u);
                            pGlFinish();
                            double t0 = NowMs();
                            for (int i = 0; i < 60; ++i) {
                                pGlClearColor(float(i % 10) * 0.1f, 0.2f, 0.4f, 1.0f);
                                pGlClear(0x00004000u);
                                pGlFinish();
                            }
                            g.offscreenFrameMs = (NowMs() - t0) / 60.0;
                        }
                        pMakeCurrent(dpy, nullptr, nullptr, nullptr);
                    }
                    if (ctx && pDestroyCtx) pDestroyCtx(dpy, ctx);
                    if (surf && pDestroySurf) pDestroySurf(dpy, surf);
                }
                if (pTerminate) pTerminate(dpy);
            }
        }
    }
    if (glLib) dlclose(glLib);
    if (eglLib) dlclose(eglLib);

    // 2. Vulkan via dlopen
    void* vkLib = dlopen("libvulkan.so", RTLD_LAZY | RTLD_LOCAL);
    if (!vkLib) vkLib = dlopen("libvulkan.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (vkLib) {
        using VkResult = int32_t;
        using VkInstance = void*;
        using VkPhysicalDevice = void*;
        struct VkAppInfo {
            uint32_t sType;
            const void* pNext;
            const char* pAppName;
            uint32_t appVersion;
            const char* pEngineName;
            uint32_t engineVersion;
            uint32_t apiVersion;
        };
        struct VkInstanceCreateInfo {
            uint32_t sType;
            const void* pNext;
            uint32_t flags;
            const VkAppInfo* pAppInfo;
            uint32_t enabledLayerCount;
            const char* const* ppEnabledLayerNames;
            uint32_t enabledExtCount;
            const char* const* ppEnabledExtNames;
        };
        struct VkPhysDevProps {
            uint32_t apiVersion;
            uint32_t driverVersion;
            uint32_t vendorID;
            uint32_t deviceID;
            uint32_t deviceType;
            char deviceName[256];
            uint8_t pipelineCacheUUID[16];
            uint8_t pad[1024];
        };
        struct VkExtProp {
            char extensionName[256];
            uint32_t specVersion;
        };

        auto pCreateInst = reinterpret_cast<VkResult(*)(const VkInstanceCreateInfo*, const void*, VkInstance*)>(
            dlsym(vkLib, "vkCreateInstance"));
        auto pDestroyInst = reinterpret_cast<void(*)(VkInstance, const void*)>(
            dlsym(vkLib, "vkDestroyInstance"));
        auto pEnumDevs = reinterpret_cast<VkResult(*)(VkInstance, uint32_t*, VkPhysicalDevice*)>(
            dlsym(vkLib, "vkEnumeratePhysicalDevices"));
        auto pGetProps = reinterpret_cast<void(*)(VkPhysicalDevice, VkPhysDevProps*)>(
            dlsym(vkLib, "vkGetPhysicalDeviceProperties"));
        auto pEnumExts = reinterpret_cast<VkResult(*)(VkPhysicalDevice, const char*, uint32_t*, VkExtProp*)>(
            dlsym(vkLib, "vkEnumerateDeviceExtensionProperties"));

        if (pCreateInst && pEnumDevs && pGetProps) {
            VkAppInfo ai{};
            ai.sType = 0; // VK_STRUCTURE_TYPE_APPLICATION_INFO
            ai.pAppName = "svbox-probe";
            ai.apiVersion = (1u << 22) | (1u << 12); // Vulkan 1.1
            VkInstanceCreateInfo ci{};
            ci.sType = 1; // VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO
            ci.pAppInfo = &ai;
            VkInstance inst = nullptr;
            if (pCreateInst(&ci, nullptr, &inst) == 0 && inst) {
                uint32_t cnt = 0;
                if (pEnumDevs(inst, &cnt, nullptr) == 0 && cnt > 0) {
                    std::vector<VkPhysicalDevice> devs(cnt);
                    if (pEnumDevs(inst, &cnt, devs.data()) == 0 && cnt > 0) {
                        VkPhysDevProps props{};
                        pGetProps(devs[0], &props);
                        g.vulkanAvailable = true;
                        uint32_t maj = (props.apiVersion >> 22) & 0x7Fu;
                        uint32_t min = (props.apiVersion >> 12) & 0x3FFu;
                        uint32_t pat = props.apiVersion & 0xFFFu;
                        g.vulkanApiVersion = std::to_string(maj) + "." + std::to_string(min) + "." + std::to_string(pat);
                        props.deviceName[255] = '\0';
                        g.vulkanDeviceName = props.deviceName;
                        char dvBuf[32];
                        std::snprintf(dvBuf, sizeof(dvBuf), "0x%x", props.driverVersion);
                        g.vulkanDriverVersion = dvBuf;
                        static const char* kDevTypes[] = {"Other", "Integrated", "Discrete", "Virtual", "CPU"};
                        g.vulkanDeviceType = (props.deviceType < 5) ? kDevTypes[props.deviceType] : "Unknown";

                        if (pEnumExts) {
                            uint32_t ec = 0;
                            if (pEnumExts(devs[0], nullptr, &ec, nullptr) == 0 && ec > 0 && ec < 2048) {
                                std::vector<VkExtProp> exts(ec);
                                if (pEnumExts(devs[0], nullptr, &ec, exts.data()) == 0) {
                                    g.vulkanExtCount = static_cast<int>(ec);
                                    for (uint32_t i = 0; i < ec; ++i) {
                                        exts[i].extensionName[255] = '\0';
                                        const char* n = exts[i].extensionName;
                                        if (std::strcmp(n, "VK_KHR_swapchain") == 0) g.vkSwapchain = true;
                                        else if (std::strcmp(n, "VK_KHR_external_memory") == 0) g.vkExternalMem = true;
                                        else if (std::strcmp(n, "VK_KHR_timeline_semaphore") == 0) g.vkTimelineSem = true;
                                        else if (std::strcmp(n, "VK_EXT_descriptor_indexing") == 0) g.vkDescIndexing = true;
                                    }
                                }
                            }
                        }
                    }
                }
                if (pDestroyInst) pDestroyInst(inst, nullptr);
            }
        }
        dlclose(vkLib);
    }

    return g;
}

// ==================== ARM64 CPU ISA Feature Decode ====================

std::vector<std::string> DecodeHostCpuFeatures() {
    std::vector<std::string> feats;
#if defined(__aarch64__)
    unsigned long h1 = getauxval(AT_HWCAP);
    unsigned long h2 = getauxval(AT_HWCAP2);
    auto addIf = [&](unsigned long reg, unsigned bit, const char* name) {
        if (reg & (1UL << bit)) feats.emplace_back(name);
    };
    addIf(h1, 0, "FP");
    addIf(h1, 1, "ASIMD");
    addIf(h1, 3, "AES");
    addIf(h1, 4, "PMULL");
    addIf(h1, 5, "SHA1");
    addIf(h1, 6, "SHA2");
    addIf(h1, 7, "CRC32");
    addIf(h1, 8, "ATOMICS");
    addIf(h1, 9, "FPHP");
    addIf(h1, 10, "ASIMDHP");
    addIf(h1, 16, "FCMA");
    addIf(h1, 17, "SHA3");
    addIf(h1, 18, "SM3");
    addIf(h1, 19, "SM4");
    addIf(h1, 20, "DOTPROD");
    addIf(h1, 21, "SHA512");
    addIf(h1, 22, "SVE");
    addIf(h1, 30, "PACA");
    addIf(h2, 1, "SVE2");
    addIf(h2, 13, "I8MM");
    addIf(h2, 14, "BF16");
    addIf(h2, 17, "BTI");
#endif
    return feats;
}

// ==================== Safe Fork-Isolated Anon Exec Probe (Never Crashes Zero-WCM Phone) ====================

struct AnonExecResult {
    bool mmapRwxOk = false;
    int mmapRwxErr = 0;
    bool mprotectRxOk = false;
    int mprotectRxErr = 0;
    bool execOk = false;
    bool killedByCodeSign = false;
    int exitSignal = 0;
};

AnonExecResult RunSafeAnonExecProbe() {
    AnonExecResult r;
    int pfd[2] = {-1, -1};
    if (pipe2(pfd, O_CLOEXEC) != 0) return r;

    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        AnonExecResult cr{};
        void* p1 = mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p1 != MAP_FAILED) {
            cr.mmapRwxOk = true;
            munmap(p1, 4096);
        } else {
            cr.mmapRwxErr = errno;
        }

        void* p2 = mmap(nullptr, 4096, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p2 != MAP_FAILED) {
#if defined(__aarch64__)
            // mov w0, #42; ret
            uint32_t* code = static_cast<uint32_t*>(p2);
            code[0] = 0x52800540u;
            code[1] = 0xd65f03c0u;
            __builtin___clear_cache(static_cast<char*>(p2), static_cast<char*>(p2) + 8);
#endif
            if (mprotect(p2, 4096, PROT_READ | PROT_EXEC) == 0) {
                cr.mprotectRxOk = true;
                // Write partial result before attempting execution (in case kernel SIGKILLs on fetch)
                ssize_t w1 = write(pfd[1], &cr, sizeof(cr));
                (void)w1;
#if defined(__aarch64__)
                using Fn = int (*)();
                int v = reinterpret_cast<Fn>(p2)();
                if (v == 42) cr.execOk = true;
#endif
            } else {
                cr.mprotectRxErr = errno;
            }
            munmap(p2, 4096);
        }
        ssize_t w2 = write(pfd[1], &cr, sizeof(cr));
        (void)w2;
        close(pfd[1]);
        _exit(0);
    }

    close(pfd[1]);
    if (pid > 0) {
        AnonExecResult tmp{};
        while (read(pfd[0], &tmp, sizeof(tmp)) == sizeof(tmp)) {
            r = tmp;
        }
        int status = 0;
        waitpid(pid, &status, 0);
        if (WIFSIGNALED(status)) {
            r.exitSignal = WTERMSIG(status);
            if (r.exitSignal == SIGKILL || r.exitSignal == SIGSEGV) {
                r.killedByCodeSign = true;
                r.execOk = false;
            }
        }
    }
    close(pfd[0]);
    return r;
}

int CountSignedHspElfs(const std::string& dir) {
    if (dir.empty()) return 0;
    DIR* d = opendir(dir.c_str());
    if (!d) return 0;
    int count = 0;
    while (struct dirent* e = readdir(d)) {
        if (std::strncmp(e->d_name, "libsva_", 7) == 0) ++count;
    }
    closedir(d);
    return count;
}

struct EnvProbeItem {
    std::string group;
    std::string id;
    std::string title;
    std::string status; // "PASS" | "FAIL" | "INFO"
    std::string summary;
    std::string detail;
};

} // namespace

std::string RunHostBenchmarkJson(const std::string& tempDir) {
    int hwSha2 = 0;
#if defined(__aarch64__)
    hwSha2 = (getauxval(AT_HWCAP) & (1UL << 6)) ? 1 : 0;
#endif
    std::string baseDir = tempDir.empty() ? "/tmp" : tempDir;
    svbox_bench_core::BenchResult r = RunHostIdenticalSuite(baseDir.c_str(), hwSha2);
    HostGpuCaps gpu = ProbeHostGpu(true);

    std::ostringstream oss;
    oss << "{"
        << "\"cpuShaMs\":" << r.cpuShaMs << ","
        << "\"cpuShaMbps\":" << r.cpuShaMbps << ","
        << "\"cpuHwSha2\":" << (r.cpuHwSha2 ? "true" : "false") << ","
        << "\"cpuAluMs\":" << r.aluMs << ","
        << "\"memMs\":" << r.memMs << ","
        << "\"memGbps\":" << r.memGbps << ","
        << "\"wrMs\":" << r.wrMs << ","
        << "\"wrMbps\":" << r.wrMbps << ","
        << "\"rdMs\":" << r.rdMs << ","
        << "\"rdMbps\":" << r.rdMbps << ","
        << "\"smMs\":" << r.smMs << ","
        << "\"smOps\":" << r.smOps << ","
        << "\"gpuOffscreenMs\":" << gpu.offscreenFrameMs << ","
        << "\"gpuRenderer\":\"" << JsonEsc(gpu.glesRenderer) << "\","
        << "\"vulkanAvailable\":" << (gpu.vulkanAvailable ? "true" : "false") << ","
        << "\"vulkanApiVersion\":\"" << JsonEsc(gpu.vulkanApiVersion) << "\""
        << "}";
    return oss.str();
}

std::string ProbeHostEnvAndFeaturesJson(const std::string& filesDir, const std::string& tempDir) {
    (void)tempDir;
    struct utsname uts{};
    uname(&uts);
    SchedQos::HostCapability cap = SchedQos::ProbeHostCapability(filesDir);
    auto ti = svbox_phone::DetectExecutionTier(true);
    auto hsp = svbox_phone::GetSignedHspPaths();
    int signedElfCount = CountSignedHspElfs(hsp.hspLibsDir);
    auto cpuFeats = DecodeHostCpuFeatures();
    HostGpuCaps gpu = ProbeHostGpu(false);
    AnonExecResult anon = RunSafeAnonExecProbe();

    // Build integrated phone-probe diagnostic entries
    std::vector<EnvProbeItem> probes;

    // 1. Active execution tier
    probes.push_back({
        "tier", "ACTIVE_TIER", "当前生效执行档位", "PASS",
        ti.label + " (" + ti.id + ")",
        "请求模式=" + ti.requestedMode + " · " + ti.detail
    });

    // 2. T1 Anon WCM / PR_HM_JIT
    {
        bool ok = anon.execOk && !ti.phoneTargetBuild;
        std::string sum;
        if (ti.phoneTargetBuild) {
            sum = "手机包已禁用 WCM (phoneTarget=1, exec_ok=" + std::to_string(anon.execOk ? 1 : 0) + ")";
        } else if (anon.execOk) {
            sum = "匿名可执行内存可用 (mmap_rwx=" + std::to_string(anon.mmapRwxOk ? 1 : 0) +
                  ", mprotect_rx=" + std::to_string(anon.mprotectRxOk ? 1 : 0) + ", exec_ok=1)";
        } else {
            sum = "内核禁止匿名可执行内存 (mmap_err=" + std::to_string(anon.mmapRwxErr) +
                  ", mprotect_err=" + std::to_string(anon.mprotectRxErr) +
                  (anon.killedByCodeSign ? ", CODE_SIGN SIGKILL" : "") + ")";
        }
        probes.push_back({
            "tier", "T1_ANON_WCM", "Tier 1 匿名可执行内存 (WCM / W^X)",
            ok ? "PASS" : (ti.phoneTargetBuild ? "INFO" : "FAIL"),
            sum,
            "tier1HwAvailable=" + std::string(ti.tier1HwAvailable ? "true" : "false") +
                ", phoneTargetBuild=" + std::string(ti.phoneTargetBuild ? "true" : "false")
        });
    }

    // 3. T1S Signed HSP
    {
        probes.push_back({
            "tier", "T1S_SIGNED_HSP", "Tier 1S 签名 HSP 直映 (零 WCM)",
            hsp.available ? "PASS" : "INFO",
            hsp.available
                ? ("已就绪 · " + std::to_string(signedElfCount) + " 个签名 ARM64 ELF")
                : "未安装 android14_core 按需组件（PC/平板端无需安装）",
            hsp.detail
        });
    }

    // 4. T2 JSVM Wasm JIT / FORT
    probes.push_back({
        "tier", "T2_JSVM_WASM", "Tier 2 JSVM Wasm JIT / FORT",
        ti.fortAvailable ? "PASS" : "INFO",
        ti.fortAvailable
            ? ("支持 MultiMemory+TailCall (WasmCache=" + std::string(ti.wasmCacheEnabled ? "ON" : "OFF") + ")")
            : "当前包未启用 FORT/Wasm JIT（使用原生直行或零 JIT 兜底）",
        ti.detail
    });

    // 5. T3 Zero-JIT
    probes.push_back({
        "tier", "T3_ZERO_JIT", "Tier 3 零 JIT 兜底引擎 (musttail)",
        "PASS",
        "已内置（零 PROT_EXEC 兜底）",
        "支持在无 WCM 且无 FORT 的严格受限环境兜底执行"
    });

    // 6. Seccomp / memfd / userfaultfd / IPC
    {
        int sc = prctl(PR_GET_SECCOMP, 0, 0, 0, 0);
        probes.push_back({
            "kernel", "PROC_SECCOMP", "Seccomp 系统调用拦截",
            (sc >= 0) ? "PASS" : "FAIL",
            (sc >= 0) ? ("支持 (PR_GET_SECCOMP=" + std::to_string(sc) + ")") : ("受限 errno=" + std::to_string(errno)),
            "容器 POSIX 系统调用桥接与虚拟化核心前提"
        });

#ifdef __NR_memfd_create
        int mfd = static_cast<int>(syscall(__NR_memfd_create, "svbox_probe", 0));
        bool mfdOk = (mfd >= 0);
        int mfdErr = mfdOk ? 0 : errno;
        if (mfd >= 0) close(mfd);
#else
        bool mfdOk = false;
        int mfdErr = ENOSYS;
#endif
        probes.push_back({
            "kernel", "PROC_MEMFD", "memfd_create 匿名共享内存",
            mfdOk ? "PASS" : "INFO",
            mfdOk ? "支持" : ("不可用 errno=" + std::to_string(mfdErr)),
            "用于 Android ashmem / Binder / 图形帧缓冲共享"
        });

#ifdef __NR_userfaultfd
        int ufd = static_cast<int>(syscall(__NR_userfaultfd, O_CLOEXEC));
        bool ufdOk = (ufd >= 0);
        int ufdErr = ufdOk ? 0 : errno;
        if (ufd >= 0) close(ufd);
#else
        bool ufdOk = false;
        int ufdErr = ENOSYS;
#endif
        probes.push_back({
            "kernel", "PROC_UFFD", "userfaultfd 用户态缺页",
            ufdOk ? "PASS" : "INFO",
            ufdOk ? "支持" : ("内核关闭 errno=" + std::to_string(ufdErr)),
            "ART CMC GC 可选加速特性（不可用时自动降级兼容路径）"
        });

        int sv[2] = {-1, -1};
        bool spOk = (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0);
        if (spOk) { close(sv[0]); close(sv[1]); }
        int efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        bool efdOk = (efd >= 0);
        if (efdOk) close(efd);
        probes.push_back({
            "kernel", "IPC_PRIMITIVES", "AF_UNIX / pipe2 / eventfd IPC",
            (spOk && efdOk) ? "PASS" : "FAIL",
            (spOk && efdOk) ? "全部可用" : "部分受限",
            "驱动 Binder/Property/gfxstream 跨进程通信"
        });
    }

    // 7. OS / Kernel info
    probes.push_back({
        "env", "ENV_KERNEL", "宿主系统与内核环境", "INFO",
        std::string(uts.sysname) + " " + uts.release + " (" + uts.machine + ")",
        "pageSize=" + std::to_string(sysconf(_SC_PAGESIZE)) +
            "B · uid=" + std::to_string(getuid()) +
            " · pid=" + std::to_string(getpid()) +
            " · perfTier=" + cap.perfTier
    });

    std::ostringstream oss;
    oss << "{"
        << "\"os\":{"
        << "\"sysname\":\"" << JsonEsc(uts.sysname) << "\","
        << "\"release\":\"" << JsonEsc(uts.release) << "\","
        << "\"machine\":\"" << JsonEsc(uts.machine) << "\","
        << "\"pageSize\":" << sysconf(_SC_PAGESIZE) << ","
        << "\"perfTier\":\"" << JsonEsc(cap.perfTier) << "\","
        << "\"phoneTargetBuild\":" << (ti.phoneTargetBuild ? "true" : "false")
        << "},"
        << "\"tier\":{"
        << "\"id\":\"" << JsonEsc(ti.id) << "\","
        << "\"label\":\"" << JsonEsc(ti.label) << "\","
        << "\"detail\":\"" << JsonEsc(ti.detail) << "\","
        << "\"requestedMode\":\"" << JsonEsc(ti.requestedMode) << "\","
        << "\"tier1HwAvailable\":" << (ti.tier1HwAvailable ? "true" : "false") << ","
        << "\"tier1sAvailable\":" << (hsp.available ? "true" : "false") << ","
        << "\"tier1sElfCount\":" << signedElfCount << ","
        << "\"tier2HwAvailable\":" << (ti.fortAvailable ? "true" : "false") << ","
        << "\"wasmCacheEnabled\":" << (ti.wasmCacheEnabled ? "true" : "false")
        << "},"
        << "\"cpu\":{"
        << "\"totalCores\":" << cap.totalCores << ","
        << "\"bigCores\":" << cap.bigCores << ","
        << "\"mediumCores\":" << cap.mediumCores << ","
        << "\"littleCores\":" << cap.littleCores << ","
        << "\"memTotalMb\":" << cap.memTotalMb << ","
        << "\"memAvailableMb\":" << cap.memAvailableMb << ","
        << "\"freeDiskMb\":" << cap.freeDiskMb << ","
        << "\"features\":[";
    for (size_t i = 0; i < cpuFeats.size(); ++i) {
        if (i > 0) oss << ",";
        oss << "\"" << JsonEsc(cpuFeats[i]) << "\"";
    }
    oss << "]},"
        << "\"gpu\":{"
        << "\"eglAvailable\":" << (gpu.eglAvailable ? "true" : "false") << ","
        << "\"eglVersion\":\"" << JsonEsc(gpu.eglVersion) << "\","
        << "\"glesVendor\":\"" << JsonEsc(gpu.glesVendor) << "\","
        << "\"glesRenderer\":\"" << JsonEsc(gpu.glesRenderer) << "\","
        << "\"glesVersion\":\"" << JsonEsc(gpu.glesVersion) << "\","
        << "\"glslVersion\":\"" << JsonEsc(gpu.glslVersion) << "\","
        << "\"maxTextureSize\":" << gpu.maxTextureSize << ","
        << "\"maxSamples\":" << gpu.maxSamples << ","
        << "\"astcLdr\":" << (gpu.astcLdr ? "true" : "false") << ","
        << "\"etc2\":" << (gpu.etc2 ? "true" : "false") << ","
        << "\"floatTex\":" << (gpu.floatTex ? "true" : "false") << ","
        << "\"eglImageExt\":" << (gpu.eglImageExt ? "true" : "false") << ","
        << "\"vulkanAvailable\":" << (gpu.vulkanAvailable ? "true" : "false") << ","
        << "\"vulkanApiVersion\":\"" << JsonEsc(gpu.vulkanApiVersion) << "\","
        << "\"vulkanDeviceName\":\"" << JsonEsc(gpu.vulkanDeviceName) << "\","
        << "\"vulkanDriverVersion\":\"" << JsonEsc(gpu.vulkanDriverVersion) << "\","
        << "\"vulkanDeviceType\":\"" << JsonEsc(gpu.vulkanDeviceType) << "\","
        << "\"vulkanExtCount\":" << gpu.vulkanExtCount << ","
        << "\"vkSwapchain\":" << (gpu.vkSwapchain ? "true" : "false") << ","
        << "\"vkExternalMem\":" << (gpu.vkExternalMem ? "true" : "false") << ","
        << "\"vkTimelineSem\":" << (gpu.vkTimelineSem ? "true" : "false") << ","
        << "\"vkDescIndexing\":" << (gpu.vkDescIndexing ? "true" : "false")
        << "},"
        << "\"probes\":[";
    for (size_t i = 0; i < probes.size(); ++i) {
        const auto& p = probes[i];
        if (i > 0) oss << ",";
        oss << "{"
            << "\"group\":\"" << JsonEsc(p.group) << "\","
            << "\"id\":\"" << JsonEsc(p.id) << "\","
            << "\"title\":\"" << JsonEsc(p.title) << "\","
            << "\"status\":\"" << JsonEsc(p.status) << "\","
            << "\"summary\":\"" << JsonEsc(p.summary) << "\","
            << "\"detail\":\"" << JsonEsc(p.detail) << "\""
            << "}";
    }
    oss << "]}";
    return oss.str();
}

} // namespace svbox_bench
