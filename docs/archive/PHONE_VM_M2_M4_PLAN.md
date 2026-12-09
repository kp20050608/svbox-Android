# SVBox 手机端虚拟化引擎（`phone-vm`）M2 → M4 推进计划与上下文锚点

> **适用范围**：上下文压缩（`/compact`）后的持久化工程锚点。  
> **总策略**：本阶段 Goal 连续打通 **M2 → M3 → M4**（本机 HarmonyOS PC 秒级自签名 CLI 迭代 + 本机 HAP 测 Tier 2，验收标准全部可自动化复现）；**M5（Tier 2 多块 Wasm JIT + WasmCache + GPU/Vulkan HLE）** 与 **M6（手机端双 HAP 打包与 Mate X8 桌面真机打磨）** 分别留给后续两次独立 `/goal`。

---

## 1. 铁律与红线（绝对不可违背）

1. **0 修改容器原则**：`/storage/Users/currentUser/Workspace/svbox-Android/rootfs14/` 只读挂载/读取，**严禁修改** guest `bionic`、`linker64`、`init`、`/system` 内任何二进制或库。
2. **零影响 PC/平板主线**：不改动 `/storage/Users/currentUser/Workspace/svbox` PC 主线二进制与 `SVBox 0.1.2` PC/平板逻辑（可只读参考 `svbox/payload/`、`svbox/path/` 的 syscall/VFS/binder 规则，但代码全部落在 `svbox-Android/phone-vm/` 及手机适配层）。
3. **手机 `normal_hap` 硬性沙盒约束（Mate X8 实测锁定）**：
   - 宿主零 `PROT_EXEC`（手机内核无视 `ALLOW_WRITABLE_CODE_MEMORY`，任何自定义可执行页必 `EINVAL`）。
   - `clone3` 与 `unshare` 触发 `SECCOMP_RET_KILL (sig31)`：**客机 `clone3` 必须返回 `-ENOSYS`**（让 bionic 自动回退 `clone`），永不可透传到宿主内核。
   - `/proc/self/auxv` 不可读（`EACCES`），必须使用内存态 `getauxval()` + `AT_CLKTCK=100` 兜底；`/proc/stat`、`/proc/uptime`、`/proc/filesystems`、`/proc/net/tcp` 均需在 `GuestVfs` 中虚拟化。
   - 手机 `normal_hap` 禁止 `symlink(2)` 与 `link(2)`（`EACCES`），`GuestVfs` 必须内建虚拟软链解析（兼容物化文件与只读 `rootfs14/` 内既有软链）。
   - 宿主机无 `/tmp`（正式版 `ENOENT`），所有临时文件/FIFO/Unix socket 必须放可配置 `tempDir`。
   - 手机已实测 100% PASS：`fork()`、`memfd` 别名映射、`127.0.0.1` TCP、`SCM_RIGHTS`、Vulkan 1.4 (`Maleoon 955`)、JSVM Wasm JIT (`ALLOW_EXECUTABLE_FORT_MEMORY`)。
4. **安全与环境约束**：不打印/提交 `signing-release/` 或 `release-out/` 密钥；不执行 `sudo`；修改 native C++ 后务必清理 `entry/build/default/{outputs,intermediates/package,intermediates/stripped_native_libs}`。

---

## 2. 已有基线（M1 已在 Mate X8 真机双档位 PASS）

- **参考文档**：
  - [PHONE_ADAPTATION_PROBE_REPORT.md](PHONE_ADAPTATION_PROBE_REPORT.md)（4 设备正式版深度探针 + M1 Mate X8 真机数据）
  - [PHONE_THREE_TIER_DESIGN.md](PHONE_THREE_TIER_DESIGN.md)（v1.0 三层引擎架构）
- **M1 Mate X8 真机基线**（2026-12-03，`release-out/phone-probe-m1-fort-debug-signed.hap`）：
  - Tier 3 (`Zero-JIT musttail`): `64.08 ms` (`127.8 MIPS`), `exit=0`, `8,191,452` insns, `25` svcs
  - Tier 2 (`JSVM Wasm JIT DBT`): `15.92 ms` (`514.4 MIPS`, **`4.02x` 提速**), `stdoutMatch=YES`
