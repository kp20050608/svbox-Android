# SVBox 移动端执行引擎重构设计方案：Tiered Hybrid Linker + 预签名汇编块库 + 异步 JSVM Wasm JIT

> **文档状态**：正式架构设计（取代早期 `PHONE_THREE_TIER_DESIGN` / `PHONE_VM_M*` 等全系统模拟器阶段方案）  
> **创建日期**：2026-12-07  
> **适用范围**：`svbox-Android`（HarmonyOS 手机 0-WCM 商用版 / FORT 版）与后续 `svboxl`（HarmonyOS Linux 容器）  
> **合规红线**：零宿主 `ALLOW_WRITABLE_CODE_MEMORY`（WCM）、零 `HNP`、零本地自签名绕过、商用手机包 `minAPI=23`、`svbox` 底座保持 100% 通用 POSIX（`0` Android/HarmonyOS 耦合）、`rootfs14/` 只读 0 修改。

---

## 1. 背景与问题定性

在完成 Tier 1S（官方签名 HSP 原生 1.0×）与初版 `hybrid_jit`（P0-1 + P0-2 + P1-1）后，我们在同台 `HAD-W32` 上拿到了清晰的性能基线与 14 个真实 APK（372 个 `.so`、1,130.3 MB）的静态特征实测数据：

1. **已签名部分已是 1.0× 原生**：Android 14 系统底座、ART `Nterp`（Java/Kotlin 字节码）、SurfaceFlinger、GLES/Vulkan 全链路均为 1.0× 原生速度（`svbox_bench_guest` 同源算力与 PC 100% 持平）。
2. **第三方未签名 `.so` 存在两大生态事实（实测 14 APK / 372 `.so`）**：
   - **`98.1%` 的库已 Strip 掉 `.symtab`**（占总字节 `93.4%`），且 **`79.3%` 的代码体积属于“仅依赖系统库”的静态自包含黑盒大 `.so`**（如 Unity `libil2cpp.so` 452 MB、Go `libclash.so` 70.5 MB、Rust `librust_*.so` 14.3 MB、Flutter `libapp.so` 15.7 MB 导出函数 `exp=0`）；
   - **`97.3%` 的库完整保留了 `.eh_frame`**（362/372），即使无函数名也能精确恢复函数边界 `[start, end]`；
   - **Top 192 个参数化 2–3 指令预签名块**对真实商业 `.text` 的静态指令覆盖率高达：**`libil2cpp.so` 79.3%**、**`libkntr.so` 89.4%**、**`libijkffmpeg.so` 70.6%**。
3. **当前实现的性能瓶颈与真实差距**：
   - PC 原生 1.0×：B 站冷启 `1.73s`、炉石 `Fully drawn +3.38s`；
   - 当前 0-WCM `hybrid_jit`：B 站 `5.54s`、炉石过暴雪 Logo `55s`（换算至手机 SoC 约 `110–150s`，远不达预期）；
   - 根因：① 仍依赖 `SIGSEGV` 捕获入向调用与部分出向调用（内核态仍占 `172–276% sys`）；② C++ computed-goto 解释器每条指令均访存 `reg[]` 且逐指令 `BR`，吞吐受限于 ~400 MIPS；③ 当前跨进程 `OH_JSVM` 无法直访 Guest 64 位堆/栈，导致真实 App 上 FORT JIT 利用率为 **`0%`**。

---

## 2. 项目现状与技术债审计（先清淤，再重构）

历经「整机 `phone-vm` 模拟器 → Tier 1S 签名 HSP → 初版 `hybrid_jit` + P0-1/P0-2」多轮探索，当前仓库确实积累了明显的结构性混乱，必须在动新架构之前集中收口：

### 2.1 现有混乱点盘点

