/* SPDX-License-Identifier: MIT */
#include "hybrid_jit_server.h"
#include "hybrid_aot_manager.h"
#include "hybrid_rpc_proto.h"

#include "arm64_jit_core/wasm_aot_compiler.h"
#include "arm64_jit_core/wasm_dbt_compiler.h"
#include "arm64_jit_core/wasm_cache.h"

#if __has_include(<ark_runtime/jsvm.h>)
#define SVBOX_HYBRID_HAS_JSVM 1
#include <ark_runtime/jsvm.h>
#else
#define SVBOX_HYBRID_HAS_JSVM 0
#endif

#if __has_include(<hilog/log.h>)
#include <hilog/log.h>
#define HJ_LOGW(fmt, ...) OH_LOG_WARN(LOG_APP, "[HybridJit] " fmt, ##__VA_ARGS__)
#else
#include <cstdio>
#define HJ_LOGW(fmt, ...) std::fprintf(stderr, "[HybridJit] " fmt "\n", ##__VA_ARGS__)
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <elf.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <linux/futex.h>
#include <memory>
#include <poll.h>
#include <set>
#include <sstream>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_set>
#include <unordered_map>

#undef LOG_DOMAIN
#undef LOG_TAG
#define LOG_DOMAIN 0x5600
#define LOG_TAG "SvboxHybridJit"

namespace svbox_hybrid {

static_assert(sizeof(HybridRpcHeader) <= 0xF00u, "HybridRpcHeader must fit well within page 0");

namespace {

constexpr uint32_t kL2bOut64Off = 0xFF0u;
constexpr uint32_t kMem0Pages   = 65536u; // 4 GiB sparse arena (0x100000000ULL)
constexpr uint32_t kMemL2bPages = 1024u;  // 64 MiB non-shared alias for L2-B codec Wasm
constexpr uint32_t kMem1Pages   = 1u;     // 64 KiB HybridGuestRegs
constexpr uint32_t kExecWorkerCount = 4u; // 4 concurrent FORT OH_JSVM isolates
constexpr uint64_t kL2bSchemaSeed = 0x5356484A4C324201ULL; // "SVHJL2B1"
constexpr uint64_t kL3SchemaSeed  = 0x5356484A4C335636ULL; // "SVHJL3V6" (Stage 3: 100% Coherent mem1 Stack + RoPages TLS!)

inline void cpuYield() {
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

inline uint64_t nowNs() {
    using clock = std::chrono::steady_clock;
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now().time_since_epoch()).count());
}

inline int futexWaitTimeout(volatile uint32_t* addr, uint32_t expected, int timeoutMs) {
    struct timespec ts;
    ts.tv_sec = timeoutMs / 1000;
    ts.tv_nsec = (timeoutMs % 1000) * 1000000L;
    return static_cast<int>(syscall(__NR_futex, const_cast<uint32_t*>(addr),
                                    FUTEX_WAIT, expected, &ts, nullptr, 0));
}

inline void futexWakeOne(volatile uint32_t* addr) {
    (void)syscall(__NR_futex, const_cast<uint32_t*>(addr), FUTEX_WAKE, 1, nullptr, nullptr, 0);
}

std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c >= 0x20) out.push_back(static_cast<char>(c));
    }
    return out;
}

bool readFileBytes(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) return false;
    auto sz = in.tellg();
    if (sz <= 0 || sz > 64 * 1024 * 1024) return false;
    out.resize(static_cast<size_t>(sz));
    in.seekg(0, std::ios::beg);
    return static_cast<bool>(in.read(reinterpret_cast<char*>(out.data()), sz));
}

struct L3RegionCompileOut {
    std::vector<uint8_t> wasmBytes;
    uint64_t soBase = 0;
    uint32_t entryTableIdx = 0;
    uint32_t totalWasmFuncs = 14u;
    std::vector<std::pair<uint64_t, uint32_t>> funcEntries; // {va, tableIdx}
};

// Stage 3f L3v2 Multi-Function Region-JIT: Full SIMD128 + FP32/FP64 + Atomics + Direct mem1 8 KiB Stack/TLS
// + Intra-Region direct Wasm BL callees!
bool compileArm64FuncToWasm(uint64_t funcPc, uint64_t winLo, uint32_t entryLen,
                            const uint8_t* code, uint32_t codeLen,
                            L3RegionCompileOut& outRes, bool* spEscapesOut = nullptr,
                            bool sharedMem0 = false) {
    if (!code || codeLen < 4u) return false;
    const uint64_t soBase = (winLo >= 0x10000ULL && winLo <= funcPc && (funcPc - winLo) < codeLen)
        ? (winLo & ~4095ULL)
        : (funcPc & ~4095ULL);
    if (funcPc < soBase) return false;
    const uint32_t baseRel = (winLo >= 0x10000ULL && winLo <= funcPc && (funcPc - winLo) < codeLen)
        ? static_cast<uint32_t>(winLo - soBase)
        : static_cast<uint32_t>(funcPc - soBase);
    const uint32_t entryRel = static_cast<uint32_t>(funcPc - soBase);
    if (entryRel < baseRel || (entryRel - baseRel) >= codeLen) return false;
    const uint32_t entryAvail = codeLen - (entryRel - baseRel);
    const uint32_t effEntryLen = (entryLen >= 4u && entryLen <= entryAvail) ? (entryLen & ~3u) : entryAvail;

    arm64_jit::WasmAotCompileOptions aopts{};
    aopts.regXOff = static_cast<uint32_t>(offsetof(HybridGuestRegs, x));
    aopts.regSpOff = static_cast<uint32_t>(offsetof(HybridGuestRegs, sp));
    aopts.regPcOff = static_cast<uint32_t>(offsetof(HybridGuestRegs, pc));
    aopts.regNzcvOff = static_cast<uint32_t>(offsetof(HybridGuestRegs, nzcv));
    aopts.pauseFlagOff = static_cast<uint32_t>(offsetof(HybridGuestRegs, pause_flag));
    aopts.regTpidrOff = static_cast<uint32_t>(offsetof(HybridGuestRegs, tpidr_el0));
    aopts.regVOff = static_cast<uint32_t>(offsetof(HybridGuestRegs, v));
    aopts.statusOk = kHybridStOk;
    aopts.statusUnsupported = kHybridStUnsupported;
    aopts.statusPaused = kHybridStNativeCall;
    aopts.maxFuncsPerChunk = 16u;
    aopts.maxChunkArm64Bytes = 64u * 1024u;
    aopts.sharedMem0 = sharedMem0;
    aopts.mem0Pages = kMem0Pages;
    aopts.useSlowMemImports = true;
    aopts.useCrossDispatchImport = true;
    aopts.enableDeadNzcvElim = true;
    aopts.enableSimd128 = true;
    aopts.enableAtomics = sharedMem0;
    aopts.enableLeafLibcInline = false; // preserve 100% mem1 stack-window coherence!
    aopts.allowStraightLine = true;
    aopts.enableMem1StackWin = true;
    aopts.maxChunks = 1u;
    aopts.hotChunkMaxFuncs = 0u;

    std::vector<std::pair<uint32_t, uint32_t>> ranges{{entryRel, effEntryLen}};
    auto libRes = arm64_jit::compileRawCodeToPicWasmChunks(code, codeLen, baseRel, ranges, {}, aopts);
    if (!libRes.ok || libRes.chunks.empty()) return false;

    const arm64_jit::AotChunkResult* hitChunk = nullptr;
    const arm64_jit::AotFuncInfo* entryFi = nullptr;
    for (const auto& ch : libRes.chunks) {
        if (ch.wasmBytes.empty()) continue;
        for (const auto& f : ch.funcs) {
            if (f.relOff == entryRel) {
                hitChunk = &ch;
                entryFi = &f;
                break;
            }
        }
        if (hitChunk) break;
    }
    if (!hitChunk || !entryFi) return false;
    // Stage 3 L3v2 profitability gate: ONLY loop kernels can amortize cross-process SPSC overhead
    if (!entryFi->hasLoops) return false;

    outRes.soBase = soBase;
    outRes.entryTableIdx = entryFi->tableIdx;
    outRes.totalWasmFuncs = 3u + 9u + hitChunk->funcCount + hitChunk->extraFastLeafCount;
    outRes.funcEntries.clear();
    outRes.funcEntries.emplace_back(funcPc, entryFi->tableIdx);
    HJ_LOGW("L3v2 compiled pc=0x%{public}llx insns=%{public}u blocks=%{public}u loops=1 simd=%{public}d sideExits=%{public}d wasm=%{public}zuB",
            static_cast<unsigned long long>(funcPc), entryFi->insnCount, entryFi->blockCount,
            entryFi->hasSimd ? 1 : 0, entryFi->hasSideExits ? 1 : 0,
            hitChunk->wasmBytes.size());
    if (spEscapesOut) *spEscapesOut = false;
    outRes.wasmBytes = hitChunk->wasmBytes;
    return true;
}

enum class L3CompileState : uint8_t {
    kNone = 0,
    kCompiling = 1,
    kReady = 2,
    kUnsupported = 3,
};

struct L3CompiledEntry {
    L3CompileState state = L3CompileState::kNone;
    bool spEscapes = false;
    uint64_t wHash = 0;
    uint64_t soBase = 0;
    uint32_t entryTableIdx = 0;
    uint32_t totalWasmFuncs = 14u;
    std::vector<std::pair<uint64_t, uint32_t>> funcEntries;
    std::vector<uint8_t> wasmBytes;
};

struct L3CompileRegistry {
    std::mutex mu;
    std::unordered_map<uint64_t, L3CompiledEntry> entries;
};

struct CompileTask {
    uint64_t funcPc = 0;
    uint64_t funcHash = 0;
    uint64_t winLo = 0;
    uint32_t entryLen = 0;
    std::vector<uint8_t> code;
};

struct GuestSession {
    int sockFd = -1;
    int memfd = -1;
    uint64_t arenaBytes = 0;
    uint64_t arenaGuestBase = 0;
    int32_t pid = 0;
    uint32_t affinityWorker = 0;
    uint8_t* ctrlBase = nullptr;
    size_t ctrlLen = 0;
    HybridRpcHeader* hdr = nullptr;
    HybridSpscDoorbell* doorbell = nullptr;
    uint32_t spscSlotCount = 0;
    std::atomic<bool> closed{false};

    HybridSpscSlot* spscSlot(uint32_t idx) const {
        if (!ctrlBase || idx >= spscSlotCount) return nullptr;
        return reinterpret_cast<HybridSpscSlot*>(
            ctrlBase + kHybridRpcSpscSlotsOff + static_cast<size_t>(idx) * kHybridRpcSpscSlotStride);
    }

    HybridSpscAux* spscAux(uint32_t idx) const {
        if (!ctrlBase || idx >= spscSlotCount || ctrlLen < kHybridRpcCtrlMapBytes) return nullptr;
        return reinterpret_cast<HybridSpscAux*>(
            ctrlBase + kHybridRpcSpscAuxOff + static_cast<size_t>(idx) * kHybridRpcSpscAuxStride);
    }

    ~GuestSession() {
        if (ctrlBase) { munmap(ctrlBase, ctrlLen); ctrlBase = nullptr; }
        hdr = nullptr;
        doorbell = nullptr;
        if (memfd >= 0) { close(memfd); memfd = -1; }
        if (sockFd >= 0) { close(sockFd); sockFd = -1; }
    }
};

#if SVBOX_HYBRID_HAS_JSVM
struct HybridJsvmApi {
    void* handle = nullptr;
    decltype(&OH_JSVM_Init) Init = nullptr;
    decltype(&OH_JSVM_CreateVM) CreateVM = nullptr;
    decltype(&OH_JSVM_DestroyVM) DestroyVM = nullptr;
    decltype(&OH_JSVM_OpenVMScope) OpenVMScope = nullptr;
    decltype(&OH_JSVM_CloseVMScope) CloseVMScope = nullptr;
    decltype(&OH_JSVM_CreateEnv) CreateEnv = nullptr;
    decltype(&OH_JSVM_DestroyEnv) DestroyEnv = nullptr;
    decltype(&OH_JSVM_OpenEnvScope) OpenEnvScope = nullptr;
    decltype(&OH_JSVM_CloseEnvScope) CloseEnvScope = nullptr;
    decltype(&OH_JSVM_OpenHandleScope) OpenHandleScope = nullptr;
    decltype(&OH_JSVM_CloseHandleScope) CloseHandleScope = nullptr;
    decltype(&OH_JSVM_CreateStringUtf8) CreateStringUtf8 = nullptr;
    decltype(&OH_JSVM_CompileScript) CompileScript = nullptr;
    decltype(&OH_JSVM_RunScript) RunScript = nullptr;
    decltype(&OH_JSVM_GetGlobal) GetGlobal = nullptr;
    decltype(&OH_JSVM_GetNamedProperty) GetNamedProperty = nullptr;
    decltype(&OH_JSVM_SetNamedProperty) SetNamedProperty = nullptr;
    decltype(&OH_JSVM_CallFunction) CallFunction = nullptr;
    decltype(&OH_JSVM_CreateFunction) CreateFunction = nullptr;
    decltype(&OH_JSVM_GetCbInfo) GetCbInfo = nullptr;
    decltype(&OH_JSVM_CreateInt32) CreateInt32 = nullptr;
    decltype(&OH_JSVM_GetValueInt32) GetValueInt32 = nullptr;
    decltype(&OH_JSVM_CreateBigintInt64) CreateBigintInt64 = nullptr;
    decltype(&OH_JSVM_GetValueBigintUint64) GetValueBigintUint64 = nullptr;
    decltype(&OH_JSVM_GetArraybufferInfo) GetArraybufferInfo = nullptr;
    decltype(&OH_JSVM_GetTypedarrayInfo) GetTypedarrayInfo = nullptr;
    decltype(&OH_JSVM_CreateReference) CreateReference = nullptr;
    decltype(&OH_JSVM_GetReferenceValue) GetReferenceValue = nullptr;
    decltype(&OH_JSVM_DeleteReference) DeleteReference = nullptr;
    decltype(&OH_JSVM_GetAndClearLastException) GetAndClearLastException = nullptr;
    decltype(&OH_JSVM_ThrowError) ThrowError = nullptr;
    decltype(&OH_JSVM_CoerceToString) CoerceToString = nullptr;
    decltype(&OH_JSVM_GetValueStringUtf8) GetValueStringUtf8 = nullptr;
    decltype(&OH_JSVM_CompileWasmModule) CompileWasmModule = nullptr;
    decltype(&OH_JSVM_CompileWasmFunction) CompileWasmFunction = nullptr;
    decltype(&OH_JSVM_CreateWasmCache) CreateWasmCache = nullptr;
    decltype(&OH_JSVM_ReleaseCache) ReleaseCache = nullptr;
    decltype(&OH_JSVM_MemoryPressureNotification) MemoryPressureNotification = nullptr;

    bool load() {
        static std::mutex sLoadMu;
        std::lock_guard<std::mutex> lk(sLoadMu);
        static bool sInited = false;
        static pid_t sInitPid = 0;
        if (sInited && sInitPid != getpid()) return false;
        if (handle) return true;
        handle = dlopen("libjsvm.so", RTLD_LAZY);
        if (!handle) handle = dlopen("/system/lib64/ndk/libjsvm.so", RTLD_LAZY);
        if (!handle) return false;
#define LOAD_SYM(field, sym)                                                  \
        field = reinterpret_cast<decltype(field)>(dlsym(handle, sym));        \
        if (!field) { handle = nullptr; return false; }
        LOAD_SYM(Init, "OH_JSVM_Init");
        LOAD_SYM(CreateVM, "OH_JSVM_CreateVM");
        LOAD_SYM(DestroyVM, "OH_JSVM_DestroyVM");
        LOAD_SYM(OpenVMScope, "OH_JSVM_OpenVMScope");
        LOAD_SYM(CloseVMScope, "OH_JSVM_CloseVMScope");
        LOAD_SYM(CreateEnv, "OH_JSVM_CreateEnv");
        LOAD_SYM(DestroyEnv, "OH_JSVM_DestroyEnv");
        LOAD_SYM(OpenEnvScope, "OH_JSVM_OpenEnvScope");
        LOAD_SYM(CloseEnvScope, "OH_JSVM_CloseEnvScope");
        LOAD_SYM(OpenHandleScope, "OH_JSVM_OpenHandleScope");
        LOAD_SYM(CloseHandleScope, "OH_JSVM_CloseHandleScope");
        LOAD_SYM(CreateStringUtf8, "OH_JSVM_CreateStringUtf8");
        LOAD_SYM(CompileScript, "OH_JSVM_CompileScript");
        LOAD_SYM(RunScript, "OH_JSVM_RunScript");
        LOAD_SYM(GetGlobal, "OH_JSVM_GetGlobal");
        LOAD_SYM(GetNamedProperty, "OH_JSVM_GetNamedProperty");
        LOAD_SYM(SetNamedProperty, "OH_JSVM_SetNamedProperty");
        LOAD_SYM(CallFunction, "OH_JSVM_CallFunction");
        LOAD_SYM(CreateFunction, "OH_JSVM_CreateFunction");
        LOAD_SYM(GetCbInfo, "OH_JSVM_GetCbInfo");
        LOAD_SYM(CreateInt32, "OH_JSVM_CreateInt32");
        LOAD_SYM(GetValueInt32, "OH_JSVM_GetValueInt32");
        LOAD_SYM(CreateBigintInt64, "OH_JSVM_CreateBigintInt64");
        LOAD_SYM(GetValueBigintUint64, "OH_JSVM_GetValueBigintUint64");
        LOAD_SYM(GetArraybufferInfo, "OH_JSVM_GetArraybufferInfo");
        GetTypedarrayInfo = reinterpret_cast<decltype(GetTypedarrayInfo)>(dlsym(handle, "OH_JSVM_GetTypedarrayInfo"));
        LOAD_SYM(CreateReference, "OH_JSVM_CreateReference");
        LOAD_SYM(GetReferenceValue, "OH_JSVM_GetReferenceValue");
        LOAD_SYM(DeleteReference, "OH_JSVM_DeleteReference");
        LOAD_SYM(GetAndClearLastException, "OH_JSVM_GetAndClearLastException");
        ThrowError = reinterpret_cast<decltype(ThrowError)>(dlsym(handle, "OH_JSVM_ThrowError"));
        LOAD_SYM(CoerceToString, "OH_JSVM_CoerceToString");
        LOAD_SYM(GetValueStringUtf8, "OH_JSVM_GetValueStringUtf8");
        LOAD_SYM(CompileWasmModule, "OH_JSVM_CompileWasmModule");
        LOAD_SYM(CompileWasmFunction, "OH_JSVM_CompileWasmFunction");
        LOAD_SYM(CreateWasmCache, "OH_JSVM_CreateWasmCache");
        LOAD_SYM(ReleaseCache, "OH_JSVM_ReleaseCache");
        MemoryPressureNotification = reinterpret_cast<decltype(MemoryPressureNotification)>(
            dlsym(handle, "OH_JSVM_MemoryPressureNotification"));
#undef LOAD_SYM
        if (!sInited) {
            Init(nullptr);
            sInitPid = getpid();
            sInited = true;
        }
        return true;
    }
};

class JsvmFortEngine {
public:
    ~JsvmFortEngine() { shutdown(); }

    bool init(const HybridJitConfig& cfg, std::string& detailOut, bool isCompilerOnly = false) {
        if (!cfg.wasmCacheDir.empty()) {
            diskCache_.setDirectory(cfg.wasmCacheDir);
        }
        if (!api_.load()) {
            detailOut = "libjsvm.so unavailable";
            return false;
        }
        JSVM_CreateVMOptions vmOpts{};
        if (api_.CreateVM(&vmOpts, &vm_) != JSVM_OK || !vm_) {
            detailOut = "OH_JSVM_CreateVM failed";
            return false;
        }
        api_.OpenVMScope(vm_, &vmScope_);
        if (api_.CreateEnv(vm_, 0, nullptr, &env_) != JSVM_OK || !env_) {
            detailOut = "OH_JSVM_CreateEnv failed";
            return false;
        }
        api_.OpenEnvScope(env_, &envScope_);

        JSVM_HandleScope hs = nullptr;
        api_.OpenHandleScope(env_, &hs);

        // 1. Probe FORT executable memory via minimal Wasm compile + CreateWasmCache > 0B
        static const uint8_t kTinyProbeWasm[] = {
            0x00,0x61,0x73,0x6D,0x01,0x00,0x00,0x00,
            0x01,0x05,0x01,0x60,0x00,0x01,0x7F,
            0x03,0x02,0x01,0x00,
            0x07,0x05,0x01,0x01,0x66,0x00,0x00,
            0x0A,0x06,0x01,0x04,0x00,0x41,0x2A,0x0B
        };

        JSVM_Value probeMod = nullptr;
        bool cacheRejected = false;
        JSVM_Status pst = api_.CompileWasmModule(env_, kTinyProbeWasm, sizeof(kTinyProbeWasm),
                                                 nullptr, 0, &cacheRejected, &probeMod);
        if (pst != JSVM_OK) {
            detailOut = "OH_JSVM_CompileWasmModule failed (" + drainException() + ")";
            api_.CloseHandleScope(env_, hs);
            return false;
        }
        api_.CompileWasmFunction(env_, probeMod, 0, JSVM_WASM_OPT_HIGH);
        const uint8_t* cData = nullptr;
        size_t cLen = 0;
        JSVM_Status cst = api_.CreateWasmCache(env_, probeMod, &cData, &cLen);
        if (cData) api_.ReleaseCache(env_, cData, JSVM_CACHE_TYPE_WASM);
        if (cst != JSVM_OK || cLen == 0) {
            detailOut = "FORT JIT unavailable (WasmCache=0B: Shield Mode or missing ALLOW_EXECUTABLE_FORT_MEMORY)";
            api_.CloseHandleScope(env_, hs);
            return false;
        }

        fortReady_ = true;
        if (isCompilerOnly) {
            api_.CloseHandleScope(env_, hs);
            detailOut = "OH_JSVM FORT async compiler isolate ready";
            return true;
        }

        // 2. Register native env.slow_load / env.slow_store / env.dispatch_cross callbacks
        sGetCbInfo = api_.GetCbInfo;
        JSVM_Value glob = nullptr;
        api_.GetGlobal(env_, &glob);
        slowLoadCb_.callback = &JsvmFortEngine::slowLoadCallback;
        slowLoadCb_.data = this;
        slowStoreCb_.callback = &JsvmFortEngine::slowStoreCallback;
        slowStoreCb_.data = this;
        dispatchCrossCb_.callback = &JsvmFortEngine::dispatchCrossCallback;
        dispatchCrossCb_.data = this;
        JSVM_Value fnSlowLoad = nullptr, fnSlowStore = nullptr, fnDispCross = nullptr;
        if (api_.CreateFunction(env_, "__hjSlowLoad", JSVM_AUTO_LENGTH, &slowLoadCb_, &fnSlowLoad) == JSVM_OK &&
            api_.CreateFunction(env_, "__hjSlowStore", JSVM_AUTO_LENGTH, &slowStoreCb_, &fnSlowStore) == JSVM_OK &&
            api_.CreateFunction(env_, "__hjDispatchCross", JSVM_AUTO_LENGTH, &dispatchCrossCb_, &fnDispCross) == JSVM_OK) {
            api_.SetNamedProperty(env_, glob, "__hjSlowLoad", fnSlowLoad);
            api_.SetNamedProperty(env_, glob, "__hjSlowStore", fnSlowStore);
            api_.SetNamedProperty(env_, glob, "__hjDispatchCross", fnDispCross);
        }

        // 3. Allocate 4 GiB shared WebAssembly.Memory (mem0 for L3/AOT zero-copy + Atomics),
        //    64 MiB non-shared alias (memL2b for precompiled L2-B codec Wasm), and 64 KiB mem1 (HybridGuestRegs).
        char initJs[1600];
        bool sharedOk = false;
        if (api_.GetTypedarrayInfo) {
            std::snprintf(initJs, sizeof(initJs),
                "globalThis.__hjMem0 = new WebAssembly.Memory({ initial: %u, maximum: %u, shared: true });\n"
                "globalThis.__hjMemL2b = new WebAssembly.Memory({ initial: %u, maximum: %u });\n"
                "globalThis.__hjMem1 = new WebAssembly.Memory({ initial: %u, maximum: %u });\n"
                "globalThis.__hjMakeL2b = function(mod) {\n"
                "  return (new WebAssembly.Instance(mod, { env: { ram: globalThis.__hjMemL2b } })).exports;\n"
                "};\n"
                "globalThis.__hjMakeL3 = function(mod) {\n"
                "  return (new WebAssembly.Instance(mod, { env: {\n"
                "    mem0: globalThis.__hjMem0, mem1: globalThis.__hjMem1,\n"
                "    slow_load: globalThis.__hjSlowLoad, slow_store: globalThis.__hjSlowStore\n"
                "  } })).exports.run;\n"
                "};\n"
                "globalThis.__hjMakeAot = function(mod) {\n"
                "  return (new WebAssembly.Instance(mod, { env: {\n"
                "    mem0: globalThis.__hjMem0, mem1: globalThis.__hjMem1,\n"
                "    slow_load: globalThis.__hjSlowLoad, slow_store: globalThis.__hjSlowStore,\n"
                "    dispatch_cross: globalThis.__hjDispatchCross\n"
                "  } })).exports.dispatch;\n"
                "};\n"
                "new Uint8Array(globalThis.__hjMem0.buffer);",
                kMem0Pages, kMem0Pages, kMemL2bPages, kMemL2bPages, kMem1Pages, kMem1Pages);
            JSVM_Value ta0 = nullptr;
            if (evalJs(initJs, &ta0) && ta0) {
                JSVM_TypedarrayType ttype{};
                size_t tlen = 0, boff = 0;
                JSVM_Value ab = nullptr;
                if (api_.GetTypedarrayInfo(env_, ta0, &ttype, &tlen, &mem0Ptr_, &ab, &boff) == JSVM_OK &&
                    mem0Ptr_ && tlen >= (static_cast<size_t>(kMem0Pages) << 16)) {
                    mem0Len_ = tlen;
                    mem0Shared_ = true;
                    sharedOk = true;
                }
            } else {
                (void)drainException();
            }
        }
        if (!sharedOk) {
            std::snprintf(initJs, sizeof(initJs),
                "globalThis.__hjMem0 = new WebAssembly.Memory({ initial: %u, maximum: %u });\n"
                "globalThis.__hjMemL2b = globalThis.__hjMem0;\n"
                "globalThis.__hjMem1 = new WebAssembly.Memory({ initial: %u, maximum: %u });\n"
                "globalThis.__hjMakeL2b = function(mod) {\n"
                "  return (new WebAssembly.Instance(mod, { env: { ram: globalThis.__hjMemL2b } })).exports;\n"
                "};\n"
                "globalThis.__hjMakeL3 = function(mod) {\n"
                "  return (new WebAssembly.Instance(mod, { env: {\n"
                "    mem0: globalThis.__hjMem0, mem1: globalThis.__hjMem1,\n"
                "    slow_load: globalThis.__hjSlowLoad, slow_store: globalThis.__hjSlowStore\n"
                "  } })).exports.run;\n"
                "};\n"
                "globalThis.__hjMakeAot = function(mod) {\n"
                "  return (new WebAssembly.Instance(mod, { env: {\n"
                "    mem0: globalThis.__hjMem0, mem1: globalThis.__hjMem1,\n"
                "    slow_load: globalThis.__hjSlowLoad, slow_store: globalThis.__hjSlowStore,\n"
                "    dispatch_cross: globalThis.__hjDispatchCross\n"
                "  } })).exports.dispatch;\n"
                "};\n"
                "globalThis.__hjMem0.buffer;",
                kMem0Pages, kMem0Pages, kMem1Pages, kMem1Pages);
            JSVM_Value buf0 = nullptr;
            if (!evalJs(initJs, &buf0) ||
                api_.GetArraybufferInfo(env_, buf0, &mem0Ptr_, &mem0Len_) != JSVM_OK || !mem0Ptr_) {
                detailOut = "Failed to allocate HybridJit Wasm Memory 0: " + drainException();
                api_.CloseHandleScope(env_, hs);
                return false;
            }
            mem0Shared_ = false;
        }

        JSVM_Value buf1 = nullptr, bufL2b = nullptr;
        if (!evalJs("globalThis.__hjMem1.buffer;", &buf1) ||
            api_.GetArraybufferInfo(env_, buf1, &mem1Ptr_, &mem1Len_) != JSVM_OK || !mem1Ptr_) {
            detailOut = "Failed to allocate HybridJit Wasm Memory 1: " + drainException();
            api_.CloseHandleScope(env_, hs);
            return false;
        }
        if (mem0Shared_) {
            if (!evalJs("globalThis.__hjMemL2b.buffer;", &bufL2b) ||
                api_.GetArraybufferInfo(env_, bufL2b, &memL2bPtr_, &memL2bLen_) != JSVM_OK || !memL2bPtr_) {
                memL2bPtr_ = nullptr;
                memL2bLen_ = 0;
            }
        } else {
            memL2bPtr_ = mem0Ptr_;
            memL2bLen_ = mem0Len_;
        }

        api_.CreateReference(env_, glob, 1, &globalRef_);
        JSVM_Value fnL2b = nullptr, fnL3 = nullptr, fnAot = nullptr;
        api_.GetNamedProperty(env_, glob, "__hjMakeL2b", &fnL2b);
        api_.GetNamedProperty(env_, glob, "__hjMakeL3", &fnL3);
        api_.GetNamedProperty(env_, glob, "__hjMakeAot", &fnAot);
        api_.CreateReference(env_, fnL2b, 1, &makeL2bRef_);
        api_.CreateReference(env_, fnL3, 1, &makeL3Ref_);
        if (fnAot) api_.CreateReference(env_, fnAot, 1, &makeAotRef_);

        // 4. Load & compile L2-B Source-Wasm codec module if present
        if (!cfg.wasmLibsDir.empty() && memL2bPtr_) {
            std::string l2bPath = cfg.wasmLibsDir + "/libsvbox_wasm_codec.wasm";
            l2bReady_ = loadL2bModule(l2bPath);
        }

        api_.CloseHandleScope(env_, hs);
        detailOut = std::string("OH_JSVM FORT active (cacheProbe=") + std::to_string(cLen) +
                    "B, mem0=" + (mem0Shared_ ? "4GiB-shared" : "4GiB") +
                    ", L2-B=" + (l2bReady_ ? "ready" : "absent") +
                    ", workers=" + std::to_string(kExecWorkerCount) + "+1async, SPSC=31)";
        return true;
    }

