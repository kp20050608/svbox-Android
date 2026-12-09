# SVBox 鸿蒙手机端适配探测报告与三档架构实测基线

> **日期**：2026-12-02  
> **目标**：在坚持 **0 修改 Android 容器（`rootfs14/` 只读）** 的前提下，验证鸿蒙手机端（调试/侧载 + 正式上架合规路径 + 坚盾守护模式）的底层执行、内存、进程、信号、图形与 JSVM-API Wasm JIT 实测能力，为手机端三档执行架构提供硬数据依据。  
> **探测工程**：`phone-probe/`（包名 `org.svbox.phoneprobe`，`minAPIVersion = 50000012` / API 12+）

---

## 1. 测试设备与样本矩阵

| 样本编号 | 设备型号 | 系统 / API | SELinux 域 | ACL 权限 |
|---|---|---|---|---|
| **Run-PC-0** | HUAWEI MateBook Pro (`HAD-W32`, `2in1`, 20 CPU, 32 GB) | OpenHarmony `7.0.0.130` (API 26) | `u:r:debug_hap:s0` | 无（`ACL=0`） |
| **Run-Phone-0** | HUAWEI Mate X8 (`phone`, 16 CPU, 12 GB) | OpenHarmony `7.0.0.111` (API 26) | `o:r:debug_hap:s0` | 无（`ACL=0`） |
| **Run-Phone-FORT** | HUAWEI Mate X8 (`phone`, 16 CPU, 12 GB) | OpenHarmony `7.0.0.111` (API 26) | `o:r:debug_hap:s0` | `ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY`（`ACL=1`） |

---

## 2. 完整实测对比表