| 编号 | 混乱域 | 现状与具体证据 | 处置方案（Phase 0 清理） |
| --- | --- | --- | --- |
| **D1** | **已废弃整机模拟器 `phone-vm/` 仍静态链入 `libentry.so`** | `phone-vm/src/` 共 **21,320 行**，其中 **12,500+ 行**（`syscall_router.cpp` 3,431 行、`guest_vfs.cpp` 2,357 行、`guest_space.cpp` 2,085 行、`tier3_musttail.cpp` 1,699 行、`android_bridge.cpp` 939 行、`phone_vm.cpp` 644 行、`elf_loader.cpp` 428 行、`host_daemons.cpp` 208 行、`gpu_bridge.cpp` 175 行）已彻底不再走主路径，却仍参与编译并膨胀 `libentry.so` 体积 | 抽离保留 4 个高价值纯算法模块至独立目录 `arm64_jit_core/`（`arm64_fp_simd.cpp`、`arm64_decoder.cpp`、`wasm_cache.cpp`、`tier2_wasm_dbt.cpp`），从 `CMakeLists.txt` 解绑整机模拟器死代码并归档/删除 |
| **D2** | **三套 ARM64 解释器 + 两套 Wasm 编译器并存** | 同时存在 `tier3_musttail.cpp`、`svbox_hybrid_bridge.cpp::stepArm64Insn`、`svbox_hybrid_ir_exec.inc` 三套解释器；以及 `hybrid_jit_server.cpp` 玩具版 Wasm 生成器与 `tier2_wasm_dbt.cpp` 完整版两套编译器 | 彻底废弃 `tier3_musttail.cpp` 与玩具版 Wasm 生成器；新架构统一为「**手写 ARM64 汇编核 + 预签名块库（T0）** + **`arm64_fp_simd.cpp` 稀有指令兜底** + **基于 `arm64_jit_core` 的单一后台 Wasm 编译器（T1/T2）**」 |
| **D3** | **单文件大泥球 + `.inc` 文本拼接** | `svbox_hybrid_bridge.cpp`（2,302 行）+ `svbox_hybrid_fast.inc`（1,482 行）+ `svbox_hybrid_ir_exec.inc`（1,134 行）挤在 1 个 4,918 行匿名命名空间翻译单元里，后续叠加 Linker 与汇编块库将完全不可维护 | 拆分为清晰的模块化子目录 `hap/entry/src/main/cpp/hybrid_runtime/`（见第 5 节目录结构），彻底消除 `.inc` 拼接 |
| **D4** | **废弃模式枚举与桥接胶水残留** | `phone_vm_bridge.h/.cpp`（753 行）、`daemon_manager.cpp`、`EntryAbility.ets`、`InstanceModel.ets` 中残留 `tier2_wasm_jit` / `tier2_wasm_nocache` / `tier3_zero_jit` / `ShouldUsePhoneVm()` / `PhoneVmRuntimeContext` 等过时概念 | 收敛为干净的二元模式：`native`（纯原生，0 JIT）与 `hybrid_jit`（Tiered Hybrid Linker + 预签名块库 + 异步 JSVM）；`phone_vm_bridge` 精简为纯硬件能力探测器 `exec_tier_probe.cpp`（<150 行） |
| **D5** | **L2-A 签名池混入带私有依赖的 AOSP 系统库** | `stage-signed-hsp.py` 中 `libpng`/`libjpeg`/`liblz4`/`libsqlite`/`libopus`/`libvpx`/`libyuv`/`libft2` 均来自 `/system/lib64/`，实测其 `DT_NEEDED` 依赖私有 `libc++.so`，在 Android 14 `classloader-namespace` 下存在加载失败风险；且缺失最高频的 NDK `libc++_shared.so`（`std::__ndk1`） | AOSP 直引 L2-A 仅保留 `DT_NEEDED ⊆ public.libraries.txt` 的 100% 安全库（`libz`/`liblzma`/`libexpat`/`libpcre2`/`libicu*`）；第三方 NDK 预编译库池（`libc++_shared.so` 等）独立成 `third_party_signed_libs/` 按纯净 NDK ABI 管理 |
| **D6** | **根目录/文档/脚本杂物堆积** | 根目录散落临时测试 APK（`CoolApk-*.apk`、`cpuinfo_*.apk`）、早期探针工程 `phone-probe/`、UI 参考目录 `mumu/`、重叠脚本 `build-phone-hap.py` / `sign-probe-release.py`；`docs/` 含 6 份互相冲突的历史阶段方案 | 清理根目录测试 APK 与过期脚本；历史阶段方案归档至 `docs/archive/`，`docs/` 仅保留现行权威文档（本设计文档、`HARMONYOS_HYBRID_NATIVE_WASM_PLAYBOOK.md`、`EXPERIENCE_LOG.md`、`DEPLOY_AND_TEST_REFERENCE.md`） |

> **正面资产（无需重写，直接复用）**：
> - **`svbox` 仓库非常干净**：保持 100% 通用 POSIX（`0` Android/HarmonyOS 耦合），其 `--ro-file-map`（整文件 + 切片）、`payload_stack` 64 KiB 独立栈、`AsyncSigGuard`、实机验证的 Boehm GC `SIGPWR` 栈溢出保护均为高可靠通用底座；
> - **`arm64_fp_simd.cpp`（2,666 行）**：已经过 BoringSSL、Unity、FFmpeg/dav1d 实机验证，直接作为稀有 SIMD/Crypto 指令精确兜底；
> - **`GfxstreamBridge` / `android14_core.hsp` / `phoneLocal` 0-WCM 本机测试体系**：全部保持零回归直接复用。

---

## 3. 新架构全景设计：Tiered Hybrid Linker + 预签名块库 + 异步 JSVM

### 3.1 总体分层架构