    bool fortReady() const { return fortReady_; }
    bool l2bReady() const { return l2bReady_; }
    bool mem0Shared() const { return mem0Shared_; }

    bool bindSession(const std::shared_ptr<GuestSession>& sess) {
        if (!mem0Ptr_ || !sess || sess->memfd < 0) return false;
        if (activeSession_ == sess && activeMemfd_ == sess->memfd && activeArenaBytes_ == sess->arenaBytes) {
            return true;
        }
        size_t mapLen = sess->arenaBytes < mem0Len_ ? sess->arenaBytes : mem0Len_;
        void* res = mmap(mem0Ptr_, mapLen, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, sess->memfd, 0);
        if (res != mem0Ptr_) {
            HJ_LOGW("mmap(MAP_FIXED) alias failed errno=%{public}d", errno);
            return false;
        }
        if (memL2bPtr_ && memL2bPtr_ != mem0Ptr_ && memL2bLen_ > 0) {
            size_t l2bMapLen = sess->arenaBytes < memL2bLen_ ? sess->arenaBytes : memL2bLen_;
            (void)mmap(memL2bPtr_, l2bMapLen, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, sess->memfd, 0);
        }
        activeSession_ = sess;
        activeMemfd_ = sess->memfd;
        activeArenaBytes_ = sess->arenaBytes;
        activePid_ = sess->pid;
        return true;
    }