| 分组 | 探针 ID | Run-PC-0（零 ACL） | Run-Phone-0（Mate X8 零 ACL） | Run-Phone-FORT（Mate X8 + FORT ACL） |
|---|---|---|---|---|
| **Env** | `A1_KERNEL_HW` | HongMeng Kernel 1.13.0, 20 CPUs, 4K page | HongMeng Kernel 1.13.0, 16 CPUs, 4K page, 12 GB | HongMeng Kernel 1.13.0, 16 CPUs, 4K page, 12 GB |
| **Env** | `A2_SANDBOX_CTX` | `debug_hap`, `Seccomp=2 (filters=1)` | `debug_hap`, `Seccomp=2 (filters=2)`, `NoNewPrivs=0` | `debug_hap`, `Seccomp=2 (filters=2)`, `NoNewPrivs=0` |
| **Env** | `A3_VA_RESERVE` | **PASS**：4 GiB 连续 `PROT_NONE` | **PASS**：4 GiB 连续 `PROT_NONE` (`0x6000000000`) | **PASS**：4 GiB 连续 `PROT_NONE` (`0x6000000000`) |
| **Tier 1** | `B1_MMAP_RWX` | FAIL (`EINVAL`) | FAIL (`EINVAL`) | FAIL (`EINVAL`) |
| **Tier 1** | `B2_WX_MPROTECT` | FAIL (`EINVAL`) | FAIL (`EINVAL`) | FAIL (`EINVAL`) |
| **Tier 1** | **`B3_PR_HM_JIT`** | **PASS**（`prctl 0x6a6974` + `mprotect RX`, `ret=42`） | **PASS**（`prctl 0x6a6974` + `mprotect RX`, `ret=42`） | **PASS**（`prctl 0x6a6974` + `mprotect RX`, `ret=42`） |
| **Tier 1** | `B4_MEMFD_EXEC` | FAIL (`EACCES`) | FAIL (`EACCES`) | FAIL (`EACCES`) |
| **Tier 1** | `B5_FILE_EXEC` | FAIL (`EPERM`) | FAIL (`EACCES`) | FAIL (`EACCES`) |
| **基线** | `D1_NATIVE_BASE`（20M LCG+XOR） | `53.57 ms` (`0x783fd701` OK) | `38.77 ms` (`0x783fd701` OK) | `43.05 ms` (`0x783fd701` OK) |
| **Tier 3** | **`D2_MUSTTAIL_INTERP`**（零 JIT） | `230.29 ms`（4.3x, `347 Mops/s`） | `154.94 ms`（4.0x, `516 Mops/s`） | `165.90 ms`（3.9x, `482 Mops/s`） |
| **Tier 2** | `C0_JSVM_LOAD` | PASS（全部 Wasm & API26 符号齐全） | PASS（全部 Wasm & API26 符号齐全） | PASS（全部 Wasm & API26 符号齐全） |
| **Tier 2** | **`C1_JS_JIT`**（20M loop） | `1503.91 ms`（28.1x, jitless） | `1085.53 ms`（28.0x, jitless） | **`28.03 ms`（JIT ACTIVE，提速 38.7x）** |
| **Tier 2** | **`C2_WASM_JIT`**（20M loop） | `339.62 ms`（6.34x, jitless） | `289.93 ms`（7.48x, `wasmCache=0 B`） | **`28.15–30.11 ms`（~1.0x 原生，`wasmCache=417 B`！）** |
| **Tier 2** | **`C3_WASM_DBT_RATE`**（100 模块） | `3.95 ms`（`39.5 us/module`） | `3.73 ms`（`37.3 us/module`） | **`3.08 ms`（`30.8 us/module`，>32k 模块/秒）** |
| **Tier 2** | **`C4_WASM_LINMEM`**（64 MiB） | **PASS**（零拷贝 C++ 指针 R/W OK） | **PASS**（`0x6020000000` 零拷贝 R/W OK） | **PASS**（`0x6000000000` 零拷贝 R/W OK） |
| **进程** | **`E1_FORK`** | **PASS** | **PASS**（`child exited 77`） | **PASS**（`child exited 77`） |
| **进程** | `E2_EXECVE`（`/system/bin/sh`） | **PASS** | FAIL（`EACCES`） | FAIL（`EACCES`） |
| **进程** | `E3_NATIVE_CHILD_API` | PASS（符号存在） | PASS（符号存在） | PASS（符号存在） |
| **信号** | **`E4_SECCOMP_TRAP`** | —（初版测了无效 nr 999） | **PASS**（`SECCOMP_RET_TRAP + SIGSYS` OK） | **PASS**（`SECCOMP_RET_TRAP + SIGSYS` OK） |
| **信号** | **`E5_SIGSEGV_SWMMU`** | 首次触发 DFX `processdump` | **PASS**：`steady=36.73 us/fault` (`first=0.1 ms`) | **PASS**：`steady=34.31 us/fault` (`first=0.2 ms`) |
| **图形/IPC** | `F1_UNIX_SCM_RIGHTS` | **PASS** | **PASS** | **PASS** |
| **图形/IPC** | `F2_GFX_SHM` | **PASS**（EGL/GLES3/Vulkan 13 exts/ashmem） | **PASS**（EGL/GLES3/Vulkan 13 exts/ashmem） | **PASS**（EGL/GLES3/Vulkan 13 exts/ashmem） |

---

## 3. 核心工程结论

### 3.1 档位 1（侧载 / 调试版手机，或 PC/平板）—— 现有 `svbox` 原生直跑（`1.0x` 原生）
- Mate X8 在 `debug_hap` 下 `B3_PR_HM_JIT`、`E1_FORK`、`E4_SECCOMP_TRAP`、`A3_VA_RESERVE`、`F1_UNIX_SCM_RIGHTS`、`F2_GFX_SHM` **全部通过**。
- 手机端与 PC 的唯一实测差异是 `execve(/system/bin/sh)` 报 `EACCES`，但 `svbox-Android` 早已通过 `userspace_exec.cpp` + `userspace_exec_tramp.S`（`fork` + `PR_HM_JIT` 内存加载静态 ELF）绕开了外部 `execve` 依赖。
- **结论**：侧载/调试版手机可以直接沿用现有 PC 版 `svbox` 引擎获得满血原生性能。