```mermaid
flowchart TD
    APP["Android App 进程 (ARM64, 0-WCM)"] --> ART["已签名系统底座 1.0x 原生 (libart Nterp / libc / GLES / Vulkan / L1-L2A)"]
    APP --> HLD["Tiered Hybrid Linker (libsvbox_hybrid_ld.so, 预签名)"]

    HLD -->|"已签名 .so"| BIONIC["透传原生 Bionic linker64 (1.0x 原生)"]
    HLD -->|"未签名 .so (98% Strip / 79% 静态自包含)"| RWLOAD["纯 RW 数据装载至共享内存区 (0 code_protect)"]

    RWLOAD --> RELOC["精确重定位打标 (外部符号 100% 已知, 出向 0 SIGSEGV)"]
    RWLOAD --> TRAMP["静态预签名 Trampoline Pool (32K~64K 8B 汇编桩, 0 WCM)"]

    ART -->|"dlsym / JNI_OnLoad / RegisterNatives (99%)"| TRAMP
    ART -.->|"裸匿名函数指针如 libapp.so (1% 兜底)"| SEGV["轻量 SIGSEGV 入口兜底"]

    TRAMP --> DISPATCH{"函数级分级路由 (原子指针表)"}
    SEGV --> DISPATCH

    DISPATCH -->|"T0 冷/温路径 (0ms 延迟)"| ASM["预签名手写 ARM64 汇编高速核 (热寄存器钉死物理寄存器)"]
    ASM --> LA["Layer A: 256 个参数化 Micro-Trace 预签名块 (70%~89% 指令覆盖)"]
    ASM --> LB["Layer B: 40 个参数化整循环/运行时模板核 (循环内 0 BR = 0.8~1.0x 原生)"]
    ASM -->|"出向调 libc/GLES/libart"| NATIVE["零 SIGSEGV 原生直调 / 桥内 C 快路径"]
    ASM -->|"稀有 FP/SIMD/Atomics/SYS"| FALLBACK["arm64_fp_simd.cpp 精确兜底"]

    DISPATCH -->|"T1/T2 热点就绪 (原子热替换)"| WASM["后台异步 FORT OH_JSVM Wasm JIT (多 Isolate + 共享 memfd 窗)"]
    ASM -.->|"入口/回边热点计数 + .eh_frame 边界"| BGQ["异步编译队列 (永不阻塞主线程)"]
    BGQ --> JSVM["Host HybridJitServer (arm64_jit_core -> Wasm -> TurboFan)"]
    JSVM --> WCACHE["双阶段 WasmCache 磁盘持久化 (静态安装期 + 解密后明文哈希)"]
    WCACHE -->|"二次启动 6ms 反序列化命中"| DISPATCH
```

### 3.2 核心设计哲学（为什么彻底不同于之前）

1. **前台绝不等待编译**：无论首次冷启还是加壳解密，前台永远走 **预签名汇编高速核 + 两层预签名块库（T0）**，零停顿、零跨进程 IPC、零 4 GiB 寻址限制，且在 **0-ACL / 坚盾模式** 下同样可独立工作。
2. **用链接器知识消灭 `SIGSEGV`**：把「运行期靠硬件缺页猜意图」改为「装载期由混合 `ld` 掌握全部符号、重定位与 `.eh_frame` 边界」，同时斩断入向（`dlsym`/JNI）与出向（`.rela.plt`/`.rela.dyn`）99% 的 `SIGSEGV` 风暴。
3. **用实测二八定律榨干预签名机器码**：把 200–300 个参数化 Micro-Trace 块与 30–50 个整循环模板提前编译并官方签名进 `libsvbox_hybrid_bridge.so`（总代码体积 < 256 KiB，全驻 L1/L2 I-Cache），把未签名代码的基础执行速度先拉到原生 **25%–40%**（匹配内层紧循环直达 **80%–100%**）。
4. **FORT `OH_JSVM` 专注做“后台异步长尾热点加速 + 持久化预编译”**：只在后台把真正复杂、T0 块库吃不掉的大函数（如游戏主逻辑/物理/复杂渲染循环）异步编为 Wasm 并落盘 `WasmCache`，编好后原子切换蹦床指针，把上限进一步推到原生 **45%–60%**。

---

## 4. 五大核心子系统详细技术设计

### 4.1 子系统 1：Tiered Hybrid Linker（`hybrid_ld`）

#### 切入边界（与 Bionic `linker64` 和谐共存，不重写整个 `linker64`）
- **Hook 点**：通过 `svbox` 装载期或 `libdl.so` 导出符号桥接 `dlopen`、`android_dlopen_ext`、`dlsym`、`dlvsym`、`dladdr`、`dlclose`、`dl_iterate_phdr`（及 ART `RegisterNatives` 拦截）。
- **分流规则**：
  - 路径命中 `ro_file_map`（系统库 + L1/L2-A 签名池）→ 100% 透传原生 Bionic `linker64`；
  - 未签名第三方 `.so`（含 `*.apk!/lib/arm64-v8a/*.so` 切片）→ 交由 `hybrid_ld` 接管。

