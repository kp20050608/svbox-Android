/* SPDX-License-Identifier: MIT */
#include "exec_tier_probe.h"

#include <cerrno>
#include <csetjmp>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <hilog/log.h>
#include <mutex>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#if __has_include(<ark_runtime/jsvm.h>)
#define SVBOX_PROBE_HAS_JSVM 1
#include <ark_runtime/jsvm.h>
#else
#define SVBOX_PROBE_HAS_JSVM 0
#endif

extern "C" {
int svbox_binderd_main(int argc, char** argv);
int svbox_propd_main(int argc, char** argv);
int svbox_netd_main(int argc, char** argv);
int svbox_net_main(int argc, char** argv);
}

#undef LOG_DOMAIN
#undef LOG_TAG
#define LOG_DOMAIN 0x5600
#define LOG_TAG "SvboxExecProbe"

namespace svbox_phone {

namespace {

constexpr long kPrHmJit = 0x6a6974;
thread_local sigjmp_buf g_probeJmp;
thread_local volatile sig_atomic_t g_probeJmpActive = 0;

void ProbeSigHandler(int sig) {
    if (g_probeJmpActive) {
        g_probeJmpActive = 0;
        siglongjmp(g_probeJmp, sig);
    }
}

bool ProbeNativeTier1(std::string& detailOut) {
#if defined(SVBOX_PHONE_TARGET) && SVBOX_PHONE_TARGET
#if !(defined(SVBOX_PHONE_LOCAL_WCM_TEST) && SVBOX_PHONE_LOCAL_WCM_TEST)
    detailOut = "Phone HAP build target (WCM Tier 1 disabled by build policy)";
    return false;
#else
    // Local 2in1 A/B test build: preserve Phone HAP build target marker while probing optional WCM ACL.
    detailOut = "Phone HAP build target (local WCM A/B probe)";
#endif
#endif
#if defined(SVBOX_ZERO_WCM_TEST) && SVBOX_ZERO_WCM_TEST
    detailOut = "Zero-WCM test build (PR_HM_JIT disabled, matching phone normal_hap)";
    return false;
#endif
    size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    if (ps == 0) ps = 4096;
    void* p = mmap(nullptr, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        detailOut = "mmap(RW) failed";
        return false;
    }
#if defined(__aarch64__)
    uint32_t* code = static_cast<uint32_t*>(p);
    code[0] = 0x52800540u; // mov w0, #42
    code[1] = 0xd65f03c0u; // ret
    __builtin___clear_cache(static_cast<char*>(p), static_cast<char*>(p) + 16);
#endif
    int mp = mprotect(p, ps, PROT_READ | PROT_EXEC);
    int mpErr = (mp != 0) ? errno : 0;
    if (mp != 0) {
        (void)syscall(__NR_prctl, kPrHmJit, 0, 0, 0, 0);
        errno = 0;
        mp = mprotect(p, ps, PROT_READ | PROT_EXEC);
        mpErr = (mp != 0) ? errno : 0;
        (void)syscall(__NR_prctl, kPrHmJit, 0, 1, 0, 0);
    }
    if (mp != 0) {
        munmap(p, ps);
        detailOut = "mprotect(RX) denied (errno=" + std::to_string(mpErr) + ")";
        return false;
    }
    struct sigaction sa{}, oldSegv{}, oldIll{}, oldBus{};
    sa.sa_handler = ProbeSigHandler;
    sa.sa_flags = SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &oldSegv);
    sigaction(SIGILL, &sa, &oldIll);
    sigaction(SIGBUS, &sa, &oldBus);

    int ret = -1, sig = 0;
    int jumped = sigsetjmp(g_probeJmp, 1);
    if (jumped == 0) {
        g_probeJmpActive = 1;
        ret = reinterpret_cast<int (*)()>(p)();
        g_probeJmpActive = 0;
    } else {
        sig = jumped;
    }
    sigaction(SIGSEGV, &oldSegv, nullptr);
    sigaction(SIGILL, &oldIll, nullptr);
    sigaction(SIGBUS, &oldBus, nullptr);
    munmap(p, ps);