    void detachIfClosed() {
        if (activeSession_ && activeSession_->closed.load(std::memory_order_acquire) && mem0Ptr_) {
            (void)mmap(mem0Ptr_, mem0Len_, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            if (memL2bPtr_ && memL2bPtr_ != mem0Ptr_ && memL2bLen_ > 0) {
                (void)mmap(memL2bPtr_, memL2bLen_, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            }
            activeSession_.reset();
            activeMemfd_ = -1;
            activeArenaBytes_ = 0;
            activePid_ = 0;
        }
    }

    // Background compiler isolate: ARM64 -> Wasm32 -> OH_JSVM TurboFan HIGH -> WasmDiskCache
    static bool codeHasBackwardBranch(const uint8_t* code, size_t len) {
        for (size_t off = 0; off + 4u <= len; off += 4u) {
            uint32_t w = 0;
            std::memcpy(&w, code + off, 4u);
            if ((w & 0xFC000000u) == 0x14000000u) { // B imm26
                if ((w & 0x02000000u) != 0u) return true;
            } else if ((w & 0xFF000010u) == 0x54000000u || // B.cond imm19
                       (w & 0x7E000000u) == 0x34000000u) { // CBZ/CBNZ imm19
                if ((w & 0x00800000u) != 0u) return true;
            } else if ((w & 0x7E000000u) == 0x36000000u) { // TBZ/TBNZ imm14
                if ((w & 0x00040000u) != 0u) return true;
            }
        }
        return false;
    }

    bool compileL3Background(const CompileTask& task, L3CompileRegistry& reg, bool& diskCacheHit,
                             bool sharedMem0) {
        diskCacheHit = false;
        if (!fortReady_ || task.code.size() < 4 ||
            (task.code.size() < 64u && !codeHasBackwardBranch(task.code.data(), task.code.size()))) {
            std::lock_guard<std::mutex> lk(reg.mu);
            reg.entries[task.funcHash].state = L3CompileState::kUnsupported;
            return false;
        }
        L3RegionCompileOut regOut{};
        bool spEsc = false;
        if (!compileArm64FuncToWasm(task.funcPc, task.winLo, task.entryLen,
                                    task.code.data(), static_cast<uint32_t>(task.code.size()),
                                    regOut, &spEsc, sharedMem0)) {
            std::lock_guard<std::mutex> lk(reg.mu);
            reg.entries[task.funcHash].state = L3CompileState::kUnsupported;
            return false;
        }

        uint64_t wHash = arm64_jit::WasmDiskCache::hashBytes(regOut.wasmBytes.data(), regOut.wasmBytes.size(),
                                                             kL3SchemaSeed ^ task.funcPc);
        std::vector<uint8_t> cachedBlob;
        bool diskHit = diskCache_.isEnabled() &&
                       diskCache_.load(wHash, static_cast<uint32_t>(regOut.wasmBytes.size()), cachedBlob);

        JSVM_HandleScope hs = nullptr;
        api_.OpenHandleScope(env_, &hs);
        JSVM_Value mod = nullptr;
        bool cacheRejected = false;
        JSVM_Status st = api_.CompileWasmModule(
            env_, regOut.wasmBytes.data(), regOut.wasmBytes.size(),
            diskHit ? cachedBlob.data() : nullptr,
            diskHit ? cachedBlob.size() : 0,
            &cacheRejected, &mod);
        if (st != JSVM_OK || !mod) {
            (void)drainException();
            api_.CloseHandleScope(env_, hs);
            std::lock_guard<std::mutex> lk(reg.mu);
            reg.entries[task.funcHash].state = L3CompileState::kUnsupported;
            return false;
        }
        if (!diskHit || cacheRejected) {
            for (uint32_t fi = 3u; fi < regOut.totalWasmFuncs; ++fi) {
                api_.CompileWasmFunction(env_, mod, fi, JSVM_WASM_OPT_HIGH);
            }
            if (diskCache_.isEnabled()) {
                const uint8_t* cData = nullptr;
                size_t cLen = 0;
                if (api_.CreateWasmCache(env_, mod, &cData, &cLen) == JSVM_OK && cData && cLen > 0) {
                    diskCache_.store(wHash, static_cast<uint32_t>(regOut.wasmBytes.size()), cData, cLen);
                    api_.ReleaseCache(env_, cData, JSVM_CACHE_TYPE_WASM);
                }
            }
        } else {
            diskCacheHit = true;
        }
        api_.CloseHandleScope(env_, hs);

        std::lock_guard<std::mutex> lk(reg.mu);
        auto& ent = reg.entries[task.funcHash];
        ent.wHash = wHash;
        ent.spEscapes = spEsc;
        ent.soBase = regOut.soBase;
        ent.entryTableIdx = regOut.entryTableIdx;
        ent.totalWasmFuncs = regOut.totalWasmFuncs;
        ent.funcEntries = std::move(regOut.funcEntries);
        ent.wasmBytes = std::move(regOut.wasmBytes);
        ent.state = L3CompileState::kReady;
        return true;
    }

    bool execL2b(uint32_t symId, const uint64_t args[8], uint64_t& retOut) {
        if (!fortReady_ || !l2bReady_ || symId == 0 || symId > 7 || !l2bFnRefs_[symId]) {
            return false;
        }
        JSVM_HandleScope hs = nullptr;
        api_.OpenHandleScope(env_, &hs);
        JSVM_Value glob = nullptr, fn = nullptr, resVal = nullptr;
        api_.GetReferenceValue(env_, globalRef_, &glob);
        api_.GetReferenceValue(env_, l2bFnRefs_[symId], &fn);

        JSVM_Value jargs[5]{};
        size_t argc = 0;
        bool ret64FromMem = false;

        if (symId == kL2bSymCrc32 || symId == kL2bSymAdler32) {
            api_.CreateInt32(env_, static_cast<int32_t>(args[0]), &jargs[0]);
            api_.CreateInt32(env_, static_cast<int32_t>(args[1]), &jargs[1]);
            api_.CreateInt32(env_, static_cast<int32_t>(args[2]), &jargs[2]);
            argc = 3;
        } else if (symId == kL2bSymLz4Decompress) {
            api_.CreateInt32(env_, static_cast<int32_t>(args[0]), &jargs[0]);
            api_.CreateInt32(env_, static_cast<int32_t>(args[1]), &jargs[1]);
            api_.CreateInt32(env_, static_cast<int32_t>(args[2]), &jargs[2]);
            api_.CreateInt32(env_, static_cast<int32_t>(args[3]), &jargs[3]);
            argc = 4;
        } else if (symId == kL2bSymXxh32) {
            api_.CreateInt32(env_, static_cast<int32_t>(args[0]), &jargs[0]);
            api_.CreateInt32(env_, static_cast<int32_t>(args[1]), &jargs[1]);
            api_.CreateInt32(env_, static_cast<int32_t>(args[2]), &jargs[2]);
            argc = 3;
        } else if (symId == kL2bSymXxh64 || symId == kL2bSymFnv1a64) {
            api_.CreateInt32(env_, static_cast<int32_t>(args[0]), &jargs[0]);
            api_.CreateInt32(env_, static_cast<int32_t>(args[1]), &jargs[1]);
            api_.CreateInt32(env_, static_cast<int32_t>(args[2] & 0xFFFFFFFFULL), &jargs[2]);
            api_.CreateInt32(env_, static_cast<int32_t>(args[2] >> 32), &jargs[3]);
            api_.CreateInt32(env_, static_cast<int32_t>(kL2bOut64Off), &jargs[4]);
            argc = 5;
            ret64FromMem = true;
        } else if (symId == kL2bSymBenchShaMix) {
            api_.CreateInt32(env_, static_cast<int32_t>(args[0]), &jargs[0]);
            api_.CreateInt32(env_, static_cast<int32_t>(args[1]), &jargs[1]);
            api_.CreateInt32(env_, static_cast<int32_t>(args[2]), &jargs[2]);
            api_.CreateInt32(env_, static_cast<int32_t>(kL2bOut64Off), &jargs[3]);
            argc = 4;
            ret64FromMem = true;
        } else {
            api_.CloseHandleScope(env_, hs);
            return false;
        }

        JSVM_Status st = api_.CallFunction(env_, glob, fn, argc, jargs, &resVal);
        bool ok = false;
        if (st == JSVM_OK) {
            int32_t rv = 0;
            api_.GetValueInt32(env_, resVal, &rv);
            if (ret64FromMem) {
                uint64_t val64 = 0;
                const uint8_t* l2bBase = static_cast<const uint8_t*>(memL2bPtr_ ? memL2bPtr_ : mem0Ptr_);
                std::memcpy(&val64, l2bBase + kL2bOut64Off, 8);
                retOut = val64;
            } else if (symId == kL2bSymLz4Decompress) {
                retOut = static_cast<uint64_t>(static_cast<int64_t>(rv)); // preserve negative error code
            } else {
                retOut = static_cast<uint64_t>(static_cast<uint32_t>(rv));
            }
            ok = true;
        } else {
            (void)drainException();
        }
        api_.CloseHandleScope(env_, hs);
        return ok;
    }

    uint32_t execL3(HybridRpcHeader* hdr, uint64_t arenaBytes,
                    L3CompileRegistry& sharedReg,
                    bool& newlyCompiled, bool& cacheHit) {
        return execL3Core(hdr->func_pc, hdr->func_hash, hdr->code_len,
                          hdr->arena_guest_base, arenaBytes, hdr->regs,
                          nullptr, nullptr, sharedReg, newlyCompiled, cacheHit);
    }

    uint32_t execL3Slot(HybridSpscSlot* slot, HybridSpscAux* aux, uint64_t arenaBytes,
                        L3CompileRegistry& sharedReg,
                        bool& newlyCompiled, bool& cacheHit) {
        return execL3Core(slot->func_pc, slot->func_hash, 0u,
                          slot->arena_guest_base, arenaBytes, slot->regs,
                          slot, aux, sharedReg, newlyCompiled, cacheHit);
    }

    uint32_t execL3Core(uint64_t funcPc, uint64_t funcHash, uint32_t codeLen,
                        uint64_t arenaGuestBase, uint64_t arenaBytes,
                        HybridGuestRegs& guestRegs,
                        HybridSpscSlot* spscSlot, HybridSpscAux* spscAux,
                        L3CompileRegistry& sharedReg,
                        bool& newlyCompiled, bool& cacheHit) {
        newlyCompiled = false;
        cacheHit = false;
        if (!fortReady_ || !mem0Ptr_ || !mem1Ptr_) return kHybridStFortDisabled;

        JSVM_Ref fnRef = nullptr;
        uint64_t entrySoBase = funcPc & ~4095ULL;
        uint32_t entryTableIdx = 0u;
        auto it = l3Refs_.find(funcHash);
        if (it != l3Refs_.end()) {
            fnRef = it->second.fnRef;
            entrySoBase = it->second.soBase;
            entryTableIdx = it->second.tableIdx;
            if (!fnRef) return kHybridStUnsupported;
            cacheHit = true; // hot in-RAM compiled FORT function
        } else {
            // Check shared registry first (populated by background compiler isolate!)
            std::vector<uint8_t> wasmBytes;
            uint64_t wHash = 0;
            uint32_t totalWasmFuncs = 14u;
            std::vector<std::pair<uint64_t, uint32_t>> funcEntries;
            bool haveWasm = false;
            {
                std::lock_guard<std::mutex> lk(sharedReg.mu);
                auto sit = sharedReg.entries.find(funcHash);
                if (sit != sharedReg.entries.end()) {
                    if (sit->second.state == L3CompileState::kUnsupported) {
                        l3Refs_[funcHash] = L3InstRef{};
                        return kHybridStUnsupported;
                    }
                    if (sit->second.state == L3CompileState::kReady && !sit->second.wasmBytes.empty()) {
                        wasmBytes = sit->second.wasmBytes;
                        wHash = sit->second.wHash;
                        entrySoBase = sit->second.soBase;
                        entryTableIdx = sit->second.entryTableIdx;
                        totalWasmFuncs = sit->second.totalWasmFuncs;
                        funcEntries = sit->second.funcEntries;
                        haveWasm = true;
                    }
                }
            }

            if (!haveWasm) {
                if (codeLen < 4 || codeLen > kHybridRpcCodeBufCap) {
                    l3Refs_[funcHash] = L3InstRef{};
                    return kHybridStUnsupported;
                }
                const uint8_t* codePtr = static_cast<const uint8_t*>(mem0Ptr_) + kHybridRpcCodeBufOff;
                L3RegionCompileOut regOut{};
                bool spEsc = false;
                if (!compileArm64FuncToWasm(funcPc, funcPc & ~4095ULL, codeLen,
                                            codePtr, codeLen, regOut, &spEsc, mem0Shared_)) {
                    l3Refs_[funcHash] = L3InstRef{};
                    std::lock_guard<std::mutex> lk(sharedReg.mu);
                    sharedReg.entries[funcHash].state = L3CompileState::kUnsupported;
                    return kHybridStUnsupported;
                }
                wasmBytes = std::move(regOut.wasmBytes);
                entrySoBase = regOut.soBase;
                entryTableIdx = regOut.entryTableIdx;
                totalWasmFuncs = regOut.totalWasmFuncs;
                funcEntries = std::move(regOut.funcEntries);
                wHash = arm64_jit::WasmDiskCache::hashBytes(wasmBytes.data(), wasmBytes.size(),
                                                            kL3SchemaSeed ^ funcPc);
                {
                    std::lock_guard<std::mutex> lk(sharedReg.mu);
                    sharedReg.entries[funcHash].spEscapes = spEsc;
                }
            }

            JSVM_HandleScope hs = nullptr;
            api_.OpenHandleScope(env_, &hs);

            std::vector<uint8_t> cachedBlob;
            bool diskHit = diskCache_.isEnabled() &&
                           diskCache_.load(wHash, static_cast<uint32_t>(wasmBytes.size()), cachedBlob);

            JSVM_Value mod = nullptr;
            bool cacheRejected = false;
            JSVM_Status st = api_.CompileWasmModule(
                env_, wasmBytes.data(), wasmBytes.size(),
                diskHit ? cachedBlob.data() : nullptr,
                diskHit ? cachedBlob.size() : 0,
                &cacheRejected, &mod);
            if (st != JSVM_OK || !mod) {
                (void)drainException();
                api_.CloseHandleScope(env_, hs);
                l3Refs_[funcHash] = L3InstRef{};
                return kHybridStUnsupported;
            }
            if (!diskHit || cacheRejected) {
                for (uint32_t fi = 3u; fi < totalWasmFuncs; ++fi) {
                    api_.CompileWasmFunction(env_, mod, fi, JSVM_WASM_OPT_HIGH);
                }
                if (diskCache_.isEnabled()) {
                    const uint8_t* cData = nullptr;
                    size_t cLen = 0;
                    if (api_.CreateWasmCache(env_, mod, &cData, &cLen) == JSVM_OK && cData && cLen > 0) {
                        diskCache_.store(wHash, static_cast<uint32_t>(wasmBytes.size()), cData, cLen);
                        api_.ReleaseCache(env_, cData, JSVM_CACHE_TYPE_WASM);
                    }
                }
                newlyCompiled = !haveWasm;
            } else {
                cacheHit = true;
            }

            if (!haveWasm) {
                std::lock_guard<std::mutex> lk(sharedReg.mu);
                auto& ent = sharedReg.entries[funcHash];
                if (ent.state != L3CompileState::kReady) {
                    ent.wHash = wHash;
                    ent.soBase = entrySoBase;
                    ent.entryTableIdx = entryTableIdx;
                    ent.totalWasmFuncs = totalWasmFuncs;
                    ent.funcEntries = funcEntries;
                    ent.wasmBytes = wasmBytes;
                    ent.state = L3CompileState::kReady;
                }
            }

            JSVM_Value glob = nullptr, makeAot = nullptr, runFn = nullptr;
            api_.GetReferenceValue(env_, globalRef_, &glob);
            api_.GetReferenceValue(env_, makeAotRef_, &makeAot);
            if (api_.CallFunction(env_, glob, makeAot, 1, &mod, &runFn) != JSVM_OK || !runFn) {
                (void)drainException();
                api_.CloseHandleScope(env_, hs);
                l3Refs_[funcHash] = L3InstRef{};
                return kHybridStUnsupported;
            }
            api_.CreateReference(env_, runFn, 1, &fnRef);
            L3InstRef iref{fnRef, entrySoBase, entryTableIdx};
            l3Refs_[funcHash] = iref;
            // Register ALL functions in this Region-JIT Wasm module for direct L3v2<->L3v2 cross-dispatch!
            l3ByPc_[funcPc] = iref;
            for (const auto& fe : funcEntries) {
                if (l3ByPc_.find(fe.first) == l3ByPc_.end()) {
                    l3ByPc_[fe.first] = L3InstRef{fnRef, entrySoBase, fe.second};
                }
            }
            api_.CloseHandleScope(env_, hs);
        }

        // Copy HybridGuestRegs + Stage 3 Direct mem1 8 KiB Stack & 4 KiB TLS Window!
        guestRegs.pause_flag = 0u;
        std::memcpy(mem1Ptr_, &guestRegs, sizeof(HybridGuestRegs));
        slowFaulted_ = false;
        slowMemCount_ = 0u;
        slowCbCount_ = 0u;
        slowMemNs_ = 0ULL;
        writeCount_ = 0u;
        roCacheGen_++;
        activeSlot_ = spscSlot;
        activeAux_ = spscAux;
        if (activeAux_) {
            activeAux_->write_count = 0u;
            activeAux_->sp_dirty = 0u;
            seedPrestagedAuxPages();
        }
        stageMem1WinFromAux();

        const uint64_t soBase = entrySoBase;
        activeAotLib_.reset();
        activeSoBase_ = soBase;
        activeArenaHi32_ = static_cast<uint32_t>(arenaGuestBase >> 32);
        crossDepth_ = 0u;
        crossCallCounter_ = 0u;

        JSVM_HandleScope hs = nullptr;
        api_.OpenHandleScope(env_, &hs);
        JSVM_Value glob = nullptr, fn = nullptr, resVal = nullptr;
        api_.GetReferenceValue(env_, globalRef_, &glob);
        api_.GetReferenceValue(env_, fnRef, &fn);

        JSVM_Value jargs[4]{};
        api_.CreateInt32(env_, static_cast<int32_t>(entryTableIdx), &jargs[0]);
        api_.CreateInt32(env_, static_cast<int32_t>(soBase & 0xFFFFFFFFULL), &jargs[1]);
        api_.CreateInt32(env_, static_cast<int32_t>(soBase >> 32), &jargs[2]);
        api_.CreateInt32(env_, static_cast<int32_t>(activeArenaHi32_), &jargs[3]);

        uint32_t status = kHybridStError;
        uint64_t execStartNs = nowNs();
        if (api_.CallFunction(env_, glob, fn, 4, jargs, &resVal) == JSVM_OK) {
            uint64_t execDurNs = nowNs() - execStartNs;
            int32_t rv = 0;
            api_.GetValueInt32(env_, resVal, &rv);
            status = static_cast<uint32_t>(rv);
            if (status == kHybridStOk || status == kHybridStNativeCall) {
                HybridGuestRegs outRegs{};
                std::memcpy(&outRegs, mem1Ptr_, sizeof(HybridGuestRegs));
                bool zeroProgress = (status == kHybridStNativeCall && outRegs.pc == funcPc);
                if (!zeroProgress) {
                    flushMem1WinBeforeCommit();
                    if (writeCount_ == 0u || commitPendingWrites()) {
                        // Stage 3 profitability gate: keep ONLY genuinely heavy >18us/35us loop kernels in L3v2!
                        const uint64_t rawNetNs = (execDurNs > slowMemNs_) ? (execDurNs - slowMemNs_) : 0ULL;
                        const uint64_t cbOverheadNs = static_cast<uint64_t>(slowCbCount_) * 3500ULL;
                        const uint64_t netWasmNs = (rawNetNs > cbOverheadNs) ? (rawNetNs - cbOverheadNs) : 0ULL;
                        bool shouldDemote = slowFaulted_ ||
                                            (slowMemCount_ > 8u) ||
                                            (slowCbCount_ > 16u && rawNetNs < static_cast<uint64_t>(slowCbCount_) * 5000ULL) ||
                                            (status == kHybridStNativeCall && netWasmNs < 35000ULL) ||
                                            (status == kHybridStOk && netWasmNs < 18000ULL);
                        static std::atomic<uint32_t> sDemoteLogs{0u};
                        static std::atomic<uint32_t> sKeepLogs{0u};
                        if (shouldDemote) {
                            if (sDemoteLogs.fetch_add(1u, std::memory_order_relaxed) < 16u) {
                                HJ_LOGW("L3v2 demote pc=0x%{public}llx st=%{public}u dur=%{public}lluns net=%{public}lluns slowMem=%{public}u outPc=0x%{public}llx",
                                        static_cast<unsigned long long>(funcPc), status,
                                        static_cast<unsigned long long>(execDurNs),
                                        static_cast<unsigned long long>(netWasmNs),
                                        slowMemCount_, static_cast<unsigned long long>(outRegs.pc));
                            }
                        } else if (sKeepLogs.fetch_add(1u, std::memory_order_relaxed) < 20u) {
                            HJ_LOGW("L3v2 KEEP pc=0x%{public}llx st=%{public}u dur=%{public}lluns net=%{public}lluns slowMem=%{public}u outPc=0x%{public}llx",
                                    static_cast<unsigned long long>(funcPc), status,
                                    static_cast<unsigned long long>(execDurNs),
                                    static_cast<unsigned long long>(netWasmNs),
                                    slowMemCount_, static_cast<unsigned long long>(outRegs.pc));
                        }
                        outRegs.pause_flag = shouldDemote ? 2u : 0u;
                        guestRegs = outRegs;
                    } else {
                        status = kHybridStError;
                    }
                } else if (slowFaulted_) {
                    status = kHybridStError;
                }
            } else if (slowFaulted_) {
                status = kHybridStError;
            }
        } else {
            (void)drainException();
            if (slowFaulted_) status = kHybridStError;
        }
        writeCount_ = 0u;
        if (status != kHybridStOk && status != kHybridStNativeCall && activeAux_) {
            activeAux_->write_count = 0u;
            activeAux_->sp_dirty = 0u;
        }
        activeSlot_ = nullptr;
        activeAux_ = nullptr;
        if (status == kHybridStUnsupported) {
            std::lock_guard<std::mutex> lk(sharedReg.mu);
            auto it2 = sharedReg.entries.find(funcHash);
            if (it2 != sharedReg.entries.end()) {
                it2->second.state = L3CompileState::kUnsupported;
            }
        }
        api_.CloseHandleScope(env_, hs);
        return status;
    }

    // Phase 4/5: Compile a PIC AOT Chunk Wasm module with TurboFan HIGH and persist to .wcache
    bool compileAotChunkToDisk(const arm64_jit::AotChunkResult& chunk, bool forceRecompile) {
        if (!fortReady_ || !diskCache_.isEnabled() || chunk.wasmBytes.empty()) return false;
        if (!forceRecompile && diskCache_.hasAotChunk(chunk.cacheKeyHex)) {
            return true;
        }
        JSVM_HandleScope hs = nullptr;
        api_.OpenHandleScope(env_, &hs);
        JSVM_Value mod = nullptr;
        bool cacheRejected = false;
        JSVM_Status st = api_.CompileWasmModule(
            env_, chunk.wasmBytes.data(), chunk.wasmBytes.size(),
            nullptr, 0, &cacheRejected, &mod);
        if (st != JSVM_OK || !mod) {
            std::string exc = drainException();
            HJ_LOGW("AOT chunk %{public}u CompileWasmModule failed (wasm=%{public}zuB funcs=%{public}u): %{public}s",
                    chunk.chunkId, chunk.wasmBytes.size(), chunk.funcCount, exc.c_str());
            api_.CloseHandleScope(env_, hs);
            return false;
        }
        // Tier up all defined functions in the chunk (imports = 3: slow_load, slow_store, dispatch_cross;
        // helpers = 9: resolve, 6 libc, dispatch, slow_indirect; user funcs = chunk.funcCount + chunk.extraFastLeafCount).
        const uint32_t firstDefined = 3u;
        const uint32_t totalFuncs = firstDefined + 9u + chunk.funcCount + chunk.extraFastLeafCount;
        for (uint32_t fi = firstDefined; fi < totalFuncs; ++fi) {
            api_.CompileWasmFunction(env_, mod, fi, JSVM_WASM_OPT_HIGH);
        }
        const uint8_t* cData = nullptr;
        size_t cLen = 0;
        bool stored = false;
        if (api_.CreateWasmCache(env_, mod, &cData, &cLen) == JSVM_OK && cData && cLen > 0) {
            stored = diskCache_.storeAotChunk(
                chunk.cacheKeyHex, chunk.wasmBytes.data(), chunk.wasmBytes.size(), cData, cLen);
            api_.ReleaseCache(env_, cData, JSVM_CACHE_TYPE_WASM);
        } else {
            // Even if CreateWasmCache returns 0, store PIC wasm bytes so runtime can still instantiate
            stored = diskCache_.storeAotChunk(
                chunk.cacheKeyHex, chunk.wasmBytes.data(), chunk.wasmBytes.size(), nullptr, 0);
        }
        api_.CloseHandleScope(env_, hs);
        if (++precompileCompiledCount_ % 8u == 0u) {
            notifyMemoryPressure(JSVM_MEMORY_PRESSURE_LEVEL_MODERATE);
        }
        return stored;
    }

    void notifyMemoryPressure(JSVM_MemoryPressureLevel level) {
        if (env_ && api_.MemoryPressureNotification) {
            (void)api_.MemoryPressureNotification(env_, level);
        }
    }

    void setWorkerShard(uint32_t wid, uint32_t count) {
        workerId_ = wid;
        workerCount_ = (count > 0u) ? count : 1u;
        // Dynamically scale per-worker Wasm AOT code cache based on physical host RAM
        // so mega-games (1000+ chunks) stay hot without LRU eviction thrashing!
        long pages = sysconf(_SC_PHYS_PAGES);
        long pageSz = sysconf(_SC_PAGE_SIZE);
        uint64_t totalRamBytes = (pages > 0 && pageSz > 0)
            ? static_cast<uint64_t>(pages) * static_cast<uint64_t>(pageSz)
            : 0ULL;
        if (totalRamBytes >= 12ULL * 1024ULL * 1024ULL * 1024ULL) {
            maxLoadedChunksPerWorker_ = 160u;
            maxWorkerWasmCodeBytes_ = 256ULL * 1024ULL * 1024ULL;
        } else if (totalRamBytes >= 8ULL * 1024ULL * 1024ULL * 1024ULL) {
            maxLoadedChunksPerWorker_ = 96u;
            maxWorkerWasmCodeBytes_ = 160ULL * 1024ULL * 1024ULL;
        } else {
            maxLoadedChunksPerWorker_ = 48u;
            maxWorkerWasmCodeBytes_ = 96ULL * 1024ULL * 1024ULL;
        }
    }

    void evictAotChunksIfNeeded(uint32_t incomingBytes) {
        if (!env_) return;
        bool evictedAny = false;
        const uint64_t now = nowNs();
        while ((aotChunkRefs_.size() >= maxLoadedChunksPerWorker_ ||
                aotLoadedCodeBytes_ + incomingBytes > maxWorkerWasmCodeBytes_) &&
               !aotChunkRefs_.empty()) {
            auto victim = aotChunkRefs_.end();
            uint64_t oldestTick = UINT64_MAX;
            for (auto it = aotChunkRefs_.begin(); it != aotChunkRefs_.end(); ++it) {
                if (it->second.pinned) continue; // never evict Hot-Chunk 0
                if (it->second.lastTick < oldestTick) {
                    oldestTick = it->second.lastTick;
                    victim = it;
                }
            }
            if (victim == aotChunkRefs_.end()) break;
            const uint64_t victimKey = victim->first;
            if (victim->second.ref) {
                api_.DeleteReference(env_, victim->second.ref);
            }
            if (aotLoadedCodeBytes_ >= victim->second.approxCodeBytes) {
                aotLoadedCodeBytes_ -= victim->second.approxCodeBytes;
            } else {
                aotLoadedCodeBytes_ = 0u;
            }
            aotChunkRefs_.erase(victim);
            // Anti-thrash: reset heat counter and apply a 30s cooldown so evicted chunks
            // cannot immediately re-queue themselves and cause an infinite evict/reload loop!
            aotChunkHits_.erase(victimKey);
            if (aotEvictedCooldown_.size() > 4096u) {
                aotEvictedCooldown_.clear();
            }
            aotEvictedCooldown_[victimKey] = now + kEvictCooldownNs;
            ++aotEvictCount_;
            evictedAny = true;
        }
        if (evictedAny) {
            lastEvictReloadNs_ = now;
            if (aotEvictCount_ % 8u == 0u) {
                notifyMemoryPressure(JSVM_MEMORY_PRESSURE_LEVEL_MODERATE);
            }
        }
    }

    JSVM_Ref ensureAotChunkRef(const std::shared_ptr<MountedAotLib>& lib,
                               uint32_t chunkId,
                               bool& outCacheHit,
                               uint64_t& outLoadNs) {
        outCacheHit = false;
        outLoadNs = 0;
        if (!lib || chunkId >= lib->meta.chunks.size() || !makeAotRef_) return nullptr;
        const uint64_t key = (static_cast<uint64_t>(lib->libId) << 32) | chunkId;
        auto it = aotChunkRefs_.find(key);
        if (it != aotChunkRefs_.end()) {
            it->second.lastTick = ++aotChunkLruTick_;
            outCacheHit = (it->second.ref != nullptr);
            return it->second.ref;
        }
        const auto& cm = lib->meta.chunks[chunkId];
        uint64_t t0 = nowNs();
        std::vector<uint8_t> wasmBytes, cachedBlob;
        if (!diskCache_.loadAotChunk(cm.cacheKeyHex, wasmBytes, cachedBlob) || wasmBytes.empty()) {
            aotChunkRefs_[key] = LoadedAotChunk{nullptr, ++aotChunkLruTick_, 0u, false};
            return nullptr;
        }
        uint32_t approxBytes = static_cast<uint32_t>(
            cachedBlob.empty() ? (wasmBytes.size() * 6u) : cachedBlob.size());
        if (approxBytes < 65536u) approxBytes = 65536u;
        evictAotChunksIfNeeded(approxBytes);

        JSVM_HandleScope hs = nullptr;
        api_.OpenHandleScope(env_, &hs);
        JSVM_Value mod = nullptr;
        bool cacheRejected = false;
        JSVM_Status st = api_.CompileWasmModule(
            env_, wasmBytes.data(), wasmBytes.size(),
            cachedBlob.empty() ? nullptr : cachedBlob.data(),
            cachedBlob.size(),
            &cacheRejected, &mod);
        if (st != JSVM_OK || !mod) {
            (void)drainException();
            api_.CloseHandleScope(env_, hs);
            aotChunkRefs_[key] = LoadedAotChunk{nullptr, ++aotChunkLruTick_, 0u, false};
            return nullptr;
        }
        if (cachedBlob.empty() || cacheRejected) {
            const uint32_t totalFuncs = 3u + 9u + cm.funcCount;
            for (uint32_t fi = 3u; fi < totalFuncs; ++fi) {
                api_.CompileWasmFunction(env_, mod, fi, JSVM_WASM_OPT_HIGH);
            }
            const uint8_t* cData = nullptr;
            size_t cLen = 0;
            if (api_.CreateWasmCache(env_, mod, &cData, &cLen) == JSVM_OK && cData && cLen > 0) {
                diskCache_.storeAotChunk(cm.cacheKeyHex, wasmBytes.data(), wasmBytes.size(), cData, cLen);
                api_.ReleaseCache(env_, cData, JSVM_CACHE_TYPE_WASM);
            }
        } else {
            outCacheHit = true;
        }

        JSVM_Value glob = nullptr, makeAot = nullptr, dispFn = nullptr;
        api_.GetReferenceValue(env_, globalRef_, &glob);
        api_.GetReferenceValue(env_, makeAotRef_, &makeAot);
        if (api_.CallFunction(env_, glob, makeAot, 1, &mod, &dispFn) != JSVM_OK || !dispFn) {
            (void)drainException();
            api_.CloseHandleScope(env_, hs);
            aotChunkRefs_[key] = LoadedAotChunk{nullptr, ++aotChunkLruTick_, 0u, false};
            return nullptr;
        }
        JSVM_Ref fnRef = nullptr;
        api_.CreateReference(env_, dispFn, 1, &fnRef);
        aotChunkRefs_[key] = LoadedAotChunk{fnRef, ++aotChunkLruTick_, approxBytes, chunkId == 0u};
        aotLoadedCodeBytes_ += approxBytes;
        api_.CloseHandleScope(env_, hs);
        outLoadNs = nowNs() - t0;
        if (outLoadNs > 250'000'000ULL && slowLoadLogs_ < 24u) {
            ++slowLoadLogs_;
            HJ_LOGW("AOT chunk load w=%{public}u lib=%{public}u chunk=%{public}u wasm=%{public}zuKB cache=%{public}zuKB ms=%{public}llu loaded=%{public}zu (%{public}lluMB) evicts=%{public}u",
                    workerId_, lib->libId, chunkId, wasmBytes.size() / 1024u, cachedBlob.size() / 1024u,
                    static_cast<unsigned long long>(outLoadNs / 1'000'000ULL),
                    aotChunkRefs_.size(),
                    static_cast<unsigned long long>(aotLoadedCodeBytes_ / (1024ULL * 1024ULL)),
                    aotEvictCount_);
        }
        return fnRef;
    }

    bool hasPendingChunkLoads() const { return !pendingChunkLoads_.empty(); }

    void recordColdChunkHitAndMaybeQueue(const std::shared_ptr<MountedAotLib>& lib, uint32_t chunkId) {
        if (!lib || chunkId >= lib->meta.chunks.size()) return;
        const uint64_t key = (static_cast<uint64_t>(lib->libId) << 32) | chunkId;
        if (aotChunkRefs_.find(key) != aotChunkRefs_.end()) return;
        if (chunkId == 0u) {
            queueChunkPreloadFront(lib, chunkId);
            return;
        }
        // Shard mega-lib non-0 chunks across workers so each chunk lives in only 1 Isolate (4x effective cache!)
        if (workerCount_ > 1u && lib->meta.chunks.size() > 8u && (chunkId % workerCount_) != workerId_) {
            return;
        }
        const uint64_t now = nowNs();
        auto coolIt = aotEvictedCooldown_.find(key);
        if (coolIt != aotEvictedCooldown_.end()) {
            if (now < coolIt->second) return;
            aotEvictedCooldown_.erase(coolIt);
        }
        if (aotChunkHits_.size() > 8192u) {
            aotChunkHits_.clear();
        }
        uint32_t hits = ++aotChunkHits_[key];
        const bool isMegaLib = (lib->meta.chunks.size() > 64u);
        const bool cacheNearFull = (aotChunkRefs_.size() + 2u >= maxLoadedChunksPerWorker_) ||
                                   (aotLoadedCodeBytes_ >= (maxWorkerWasmCodeBytes_ * 3u) / 4u);
        const uint32_t baseThreshold = isMegaLib ? 16u : kChunkHeatThreshold;
        const uint32_t threshold = cacheNearFull ? kChunkHeatThresholdFull : baseThreshold;
        if (cacheNearFull && lastEvictReloadNs_ != 0ULL && (now - lastEvictReloadNs_) < kEvictRateLimitNs) {
            return;
        }
        if (hits >= threshold && pendingChunkLoads_.size() < kMaxPendingChunkLoads) {
            queueChunkPreload(lib, chunkId);
        }
    }

    void queueChunkPreload(const std::shared_ptr<MountedAotLib>& lib, uint32_t chunkId) {
        if (!lib || chunkId >= lib->meta.chunks.size()) return;
        const uint64_t key = (static_cast<uint64_t>(lib->libId) << 32) | chunkId;
        if (aotChunkRefs_.find(key) != aotChunkRefs_.end()) return;
        if (pendingChunkLoads_.size() >= kMaxPendingChunkLoads) return;
        if (pendingChunkSet_.insert(key).second) {
            pendingChunkLoads_.emplace_back(lib, chunkId);
        }
    }

    void queueChunkPreloadFront(const std::shared_ptr<MountedAotLib>& lib, uint32_t chunkId) {
        if (!lib || chunkId >= lib->meta.chunks.size()) return;
        const uint64_t key = (static_cast<uint64_t>(lib->libId) << 32) | chunkId;
        if (aotChunkRefs_.find(key) != aotChunkRefs_.end()) return;
        if (pendingChunkSet_.insert(key).second) {
            pendingChunkLoads_.emplace_front(lib, chunkId);
        }
    }

    bool preloadOnePendingChunk(uint64_t& outLoadNs) {
        outLoadNs = 0;
        if (pendingChunkLoads_.empty()) return false;
        auto item = std::move(pendingChunkLoads_.front());
        pendingChunkLoads_.pop_front();
        const uint64_t key = (static_cast<uint64_t>(item.first->libId) << 32) | item.second;
        pendingChunkSet_.erase(key);
        if (item.second != 0u) {
            const uint64_t now = nowNs();
            const bool cacheNearFull = (aotChunkRefs_.size() + 1u >= maxLoadedChunksPerWorker_) ||
                                       (aotLoadedCodeBytes_ >= (maxWorkerWasmCodeBytes_ * 3u) / 4u);
            if (cacheNearFull && lastEvictReloadNs_ != 0ULL && (now - lastEvictReloadNs_) < kEvictRateLimitNs) {
                return false;
            }
        }
        bool hit = false;
        (void)ensureAotChunkRef(item.first, item.second, hit, outLoadNs);
        return true;
    }

    uint32_t execAotCore(uint32_t libId, uint32_t chunkId, uint32_t tableIdx,
                         uint64_t entryPc, uint64_t soBase, uint64_t arenaGuestBase,
                         HybridGuestRegs& guestRegs,
                         HybridSpscSlot* spscSlot, HybridSpscAux* spscAux,
                         AotLibRegistry& aotReg,
                         bool& cacheHit, uint64_t& loadNs, uint64_t& crossCalls) {
        cacheHit = false;
        loadNs = 0;
        crossCalls = 0;
        if (!fortReady_ || !mem0Ptr_ || !mem1Ptr_ || !makeAotRef_) return kHybridStFortDisabled;
        auto lib = aotReg.getById(libId);
        if (!lib || chunkId >= lib->meta.chunks.size()) return kHybridStUnsupported;

        // Non-blocking chunk lookup with hot-chunk gate:
        // - Tiny chunks (<=32 KiB, e.g. SVBoxBench / small libs, <1ms load) load synchronously.
        // - Hot-Chunk 0 preloads proactively on mount.
        // - Cold chunks (>32 KiB) must reach kChunkHeatThreshold (16) hits before deserializing,
        //   avoiding 200ms stalls and V8 committed Wasm code space OOM on 1-shot init code!
        const uint64_t key = (static_cast<uint64_t>(lib->libId) << 32) | chunkId;
        auto it = aotChunkRefs_.find(key);
        JSVM_Ref fnRef = nullptr;
        if (it == aotChunkRefs_.end()) {
            if (lib->meta.chunks[chunkId].wasmSize <= 32768u) {
                fnRef = ensureAotChunkRef(lib, chunkId, cacheHit, loadNs);
                if (!fnRef) return kHybridStUnsupported;
            } else {
                recordColdChunkHitAndMaybeQueue(lib, chunkId);
                return kHybridStPending;
            }
        } else {
            it->second.lastTick = ++aotChunkLruTick_;
            fnRef = it->second.ref;
            if (!fnRef) return kHybridStUnsupported;
            cacheHit = true;
        }

        guestRegs.pause_flag = 0u;
        std::memcpy(mem1Ptr_, &guestRegs, sizeof(HybridGuestRegs));
        slowFaulted_ = false;
        slowMemCount_ = 0u;
        slowCbCount_ = 0u;
        slowMemNs_ = 0ULL;
        writeCount_ = 0u;
        roCacheGen_++;
        activeSlot_ = spscSlot;
        activeAux_ = spscAux;
        if (activeAux_) {
            activeAux_->write_count = 0u;
            activeAux_->sp_dirty = 0u;
            seedPrestagedAuxPages();
        }
        // Legacy .wcache AOT uses exact byte-granular writeBuf_ (not mem1 stack window).
        clearMem1Win();

        activeAotLib_ = lib;
        activeSoBase_ = soBase;
        activeArenaHi32_ = static_cast<uint32_t>(arenaGuestBase >> 32);
        crossDepth_ = 0u;
        crossCallCounter_ = 0u;

        JSVM_HandleScope hs = nullptr;
        api_.OpenHandleScope(env_, &hs);
        JSVM_Value glob = nullptr, fn = nullptr, resVal = nullptr;
        api_.GetReferenceValue(env_, globalRef_, &glob);
        api_.GetReferenceValue(env_, fnRef, &fn);

        JSVM_Value jargs[4]{};
        api_.CreateInt32(env_, static_cast<int32_t>(tableIdx), &jargs[0]);
        api_.CreateInt32(env_, static_cast<int32_t>(soBase & 0xFFFFFFFFULL), &jargs[1]);
        api_.CreateInt32(env_, static_cast<int32_t>(soBase >> 32), &jargs[2]);
        api_.CreateInt32(env_, static_cast<int32_t>(activeArenaHi32_), &jargs[3]);

        uint32_t status = kHybridStError;
        uint64_t execStartNs = nowNs();
        if (api_.CallFunction(env_, glob, fn, 4, jargs, &resVal) == JSVM_OK) {
            uint64_t execDurNs = nowNs() - execStartNs;
            int32_t rv = 0;
            api_.GetValueInt32(env_, resVal, &rv);
            status = static_cast<uint32_t>(rv);
            if (status == kHybridStOk || status == kHybridStNativeCall) {
                HybridGuestRegs outRegs{};
                std::memcpy(&outRegs, mem1Ptr_, sizeof(HybridGuestRegs));
                bool zeroProgress = (status == kHybridStNativeCall && outRegs.pc == entryPc);
                if (!zeroProgress) {
                    if (writeCount_ == 0u || commitPendingWrites()) {
                        // Adaptive self-tuning: measure NET Wasm compute time excluding slow-mem & JSVM callback overhead.
                        const uint64_t rawNetNs = (execDurNs > slowMemNs_) ? (execDurNs - slowMemNs_) : 0ULL;
                        const uint64_t cbOverheadNs = static_cast<uint64_t>(slowCbCount_) * 3500ULL +
                                                      crossCallCounter_ * 15000ULL;
                        const uint64_t netWasmNs = (rawNetNs > cbOverheadNs) ? (rawNetNs - cbOverheadNs) : 0ULL;
                        bool shouldDemote = slowFaulted_ ||
                                            (slowMemCount_ > 6u) ||
                                            (slowCbCount_ > 12u && rawNetNs < static_cast<uint64_t>(slowCbCount_) * 5500ULL) ||
                                            (slowMemCount_ > 0u && netWasmNs < 20000ULL) ||
                                            (status == kHybridStNativeCall &&
                                             (slowMemCount_ > 0u || slowCbCount_ > 16u || netWasmNs < 20000ULL)) ||
                                            (status == kHybridStOk && crossCallCounter_ == 0u && netWasmNs < 2500ULL);
                        outRegs.pause_flag = shouldDemote ? 2u : 0u;
                        guestRegs = outRegs;
                    } else {
                        status = kHybridStError;
                    }
                } else if (slowFaulted_) {
                    status = kHybridStUnsupported;
                }
            } else if (slowFaulted_) {
                status = kHybridStUnsupported;
            }
        } else {
            (void)drainException();
            if (slowFaulted_) status = kHybridStError;
        }
        crossCalls = crossCallCounter_;
        activeAotLib_.reset();
        writeCount_ = 0u;
        if (status != kHybridStOk && status != kHybridStNativeCall && activeAux_) {
            activeAux_->write_count = 0u;
        }
        activeSlot_ = nullptr;
        activeAux_ = nullptr;
        api_.CloseHandleScope(env_, hs);
        return status;
    }

    const uint8_t* mem0Bytes() const { return static_cast<const uint8_t*>(mem0Ptr_); }
    size_t mem0Length() const { return mem0Len_; }

    void clearAotChunkRefs() {
        pendingChunkLoads_.clear();
        pendingChunkSet_.clear();
        aotChunkHits_.clear();
        aotEvictedCooldown_.clear();
        aotLoadedCodeBytes_ = 0u;
        lastEvictReloadNs_ = 0ULL;
        if (!env_) return;
        for (auto& kv : aotChunkRefs_) {
            if (kv.second.ref) api_.DeleteReference(env_, kv.second.ref);
        }
        aotChunkRefs_.clear();
        notifyMemoryPressure(JSVM_MEMORY_PRESSURE_LEVEL_CRITICAL);
    }

    void shutdown() {
        if (activeSession_ && mem0Ptr_) {
            (void)mmap(mem0Ptr_, mem0Len_, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            activeSession_.reset();
        }
        if (!env_) return;
        for (int i = 1; i <= 7; ++i) {
            if (l2bFnRefs_[i]) { api_.DeleteReference(env_, l2bFnRefs_[i]); l2bFnRefs_[i] = nullptr; }
        }
        for (auto& kv : l3Refs_) {
            if (kv.second.fnRef) api_.DeleteReference(env_, kv.second.fnRef);
        }
        l3Refs_.clear();
        l3ByPc_.clear();
        l3Perf_.clear();
        clearAotChunkRefs();
        if (makeL2bRef_) { api_.DeleteReference(env_, makeL2bRef_); makeL2bRef_ = nullptr; }
        if (makeL3Ref_) { api_.DeleteReference(env_, makeL3Ref_); makeL3Ref_ = nullptr; }
        if (makeAotRef_) { api_.DeleteReference(env_, makeAotRef_); makeAotRef_ = nullptr; }
        if (globalRef_) { api_.DeleteReference(env_, globalRef_); globalRef_ = nullptr; }
        if (envScope_) { api_.CloseEnvScope(env_, envScope_); envScope_ = nullptr; }
        api_.DestroyEnv(env_);
        env_ = nullptr;
        if (vmScope_) { api_.CloseVMScope(vm_, vmScope_); vmScope_ = nullptr; }
        if (vm_) { api_.DestroyVM(vm_); vm_ = nullptr; }
    }

private:
    static JSVM_Value JSVM_CDECL dispatchCrossCallback(JSVM_Env env, JSVM_CallbackInfo info) {
        size_t argc = 1;
        JSVM_Value argv[1]{};
        void* data = nullptr;
        if (!sGetCbInfo || sGetCbInfo(env, info, &argc, argv, nullptr, &data) != JSVM_OK || !data || argc < 1) {
            return nullptr;
        }
        auto* self = static_cast<JsvmFortEngine*>(data);
        uint64_t targetVa = 0;
        bool lossless = false;
        self->api_.GetValueBigintUint64(env, argv[0], &targetVa, &lossless);

        uint32_t outStatus = kHybridStNativeCall;
        bool dispatchedCross = false;
        if (self->activeAotLib_ && self->crossDepth_ < 64u && targetVa >= self->activeSoBase_) {
            uint64_t rel64 = targetVa - self->activeSoBase_;
            if (rel64 < 0x100000000ULL) {
                auto it = self->activeAotLib_->relDispatch.find(static_cast<uint32_t>(rel64));
                if (it != self->activeAotLib_->relDispatch.end()) {
                    uint32_t tgtChunk = it->second >> 16;
                    uint32_t tgtIdx = it->second & 0xFFFFu;
                    const uint64_t key = (static_cast<uint64_t>(self->activeAotLib_->libId) << 32) | tgtChunk;
                    auto cit = self->aotChunkRefs_.find(key);
                    JSVM_Ref fnRef = nullptr;
                    if (cit != self->aotChunkRefs_.end()) {
                        cit->second.lastTick = ++self->aotChunkLruTick_;
                        fnRef = cit->second.ref;
                    } else {
                        // Hot-chunk gated idle preload; yield cleanly at targetVa with 0 stall!
                        self->recordColdChunkHitAndMaybeQueue(self->activeAotLib_, tgtChunk);
                    }
                    if (fnRef) {
                        dispatchedCross = true;
                        self->crossDepth_++;
                        self->crossCallCounter_++;
                        JSVM_Value glob = nullptr, fn = nullptr, resVal = nullptr;
                        self->api_.GetReferenceValue(env, self->globalRef_, &glob);
                        self->api_.GetReferenceValue(env, fnRef, &fn);
                        JSVM_Value jargs[4]{};
                        self->api_.CreateInt32(env, static_cast<int32_t>(tgtIdx), &jargs[0]);
                        self->api_.CreateInt32(env, static_cast<int32_t>(self->activeSoBase_ & 0xFFFFFFFFULL), &jargs[1]);
                        self->api_.CreateInt32(env, static_cast<int32_t>(self->activeSoBase_ >> 32), &jargs[2]);
                        self->api_.CreateInt32(env, static_cast<int32_t>(self->activeArenaHi32_), &jargs[3]);
                        if (self->api_.CallFunction(env, glob, fn, 4, jargs, &resVal) == JSVM_OK && resVal) {
                            int32_t rv = 0;
                            self->api_.GetValueInt32(env, resVal, &rv);
                            outStatus = static_cast<uint32_t>(rv);
                        } else {
                            (void)self->drainException();
                            outStatus = kHybridStError;
                        }
                        self->crossDepth_--;
                        if (outStatus == kHybridStOk) {
                            JSVM_Value ret = nullptr;
                            self->api_.CreateInt32(env, static_cast<int32_t>(outStatus), &ret);
                            return ret;
                        }
                    }
                }
            }
        }
        // Only write targetVa into mem1.pc when NOT dispatched into another chunk!
        // When dispatchedCross==true and outStatus==kHybridStNativeCall, the inner chunk ALREADY wrote
        // the exact side-exit PC (e.g. external libc call) into mem1.pc; overwriting it with targetVa
        // would re-enter the inner function from the top with its half-mutated SP/registers!
        if (!dispatchedCross && self->mem1Ptr_ && outStatus == kHybridStNativeCall) {
            std::memcpy(static_cast<uint8_t*>(self->mem1Ptr_) + offsetof(HybridGuestRegs, pc),
                        &targetVa, sizeof(targetVa));
        }
        JSVM_Value ret = nullptr;
        self->api_.CreateInt32(env, static_cast<int32_t>(outStatus), &ret);
        return ret;
    }
    static JSVM_Value JSVM_CDECL slowLoadCallback(JSVM_Env env, JSVM_CallbackInfo info) {
        size_t argc = 3;
        JSVM_Value argv[3]{};
        void* data = nullptr;
        // Retrieve JsvmFortEngine* from callback data
        auto* self = reinterpret_cast<JsvmFortEngine*>(data);
        // Note: OH_JSVM_GetCbInfo fills `data`; use static dlsym-cached API? Better: use self after GetCbInfo!
        // We can call OH_JSVM_GetCbInfo via a static function pointer set once on api_.load().
        if (!sGetCbInfo || sGetCbInfo(env, info, &argc, argv, nullptr, &data) != JSVM_OK || !data || argc < 3) {
            return nullptr;
        }
        self = static_cast<JsvmFortEngine*>(data);
        uint64_t va = 0;
        bool lossless = false;
        int32_t sz = 0, isSigned = 0;
        self->api_.GetValueBigintUint64(env, argv[0], &va, &lossless);
        self->api_.GetValueInt32(env, argv[1], &sz);
        self->api_.GetValueInt32(env, argv[2], &isSigned);
        va &= 0x00FFFFFFFFFFFFFFULL;

        uint64_t raw = 0;
        bool ok = false;
        if (self->activePid_ > 0 && va >= 0x10000ULL && (sz == 1 || sz == 2 || sz == 4 || sz == 8)) {
            // Stage 3 Coherence: if va lies inside the active mem1 stack window, read directly from mem1!
            if (isSigned != 2 && self->activeAux_ && self->mem1Ptr_ &&
                self->activeAux_->sp_page_base >= 0x10000ULL &&
                self->activeAux_->sp_win_size >= 4096u && self->activeAux_->sp_win_size <= kHybridSpWinCap &&
                va >= self->activeAux_->sp_page_base &&
                va + static_cast<uint64_t>(sz) <= self->activeAux_->sp_page_base + self->activeAux_->sp_win_size) {
                uint32_t m1SpSz = 0u;
                std::memcpy(&m1SpSz, static_cast<const uint8_t*>(self->mem1Ptr_) + kMem1SpWinSizeOff, sizeof(m1SpSz));
                if (m1SpSz == self->activeAux_->sp_win_size) {
                    const uint64_t off = va - self->activeAux_->sp_page_base;
                    std::memcpy(&raw, static_cast<const uint8_t*>(self->mem1Ptr_) + kMem1SpWinDataOff + off,
                                static_cast<size_t>(sz));
                    ok = true;
                }
            }
            uint64_t pageBase = va & ~4095ULL;
            uint32_t pageOff = static_cast<uint32_t>(va & 4095ULL);
            if (ok) {
                // satisfied directly from coherent mem1 stack window
            } else if (isSigned == 2 && sz == 8) {
                // Volatile uncached ART x21 suspend-check read: always read live guest RAM,
                // bypass roPages_ cache and do NOT increment slowMemCount_ (prevents demotion!).
                if (self->activeAux_ && self->activeSlot_) {
                    int gres = self->requestGuestSlowRead(va, 8u, nullptr, raw);
                    if (gres == 2) ok = true;
                } else {
                    struct iovec loc = { &raw, 8u };
                    struct iovec rem = { reinterpret_cast<void*>(static_cast<uintptr_t>(va)), 8u };
                    if (syscall(__NR_process_vm_readv, self->activePid_, &loc, 1, &rem, 1, 0) == 8L) {
                        ok = true;
                    }
                }
            } else if (pageOff + static_cast<uint32_t>(sz) <= 4096u) {
                ++self->slowCbCount_;
                // Fast path: 64-slot x 4 KiB per-call RO page cache (~5ns hit, pre-seeded with SP & TLS!)
                uint32_t slot = roPageSlot(pageBase);
                RoPageEntry& pe = self->roPages_[slot];
                if (pe.gen == self->roCacheGen_ && pe.pageBase == pageBase) {
                    std::memcpy(&raw, pe.data + pageOff, static_cast<size_t>(sz));
                    ok = true;
                } else if (++self->slowMemCount_ <= 256u) {
                    if (self->activeAux_ && self->activeSlot_) {
                        int gres = self->requestGuestSlowRead(va, static_cast<uint32_t>(sz), pe.data, raw);
                        if (gres == 1) {
                            pe.pageBase = pageBase;
                            pe.gen = self->roCacheGen_;
                            self->overlayWritesIntoPage(pageBase, pe.data);
                            std::memcpy(&raw, pe.data + pageOff, static_cast<size_t>(sz));
                            ok = true;
                        } else if (gres == 2) {
                            self->overlayWritesIntoRange(va, reinterpret_cast<uint8_t*>(&raw), static_cast<uint32_t>(sz));
                            ok = true;
                        }
                    } else {
                        struct iovec loc = { pe.data, 4096u };
                        struct iovec rem = { reinterpret_cast<void*>(static_cast<uintptr_t>(pageBase)), 4096u };
                        long nr = syscall(__NR_process_vm_readv, self->activePid_, &loc, 1, &rem, 1, 0);
                        if (nr == 4096L) {
                            pe.pageBase = pageBase;
                            pe.gen = self->roCacheGen_;
                            self->overlayWritesIntoPage(pageBase, pe.data);
                            std::memcpy(&raw, pe.data + pageOff, static_cast<size_t>(sz));
                            ok = true;
                        } else {
                            struct iovec loc1 = { &raw, static_cast<size_t>(sz) };
                            struct iovec rem1 = { reinterpret_cast<void*>(static_cast<uintptr_t>(va)), static_cast<size_t>(sz) };
                            if (syscall(__NR_process_vm_readv, self->activePid_, &loc1, 1, &rem1, 1, 0) == sz) {
                                self->overlayWritesIntoRange(va, reinterpret_cast<uint8_t*>(&raw), static_cast<uint32_t>(sz));
                                ok = true;
                            }
                        }
                    }
                }
            } else if (++self->slowMemCount_ <= 256u) {
                if (self->activeAux_ && self->activeSlot_) {
                    uint8_t dummy[8];
                    (void)dummy;
                    int gres = self->requestGuestSlowRead(va, static_cast<uint32_t>(sz), nullptr, raw);
                    if (gres == 2) {
                        self->overlayWritesIntoRange(va, reinterpret_cast<uint8_t*>(&raw), static_cast<uint32_t>(sz));
                        ok = true;
                    }
                } else {
                    struct iovec loc = { &raw, static_cast<size_t>(sz) };
                    struct iovec rem = { reinterpret_cast<void*>(static_cast<uintptr_t>(va)), static_cast<size_t>(sz) };
                    if (syscall(__NR_process_vm_readv, self->activePid_, &loc, 1, &rem, 1, 0) == sz) {
                        self->overlayWritesIntoRange(va, reinterpret_cast<uint8_t*>(&raw), static_cast<uint32_t>(sz));
                        ok = true;
                    }
                }
            }
        }
        int64_t outVal = 0;
        if (ok) {
            if (isSigned) {
                if (sz == 1) outVal = static_cast<int8_t>(raw);
                else if (sz == 2) outVal = static_cast<int16_t>(raw);
                else if (sz == 4) outVal = static_cast<int32_t>(raw);
                else outVal = static_cast<int64_t>(raw);
            } else {
                outVal = static_cast<int64_t>(raw);
            }
        } else {
            self->slowFaulted_ = true;
            if (self->mem1Ptr_) {
                uint32_t one = 1u;
                std::memcpy(static_cast<uint8_t*>(self->mem1Ptr_) + offsetof(HybridGuestRegs, pause_flag),
                            &one, sizeof(one));
            }
        }
        JSVM_Value ret = nullptr;
        self->api_.CreateBigintInt64(env, outVal, &ret);
        return ret;
    }

    static JSVM_Value JSVM_CDECL slowStoreCallback(JSVM_Env env, JSVM_CallbackInfo info) {
        size_t argc = 3;
        JSVM_Value argv[3]{};
        void* data = nullptr;
        if (!sGetCbInfo || sGetCbInfo(env, info, &argc, argv, nullptr, &data) != JSVM_OK || !data || argc < 3) {
            return nullptr;
        }
        auto* self = static_cast<JsvmFortEngine*>(data);
        ++self->slowCbCount_;
        uint64_t va = 0, val = 0;
        bool lossless = false;
        int32_t sz = 0;
        self->api_.GetValueBigintUint64(env, argv[0], &va, &lossless);
        self->api_.GetValueBigintUint64(env, argv[1], &val, &lossless);
        self->api_.GetValueInt32(env, argv[2], &sz);
        va &= 0x00FFFFFFFFFFFFFFULL;

        // Buffer stores transactionally (100% atomic rollback on bailout, single batched
        // process_vm_writev on success, with instant store-to-load forwarding into roPages_!).
        if (self->activePid_ > 0 && va >= 0x10000ULL &&
            (sz == 1 || sz == 2 || sz == 4 || sz == 8)) {
            // Stage 3 Coherence: if va lies inside the active mem1 stack window, write directly into mem1!
            if (self->activeAux_ && self->mem1Ptr_ &&
                self->activeAux_->sp_page_base >= 0x10000ULL &&
                self->activeAux_->sp_win_size >= 4096u && self->activeAux_->sp_win_size <= kHybridSpWinCap &&
                va >= self->activeAux_->sp_page_base &&
                va + static_cast<uint64_t>(sz) <= self->activeAux_->sp_page_base + self->activeAux_->sp_win_size) {
                auto* m1 = static_cast<uint8_t*>(self->mem1Ptr_);
                uint32_t m1SpSz = 0u;
                std::memcpy(&m1SpSz, m1 + kMem1SpWinSizeOff, sizeof(m1SpSz));
                if (m1SpSz == self->activeAux_->sp_win_size) {
                    const uint64_t off = va - self->activeAux_->sp_page_base;
                    std::memcpy(m1 + kMem1SpWinDataOff + off, &val, static_cast<size_t>(sz));
                    uint32_t one = 1u;
                    std::memcpy(m1 + kMem1SpDirtyOff, &one, sizeof(one));
                    JSVM_Value ret = nullptr;
                    self->api_.CreateInt32(env, 0, &ret);
                    return ret;
                }
            }
            bool coalesced = false;
            const uint64_t newEnd = va + static_cast<uint64_t>(sz);
            for (uint32_t i = self->writeCount_; i > 0u; --i) {
                auto& prev = self->writeBuf_[i - 1u];
                const uint64_t prevEnd = prev.va + prev.sz;
                if (prev.va == va && prev.sz == static_cast<uint32_t>(sz)) {
                    prev.val = val;
                    coalesced = true;
                    break;
                }
                if (prev.va < newEnd && prevEnd > va) {
                    break;
                }
            }
            if (!coalesced) {
                if (self->writeCount_ >= kMaxPendingWrites) {
                    self->slowFaulted_ = true;
                    JSVM_Value ret = nullptr;
                    self->api_.CreateInt32(env, 1, &ret);
                    return ret;
                }
                auto& pw = self->writeBuf_[self->writeCount_++];
                pw.va = va;
                pw.val = val;
                pw.sz = static_cast<uint32_t>(sz);
            }
            // Keep cached RO pages coherent with buffered writes
            uint64_t p0 = va & ~4095ULL;
            uint64_t p1 = (va + static_cast<uint64_t>(sz) - 1ULL) & ~4095ULL;
            uint32_t slot0 = roPageSlot(p0);
            if (self->roPages_[slot0].gen == self->roCacheGen_ && self->roPages_[slot0].pageBase == p0) {
                self->overlayWritesIntoRange(p0, self->roPages_[slot0].data, 4096u);
            }
            if (p1 != p0) {
                uint32_t slot1 = roPageSlot(p1);
                if (self->roPages_[slot1].gen == self->roCacheGen_ && self->roPages_[slot1].pageBase == p1) {
                    self->overlayWritesIntoRange(p1, self->roPages_[slot1].data, 4096u);
                }
            }
            JSVM_Value ret = nullptr;
            self->api_.CreateInt32(env, 0, &ret);
            return ret;
        }
        self->slowFaulted_ = true;
        JSVM_Value ret = nullptr;
        self->api_.CreateInt32(env, 1, &ret);
        return ret;
    }

    void overlayWritesIntoRange(uint64_t dstVa, uint8_t* dstBuf, uint32_t dstLen) const {
        if (writeCount_ == 0u) return;
        const uint64_t dstEnd = dstVa + dstLen;
        for (uint32_t i = 0; i < writeCount_; ++i) {
            const auto& pw = writeBuf_[i];
            const uint64_t wEnd = pw.va + pw.sz;
            if (pw.va >= dstEnd || wEnd <= dstVa) continue;
            const uint64_t lo = (pw.va > dstVa) ? pw.va : dstVa;
            const uint64_t hi = (wEnd < dstEnd) ? wEnd : dstEnd;
            const auto* srcBytes = reinterpret_cast<const uint8_t*>(&pw.val);
            std::memcpy(dstBuf + (lo - dstVa), srcBytes + (lo - pw.va), static_cast<size_t>(hi - lo));
        }
    }

    void overlayWritesIntoPage(uint64_t pageBase, uint8_t* pageData) const {
        overlayWritesIntoRange(pageBase, pageData, 4096u);
    }

    static inline uint32_t roPageSlot(uint64_t pageBase) {
        return static_cast<uint32_t>((pageBase >> 12) ^ (pageBase >> 18)) & (kRoPageSlots - 1u);
    }

    void clearMem1Win() {
        if (!mem1Ptr_ || mem1Len_ < (kMem1TlsWinDataOff + 4096u)) return;
        auto* m1 = static_cast<uint8_t*>(mem1Ptr_);
        uint64_t zero64 = 0ULL;
        uint32_t zero32 = 0u;
        std::memcpy(m1 + kMem1SpWinBaseOff, &zero64, sizeof(zero64));
        std::memcpy(m1 + kMem1SpWinSizeOff, &zero32, sizeof(zero32));
        std::memcpy(m1 + kMem1SpDirtyOff, &zero32, sizeof(zero32));
        std::memcpy(m1 + kMem1TlsWinBaseOff, &zero64, sizeof(zero64));
    }

    void stageMem1WinFromAux() {
        if (!mem1Ptr_ || mem1Len_ < (kMem1TlsWinDataOff + 4096u)) return;
        auto* m1 = static_cast<uint8_t*>(mem1Ptr_);
        uint64_t spBase = 0ULL;
        uint32_t spSize = 0u;
        uint32_t zero = 0u;
        uint64_t tlsBase = 0ULL;
        if (activeAux_) {
            if (activeAux_->sp_page_base >= 0x10000ULL && (activeAux_->sp_page_base & 4095ULL) == 0ULL &&
                activeAux_->sp_win_size >= 4096u && activeAux_->sp_win_size <= kHybridSpWinCap) {
                spBase = activeAux_->sp_page_base;
                spSize = activeAux_->sp_win_size;
                std::memcpy(m1 + kMem1SpWinDataOff, activeAux_->sp_page, spSize);
            }
            // Keep TLS page on coherent roPages_+writeBuf_ (never stale read-only mem1[0x8000]!)
            tlsBase = 0ULL;
        }
        std::memcpy(m1 + kMem1SpWinBaseOff, &spBase, sizeof(spBase));
        std::memcpy(m1 + kMem1SpWinSizeOff, &spSize, sizeof(spSize));
        std::memcpy(m1 + kMem1SpDirtyOff, &zero, sizeof(zero));
        std::memcpy(m1 + kMem1TlsWinBaseOff, &tlsBase, sizeof(tlsBase));
    }

    void flushMem1WinBeforeCommit() {
        if (!activeAux_ || !mem1Ptr_ || mem1Len_ < (kMem1SpWinDataOff + kHybridSpWinCap)) return;
        const auto* m1 = static_cast<const uint8_t*>(mem1Ptr_);
        uint32_t dirty = 0u;
        std::memcpy(&dirty, m1 + kMem1SpDirtyOff, sizeof(dirty));
        activeAux_->sp_dirty = 0u;
        if (dirty == 0u || activeAux_->sp_page_base < 0x10000ULL ||
            activeAux_->sp_win_size < 4096u || activeAux_->sp_win_size > kHybridSpWinCap) {
            return;
        }
        // Diff mem1 stack window against the untouched pre-call snapshot in activeAux_->sp_page
        // at 8-byte granularity so untouched stack words (e.g. concurrent worker pthread args)
        // are NEVER clobbered by a coarse whole-page memcpy writeback!
        const uint32_t winSz = activeAux_->sp_win_size;
        const uint64_t baseVa = activeAux_->sp_page_base;
        const uint8_t* newBuf = m1 + kMem1SpWinDataOff;
        const uint8_t* origBuf = activeAux_->sp_page;
        uint32_t diffQwords = 0u;
        for (uint32_t off = 0u; off + 8u <= winSz; off += 8u) {
            uint64_t nv = 0ULL, ov = 0ULL;
            std::memcpy(&nv, newBuf + off, 8u);
            std::memcpy(&ov, origBuf + off, 8u);
            if (nv != ov) ++diffQwords;
        }
        if (diffQwords == 0u) return;
        if (writeCount_ + diffQwords <= kMaxPendingWrites) {
            for (uint32_t off = 0u; off + 8u <= winSz; off += 8u) {
                uint64_t nv = 0ULL, ov = 0ULL;
                std::memcpy(&nv, newBuf + off, 8u);
                std::memcpy(&ov, origBuf + off, 8u);
                if (nv != ov) {
                    auto& pw = writeBuf_[writeCount_++];
                    pw.va = baseVa + off;
                    pw.val = nv;
                    pw.sz = 8u;
                }
            }
        } else {
            // Fallback only if >kMaxPendingWrites qwords changed in one call
            std::memcpy(activeAux_->sp_page, newBuf, winSz);
            activeAux_->sp_dirty = 1u;
        }
    }

    void seedPrestagedAuxPages() {
        if (!activeAux_) return;
        auto seedOne = [&](uint64_t pageBase, const uint8_t* data) {
            if (pageBase < 0x10000ULL || (pageBase & 4095ULL) != 0ULL) return;
            uint32_t slot = roPageSlot(pageBase);
            RoPageEntry& pe = roPages_[slot];
            pe.pageBase = pageBase;
            pe.gen = roCacheGen_;
            std::memcpy(pe.data, data, 4096u);
        };
        if (activeAux_->sp_page_base >= 0x10000ULL && activeAux_->sp_win_size >= 4096u &&
            activeAux_->sp_win_size <= kHybridSpWinCap) {
            for (uint32_t off = 0u; off < activeAux_->sp_win_size; off += 4096u) {
                seedOne(activeAux_->sp_page_base + off, activeAux_->sp_page + off);
            }
        }
        seedOne(activeAux_->tls_page_base, activeAux_->tls_page);
    }

    // EPERM-free guest-assisted SPSC page read: wakes waiting guest thread to self-copy
    // the requested 4 KiB page (or sz bytes) via process_vm_readv(self_pid) into aux->read_page.
    // Returns 1 = full 4 KiB page filled into dstPage, 2 = exact sz bytes into outRaw, 0 = fault/timeout.
    int requestGuestSlowRead(uint64_t va, uint32_t sz, uint8_t* dstPage, uint64_t& outRaw) {
        if (!activeAux_ || !activeSlot_) return 0;
        if (activeSession_ && activeSession_->closed.load(std::memory_order_acquire)) return 0;
        const uint64_t srT0 = nowNs();

        activeAux_->read_va = va;
        activeAux_->read_len = sz;
        uint32_t nextR = __atomic_load_n(&activeAux_->read_req_seq, __ATOMIC_RELAXED) + 1u;
        __atomic_store_n(&activeAux_->read_req_seq, nextR, __ATOMIC_RELEASE);
        __atomic_fetch_add(&activeSlot_->wake_seq, 1u, __ATOMIC_ACQ_REL);
        if (__atomic_load_n(&activeSlot_->guest_sleeping, __ATOMIC_ACQUIRE) != 0u) {
            futexWakeOne(&activeSlot_->wake_seq);
        }

        // Fast user-space spin (~1-3 us typical round-trip while guest is spinning)
        bool got = false;
        for (int sp = 0; sp < 4096; ++sp) {
            if (__atomic_load_n(&activeAux_->read_resp_seq, __ATOMIC_ACQUIRE) == nextR) {
                got = true;
                break;
            }
            cpuYield();
        }
        if (!got) {
            __atomic_store_n(&activeAux_->host_wait_read, 1u, __ATOMIC_RELEASE);
            for (int tries = 0; tries < 5; ++tries) {
                if (__atomic_load_n(&activeAux_->read_resp_seq, __ATOMIC_ACQUIRE) == nextR) {
                    got = true;
                    break;
                }
                if (activeSession_ && activeSession_->closed.load(std::memory_order_acquire)) break;
                int wr = futexWaitTimeout(&activeAux_->read_resp_seq, nextR - 1u, 20);
                if (__atomic_load_n(&activeAux_->read_resp_seq, __ATOMIC_ACQUIRE) == nextR) {
                    got = true;
                    break;
                }
                if (wr < 0 && errno != EAGAIN && errno != EINTR && errno != ETIMEDOUT) break;
            }
            __atomic_store_n(&activeAux_->host_wait_read, 0u, __ATOMIC_RELEASE);
        }
        slowMemNs_ += (nowNs() - srT0);
        if (!got) return 0;

        uint32_t ok = __atomic_load_n(&activeAux_->read_ok, __ATOMIC_ACQUIRE);
        if (ok == 1u) {
            if (dstPage) {
                std::memcpy(dstPage, activeAux_->read_page, 4096u);
                return 1;
            }
            uint32_t pOff = static_cast<uint32_t>(va & 4095ULL);
            if (pOff + sz <= 4096u) {
                outRaw = 0;
                std::memcpy(&outRaw, activeAux_->read_page + pOff, sz);
                return 2;
            }
        }
        if (ok == 2u) {
            outRaw = 0;
            std::memcpy(&outRaw, activeAux_->read_page, sz);
            return 2;
        }
        return 0;
    }

    bool commitPendingWrites() {
        if (writeCount_ == 0u) return true;
        // SPSC guest-assisted writeback path: ZERO cross-process process_vm_writev (0 EPERM!)
        if (activeAux_) {
            if (writeCount_ > kHybridMaxPendingWrites) return false;
            for (uint32_t i = 0; i < writeCount_; ++i) {
                activeAux_->writes[i].va = writeBuf_[i].va;
                activeAux_->writes[i].val = writeBuf_[i].val;
                activeAux_->writes[i].sz = writeBuf_[i].sz;
                activeAux_->writes[i]._pad = 0u;
            }
            __atomic_store_n(&activeAux_->write_count, writeCount_, __ATOMIC_RELEASE);
            return true;
        }
        if (activePid_ <= 0) return false;
        struct iovec loc[kMaxPendingWrites];
        struct iovec rem[kMaxPendingWrites];
        ssize_t total = 0;
        for (uint32_t i = 0; i < writeCount_; ++i) {
            loc[i].iov_base = &writeBuf_[i].val;
            loc[i].iov_len = writeBuf_[i].sz;
            rem[i].iov_base = reinterpret_cast<void*>(static_cast<uintptr_t>(writeBuf_[i].va));
            rem[i].iov_len = writeBuf_[i].sz;
            total += static_cast<ssize_t>(writeBuf_[i].sz);
        }
        long nw = syscall(__NR_process_vm_writev, activePid_, loc, writeCount_, rem, writeCount_, 0);
        if (nw != total) {
            static std::atomic<uint32_t> sCommitErrLogs{0};
            if (sCommitErrLogs.fetch_add(1u, std::memory_order_relaxed) < 3u) {
                HJ_LOGW("L3 commitPendingWrites failed pid=%{public}d n=%{public}u nw=%{public}ld total=%{public}zd errno=%{public}d",
                        activePid_, writeCount_, nw, total, errno);
            }
            return false;
        }
        return true;
    }

    static inline decltype(&OH_JSVM_GetCbInfo) sGetCbInfo = nullptr;
    bool loadL2bModule(const std::string& path) {
        std::vector<uint8_t> wasm;
        if (!readFileBytes(path, wasm)) {
            HJ_LOGW("L2-B wasm not found at %{public}s", path.c_str());
            return false;
        }
        uint64_t wHash = arm64_jit::WasmDiskCache::hashBytes(wasm.data(), wasm.size(), kL2bSchemaSeed);
        std::vector<uint8_t> cached;
        bool hit = diskCache_.isEnabled() &&
                   diskCache_.load(wHash, static_cast<uint32_t>(wasm.size()), cached);

        JSVM_Value mod = nullptr;
        bool cacheRejected = false;
        JSVM_Status st = api_.CompileWasmModule(
            env_, wasm.data(), wasm.size(),
            hit ? cached.data() : nullptr,
            hit ? cached.size() : 0,
            &cacheRejected, &mod);
        if (st != JSVM_OK || !mod) {
            HJ_LOGW("L2-B CompileWasmModule failed: %{public}s", drainException().c_str());
            return false;
        }
        if (!hit || cacheRejected) {
            // Tier-up all 7 exported codec functions to TurboFan HIGH and persist .wcache
            for (uint32_t idx = 0; idx < 7; ++idx) {
                api_.CompileWasmFunction(env_, mod, idx, JSVM_WASM_OPT_HIGH);
            }
            if (diskCache_.isEnabled()) {
                const uint8_t* cData = nullptr;
                size_t cLen = 0;
                if (api_.CreateWasmCache(env_, mod, &cData, &cLen) == JSVM_OK && cData && cLen > 0) {
                    diskCache_.store(wHash, static_cast<uint32_t>(wasm.size()), cData, cLen);
                    api_.ReleaseCache(env_, cData, JSVM_CACHE_TYPE_WASM);
                }
            }
        }

        JSVM_Value glob = nullptr, makeL2b = nullptr, exportsObj = nullptr;
        api_.GetReferenceValue(env_, globalRef_, &glob);
        api_.GetReferenceValue(env_, makeL2bRef_, &makeL2b);
        if (api_.CallFunction(env_, glob, makeL2b, 1, &mod, &exportsObj) != JSVM_OK || !exportsObj) {
            HJ_LOGW("L2-B instantiate failed: %{public}s", drainException().c_str());
            return false;
        }

        static const char* kExportNames[8] = {
            nullptr,
            "crc32",
            "adler32",
            "lz4_decompress_safe",
            "xxh64",
            "xxh32",
            "fnv1a64",
            "svbox_wasm_bench_mix",
        };
        int bound = 0;
        for (int i = 1; i <= 7; ++i) {
            JSVM_Value fn = nullptr;
            if (api_.GetNamedProperty(env_, exportsObj, kExportNames[i], &fn) == JSVM_OK && fn) {
                api_.CreateReference(env_, fn, 1, &l2bFnRefs_[i]);
                bound++;
            }
        }
        HJ_LOGW("L2-B module ready (%{public}d/7 exports, wcache=%{public}s, size=%{public}zuB)",
                bound, (hit && !cacheRejected) ? "HIT" : "MISS->STORED", wasm.size());
        return bound > 0;
    }

    bool evalJs(const char* src, JSVM_Value* out) {
        JSVM_Value s = nullptr;
        JSVM_Script script = nullptr;
        if (api_.CreateStringUtf8(env_, src, std::strlen(src), &s) != JSVM_OK) return false;
        if (api_.CompileScript(env_, s, nullptr, 0, false, nullptr, &script) != JSVM_OK) return false;
        return api_.RunScript(env_, script, out) == JSVM_OK;
    }

    std::string drainException() {
        JSVM_Value exc = nullptr;
        if (api_.GetAndClearLastException(env_, &exc) != JSVM_OK || !exc) return "";
        JSVM_Value strVal = nullptr;
        if (api_.CoerceToString(env_, exc, &strVal) != JSVM_OK || !strVal) return "js_exception";
        char buf[256]{};
        size_t len = 0;
        api_.GetValueStringUtf8(env_, strVal, buf, sizeof(buf) - 1, &len);
        return std::string(buf, len);
    }

    HybridJsvmApi api_;
    arm64_jit::WasmDiskCache diskCache_;
    JSVM_VM vm_ = nullptr;
    JSVM_VMScope vmScope_ = nullptr;
    JSVM_Env env_ = nullptr;
    JSVM_EnvScope envScope_ = nullptr;
    JSVM_Ref globalRef_ = nullptr;
    JSVM_Ref makeL2bRef_ = nullptr;
    JSVM_Ref makeL3Ref_ = nullptr;
    JSVM_Ref makeAotRef_ = nullptr;
    JSVM_Ref l2bFnRefs_[8]{};
    struct LoadedAotChunk {
        JSVM_Ref ref = nullptr;
        uint64_t lastTick = 0;
        uint32_t approxCodeBytes = 0;
        bool pinned = false;
    };
    uint32_t maxLoadedChunksPerWorker_ = 48u;
    uint64_t maxWorkerWasmCodeBytes_ = 96ULL * 1024ULL * 1024ULL;
    static constexpr uint32_t kChunkHeatThreshold = 4u;
    static constexpr uint32_t kChunkHeatThresholdFull = 48u;
    static constexpr uint64_t kEvictCooldownNs = 30ULL * 1000000000ULL;
    static constexpr uint64_t kEvictRateLimitNs = 3ULL * 1000000000ULL;
    static constexpr size_t   kMaxPendingChunkLoads = 24u;
    struct L3InstRef {
        JSVM_Ref fnRef = nullptr;
        uint64_t soBase = 0;
        uint32_t tableIdx = 0;
    };
    struct L3RuntimePerf {
        uint32_t calls = 0;
        uint32_t shortStreak = 0;
        uint64_t totalNetNs = 0;
    };
    std::unordered_map<uint64_t, L3InstRef> l3Refs_;
    std::unordered_map<uint64_t, L3InstRef> l3ByPc_;
    std::unordered_map<uint64_t, L3RuntimePerf> l3Perf_;
    std::unordered_map<uint64_t, LoadedAotChunk> aotChunkRefs_;
    std::unordered_map<uint64_t, uint32_t> aotChunkHits_;
    std::unordered_map<uint64_t, uint64_t> aotEvictedCooldown_;
    uint64_t aotChunkLruTick_ = 0u;
    uint64_t aotLoadedCodeBytes_ = 0u;
    uint64_t lastEvictReloadNs_ = 0ULL;
    uint32_t aotEvictCount_ = 0u;
    uint32_t slowLoadLogs_ = 0u;
    uint32_t workerId_ = 0u;
    uint32_t workerCount_ = 1u;
    uint32_t precompileCompiledCount_ = 0u;
    std::deque<std::pair<std::shared_ptr<MountedAotLib>, uint32_t>> pendingChunkLoads_;
    std::unordered_set<uint64_t> pendingChunkSet_;
    void* mem0Ptr_ = nullptr;
    size_t mem0Len_ = 0;
    bool mem0Shared_ = false;
    void* memL2bPtr_ = nullptr;
    size_t memL2bLen_ = 0;
    void* mem1Ptr_ = nullptr;
    size_t mem1Len_ = 0;
    JSVM_CallbackStruct slowLoadCb_{};
    JSVM_CallbackStruct slowStoreCb_{};
    JSVM_CallbackStruct dispatchCrossCb_{};
    std::shared_ptr<MountedAotLib> activeAotLib_;
    uint64_t activeSoBase_ = 0;
    uint32_t activeArenaHi32_ = 1u;
    uint32_t crossDepth_ = 0u;
    uint64_t crossCallCounter_ = 0u;
    std::shared_ptr<GuestSession> activeSession_;
    int activeMemfd_ = -1;
    uint64_t activeArenaBytes_ = 0;
    int32_t activePid_ = 0;
    HybridSpscSlot* activeSlot_ = nullptr;
    HybridSpscAux* activeAux_ = nullptr;
    static constexpr uint32_t kRoPageSlots = 64u;
    struct RoPageEntry {
        uint64_t pageBase = 0;
        uint32_t gen = 0;
        uint8_t  data[4096];
    };
    RoPageEntry roPages_[kRoPageSlots]{};
    uint32_t roCacheGen_ = 1u;
    static constexpr uint32_t kMaxPendingWrites = kHybridMaxPendingWrites;
    struct PendingWrite {
        uint64_t va = 0;
        uint64_t val = 0;
        uint32_t sz = 0;
    };
    PendingWrite writeBuf_[kMaxPendingWrites]{};
    uint32_t writeCount_ = 0u;
    bool slowFaulted_ = false;
    uint32_t slowMemCount_ = 0u;
    uint32_t slowCbCount_ = 0u;
    uint64_t slowMemNs_ = 0ULL;
    bool fortReady_ = false;
    bool l2bReady_ = false;
};
#endif

} // namespace

HybridJitServer::~HybridJitServer() {
    Stop();
}

bool HybridJitServer::Start(const HybridJitConfig& cfg) {
    std::lock_guard<std::mutex> lk(mu_);
    if (running_) return true;
    cfg_ = cfg;

    // Ensure parent directory exists
    auto slash = cfg.sockPath.find_last_of('/');
    if (slash != std::string::npos) {
        std::string dir = cfg.sockPath.substr(0, slash);
        (void)mkdir(dir.c_str(), 0775);
    }
    (void)unlink(cfg.sockPath.c_str());

    int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sfd < 0) {
        HJ_LOGW("socket(AF_UNIX) failed errno=%{public}d", errno);
        return false;
    }
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (cfg.sockPath.size() >= sizeof(addr.sun_path)) {
        close(sfd);
        return false;
    }
    std::memcpy(addr.sun_path, cfg.sockPath.c_str(), cfg.sockPath.size() + 1);
    if (bind(sfd, reinterpret_cast<struct sockaddr*>(&addr),
             static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + cfg.sockPath.size() + 1)) != 0 ||
        listen(sfd, 32) != 0) {
        HJ_LOGW("bind/listen(%{public}s) failed errno=%{public}d", cfg.sockPath.c_str(), errno);
        close(sfd);
        return false;
    }
    (void)chmod(cfg.sockPath.c_str(), 0666);