#### 纯 `RW` 装载与重定位精确打标
1. **内存装载**：解析 `Elf64_Phdr`，按 `PT_LOAD` 跨度预留连续虚拟地址（在开启阶段 4 共享窗时优先从 `shared_arena_fd` 分配），所有段均以 **`PROT_READ | PROT_WRITE`**（代码段映射完后可选降为 `PROT_READ` 供 1% 裸指针 `SIGSEGV` 兜底）装载：
   - 0 次触发鸿蒙内核 `code_protect`（彻底杜绝 30s 阻塞与 `-EPERM`）；
   - 加固壳原地解密（`mprotect(RWX)`）只需在 `svbox` 标记该段可写并在解密结束 `mprotect(RX)` 时触发 `invalidateIrPages()` + 更新明文页哈希，无缝衔接！
2. **依赖解析与重定位分类**：
   - 遍历 `DT_NEEDED`：已签名系统库递归调原生 `dlopen`，未签名依赖库递归调 `hybrid_ld_open`；
   - 解析 `.rela.dyn` / `.rela.plt` 时，**为每一个解析出的外部目标地址建立精确分类元数据表 `RelocTargetInfo`**：
     - `kRelocInBridgeLibc`：`memcpy`/`memmove`/`memset`/`memcmp`/`strlen`/`strcmp`/`bsearch` 等 18 个高频函数 → 汇编核直接内联/C 直执；
     - `kRelocNativeNoSpill`：`libm`/`libz`/`liblog`/`libGLES*`/`libEGL*`/`libvulkan`/`malloc`/`free`/`clock_gettime`/`pthread_mutex_unlock` 等 → 汇编核单指令切栈直调，**0 `SIGSEGV`**；
     - `kRelocNativeSpill`：`pthread_mutex_lock`/`pthread_cond_wait`/`libart` JNI/可能触发 Boehm GC 或回调的系统函数 → 溢出活跃寄存器至 Guest 栈后直调，**0 `SIGSEGV` 且 100% GC 安全**；
     - `kRelocUnsigned`：跨未签名 `.so` 调用（如 `libunity.so` → `libil2cpp.so`）→ 解释器内部直接跳转，**永不离开汇编核**；
     - `kRelocL2bWasm`：命中高价值源码 `.wasm` 导出（如 CRC32/XXH/LZ4/Zstd）→ 直走 L2-B。
   - **收益**：彻底淘汰当前的 `/proc/self/maps` 全表扫描猜库逻辑，出向调用覆盖率从“仅 libc + 几个 GLES 库”提升至 **100% 全部已签名系统库**！

#### 静态预签名 Trampoline Pool（零 WCM 消灭入向 `SIGSEGV`）
- 在预签名 `libsvbox_hybrid_bridge.so` 的 `.text` 中，由汇编宏在编译期生成 **`32,768` 个固定 8 字节入口桩**（总大小仅 **256 KiB**）：
  ```asm
  // Slot N (8 bytes, 100% pre-signed RX, zero WCM / zero anon PROT_EXEC)
  tramp_slot_N:
      movz x16, #N          // 4 bytes: slot index (0..32767)
      b    tramp_common     // 4 bytes: PC-relative branch (range ±128 MiB)
  ```
- 每个 Slot 对应元数据表 `g_tramp_meta[N]`（放在可写 `.bss`）：
  ```cpp
  struct TrampMeta {
      uint64_t guest_pc;       // 未签名目标 ARM64 地址
      void*    fast_target;    // 原子指针：默认指向 asm_interp_entry；后台 Wasm/Loop 就绪后原子热替换！
      uint32_t call_count;     // 0 开销函数级热点计数
      uint32_t eh_size;        // 来自 .eh_frame 的函数字节长度（供后台整函数编译）
  };
  ```
- **覆盖入口**：`dlsym()` 返回函数符号、`JNI_OnLoad`、Hook `JNINativeEnv->RegisterNatives` 注册的全部 `JNINativeMethod.fnPtr`、`.init_array` 构造函数、以及 `hybrid_ld` 写进已签名系统表/回调的导出函数指针，全部自动分发一个 Trampoline Slot！
- **1% 兜底**：针对 Flutter `libapp.so`（`exp=0`，通过数据符号 `_kDartIsolateSnapshotInstructions` 直接 `BLR` 跳入代码段）或匿名静态回调指针，保留现有的轻量化 `SIGSEGV` 捕获作为兜底入口——一旦捕获，直接进同一个汇编高速核，并可按需动态分配 Slot 缓存。
- **C++ 异常与回溯兼容**：`hybrid_ld` 将未签名 `.so` 的 `.eh_frame` 区间注入 `dl_iterate_phdr` hook 返回列表，保证 `libunwind` / C++ `try-catch` / `dladdr()` 100% 正常。

---

### 4.2 子系统 2：预签名手写 ARM64 汇编高速执行核（T0 引擎）

将当前 C++ `svbox_hybrid_ir_exec.inc` 重构为纯手写 ARM64 汇编核心（`asm_exec_core.S`），彻底压榨 ARM64 31 个物理寄存器的硬件红利：

#### 物理 ARM64 寄存器分配表（核心设计）