    if (sig == 0 && ret == 42) {
        detailOut = "Native PR_HM_JIT/W^X executable memory available (1.0x)";
        return true;
    }
    detailOut = "Native code execution failed (ret=" + std::to_string(ret) + ", sig=" + std::to_string(sig) + ")";
    return false;
}

bool ProbeFortJsvmInChild(std::string& errOut) {
#if SVBOX_PROBE_HAS_JSVM
    void* lib = dlopen("libjsvm.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        errOut = "libjsvm.so unavailable";
        return false;
    }
    auto pInit = reinterpret_cast<JSVM_Status(*)(const JSVM_InitOptions*)>(dlsym(lib, "OH_JSVM_Init"));
    auto pCreateVM = reinterpret_cast<JSVM_Status(*)(const JSVM_CreateVMOptions*, JSVM_VM*)>(dlsym(lib, "OH_JSVM_CreateVM"));
    auto pOpenVM = reinterpret_cast<JSVM_Status(*)(JSVM_VM, JSVM_VMScope*)>(dlsym(lib, "OH_JSVM_OpenVMScope"));
    auto pCreateEnv = reinterpret_cast<JSVM_Status(*)(JSVM_VM, size_t, const JSVM_PropertyDescriptor*, JSVM_Env*)>(dlsym(lib, "OH_JSVM_CreateEnv"));
    auto pOpenEnv = reinterpret_cast<JSVM_Status(*)(JSVM_Env, JSVM_EnvScope*)>(dlsym(lib, "OH_JSVM_OpenEnvScope"));
    auto pOpenHS = reinterpret_cast<JSVM_Status(*)(JSVM_Env, JSVM_HandleScope*)>(dlsym(lib, "OH_JSVM_OpenHandleScope"));
    auto pCompileWasm = reinterpret_cast<JSVM_Status(*)(JSVM_Env, const uint8_t*, size_t, const uint8_t*, size_t, bool*, JSVM_Value*)>(dlsym(lib, "OH_JSVM_CompileWasmModule"));
    auto pCompileFn = reinterpret_cast<JSVM_Status(*)(JSVM_Env, JSVM_Value, uint32_t, JSVM_WasmOptLevel)>(dlsym(lib, "OH_JSVM_CompileWasmFunction"));
    if (!pInit || !pCreateVM || !pOpenVM || !pCreateEnv || !pOpenEnv || !pOpenHS || !pCompileWasm) {
        errOut = "libjsvm.so missing Wasm API";
        return false;
    }
    JSVM_InitOptions iopts{};
    (void)pInit(&iopts);
    JSVM_VM vm = nullptr;
    JSVM_VMScope vmScope = nullptr;
    JSVM_Env env = nullptr;
    JSVM_EnvScope envScope = nullptr;
    JSVM_HandleScope hs = nullptr;
    if (pCreateVM(nullptr, &vm) != JSVM_OK || !vm ||
        pOpenVM(vm, &vmScope) != JSVM_OK ||
        pCreateEnv(vm, 0, nullptr, &env) != JSVM_OK || !env ||
        pOpenEnv(env, &envScope) != JSVM_OK ||
        pOpenHS(env, &hs) != JSVM_OK) {
        errOut = "OH_JSVM VM/Env init failed (no FORT ACL or Shield Mode)";
        return false;
    }
    // Minimal valid Wasm module: (module (func (export "f") (result i32) i32.const 42))
    static const uint8_t kTinyWasm[] = {
        0x00,0x61,0x73,0x6D,0x01,0x00,0x00,0x00,
        0x01,0x05,0x01,0x60,0x00,0x01,0x7F,
        0x03,0x02,0x01,0x00,
        0x07,0x05,0x01,0x01,0x66,0x00,0x00,
        0x0A,0x06,0x01,0x04,0x00,0x41,0x2A,0x0B
    };
    JSVM_Value mod = nullptr;
    bool rejected = false;
    if (pCompileWasm(env, kTinyWasm, sizeof(kTinyWasm), nullptr, 0, &rejected, &mod) != JSVM_OK || !mod) {
        errOut = "OH_JSVM_CompileWasmModule failed (FORT memory denied / Shield Mode)";
        return false;
    }
    if (pCompileFn && pCompileFn(env, mod, 0, JSVM_WASM_OPT_BASELINE) != JSVM_OK) {
        errOut = "OH_JSVM_CompileWasmFunction failed (FORT JIT denied)";
        return false;
    }
    return true;
#else
    errOut = "Built without HarmonyOS JSVM headers";
    return false;
#endif
}

bool ProbeFortJsvmForked(std::string& reasonOut) {
    int pfd[2] = {-1, -1};
    if (pipe2(pfd, O_CLOEXEC) != 0) {
        return ProbeFortJsvmInChild(reasonOut);
    }
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        std::string err;
        bool ok = ProbeFortJsvmInChild(err);
        if (!ok && !err.empty()) {
            (void)write(pfd[1], err.data(), err.size());
        }
        close(pfd[1]);
        _exit(ok ? 0 : 1);
    }
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return ProbeFortJsvmInChild(reasonOut);
    }
    close(pfd[1]);
    std::string msg;
    char buf[256];
    bool timedOut = false;
    struct pollfd pf{pfd[0], POLLIN, 0};
    for (;;) {
        int pr = poll(&pf, 1, 4000);
        if (pr > 0) {
            ssize_t n = read(pfd[0], buf, sizeof(buf));
            if (n > 0) { msg.append(buf, static_cast<size_t>(n)); continue; }
            break;
        }
        if (pr == 0) { timedOut = true; kill(pid, SIGKILL); break; }
        if (errno != EINTR) break;
    }
    close(pfd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    bool ok = !timedOut && WIFEXITED(st) && WEXITSTATUS(st) == 0;
    if (!ok) {
        reasonOut = timedOut ? "FORT JSVM probe timed out" : (msg.empty() ? "FORT JSVM unavailable" : msg);
    }
    return ok;
}