- **当前 `phone-vm/` 代码布局**：
  - `include/phone_vm/{cpu_state.h, guest_space.h, elf_loader.h, syscall_router.h, arm64_decoder.h, executor.h}`
  - `src/{guest_space.cpp, elf_loader.cpp, syscall_router.cpp, arm64_decoder.cpp, tier3_musttail.cpp, tier2_wasm_dbt.cpp, phone_vm.cpp}`
  - `tests/{m1_guest_elf.c, m1_guest_elf_bytes.h, test_m1_runner.cpp}`

---

## 3. 本机 HarmonyOS PC（`HAD-W32`）秒级开发与测试命令

1. **CLI 自签名秒级回归（Tier 3 + 全功能验证，2~5 秒一轮）**：
   ```bash
   CLT=/data/service/hnp/hmos-clt.org/hmos-clt_1.0.0
   LLVM=$CLT/sdk/default/openharmony/native/llvm/bin
   SIGN=$CLT/sdk/default/openharmony/toolchains/lib/binary-sign-tool

   # 编译 runner（示例）
   # ... cmake / clang++ ...

   # 剥离 .codesign 后自签名（不可原地覆写）
   $LLVM/llvm-objcopy -R .codesign phone-vm/build/test_m2_runner phone-vm/build/test_m2_runner.clean
   $SIGN sign -inFile phone-vm/build/test_m2_runner.clean -outFile phone-vm/build/test_m2_runner.signed -selfSign 1
   ./phone-vm/build/test_m2_runner.signed
   ```
2. **本机 HAP 直装测 Tier 2 JSVM Wasm JIT**：
   ```bash
   PORT=$(param get persist.hdc.port | tr -d '[:space:]')
   /data/service/hnp/bin/hda install <unsigned.hap> \
     --acl ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY \
     --target "127.0.0.1:${PORT}"
   aa start -b org.svbox.phoneprobe -a EntryAbility
   ```
3. **本机只读镜像路径**：`/storage/Users/currentUser/Workspace/svbox-Android/rootfs14/`  
4. **只读参考实现（`svbox` Android 14 syscall/binder/propd/procfs）**：`/storage/Users/currentUser/Workspace/svbox/{payload,path,loader}/` 与 `/storage/Users/currentUser/Workspace/svbox-Android/{binderd,propd,netd,hap/entry/src/main/cpp/android_runtime.cpp}`

---

## 4. 本次 Goal 里程碑分解（M2 → M3 → M4）

### Milestone M2：动态链接 ELF + `linker64` + `bionic` 完整跑通
**验收目标（本机 CLI 100% 自动化通过，并保留 M1 回归全绿）**：
1. 直接从只读 `rootfs14/` 执行未修改 Android 14 动态链接 ELF：
   - `/system/bin/toybox uname -a` → 输出合法 Linux/aarch64 信息，`exit=0`
   - `/system/bin/toybox ls /system/bin` → 正常列出目录，`exit=0`
   - `/system/bin/sh -c "echo M2_SH_OK && id && uname -m"` → 正常输出，`exit=0`