| 宿主物理寄存器 | 用途（汇编执行核运行期间常驻） | 说明 |
| --- | --- | --- |
| **`x0 – x7`** | **Guest `x0 – x7`（常驻物理寄存器！）** | 覆盖函数参数、返回值、绝大多数表达式临时值，**0 次内存读写** |
| **`x19`** | **`GuestCtx*` 基址**（存放 `x8..x30`、`v0..v31`、TLS/fault cursor） | 仅访问 `x8..x30` 时走单条 `ldr/str [x19, #off]`（全命中 L1） |
| **`x20`** | **`IrInsn*` 当前 IR 指令指针** | 每步 `add x20, x20, #16`（或融合块 `#32`） |
| **`x21`** | **64B 对齐 Handler 派发表基址** | `add x16, x21, x17, lsl #6; br x16`（固定步长，无需读偏移表！） |
| **`x22`** | **Guest `SP`（常驻物理寄存器！）** | 所有栈帧 `STP/LDP/LDR/STR [sp, #imm]` 直接用 `x22`，0 额外访存！ |
| **`x23`** | **Guest `LR (x30)`（常驻物理寄存器！）** | `BL`/`RET` 直接操作 `x23`，函数调用零内存读写！ |
| **`x24`** | **Guest `FP (x29)`（常驻物理寄存器！）** | 帧指针访问零内存读写！ |
| **`x25`** | **Guest `NZCV` 标志位** | 仅非融合分支才同步；融合块 `CMP+B.cc` 直接用硬件 `PSTATE`！ |
| **`x26`** | **当前 4 KiB 页基址 `pageBase`** | 同页跳转 `eor x16, tgt, x26; cmp x16, #4096` 2 条指令完成！ |
| **`x27`** | **当前页 IR 数组首址 `pageIr`** | 同页跳转直接 `add x20, x27, x16, lsl #2`！ |
| **`x28`** | **`IrFaultCursor*` 访存精确 PC 指针** | 访存指令前单条 `str x20, [x28]`，保证 NullRef/栈探测 100% 精确 PC |
| **`x8–x15, x16–x17`** | 汇编 Handler 自由临时寄存器（Scratch） | 不需要保存/恢复，全速做地址计算与 Superblock 内部流水 |
| **`x18`** | **绝不触碰**（保留为 Android ShadowCallStack 寄存器） | 编译/汇编严格 `-ffixed-x18` 保持与 Guest/宿主 ABI 一致 |

> **寄存器常驻带来的直接红利**：
> - 统计真实 ARM64 代码，**超过 68% 的操作数落在 `x0–x7`、`sp`、`x29`、`x30`**；
> - 将这 11 个热寄存器全部钉死在宿主物理寄存器里，配合 64 字节定长派发，单条普通指令的宿主执行数从 C++ 版的 10–16 条骤降至 **4–6 条**，单指令吞吐即翻倍至 **~900–1,200 MIPS**！
> - **Boehm GC 兼容性**：通过 `bind_live_cpu` 暴露 `GuestCtx*`；当出向调阻塞原生函数（`kRelocNativeSpill`）或收到 `SIGPWR` 时，只需把 `x0–x7`/`x22–x24` 一次性 `stp` 刷回 `GuestCtx` 与 Guest 栈，GC 扫描 100% 零漏标！

---

### 4.3 子系统 3：两层参数化预签名块库（Pre-Signed Superblock Library）

基于对 `libil2cpp.so`（79.3%）、`libkntr.so`（89.4%）、`libijkffmpeg.so`（70.6%）150 万条真实指令的实测统计，块库严格分层、按实测热点收敛体积（总代码 ≤ 192 KiB，确保不击穿 L2 I-Cache）：

#### Layer A：参数化 Micro-Trace 块（首批 Top 128 → 扩展至 256 个）
页解码器按贪心窗口（长度 4 → 3 → 2）对每页指令做一次轻量扫描，将匹配到的组合写入首槽位（**保留后续槽位原单指令 IR 完整不变**，确保任何跳入块中间的分支 100% 合法！）：

