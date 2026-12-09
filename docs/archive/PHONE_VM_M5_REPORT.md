# SVBox Phone-VM M5 实测完成报告（Multi-Block Tier 2 Wasm DBT + WasmCache + Host GPU/Vulkan/GLES + SurfaceFlinger/BootAnimation + Zygote64）

> **日期**：2026-12-03（HarmonyOS PC `HAD-W32` / API 26 / `aarch64` / Maleoon 916 实机验证）  
> **状态**：**M5 全部完成（CLI 7/7 PASS + 本机 FORT-ACL HAP Tier 2 5/5 PASS + M1–M4 全量回归 0 失败）**  
> **安全边界**：`phone-vm` 零宿主 `PROT_EXEC`、`rootfs14/` 零改动、PC 主线零回归、守护进程 CLI 独立编译保持完好。

---

## 1. M5 核心交付清单

### 1.1 Tier 2 多基本块 / 函数级 Wasm DBT 与持久化磁盘 `WasmCache`
- **新增**：
  - `phone-vm/include/phone_vm/wasm_cache.h` / `phone-vm/src/wasm_cache.cpp`：`WasmDiskCache` 原子落盘缓存（`.tmp.<pid>` + `rename()`，32 字节校验头 `"PVMWC01\0"` + FNV-1a64 Wasm hash + payload hash 防损毁）。
  - `phone-vm/tests/m5_wasm_bench.c` / `phone-vm/tests/m5_wasm_bench_bytes.h`：多基本块 CFG 压测 ELF（`fib24` 递归 + `branchMix` 分支链 + `insertionSort` 嵌套内存循环 + 40 次 `svcLoop` + LCG）。
- **升级**：
  - `phone-vm/src/tier2_wasm_dbt.cpp`：
    - CFG Region 发现（单 Region 最多 48 个基本块、跨度 ±64 KiB），每个基本块编译为独立 Wasm 函数放入 `table 0 (funcref)`，由 `"exec"(entryIdx, budget)` 入口调度。
    - **`return_call_indirect` (`0x13`) 零栈增长跨块链式跳转**（同时保留热自循环原生 Wasm `loop`/`br_if` 快路径）。
    - **纯 `i32` ABI 的内联宿主回调**：`env.svc`、`env.memLoad`、`env.memStore` 通过 Memory 1 寄存器/暂存区（偏移 `896..951`）交换 64-bit 参数，零 BigInt 开销。
    - **TBI0 去标签（`& 0x00FFFFFFFFFFFFFFULL`）+ 动态 `fast_mem_limit` + HighRegion 回退**：Wasm 字节码与 Guest 内存窗口大小解耦，实现跨进程运行 100% `WasmDiskCache` 命中率。
    - **指令集大幅扩展**：`ADR/ADRP`、`MOVZ/MOVN/MOVK`、`ADD/SUB/ADC/SBC`（Imm/Reg/Ext + 标志）、`AND/ORR/EOR`（含 `invRm` + 移位）、`UBFM/SBFM/BFM/EXTR`、`MADD/MSUB/SMADDL/SMSUBL/UMADDL/UMSUBL`、`UDIV/SDIV`、`LSLV/LSRV/ASRV/RORV`、`CLZ`、`CSEL/CSINC/CSINV/CSNEG`、`CCMP/CCMN`、完整 `LDR/STR`（1/2/4/8B 有无符号/预后变址/字面量）与 `LDP/STP`、`LDAR/STLR`、`MRS TPIDR_EL0/CNTFRQ_EL0/DCZID_EL0`、`B/BL/B.cond/CBZ/CBNZ/TBZ/TBNZ/BR/BLR/RET/SVC`。
    - 完整接入 `OH_JSVM_CreateWasmCache` 导出与 `OH_JSVM_CompileWasmModule(cacheData, cacheLen, &cacheRejected)` 热加载。

### 1.2 宿主 GPU / Vulkan / GLES HLE 桥接与只读 VFS Overlay
- **新增**：
  - `phone-vm/include/phone_vm/gpu_bridge.h` / `phone-vm/src/gpu_bridge.cpp`：`HostGpuBridge` 通过 `dlopen()` 动态加载 `libgfxstream_host.so`（支持 `kVulkan` / `kGles` / `kSwiftShader`、窗口绑定与帧统计）。
