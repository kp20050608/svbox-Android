# SVBox 鸿蒙手机端三档统一架构设计方案

> **版本**：v1.0（已定稿，进入 M1 实施）  
> **日期**：2026-12-03  
> **前置实测依据**：[PHONE_ADAPTATION_PROBE_REPORT.md](./PHONE_ADAPTATION_PROBE_REPORT.md)（Mate X8 `debug_hap` + FORT ACL v1–v4 全量实测 + 四端 `normal_hap` 正式版 v6 实测）  
> **核心铁律**：
> 1. **0 修改 Android 容器**：`rootfs14/` 保持严格只读，不魔改 guest `bionic`/`linker64`/`init`/`system.img`；
> 2. **不影响 PC 主线**：`svbox` 保持通用 Linux 静态二进制（`ET_EXEC`），手机端虚拟化引擎作为独立模块落在 `svbox-Android/phone-vm/` 内，与 PC 版共享协议与容器层；
> 3. **一套代码、三档自动自适应 + 官方同 AppID 分端打包**：
>    - PC / 平板 HAP 携带 `ALLOW_WRITABLE_CODE_MEMORY` → **Tier 1 原生直跑**（`1.0x`）；
>    - 手机 HAP 携带 `ALLOW_EXECUTABLE_FORT_MEMORY`（主力）→ **Tier 2 JSVM Wasm JIT DBT**（实测 `1.26x` 耗时 / `~79%` 原生算力 + `WasmCache` `0.01ms` 热命中）；
>    - 手机无 FORT ACL / 坚盾守护模式（兜底）→ **Tier 3 Zero-JIT `musttail`**（实测 `666 Mops/s / 3.2x` 原生，比 jitless JSVM 快 `2.4x`），与 Tier 2 共用同一套 `GuestSpace + ARM64 Frontend + SyscallRouter`；
>    - 遵循官方 FAQ `faqs-access-control-24`，同一 AppID (`org.svbox.android`) 下打入分设备 HAP，应用市场自动按设备推送。
> 4. **全量动态代码拦截 + ART 静态化**：客机 `mmap/mprotect` 仅维护逻辑 `guest_prot (R/W/X)`（宿主永不申请 `PROT_EXEC`），`IC IVAU` / 代码页写追踪自动失效翻译缓存；通过 `propd` 引导 ART 使用 `dex2oat` AOT 将 90%+ Java/Kotlin 转为静态 `.oat`，叠加 HLE 宿主机原生库直通。

---

## 1. 启动期三档自动判定与切换矩阵

启动 `SvboxPhoneRuntime` 时执行一次极轻量探测（`< 5 ms`，全部信号保护）：

```text
启动探测链路
 ├── [检测 1] fork() + PR_HM_JIT/mprotect(+X) + seccomp(SECCOMP_RET_TRAP) 全通过？
 │     └── YES ──► Tier 1: NativeDirectBackend（1.0x 原生）
 │                 复用现有 PC 版 svbox（userspace_exec + seccomp + PR_HM_JIT）
 │
 ├── [检测 2] libjsvm.so 可加载 + OH_JSVM_CompileWasmModule() == JSVM_OK
 │            + CreateWasmCache() > 0 B（确认非坚盾模式且已获 ALLOW_EXECUTABLE_FORT_MEMORY）？
 │     └── YES ──► Tier 2: WasmDbtBackend（~0.6x–0.85x 原生，实测 1.26x 耗时）
 │                 GuestKernel + 4GiB memfd + ARM64→Wasm DBT + MultiMemory + WasmCache
 │
 └── [兜底]   否则（坚盾守护模式 / 未获 ACL / 无 JIT 权限）
       └── YES ──► Tier 3: ZeroJitBackend（~0.25x–0.45x 原生）
                   与 Tier 2 共用同一套 GuestKernel + 4GiB memfd，仅替换底层 CPU 执行引擎
```

| 维度 | Tier 1（侧载 / Debug / PC） | Tier 2（手机上架主力） | Tier 3（坚盾 / 零权限兜底） |
|---|---|---|---|
| **容器镜像** | 0 修改 `rootfs14/` | 0 修改 `rootfs14/` | 0 修改 `rootfs14/` |
| **所需敏感权限** | `debug_hap` 或 PC/平板 `ALLOW_WRITABLE_CODE_MEMORY` | 仅合规 ACL `ALLOW_EXECUTABLE_FORT_MEMORY` | **零特殊权限（纯标准 C++）** |
| **依赖 `fork`/`seccomp`** | 是（Mate X8 `debug_hap` 已实测全绿） | **否**（单进程多线程虚拟化） | **否**（单进程多线程虚拟化） |
| **CPU 执行方式** | 原生 ARM64 直跑 | ARM64 → Wasm JIT（JSVM） | 零 JIT 解释器 + 共享块缓存 + 运行时 HLE |
| **实测算力基线（Mate X8）** | `1.0x` | `~0.79x`（未优化初版 `1.26x` 耗时） | `~0.28x`（裸 `musttail` `3.4–3.6x` 耗时） |