| 类别 | 典型融合块示例 | 核心收益 |
| --- | --- | --- |
| **零 `NZCV` 比较跳转组** | `CMP_I/R + B.cc`、`TST_I/R + B.eq/ne`、`SUBS_I + B.ne/gt`、`ADDS + B.cc` | 直接硬件 `cmp` + `b.cc`，**彻底消灭 `mrs nzcv` + 软件 `evalCond`** |
| **指针链 & 判空组**（Unity IL2CPP 头号热点） | `LDR + CBZ/CBNZ`、`LDR + LDR + CBZ/CBNZ`、`LDR + LDR + ADD/CMP`、`CBZ + LDR + LDR` | 消除中间寄存器回写，3 条指令压缩为 1 次 `BR` |
| **全局/元数据寻址组** | `ADRP + ADD`、`ADRP + LDR`、`ADRP + ADD + LDR`、`ADRP + LDR + MOV` | 预计算 64 位绝对地址，2–3 条指令变 1 条直接访存 |
| **调用序言/尾声/传参组**（B 站 `libkntr` 头号热点） | `SUB sp + STP x29,x30 + MOV x29,sp`、`STP×2/×3`、`LDP×2/×3 + ADD sp + RET`、`MOV+MOV+BL`、`ADD+MOV+BL` | 函数进出一次吞掉 3–6 条指令 |
| **连续访存与初始化组** | `STR+STR+STR`、`LDR+LDR+LDR`、`STR+VSTR+STR`、`MOVI+STR+STR` | 结构体清零/拷贝/对象初始化砍掉 66% 派发 |
| **FP/SIMD 连续算子组**（`libijkffmpeg` 占 `10.92%`！） | `VLDR + FMUL/FADD + VSTR`、`FMLA×2/×4`、`VADD/VSUB/VMUL` 连续 2–3 条向量算子 | 在硬件 `v0–v31` 上直接连跑，免去反复进出 `arm64_fp_simd.cpp` 存/取整个 512 字节 `v[]` 数组！ |

#### Layer B：参数化「整循环 / 运行时模板」预签名核（30–50 个，循环体 0 次 `BR` = `0.8×–1.0×` 原生）
页解码器检测同页向后跳转（`target < curPc`，循环体 3–12 条指令，无外部 `BL/SVC`）并做轻量模式匹配，命中则生成单条 `IR_LOOP_KERNEL`：
1. **流式加解密 / 拷贝 / 填充核**：字节/32位/64位 `XOR`/`ADD`/`SUB`/`ROR` 逐元素变换循环（专打《炉石传说》34.5 MB 网易壳，**8s → <0.1s**）、内联 `memcpy`/`memset`/`memcmp`/`strlen` 循环；
2. **数组扫描与累加核**：线性查找、整型/浮点累加、点积、简单哈希（FNV1a/DJB2/CRC 表查）、UTF-16↔UTF-8 编码转换；
3. **Unity / C++ 高频运行时微模板**：`NullCheck + VTable + BLR`、原子引用计数 `Inc/Dec`（`LDAXR/ADD/STLXR` 合并为单条硬件 `LDADDAL`）、4×4 矩阵乘向量 / `Vector3` / `Quaternion` NEON 模板。

> **正确性与异常安全铁律**：
> - 凡包含访存的 Layer A/B 块，在每次访存前按子步骤更新 `faultCur`（或精确记录子步偏移），遇到 `SIGSEGV`（如 Unity C# `NullReferenceException`）时回译为精确出错的 Guest 单指令 PC 与寄存器态；
> - `mprotect` / `munmap` / `IC IVAU` 继续精准失效对应 4 KiB IR 页，兼容任何自修改代码与动态卸载。

---

### 4.4 子系统 4：共享 `memfd` 窗 + 后台异步 FORT `OH_JSVM` Wasm JIT & `WasmCache`（T1/T2 引擎）

在阶段 1–3 已通过汇编核 + 预签名块库把冷启和常规速度推升至 **25%–40% 原生** 后，阶段 4 彻底打通原设计里空转的 FORT `OH_JSVM`（目标将重度游戏长尾大函数推至 **45%–60% 原生**）：

1. **Unified 4 GiB 稀疏 `memfd` 共享窗**：
   - 仅对 `hybrid_jit` 模式下的非系统第三方 App 进程（`setuid(app_uid)` 专有化后，零污染 `zygote64`/`system_server`），`svbox` 将匿名 `mmap`、线程栈及 `hybrid_ld` 装载的未签名 `.so` 段优先分配到一块 2~3.5 GiB 稀疏 `memfd`（零额外物理内存占用），经 `SCM_RIGHTS` 零拷贝映射为宿主机 `HybridJitServer` 的 `WebAssembly.Memory` (`mem0`)；
   - 极少数落在窗外的历史指针（fork 前旧主线程栈或系统全局区）走 `env.slow_load/store` 兜底（经 `process_vm_readv/writev` 或短暂退回汇编核）。
2. **多 Isolate Worker 池 + 复用 `arm64_jit_core`**：
   - 用 `arm64_jit_core`（从 `phone-vm/src/tier2_wasm_dbt.cpp` 抽离的完整 ARM64→Wasm32 编译器，支持 `LDP/STP`/`ADRP`/多基本块 CFG/跨块 `return_call_indirect`/FP/SIMD）替换掉 `hybrid_jit_server.cpp` 中 300 行玩具版；
   - `HybridJitServer` 维护 `N` 个（如 4 个）独立 `JSVM_Env` Isolate Worker，全部 `MAP_SHARED` 挂接同一块 `memfd` 物理页并共享磁盘 `WasmCache`，支持 Unity/B 站多线程并发执行 Wasm；
   - 循环回边内置原子 `pause_flag` 安全点：Guest 线程收到 Boehm GC `SIGPWR` 时立即置位，Wasm 微秒内刷回寄存器并让出。