    void* sh = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (sh == MAP_FAILED) {
        close(sfd);
        return false;
    }
    sharedStats_ = new (sh) HybridJitSharedStats();
    listenFd_ = sfd;

    if (cfg.inProcess) {
        running_ = true;
        inProcThread_ = std::thread([this, sfd, cfg]() {
            RunServerLoop(sfd, cfg, sharedStats_);
        });
    } else {
        pid_t pid = fork();
        if (pid < 0) {
            munmap(sharedStats_, 4096);
            sharedStats_ = nullptr;
            close(sfd);
            listenFd_ = -1;
            return false;
        }
        if (pid == 0) {
            signal(SIGPIPE, SIG_IGN);
            signal(SIGTERM, [](int) { _exit(0); });
            RunServerLoop(sfd, cfg, sharedStats_);
            _exit(0);
        }
        serverPid_ = pid;
        close(sfd); // child owns listening fd
        listenFd_ = -1;
        running_ = true;
    }

    // Wait briefly (up to 1500ms) for JSVM FORT probe + L2-B warmup so status is immediately accurate
    for (int i = 0; i < 150; ++i) {
        if (sharedStats_->ready.load(std::memory_order_acquire)) break;
        usleep(10000);
    }
    HJ_LOGW("Started (inProc=%{public}d pid=%{public}d fort=%{public}u l2b=%{public}u detail=%{public}s)",
            cfg.inProcess ? 1 : 0, static_cast<int>(serverPid_),
            sharedStats_->fortAvailable.load(), sharedStats_->l2bReady.load(),
            sharedStats_->detail);
    return true;
}

