# SVBox 内部版本日志（研发跟踪版）

> 本文档面向项目内部研发维护，记录各版本核心变更、关键缺陷根因与验证状态。面向应用市场/最终用户的精简日志请见 [CHANGELOG_RELEASE.md](CHANGELOG_RELEASE.md)。

---

## [0.2.0] (`1000200`) — 2026-12-06（多端合一首版：PC/平板 + 手机 0 敏感 ACL，本机全量实测通过，待 Stage 4 云真机验收）

### 1. Stage 1 存量 Bug 清零与底层功能补齐（7/7 已实现并本机实测通过）
- **[#1 GMS 下载管理状态不同步 & 缺统一管理入口] 已修复**
  - 根因：UI 进程（`org.svbox.android`）不直接运行 `AndroidRuntime::Start()`，`sandboxFiles_` 为空，导致 `native.isGmsAvailable()` 漏检沙箱已下载的 `gms_layer14`；且 `FirmwareManagerDialog` 未纳入 GMS/microG。
  - 修复：`AndroidRuntime::SetSandboxFiles()` + `EntryAbility.ets` 启动注入沙箱目录；`DeviceSettingsDialog.ets` 统一使用 `imageManager.probeItemStatus('gms_full' / 'gms_microg')` 探测并提供「下载 / 管理 GMS」直达入口；`FirmwareManagerDialog.ets` 新增「Google 服务扩展包（可选）」卡片组（`gms_full` / `gms_microg` 状态查看、下载校验与清理）。
- **[#2 自带 Files（`com.android.documentsui`）及游戏导入导出（SAF）白屏] 根因定位并彻底修复**
  - 根因：HongMeng 内核 `hidepid` 限制同进程组读取兄弟进程 `/proc/<pid>`（返回 `-ENOENT`）；`svbox` `vfs_ops.c` 先调用 `pb_resolve()` 导致 `openat("/proc/<pid>/stat")` 与 `status` 返回 `-ENOENT` → Android `system_server` 中 `ContentProviderHelper.isProcessAliveLocked()` 对所有存活 Provider 进程（`android.process.media`、`com.android.providers.media.module`、`com.google.android.gsf` 等）误判为死亡，循环打印 `Existing provider ... is crashing; detaching` 并触发每次 20s 超时，直接导致 Files 与游戏 SAF 导入导出白屏 60–120s。
  - 修复：在 `svbox`（`src/payload/logic/vfs_procfs.c` / `vfs_ops.c` / `vfs_bridge_internal.h`）实现纯通用 POSIX 的 `pb_proc_peer_call()` 回退：仅当宿主 `lstat("/proc/<pid>")` 失败时，用 `kill(pid, 0) == 0` 核验存活，结合 `mount_scratch/.pid_ids/<pid>` 与 `proctab` 合成标准 52 字段 `/proc/<pid>/stat`、`status`、`cmdline`、`comm` 及 `statx`/`faccessat`（`svbox` diff 保持 0 Android/HarmonyOS 耦合）。
  - 实测：PC `0.2.0` 自带 `Files` 冷启 **818 ms** 秒开并完整展示 `Downloads / HarmonyShare`，SAF `ACTION_OPEN_DOCUMENT` 选择器 **174 ms** 秒开；Phone `0.2.0` Tier 1S `Files` 冷启 **770 ms** 秒开，`hilog` 中 Provider 超时与 `is crashing; detaching` 为 **0**。
- **[#3 GMS 无法打开 & GSF 设备 ID 找不到/无法获取] 根因同上并补齐诊断引导**
  - 根因：同问题 #2 的 `/proc/<pid>` `hidepid` 误判导致 `Timeout waiting for provider com.google.android.gsf/10015` → `ANR in com.google.android.gms`。
  - 修复：`/proc` 兄弟进程回退直接根治 GSF Provider 超时与 GMS ANR；`GmsRegisterDialog.ets` 新增 3 项实时诊断状态胶囊（GMS 安装 / 设备运行 / GSF ID 就绪）与「刷新 ID」按钮（触发 `android.server.checkin.CHECKIN`）；`Index.ets` 设备菜单新增直达入口；同时补齐 `--ps enableGms true` 时 `gmsMode = 'full'` 同步。
  - 实测：PC `0.2.0` 完整 GMS 启动零 ANR、零 GSF 超时，成功读取真实 19 位 GSF 设备 ID（`3688514491110013516`），Google Play 商店 **442 ms** 正常打开并渲染登录页。
- **[#4 切换性能档位或冷重启偶发「系统核心意外退出」] 已修复并持续通过**
  - 根因与修复：`gpu/third_party/goldfish-opengl-r/system/gralloc/gralloc_old.cpp` `sHostCon->rcEncoder()` 并发竞态 + `gralloc_device_close` UAF + `QemuPipeStream` 4.5 MiB 初始缓冲（PC 9/9 + 本次 `0.2.0` PC/Phone 全程 0 新 faultlog，待 Stage 4 平板真机复测）。
- **[#5 鼠标滚轮 & 触摸板原生支持] 已端到端实现并实测通过**
  - NDK `napi_init.cpp` 通过 `OH_NativeXComponent_RegisterUIInputEventCallback(..., ARKUI_UIINPUTEVENT_TYPE_AXIS)`（`@since 12`）捕获宿主鼠标滚轮与触摸板轴事件；
  - `InputBridge::InjectAxisForDisplay()` 实现垂直/水平原生滚轮注入及触摸板双指捏合缩放（虚拟双指 `kPinchFingerA=9002`/`kPinchFingerB=9003`）；
  - `AndroidRuntime::ScrollInjectLoop()` 非阻塞合并转发至 `SvboxWmAgent` 新增 `INJECT_SCROLL <slot> <nx> <ny> <vscroll> <hscroll>`，通过原生 Android `MotionEvent.ACTION_SCROLL`（`SOURCE_MOUSE` / `AXIS_VSCROLL` / `AXIS_HSCROLL` / `setDisplayId`）注入。
  - 实测：在 Android Settings 列表发送 6 次 `INJECT_SCROLL 0 0.5 0.5 -3.0 0.0`，全部返回 `{"ok":true}`，前后截图对比列表平滑向下滚动（`Network & internet` → `Location / System / About phone`）。
- **[#6 兼容 HarmonyOS 6.1（API 23）] 已实现并编译通过**
  - `hap/build-profile.json5` 双 product（`default` / `phone`）均已降至 `compatibleSdkVersion: "6.1.0(23)"`（`minAPIVersion=60100023`），签名参数 `-compatibleVersion 23`；全量 ArkTS/NDK API 审计确认 0 处实质 API > 23 硬依赖。
- **[#7 应用中心刷新滞后 & 未就绪误点报错] 已修复**
  - `AppsPage.ets` 与 `Index.ets` 增加 `appsBootCompleted` 门控：未完成系统引导时拒绝缓存仅 1–2 个 Direct-Boot 占位项、1s 自动重拉并拦截误点提示「系统启动中，请稍候」。

### 2. Stage 2 多端合一 `.app`（单 AppID `org.svbox.android`，手机 0 敏感 ACL）
- 新增统一构建、合包、签名与自动化合规审计脚本 [build-unified-release-app.py](file:///storage/Users/currentUser/Workspace/svbox-Android/scripts/build-unified-release-app.py)（基于 `ohos_packing_tool pack --mode app` + `hap-sign-tool`）：
  - `entry-default.hap`：`deviceTypes=["2in1", "tablet"]`，含 WCM ACL（Tier 1 原生 `1.0×`），API 23，HNP=0；
  - `entry-phone.hap`：`deviceTypes=["phone"]`，**0 敏感 ACL**（仅 `INTERNET` / `FILE_ACCESS_PERSIST` / `KEEP_BACKGROUND_RUNNING`，剔除 WCM / FORT / 目录读写 / 剪贴板 / 相册写 / `statusBarView`），`-DSVBOX_PHONE_TARGET=1`（Tier 1S 签名 HSP 原生 `1.0×`），API 23，HNP=0；
  - `android14_core-phone.hsp`：`deviceTypes=["phone"]`，`deliveryWithInstall: false`，`strip: false`，1,365 个签名 ARM64 ELF / 2,360 条映射；
  - 支持 `SVBOX_PHONE_LOCAL_PC_TEST=1` 仅在本地测试时追加 `2in1` 声明（完全保持 0 敏感 ACL 与 `-DSVBOX_PHONE_TARGET=1` 一致环境）。

### 3. Stage 3 运行模式与文案梳理 + 手机 UI 优化 + 内置性能基准测试
- **运行模式与文案收敛**：明确拆分「显示模式」（`传统模拟器模式` / `应用融合模式`）与「执行引擎」（普通用户默认 `自动匹配（推荐）`，底层执行档位与 syscall 选项收纳至 `高级引擎选项（开发者）` 折叠区）。
- **手机端 UI 优化**：新增 [PhoneRuntimeHelper.ets](file:///storage/Users/currentUser/Workspace/svbox-Android/hap/entry/src/main/ets/common/PhoneRuntimeHelper.ets) 接入 `@kit.StoreKit` `moduleInstallManager` 按需检查/拉取 `android14_core` HSP；`EmulatorWindowPage.ets` 新增全屏无遮挡模式与可拖拽贴边**轻量悬浮控制球**（返回/桌面/多任务/旋屏/键盘/性能测试/退出）。
- **内置性能基准测试（5 项全链路）**：新增 [BenchmarkDialog.ets](file:///storage/Users/currentUser/Workspace/svbox-Android/hap/entry/src/main/ets/components/BenchmarkDialog.ets)（并在设备设置、设备菜单及运行页工具栏提供入口），一键测试 CPU 吞吐、内存带宽、顺序/小文件存储 I/O、应用冷/热启动、UI `dumpsys gfxinfo` 帧耗时并生成 `/10000` 综合评分与可复制报告。

### 4. 本机实测性能基准数据（`HAD-W32`，2026-12-06）
| 测试项 | PC `0.2.0` (`entry-default`, Tier 1 Native) | Phone `0.2.0` (`entry-phone` + `android14_core`, 0-ACL Tier 1S 零 WCM `exec_ok=0`) |
|---|---|---|
| **CPU 计算（64 MiB SHA-256）** | **395 MB/s** (`162 ms`, 4 核配置) | **386 MB/s** (`166 ms`, 达 Tier 1 的 `97.7%`) |
| **内存带宽（1024 MiB 吞吐）** | **8.75 GB/s** (`117 ms`) | **7.76 GB/s** (`132 ms`) |
| **存储顺序写（32 MiB `fsync`）** | **302 MB/s** (`106 ms`) | **246 MB/s** (`130 ms`) |
| **存储顺序读（32 MiB）** | **410 MB/s** (`78 ms`) | **356 MB/s** (`90 ms`) |
| **小文件 I/O（100 文件创建）** | **1,695 ops/s** (`59 ms`) | **1,563 ops/s** (`64 ms`) |
| **设置冷启动 / 热启动** | **777 ms / 86 ms** | **524 ms / 60 ms** |
| **自带 Files 冷启动（零白屏）** | **818 ms**（SAF 选文件 **174 ms**） | **770 ms** |
| **UI 渲染帧耗时 (`gfxinfo`)** | P50 **7 ms** / P90 **13 ms** / P95 **16 ms**，掉帧 **1.70%** (`3/176`) | P50 **5 ms** / P90 **9 ms** / P95 **11 ms**，掉帧 **0.51%** (`1/195`) |
| **故障日志 (`faultlogger`)** | **0** 崩溃 | **0** 崩溃 |

---

## [0.1.2] (`1000002`) — 2026-12-03（历史基线）
- 实现全端 `HNP=0` 静态 ELF 加载方案（`rawfile/svbox_guest.tar.gz` + `UserspaceExecStaticElf`）。
- 支持 Android 14（64 位及 32/64 位）Vulkan/GLES 渲染、120Hz 刷新率、音频/输入法/文件共享/多开与桌面多窗口模式。
- 完成手机端三档架构硬件探测（Mate X8 / MatePad Air Z / MateBook Pro）及 `phone-vm` Wasm JIT 底座验证。