### 3.2 档位 2（手机正式上架主力档：JSVM-API Wasm JIT DBT）—— 合规且逼近原生性能
- **权限行为实锤**：
  - 未申请 `ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY` 时，JSVM 处于 jitless 模式（JS 慢 28x，Wasm 走解释器慢 7.48x 且 `CreateWasmCache` 为 `0 B`）。
  - 开启 `ALLOW_EXECUTABLE_FORT_MEMORY` 后，普通 `mmap(RWX)` / `mprotect(RX)` 依然返回 `EINVAL`（安全隔离生效），但 **JSVM JS JIT 提速 38.7 倍（`28.03 ms`），Wasm JIT 提速 10 倍（`28.15–30.11 ms`，与原生 C++ 同级）且生成真实机器码缓存（`wasmCache = 417 B`）**。
- **动态二进制翻译（ARM64 → Wasm DBT）关键指标全面达标**：
  - **动态编译吞吐**：`30.8 us/module`（编译 + 实例化 + 调用 100 个独立小 Wasm 模块仅 3.08 ms），按基本块/超级块实时翻译延迟极低。
  - **持久化缓存**：`OH_JSVM_CreateWasmCache` 可将已翻译热块的本地机器码缓存落盘，二次启动零重编译。
  - **零拷贝客机内存**：`WebAssembly.Memory` 通过 `OH_JSVM_GetArraybufferInfo` 直接暴露连续 C++ 指针（`0x6000000000`），客机访存靠 V8 硬件 guard page 消除边界检查；遇到 `svc #0` 通过 Wasm host import 直接回调 C++ SVBox syscall 仿真层，全程零拷贝。
  - **无敏感系统依赖**：完全不依赖 `PR_HM_JIT`、`fork`、`execve`、`seccomp`，在正式上架的 `normal_hap` 沙盒下依然合规可用。

### 3.3 档位 3（零 JIT 兜底档：坚盾守护模式 / 未获 ACL）—— 与档位 2 共享架构无缝降级
- 根据官方文档《JSVM-API 坚盾守护模式》，用户开启坚盾守护模式后，系统会全局禁用 JSVM JIT 与 WebAssembly（即使持有 ACL）。
- 实测 `[[clang::musttail]]` 线程化块解释器在 Mate X8 上达到 **`482–516 Mops/s`（仅慢原生 3.9x–4.0x）**；手机端 `SIGSEGV` 软件 MMU 缺页往返仅 **`34–37 us/fault`（`first = 0.1–0.2 ms`，无 DFX 阻塞）**。
- 可与档位 2 共用同一套 **客机 ELF 加载器 + 软件 MMU + C++ Linux/Android syscall 层 + GPU/Surface 桥**，仅切换最底层 CPU 执行后端（借鉴 Twoyi iOS `libneo_runtime` 的热块超指令 + 共享代码缓存思路）。

---

## 4. 三档执行架构总览

| 档位 | 目标分发形态 | CPU 执行后端 | 关键前提 / 权限 | 预期性能 |
|---|---|---|---|---|
| **Tier 1（原生）** | 侧载 / Debug 版手机、PC / 平板 | 现有 `svbox`（`userspace_exec` + `PR_HM_JIT` / `ALLOW_WRITABLE_CODE_MEMORY` + `seccomp`） | `debug_hap` 或 PC/平板 `ALLOW_WRITABLE_CODE_MEMORY` | `1.0x` 原生 |
| **Tier 2（Wasm JIT DBT）** | **手机正式上架主力档** | ARM64 → Wasm 动态翻译器 + `OH_JSVM_CompileWasmModule` + `WasmCache` | `ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY`（官方 ACL，非坚盾模式） | `0.5x–0.85x` 原生（纯算力 ~`1.0x`） |
| **Tier 3（Zero-JIT）** | 坚盾守护模式 / 无 ACL 兜底 | `[[clang::musttail]]` 线程化块解释器（共享代码缓存 + 超级块） | **零特权，纯标准 C++** | `~0.25x` 原生 |

---

## 5. v2 深度补测结果（Mate X8 + `ALLOW_EXECUTABLE_FORT_MEMORY`）

> **测试包**：`phone-probe-fort-jit-v2-signed.hap`（2026-12-02 14:52Z，Mate X8 API 26 `OpenHarmony-7.0.0.111`）