bool CanDirectMmapExecElf(const std::string& path, int* errOut = nullptr) {
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) { if (errOut) *errOut = errno; return false; }
    Elf64_Ehdr ehdr{};
    bool ok = false;
    int err = ENOEXEC;
    if (pread(fd, &ehdr, sizeof(ehdr), 0) == static_cast<ssize_t>(sizeof(ehdr)) &&
        ehdr.e_ident[EI_MAG0] == ELFMAG0 && ehdr.e_ident[EI_MAG1] == ELFMAG1 &&
        ehdr.e_ident[EI_MAG2] == ELFMAG2 && ehdr.e_ident[EI_MAG3] == ELFMAG3 &&
        ehdr.e_ident[EI_CLASS] == ELFCLASS64 && ehdr.e_phnum > 0 && ehdr.e_phnum <= 32) {
        Elf64_Phdr phdrs[32]{};
        size_t phBytes = static_cast<size_t>(ehdr.e_phnum) * sizeof(Elf64_Phdr);
        if (pread(fd, phdrs, phBytes, static_cast<off_t>(ehdr.e_phoff)) == static_cast<ssize_t>(phBytes)) {
            for (uint16_t i = 0; i < ehdr.e_phnum; ++i) {
                if (phdrs[i].p_type == PT_LOAD && (phdrs[i].p_flags & PF_X) && !(phdrs[i].p_flags & PF_W)) {
                    off_t offPg = static_cast<off_t>(phdrs[i].p_offset & ~4095ULL);
                    errno = 0;
                    void* m = mmap(nullptr, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, offPg);
                    if (m != MAP_FAILED) { munmap(m, 4096); ok = true; err = 0; }
                    else { err = errno; }
                    break;
                }
            }
        }
    }
    close(fd);
    if (errOut) *errOut = err;
    return ok;
}

struct Tier1ProbeResult {
    bool tier1Ok = false;
    std::string tier1Detail;
    bool phoneTargetBuild = false;
};

struct FortProbeResult {
    bool fortOk = false;
    std::string fortReason;
};

const Tier1ProbeResult& ProbeTier1Once() {
    static std::once_flag once;
    static Tier1ProbeResult r;
    std::call_once(once, []() {
#if defined(SVBOX_PHONE_TARGET) && SVBOX_PHONE_TARGET
        r.phoneTargetBuild = true;
#endif
        r.tier1Ok = ProbeNativeTier1(r.tier1Detail);
        OH_LOG_WARN(LOG_APP, "HardwareProbe(T1): phoneTarget=%{public}d tier1Hw=%{public}d (%{public}s)",
                    r.phoneTargetBuild ? 1 : 0, r.tier1Ok ? 1 : 0, r.tier1Detail.c_str());
    });
    return r;
}

const FortProbeResult& ProbeFortOnce() {
    static std::once_flag once;
    static FortProbeResult r;
    std::call_once(once, []() {
        r.fortOk = ProbeFortJsvmForked(r.fortReason);
        OH_LOG_WARN(LOG_APP, "HardwareProbe(FORT): fortOk=%{public}d (%{public}s)",
                    r.fortOk ? 1 : 0, r.fortReason.c_str());
    });
    return r;
}