- **升级**：
  - `phone-vm/include/phone_vm/android_bridge.h` / `phone-vm/src/android_bridge.cpp`：支持 `ipcDir`、只读 `gpuGuestLibDir`（自动将 `gpu/build_guest/out/lib64/{,egl,hw}/*.so` 映射到虚拟 `/vendor/lib64/`，零修改 `rootfs14/`）与 `writeApexInfoListXml()`。
  - `phone-vm/src/guest_vfs.cpp`：`getdents64Fd` 合并 `extraBinds` 直接子项、`fcntlFd` 透传 `F_ADD_SEALS`/`F_GET_SEALS`、补充 `/proc/sys/kernel/random/{boot_id,uuid}`、`/proc/sys/kernel/pid_max`、`/proc/self/task/<tid>/*`、`/proc/self/stat` 字段 28 (`startstack`) 与完整 Android 14 `system`/`art`/`com_android_art`/`com_android_i18n`/`com_android_conscrypt` 虚拟 `ld.config.txt`。
  - `phone-vm/src/arm64_fp_simd.cpp`：补齐 `SurfaceFlinger` RenderEngine 所需 ASIMD 浮点/矢量指令（标量三源 `FABD/FMULX/FCMEQ/GE/GT/FACGE/GT/FRECPS/RSQRTS`、标量二元 `SCVTF/UCVTF/FCVT*S/U/FCM* #0.0/ABS/NEG/CM* #0`、矢量 `FCM* #0.0`、`FRINT*`、`FCVT*S/U`、`SHLL/SHLL2`）。

### 1.3 `Zygote64`（`app_process64`）完整 Android 14 运行环境
- `GuestSpace` 支持保留非固定高地址提示（`boot.art` @ `0x6f433000`）及 `< 4 GiB` 稀疏 `HighRegion` 分配（ART 64-bit 压缩堆 `low_4gb`）。
- `GuestSyscallRouter` 补齐 `membarrier (283)`、`writev` 面向 `SOCK_DGRAM` 的原子合并（`liblog` `/dev/socket/logdw` 完整日志可用）与 `exit_group` / 主线程 fault 时全量唤醒/安全回收工作线程。

---

## 2. 本机 HAP Tier 2 Wasm JIT + `WasmCache` 实测数据（`HAD-W32`, FORT ACL）

在 HarmonyOS PC 本机安装携带 `ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY` ACL 的签名 HAP（通过 `hda install --acl ... --target 127.0.0.1:<port>`）并自动执行全部 M1 + M5 探针（`hilog` tag `SvboxM5` / `SvboxProbe`）：

| 探针 ID | 状态 | 耗时 (ms) | 吞吐 (MIPS) | 相对 T3 加速 | 关键遥测 |
|---|---:|---:|---:|---:|---|
| `M1_ELF_TIER3_ZEROJIT` | **PASS** | 55.72 | 147.0 | 1.00× | `8,191,452 insns`, `2,048,180 blks`, `25 svcs` |
| `M1_ELF_TIER2_WASMJIT` | **PASS** | 34.40 | 238.1 | **1.62×** | `regions=2`, `blks=60`, `hops=37,055`, `svcs=17`, `match=YES` |
| `M5_MULTIBLOCK_TIER3` | **PASS** | 72.80 | 129.5 | 1.00× | `9,424,689 insns`, `2,469,949 blks`, `92 svcs` |
| `M5_MULTIBLOCK_TIER2_COLD` | **PASS** | 69.69 | 135.2 | **1.04×** | `reg=6`, `blk=69`, `hops=892,243`, `svcCb=88`, `wasmExecBlks=2,469,917 (99.999%)`, **`saved=62,544B (6 files)`**, `match=YES` |
| `M5_MULTIBLOCK_TIER2_WARM` | **PASS** | **38.49** | **244.9** | **1.89×** | **`cacheHits=6, misses=0 (100% 命中)`**, `hops=892,243`, `svcCb=88`, 冷→热耗时下降 **44.8%**（`69.69ms → 38.49ms`）, `match=YES` |

---

## 3. M5 CLI 端到端与 M1–M4 全量回归结果