void HybridJitServer::Stop() {
    std::lock_guard<std::mutex> lk(mu_);
    if (!running_) return;
    running_ = false;
    if (sharedStats_) {
        sharedStats_->stopFlag.store(1, std::memory_order_release);
    }
    // Wake accept() via a quick dummy connect
    if (!cfg_.sockPath.empty()) {
        int cfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (cfd >= 0) {
            struct sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            if (cfg_.sockPath.size() < sizeof(addr.sun_path)) {
                std::memcpy(addr.sun_path, cfg_.sockPath.c_str(), cfg_.sockPath.size() + 1);
                (void)connect(cfd, reinterpret_cast<struct sockaddr*>(&addr),
                              static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + cfg_.sockPath.size() + 1));
            }
            close(cfd);
        }
        (void)unlink(cfg_.sockPath.c_str());
    }
    if (listenFd_ >= 0) {
        close(listenFd_);
        listenFd_ = -1;
    }
    if (inProcThread_.joinable()) {
        inProcThread_.join();
    }
    if (serverPid_ > 0) {
        int st = 0;
        bool exited = false;
        for (int i = 0; i < 30; ++i) {
            if (waitpid(serverPid_, &st, WNOHANG) == serverPid_) {
                exited = true;
                break;
            }
            usleep(10000);
        }
        if (!exited) {
            kill(serverPid_, SIGTERM);
            usleep(50000);
            if (waitpid(serverPid_, &st, WNOHANG) != serverPid_) {
                kill(serverPid_, SIGKILL);
                (void)waitpid(serverPid_, &st, 0);
            }
        }
        serverPid_ = -1;
    }
    if (sharedStats_) {
        munmap(sharedStats_, 4096);
        sharedStats_ = nullptr;
    }
}

bool HybridJitServer::IsRunning() const {
    std::lock_guard<std::mutex> lk(mu_);
    return running_;
}

void HybridJitServer::ParseDenyLog(const std::string& denyLogPath,
                                   uint64_t& outCount,
                                   std::string& outLastLib,
                                   std::vector<std::string>& outLibs) {
    outCount = 0;
    outLastLib.clear();
    outLibs.clear();
    if (denyLogPath.empty()) return;
    std::ifstream in(denyLogPath);
    if (!in.is_open()) return;
    std::set<std::string> seen;
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("DENY\t", 0) != 0) continue;
        // Format from svbox hybrid_exec.c: DENY\t<pid>\t<comm>\t<path>\t<off>\t<len>\n
        size_t t1 = line.find('\t', 5);
        size_t t2 = (t1 == std::string::npos) ? std::string::npos : line.find('\t', t1 + 1);
        size_t t3 = (t2 == std::string::npos) ? std::string::npos : line.find('\t', t2 + 1);
        std::string path;
        if (t2 != std::string::npos) {
            path = (t3 == std::string::npos) ? line.substr(t2 + 1) : line.substr(t2 + 1, t3 - (t2 + 1));
        } else {
            path = line.substr(5);
        }
        if (path.empty()) continue;
        outCount++;
        outLastLib = path;
        if (seen.insert(path).second && outLibs.size() < 64) {
            outLibs.push_back(path);
        }
    }
}

HybridJitStats HybridJitServer::GetStats() const {
    std::lock_guard<std::mutex> lk(mu_);
    HybridJitStats s;
    s.running = running_;
    if (sharedStats_) {
        s.fortAvailable = sharedStats_->fortAvailable.load(std::memory_order_acquire) != 0;
        s.l2bReady = sharedStats_->l2bReady.load(std::memory_order_acquire) != 0;
        s.mem0Shared = sharedStats_->mem0Shared.load(std::memory_order_acquire) != 0;
        s.workerCount = sharedStats_->workerCount.load(std::memory_order_relaxed);
        s.sessionsConnected = sharedStats_->sessionsConnected.load(std::memory_order_relaxed);
        s.l2bCalls = sharedStats_->l2bCalls.load(std::memory_order_relaxed);
        s.l2bExecNs = sharedStats_->l2bExecNs.load(std::memory_order_relaxed);
        s.l3CompiledFuncs = sharedStats_->l3CompiledFuncs.load(std::memory_order_relaxed);
        s.l3AsyncSubmits = sharedStats_->l3AsyncSubmits.load(std::memory_order_relaxed);
        s.l3DbtCalls = sharedStats_->l3DbtCalls.load(std::memory_order_relaxed);
        s.l3CacheHits = sharedStats_->l3CacheHits.load(std::memory_order_relaxed);
        s.l3ExecNs = sharedStats_->l3ExecNs.load(std::memory_order_relaxed);
        s.l3InterpCalls = sharedStats_->l3InterpCalls.load(std::memory_order_relaxed);
        s.spscCalls = sharedStats_->spscCalls.load(std::memory_order_relaxed);
        s.spscSpinHits = sharedStats_->spscSpinHits.load(std::memory_order_relaxed);
        s.aotMountedLibs = sharedStats_->aotMountedLibs.load(std::memory_order_relaxed);
        s.aotCompiledLibs = sharedStats_->aotCompiledLibs.load(std::memory_order_relaxed);
        s.aotCompiledChunks = sharedStats_->aotCompiledChunks.load(std::memory_order_relaxed);
        s.aotCompiledFuncs = sharedStats_->aotCompiledFuncs.load(std::memory_order_relaxed);
        s.aotCalls = sharedStats_->aotCalls.load(std::memory_order_relaxed);
        s.aotCacheHits = sharedStats_->aotCacheHits.load(std::memory_order_relaxed);
        s.aotCrossChunkCalls = sharedStats_->aotCrossChunkCalls.load(std::memory_order_relaxed);
        s.aotExecNs = sharedStats_->aotExecNs.load(std::memory_order_relaxed);
        s.aotLoadNs = sharedStats_->aotLoadNs.load(std::memory_order_relaxed);
        s.aotSnapshotsSaved = sharedStats_->aotSnapshotsSaved.load(std::memory_order_relaxed);
        s.aotPrecompileActive = sharedStats_->aotPrecompileActive.load(std::memory_order_acquire) != 0;
        s.aotProgressPct = sharedStats_->aotProgressPct.load(std::memory_order_relaxed);
        s.aotOverallPct = sharedStats_->aotOverallPct.load(std::memory_order_relaxed);
        s.aotQueuePending = sharedStats_->aotQueuePending.load(std::memory_order_relaxed);
        s.aotBatchTotal = sharedStats_->aotBatchTotal.load(std::memory_order_relaxed);
        s.aotBatchDone = sharedStats_->aotBatchDone.load(std::memory_order_relaxed);
        s.aotCurrentChunkDone = sharedStats_->aotCurrentChunkDone.load(std::memory_order_relaxed);
        s.aotCurrentChunkTotal = sharedStats_->aotCurrentChunkTotal.load(std::memory_order_relaxed);
        s.aotCurrentTask = sharedStats_->aotCurrentTask;
        s.detail = sharedStats_->detail;
    }
    ParseDenyLog(cfg_.execDenyLogPath, s.deniedCount, s.lastDeniedLib, s.deniedLibs);
    return s;
}

std::string HybridJitServer::GetStatsJson() const {
    auto s = GetStats();
    std::ostringstream os;
    os << "{"
       << "\"running\":" << (s.running ? "true" : "false") << ","
       << "\"fortAvailable\":" << (s.fortAvailable ? "true" : "false") << ","
       << "\"l2bReady\":" << (s.l2bReady ? "true" : "false") << ","
       << "\"mem0Shared\":" << (s.mem0Shared ? "true" : "false") << ","
       << "\"workerCount\":" << s.workerCount << ","
       << "\"sessionsConnected\":" << s.sessionsConnected << ","
       << "\"l2bCalls\":" << s.l2bCalls << ","
       << "\"l2bExecNs\":" << s.l2bExecNs << ","
       << "\"l3CompiledFuncs\":" << s.l3CompiledFuncs << ","
       << "\"l3AsyncSubmits\":" << s.l3AsyncSubmits << ","
       << "\"l3DbtCalls\":" << s.l3DbtCalls << ","
       << "\"l3CacheHits\":" << s.l3CacheHits << ","
       << "\"l3ExecNs\":" << s.l3ExecNs << ","
       << "\"l3InterpCalls\":" << s.l3InterpCalls << ","
       << "\"spscCalls\":" << s.spscCalls << ","
       << "\"spscSpinHits\":" << s.spscSpinHits << ","
       << "\"aotMountedLibs\":" << s.aotMountedLibs << ","
       << "\"aotCompiledLibs\":" << s.aotCompiledLibs << ","
       << "\"aotCompiledChunks\":" << s.aotCompiledChunks << ","
       << "\"aotCompiledFuncs\":" << s.aotCompiledFuncs << ","
       << "\"aotCalls\":" << s.aotCalls << ","
       << "\"aotCacheHits\":" << s.aotCacheHits << ","
       << "\"aotCrossChunkCalls\":" << s.aotCrossChunkCalls << ","
       << "\"aotExecNs\":" << s.aotExecNs << ","
       << "\"aotLoadNs\":" << s.aotLoadNs << ","
       << "\"aotSnapshotsSaved\":" << s.aotSnapshotsSaved << ","
       << "\"aotPrecompileActive\":" << (s.aotPrecompileActive ? "true" : "false") << ","
       << "\"aotProgressPct\":" << s.aotProgressPct << ","
       << "\"aotOverallPct\":" << s.aotOverallPct << ","
       << "\"aotQueuePending\":" << s.aotQueuePending << ","
       << "\"aotBatchTotal\":" << s.aotBatchTotal << ","
       << "\"aotBatchDone\":" << s.aotBatchDone << ","
       << "\"aotCurrentChunkDone\":" << s.aotCurrentChunkDone << ","
       << "\"aotCurrentChunkTotal\":" << s.aotCurrentChunkTotal << ","
       << "\"aotCurrentTask\":\"" << jsonEscape(s.aotCurrentTask) << "\","
       << "\"deniedCount\":" << s.deniedCount << ","
       << "\"lastDeniedLib\":\"" << jsonEscape(s.lastDeniedLib) << "\","
       << "\"detail\":\"" << jsonEscape(s.detail) << "\","
       << "\"deniedLibs\":[";
    for (size_t i = 0; i < s.deniedLibs.size(); ++i) {
        if (i) os << ",";
        os << "\"" << jsonEscape(s.deniedLibs[i]) << "\"";
    }
    os << "]}";
    return os.str();
}

std::string HybridJitServer::SendAotControlCommand(const std::string& cmd) const {
    std::string sockPath;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!running_) return "{\"ok\":false,\"error\":\"HybridJitServer not running\"}";
        sockPath = cfg_.aotCtlSockPath;
    }
    if (sockPath.empty()) return "{\"ok\":false,\"error\":\"aotCtlSockPath not configured\"}";
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return "{\"ok\":false,\"error\":\"socket failed\"}";
    struct timeval tv{};
    tv.tv_sec = 5;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (sockPath.size() >= sizeof(addr.sun_path)) { close(fd); return "{\"ok\":false,\"error\":\"path too long\"}"; }
    std::memcpy(addr.sun_path, sockPath.c_str(), sockPath.size() + 1);
    if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr),
                static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + sockPath.size() + 1)) != 0) {
        close(fd);
        return "{\"ok\":false,\"error\":\"connect aot_ctl.sock failed\"}";
    }
    std::string msg = cmd + "\n";
    (void)send(fd, msg.data(), msg.size(), MSG_NOSIGNAL);
    std::string resp;
    char buf[4096];
    ssize_t n = 0;
    while ((n = recv(fd, buf, sizeof(buf), 0)) > 0) {
        resp.append(buf, static_cast<size_t>(n));
        if (resp.size() >= 65536) break;
    }
    close(fd);
    return resp.empty() ? "{\"ok\":false,\"error\":\"empty response\"}" : resp;
}

void HybridJitServer::RunServerLoop(int listenFd, HybridJitConfig cfg, HybridJitSharedStats* stats) {
#if SVBOX_HYBRID_HAS_JSVM
    JsvmFortEngine primaryEngine;
    std::string detail;
    bool fortOk = primaryEngine.init(cfg, detail, false);
    bool mem0SharedOk = primaryEngine.mem0Shared();
    stats->fortAvailable.store(fortOk ? 1u : 0u, std::memory_order_release);
    stats->l2bReady.store(primaryEngine.l2bReady() ? 1u : 0u, std::memory_order_release);
    stats->mem0Shared.store(mem0SharedOk ? 1u : 0u, std::memory_order_release);
    stats->workerCount.store(fortOk ? kExecWorkerCount : 1u, std::memory_order_release);
    std::snprintf(stats->detail, sizeof(stats->detail), "%s", detail.c_str());
    stats->ready.store(1u, std::memory_order_release);
#else
    bool fortOk = false;
    bool mem0SharedOk = false;
    stats->fortAvailable.store(0u, std::memory_order_release);
    stats->l2bReady.store(0u, std::memory_order_release);
    stats->mem0Shared.store(0u, std::memory_order_release);
    stats->workerCount.store(1u, std::memory_order_release);
    std::snprintf(stats->detail, sizeof(stats->detail), "Built without HarmonyOS JSVM headers");
    stats->ready.store(1u, std::memory_order_release);
#endif

    enum class WorkKind : uint8_t {
        kRpc = 0,
        kPrebindAndPreload = 1,
    };
    struct WorkItem {
        WorkKind kind = WorkKind::kRpc;
        std::shared_ptr<GuestSession> session;
        uint32_t reqSeq = 0;
        int32_t spscSlot = -1; // >=0: per-thread lock-free SPSC slot; -1: legacy HybridRpcHeader
        std::shared_ptr<MountedAotLib> preloadLib;
        uint32_t preloadChunkId = 0;
    };
    struct WorkerQueue {
        std::mutex mu;
        std::condition_variable cv;
        std::deque<WorkItem> q;
        std::atomic<uint32_t> pending{0};
        std::atomic<uint32_t> active{0};      // 1 while executing processWorkItem so 4T never stacks onto a busy worker!
        std::atomic<uint32_t> busyPreload{0}; // 1 while deserializing .wcache (~100-200ms) so live SPSC skips this worker
    };
    const uint32_t activeWorkerCount = fortOk ? kExecWorkerCount : 1u;
#if SVBOX_HYBRID_HAS_JSVM
    primaryEngine.setWorkerShard(0u, activeWorkerCount);
#endif
    std::atomic<uint32_t> activePreloadWorkers{0}; // At most 1 worker preloading at any instant (3 workers always instant!)
    std::atomic<uint32_t> aotPaused{0};            // Live diagnostic toggle via aot_ctl.sock (aot-pause / aot-resume)
    struct AotLiveStat {
        uint64_t calls = 0;
        uint64_t ok = 0;
        uint64_t sideExit = 0;
        uint64_t totalNs = 0;
        uint64_t crossCalls = 0;
        uint32_t chunkId = 0;
    };
    std::mutex aotLiveMu;
    std::unordered_map<uint64_t, AotLiveStat> aotLiveStats; // key = (libId << 32) | relOff
    WorkerQueue workerQueues[kExecWorkerCount];
    auto workerLoad = [&](uint32_t w) -> uint32_t {
        return workerQueues[w].pending.load(std::memory_order_acquire) +
               workerQueues[w].active.load(std::memory_order_acquire) +
               (workerQueues[w].busyPreload.load(std::memory_order_acquire) ? 64u : 0u);
    };
    auto pickBestWorker = [&](uint32_t preferredWid) -> uint32_t {
        uint32_t home = preferredWid % activeWorkerCount;
        uint32_t best = home;
        uint32_t bestLoad = workerLoad(home);
        if (bestLoad == 0u) return home;
        for (uint32_t w = 0; w < activeWorkerCount; ++w) {
            uint32_t load = workerLoad(w);
            if (load < bestLoad) {
                bestLoad = load;
                best = w;
                if (load == 0u) break;
            }
        }
        return best;
    };
    auto enqueueWorkDirect = [&](uint32_t wid, WorkItem item) {
        uint32_t idx = wid % activeWorkerCount;
        auto& wq = workerQueues[idx];
        {
            std::lock_guard<std::mutex> qlk(wq.mu);
            wq.q.push_back(std::move(item));
            wq.pending.fetch_add(1u, std::memory_order_release);
        }
        wq.cv.notify_one();
    };
    auto enqueueWork = [&](uint32_t preferredWid, WorkItem item) {
        uint32_t idx = pickBestWorker(preferredWid);
        enqueueWorkDirect(idx, std::move(item));
    };
    auto broadcastPrebindAndPreload = [&](const std::shared_ptr<GuestSession>& sess,
                                          const std::shared_ptr<MountedAotLib>& lib,
                                          uint32_t chunkId) {
        for (uint32_t w = 0; w < activeWorkerCount; ++w) {
            WorkItem wi{};
            wi.kind = WorkKind::kPrebindAndPreload;
            wi.session = sess;
            wi.preloadLib = lib;
            wi.preloadChunkId = chunkId;
            enqueueWorkDirect(w, std::move(wi));
        }
    };
    auto notifyAllWorkers = [&]() {
        for (uint32_t i = 0; i < activeWorkerCount; ++i) workerQueues[i].cv.notify_all();
    };

    // Shared Phase 4/5 PIC AOT library registry + hot-function profiler + signed filter + background AOT queue
    arm64_jit::WasmDiskCache sharedDiskCache(cfg.wasmCacheDir);
    AotLibRegistry aotReg;
    AotHotProfiler hotProfiler;
    SignedPoolFilter signedFilter;
    signedFilter.loadFromManifest(cfg.signedManifestPath);

    struct AotPrecompileJob {
        bool isSnapshot = false;
        bool forceRecompile = false;
        std::string pkgName;
        std::string path; // host .so path or .snap path
    };
    std::mutex aotQueueMu;
    std::condition_variable aotQueueCv;
    std::deque<AotPrecompileJob> aotQueue;
    std::unordered_set<std::string> autoQueuedMissShas; // Timing C dedup: auto-compile active loaded .so once
    std::atomic<uint64_t> aotClearGen{0};
    std::mutex statusWriteMu;
    uint64_t lastStatusWriteNs = 0;
    std::mutex pkgScanMu;
    std::unordered_map<std::string, std::string> soShaCache; // key: "soPath|fileSize" -> sha256Hex
    std::string aotPkgStatsPath;
    if (!cfg.aotStatusPath.empty()) {
        auto sl = cfg.aotStatusPath.find_last_of('/');
        if (sl != std::string::npos) {
            aotPkgStatsPath = cfg.aotStatusPath.substr(0, sl) + "/aot_pkg_stats.json";
        }
    }

    auto computeOverallPct = [&]() -> uint32_t {
        uint32_t bTot = stats->aotBatchTotal.load(std::memory_order_relaxed);
        uint32_t bDone = stats->aotBatchDone.load(std::memory_order_relaxed);
        uint32_t curPct = stats->aotProgressPct.load(std::memory_order_relaxed);
        if (bTot == 0u) return curPct;
        if (bDone >= bTot) return 100u;
        uint32_t pct = static_cast<uint32_t>((static_cast<uint64_t>(bDone) * 100ULL + curPct) / bTot);
        if (pct > 99u) pct = 99u;
        return pct;
    };

    auto writeAotStatusFile = [&](bool forceWrite = true) {
        if (cfg.aotStatusPath.empty()) return;
        std::lock_guard<std::mutex> slk(statusWriteMu);
        uint64_t now = nowNs();
        if (!forceWrite && lastStatusWriteNs != 0 && (now - lastStatusWriteNs) < 120000000ULL) {
            return;
        }
        lastStatusWriteNs = now;
        uint32_t overall = computeOverallPct();
        stats->aotOverallPct.store(overall, std::memory_order_relaxed);
        std::ostringstream os;
        os << "{"
           << "\"fortAvailable\":" << (fortOk ? "true" : "false") << ","
           << "\"active\":" << (stats->aotPrecompileActive.load(std::memory_order_acquire) ? "true" : "false") << ","
           << "\"progressPct\":" << stats->aotProgressPct.load(std::memory_order_relaxed) << ","
           << "\"overallPct\":" << overall << ","
           << "\"queuePending\":" << stats->aotQueuePending.load(std::memory_order_relaxed) << ","
           << "\"batchTotal\":" << stats->aotBatchTotal.load(std::memory_order_relaxed) << ","
           << "\"batchDone\":" << stats->aotBatchDone.load(std::memory_order_relaxed) << ","
           << "\"chunkDone\":" << stats->aotCurrentChunkDone.load(std::memory_order_relaxed) << ","
           << "\"chunkTotal\":" << stats->aotCurrentChunkTotal.load(std::memory_order_relaxed) << ","
           << "\"currentTask\":\"" << jsonEscape(stats->aotCurrentTask) << "\","
           << "\"mountedLibs\":" << stats->aotMountedLibs.load(std::memory_order_relaxed) << ","
           << "\"compiledLibs\":" << stats->aotCompiledLibs.load(std::memory_order_relaxed) << ","
           << "\"compiledChunks\":" << stats->aotCompiledChunks.load(std::memory_order_relaxed) << ","
           << "\"compiledFuncs\":" << stats->aotCompiledFuncs.load(std::memory_order_relaxed) << ","
           << "\"aotCalls\":" << stats->aotCalls.load(std::memory_order_relaxed) << ","
           << "\"aotCacheHits\":" << stats->aotCacheHits.load(std::memory_order_relaxed) << ","
           << "\"aotCrossChunkCalls\":" << stats->aotCrossChunkCalls.load(std::memory_order_relaxed) << ","
           << "\"aotLoadMs\":" << (static_cast<double>(stats->aotLoadNs.load(std::memory_order_relaxed)) / 1e6) << ","
           << "\"snapshotsSaved\":" << stats->aotSnapshotsSaved.load(std::memory_order_relaxed) << ","
           << "\"diskAotMetas\":" << sharedDiskCache.aotMetaCount() << ","
           << "\"diskAotChunks\":" << sharedDiskCache.aotChunkCount() << ","
           << "\"diskCacheBytes\":" << sharedDiskCache.totalBytes()
           << "}\n";
        std::string s = os.str();
        aot_detail::writeFileAtomic(cfg.aotStatusPath, reinterpret_cast<const uint8_t*>(s.data()), s.size());
    };
    writeAotStatusFile(true);

    auto writeAotPkgStatsFile = [&]() -> std::string {
        if (aotPkgStatsPath.empty()) return "{\"ok\":false,\"error\":\"no stats path\"}\n";
        std::lock_guard<std::mutex> plk(pkgScanMu);
        auto libs = discoverAppNativeLibs(cfg.androidDataDir, "*");
        auto gmsLibs = discoverGmsNativeLibs(cfg.gmsLayerDir, cfg.androidDataDir, "*");
        libs.insert(libs.end(), gmsLibs.begin(), gmsLibs.end());
        std::sort(libs.begin(), libs.end(), [](const DiscoveredAppSo& a, const DiscoveredAppSo& b) {
            return a.soPath < b.soPath;
        });
        libs.erase(std::unique(libs.begin(), libs.end(),
                               [](const DiscoveredAppSo& a, const DiscoveredAppSo& b) { return a.soPath == b.soPath; }),
                   libs.end());

        struct PkgAgg {
            uint32_t totalLibs = 0;
            uint32_t cachedLibs = 0;
            uint64_t totalBytes = 0;
        };
        std::unordered_map<std::string, PkgAgg> perPkg;
        for (const auto& l : libs) {
            if (l.pkgName.empty()) continue;
            std::string cacheKey = l.soPath + "|" + std::to_string(l.fileSize);
            std::string sha;
            auto it = soShaCache.find(cacheKey);
            if (it != soShaCache.end()) {
                sha = it->second;
            } else {
                std::vector<uint8_t> elf;
                if (!aot_detail::readSmallOrElfFile(l.soPath, elf)) continue;
                if (signedFilter.isSignedNative(l.soPath, elf)) {
                    soShaCache[cacheKey] = "__SIGNED__";
                    continue;
                }
                sha = arm64_jit::computeElfContentSha256(elf.data(), elf.size());
                soShaCache[cacheKey] = sha;
            }
            if (sha == "__SIGNED__" || sha.empty()) continue;
            auto& agg = perPkg[l.pkgName];
            agg.totalLibs++;
            agg.totalBytes += l.fileSize;
            if (sharedDiskCache.hasAotMeta(sha)) {
                agg.cachedLibs++;
            }
        }

        std::ostringstream os;
        os << "{\"ok\":true,\"pkgs\":{";
        bool first = true;
        for (const auto& kv : perPkg) {
            if (!first) os << ",";
            first = false;
            os << "\"" << jsonEscape(kv.first) << "\":{"
               << "\"totalLibs\":" << kv.second.totalLibs << ","
               << "\"cachedLibs\":" << kv.second.cachedLibs << ","
               << "\"totalBytes\":" << kv.second.totalBytes << "}";
        }
        os << "}}\n";
        std::string out = os.str();
        aot_detail::writeFileAtomic(aotPkgStatsPath, reinterpret_cast<const uint8_t*>(out.data()), out.size());
        return out;
    };

    auto enqueueAotJobs = [&](const std::vector<AotPrecompileJob>& jobs) -> size_t {
        size_t added = 0;
        {
            std::lock_guard<std::mutex> lk(aotQueueMu);
            bool wasIdle = aotQueue.empty() && (stats->aotPrecompileActive.load(std::memory_order_acquire) == 0u);
            stats->aotCancelFlag.store(0u, std::memory_order_release);
            if (wasIdle && !jobs.empty()) {
                stats->aotBatchTotal.store(static_cast<uint32_t>(jobs.size()), std::memory_order_relaxed);
                stats->aotBatchDone.store(0u, std::memory_order_relaxed);
                stats->aotProgressPct.store(0u, std::memory_order_relaxed);
                stats->aotCurrentChunkDone.store(0u, std::memory_order_relaxed);
                stats->aotCurrentChunkTotal.store(0u, std::memory_order_relaxed);
            } else if (!jobs.empty()) {
                stats->aotBatchTotal.fetch_add(static_cast<uint32_t>(jobs.size()), std::memory_order_relaxed);
            }
            for (const auto& j : jobs) {
                aotQueue.push_back(j);
                ++added;
            }
            stats->aotQueuePending.store(static_cast<uint32_t>(aotQueue.size()), std::memory_order_relaxed);
            if (added > 0) {
                stats->aotPrecompileActive.store(1u, std::memory_order_release);
            }
        }
        if (added > 0) {
            writeAotStatusFile(true);
            aotQueueCv.notify_one();
        }
        return added;
    };

    // Shared Phase 4 async L3 compiler registry + background compile queue
    L3CompileRegistry compileReg;
    std::mutex compileMu;
    std::condition_variable compileCv;
    std::deque<CompileTask> compileQueue;

    // Phase 4/5: 4-Core Parallel Background PIC Wasm AOT Precompiler (thread-affine FORT isolates!)
    std::thread aotWorkerThread;
#if SVBOX_HYBRID_HAS_JSVM
    if (fortOk && sharedDiskCache.isEnabled()) {
        aotWorkerThread = std::thread([&]() {
            constexpr uint32_t kAotParallelCores = 4u;
            struct ChunkBatchState {
                std::mutex mu;
                std::condition_variable workCv;
                std::condition_variable doneCv;
                const std::vector<arm64_jit::AotChunkResult>* chunks = nullptr;
                std::vector<uint8_t>* chunkOk = nullptr;
                bool forceRecompile = false;
                size_t nextIdx = 0;
                size_t totalChunks = 0;
                uint32_t doneChunks = 0;
                uint32_t okChunks = 0;
                uint64_t batchGen = 0;
                bool shutdown = false;
            };
            ChunkBatchState batch;
            std::atomic<uint32_t> readyCores{0};
            std::vector<std::thread> chunkWorkers;
            chunkWorkers.reserve(kAotParallelCores);
            for (uint32_t c = 0; c < kAotParallelCores; ++c) {
                chunkWorkers.emplace_back([&, c]() {
                    // Run background AOT compilation at lowest nice (+19) so foreground UI never stalls
                    (void)setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(__NR_gettid)), 19);
                    // Each worker creates and owns its OH_JSVM VM/Env strictly on THIS thread!
                    JsvmFortEngine eng;
                    std::string d;
                    if (!eng.init(cfg, d, true /* isCompilerOnly */)) {
                        HJ_LOGW("AOT worker %{public}u init failed: %{public}s", c, d.c_str());
                        return;
                    }
                    readyCores.fetch_add(1u, std::memory_order_release);
                    uint64_t seenGen = 0;
                    while (true) {
                        const arm64_jit::AotChunkResult* chunkPtr = nullptr;
                        bool force = false;
                        size_t tot = 0;
                        size_t ci = 0;
                        {
                            std::unique_lock<std::mutex> lk(batch.mu);
                            batch.workCv.wait(lk, [&]() {
                                return batch.shutdown ||
                                       stats->stopFlag.load(std::memory_order_acquire) ||
                                       (batch.chunks && batch.nextIdx < batch.totalChunks);
                            });
                            if (batch.shutdown || stats->stopFlag.load(std::memory_order_acquire)) break;
                            if (!batch.chunks || batch.nextIdx >= batch.totalChunks) continue;
                            if (stats->aotCancelFlag.load(std::memory_order_acquire) != 0u) {
                                batch.nextIdx = batch.totalChunks;
                                batch.doneChunks = static_cast<uint32_t>(batch.totalChunks);
                                batch.doneCv.notify_one();
                                continue;
                            }
                            ci = batch.nextIdx++;
                            chunkPtr = &((*batch.chunks)[ci]);
                            force = batch.forceRecompile;
                            tot = batch.totalChunks;
                            seenGen = batch.batchGen;
                        }
                        bool ok = (stats->aotCancelFlag.load(std::memory_order_acquire) == 0u)
                            ? eng.compileAotChunkToDisk(*chunkPtr, force)
                            : false;
                        bool shouldFlushStatus = false;
                        {
                            std::lock_guard<std::mutex> lk(batch.mu);
                            if (batch.batchGen == seenGen) {
                                if (ok) {
                                    batch.okChunks++;
                                    if (batch.chunkOk && ci < batch.chunkOk->size()) (*batch.chunkOk)[ci] = 1u;
                                }
                                batch.doneChunks++;
                                stats->aotCurrentChunkDone.store(batch.doneChunks, std::memory_order_relaxed);
                                if (tot > 0) {
                                    stats->aotProgressPct.store(
                                        static_cast<uint32_t>((batch.doneChunks * 100u) / tot),
                                        std::memory_order_relaxed);
                                }
                                shouldFlushStatus = true;
                                if (batch.doneChunks >= tot) {
                                    batch.doneCv.notify_one();
                                }
                            }
                        }
                        if (shouldFlushStatus) {
                            writeAotStatusFile(false);
                        }
                        if (ci + 1u >= tot) {
                            // Release compiled WasmModule native code space immediately when batch finishes!
                            eng.notifyMemoryPressure(JSVM_MEMORY_PRESSURE_LEVEL_CRITICAL);
                        }
                    }
                });
            }
            for (int w = 0; w < 100 && readyCores.load(std::memory_order_acquire) == 0u; ++w) {
                usleep(10000);
            }
            HJ_LOGW("AOT precompiler ready (%{public}u thread-affine FORT TurboFan isolates, cache=%{public}s)",
                    readyCores.load(std::memory_order_acquire), cfg.wasmCacheDir.c_str());

            while (!stats->stopFlag.load(std::memory_order_acquire)) {
                AotPrecompileJob job;
                uint32_t remainingAfterPop = 0;
                {
                    std::unique_lock<std::mutex> lk(aotQueueMu);
                    aotQueueCv.wait_for(lk, std::chrono::milliseconds(200), [&]() {
                        return !aotQueue.empty() || stats->stopFlag.load(std::memory_order_acquire);
                    });
                    if (aotQueue.empty()) {
                        stats->aotPrecompileActive.store(0u, std::memory_order_release);
                        stats->aotQueuePending.store(0u, std::memory_order_relaxed);
                        continue;
                    }
                    job = std::move(aotQueue.front());
                    aotQueue.pop_front();
                    remainingAfterPop = static_cast<uint32_t>(aotQueue.size());
                    stats->aotQueuePending.store(remainingAfterPop, std::memory_order_relaxed);
                    stats->aotPrecompileActive.store(1u, std::memory_order_release);
                }

                std::string bn = aot_detail::baseNameOf(job.path);
                std::snprintf(stats->aotCurrentTask, sizeof(stats->aotCurrentTask), "%s:%s",
                              job.pkgName.empty() ? "lib" : job.pkgName.c_str(), bn.c_str());
                stats->aotProgressPct.store(1u, std::memory_order_relaxed);
                stats->aotCurrentChunkDone.store(0u, std::memory_order_relaxed);
                stats->aotCurrentChunkTotal.store(0u, std::memory_order_relaxed);
                writeAotStatusFile(true);

                auto finishJob = [&](bool compiledNew) {
                    bool cancelled = stats->aotCancelFlag.load(std::memory_order_acquire) != 0u;
                    bool morePending = false;
                    {
                        std::lock_guard<std::mutex> lk(aotQueueMu);
                        if (cancelled) {
                            aotQueue.clear();
                        }
                        stats->aotBatchDone.fetch_add(1u, std::memory_order_relaxed);
                        morePending = !aotQueue.empty();
                        stats->aotQueuePending.store(static_cast<uint32_t>(aotQueue.size()), std::memory_order_relaxed);
                        if (!morePending) {
                            stats->aotPrecompileActive.store(0u, std::memory_order_release);
                            stats->aotProgressPct.store(cancelled ? 0u : 100u, std::memory_order_relaxed);
                            stats->aotCurrentChunkDone.store(0u, std::memory_order_relaxed);
                            stats->aotCurrentChunkTotal.store(0u, std::memory_order_relaxed);
                            stats->aotCurrentTask[0] = '\0';
                        } else {
                            stats->aotProgressPct.store(0u, std::memory_order_relaxed);
                        }
                    }
                    writeAotStatusFile(true);
                    if (!morePending || compiledNew) {
                        if (!morePending) {
                            (void)writeAotPkgStatsFile();
                        }
                    }
                };

                if (stats->aotCancelFlag.load(std::memory_order_acquire) != 0u) {
                    finishJob(false);
                    continue;
                }

                arm64_jit::WasmAotCompileOptions aopts{};
                aopts.regXOff = static_cast<uint32_t>(offsetof(HybridGuestRegs, x));
                aopts.regSpOff = static_cast<uint32_t>(offsetof(HybridGuestRegs, sp));
                aopts.regPcOff = static_cast<uint32_t>(offsetof(HybridGuestRegs, pc));
                aopts.regNzcvOff = static_cast<uint32_t>(offsetof(HybridGuestRegs, nzcv));
                aopts.pauseFlagOff = static_cast<uint32_t>(offsetof(HybridGuestRegs, pause_flag));
                aopts.regTpidrOff = static_cast<uint32_t>(offsetof(HybridGuestRegs, tpidr_el0));
                aopts.regVOff = static_cast<uint32_t>(offsetof(HybridGuestRegs, v));
                aopts.statusOk = kHybridStOk;
                aopts.statusUnsupported = kHybridStUnsupported;
                aopts.statusPaused = kHybridStNativeCall;
                aopts.maxFuncsPerChunk = 384u;
                aopts.maxChunkArm64Bytes = 192u * 1024u;
                aopts.sharedMem0 = mem0SharedOk;
                aopts.mem0Pages = kMem0Pages;
                aopts.useSlowMemImports = true;
                aopts.useCrossDispatchImport = true;
                aopts.enableDeadNzcvElim = true;
                aopts.enableSimd128 = true;
                aopts.enableAtomics = mem0SharedOk;
                aopts.enableLeafLibcInline = true;
                aopts.allowStraightLine = true;
                aopts.maxChunks = 2048u;
                aopts.hotChunkMaxFuncs = 512u;
                aopts.minFuncBytesForLargeLib = 64u;

                arm64_jit::AotLibraryResult libRes{};
                if (job.isSnapshot) {
                    std::string sha;
                    uint32_t execRelLo = 0;
                    std::vector<uint8_t> codeBytes;
                    std::vector<std::pair<uint32_t, uint32_t>> funcRanges;
                    if (!aot_detail::loadDecryptedSnapshot(job.path, sha, execRelLo, codeBytes, funcRanges)) {
                        HJ_LOGW("AOT skip snap %{public}s: loadDecryptedSnapshot failed", bn.c_str());
                        finishJob(false);
                        continue;
                    }
                    if (!job.forceRecompile && sharedDiskCache.hasAotMeta(sha)) {
                        bool nm = false;
                        if (aotReg.findOrMount(sharedDiskCache, sha, nm) != nullptr) {
                            finishJob(false);
                            continue;
                        }
                    }
                    aopts.hotFuncRelOffs = aot_detail::loadHotProfile(cfg.wasmCacheDir, sha);
                    HJ_LOGW("AOT SNAP START %{public}s: code=%{public}zu KiB ehFuncs=%{public}zu hotSeeds=%{public}zu",
                            bn.c_str(), codeBytes.size() / 1024u, funcRanges.size(), aopts.hotFuncRelOffs.size());
                    libRes = arm64_jit::compileRawCodeToPicWasmChunks(
                        codeBytes.data(), codeBytes.size(), execRelLo, funcRanges, {}, aopts);
                } else {
                    std::vector<uint8_t> elf;
                    if (!aot_detail::readSmallOrElfFile(job.path, elf)) {
                        HJ_LOGW("AOT skip %{public}s: readSmallOrElfFile failed (path=%{public}s)",
                                bn.c_str(), job.path.c_str());
                        finishJob(false);
                        continue;
                    }
                    if (signedFilter.isSignedNative(job.path, elf)) {
                        if (job.forceRecompile || elf.size() >= 1024u * 1024u) {
                            HJ_LOGW("AOT skip %{public}s: matched signed native pool (size=%{public}zu KiB)",
                                    bn.c_str(), elf.size() / 1024u);
                        }
                        finishJob(false);
                        continue;
                    }
                    std::string sha = arm64_jit::computeElfContentSha256(elf.data(), elf.size());
                    if (!job.forceRecompile && sharedDiskCache.hasAotMeta(sha)) {
                        bool nm = false;
                        if (aotReg.findOrMount(sharedDiskCache, sha, nm) != nullptr) {
                            finishJob(false);
                            continue;
                        }
                    }
                    aopts.hotFuncRelOffs = aot_detail::loadHotProfile(cfg.wasmCacheDir, sha);
                    libRes = arm64_jit::compileElfToPicWasmChunks(elf.data(), elf.size(), aopts);
                }

                if (!libRes.ok || libRes.chunks.empty()) {
                    HJ_LOGW("AOT skip %{public}s: %{public}s", bn.c_str(), libRes.error.c_str());
                    finishJob(false);
                    continue;
                }

                const size_t nChunks = libRes.chunks.size();
                stats->aotCurrentChunkDone.store(0u, std::memory_order_relaxed);
                stats->aotCurrentChunkTotal.store(static_cast<uint32_t>(nChunks), std::memory_order_relaxed);
                writeAotStatusFile(true);

                uint64_t tStart = nowNs();
                uint32_t okCount = 0;
                std::vector<uint8_t> chunkOk(nChunks, 0u);
                if (readyCores.load(std::memory_order_acquire) > 0u) {
                    std::unique_lock<std::mutex> lk(batch.mu);
                    batch.chunks = &libRes.chunks;
                    batch.chunkOk = &chunkOk;
                    batch.forceRecompile = job.forceRecompile;
                    batch.nextIdx = 0;
                    batch.totalChunks = nChunks;
                    batch.doneChunks = 0;
                    batch.okChunks = 0;
                    batch.batchGen++;
                    batch.workCv.notify_all();
                    while (batch.doneChunks < nChunks &&
                           !stats->stopFlag.load(std::memory_order_acquire) &&
                           stats->aotCancelFlag.load(std::memory_order_acquire) == 0u) {
                        batch.doneCv.wait_for(lk, std::chrono::milliseconds(100));
                    }
                    okCount = batch.okChunks;
                    batch.chunks = nullptr;
                    batch.chunkOk = nullptr;
                }

                bool savedMeta = false;
                // Partial-success persistence: never discard 84/85 good chunks if 1 chunk hits a V8 edge case!
                if (okCount > 0u &&
                    !stats->stopFlag.load(std::memory_order_acquire) &&
                    stats->aotCancelFlag.load(std::memory_order_acquire) == 0u) {
                    uint32_t validFuncs = 0u;
                    for (size_t ci = 0; ci < nChunks; ++ci) {
                        if (!chunkOk[ci]) {
                            libRes.chunks[ci].funcs.clear();
                            libRes.chunks[ci].funcCount = 0u;
                            libRes.chunks[ci].wasmBytes.clear();
                        } else {
                            validFuncs += libRes.chunks[ci].funcCount;
                        }
                    }
                    libRes.compiledFuncs = validFuncs;
                    auto metaBytes = arm64_jit::serializeAotLibraryMeta(libRes);
                    if (sharedDiskCache.storeAotMeta(libRes.soSha256Hex, metaBytes.data(), metaBytes.size())) {
                        savedMeta = true;
                        if (job.forceRecompile) {
                            aotReg.evict(libRes.soSha256Hex);
                            aotClearGen.fetch_add(1u, std::memory_order_release);
                        }
                        stats->aotCompiledLibs.fetch_add(1u, std::memory_order_relaxed);
                        stats->aotCompiledChunks.fetch_add(okCount, std::memory_order_relaxed);
                        stats->aotCompiledFuncs.fetch_add(validFuncs, std::memory_order_relaxed);
                        double ms = static_cast<double>(nowNs() - tStart) / 1e6;
                        HJ_LOGW("AOT DONE %{public}s: chunks=%{public}u/%{public}zu funcs=%{public}u/%{public}u "
                                "deadNZCV=%{public}u/%{public}u simd=%{public}u atom=%{public}u "
                                "intraBL=%{public}u libc=%{public}u time=%{public}.1fms key=%{public}.16s",
                                bn.c_str(), okCount, nChunks, validFuncs, libRes.discoveredFuncs,
                                libRes.eliminatedFlags, libRes.totalFlags,
                                libRes.totalSimdInsns, libRes.totalAtomicInsns,
                                libRes.totalIntraCalls, libRes.totalInlineLibc,
                                ms, libRes.soSha256Hex.c_str());
                    }
                }
                finishJob(savedMeta);
            }
            {
                std::lock_guard<std::mutex> lk(batch.mu);
                batch.shutdown = true;
            }
            batch.workCv.notify_all();
            for (auto& w : chunkWorkers) if (w.joinable()) w.join();
        });
    }