const SignedHspPaths& ProbeSignedHspOnce() {
    static std::once_flag once;
    static SignedHspPaths r;
    std::call_once(once, []() {
        const std::string entryLibDir = "/data/storage/el1/bundle/libs/arm64";
        const std::string loader = entryLibDir + "/libsvbox_loader.so";
        const std::string payload = entryLibDir + "/libsvbox_payload.so";
        int lErr = 0, pErr = 0;
        if (!CanDirectMmapExecElf(loader, &lErr) || !CanDirectMmapExecElf(payload, &pErr)) {
            r.available = false;
            r.detail = "Signed svbox loader/payload unavailable (loader_err=" +
                       std::to_string(lErr) + ", payload_err=" + std::to_string(pErr) + ")";
            OH_LOG_WARN(LOG_APP, "HardwareProbe(T1S): available=0 (%{public}s)", r.detail.c_str());
            return;
        }
        const char* hspCandidates[] = {
            "/data/storage/el1/bundle/android14_core/libs/arm64",
            "/data/storage/el1/bundle/libs/arm64",
        };
        std::string foundDir, probedSo;
        int soCount = 0, probeErr = ENOEXEC;
        bool probeOk = false;
        for (const char* cand : hspCandidates) {
            DIR* d = opendir(cand);
            if (!d) continue;
            int cnt = 0, localErr = ENOEXEC;
            bool localOk = false;
            std::string localProbed;
            while (struct dirent* de = readdir(d)) {
                if (std::strncmp(de->d_name, "libsva_", 7) == 0) {
                    ++cnt;
                    if (!localOk && (localErr == ENOEXEC || localErr == 0)) {
                        int err = 0;
                        if (CanDirectMmapExecElf(std::string(cand) + "/" + de->d_name, &err)) {
                            localOk = true; localErr = 0; localProbed = de->d_name;
                        } else if (err != ENOEXEC) {
                            localErr = err; localProbed = de->d_name;
                        }
                    }
                }
            }
            closedir(d);
            if (cnt >= 10) {
                foundDir = cand; soCount = cnt; probeOk = localOk; probeErr = localErr; probedSo = localProbed;
                break;
            }
        }
        if (foundDir.empty() || !probeOk) {
            r.available = false;
            r.detail = foundDir.empty() ? "android14_core HSP not installed"
                                        : ("android14_core HSP mmap(RX) denied (err=" + std::to_string(probeErr) + ")");
            OH_LOG_WARN(LOG_APP, "HardwareProbe(T1S): available=0 (%{public}s)", r.detail.c_str());
            return;
        }
        r.available = true;
        r.loaderPath = loader;
        r.payloadPath = payload;
        r.hspLibsDir = foundDir;
        r.detail = "Signed HSP Native 1.0x ready (" + std::to_string(soCount) +
                   " signed ELFs in " + foundDir + ", zero WCM)";
        OH_LOG_WARN(LOG_APP, "HardwareProbe(T1S): available=1 (%{public}s)", r.detail.c_str());
    });
    return r;
}

std::mutex g_modeMu;
std::string g_executionMode = "native";

} // namespace

std::string NormalizeExecutionMode(const std::string& mode) {
    if (mode == "native_wcm" || mode == "wcm" || mode == "tier1_native") {
        return "native_wcm";
    }
    if (mode == "no_accel" || mode == "interpreter" || mode == "no_jit") {
        return "no_accel";
    }
    if (mode == "hybrid_jit" || mode == "hybrid" ||
        mode == "tier2_wasm_jit" || mode == "tier2" ||
        mode == "tier2_wasm_nocache" || mode == "tier2_nocache") {
        return "hybrid_jit";
    }
    return "native";
}

void SetExecutionMode(const std::string& mode) {
    std::string norm = NormalizeExecutionMode(mode);
    {
        std::lock_guard<std::mutex> lk(g_modeMu);
        g_executionMode = norm;
    }
    TierInfo ti = DetectExecutionTier(false);
    OH_LOG_WARN(LOG_APP, "ExecutionMode=%{public}s -> tier=%{public}s hybrid=%{public}d fort=%{public}d",
                norm.c_str(), ti.id.c_str(), ti.hybridJitActive ? 1 : 0, ti.fortAvailable ? 1 : 0);
}