3. **异步分层编译 + 双阶段 `WasmCache` 预编译**：
   - **T0 → T1（后台 Liftoff）→ T2（后台 TurboFan + 落盘）**：前台汇编核仅在 `TrampMeta.call_count` 越过阈值时向无锁环队列投递 `(so_hash, func_pc, eh_size)`，**绝不阻塞主线程**；编译就绪后原子写入 `TrampMeta.fast_target` 热切换；
   - **双阶段预编译**：
     - 未加壳 `.so`（`libunity.so`、`libijkffmpeg.so`、`libkntr.so`、`libflutter.so`）：APK 安装完成或空闲期按 `.eh_frame` 离线预编译热点分片落盘 `WasmCache`；
     - 加壳 `.so`（如网易壳 `libil2cpp.so`）：解密 `mprotect` 完成后按**明文代码页哈希**查询/异步生成 `WasmCache`，第二次启动 6 ms 毫秒级反序列化命中。

---

### 4.5 子系统 5：纯净 NDK 预编译开源库签名池（L1 / L2-A 补充）

- **修正此前隐患**：将 `stage-signed-hsp.py` 里基于 AOSP `/system/lib64/` 的 L2-A 列表收敛为仅含 100% 公共依赖库（`libz`/`liblzma`/`libexpat`/`libpcre2`/`libicu*`），消除 `classloader-namespace` 私链 `libc++.so` 风险；
- **建立独立纯净第三方预编译库池**（`third_party_signed_libs/`，总计 ≤ 12 MB）：
  - 收录主流 Android NDK r21 / r23 / r25 / r26 / r27 原版 `libc++_shared.so` 走 **L1 `#sha256:` 精确命中**（直接提速 B 站/游戏/几乎全部 C++ App，零 ABI 风险）；
  - 按需用 NDK 纯净编译仅依赖 `libc/libm/libdl` 的 `libpng`/`libjpeg-turbo`/`libwebp`/`libzstd`/`liblz4`/`libsqlite3` 纳入签名池，同时直接复用给未来 `svboxl`。

---

## 5. 模块化目录重构蓝图（彻底终结单文件泥球）

```text
svbox-Android/
├── arm64_jit_core/                  # [新增/抽离] 纯 ARM64 指令集与 Wasm 编译核心（从 phone-vm 抽离，0 整机模拟死代码）
│   ├── CMakeLists.txt
│   ├── include/arm64_jit_core/
│   │   ├── cpu_state.h              # 精简统一 Arm64CpuState
│   │   ├── arm64_decoder.h          # 完整 ARM64 解码器
│   │   ├── arm64_fp_simd.h          # FP/NEON/Crypto 精确执行器
│   │   ├── wasm_dbt_compiler.h      # 单一 ARM64 -> Wasm32 整函数编译器（原 tier2_wasm_dbt 核心）
│   │   └── wasm_cache.h             # 磁盘 WasmCache 持久化管理
│   └── src/
│       ├── arm64_decoder.cpp
│       ├── arm64_fp_simd.cpp
│       ├── wasm_dbt_compiler.cpp
│       └── wasm_cache.cpp
│
├── hap/entry/src/main/cpp/
│   ├── exec_tier_probe.{h,cpp}      # [精简替代 phone_vm_bridge.cpp] 仅保留 <150 行硬件能力探测 (native / hybrid_jit)
│   ├── hybrid_jit_server.{h,cpp}    # Host FORT OH_JSVM 多 Isolate Worker + 共享 memfd + WasmCache 管理
│   ├── hybrid_rpc_proto.h
│   └── hybrid_runtime/              # [新增模块化目录，拆分原 5000 行大单文件]
│       ├── bridge_entry.cpp         # _start_bridge 入口、ActiveCpuFrame、信号翻译与同步原语
│       ├── hybrid_linker.{h,cpp}    # Tiered Hybrid Linker (纯 RW 装载、重定位打标、.eh_frame 索引、dl_iterate_phdr)
│       ├── tramp_pool.S             # 32,768 个预签名 8 字节静态汇编蹦床桩
│       ├── native_call_tramp.S      # 零 SIGSEGV 出向快调蹦床 (NoSpill / Spill2)
│       ├── libc_fastpath.cpp        # 桥内高频 libc/bsearch C 直执
│       ├── ir_page_cache.{h,cpp}    # 4 KiB 4 路组相联 IR 页缓存 + Layer A/B 融合识别器
│       ├── asm_exec_core.S          # 预签名手写 ARM64 汇编高速执行核 (热寄存器钉死 + 64B 定长派发)
│       ├── superblocks_micro.S      # Layer A: Top 128~256 参数化 Micro-Trace 预签名汇编块
│       └── superblocks_loops.S      # Layer B: 30~50 参数化整循环 & 运行时模板预签名核
│
├── docs/
│   ├── TIERED_HYBRID_LINKER_DESIGN.md   # [本文档] 现行权威架构设计
│   ├── HARMONYOS_HYBRID_NATIVE_WASM_PLAYBOOK.md
│   ├── EXPERIENCE_LOG.md
│   ├── DEPLOY_AND_TEST_REFERENCE.md
│   └── archive/                     # [归档] 历史阶段方案 (PHONE_THREE_TIER / PHONE_VM_M2~M6 / PHONE_SIGNED_HSP)
└── (归档/移除旧 phone-vm 整机模拟死代码、phone-probe、根目录临时 APK 与冗余脚本)
```