---

## 2. Tier 2 与 Tier 3 共用的底层虚拟化基座（`GuestKernel`）

**关键设计原则**：Tier 2 与 Tier 3 **共享 90% 以上的代码**，唯一可插拔差异只有 `ICpuExecutor` 接口！

```text
┌──────────────────────────────────────────────────────────────────────┐
│                   HarmonyOS Phone HAP (单宿主进程)                    │
│  ┌──────────────────────┐  ┌──────────────────────────────────────┐  │
│  │ ArkTS UI / XComponent│  │ Layer 2: ohos_bridge (HWC/Input/IPC) │  │
│  └──────────┬───────────┘  └──────────────────┬───────────────────┘  │
│             └────────────────┬────────────────┘                      │
│                              ▼                                       │
│  ┌────────────────────────────────────────────────────────────────┐  │
│  │          GuestKernel（单进程多客机进程虚拟化层，共用）           │  │
│  │  • GuestProcess 表（虚拟 PID/TGID/UID/GID/CWD/FD 表/信号表）    │  │
│  │  • GuestSpace（4 GiB memfd 低地址窗 + 虚拟 mmap/brk/mprotect）  │  │
│  │  • ElfLoader（直接从只读 rootfs14/ 加载 ELF + PT_INTERP linker） │  │
│  │  • GuestSyscallRouter（VFS/chroot/mount + vdev binder/ashmem）  │  │
│  │  • HostFastBridge（直连 svbox-binderd / hwc_renderer / EGL）    │  │
│  └───────────────────────────┬────────────────────────────────────┘  │
│                              │  ICpuExecutor 接口                     │
│          ┌───────────────────┴───────────────────┐                   │
│          ▼                                       ▼                   │
│  ┌───────────────────────────┐   ┌────────────────────────────────┐  │
│  │ Tier 2: WasmDbtBackend    │   │ Tier 3: ZeroJitBackend         │  │
│  │ • 每线程 1 JSVM_VM        │   │ • 共享解码 IR / 块缓存          │  │
│  │ • Memory 0 = memfd 别名   │   │ • [[clang::musttail]] 线程化   │  │
│  │ • Memory 1 = CpuState     │   │ • 宏指令融合（CMP+B.cond 等）   │  │
│  │ • TailCall/SIMD128/Atomic │   │ • 热点叶函数 HLE（memcpy 等）   │  │
│  │ • WasmCache 磁盘持久化    │   │ • （可扩展 AOT/混合方案预留）   │  │
│  └───────────────────────────┘   └────────────────────────────────┘  │
└──────────────────────────────────────────────────────────────────────┘
```

### 2.1 `GuestSpace`：4 GiB 低地址窗 + `memfd` 零拷贝共享内存模型（已获 C5/C10 实测验证）

这是整个手机端架构最核心的工程突破：

1. **为什么 64 位 Android 应用也能用 32 位 Wasm 地址空间？**
   - 现代 Android 11/14 全部用户态二进制（`init`、`linker64`、`libc.so`、`app_process64`、三方 APK 的 `.so`）都是 **PIE（位置无关代码）**，加载基址完全由我们的 `ElfLoader` 和虚拟 `mmap` 分配器决定。
   - `GuestSpace` 为每个客机进程维护一段 **`[0x0001_0000, 0xFFFF_0000)`（近 4 GiB）** 的虚拟地址空间（严格 `< 4 GiB`），所有 ELF 代码段、堆（`brk`）、栈、线程栈、动态库、ART 堆均优先落在此 4 GiB 窗内。
   - **热路径零软件 TLB 查表**：因为任意合法客机指针 `va < 4 GiB`，在 Tier 2 Wasm 里访存只需单条 `i32.wrap_i64(va)` 直接寻址 `Memory 0`（V8 靠 4 GiB 硬件 guard page 消除边界检查！）；在 Tier 3 解释器里也只需 `base_ptr + (uint32_t)va` 零查表直访！
   - 仅当极少数客机显式 `mmap(MAP_FIXED)` 请求超过 4 GiB 的高位地址时，才回落到高位地址重映射表（或按 `va & 0xFFFFFFFF` 冲突检测处理）。