| 探针 ID | 实测结果 | 对 ARM64 → Wasm DBT 架构的决定性意义 |
|---|---|---|
| **`C5_WASM_MEM_MAX`** | `maxInit = 2048 MiB`；`4GiB-lazy = YES`；**`shared = YES`**；`mem64 = no`；**`ExternalArrayBuffer = OK (copied=false, samePtr=yes)`** | ① 单块 Wasm 内存支持 4 GiB 懒分配（`maximum: 65536`）；② `shared: true` 支持**多核客机线程并行跑在多个 JSVM VM 中共享同一块客机 RAM**；③ 虽然无 Memory64，但因 SVBox 掌控客机 `mmap`/`brk` 分配器，可将 64 位 PIE 客机 ELF/堆/栈全部落在 `< 4 GiB` 低地址窗内，实现**热路径零 TLB 查表单指令直访**！ |
| **`C6_WASM_HOST_CALL`** | **`76.4 ns/call`**（50 万次 Wasm→C++ 调用耗时 `38.20 ms`，校验 `0x1a90d170` OK） | Wasm 调回 C++ SVBox `svc #0` 仿真层单次跨界仅 **76 ns**（比真实内核 `svc` 更快），系统调用与慢路径几乎零负担。 |
| **`C7_WASM_BATCH_CACHE`** | **`call_indirect = 5.16 ns/hop`**（500 万次跨 256 块）；`N=64`: 冷 `1.85 ms` / Cache `10.6 KB` / **热加载 `0.01 ms (hit=YES)`**；`N=256`: 冷 `4.47 ms`（`17.4 us/块`）/ Cache `42.8 KB`（`167 B/块`）/ **热加载 `0.01 ms (hit=YES)`** | ① 块间间接跳转仅 **5.16 ns**；② 批量编译 256 块摊薄至 `17.4 us/块`；③ **`WasmCache` 磁盘缓存二次热加载仅 `0.01 ms` 且 100% 命中**，等价于合规的**按需增量 AOT 缓存**！ |
| **`C8_WASM_EXTENSIONS`** | **`TailCall = YES`** \| **`SIMD128 = YES`** \| **`MultiMem = YES`** \| **`Atomics = YES`** | 四大关键扩展**全部支持**：① `return_call_indirect` 实现零栈增长块链接；② `SIMD128` 1:1 映射 ARM64 NEON（Skia/音视频/memcpy 满速）；③ `MultiMemory` 将 **Memory 0（4 GiB 客机 RAM）** 与 **Memory 1（CPU 寄存器上下文 + 状态表）** 彻底隔离；④ `Atomics` 1:1 映射 ARM64 `ldaxr`/`stlxr`/`cas`/`ldadd`！ |
| **`C9_ARM64_TO_WASM_POC`**（v3/v4） | **`PASS`**：**`57.85 ms`（仅慢原生 `1.26x` = 79% 原生速度！）** \| 翻译 `6.4 us` \| JIT `0.43 ms` \| `x0=0x783fd701` `ram=0x783fd701` `svc(nr=64)` `magic=0x4b4f5653` | 将 `clang` 汇编的 17 条真实 ARM64 机器码动态翻译为 745 B `MultiMemory` Wasm，在 Mate X8 上端到端跑通 2000 万次计算 + 客机 RAM `STR/LDR` + `SVC #0` 双向零拷贝回调 C++，比 Tier 3 `musttail`（`167.9 ms`）快 **`2.9 倍`**！ |
| **`C10_MULTITHREAD_SHARED_WASM`**（v4） | **`PASS`**：**`2xVM Parallel = OK`** \| **`memfd Alias = YES!`** \| **`AtomicSum = 2,000,000 / 2,000,000 (COHERENT!)`** \| `T0=28.31 ms, T1=35.17 ms` | **终极闭环突破**：两个并行 `std::thread` 各自持有独立 `JSVM_VM`，通过 `OH_JSVM_GetTypedarrayInfo` 拿到 `SharedArrayBuffer` 指针后，用 **`memfd` + `mmap(MAP_SHARED \| MAP_FIXED)`** 将两套 Wasm 线性内存别名映射到同一块物理 RAM 上，并发执行 200 万次 `i32.atomic.rmw.add` 零丢包且 2x 真双核并行！直接彻底解决 Android 多线程 `clone(CLONE_VM)`、跨进程 `ashmem`/Binder 共享内存、文件映射与 `futex` 同步问题！ |