2. **关键模块**：
   - `elf_loader.cpp`：支持 `PT_INTERP` 加载 `/system/bin/linker64` + 主 PIE ELF 重定位基址，完整填好 `AT_BASE / AT_ENTRY / AT_PHDR / AT_PHENT / AT_PHNUM / AT_RANDOM / AT_PAGESZ / AT_UID..AT_EGID / AT_CLKTCK / AT_HWCAP`，入口跳转至 `linker64`。
   - `guest_vfs.h/.cpp`：只读挂载 `rootfs14/` 为客机 `/`，读写 overlay（`dataDir` / `tempDir`）映射 `/data`、`/tmp`、`/dev`、`/proc`；支持软链递归解析（含 `/system/bin/linker64 -> /apex/com.android.runtime/bin/linker64` 等绝对软链）；支持 guest FD 表与文件 `mmap(fd, prot, flags, offset)`。
   - `syscall_router.cpp`：补齐 `bionic`/`linker64` 启动必需 syscall（`openat`, `close`, `read`, `pread64`, `write`, `writev`, `lseek`, `fstat`, `newfstatat`, `statx`, `readlinkat`, `getdents64`, `getcwd`, `chdir`, `faccessat`, `fcntl`, `dup`, `dup3`, `ioctl`, `prctl`, `set_tid_address`, `set_robust_list`, `rt_sigprocmask`, `rt_sigaction`, `sigaltstack`, `madvise`, `getuid/geteuid/getgid/getegid/gettid/getppid`, `futex`, `clone3 -> -ENOSYS`）。
   - `arm64_decoder.cpp` + `tier3_musttail.cpp`：根据 `linker64`/`libc.so`/`toybox`/`sh` 实跑遇到的未译指令按需补齐（特别是 `TPIDR_EL0` TLS、`PRFM`、`bionic` SIMD 字符串指令如 `CMEQ`/`UMINV`/`UMAXV`/`SHRN`/`LD1`/`ST1`、FP/NEON 基础指令、原子指令）。

### Milestone M3：完整常用 ARM64 ISA + 多线程 + 多进程 + 信号分发
**验收目标（本机 CLI 自动化通过）**：
1. **指令集健壮性**：补齐 `bionic` + Android C++ 服务 + ART 所需的核心 ARM64 指令（含 `LDAXR/STLXR/LDXR/STXR/CLREX` 独占访存、LSE `CAS/CASAL/LDADD/SWP/LDCLR/LDSET`、完整标量浮点 `FMOV/FADD/FSUB/FMUL/FDIV/FCMP/FCSEL/FCVT/SCVTF/UCVTF`、常用 ASIMD 向量指令）。
2. **多线程 (`clone(CLONE_VM | CLONE_THREAD)`)**：
   - 使用宿主 `std::thread` 承载客机线程，共享同一 `GuestSpace`（含 `GuestVfs` FD 表与虚拟页表锁），每线程独立 `Arm64CpuState`（独立 `TPIDR_EL0` / `SP` / `tid`）；
   - 完整实现 `futex`（`FUTEX_WAIT / FUTEX_WAKE / FUTEX_WAIT_BITSET / FUTEX_WAKE_BITSET / FUTEX_REQUEUE`，直接利用 `GuestSpace` 共享内存的宿主真实地址调用宿主 `futex`！零轮询、真阻塞唤醒）。
3. **多进程 (`fork` / `vfork` / `clone(SIGCHLD)` + `execve` + `wait4`)**：
   - 利用手机与 PC 均 100% PASS 的宿主 `fork()`，为每个客机子进程独立承载一套 `GuestSpace`（子进程 `fork` 后 COW/拷贝客机页或复制 `memfd`），支持管道 `pipe2` + `execve` + `wait4`（验证 `/system/bin/sh -c "toybox echo hello | toybox tr a-z A-Z"` 跨进程管道输出 `HELLO`！）。
4. **信号与异常分发**：
   - 支持 `rt_sigaction` / `rt_sigprocmask` / `rt_sigreturn` / `tkill` / `tgkill`；
   - `GuestSpace` 软页表检测到空指针/无权限访存时，可构建客机 `ucontext_t` + `siginfo_t` 帧并精准投递 `SIGSEGV` 到客机信号处理函数（为后续 ART 隐式空指针检查 & GC 读屏障铺路），并用单元测试验证客机捕获 `SIGSEGV` 并修改 `pc` 恢复执行成功。