2. **多核多线程共享 RAM（`clone(CLONE_VM)`）**：
   - 每个 `GuestProcess` 拥有一个或多个 `memfd` 区域（按需分配，如匿名堆/栈用 `memfd`，只读 ELF 文件段用真实文件 `fd` 做 `MAP_SHARED` 只读映射）。
   - **Tier 2**：每个 `GuestThread` 跑在独立 `std::thread` + 独立 `JSVM_VM` 中；该线程的 `Memory 0`（`shared: true, maximum: 65536`）在每次虚拟 `mmap` / `munmap` / `mprotect` 时，同步把对应的 `memfd` / 文件切片经 **`mmap(wasm_base + guest_va, len, prot, MAP_SHARED | MAP_FIXED, fd, off)`** 别名映射进去（Mate X8 `C10` 已实测 `aliasErr=0` + 双核 200 万次硬件原子加 `COHERENT!`）。
   - **Tier 3**：更简单——同一 `GuestProcess` 的所有线程直接共享宿主进程内同一段 4 GiB `PROT_NONE` 保留虚拟地址基址 `host_base`，所有虚拟 `mmap` 只映射一次！

3. **虚拟 `fork()` 与内存共享（`zygote64` → 应用进程）**：
   - 客机进程调用 `fork()` 时，不调用宿主 `fork()`（避免 `normal_hap` 限制），而是创建新的 `GuestProcess` + 新 `GuestSpace`：
     - 所有 **只读文件映射段**（`libc.so`、`libart.so`、`framework.oat`、`boot.art` 只读区）**零拷贝共享**同一只读文件映射；
     - 可写匿名页按脏页列表（或按页 `MAP_PRIVATE` / 延迟 COW）克隆到子进程 `memfd`；
     - 从而在单宿主进程内流畅同时跑 `init` / `servicemanager` / `SurfaceFlinger` / `zygote64` / 前台 App！

4. **客机 `futex` 与信号**：
   - `futex(uaddr, op, val, timeout)` 直接转换成宿主真实 `syscall(__NR_futex, host_view_ptr + uaddr, ...)`（因为 `host_view_ptr` 与所有线程的 `Memory 0` 指向同一物理 `memfd` 页！），零轮询、原生内核级唤醒。
   - 客机 `sigaction` / 异步信号通过每线程 `GuestCpuState.pending_signals` 原子标志位在块边界/syscall 出口检查并构造客机信号栈帧（`rt_sigframe`）派发，彻底避免干扰宿主信号链。

### 2.2 `GuestSyscallRouter`：与现有 `svbox` 0 修改容器无缝复用

- 完整承接现有 `svbox` 已在 PC 端验证通过的 Android 11/14 全部兼容规则：
  - VFS 路径重定向（`rootfs14/` 只读根 + `overlay` 可写数据层 + 持久化目录挂载）；
  - `st_dev == 0 -> 1`（防止 `linker64` 重复加载 `.so`）；
  - `PR_SET/GET_TAGGED_ADDR_CTRL -> -EINVAL`（屏蔽 Scudo `0xb4` 指针标签）；
  - `sys.use_memfd=false` + `/dev/ashmem` 直通；
  - `--vdev /dev/binder` 直连同进程 `svbox-binderd`（甚至可省去 socket 序列化开销走内存队列！）；
  - `/ipc/hwcomposer.sock`、`/ipc/uinputd.sock`、EGL/GLES3/Vulkan 转发桥全部复用现有 `ohos_bridge`。

---

## 3. Tier 2 引擎设计：ARM64 → Wasm JIT DBT（`WasmDbtBackend`）

结合 Mate X8 v1–v4 实测结果（`TailCall=YES`, `SIMD128=YES`, `MultiMem=YES`, `Atomics=YES`, `call_indirect=5.3ns`, `WasmCache reload=0.01ms`, `svc=72.8ns`），Tier 2 的核心设计如下：

1. **双内存布局（`MultiMemory`）**：
   - `Memory 0`（`env.ram`）：4 GiB 懒分配共享客机内存（`shared: true`, `maximum: 65536`），与 `GuestSpace` 的 `memfd` 别名绑定；
   - `Memory 1`（`env.cpu`）：64 KiB 线程私有结构，存放 `x0..x30`, `sp`, `pc`, `nzcv`, `tpidr_el0`, `v0..v31`（128-bit NEON）、`exclusive_addr/val`、`pending_signals`、`exit_reason`。