### 3.1 `test_m5_runner.signed`（7/7 PASS, `fails=0`）
| 测试项 | 状态 | 实测结果 |
|---|---:|---|
| `M5_WASM_CACHE_UNIT` | **PASS** | 原子写入、读取、hash 校验与篡改拒绝全部通过 |
| `M5_GPU_HOST_INIT` | **PASS** | `init=1 mode=2(Vulkan) vk=1`, `renderer="Android Emulator OpenGL ES Translator (Maleoon 916)"`, `OpenGL ES 3.0 (OpenGL ES 3.2 B312)` |
| `M5_GPU_GUEST_GLES_E2E` | **PASS** | `577.40 ms` / `17.56M insns`: 未修改 `libEGL_emulation.so` + `libGLESv2_emulation.so` + `gralloc.ranchu.so` + `hwcomposer.ranchu.so`，`ReadPixels=(64,128,191,255)` + `gralloc alloc(64x64 RGBA8888)` + `presentDisplay rc=0` |
| `M5_GPU_GUEST_VULKAN_E2E` | **PASS** | `517.79 ms` / `14.16M insns`: 未修改 `vulkan.ranchu.so` + `libvulkan_enc.so` 枚举 `Maleoon 916 (Vulkan 1.2.309)`，`vkCmdCopyBuffer` GPU 回读 `0xcafebabe 0x12345678` |
| `M5_SURFACEFLINGER_HALS_GFX` | **PASS** | `alive(sm=1 hwsm=1 hidl=1 gralloc=1 hwc=1 sf=1)`, `Service SurfaceFlinger: found`, Maleoon 916 编译 64 个 GLES3 RenderEngine shader，分配双 720×1280 framebuffer，点亮 Display 0 (120Hz) |
| `M5_BOOTANIMATION_GPU_FRAMES` | **PASS** | 未修改 Android 14 `/system/bin/bootanimation` → `SurfaceFlinger` → `HWC2` → 宿主 GPU 成功上帧（`framesPosted=1 channels=6 procs=2`） |
| `M5_ZYGOTE64_FULL_ENV` | **PASS** | 未修改 `/system/bin/app_process64` 映射 `boot.art` @ `0x6f433000`，初始化 `CollectorTypeCC` GC，加载 `libicu_jni.so` / `icu_tzdata.dat` / `icudt72l.dat`，15 秒稳定存活无崩溃 |

### 3.2 M1–M4 回归 + 构建与安全审计
- **M1 (`test_m1_runner.signed`)**：`m1_guest_elf` (`54.50 ms`, exit=0) + `m5_wasm_bench` (`67.73 ms`, exit=0) — **PASS**
- **M2 (`test_m2_runner.signed`)**：3/3 PASS (`fails=0`) — `toybox uname` / `toybox ls` / `sh`
- **M3 (`test_m3_runner.signed`)**：3/3 PASS (`fails=0`) — Atomics/FP/SIMD/多线程 Futex/软件 SIGSEGV + 2/3 级管道
- **M4 (`test_m4_runner.signed`)**：6/6 PASS (`fails=0`) — `propd` + 3× `binderd` + `servicemanager` + `netd` + `service list` (12 services)
- **独立守护进程 CLI 编译**：`svbox_binderd.c`、`svbox_propd.c`、`svbox_netd.c` 不带 `-DSVBOX_DAEMON_LIB` 独立编译通过（`STANDALONE_DAEMONS_BUILD=OK`）
- **HAP 完整构建**：`phone-probe`（已恢复 `org.svbox.phoneprobe`）`hvigorw assembleHap` 构建成功（9.05 s）
- **安全与目录审计**：`phone-vm/src` & `phone-vm/include` 零宿主 `PROT_EXEC`；`rootfs14/` 零改动；`/storage/Users/currentUser/Workspace/svbox` 零代码改动；`/tmp/phone_vm_m*` 已清理。

---

## 4. M6 交接清单（手机完整桌面 / 双 HAP 打包与真机验证）

1. **XComponent / `OHNativeWindow` 画面直通**：将 `HostGpuBridge::setWindow()` 绑定到主 HAP 的 `XComponent` Surface，实现 `SurfaceFlinger` → Maleoon 916 → 手机屏幕实时上屏与触控输入事件回注。
2. **Tier 2 全进程接入与 `system_server` 启动**：在 HAP 内以 Tier 2 Wasm JIT + 持久化 `WasmCache` 驱动 `Zygote64` 派生 `system_server` 及 Android Launcher，并按需补充剩余高频 FP/SIMD/Atomics 到 Wasm emitter。
3. **双 HAP 发布与真机验证**：按 `PHONE_VM_M2_M4_PLAN.md` §5 打包双 HAP（`phone-vm` 核心库无缝合入主 HAP 或手机专版 HAP），在 HUAWEI Mate X8 手机上完成端到端启动、帧率与交互验收。