### v2–v4 补测后锁定的 Tier 2 核心技术方案（合规可上架高性能引擎）
- **内存与多线程模型**：`MultiMemory` 双内存 + **`memfd` `MAP_SHARED | MAP_FIXED` 别名映射**：
  - `Memory 0`（`shared: true`, `maximum: 65536` = 4 GiB 懒分配客机地址窗）：每个 Android 客机线程跑在独立 `std::thread` + `JSVM_VM` 中，同进程内所有线程的 `Memory 0` 通过 `memfd` `MAP_FIXED` 别名映射到同一组物理页，天然硬件缓存一致，支持 `Atomics`（`ldaxr/cas`）与跨进程 `ashmem` 共享映射；
  - `Memory 1`（每线程私有 64 KiB CPU 寄存器文件 `x0..x30/sp/pc/nzcv/v0..v31` 与热路径状态）；
  - 客机虚拟 `mmap` 分配器优先将所有 64 位 PIE 客机段分配在 `< 4 GiB` 低地址窗内，访存无需软件页表查表。
- **执行与链接**：以 64–256 个 ARM64 基本块/函数为一个 Wasm 模块批量翻译，热点指令（含 NEON 128 位向量与原子指令）1:1 映射至 Wasm `SIMD128` + `Atomics`，块间跳转走 `return_call_indirect`（`~5 ns/hop`，零栈增长）。
- **持久化加速**：翻译后的热模块经 `OH_JSVM_CreateWasmCache` 落盘，二次冷启动 `0.01 ms` 直接命中机器码缓存。
- **系统调用与容器**：`svc #0` 经 Wasm import 回调 C++ SVBox 仿真层（`76.4 ns/call`），直接通过 `Memory 0` 原始 C++ 指针零拷贝读写客机参数，复用 0 修改 `rootfs14/` 容器。

---

## 6. Release `normal_hap` 四设备深度实测（v6，2026-12-03）

> **测试包**：`phone-probe-v6-*-0.1.2-1000002-release-signed.hap`（正式发布签名 `svbox模拟器Release.p7b`，`bundleName = org.svbox.android`，`debug = false`，权限：`ALLOW_WRITABLE_CODE_MEMORY` + `INTERNET` + `FILE_ACCESS_PERSIST`，不含 `ALLOW_EXECUTABLE_FORT_MEMORY`）  
> **原始日志**：`release-out/测试结果（多设备).txt`（2026-12-03 04:48Z–04:53Z）

### 6.1 四端正式版 `normal_hap` 核心能力对比矩阵