2. **批量超级块 / 函数级翻译（64–256 块/模块）**：
   - 实测 256 块合并为单模块冷编译仅 `4.6 ms`（摊薄至 **`17.4 us/块`**），远优于单块建模块；
   - 模块内块间跳转优先用 Wasm 原生结构化循环（`loop`/`br_if`），模块内间接分支用 **`return_call_indirect`**（`TailCall=YES`，`~5 ns/hop`，零调用栈增长！）；
   - 跨模块跳转回退至轻量化 C++ 调度表查目标 `(module_id, table_idx)` 或动态 patch 跳转槽。

3. **关键性能优化（把实测 `1.26x` 继续压向 `1.0x–1.1x`）**：
   - **32 位 `w` 寄存器特化**：对于只操作 `w` 寄存器的热循环，直接用 Wasm `i32` local（省去初版 `C9` 中每条指令的 `i64.and 0xffffffff` 掩码）；
   - **惰性标志位（Lazy NZCV）**：仅在后续指令真正消费条件码时才物化标志位，且 `CMP/SUBS + B.cond` / `TST + B.EQ/NE` 直接融合为单条 Wasm 比较指令（`i64.lt_u` / `i32.eq`）；
   - **NEON 1:1 映射 `SIMD128`**：`v128.load`/`v128.store`/`i8x16`/`i32x4`/`f32x4` 直接映射 ARM64 NEON，Skia 软渲染、音视频解码、`memcpy` 保持满速；
   - **原子指令 1:1 映射 `Atomics`**：`ldadd`/`swp`/`cas`/`ldaxr+stlxr` 映射至 Wasm `i32/i64.atomic.rmw.*` 与 `cmpxchg`。

4. **持久化增量 AOT 缓存（`WasmCache`）**：
   - 按 `(elf_sha256, code_page_range)` 作为键，将已翻译的只读共享库（`libc.so`、`libart.so`、`libskia.so`、`libhwui.so`、`linker64`）经 `OH_JSVM_CreateWasmCache` 落盘到沙盒 `cacheDir/wasm_cache/`；
   - 二次启动直接传 `cacheData` 给 `OH_JSVM_CompileWasmModule`，实测 **`0.01 ms` 命中恢复原生机器码**！

5. **代码失效与自修改代码（ART JIT / 动态加载）**：
   - `GuestSyscallRouter` 拦截 `munmap` / `mprotect(+W)` / `mprotect(+X)` / `__builtin___clear_cache` 时，按页号标记对应翻译块失效（`code_epoch++`），支持 Android ART 在容器内正常跑解释器或自建代码缓存（注：在 Tier 2/3 下可同步对 ART 配置 `dalvik.vm.usejit=false` 或按需翻译 ART JIT 页，优先保证启动速度和稳定性）。

---

## 4. Tier 3 引擎设计：零 JIT 后端（`ZeroJitBackend`）

> **说明**：本节给出当前基准方案，同时在接口层保持高度可插拔，方便结合你对“无 JIT 部分”的进一步想法做调整。

### 4.1 为什么 Tier 3 必须认真做（而不是敷衍兜底）
- 华为官方明确：**坚盾守护模式**会全局关闭 JSVM JIT 和 WebAssembly（即使持有 `ALLOW_EXECUTABLE_FORT_MEMORY`）；
- 另外在 ACL 审批下来之前、或面向无 ACL 的纯普通上架版本，Tier 3 就是**唯一 100% 不依赖任何受限权限的合规引擎**。

### 4.2 当前基准设计（四层提速组合）

1. **进程间共享解码块缓存（借鉴 `libneo_runtime` `shared_code_cache`）**：
   - 永远不直接逐条解释原始 32 位 ARM64 指令字（解码位域太慢）；
   - 首次执行某段只读 `.so` 基本块时，将其预解码为紧凑定长/变长 **内部字节码 IR**（每个基本块保留在只读共享块缓存中，所有 `GuestProcess` 共享同一份解码结果，大幅省内存与重复解码）。

2. **`[[clang::musttail]]` 线程化分派 + 宏指令融合（Superinstructions）**：
   - Mate X8 实测纯裸 `musttail` 解释器已达 **`476–552 Mops/s`（慢原生 3.4–3.6x）**；
   - 加上高频指令融合后（把多条 ARM64 指令压成 1 个 Handler，直接砍掉 40%–50% 间接跳转分派开销）：
     - `CMP/SUBS + B.cond` → 单条 `OP_CMP_BR`；
     - `ADRP + ADD` / `ADRP + LDR` → 单条 `OP_LOAD_GLOBAL`；
     - `STP/LDP` 批量栈帧保存/恢复 → 单条 `OP_PROLOGUE` / `OP_EPILOGUE`；
     - `ADD/SUB + CBNZ` 计数循环融合；
   - 寄存器分配上，把最热的 `pc`、`cpu_state*`、`ram_base`、`dispatch_table` 全程固定在 `musttail` 函数的固定参数寄存器（`x0..x5`）里传递，零栈帧切换。