#endif

    // Phase 5: AOT Control Socket + Trigger File + Timing A Install-Time APK Watcher Thread
    std::thread aotCtlThread;
    if (!cfg.aotCtlSockPath.empty() || !cfg.androidDataDir.empty()) {
        aotCtlThread = std::thread([&]() {
            int ctlFd = -1;
            std::string triggerFile;
            if (!cfg.aotCtlSockPath.empty()) {
                auto sl = cfg.aotCtlSockPath.find_last_of('/');
                if (sl != std::string::npos) {
                    std::string dir = cfg.aotCtlSockPath.substr(0, sl);
                    (void)mkdir(dir.c_str(), 0775);
                    triggerFile = dir + "/aot_trigger.cmd";
                }
                (void)unlink(cfg.aotCtlSockPath.c_str());
                ctlFd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
                if (ctlFd >= 0) {
                    struct sockaddr_un addr{};
                    addr.sun_family = AF_UNIX;
                    if (cfg.aotCtlSockPath.size() < sizeof(addr.sun_path)) {
                        std::memcpy(addr.sun_path, cfg.aotCtlSockPath.c_str(), cfg.aotCtlSockPath.size() + 1);
                        if (bind(ctlFd, reinterpret_cast<struct sockaddr*>(&addr),
                                 static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + cfg.aotCtlSockPath.size() + 1)) == 0 &&
                            listen(ctlFd, 16) == 0) {
                            (void)chmod(cfg.aotCtlSockPath.c_str(), 0666);
                        } else {
                            close(ctlFd); ctlFd = -1;
                        }
                    } else {
                        close(ctlFd); ctlFd = -1;
                    }
                }
            }

            auto handleCtlCmd = [&](const std::string& rawCmd) -> std::string {
                std::istringstream iss(rawCmd);
                std::string verb, arg1, arg2;
                iss >> verb >> arg1 >> arg2;
                bool force = (arg1 == "force" || arg2 == "force");
                if (verb == "status") {
                    writeAotStatusFile(true);
                    std::ostringstream os;
                    os << "{\"ok\":true,\"fortAvailable\":" << (fortOk ? "true" : "false")
                       << ",\"active\":" << (stats->aotPrecompileActive.load() ? "true" : "false")
                       << ",\"progressPct\":" << stats->aotProgressPct.load()
                       << ",\"overallPct\":" << stats->aotOverallPct.load()
                       << ",\"queuePending\":" << stats->aotQueuePending.load()
                       << ",\"batchTotal\":" << stats->aotBatchTotal.load()
                       << ",\"batchDone\":" << stats->aotBatchDone.load()
                       << ",\"chunkDone\":" << stats->aotCurrentChunkDone.load()
                       << ",\"chunkTotal\":" << stats->aotCurrentChunkTotal.load()
                       << ",\"currentTask\":\"" << jsonEscape(stats->aotCurrentTask) << "\""
                       << ",\"mountedLibs\":" << stats->aotMountedLibs.load()
                       << ",\"compiledLibs\":" << stats->aotCompiledLibs.load()
                       << ",\"compiledChunks\":" << stats->aotCompiledChunks.load()
                       << ",\"compiledFuncs\":" << stats->aotCompiledFuncs.load()
                       << ",\"aotCalls\":" << stats->aotCalls.load()
                       << ",\"aotCacheHits\":" << stats->aotCacheHits.load()
                       << ",\"aotCrossChunkCalls\":" << stats->aotCrossChunkCalls.load()
                       << ",\"aotExecNs\":" << stats->aotExecNs.load()
                       << ",\"aotLoadNs\":" << stats->aotLoadNs.load()
                       << ",\"aotPaused\":" << (aotPaused.load() ? "true" : "false")
                       << ",\"snapshotsSaved\":" << stats->aotSnapshotsSaved.load()
                       << ",\"diskAotMetas\":" << sharedDiskCache.aotMetaCount()
                       << ",\"diskAotChunks\":" << sharedDiskCache.aotChunkCount()
                       << ",\"diskCacheBytes\":" << sharedDiskCache.totalBytes() << "}\n";
                    return os.str();
                }
                if (verb == "aot-pause") {
                    aotPaused.store(1u, std::memory_order_release);
                    return "{\"ok\":true,\"aotPaused\":true}\n";
                }
                if (verb == "aot-resume") {
                    aotPaused.store(0u, std::memory_order_release);
                    return "{\"ok\":true,\"aotPaused\":false}\n";
                }
                if (verb == "hot-reset") {
                    std::lock_guard<std::mutex> lk(aotLiveMu);
                    aotLiveStats.clear();
                    return "{\"ok\":true,\"action\":\"hot-reset\"}\n";
                }
                if (verb == "hot-top") {
                    std::vector<std::pair<uint64_t, AotLiveStat>> rows;
                    {
                        std::lock_guard<std::mutex> lk(aotLiveMu);
                        rows.reserve(aotLiveStats.size());
                        for (const auto& kv : aotLiveStats) rows.push_back(kv);
                    }
                    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
                        return a.second.totalNs > b.second.totalNs;
                    });
                    std::ostringstream os;
                    os << "totalFuncs=" << rows.size() << " aotPaused=" << aotPaused.load() << "\n";
                    size_t lim = std::min<size_t>(rows.size(), 25u);
                    for (size_t i = 0; i < lim; ++i) {
                        uint32_t lid = static_cast<uint32_t>(rows[i].first >> 32);
                        uint32_t roff = static_cast<uint32_t>(rows[i].first & 0xFFFFFFFFULL);
                        const auto& s = rows[i].second;
                        uint64_t avgUs = s.calls ? (s.totalNs / (s.calls * 1000ULL)) : 0ULL;
                        auto lib = aotReg.getById(lid);
                        std::string sha8 = lib ? lib->soSha256Hex.substr(0, 8) : "?";
                        os << "#" << i << " lib=" << lid << "(" << sha8 << ") chunk=" << s.chunkId
                           << " rel=0x" << std::hex << roff << std::dec
                           << " calls=" << s.calls << " ok=" << s.ok << " side=" << s.sideExit
                           << " totalMs=" << (s.totalNs / 1000000ULL) << " avgUs=" << avgUs
                           << " cross=" << s.crossCalls << "\n";
                    }
                    return os.str();
                }
                if (verb == "scan-apps") {
                    std::string r = writeAotPkgStatsFile();
                    writeAotStatusFile(true);
                    return r;
                }
                if (verb == "cancel") {
                    stats->aotCancelFlag.store(1u, std::memory_order_release);
                    {
                        std::lock_guard<std::mutex> lk(aotQueueMu);
                        aotQueue.clear();
                        stats->aotQueuePending.store(0u, std::memory_order_relaxed);
                    }
                    writeAotStatusFile(true);
                    return "{\"ok\":true,\"action\":\"cancelled\"}\n";
                }
                if (verb == "list") {
                    auto metas = sharedDiskCache.listAotMetas();
                    std::ostringstream os;
                    os << "{\"ok\":true,\"count\":" << metas.size()
                       << ",\"chunks\":" << sharedDiskCache.aotChunkCount()
                       << ",\"bytes\":" << sharedDiskCache.totalBytes() << ",\"libs\":[";
                    for (size_t i = 0; i < metas.size(); ++i) {
                        if (i) os << ",";
                        os << "\"" << metas[i] << "\"";
                    }
                    os << "]}\n";
                    return os.str();
                }
                if (verb == "clear") {
                    stats->aotCancelFlag.store(1u, std::memory_order_release);
                    {
                        std::lock_guard<std::mutex> lk(aotQueueMu);
                        aotQueue.clear();
                        autoQueuedMissShas.clear();
                        stats->aotQueuePending.store(0u, std::memory_order_relaxed);
                        stats->aotBatchTotal.store(0u, std::memory_order_relaxed);
                        stats->aotBatchDone.store(0u, std::memory_order_relaxed);
                        stats->aotProgressPct.store(0u, std::memory_order_relaxed);
                        stats->aotOverallPct.store(0u, std::memory_order_relaxed);
                    }
                    aotReg.clear();
                    aotClearGen.fetch_add(1u, std::memory_order_release);
                    sharedDiskCache.clear();
                    stats->aotMountedLibs.store(0u, std::memory_order_relaxed);
                    writeAotStatusFile(true);
                    (void)writeAotPkgStatsFile();
                    return "{\"ok\":true,\"action\":\"cleared\"}\n";
                }
                if (verb == "compile-gms") {
                    if (!fortOk) return "{\"ok\":false,\"error\":\"FORT unavailable\"}\n";
                    auto libs = discoverGmsNativeLibs(cfg.gmsLayerDir, cfg.androidDataDir, "*");
                    std::vector<AotPrecompileJob> jobs;
                    for (const auto& l : libs) {
                        jobs.push_back({false, force, l.pkgName, l.soPath});
                    }
                    size_t added = enqueueAotJobs(jobs);
                    std::ostringstream os;
                    os << "{\"ok\":true,\"action\":\"compile-gms\",\"enqueued\":" << added << "}\n";
                    return os.str();
                }
                if (verb == "compile-pkg" || verb == "compile-all") {
                    if (!fortOk) return "{\"ok\":false,\"error\":\"FORT unavailable\"}\n";
                    std::string filter = (verb == "compile-all" || arg1 == "force") ? "*" : arg1;
                    auto libs = discoverAppNativeLibs(cfg.androidDataDir, filter);
                    if (filter == "com.google.android.gms" || filter == "com.android.vending") {
                        auto gmsLibs = discoverGmsNativeLibs(cfg.gmsLayerDir, cfg.androidDataDir, filter);
                        libs.insert(libs.end(), gmsLibs.begin(), gmsLibs.end());
                        std::sort(libs.begin(), libs.end(), [](const DiscoveredAppSo& a, const DiscoveredAppSo& b) {
                            if (a.fileSize != b.fileSize) return a.fileSize < b.fileSize;
                            return a.soPath < b.soPath;
                        });
                        libs.erase(std::unique(libs.begin(), libs.end(),
                                               [](const DiscoveredAppSo& a, const DiscoveredAppSo& b) { return a.soPath == b.soPath; }),
                                   libs.end());
                    }
                    std::vector<AotPrecompileJob> jobs;
                    for (const auto& l : libs) {
                        jobs.push_back({false, force, l.pkgName, l.soPath});
                    }
                    size_t added = enqueueAotJobs(jobs);
                    std::ostringstream os;
                    os << "{\"ok\":true,\"action\":\"" << verb << "\",\"pkg\":\"" << jsonEscape(filter)
                       << "\",\"enqueued\":" << added << "}\n";
                    return os.str();
                }
                if (verb == "compile-so" && !arg1.empty()) {
                    if (!fortOk) return "{\"ok\":false,\"error\":\"FORT unavailable\"}\n";
                    std::string hostPath = arg1;
                    // Translate Android guest /data/... path to host androidDataDir/...
                    if (hostPath.rfind("/data/", 0) == 0 && !cfg.androidDataDir.empty()) {
                        hostPath = cfg.androidDataDir + hostPath.substr(5);
                    }
                    size_t added = enqueueAotJobs({{false, force, "manual", hostPath}});
                    std::ostringstream os;
                    os << "{\"ok\":true,\"action\":\"compile-so\",\"path\":\"" << jsonEscape(hostPath)
                       << "\",\"enqueued\":" << added << "}\n";
                    return os.str();
                }
                if (verb == "compile-snapshots") {
                    if (!fortOk) return "{\"ok\":false,\"error\":\"FORT unavailable\"}\n";
                    std::vector<AotPrecompileJob> jobs;
                    if (!cfg.aotSnapshotDir.empty()) {
                        DIR* d = opendir(cfg.aotSnapshotDir.c_str());
                        if (d) {
                            while (struct dirent* de = readdir(d)) {
                                std::string n = de->d_name;
                                if (aot_detail::endsWithCaseInsensitive(n, ".snap")) {
                                    jobs.push_back({true, force, "snapshot", cfg.aotSnapshotDir + "/" + n});
                                }
                            }
                            closedir(d);
                        }
                    }
                    size_t added = enqueueAotJobs(jobs);
                    std::ostringstream os;
                    os << "{\"ok\":true,\"action\":\"compile-snapshots\",\"enqueued\":" << added << "}\n";
                    return os.str();
                }
                return "{\"ok\":false,\"error\":\"unknown cmd (use compile-pkg|compile-all|compile-gms|compile-so|compile-snapshots|scan-apps|cancel|status|list|clear)\"}\n";
            };

            // Timing A: Snapshot existing installed apps on boot; only auto-compile NEW/UPDATED APKs!
            auto knownApps = snapshotInstalledAppDirs(cfg.androidDataDir);
            (void)writeAotPkgStatsFile();
            auto lastWatchTs = std::chrono::steady_clock::now();

            while (!stats->stopFlag.load(std::memory_order_acquire)) {
                if (ctlFd >= 0) {
                    struct pollfd pfd{};
                    pfd.fd = ctlFd;
                    pfd.events = POLLIN;
                    if (poll(&pfd, 1, 250) > 0 && (pfd.revents & POLLIN)) {
                        int cfd = accept4(ctlFd, nullptr, nullptr, SOCK_CLOEXEC);
                        if (cfd >= 0) {
                            char buf[512]{};
                            ssize_t nr = recv(cfd, buf, sizeof(buf) - 1, 0);
                            if (nr > 0) {
                                std::string resp = handleCtlCmd(std::string(buf, static_cast<size_t>(nr)));
                                (void)send(cfd, resp.data(), resp.size(), MSG_NOSIGNAL);
                            }
                            close(cfd);
                        }
                    }
                } else {
                    usleep(250000);
                }

                // Also check drop-in trigger file (/ipc/aot_trigger.cmd) for 1-liner adb shell triggers!
                if (!triggerFile.empty()) {
                    struct stat st{};
                    if (stat(triggerFile.c_str(), &st) == 0 && st.st_size > 0 && st.st_size < 4096) {
                        std::ifstream tf(triggerFile);
                        std::string line;
                        std::vector<std::string> cmds;
                        while (std::getline(tf, line)) {
                            if (!line.empty() && line.back() == '\r') line.pop_back();
                            if (!line.empty()) cmds.push_back(line);
                        }
                        tf.close();
                        (void)unlink(triggerFile.c_str());
                        for (const auto& c : cmds) {
                            std::string resp = handleCtlCmd(c);
                            HJ_LOGW("AOT trigger '%{public}s' -> %{public}s", c.c_str(), resp.c_str());
                        }
                    }
                }

                // Timing A: Every 3s check for newly installed/updated APKs in /data/app
                auto nowTs = std::chrono::steady_clock::now();
                if (fortOk && !cfg.androidDataDir.empty() &&
                    nowTs - lastWatchTs >= std::chrono::seconds(3)) {
                    lastWatchTs = nowTs;
                    auto curApps = snapshotInstalledAppDirs(cfg.androidDataDir);
                    for (const auto& kv : curApps) {
                        auto it = knownApps.find(kv.first);
                        if (it == knownApps.end() || it->second != kv.second) {
                            HJ_LOGW("Timing A: Detected new/updated APK '%{public}s' -> queuing background PIC Wasm AOT",
                                    kv.first.c_str());
                            auto libs = discoverAppNativeLibs(cfg.androidDataDir, kv.first);
                            std::vector<AotPrecompileJob> jobs;
                            for (const auto& l : libs) {
                                jobs.push_back({false, false, l.pkgName, l.soPath});
                            }
                            enqueueAotJobs(jobs);
                        }
                    }
                    knownApps = std::move(curApps);
                }
            }
            if (ctlFd >= 0) close(ctlFd);
            if (!cfg.aotCtlSockPath.empty()) (void)unlink(cfg.aotCtlSockPath.c_str());
        });
    }

    // Dedicated background FORT TurboFan compiler isolate (zero foreground stalls!)
    std::thread asyncCompilerThread;