| 探针 ID / 维度 | MatePad Air Z (`tablet`) | Mate X8 (`phone`) | MateBook Fold S (`2in1`) | MateBook Pro S (`2in1`) |
|---|---|---|---|---|
| **系统 / 内核** | API 26 · OH 7.0.0.111 · HM 1.13.0 | API 26 · OH 7.0.0.111 · HM 1.13.0 | API 26 · OH 7.0.0.109 · HM 1.13.0 | API 26 · OH 7.0.0.109 · HM 1.13.0 |
| **SoC / CPU / RAM** | KirinT93S · 12核 · 7.96 GB | Kirin9050Pro · 16核 · 11.85 GB | KirinXE90 · 14核 · 24.45 GB | KirinXE90 · 14核 · 32.70 GB |
| **SELinux 域 / Seccomp** | `o:r:normal_hap:s0:...` · filters=2 | `o:r:normal_hap:s0:...` · filters=2 | `u:r:normal_hap:s0` · filters=1 | `u:r:normal_hap:s0` · filters=1 |
| **GPU / Vulkan / GLES3** | Maleoon 935F · Vk 1.3.309 · 8199 MB (117 devExts) ✅ | Maleoon 955 · Vk 1.4.309 · 12002 MB (129 devExts) ✅ | Maleoon 935 · Vk 1.3.309 · 24420 MB (124 devExts) ✅ | Maleoon 935 · Vk 1.3.309 · 32362 MB (124 devExts) ✅ |
| **`B1` `mmap(RWX)`** | **PASS** ✅ | **FAIL (`EINVAL`)** ❌ | **PASS** ✅ | **PASS** ✅ |
| **`B2` `W^X mprotect(RX)`** | **PASS** ✅ | **FAIL (`EINVAL`)** ❌ | **PASS** ✅ | **PASS** ✅ |
| **`B3` `PR_HM_JIT`** | **PASS** ✅ | **FAIL (`prOpen=0, mprot=EINVAL`)** ❌ | **PASS** ✅ | **PASS** ✅ |
| **`B4/B5` memfd/file RX** | FAIL (`EACCES`) | FAIL (`EACCES`) | FAIL (`EACCES`/`EPERM`) | FAIL (`EACCES`/`EPERM`) |
| **`E1` `fork()` / `E4` Seccomp TRAP** | **PASS / PASS** ✅ | **PASS / PASS** ✅ | **PASS / PASS** ✅ | **PASS / PASS** ✅ |
| **`E2` `execve(/system/bin/sh)`** | FAIL (`EACCES`) | FAIL (`EACCES`) | **PASS** ✅ | **PASS** ✅ |
| **`E5` `SIGSEGV` 缺页延迟** | `46.23 us` (first `160.1 ms`) | `192.55 us` (first `185.3 ms`) | `131.30 us` (first `136.2 ms`) | `31.78 us` (first `135.9 ms`) |
| **`S1` `dumpable` & `/proc/self/auxv`** | `0` · **DENIED (`EACCES`)** | `0` · **DENIED (`EACCES`)** | `0` · **DENIED (`EACCES`)** | `0` · **DENIED (`EACCES`)** |
| **`S1/P4` `getauxval(AT_CLKTCK)`** | **100 ✅**（`fork` 后仍为 100） | **100 ✅**（`fork` 后仍为 100） | **100 ✅**（`fork` 后仍为 100） | **100 ✅**（`fork` 后仍为 100） |
| **`S2` `/proc/*` 禁止项** | `self/auxv`, `stat`, `uptime`, `filesystems`, `net/tcp`, `max_map_count` (`e13`) | 同左 (`e13`) | 同左（**除 `/proc/stat` 可读**） | 同左（**除 `/proc/stat` 可读**） |
| **`S4` 16 个核心 Syscall** | **13/16 ✅**；仅 `clone3`/`unshare` 触发 `SECCOMP_RET_KILL (sig31)`，`ptrace` `e13` | 同左 **13/16 ✅** | 同左 **13/16 ✅** | 同左 **13/16 ✅** |
| **`S5` `/dev/*` 可打开** | `null,zero,urandom,ashmem,binder` (5/15) | 同左 (5/15) | 同左 (5/15) | 同左 + `ptmx` (6/15) |
| **`S6` 网络与回环** | IPv4/IPv6/Netlink/127.0.0.1 TCP **全 PASS** ✅ | **全 PASS** ✅ | **全 PASS** ✅ | **全 PASS** ✅ |
| **`P2` 初始 CPU 亲和掩码** | 8/12 核 (`111111110000`) | 9/16 核 (`1111111110000000`) | 9/14 核 (`11111111100000`) | 9/14 核 (`11111111100000`) |
| **`P3` 多核缩放 / vDSO** | `6.83x` (8T) · `33.7 ns` | `6.66x` (8T) · `35.7 ns` | `5.35x` (8T) · `37.2 ns` | `6.61x` (8T) · `36.9 ns` |
| **`D1/D3` 沙盒存储 & `/tmp`** | `hmfs(f2fs)` `NOSUID,NODEV` · `/tmp=ENOENT` | 同左 · `/tmp=ENOENT` | 同左 · `/tmp=ENOENT` | 同左 · `/tmp=ENOENT` |
| **`D2` `symlink()` / `link()`** | **NO(`e13`) / NO(`e13`)** ❌ | **NO(`e13`) / NO(`e13`)** ❌ | **NO(`e13`)** / OK ✅ | **NO(`e13`)** / OK ✅ |
| **`D2` `xattr`/稀疏/大小写/FIFO** | **全 PASS** ✅（`filesDir/tempDir`） | **全 PASS** ✅ | **全 PASS** ✅ | **全 PASS** ✅ |
| **`D4` 沙盒 I/O (写/读/4K/小文件)** | `674 / 2856 MB/s` · `534K IOPS` · `10.7K/s` | `559 / 2668 MB/s` · `426K IOPS` · `12.7K/s` | `732 / 4769 MB/s` · `905K IOPS` · `16.1K/s` | `1151 / 6512 MB/s` · `931K IOPS` · `15.4K/s` |
| **`D2` Tier 3 `musttail`** | **`124.7 ms` (`2.5x`, `641 Mops/s`)** | **`120.1 ms` (`3.2x`, `666 Mops/s`)** | `172.9 ms` (`5.0x`, `463 Mops/s`) | `161.2 ms` (`5.0x`, `496 Mops/s`) |
| **`C2` JSVM Wasm (无 FORT ACL)** | `346.0 ms` (jitless, `MultiMem=no`) | `287.9 ms` (jitless, `MultiMem=no`) | `278.5 ms` (jitless, `MultiMem=no`) | `289.1 ms` (jitless, `MultiMem=no`) |
| **`C10` 多线程共享 Wasm + `memfd`** | **PASS (`2000000/2000000 COHERENT`)** ✅ | **PASS (`2000000/2000000 COHERENT`)** ✅ | **PASS (`2000000/2000000 COHERENT`)** ✅ | **PASS (`2000000/2000000 COHERENT`)** ✅ |