### Milestone M4：对齐 `svbox` Android 14 Syscall 桥 + 宿主原生守护库 + 启动 Android 核心服务
**验收目标（本机 CLI 自动化通过，验证至 `servicemanager` + `hwservicemanager` + `SurfaceFlinger` / `zygote64` 级联）**：
1. **宿主守护进程库化（零 VM 开销）**：将 `svbox-binderd`、`svbox-propd`、`svbox-net` 封装为可直接 `fork()` + C 入口调用的原生库（不破坏原 CLI 编译），手机上作为 HAP 内置签名 `.so` 全速原生运行。
2. **Android 14 Syscall 桥（参考 `svbox/payload/`）**：
   - `/dev/binder`、`/dev/hwbinder`、`/dev/vndbinder` 虚拟设备节点 + `ioctl(BINDER_WRITE_READ / BINDER_VERSION / BINDER_SET_MAX_THREADS / BINDER_SET_CONTEXT_MGR)` 桥接到 `svbox-binderd` Unix socket；
   - `/dev/__properties__` 与属性 socket 桥接到 `svbox-propd`；
   - `ashmem` / `memfd`、`epoll_create1/epoll_ctl/epoll_pwait`、`eventfd2`、`timerfd_*`、`socket/bind/connect/listen/accept4/sendmsg/recvmsg`（含 guest↔host FD 转换与 `SCM_RIGHTS`）、虚拟 `/proc`（`/proc/self/maps`、`/proc/self/status`、`/proc/self/cmdline`、`/proc/stat`、`/proc/cpuinfo`、`/proc/meminfo`）。
3. **本机端到端 Android 14 服务验证**：
   - 启动 `svbox-propd` + `svbox-binderd`（原生进程）+ `phone-vm` 内运行未修改的 Android 14 `servicemanager` 与 `hwservicemanager`；
   - 在 `phone-vm` 内运行未修改的 `/system/bin/service list` 通过真实 Binder IPC 成功查询到注册服务；
   - 推进拉起 `surfaceflinger` 与 `zygote64`，定位并打通至 `zygote64` 完成预加载/拉起 `system_server`（或明确记录每一阶段进入 M5 性能加速前的真实状态与阻塞点）。

---

## 5. 后续两次独立 Goal 边界（本次不越界做完）

- **Goal 2（M5）**：Tier 2 多基本块/函数级 Wasm DBT + `return_call_indirect` 块链 + Wasm 内 `svc` import 回调 + 磁盘 `WasmCache` 持久化 + 本机 HAP Tier 2 全链路提速 + GPU/Vulkan HLE 对接。
- **Goal 3（M6）**：手机端双 HAP 正式/调试打包（PC/平板 `ALLOW_WRITABLE_CODE_MEMORY` vs 手机 `ALLOW_EXECUTABLE_FORT_MEMORY`）+ 内存预算优化 + Mate X8 真机亮屏进 Android 14 桌面与打开 APK 验收。

---

## 6. M2→M4 实测验收记录（已完成，2026-12-03）

所有测试均在 HarmonyOS PC（`HAD-W32`，API 26，aarch64）上以**零宿主 `PROT_EXEC`**、**零修改 `rootfs14/`**、**`clone3` 恒返 `-ENOSYS`** 约束下通过自签名 CLI 自动化验证：