3. **零容器修改的运行时 HLE（High-Level Emulation）热函数直通（核心提速器！）**：
   - 在 **不修改 `rootfs14/` 任何文件** 的前提下，`ElfLoader` 加载已知标准库（如 `libc.so`、`libm.so`、`libz.so`、`libEGL/libGLESv2`）时，可通过 ELF `.dynsym` 符号表识别一批**纯计算/无副作用的叶函数地址**（例如 `memcpy`、`memmove`、`memset`、`memcmp`、`strlen`、`strcmp`、`sin/cos/exp`、以及图形 GLES API 转发入口）：
   - 当执行流进入这些地址时，直接由 C++ 原生 ARM64 宿主实现接管（`1.0x` 原生满速执行，甚至 `NEON` 满速 `memcpy`！），完全不走解释器逐条模拟！
   - Android UI 渲染（Skia blit / 像素拷贝 / 字符串操作 / 压缩解压 / Binder 序列化）里有 **30%–60% 的 CPU 时间花在这些叶函数和图形库上**，运行时 HLE 能让 Tier 3 的真实体感流畅度远高于纯理论解释器倍率！

4. **可选扩展方向（留待与你讨论拍板）**：
   - **方向 A（纯解释器 + 运行时 HLE）**：包体极小（`< 10 MB`）、100% 通用（三方 APK 任意 `.so` 直接跑）、零静态 AOT 维护成本；
   - **方向 B（热系统库静态 AOT + 解释器混合，类似 Twoyi iOS）**：把 `rootfs14/` 里最重的几个固定系统库（如 `libart.so` / `libskia.so` / `libhwui.so`）离线 AOT 编译成宿主签名的原生 `.so` 随 HAP 分发，其余三方代码走解释器（提速大，但会显著增大包体且与镜像版本强绑定）；
   - **方向 C（面向低权限环境的多核并行解释 + 图形全硬件转发）**：把图形管线尽早切到 `Path 3`（EGL/GLES3/Vulkan 转发到宿主 GPU），把最吃算力的渲染从 CPU 彻底卸掉！

---

## 5. 分阶段实施路线图（Milestones）

| 阶段 | 交付目标 | 验收标准（Mate X8 真机） |
|---|---|---|
| **M0（已完成）** | `phone-probe` v1–v4 全量底层实测 + 三档架构设计文档 | 全部核心原语实测数据落盘（已完成） |
| **M1（最小闭环）** | `GuestSpace`（4 GiB `memfd`）+ `ElfLoader` + 基础 ARM64 指令集（Tier 2 Wasm DBT & Tier 3 `musttail` 双后端）+ 最小 syscall（`write`/`exit`/`brk`/`mmap`/`fstat`/`ioctl`） | 在 Mate X8 上用 **Tier 2 与 Tier 3 分别运行未修改的真实静态 ARM64 Linux ELF（如 `toybox`/`busybox`）**，输出完全一致 |
| **M2（动态链接 + 多线程）** | 完整 `PT_INTERP`（`/system/bin/linker64` + `libc.so` 动态加载）、`clone(CLONE_VM)` + `memfd` 多核并行 + `futex` + `SIMD128` NEON + `Atomics` + `WasmCache` 持久化 | 在 Mate X8 上运行未修改 Android 动态链接二进制与多线程 C++ 压测程序 |
| **M3（容器启动）** | 对接 `svbox` 零修改 `rootfs14/` VFS + 同进程 `svbox-binderd` + 虚拟 `fork`/`execve` + `hwc_renderer` + 触控输入 | Mate X8 手机端用 Tier 2 / Tier 3 完整点亮 Android 桌面并流畅操作 |
| **M4（优化与上架）** | HLE 热函数直通 + GLES/Vulkan 宿主 GPU 硬件加速 + 手机端竖屏/横屏/手势 UI + `ALLOW_EXECUTABLE_FORT_MEMORY` ACL 申请与上架 | 正式 Release 包通过 AGC 审核，支持普通模式（Tier 2）与坚盾模式（Tier 3）自动无缝切换 |