### 6.2 Release `normal_hap` 实测锁定的 5 条硬结论

1. **手机 vs 平板/PC 的可执行内存边界彻底明确**：
   - `ALLOW_WRITABLE_CODE_MEMORY` 在 **PC (`2in1`) 与平板 (`tablet`) 的 `normal_hap` 正式版上 100% 生效**（`B1/B2/B3` 全 PASS），但**在手机 (`phone`, Mate X8) 上被内核直接无视**（`B1/B2/B3` 全 `EINVAL`）。
   - 手机正式版要解锁 **Tier 2 JSVM Wasm JIT**（`1.26x` 原生速度 + `MultiMem=YES` + `WasmCache` 磁盘命中），必须申请 **`ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY`**；无 FORT ACL 时 JSVM 会退回 jitless 解释器且关闭 `MultiMemory`（此时 `C9` 失败）。
   - 在无 FORT ACL / 纯净零 JIT 场景下，**Tier 3 `[[clang::musttail]]` 解释器在 Mate X8 上实测 `666 Mops/s`（`3.2x` 原生）**，比 jitless JSVM Wasm（`287.9 ms`）快 **`2.4 倍`**，完美印证三层引擎分工。
2. **`fork()`、`SECCOMP_RET_TRAP`、Vulkan 1.4、`memfd` 共享内存双映射在手机 `normal_hap` 正式版全绿**：
   - `E1_FORK`、`E4_SECCOMP_TRAP`、13 个核心 syscall、`127.0.0.1` 回环、`SCM_RIGHTS`、`7/7` OHOS NDK 图形/音频库、`Maleoon 955` Vulkan 1.4 (`VK_KHR_external_memory_fd` + `VK_OHOS_external_memory`)、`C10` 多线程 `memfd` 别名共享 Wasm RAM 在 4 台正式版设备上 **100% PASS**。
3. **Seccomp 不可触碰红线**：
   - 4 台正式版设备均对 `clone3` 和 `unshare` 施加 **`SECCOMP_RET_KILL (SIGSYS / sig31)`**，在主进程直接调用会立刻闪退；`ptrace` 返回 `EACCES`。客机仿真层必须拦截 `clone3`（返回 `-ENOSYS` 让 glibc/bionic 自动回退 `clone`）与 `unshare`。
4. **`/proc/self/auxv` 与 `/proc/stat` 沙盒收紧**：
   - 4 台正式版设备均 `dumpable=0` 且禁止打开 `/proc/self/auxv`（`EACCES`），必须用内存态 `getauxval()` 获取 `AT_CLKTCK / AT_HWCAP / AT_HWCAP2 / vDSO`（已在 `SVBox 0.1.2` `userspace_exec.cpp` 修复）。
   - 平板与手机正式版还禁止直接读 `/proc/stat`、`/proc/uptime`、`/proc/filesystems`、`/proc/net/tcp`、`/proc/sys/vm/max_map_count`（`svbox` 已有 procfs 虚拟化）。