### 6.1 回归与里程碑验收结果
| 里程碑 | 测试项 | 实测结果 | 关键指标 |
|---|---|---|---|
| **M1 回归** | `test_m1_runner.signed m1_guest_elf` | **PASS** | `exit=0`, `54.63ms`, `8,191,452` insns, `25` svcs |
| **M2** | `M2_TOYBOX_UNAME` (`/system/bin/toybox uname -a`) | **PASS** | `exit=0`, `150.28ms`, `13.78M` insns, `689` svcs |
| **M2** | `M2_TOYBOX_LS` (`/system/bin/toybox ls /system/bin`) | **PASS** | `exit=0`, `199.34ms`, `16.38M` insns, `4,832` svcs |
| **M2** | `M2_SH_ECHO_ID_UNAME` (`/system/bin/sh -c "echo M2_SH_OK && id && uname -m"`) | **PASS** | `exit=0`, `438.74ms`, `uid=0(root)`, `aarch64` |
| **M3** | `M3_ISA_MT_FUTEX_SIGSEGV`（独占+LSE原子 / FP+ASIMD / 4线程 `clone`+`futex` / `SIGSEGV` `ucontext_t` 恢复） | **PASS** | `exit=0`, `10.29ms`, `ATOMICS_OK FP_SIMD_OK MT_FUTEX_OK sum=100000 SIGSEGV_RECOVER_OK` |
| **M3** | `M3_SH_PIPE_ECHO_TR` (`toybox echo hello \| toybox tr a-z A-Z`) | **PASS** | `exit=0`, `250.84ms`, stdout=`HELLO` |
| **M3** | `M3_SH_3STAGE_PIPELINE` (`printf \| sort \| tr`) | **PASS** | `exit=0`, `260.61ms`, stdout=`A\nB\nC\n` |
| **M4** | `M4_HOST_DAEMONS`（原生库化 `svbox-propd` + 3× `svbox-binderd`） | **PASS** | 原生进程启动就绪；原独立 CLI 编译零破坏 |
| **M4** | `M4_GETPROP_PROPD` (`/system/bin/getprop ro.product.cpu.abi`) | **PASS** | `exit=0`, `83.03ms`, 读活体共享内存 trie -> `arm64-v8a` |
| **M4** | `M4_SERVICEMANAGER_ALIVE` (`servicemanager` + `hwservicemanager`) | **PASS** | `sm_alive=1`, `hwsm_alive=1`（均进入 Binder Looper） |
| **M4** | `M4_NETD_BINDER_REG`（原生 `svbox-netd` 向 VM 内 `servicemanager` 注册） | **PASS** | `netd_registered=1`（11 个服务全部注册成功） |
| **M4** | `M4_SERVICE_LIST_BINDER_IPC` (`/system/bin/service list`) | **PASS** | `exit=0`, `1014.13ms`, 真实跨进程 Binder IPC 列出全部 12 个服务（含 `manager`/`netd`/`dnsresolver`/`vold`/`media.audio_*`） |
| **M4** | `M4_SERVICE_CHECK_NETD` (`/system/bin/service check netd`) | **PASS** | `exit=0`, `191.76ms`, `Service netd: found` |

### 6.2 M4 级联探针实测状态与 M5 交接清单
- **`/system/bin/surfaceflinger`**：
  - **已打通至**：完整通过 `linker64` + 80+ 动态库重定位（含 Clang CFI 影子页 `mremap(MREMAP_FIXED)`）、`libbinder`/`libgui`/`librenderengine` 初始化、`sched_get_priority_max/min` 调度初始化，进程持续存活（`alive_after_4000ms=1`，零崩溃/零未实现指令），最终准确停在 EGL/GLES 驱动发现阶段：`couldn't find an OpenGL ES implementation, make sure one of persist.graphics.egl, ro.hardware.egl and ro.board.platform is set`。
  - **M5 交接项**：对接 `ro.hardware.egl` / 渲染属性与 GPU/Vulkan/GLES HLE 桥及 HWC/Composer HAL 服务。
- **`/system/bin/app_process64` (`zygote64`)**：
  - **已打通至**：修复 Linux `argv`/`envp` 升序栈布局后完全越过 `setproctitle` 栈初始化，完整加载 `libandroid_runtime.so`/`libart.so`/`libicuuc.so`/`libcrypto.so`，无崩溃执行 **147,658,775 条 ARM64 指令、9,846 次 syscall** 深入 ART 运行时初始化（零 SIGSEGV、零未实现指令），在精简测试 `BOOTCLASSPATH` 下正常退出（`code=127`）。
  - **M5 交接项**：接入完整 Android 14 `BOOTCLASSPATH`/`DEX2OATBOOTCLASSPATH`、`/data/dalvik-cache` 与 `zygote` socket，并启用 **Tier 2 多基本块 Wasm DBT + `WasmCache`** 将 ART 启动与预加载提速至手机可交互帧率。

---

## 7. M5 实测完成记录（2026-12-03，HarmonyOS PC 本机验证）

> 详细数据见 [PHONE_VM_M5_REPORT.md](./PHONE_VM_M5_REPORT.md)。