std::string GetExecutionMode() {
    std::lock_guard<std::mutex> lk(g_modeMu);
    return g_executionMode;
}

bool IsFortAvailable(std::string* reasonOut) {
    const FortProbeResult& f = ProbeFortOnce();
    if (reasonOut) *reasonOut = f.fortReason;
    return f.fortOk;
}

TierInfo DetectExecutionTier(bool probeFortIfUnused) {
    const Tier1ProbeResult& t1 = ProbeTier1Once();
    const SignedHspPaths& t1s = ProbeSignedHspOnce();
    const std::string reqMode = GetExecutionMode();

    bool fortOk = false;
    std::string fortReason;
    if (probeFortIfUnused || reqMode == "hybrid_jit") {
        const FortProbeResult& f = ProbeFortOnce();
        fortOk = f.fortOk;
        fortReason = f.fortReason;
    }

    TierInfo out{};
    out.requestedMode = reqMode;
    out.phoneTargetBuild = t1.phoneTargetBuild;
    out.tier1HwAvailable = t1.tier1Ok || t1s.available;
    out.wcmAvailable = t1.tier1Ok;
    out.fortAvailable = fortOk;
    out.wasmCacheEnabled = true;

    const bool useNativeWcm = t1.tier1Ok && (!t1.phoneTargetBuild || reqMode == "native_wcm");
    if (useNativeWcm) {
        out.tier = ExecutionTier::kTier1Native;
        out.id = "tier1_native";
        out.label = t1.phoneTargetBuild ? "原生直通 (WCM 测试)" : "原生直通";
        out.detail = t1.tier1Detail;
    } else if (reqMode == "no_accel" && t1s.available) {
        out.tier = ExecutionTier::kTier1SignedHsp;
        out.id = "no_accel";
        out.hybridJitActive = false;
        out.hybridInterpreterOnly = true;
        out.label = "无加速模式（纯解释）";
        out.detail = t1s.detail + " + 进程内纯解释器（关闭 FORT 加速，用于 JIT 前后对比）";
    } else if (reqMode == "hybrid_jit" && fortOk && t1s.available) {
        out.tier = ExecutionTier::kTier1SignedHsp;
        out.id = "hybrid_jit";
        out.hybridJitActive = true;
        out.label = "FORT 混合加速";
        out.detail = t1s.detail + " + Tiered Hybrid Linker + Pre-Signed Superblocks + FORT OH_JSVM Wasm JIT";
    } else {
        out.tier = ExecutionTier::kTier1SignedHsp;
        out.id = "tier1s_signed_hsp";
        out.shieldLocked = (reqMode == "hybrid_jit" && !fortOk);
        out.label = out.shieldLocked ? "原生安全运行 · 坚盾无加速" : "原生安全运行";
        out.detail = out.shieldLocked
                         ? ("[坚盾守护/无FORT权限，已回退原生安全运行: " + fortReason + "] " + t1s.detail)
                         : t1s.detail;
    }
    return out;
}

bool ShouldUseSignedHspNative() {
    return DetectExecutionTier().tier == ExecutionTier::kTier1SignedHsp;
}

bool ShouldUseHybridJit() {
    return DetectExecutionTier().hybridJitActive;
}

SignedHspPaths GetSignedHspPaths() {
    return ProbeSignedHspOnce();
}

bool TryExecBuiltinDaemonInChild(const std::vector<std::string>& argv) {
    if (argv.empty()) return false;
    const std::string& p = argv[0];
    size_t pos = p.find_last_of('/');
    const std::string base = (pos == std::string::npos) ? p : p.substr(pos + 1);
    int (*entry)(int, char**) = nullptr;
    if (base == "svbox-propd") entry = &svbox_propd_main;
    else if (base == "svbox-binderd") entry = &svbox_binderd_main;
    else if (base == "svbox-netd") entry = &svbox_netd_main;
    else if (base == "svbox-net") entry = &svbox_net_main;
    else return false;

    std::vector<char*> cargs;
    cargs.reserve(argv.size() + 1);
    for (const auto& s : argv) cargs.push_back(const_cast<char*>(s.c_str()));
    cargs.push_back(nullptr);
    _exit(entry(static_cast<int>(argv.size()), cargs.data()));
}

} // namespace svbox_phone