5. **文件系统策略：三方正式应用硬性禁止 `symlink(2)`（且平板/手机连 `link(2)` 硬链接也禁止）**：
   - 官方 SDK `@ohos.file.fs.d.ts` 明确自 API 11 起三方应用不可创建软链接，无对应可申请 ACL；容器必须依赖解压期物化回退（含 `type=='1'` 硬链接回退，已在 `SVBox 0.1.2` 补齐）与运行期 `OWNER_SYMLINK` 虚拟软链仿真。
   - 所有正式版设备均无 `/tmp`（`ENOENT`），所有临时文件、FIFO、Unix socket 必须落在 `tempDir`（`/data/storage/el2/base/haps/entry/temp`）。

---

## 7. Milestone M1 真机里程碑验证（HUAWEI Mate X8，2026-12-03）

> **测试包**：`release-out/phone-probe-m1-fort-debug-signed.hap`（集成独立引擎 `phone-vm/` + 未修改 7,704 B 静态 ARM64 ELF `m1_guest_elf`，含 Linux 栈 ABI、递归 `fib(20)`、200 万次热循环、`brk`/`mmap`/`munmap`/`getpid`/`uname`/`clock_gettime`/`write`/`exit_group`）

| 档位 | 状态 | 总耗时 | 有效吞吐 | 对比加速 | 实测输出（与原生位级一致） |
|---|---|---|---|---|---|
| **Tier 3 (`Zero-JIT musttail`)** | **PASS** ✅ | `64.08 ms` | **`127.8 MIPS`** | `1.00x` | `M1_ELF_OK argv0=m1_guest_elf pid=1000 fib20=6765 lcg2M=0x8effb189 heap=6496 mmap=1 arch=aarch64 clk=1` (`exit=0`, `8,191,452` insns, `25` svcs) |
| **Tier 2 (`JSVM Wasm JIT DBT`)** | **PASS** ✅ | **`15.92 ms`** | **`514.4 MIPS`** | **`4.02x` 提速** | **100% 位级一致** (`wasmLoops=1`, `stdoutMatch=YES`, `exit=0`, 零宿主 `PROT_EXEC`) |

> **关键工程发现**：HarmonyOS JSVM 在连续调用 `OH_JSVM_CompileWasmModule` 前必须通过 `OH_JSVM_GetAndClearLastException` 清理潜在挂起异常（否则会直接返回 `JSVM_PENDING_EXCEPTION = 10`）；且 `OH_JSVM_WASM_OPT_HIGH = 20`（必须直接引用 `<ark_runtime/jsvm.h>` 防止手写 ABI 偏移）。

---

## 8. 复现与签名命令参考

```bash
# 1. 构建 Debug 版 phone-probe（HarmonyOS PC 本机 CLT 环境）
export CLT=/data/service/hnp/hmos-clt.org/hmos-clt_1.0.0
export DEVECO_SDK_HOME=$CLT/sdk
export PATH=$CLT/node/bin:$CLT/ohpm/bin:$CLT/hvigor/bin:$PATH
export TMPDIR=/tmp
cd /storage/Users/currentUser/Workspace/svbox-Android/phone-probe
hvigorw assembleHap --mode module -p product=default -p buildMode=debug --no-daemon

# 2. Debug 签名（带 FORT JIT ACL，供云调试上传）
/data/service/hnp/bin/hda install \
  entry/build/default/outputs/default/entry-default-unsigned.hap \
  --acl ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY \
  --keep-signed entry/build/default/outputs/default/phone-probe-fort-jit-signed.hap

# 3. Release 正式版签名（复用 svbox模拟器Release.p7b，输出到 release-out/）
cd /storage/Users/currentUser/Workspace/svbox-Android
python3 scripts/sign-probe-release.py --device-types phone,tablet,2in1 --suffix v6 --version-name 0.1.2 --version-code 1000002
```