- **Tier 2 多基本块 Wasm DBT + `WasmCache`（本机 FORT-ACL HAP 5/5 PASS）**：
  - 实现 CFG Region 发现、`return_call_indirect` 跨块链式跳转、纯 `i32` ABI 内联 `env.svc` / `env.memLoad` / `env.memStore` 回调、TBI0 + HighRegion 回退及 `WasmDiskCache` 原子磁盘缓存。
  - `M5_MULTIBLOCK_TIER2_COLD`：`69.69 ms`（99.999% 基本块在 Wasm 内执行，`892,243` 次 `return_call_indirect` 跳转，`88` 次 `env.svc` 回调，落盘 `62,544 B` / 6 文件）。
  - `M5_MULTIBLOCK_TIER2_WARM`：**`38.49 ms`（`244.9 MIPS`，较 Tier 3 `72.80 ms` 提速 `1.89×`，6/6 `WasmCache` 100% 命中，冷→热提速 44.8%）**。
- **Host GPU / Vulkan / GLES HLE + `SurfaceFlinger` + `BootAnimation` + `Zygote64`（`test_m5_runner.signed` 7/7 PASS, `fails=0`）**：
  - `HostGpuBridge` 动态加载 `libgfxstream_host.so`（Maleoon 916 Vulkan 1.2.309 + GLES 3.2），只读 VFS Overlay 挂载 Guest GPU 库（`rootfs14/` 零改动）。
  - 未修改 Android 14 GLES3 + Gralloc + HWC2、Vulkan 1.2 `vkCmdCopyBuffer`、`SurfaceFlinger`（64 shaders + Display 0 120Hz + Binder 注册）、`bootanimation` GPU 上帧（`framesPosted=1`）及 `app_process64` (`Zygote64` `boot.art` @ `0x6f433000` + `CollectorTypeCC` GC + ICU 加载) 全部实测通过。
- **回归与合规审计**：M1–M5 全量 CLI 回归 0 失败、独立守护进程 CLI 构建通过、`phone-probe` HAP 恢复 `org.svbox.phoneprobe` 构建通过、零宿主 `PROT_EXEC`、零 `rootfs14/` 修改。
- **下一步（M6）**：接入 `XComponent`/`OHNativeWindow` 上屏与触控输入、在 HAP 内以 Tier 2 + `WasmCache` 拉起 `Zygote64` → `system_server` → Launcher、完成 Mate X8 真机双 HAP 打包验收。

---

## 8. M6 实测完成记录（2026-12-04，主 HAP 三档融合与双 HAP 打包）

> 详细数据见 [PHONE_VM_M6_REPORT.md](./PHONE_VM_M6_REPORT.md)。

- **通用 `--vdev` 字符设备代理与 `InputBridge` 触控 E2E**：`phone-vm` 新增 `VfsCharVdev` + `kCharVdev` open/ioctl 代理，`test_m6_runner.signed` 实测 `M6_EVDEV_INPUT_BRIDGE_E2E` **PASS (`32.07 ms`, `svbox-touchscreen`, `touch=(360,640)`)**；补全虚拟 `ld.config.txt` 全部 Android 14 APEX 库路径后 `Zygote64` 通过 `libadbconnection.so` + `InitDefaultPublicLibraries` 顺利进入 `ZygoteInit`。
- **主 HAP (`hap/`) 三档融合**：新增 `phone_vm_bridge.h/.cpp` 接入 `AndroidRuntime`、`DaemonManager`、`napi_init.cpp` 与 ArkTS UI 档位徽章（`Tier 1 原生` / `Tier 2 Wasm JIT` / `Tier 3 零 JIT`），手机模式复用 `GfxstreamBridge`（`XComponent` 零拷贝上屏）与 `InputBridge`，全量守护进程内嵌原生运行，PC/平板主线零改动。
- **同 AppID 双 HAP 打包与活体实测**：`product=phone`（`deviceTypes=["phone"]`, `ALLOW_EXECUTABLE_FORT_MEMORY`, `16.99 MB`, `HNP=0`）与 `product=default`（`deviceTypes=["2in1","tablet"]`, `ALLOW_WRITABLE_CODE_MEMORY`）双双构建并通过自动化审计；活体 Phone HAP 在本机携带 FORT ACL 启动实测成功选定 `tier2_wasm_jit` 且零崩溃；M1–M6 全量回归 0 失败。