#if SVBOX_HYBRID_HAS_JSVM
    if (fortOk) {
        asyncCompilerThread = std::thread([&]() {
            JsvmFortEngine compilerEngine;
            std::string cDetail;
            if (!compilerEngine.init(cfg, cDetail, true /* isCompilerOnly */)) {
                HJ_LOGW("Async compiler isolate init failed: %{public}s", cDetail.c_str());
                return;
            }
            while (true) {
                CompileTask task;
                {
                    std::unique_lock<std::mutex> clk(compileMu);
                    compileCv.wait_for(clk, std::chrono::milliseconds(100), [&]() {
                        return !compileQueue.empty() || stats->stopFlag.load(std::memory_order_acquire);
                    });
                    if (compileQueue.empty()) {
                        if (stats->stopFlag.load(std::memory_order_acquire)) break;
                        continue;
                    }
                    task = std::move(compileQueue.front());
                    compileQueue.pop_front();
                }
                bool diskHit = false;
                if (compilerEngine.compileL3Background(task, compileReg, diskHit, mem0SharedOk)) {
                    stats->l3CompiledFuncs.fetch_add(1, std::memory_order_relaxed);
                    if (diskHit) {
                        stats->l3CacheHits.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        });
    }
#endif

    // Shared request handler executed by affinity-pinned worker isolate (both SPSC slots & legacy hdr)
    auto processWorkItem = [&](
#if SVBOX_HYBRID_HAS_JSVM
                               JsvmFortEngine& engine,
#endif
                               const WorkItem& item) {
        auto& sess = item.session;
        if (!sess || sess->closed.load(std::memory_order_acquire)) return;

        // Fast control item: bind foreground session 4 GiB memfd across all 4 workers + pre-deserialize Hot-Chunk 0!
        if (item.kind == WorkKind::kPrebindAndPreload) {
#if SVBOX_HYBRID_HAS_JSVM
            if (engine.fortReady()) {
                (void)engine.bindSession(sess);
                if (item.preloadLib) {
                    if (item.preloadChunkId == 0u) {
                        engine.queueChunkPreloadFront(item.preloadLib, 0u);
                    } else {
                        engine.queueChunkPreload(item.preloadLib, item.preloadChunkId);
                    }
                }
            }
#endif
            return;
        }
        if (!sess->hdr) return;

        uint64_t t0 = nowNs();

        // Fast path: Lock-free per-thread SPSC slot (Topology B)
        if (item.spscSlot >= 0) {
            HybridSpscSlot* slot = sess->spscSlot(static_cast<uint32_t>(item.spscSlot));
            HybridSpscAux* aux = sess->spscAux(static_cast<uint32_t>(item.spscSlot));
            if (!slot) return;
            if (slot->interp_calls_delta > 0) {
                stats->l3InterpCalls.fetch_add(slot->interp_calls_delta, std::memory_order_relaxed);
                slot->interp_calls_delta = 0;
            }
            switch (slot->cmd) {
                case kHybridCmdPing:
                    slot->ret_val = 0x53505343ULL;
                    slot->status = kHybridStOk;
                    break;
                case kHybridCmdExecL2bWasm: {
#if SVBOX_HYBRID_HAS_JSVM
                    if (!engine.fortReady() || !engine.l2bReady()) {
                        slot->status = kHybridStFortDisabled;
                    } else if (!engine.bindSession(sess)) {
                        slot->status = kHybridStError;
                    } else {
                        uint64_t rv = 0;
                        if (engine.execL2b(slot->sym_id, slot->args, rv)) {
                            slot->ret_val = rv;
                            slot->status = kHybridStOk;
                            uint64_t dt = nowNs() - t0;
                            slot->exec_ns = dt;
                            stats->l2bCalls.fetch_add(1, std::memory_order_relaxed);
                            stats->l2bExecNs.fetch_add(dt, std::memory_order_relaxed);
                        } else {
                            slot->status = kHybridStUnsupported;
                        }
                    }
#else
                    slot->status = kHybridStFortDisabled;
#endif
                    break;
                }
                case kHybridCmdExecL3Dbt: {
#if SVBOX_HYBRID_HAS_JSVM
                    if (!engine.fortReady()) {
                        slot->status = kHybridStFortDisabled;
                    } else if (!engine.bindSession(sess)) {
                        slot->status = kHybridStError;
                    } else {
                        bool newlyCompiled = false;
                        bool cacheHit = false;
                        uint32_t st = engine.execL3Slot(slot, aux, sess->arenaBytes, compileReg, newlyCompiled, cacheHit);
                        slot->cache_hit = cacheHit ? 1u : 0u;
                        slot->status = st;
                        uint64_t dt = nowNs() - t0;
                        slot->exec_ns = dt;
                        if (newlyCompiled) {
                            stats->l3CompiledFuncs.fetch_add(1, std::memory_order_relaxed);
                        }
                        if (st == kHybridStOk || st == kHybridStNativeCall) {
                            stats->l3DbtCalls.fetch_add(1, std::memory_order_relaxed);
                            stats->l3ExecNs.fetch_add(dt, std::memory_order_relaxed);
                            if (cacheHit) stats->l3CacheHits.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
#else
                    slot->status = kHybridStFortDisabled;
#endif
                    break;
                }
                case kHybridCmdExecAotFunc: {
#if SVBOX_HYBRID_HAS_JSVM
                    if (!engine.fortReady()) {
                        slot->status = kHybridStFortDisabled;
                    } else if (!engine.bindSession(sess)) {
                        slot->status = kHybridStError;
                    } else {
                        uint32_t libId = slot->sym_id;
                        uint32_t chunkId = static_cast<uint32_t>(slot->func_hash >> 32);
                        uint32_t tableIdx = static_cast<uint32_t>(slot->func_hash & 0xFFFFFFFFULL);
                        bool cacheHit = false;
                        uint64_t loadNs = 0, crossCalls = 0;
                        uint32_t st = engine.execAotCore(
                            libId, chunkId, tableIdx, slot->func_pc, slot->range_lo,
                            slot->arena_guest_base, slot->regs, slot, aux, aotReg,
                            cacheHit, loadNs, crossCalls);
                        slot->cache_hit = cacheHit ? 1u : 0u;
                        slot->status = st;
                        uint64_t dt = nowNs() - t0;
                        slot->exec_ns = dt;
                        if (loadNs > 0) stats->aotLoadNs.fetch_add(loadNs, std::memory_order_relaxed);
                        if (crossCalls > 0) stats->aotCrossChunkCalls.fetch_add(crossCalls, std::memory_order_relaxed);
                        if (st == kHybridStOk || st == kHybridStNativeCall) {
                            stats->aotCalls.fetch_add(1, std::memory_order_relaxed);
                            stats->aotExecNs.fetch_add(dt, std::memory_order_relaxed);
                            if (cacheHit) stats->aotCacheHits.fetch_add(1, std::memory_order_relaxed);
                            // Sample runtime hot relOffs for profile-guided Hot-Chunk 0 aggregation + live diag
                            if (slot->func_pc >= slot->range_lo && (slot->func_pc - slot->range_lo) < 0x100000000ULL) {
                                uint32_t relOff = static_cast<uint32_t>(slot->func_pc - slot->range_lo);
                                if (auto mlib = aotReg.getById(libId)) {
                                    hotProfiler.recordHit(mlib->soSha256Hex, relOff, cfg.wasmCacheDir);
                                }
                                uint64_t fkey = (static_cast<uint64_t>(libId) << 32) | relOff;
                                std::lock_guard<std::mutex> dlk(aotLiveMu);
                                if (aotLiveStats.size() < 16384u || aotLiveStats.find(fkey) != aotLiveStats.end()) {
                                    auto& ls = aotLiveStats[fkey];
                                    ls.calls++;
                                    if (st == kHybridStOk) ls.ok++; else ls.sideExit++;
                                    ls.totalNs += dt;
                                    ls.crossCalls += crossCalls;
                                    ls.chunkId = chunkId;
                                }
                            }
                        }
                    }
#else
                    slot->status = kHybridStFortDisabled;
#endif
                    break;
                }
                default:
                    slot->status = kHybridStUnsupported;
                    break;
            }
            stats->spscCalls.fetch_add(1, std::memory_order_relaxed);
            __atomic_store_n(&slot->resp_seq, item.reqSeq, __ATOMIC_RELEASE);
            __atomic_fetch_add(&slot->wake_seq, 1u, __ATOMIC_ACQ_REL);
            if (__atomic_load_n(&slot->guest_sleeping, __ATOMIC_ACQUIRE) != 0u) {
                futexWakeOne(&slot->wake_seq);
            }
            return;
        }

        HybridRpcHeader* hdr = sess->hdr;
        if (hdr->interp_calls_delta > 0) {
            stats->l3InterpCalls.fetch_add(hdr->interp_calls_delta, std::memory_order_relaxed);
            hdr->interp_calls_delta = 0;
        }

        switch (hdr->cmd) {
            case kHybridCmdPing:
                hdr->fort_ready = stats->fortAvailable.load(std::memory_order_acquire);
                hdr->status = kHybridStOk;
                break;

            case kHybridCmdReportEvent:
                hdr->status = kHybridStOk;
                break;

            case kHybridCmdExecL2bWasm: {
#if SVBOX_HYBRID_HAS_JSVM
                if (!engine.fortReady() || !engine.l2bReady()) {
                    hdr->status = kHybridStFortDisabled;
                } else if (!engine.bindSession(sess)) {
                    hdr->status = kHybridStError;
                } else {
                    uint64_t rv = 0;
                    if (engine.execL2b(hdr->sym_id, hdr->args, rv)) {
                        hdr->ret_val = rv;
                        hdr->status = kHybridStOk;
                        uint64_t dt = nowNs() - t0;
                        hdr->exec_ns = dt;
                        stats->l2bCalls.fetch_add(1, std::memory_order_relaxed);
                        stats->l2bExecNs.fetch_add(dt, std::memory_order_relaxed);
                    } else {
                        hdr->status = kHybridStUnsupported;
                    }
                }
#else
                hdr->status = kHybridStFortDisabled;
#endif
                break;
            }

            case kHybridCmdExecL3Dbt: {
#if SVBOX_HYBRID_HAS_JSVM
                if (!engine.fortReady()) {
                    hdr->status = kHybridStFortDisabled;
                } else if (!engine.bindSession(sess)) {
                    hdr->status = kHybridStError;
                } else {
                    bool newlyCompiled = false;
                    bool cacheHit = false;
                    uint32_t st = engine.execL3(hdr, sess->arenaBytes, compileReg, newlyCompiled, cacheHit);
                    hdr->cache_hit = cacheHit ? 1u : 0u;
                    hdr->status = st;
                    uint64_t dt = nowNs() - t0;
                    hdr->exec_ns = dt;
                    if (newlyCompiled) {
                        stats->l3CompiledFuncs.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (st == kHybridStOk || st == kHybridStNativeCall) {
                        stats->l3DbtCalls.fetch_add(1, std::memory_order_relaxed);
                        stats->l3ExecNs.fetch_add(dt, std::memory_order_relaxed);
                        if (cacheHit) stats->l3CacheHits.fetch_add(1, std::memory_order_relaxed);
                    }
                }
#else
                hdr->status = kHybridStFortDisabled;
#endif
                break;
            }

            case kHybridCmdMountAotLib: {
#if SVBOX_HYBRID_HAS_JSVM
                if (!engine.fortReady() || !sharedDiskCache.isEnabled()) {
                    hdr->status = kHybridStFortDisabled;
                } else if (!engine.bindSession(sess)) {
                    hdr->status = kHybridStError;
                } else {
                    const uint64_t rLo = hdr->range_lo;
                    const uint64_t rHi = hdr->range_hi;
                    const uint64_t aBase = hdr->arena_guest_base;
                    const uint64_t soBase = hdr->args[0];
                    const bool allowSnapshot = (hdr->args[1] != 0ULL);
                    const uint64_t startOffset = hdr->args[2];
                    const uint32_t pageLibId = static_cast<uint32_t>(hdr->args[3]);
                    if (startOffset > 0ULL && pageLibId != 0u) {
                        // Fast continuation page for mega-libs (>262K functions, e.g. 684K libil2cpp.so)
                        auto lib = aotReg.getById(pageLibId);
                        if (!lib) {
                            hdr->status = kHybridStUnsupported;
                        } else {
                            std::lock_guard<std::mutex> mlk(lib->mountCacheMu);
                            const size_t totalEntries = lib->cachedMountPacked.size();
                            const size_t maxEntries = kHybridRpcScratchCap / sizeof(HybridAotMountEntry);
                            if (startOffset >= totalEntries) {
                                hdr->args[0] = lib->libId;
                                hdr->args[1] = 0ULL;
                                hdr->args[2] = totalEntries;
                                hdr->status = kHybridStOk;
                            } else {
                                const size_t copyCount = std::min<size_t>(maxEntries, totalEntries - static_cast<size_t>(startOffset));
                                std::memcpy(const_cast<uint8_t*>(engine.mem0Bytes()) + kHybridRpcScratchOff,
                                            lib->cachedMountPacked.data() + startOffset,
                                            copyCount * sizeof(HybridAotMountEntry));
                                hdr->args[0] = lib->libId;
                                hdr->args[1] = copyCount;
                                hdr->args[2] = totalEntries;
                                hdr->status = kHybridStOk;
                            }
                        }
                    } else if (rHi <= rLo || rLo < aBase || (rHi - aBase) > engine.mem0Length()) {
                        hdr->status = kHybridStUnsupported;
                    } else {
                        const uint8_t* segPtr = engine.mem0Bytes() + (rLo - aBase);
                        const size_t segLen = static_cast<size_t>(rHi - rLo);
                        std::string sha = aot_detail::hashExecRangeFast(segPtr, segLen);
                        bool newlyMounted = false;
                        auto lib = aotReg.findOrMount(sharedDiskCache, sha, newlyMounted);
                        if (!lib && segLen < 4096u && (rLo - aBase) + 4096u <= engine.mem0Length()) {
                            // Compact single-page ELF (e.g. speed-profile base.odex): disk compiler hashes full 4 KiB page
                            std::string shaPage = aot_detail::hashExecRangeFast(segPtr, 4096u);
                            lib = aotReg.findOrMount(sharedDiskCache, shaPage, newlyMounted);
                            if (lib) sha = shaPage;
                        }
                        if (!lib && (segLen & 4095u) == 0u && segLen >= 8192u) {
                            // Fallback for page-rounded mprotect lengths (+1 trailing page vs unrounded mmap len)
                            std::string shaAlt = aot_detail::hashExecRangeFast(segPtr, segLen - 4096u);
                            lib = aotReg.findOrMount(sharedDiskCache, shaAlt, newlyMounted);
                            if (lib) sha = shaAlt;
                        }
                        if (lib) {
                            if (newlyMounted) {
                                stats->aotMountedLibs.fetch_add(1u, std::memory_order_relaxed);
                            }
                            // Exact ELF load base (handles LLD --rosegment where p_vaddr != p_offset)
                            uint64_t exactSoBase = (rLo >= lib->meta.execRangeLo)
                                                       ? (rLo - lib->meta.execRangeLo) : soBase;
                            // Detect true loop/SIMD compute kernels (>=48B with backward branch or >=256B with >=16 NEON/FP ops)
                            // so inner-call MT-SB -> FORT Wasm AOT re-entry promotes tight loops while straight-line glue stays in MT-SB!
                            auto isComputeKernel = [&](uint32_t relOff, uint32_t byteSize) -> bool {
                                if (byteSize < 48u) return false;
                                uint64_t fVa = exactSoBase + relOff;
                                if (fVa < rLo || fVa + byteSize > rHi) return byteSize >= 512u;
                                const uint32_t* words = reinterpret_cast<const uint32_t*>(segPtr + (fVa - rLo));
                                uint32_t n = byteSize >> 2;
                                if (n > 2048u) n = 2048u;
                                uint32_t simdCnt = 0u;
                                for (uint32_t k = 0; k < n; ++k) {
                                    uint32_t w = words[k];
                                    // True intra-function backward branch (target stays inside [0, k); excludes external tail-calls!)
                                    if ((w & 0xFC000000u) == 0x14000000u) { // B imm26
                                        int32_t disp = static_cast<int32_t>(w << 6) >> 6;
                                        if (disp < 0 && static_cast<int64_t>(k) + disp >= 0) return true;
                                    } else if ((w & 0xFF000010u) == 0x54000000u || // B.cond imm19
                                               (w & 0x7E000000u) == 0x34000000u) { // CBZ/CBNZ imm19
                                        int32_t disp = static_cast<int32_t>(w << 8) >> 13;
                                        if (disp < 0 && static_cast<int64_t>(k) + disp >= 0) return true;
                                    } else if ((w & 0x7E000000u) == 0x36000000u) { // TBZ/TBNZ imm14
                                        int32_t disp = static_cast<int32_t>(w << 13) >> 18;
                                        if (disp < 0 && static_cast<int64_t>(k) + disp >= 0) return true;
                                    }
                                    if (byteSize >= 256u && ((w & 0x1E000000u) == 0x0E000000u || (w & 0x1E000000u) == 0x1E000000u)) {
                                        if (++simdCnt >= 16u) return true;
                                    }
                                }
                                return false;
                            };
                            size_t totalEntries = 0;
                            size_t nKernels = 0;
                            size_t pageCount = 0;
                            {
                                std::lock_guard<std::mutex> mlk(lib->mountCacheMu);
                                if (lib->cachedMountPacked.empty()) {
                                    lib->cachedMountPacked.reserve(lib->meta.funcs.size());
                                    size_t kCnt = 0;
                                    for (size_t i = 0; i < lib->meta.funcs.size(); ++i) {
                                        const auto& fe = lib->meta.funcs[i];
                                        if (fe.byteSize < 64u && fe.chunkId != 0u) continue;
                                        uint16_t cid = static_cast<uint16_t>(fe.chunkId & 0x7FFFu);
                                        if (isComputeKernel(fe.relOff, fe.byteSize)) {
                                            cid |= 0x8000u;
                                            ++kCnt;
                                        }
                                        HybridAotMountEntry ent{};
                                        ent.rel_off = fe.relOff;
                                        ent.chunk_id = cid;
                                        ent.table_idx = static_cast<uint16_t>(fe.tableIdx);
                                        uint64_t packed = 0;
                                        std::memcpy(&packed, &ent, sizeof(packed));
                                        lib->cachedMountPacked.push_back(packed);
                                    }
                                    if (lib->cachedMountPacked.size() > 1u) {
                                        std::sort(lib->cachedMountPacked.begin(), lib->cachedMountPacked.end(),
                                                  [](uint64_t a, uint64_t b) {
                                                      return static_cast<uint32_t>(a) < static_cast<uint32_t>(b);
                                                  });
                                    }
                                    lib->cachedMountKernels = kCnt;
                                }
                                totalEntries = lib->cachedMountPacked.size();
                                nKernels = lib->cachedMountKernels;
                                const size_t maxEntries = kHybridRpcScratchCap / sizeof(HybridAotMountEntry);
                                pageCount = std::min<size_t>(maxEntries, totalEntries);
                                if (pageCount > 0u) {
                                    std::memcpy(const_cast<uint8_t*>(engine.mem0Bytes()) + kHybridRpcScratchOff,
                                                lib->cachedMountPacked.data(),
                                                pageCount * sizeof(HybridAotMountEntry));
                                }
                            }
                            hdr->args[0] = lib->libId;
                            hdr->args[1] = pageCount;
                            hdr->args[2] = totalEntries;
                            hdr->args[3] = exactSoBase;
                            hdr->cache_hit = 1u;
                            hdr->status = kHybridStOk;
                            // Proactively share-bind this session's 4 GiB memfd and pre-deserialize Hot-Chunk 0
                            // across ALL 4 FORT Worker Isolates in parallel (~150ms cold start to full speed!)
                            broadcastPrebindAndPreload(sess, lib, 0u);
                            // Also proactively pre-queue top historical hot chunks (.hotprof) onto their owning sharded workers
                            // so mega-games warm up startup + scene-load code immediately in background!
                            size_t profPreloaded = 0u;
                            if (lib->meta.chunks.size() > 1u && !cfg.wasmCacheDir.empty()) {
                                auto hotRels = aot_detail::loadHotProfile(cfg.wasmCacheDir, sha);
                                if (!hotRels.empty()) {
                                    std::lock_guard<std::mutex> mlk(lib->mountCacheMu);
                                    std::unordered_set<uint32_t> seenChunks;
                                    seenChunks.insert(0u);
                                    for (uint32_t rel : hotRels) {
                                        if (profPreloaded >= 32u) break;
                                        auto it = std::lower_bound(
                                            lib->cachedMountPacked.begin(), lib->cachedMountPacked.end(), rel,
                                            [](uint64_t packed, uint32_t r) {
                                                return static_cast<uint32_t>(packed) < r;
                                            });
                                        if (it != lib->cachedMountPacked.end() && static_cast<uint32_t>(*it) == rel) {
                                            HybridAotMountEntry ent{};
                                            std::memcpy(&ent, &(*it), sizeof(ent));
                                            uint32_t cid = static_cast<uint32_t>(ent.chunk_id & 0x7FFFu);
                                            if (cid > 0u && cid < lib->meta.chunks.size() && seenChunks.insert(cid).second) {
                                                uint32_t ownerW = (activeWorkerCount > 1u && lib->meta.chunks.size() > 8u)
                                                    ? (cid % activeWorkerCount)
                                                    : 0u;
                                                WorkItem wi{};
                                                wi.kind = WorkKind::kPrebindAndPreload;
                                                wi.session = sess;
                                                wi.preloadLib = lib;
                                                wi.preloadChunkId = cid;
                                                enqueueWorkDirect(ownerW, std::move(wi));
                                                ++profPreloaded;
                                            }
                                        }
                                    }
                                }
                            }
                            HJ_LOGW("AOT MOUNT HIT libId=%{public}u funcs=%{public}zu/%{public}zu kernels=%{public}zu chunks=%{public}zu sha=%{public}.16s (4-worker Hot-Chunk 0 + %{public}zu prof chunks queued)",
                                    lib->libId, totalEntries, lib->meta.funcs.size(), nKernels, lib->meta.chunks.size(), sha.c_str(), profPreloaded);
                        } else {
                            bool diskPlaintextMatched = false;
                            if (hdr->code_len > 0 && hdr->code_len < 256u) {
                                const char* s = reinterpret_cast<const char*>(engine.mem0Bytes() + kHybridRpcCodeBufOff);
                                std::string missPath(s, strnlen(s, hdr->code_len));
                                if (missPath.find("/data/app/") != std::string::npos ||
                                    aot_detail::endsWithCaseInsensitive(missPath, ".odex") ||
                                    segLen >= 256u * 1024u) {
                                    HJ_LOGW("AOT MOUNT MISS path=%{public}s segLen=%{public}zu sha=%{public}.16s allowSnap=%{public}d",
                                            missPath.c_str(), segLen, sha.c_str(), allowSnapshot ? 1 : 0);
                                }
                                // Timing C (On-demand hot-library persistence):
                                // When a running app loads an uncached third-party ARM64 .so from /data/app/,
                                // verify in ~20us whether the disk ELF matches live code (plaintext vs packed):
                                // - Plaintext on disk: queue full disk ELF with .eh_frame/.plt and skip redundant Timing B .snap!
                                // - Packed/encrypted on disk: let Timing B capture the decrypted live SVSNAP02 snapshot.
                                if (fortOk && !cfg.androidDataDir.empty() &&
                                    missPath.rfind("/data/app/", 0) == 0 &&
                                    aot_detail::endsWithCaseInsensitive(missPath, ".so") &&
                                    !aot_detail::isForbiddenDexCodePath(missPath)) {
                                    std::string hostSoPath = cfg.androidDataDir + missPath.substr(5);
                                    struct stat hst{};
                                    if (stat(hostSoPath.c_str(), &hst) == 0 &&
                                        S_ISREG(hst.st_mode) && hst.st_size >= 4096) {
                                        // Quick ELF PT_LOAD(PF_X) head comparison (first 64 bytes of largest exec segment)
                                        int efd = open(hostSoPath.c_str(), O_RDONLY | O_CLOEXEC);
                                        if (efd >= 0) {
                                            Elf64_Ehdr eh{};
                                            if (pread(efd, &eh, sizeof(eh), 0) == static_cast<ssize_t>(sizeof(eh)) &&
                                                std::memcmp(eh.e_ident, ELFMAG, SELFMAG) == 0 &&
                                                eh.e_ident[EI_CLASS] == ELFCLASS64 &&
                                                eh.e_machine == EM_AARCH64 &&
                                                eh.e_phnum > 0 && eh.e_phnum <= 64u &&
                                                eh.e_phentsize == sizeof(Elf64_Phdr)) {
                                                std::vector<Elf64_Phdr> phs(eh.e_phnum);
                                                size_t phBytes = phs.size() * sizeof(Elf64_Phdr);
                                                if (pread(efd, phs.data(), phBytes, static_cast<off_t>(eh.e_phoff)) == static_cast<ssize_t>(phBytes)) {
                                                    uint64_t bestFilesz = 0;
                                                    uint64_t bestFileOff = 0;
                                                    for (const auto& ph : phs) {
                                                        if (ph.p_type == PT_LOAD && (ph.p_flags & PF_X) && ph.p_filesz > bestFilesz) {
                                                            bestFilesz = ph.p_filesz;
                                                            bestFileOff = ph.p_offset & ~0xFFFULL;
                                                        }
                                                    }
                                                    if (bestFilesz >= 64u && segLen >= 64u) {
                                                        uint8_t headBuf[64]{};
                                                        if (pread(efd, headBuf, 64, static_cast<off_t>(bestFileOff)) == 64 &&
                                                            std::memcmp(headBuf, segPtr, 64) == 0) {
                                                            diskPlaintextMatched = true;
                                                        }
                                                    }
                                                }
                                            }
                                            close(efd);
                                        }
                                        bool shouldAutoQueue = false;
                                        if (diskPlaintextMatched) {
                                            std::lock_guard<std::mutex> qlk(aotQueueMu);
                                            if (autoQueuedMissShas.size() < 512u &&
                                                autoQueuedMissShas.insert(sha).second) {
                                                shouldAutoQueue = true;
                                            }
                                        }
                                        if (shouldAutoQueue) {
                                            std::string pkg = "auto";
                                            size_t pos = 10; // after "/data/app/"
                                            if (missPath.compare(pos, 2, "~~") == 0) {
                                                size_t sl = missPath.find('/', pos);
                                                if (sl != std::string::npos) pos = sl + 1;
                                            }
                                            size_t sl2 = missPath.find('/', pos);
                                            if (sl2 != std::string::npos && sl2 > pos) {
                                                pkg = extractPkgFromAppDirName(missPath.substr(pos, sl2 - pos));
                                            }
                                            enqueueAotJobs({{false, false, pkg, hostSoPath}});
                                            HJ_LOGW("Timing C: Auto-queued plaintext hot lib %{public}s (%{public}s) for full ELF .wcache",
                                                    aot_detail::baseNameOf(hostSoPath).c_str(), pkg.c_str());
                                        }
                                    }
                                }
                            } else if (segLen >= 256u * 1024u) {
                                HJ_LOGW("AOT MOUNT MISS path=<anon> segLen=%{public}zu sha=%{public}.16s allowSnap=%{public}d",
                                        segLen, sha.c_str(), allowSnapshot ? 1 : 0);
                            }
                            // Timing B: Capture decrypted plaintext snapshot + in-memory .eh_frame for packed .so!
                            if (allowSnapshot && !diskPlaintextMatched && !cfg.aotSnapshotDir.empty() && segLen >= 16384u) {
                                std::string libName = "decrypted.so";
                                if (hdr->code_len > 0 && hdr->code_len < 256u) {
                                    const char* s = reinterpret_cast<const char*>(engine.mem0Bytes() + kHybridRpcCodeBufOff);
                                    libName.assign(s, strnlen(s, hdr->code_len));
                                }
                                if (!aot_detail::isForbiddenDexCodePath(libName)) {
                                    uint32_t execRelLo = (rLo >= soBase && (rLo - soBase) < 0x100000000ULL)
                                                             ? static_cast<uint32_t>(rLo - soBase) : 0u;
                                    size_t dumpLen = std::min<size_t>(segLen, aot_detail::kMaxSnapshotCodeBytes);
                                    std::vector<std::pair<uint32_t, uint32_t>> ehFuncRanges;
                                    // Parse live in-memory ELF header + PT_GNU_EH_FRAME (.eh_frame_hdr + .eh_frame)
                                    // right from mem0 so virtual methods / delegates are 100% captured!
                                    if (soBase >= aBase && soBase <= rLo && (rHi - aBase) <= engine.mem0Length()) {
                                        const uint8_t* elfMem = engine.mem0Bytes() + (soBase - aBase);
                                        size_t maxMemSpan = engine.mem0Length() - static_cast<size_t>(soBase - aBase);
                                        size_t elfSpan = std::min<size_t>(maxMemSpan, std::max<size_t>(static_cast<size_t>(rHi - soBase), 4u * 1024u * 1024u));
                                        (void)arm64_jit::extractInMemoryElfFuncRanges(
                                            elfMem, elfSpan, execRelLo,
                                            static_cast<uint32_t>(execRelLo + dumpLen), ehFuncRanges);
                                    }
                                    std::string snapPath;
                                    if (aot_detail::saveDecryptedSnapshot(
                                            cfg.aotSnapshotDir, aot_detail::baseNameOf(libName),
                                            sha, execRelLo, segPtr, dumpLen, ehFuncRanges, snapPath)) {
                                        stats->aotSnapshotsSaved.fetch_add(1u, std::memory_order_relaxed);
                                        uint32_t curPending = stats->aotQueuePending.load(std::memory_order_relaxed);
                                        if (curPending < 4u) {
                                            HJ_LOGW("Timing B: Saved SVSNAP02 %{public}s (%{public}zu KiB, ehFuncs=%{public}zu) -> queuing PIC AOT",
                                                    snapPath.c_str(), dumpLen / 1024u, ehFuncRanges.size());
                                            enqueueAotJobs({{true, false, "snapshot", snapPath}});
                                        } else {
                                            HJ_LOGW("Timing B: Saved SVSNAP02 %{public}s (%{public}zu KiB, ehFuncs=%{public}zu) (deferred; trigger via svbox_aot_ctl compile-snapshots)",
                                                    snapPath.c_str(), dumpLen / 1024u, ehFuncRanges.size());
                                        }
                                    }
                                }
                            }
                            hdr->status = kHybridStUnsupported;
                        }
                    }
                }
#else
                hdr->status = kHybridStFortDisabled;
#endif
                break;
            }

            case kHybridCmdExecAotFunc: {
#if SVBOX_HYBRID_HAS_JSVM
                if (!engine.fortReady()) {
                    hdr->status = kHybridStFortDisabled;
                } else if (!engine.bindSession(sess)) {
                    hdr->status = kHybridStError;
                } else {
                    uint32_t libId = hdr->sym_id;
                    uint32_t chunkId = static_cast<uint32_t>(hdr->func_hash >> 32);
                    uint32_t tableIdx = static_cast<uint32_t>(hdr->func_hash & 0xFFFFFFFFULL);
                    bool cacheHit = false;
                    uint64_t loadNs = 0, crossCalls = 0;
                    uint32_t st = engine.execAotCore(
                        libId, chunkId, tableIdx, hdr->func_pc, hdr->range_lo,
                        hdr->arena_guest_base, hdr->regs, nullptr, nullptr, aotReg,
                        cacheHit, loadNs, crossCalls);
                    hdr->cache_hit = cacheHit ? 1u : 0u;
                    hdr->status = st;
                    uint64_t dt = nowNs() - t0;
                    hdr->exec_ns = dt;
                    if (loadNs > 0) stats->aotLoadNs.fetch_add(loadNs, std::memory_order_relaxed);
                    if (crossCalls > 0) stats->aotCrossChunkCalls.fetch_add(crossCalls, std::memory_order_relaxed);
                    if (st == kHybridStOk || st == kHybridStNativeCall) {
                        stats->aotCalls.fetch_add(1, std::memory_order_relaxed);
                        stats->aotExecNs.fetch_add(dt, std::memory_order_relaxed);
                        if (cacheHit) stats->aotCacheHits.fetch_add(1, std::memory_order_relaxed);
                    }
                }
#else
                hdr->status = kHybridStFortDisabled;
#endif
                break;
            }

            default:
                hdr->status = kHybridStUnsupported;
                break;
        }

        __atomic_store_n(&hdr->resp_seq, item.reqSeq, __ATOMIC_RELEASE);
        futexWakeOne(&hdr->resp_seq);
    };

    // Spawn additional concurrent FORT OH_JSVM execution workers (Workers 1..kExecWorkerCount-1)
    std::vector<std::thread> extraWorkers;
#if SVBOX_HYBRID_HAS_JSVM
    if (fortOk) {
        for (uint32_t wid = 1u; wid < kExecWorkerCount; ++wid) {
            extraWorkers.emplace_back([&, wid]() {
                (void)setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(__NR_gettid)), -8);
                JsvmFortEngine workerEngine;
                std::string wDetail;
                if (!workerEngine.init(cfg, wDetail, false)) {
                    HJ_LOGW("Worker %{public}u JSVM init failed: %{public}s", wid, wDetail.c_str());
                    return;
                }
                workerEngine.setWorkerShard(wid, activeWorkerCount);
                auto& wq = workerQueues[wid];
                while (true) {
                    // Brief user-space spin on worker queue for sub-us SPSC wakeups
                    for (int sp = 0; sp < 4096 && wq.pending.load(std::memory_order_acquire) == 0u; ++sp) {
                        cpuYield();
                    }
                    WorkItem item;
                    bool gotItem = false;
                    {
                        std::unique_lock<std::mutex> qlk(wq.mu);
                        const bool canPreloadNow = workerEngine.hasPendingChunkLoads() &&
                                                   (activePreloadWorkers.load(std::memory_order_acquire) == 0u);
                        if (wq.q.empty() && !canPreloadNow) {
                            wq.cv.wait_for(qlk, std::chrono::milliseconds(100), [&]() {
                                return !wq.q.empty() || stats->stopFlag.load(std::memory_order_acquire);
                            });
                        }
                        if (!wq.q.empty()) {
                            item = std::move(wq.q.front());
                            wq.q.pop_front();
                            wq.active.store(1u, std::memory_order_release);
                            wq.pending.fetch_sub(1u, std::memory_order_relaxed);
                            gotItem = true;
                        }
                    }
                    if (!gotItem) {
                        if (workerEngine.hasPendingChunkLoads() && wq.pending.load(std::memory_order_acquire) == 0u) {
                            uint32_t expected = 0u;
                            if (activePreloadWorkers.compare_exchange_strong(expected, 1u, std::memory_order_acq_rel)) {
                                wq.busyPreload.store(1u, std::memory_order_release);
                                uint64_t lns = 0;
                                if (workerEngine.preloadOnePendingChunk(lns) && lns > 0) {
                                    stats->aotLoadNs.fetch_add(lns, std::memory_order_relaxed);
                                }
                                wq.busyPreload.store(0u, std::memory_order_release);
                                activePreloadWorkers.store(0u, std::memory_order_release);
                                continue;
                            }
                        }
                        workerEngine.detachIfClosed();
                        if (stats->stopFlag.load(std::memory_order_acquire)) break;
                        continue;
                    }
                    const bool isPreload = (item.kind == WorkKind::kPrebindAndPreload);
                    if (isPreload) wq.busyPreload.store(1u, std::memory_order_release);
                    processWorkItem(workerEngine, item);
                    if (isPreload) wq.busyPreload.store(0u, std::memory_order_release);
                    wq.active.store(0u, std::memory_order_release);
                }
            });
        }
    }
#endif

    // Accept thread receives new guest sessions + spawns low-latency spin-futex SPSC waiter per guest
    std::vector<std::thread> waiters;
    std::mutex waitersMu;
    std::atomic<uint32_t> nextAffinity{0};

    std::thread acceptThread([&]() {
        while (!stats->stopFlag.load(std::memory_order_acquire)) {
            struct pollfd pfd{};
            pfd.fd = listenFd;
            pfd.events = POLLIN;
            int pr = poll(&pfd, 1, 200);
            if (pr <= 0) continue;
            int cfd = accept4(listenFd, nullptr, nullptr, SOCK_CLOEXEC);
            if (cfd < 0) continue;

            HybridRpcHello hello{};
            struct iovec iov = { &hello, sizeof(hello) };
            alignas(struct cmsghdr) char cbuf[CMSG_SPACE(sizeof(int))]{};
            struct msghdr msg{};
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            msg.msg_control = cbuf;
            msg.msg_controllen = sizeof(cbuf);

            ssize_t nr = recvmsg(cfd, &msg, 0);
            int memfd = -1;
            if (nr == static_cast<ssize_t>(sizeof(hello)) &&
                hello.magic == kHybridRpcMagic &&
                hello.version == kHybridRpcVersion) {
                for (struct cmsghdr* cm = CMSG_FIRSTHDR(&msg); cm != nullptr; cm = CMSG_NXTHDR(&msg, cm)) {
                    if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS &&
                        cm->cmsg_len >= CMSG_LEN(sizeof(int))) {
                        std::memcpy(&memfd, CMSG_DATA(cm), sizeof(int));
                        break;
                    }
                }
            }
            if (memfd < 0 || hello.arena_bytes < kHybridRpcArenaDataOff) {
                if (memfd >= 0) close(memfd);
                close(cfd);
                continue;
            }

            const bool spscCapable = (hello.arena_bytes >= kHybridRpcCtrlMapBytes);
            const size_t ctrlMapSz = spscCapable ? kHybridRpcCtrlMapBytes : 4096u;
            void* ctrlMap = mmap(nullptr, ctrlMapSz, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
            if (ctrlMap == MAP_FAILED) {
                close(memfd);
                close(cfd);
                continue;
            }

            uint8_t* ctrlBytes = static_cast<uint8_t*>(ctrlMap);
            HybridSpscDoorbell* doorbell = nullptr;
            uint32_t slotCount = 0u;
            if (spscCapable) {
                doorbell = reinterpret_cast<HybridSpscDoorbell*>(ctrlBytes + kHybridRpcSpscDoorbellOff);
                std::memset(doorbell, 0, sizeof(HybridSpscDoorbell));
                std::memset(ctrlBytes + kHybridRpcSpscSlotsOff, 0,
                            static_cast<size_t>(kHybridRpcSpscSlotCount) * kHybridRpcSpscSlotStride);
                std::memset(ctrlBytes + kHybridRpcSpscAuxOff, 0,
                            static_cast<size_t>(kHybridRpcSpscSlotCount) * kHybridRpcSpscAuxStride);
                slotCount = kHybridRpcSpscSlotCount;
                doorbell->slot_count = slotCount;
            }
            const uint32_t initHdrSeq = __atomic_load_n(
                &reinterpret_cast<HybridRpcHeader*>(ctrlBytes)->req_seq, __ATOMIC_ACQUIRE);

            HybridRpcHelloReply reply{};
            reply.magic = kHybridRpcMagic;
            reply.version = kHybridRpcVersion;
            reply.fort_ready = stats->fortAvailable.load(std::memory_order_acquire);
            reply.l2b_ready = stats->l2bReady.load(std::memory_order_acquire);
            reply.spsc_slots_off = spscCapable ? kHybridRpcSpscSlotsOff : 0u;
            reply.spsc_slot_count = slotCount;
            if (send(cfd, &reply, sizeof(reply), MSG_NOSIGNAL) != static_cast<ssize_t>(sizeof(reply))) {
                munmap(ctrlMap, ctrlMapSz);
                close(memfd);
                close(cfd);
                continue;
            }

            auto sess = std::make_shared<GuestSession>();
            sess->sockFd = cfd;
            sess->memfd = memfd;
            sess->arenaBytes = hello.arena_bytes;
            sess->arenaGuestBase = hello.arena_guest_base;
            sess->pid = hello.pid;
            sess->affinityWorker = nextAffinity.fetch_add(1u, std::memory_order_relaxed) % activeWorkerCount;
            sess->ctrlBase = ctrlBytes;
            sess->ctrlLen = ctrlMapSz;
            sess->hdr = reinterpret_cast<HybridRpcHeader*>(ctrlBytes);
            sess->doorbell = doorbell;
            sess->spscSlotCount = slotCount;
            stats->sessionsConnected.fetch_add(1, std::memory_order_relaxed);
            // Share-bind foreground 4 GiB app memfd across all 4 FORT Worker Isolates upfront
            // so multi-threaded Unity/game workloads execute Wasm on all 4 cores with 0 serial bind stall!
            if (hello.arena_bytes >= (1ULL << 30)) {
                broadcastPrebindAndPreload(sess, nullptr, 0u);
            }

            std::lock_guard<std::mutex> wlk(waitersMu);
            waiters.emplace_back([sess, initHdrSeq, stats, fortOk, activeWorkerCount, &workerQueues,
                                  &aotPaused, &enqueueWork, &enqueueWorkDirect, &hotProfiler, &cfg,
                                  &compileReg, &compileMu, &compileCv, &compileQueue]() {
                uint32_t lastSeq = initHdrSeq;
                uint32_t slotLastSeq[kHybridRpcSpscSlotCount]{};
                while (!stats->stopFlag.load(std::memory_order_acquire)) {
                    bool didWork = false;

                    // 1. Check lock-free per-thread SPSC doorbell (spin-hot fast path)
                    if (sess->doorbell) {
                        uint32_t pmask = __atomic_load_n(&sess->doorbell->pending_mask, __ATOMIC_ACQUIRE);
                        if (pmask != 0u) {
                            uint32_t claimed = __atomic_exchange_n(&sess->doorbell->pending_mask, 0u, __ATOMIC_ACQ_REL);
                            uint32_t slotsMask = claimed & ~kHybridDoorbellLegacyBit;
                            while (slotsMask != 0u) {
                                uint32_t s = static_cast<uint32_t>(__builtin_ctz(slotsMask));
                                slotsMask &= (slotsMask - 1u);
                                HybridSpscSlot* sl = sess->spscSlot(s);
                                if (!sl) continue;
                                uint32_t sSeq = __atomic_load_n(&sl->req_seq, __ATOMIC_ACQUIRE);
                                if (sSeq == slotLastSeq[s]) continue;
                                slotLastSeq[s] = sSeq;
                                didWork = true;
                                if (sl->cmd == kHybridCmdPing) {
                                    // Direct inline reply for sub-us SPSC ping latency verification
                                    sl->ret_val = 0x53505343ULL;
                                    sl->status = kHybridStOk;
                                    stats->spscCalls.fetch_add(1, std::memory_order_relaxed);
                                    stats->spscSpinHits.fetch_add(1, std::memory_order_relaxed);
                                    __atomic_store_n(&sl->resp_seq, sSeq, __ATOMIC_RELEASE);
                                    __atomic_fetch_add(&sl->wake_seq, 1u, __ATOMIC_ACQ_REL);
                                    if (__atomic_load_n(&sl->guest_sleeping, __ATOMIC_ACQUIRE) != 0u) {
                                        futexWakeOne(&sl->wake_seq);
                                    }
                                    continue;
                                }
                                if (sl->cmd == kHybridCmdExecAotFunc && aotPaused.load(std::memory_order_acquire) != 0u) {
                                    sl->status = kHybridStPending;
                                    stats->spscCalls.fetch_add(1, std::memory_order_relaxed);
                                    __atomic_store_n(&sl->resp_seq, sSeq, __ATOMIC_RELEASE);
                                    __atomic_fetch_add(&sl->wake_seq, 1u, __ATOMIC_ACQ_REL);
                                    if (__atomic_load_n(&sl->guest_sleeping, __ATOMIC_ACQUIRE) != 0u) {
                                        futexWakeOne(&sl->wake_seq);
                                    }
                                    continue;
                                }
                                if (sl->cmd == kHybridCmdExecAotFunc && activeWorkerCount > 1u) {
                                    uint32_t chunkId = static_cast<uint32_t>(sl->func_hash >> 32);
                                    if (chunkId > 0u) {
                                        uint32_t ownerW = chunkId % activeWorkerCount;
                                        if (workerQueues[ownerW].busyPreload.load(std::memory_order_acquire) != 0u) {
                                            // Zero-stall fast path: owner worker is deserializing a .wcache chunk;
                                            // reply kHybridStPending inline in <1us so UnityMain runs MT-SB immediately!
                                            sl->status = kHybridStPending;
                                            stats->spscCalls.fetch_add(1, std::memory_order_relaxed);
                                            __atomic_store_n(&sl->resp_seq, sSeq, __ATOMIC_RELEASE);
                                            __atomic_fetch_add(&sl->wake_seq, 1u, __ATOMIC_ACQ_REL);
                                            if (__atomic_load_n(&sl->guest_sleeping, __ATOMIC_ACQUIRE) != 0u) {
                                                futexWakeOne(&sl->wake_seq);
                                            }
                                            continue;
                                        }
                                        enqueueWorkDirect(ownerW, WorkItem{WorkKind::kRpc, sess, sSeq, static_cast<int32_t>(s), nullptr, 0u});
                                        continue;
                                    }
                                }
                                enqueueWork(sess->affinityWorker + s, WorkItem{WorkKind::kRpc, sess, sSeq, static_cast<int32_t>(s), nullptr, 0u});
                            }
                        }
                    }

                    // 2. Check legacy HybridRpcHeader (async compile submit/poll & fallback)
                    uint32_t curSeq = __atomic_load_n(&sess->hdr->req_seq, __ATOMIC_ACQUIRE);
                    if (curSeq != lastSeq) {
                        lastSeq = curSeq;
                        didWork = true;
                        HybridRpcHeader* hdr = sess->hdr;
                        if (hdr->cmd == kHybridCmdAsyncCompileL3) {
                            // Fast-path non-blocking async submit/poll (<5us, zero worker queue wait!)
                            if (hdr->interp_calls_delta > 0) {
                                stats->l3InterpCalls.fetch_add(hdr->interp_calls_delta, std::memory_order_relaxed);
                                hdr->interp_calls_delta = 0;
                            }
                            if (!fortOk) {
                                hdr->status = kHybridStFortDisabled;
                            } else {
                                uint32_t stOut = kHybridStPending;
                                bool enqueue = false;
                                {
                                    std::lock_guard<std::mutex> rlk(compileReg.mu);
                                    auto it = compileReg.entries.find(hdr->func_hash);
                                    if (it != compileReg.entries.end()) {
                                        if (it->second.state == L3CompileState::kReady) {
                                            stOut = kHybridStOk;
                                            hdr->args[0] = it->second.spEscapes ? 1ULL : 0ULL;
                                            if (hdr->code_len > 0) {
                                                stats->l3CacheHits.fetch_add(1, std::memory_order_relaxed);
                                            }
                                        }
                                        else if (it->second.state == L3CompileState::kUnsupported) stOut = kHybridStUnsupported;
                                        else stOut = kHybridStPending;
                                    } else if (hdr->code_len >= 4u && hdr->code_len <= kHybridRpcCodeBufCap) {
                                        compileReg.entries[hdr->func_hash].state = L3CompileState::kCompiling;
                                        enqueue = true;
                                        stOut = kHybridStPending;
                                    } else {
                                        stOut = kHybridStUnsupported;
                                    }
                                }
                                if (enqueue) {
                                    CompileTask task;
                                    task.funcPc = hdr->func_pc;
                                    task.funcHash = hdr->func_hash;
                                    task.winLo = (hdr->args[0] >= 0x10000ULL && hdr->args[0] <= hdr->func_pc &&
                                                  (hdr->func_pc - hdr->args[0]) < hdr->code_len)
                                        ? (hdr->args[0] & ~4095ULL)
                                        : (hdr->func_pc & ~4095ULL);
                                    task.entryLen = static_cast<uint32_t>(hdr->args[1]);
                                    task.code.resize(hdr->code_len);
                                    ssize_t pr = pread(sess->memfd, task.code.data(), hdr->code_len, kHybridRpcCodeBufOff);
                                    if (pr == static_cast<ssize_t>(hdr->code_len)) {
                                        {
                                            std::lock_guard<std::mutex> clk(compileMu);
                                            compileQueue.push_back(std::move(task));
                                        }
                                        stats->l3AsyncSubmits.fetch_add(1, std::memory_order_relaxed);
                                        compileCv.notify_one();
                                    } else {
                                        std::lock_guard<std::mutex> rlk(compileReg.mu);
                                        compileReg.entries[hdr->func_hash].state = L3CompileState::kUnsupported;
                                        stOut = kHybridStUnsupported;
                                    }
                                }
                                hdr->status = stOut;
                            }
                            __atomic_store_n(&hdr->resp_seq, curSeq, __ATOMIC_RELEASE);
                            futexWakeOne(&hdr->resp_seq);
                            continue;
                        }
                        enqueueWork(sess->affinityWorker, WorkItem{WorkKind::kRpc, sess, curSeq, -1, nullptr, 0u});
                    }

                    if (didWork) {
                        // Hot burst: spin 1024 yield iterations to catch follow-up SPSC calls without futex sleep!
                        bool woke = false;
                        for (int sp = 0; sp < 1024; ++sp) {
                            if ((sess->doorbell && __atomic_load_n(&sess->doorbell->pending_mask, __ATOMIC_ACQUIRE) != 0u) ||
                                __atomic_load_n(&sess->hdr->req_seq, __ATOMIC_ACQUIRE) != lastSeq) {
                                woke = true;
                                break;
                            }
                            cpuYield();
                        }
                        if (woke) continue;
                    }

                    // Check if guest closed its RPC socket (exited)
                    struct pollfd sp{};
                    sp.fd = sess->sockFd;
                    sp.events = POLLIN | POLLHUP | POLLERR;
                    int sr = poll(&sp, 1, 0);
                    if (sr > 0 && (sp.revents & (POLLHUP | POLLERR | POLLIN))) {
                        char tmp = 0;
                        if (recv(sess->sockFd, &tmp, 1, MSG_PEEK | MSG_DONTWAIT) <= 0) {
                            break;
                        }
                    }

                    if (sess->doorbell) {
                        __atomic_store_n(&sess->doorbell->host_sleeping, 1u, __ATOMIC_RELEASE);
                        if (__atomic_load_n(&sess->doorbell->pending_mask, __ATOMIC_ACQUIRE) == 0u &&
                            __atomic_load_n(&sess->hdr->req_seq, __ATOMIC_ACQUIRE) == lastSeq) {
                            (void)futexWaitTimeout(&sess->doorbell->pending_mask, 0u, 50);
                        }
                        __atomic_store_n(&sess->doorbell->host_sleeping, 0u, __ATOMIC_RELEASE);
                    } else {
                        (void)futexWaitTimeout(&sess->hdr->req_seq, lastSeq, 100);
                    }
                }
                sess->closed.store(true, std::memory_order_release);
                hotProfiler.flushAll(cfg.wasmCacheDir);
            });
        }
        notifyAllWorkers();
        compileCv.notify_all();
    });

    // Primary Worker 0 also tails exec_deny.log & fault.log for Hilog telemetry during idle periods
    size_t denyLogPrintedOff = 0;
    uint32_t denyLogPrintedLines = 0;
    size_t faultLogPrintedOff = 0;
    uint32_t faultLogPrintedLines = 0;
    std::string faultLogPath;
    if (!cfg.execDenyLogPath.empty()) {
        auto sl = cfg.execDenyLogPath.find_last_of('/');
        if (sl != std::string::npos) {
            faultLogPath = cfg.execDenyLogPath.substr(0, sl + 1) + "fault.log";
        }
    }
    (void)setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(__NR_gettid)), -8);
    uint64_t lastStatHash = 0;
    auto lastStatLogTs = std::chrono::steady_clock::now();
    auto& primaryQ = workerQueues[0];
    while (true) {
        for (int sp = 0; sp < 512 && primaryQ.pending.load(std::memory_order_acquire) == 0u; ++sp) {
            cpuYield();
        }
        WorkItem item;
        bool gotPrimary = false;
        {
            std::unique_lock<std::mutex> qlk(primaryQ.mu);
            bool hasPendingChunks = false;
#if SVBOX_HYBRID_HAS_JSVM
            hasPendingChunks = primaryEngine.hasPendingChunkLoads() &&
                               (activePreloadWorkers.load(std::memory_order_acquire) == 0u);
#endif
            if (primaryQ.q.empty() && !hasPendingChunks) {
                primaryQ.cv.wait_for(qlk, std::chrono::milliseconds(100), [&]() {
                    return !primaryQ.q.empty() || stats->stopFlag.load(std::memory_order_acquire);
                });
            }
            if (!primaryQ.q.empty()) {
                item = std::move(primaryQ.q.front());
                primaryQ.q.pop_front();
                primaryQ.active.store(1u, std::memory_order_release);
                primaryQ.pending.fetch_sub(1u, std::memory_order_relaxed);
                gotPrimary = true;
            }
        }
        if (!gotPrimary) {
#if SVBOX_HYBRID_HAS_JSVM
            if (primaryEngine.hasPendingChunkLoads() && primaryQ.pending.load(std::memory_order_acquire) == 0u) {
                uint32_t expected = 0u;
                if (activePreloadWorkers.compare_exchange_strong(expected, 1u, std::memory_order_acq_rel)) {
                    primaryQ.busyPreload.store(1u, std::memory_order_release);
                    uint64_t lns = 0;
                    if (primaryEngine.preloadOnePendingChunk(lns) && lns > 0) {
                        stats->aotLoadNs.fetch_add(lns, std::memory_order_relaxed);
                    }
                    primaryQ.busyPreload.store(0u, std::memory_order_release);
                    activePreloadWorkers.store(0u, std::memory_order_release);
                }
            } else {
                primaryEngine.detachIfClosed();
            }
#endif
            auto nowTs = std::chrono::steady_clock::now();
                if (nowTs - lastStatLogTs >= std::chrono::seconds(2)) {
                    uint64_t sSess = stats->sessionsConnected.load(std::memory_order_relaxed);
                    uint64_t sL2b  = stats->l2bCalls.load(std::memory_order_relaxed);
                    uint64_t sSub  = stats->l3AsyncSubmits.load(std::memory_order_relaxed);
                    uint64_t sComp = stats->l3CompiledFuncs.load(std::memory_order_relaxed);
                    uint64_t sCall = stats->l3DbtCalls.load(std::memory_order_relaxed);
                    uint64_t sHit  = stats->l3CacheHits.load(std::memory_order_relaxed);
                    uint64_t sInt  = stats->l3InterpCalls.load(std::memory_order_relaxed);
                    uint64_t sSpsc = stats->spscCalls.load(std::memory_order_relaxed);
                    uint64_t sAotM = stats->aotMountedLibs.load(std::memory_order_relaxed);
                    uint64_t sAotC = stats->aotCompiledLibs.load(std::memory_order_relaxed);
                    uint64_t sAotCall = stats->aotCalls.load(std::memory_order_relaxed);
                    uint64_t sAotHit  = stats->aotCacheHits.load(std::memory_order_relaxed);
                    uint64_t sLoadMs  = stats->aotLoadNs.load(std::memory_order_relaxed) / 1'000'000ULL;
                    uint64_t h = sSess ^ (sL2b << 7) ^ (sSub << 13) ^ (sComp << 19) ^
                                 (sCall << 25) ^ (sHit << 31) ^ (sInt << 3) ^ (sSpsc << 11) ^
                                 (sAotM << 17) ^ (sAotC << 23) ^ (sAotCall << 29) ^ (sAotHit << 5) ^ (sLoadMs << 9);
                    if (h != lastStatHash) {
                        lastStatHash = h;
                        lastStatLogTs = nowTs;
                        HJ_LOGW("Stats: sess=%{public}llu l2b=%{public}llu l3Sub=%{public}llu "
                                "l3Comp=%{public}llu l3Calls=%{public}llu l3Hit=%{public}llu "
                                "aotMnt=%{public}llu aotComp=%{public}llu aotCalls=%{public}llu aotHit=%{public}llu "
                                "loadMs=%{public}llu spsc=%{public}llu sharedMem0=%{public}u interp=%{public}llu",
                                static_cast<unsigned long long>(sSess),
                                static_cast<unsigned long long>(sL2b),
                                static_cast<unsigned long long>(sSub),
                                static_cast<unsigned long long>(sComp),
                                static_cast<unsigned long long>(sCall),
                                static_cast<unsigned long long>(sHit),
                                static_cast<unsigned long long>(sAotM),
                                static_cast<unsigned long long>(sAotC),
                                static_cast<unsigned long long>(sAotCall),
                                static_cast<unsigned long long>(sAotHit),
                                static_cast<unsigned long long>(sLoadMs),
                                static_cast<unsigned long long>(sSpsc),
                                mem0SharedOk ? 1u : 0u,
                                static_cast<unsigned long long>(sInt));
                    }
                }
                if (!cfg.execDenyLogPath.empty() && denyLogPrintedLines < 600) {
                    std::ifstream df(cfg.execDenyLogPath, std::ios::binary);
                    if (df.is_open()) {
                        df.seekg(static_cast<std::streamoff>(denyLogPrintedOff));
                        std::string dl;
                        while (denyLogPrintedLines < 600 && std::getline(df, dl)) {
                            denyLogPrintedOff += dl.size() + (df.eof() ? 0u : 1u);
                            if (!dl.empty() && dl.back() == '\r') dl.pop_back();
                            if (!dl.empty()) {
                                HJ_LOGW("Event: %{public}s", dl.c_str());
                                ++denyLogPrintedLines;
                            }
                        }
                    }
                }
                if (!faultLogPath.empty() && faultLogPrintedLines < 300) {
                    std::ifstream ff(faultLogPath, std::ios::binary);
                    if (ff.is_open()) {
                        ff.seekg(static_cast<std::streamoff>(faultLogPrintedOff));
                        std::string fl;
                        while (faultLogPrintedLines < 300 && std::getline(ff, fl)) {
                            faultLogPrintedOff += fl.size() + (ff.eof() ? 0u : 1u);
                            if (!fl.empty() && fl.back() == '\r') fl.pop_back();
                            if (!fl.empty()) {
                                HJ_LOGW("Fault: %{public}s", fl.c_str());
                                ++faultLogPrintedLines;
                            }
                        }
                    }
                }
                if (stats->stopFlag.load(std::memory_order_acquire)) break;
                continue;
            }
#if SVBOX_HYBRID_HAS_JSVM
        {
            const bool isPreload = (item.kind == WorkKind::kPrebindAndPreload);
            if (isPreload) primaryQ.busyPreload.store(1u, std::memory_order_release);
            processWorkItem(primaryEngine, item);
            if (isPreload) primaryQ.busyPreload.store(0u, std::memory_order_release);
            primaryQ.active.store(0u, std::memory_order_release);
        }
#else
        processWorkItem(item);
        primaryQ.active.store(0u, std::memory_order_release);
#endif
    }

    notifyAllWorkers();
    compileCv.notify_all();
    aotQueueCv.notify_all();
    for (auto& t : extraWorkers) {
        if (t.joinable()) t.join();
    }
    if (asyncCompilerThread.joinable()) asyncCompilerThread.join();
    if (aotWorkerThread.joinable()) aotWorkerThread.join();
    if (aotCtlThread.joinable()) aotCtlThread.join();
    if (acceptThread.joinable()) acceptThread.join();
    {
        std::lock_guard<std::mutex> wlk(waitersMu);
        for (auto& t : waiters) {
            if (t.joinable()) t.join();
        }
    }
    close(listenFd);
}

} // namespace svbox_hybrid