---

## 6. 分阶段实施路线与量化验收指标

每一阶段均需在 `org.svbox.android.phonetest`（0-WCM + FORT）上跑通 `test_hybrid_jit_e2e.py`、哔哩哔哩、以及《炉石传说》实机对比，并用合规脚本验证 `svbox` 0 耦合、商用手机包 `ACL=0 / HNP=0 / API 23`：

| 阶段 | 核心交付 | 验收目标（`HAD-W32` 模拟手机 `org.svbox.android.phonetest`） |
| --- | --- | --- |
| **Phase 0：清淤与模块化重构** | 抽离 `arm64_jit_core/`、解绑 `phone-vm` 死代码、精简 `exec_tier_probe`、拆分 `hybrid_runtime/`、归档旧文档与杂物、清理 AOSP 私有依赖 L2-A | 编译通过、`libentry.so` 明显瘦身、全部 E2E 与 B 站/炉石零回归（基线保持 `5.5s` / `55s`） |
| **Phase 1：Tiered Hybrid Linker + 静态蹦床池** | `hybrid_linker`（未签名 `.so` 纯 `RW` 装载 + 重定位分类表 + `.eh_frame` 索引 + `dl_iterate_phdr`）+ `tramp_pool.S`（32K 静态蹦床接管 `dlsym`/`JNI_OnLoad`/`RegisterNatives`）+ 纯净 NDK `libc++_shared.so` L1 池 | 炉石内核态 `sys%` 由 `172–276%` 降至 `<30%`；炉石过 Logo **`55s → ~28–35s`**、B 站 **`5.5s → ~3.2–3.8s`**；0 崩溃、0 `SIGSEGV` 风暴 |
| **Phase 2：预签名 ARM64 汇编核 + Layer A 块库** | `asm_exec_core.S`（`x0–x7`/`sp`/`lr`/`fp` 钉死物理寄存器 + 64B 定长派发）+ `superblocks_micro.S`（首批 Top 128 参数化 Micro-Trace，含零 `NZCV` 分支、指针链、序言尾声、连续 FP/SIMD） | 单核解释吞吐 **`~400 → 1,200–1,800 MIPS`**；炉石 **`~15–22s`**、B 站 **`~2.0–2.6s`**（0-ACL/坚盾同样生效！） |
| **Phase 3：Layer B 整循环 & 运行时模板核** | `superblocks_loops.S` + 页解码器内层紧循环识别（加解密流、拷贝填充、扫描累加、哈希、UTF 转码、矩阵/Vector3 NEON、IL2CPP 虚表与原子计数） | 网易壳 34.5 MB 解密 **`8s → <0.3s`**；炉石首次冷启 **`~10–16s`**、B 站 **`~1.8–2.3s`** |
| **Phase 4：共享 `memfd` 窗 + 后台异步 JSVM Wasm JIT & `WasmCache`** | 第三方 App 4 GiB 稀疏共享 `memfd` 窗 + 多 Isolate Worker 池 + 接入 `arm64_jit_core::wasm_dbt_compiler` + 双阶段 `WasmCache` 预编译与蹦床原子热切换 | 重度 3D 游戏长尾热点全面吃上 TurboFan，炉石二次启动逼近 **`~8–12s`**、3D 场景逻辑帧率显著跃升，全程零主线程编译卡顿 |

---

## 7. 总结：为何这套方案是无 WCM 鸿蒙手机的最优解

- **对日常应用与中轻度游戏（B 站、酷安、TapTap、Flutter/Rust/Go/RN App）**：**Phase 1–3（0 FORT 依赖）** 即可把体验拉到接近原生可用区间（B 站冷启 ~2s，0 冷编译停顿，连坚盾模式都能跑）；
- **对重度 3D 闭源大作（《炉石传说》/ Unity `libil2cpp`）**：Phase 1–3 先把门槛从 55s 砍到 ~12–16s，再由 Phase 4 的后台异步 FORT JSVM Wasm JIT + `WasmCache` 接棒把持续算力拉升到原生 45%–60%；
- **对项目可维护性与未来 `svboxl`**：Phase 0 一次清掉 12,500+ 行整机模拟死代码与 5,000 行单文件泥球，新拆分出的 `arm64_jit_core/` + `hybrid_runtime/` 100% 脱离 Android 特化，未来做 Linux 容器版 `svboxl` 可原封不动直接复用。
