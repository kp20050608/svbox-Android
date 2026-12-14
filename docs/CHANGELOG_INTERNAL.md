# SVBox 内部版本日志（研发跟踪版）

> 本文档面向项目内部研发维护，记录各版本核心变更、关键缺陷根因与验证状态。面向应用市场/最终用户的精简日志请见 [CHANGELOG_RELEASE.md](CHANGELOG_RELEASE.md)。

---

## [0.2.0-rc2] — 2026-12-14（MT-SB Wave 5/6、Stage 3 Region-JIT 基础设施、分发策略调整与原生 Vulkan 顿挫定位）

### 1. 手机模式收尾：MT-SB Wave 5/6 + Stage 3 Region-JIT（`L3v2`）
- **MT-SB Wave 5 / Wave 6 引擎优化**（`musttail_engine.cpp`、`ota_rules.cpp`）：
  - 落地块链直连、IC 缓存、Top-6 Unity 3D NEON/FP 指令族、16 项 Return Address Stack（RAS）、标量宏指令融合（`ADRP+ADD/LDR`、`MOVZ+MOVK`、`CMP+B.cond`），`max_chain_blocks` 提升至 `8192`。
  - 《Petit Planet》720p 3D 实时世界稳态帧率由基线 **`4.00 FPS` 提升至 `10.89 FPS`**（`2.72×`，中位帧 `83.3 ms [12 FPS]`，最快帧 `66.7 ms [15 FPS]`，0 崩溃、0 花屏），`PROF_FB` 慢路径回退率压低 **4.44×**（`0.600% → 0.135%`）。
  - `SVBoxBench` 连续 2 轮 **9/9 bit-exact 校验通过**（`so_neon_codec=0.814 ms`、`so_fp_matrix=10.942 ms`、`so_mt_4t=28.531 ms [3.36×]`、`jni_200k=5.751 ms [34.78M/s]`、`arena_memcpy=35.16 GB/s`）。
- **Stage 3（`L3v2` Multi-Memory Region-JIT）基础设施与实测结论**（`hybrid_rpc_proto.h`、`wasm_aot_compiler.{h,cpp}`、`hybrid_jit_server.cpp`、`bridge_entry.cpp`）：
  - 升级 SPSC Aux 至 32 KiB + 12 KiB `mem1` 栈窗口直连读/写、8 字节粒度 diff 回写（`flushMem1WinBeforeCommit`，解决多线程并发栈帧覆盖问题）、修复向后 `BL`/`B`/`$bail` 有符号偏移截断（`i64.extend_i32_s`）。
  - **架构边界结论**：单循环重计算内核在 V8 TurboFan 中可达原生速度（`11.5 ms, slowMem=0`），但因鸿蒙 FORT 跨进程 SPSC 固定往返耗时 `15–40 µs`，而 Unity/IL2CPP 95%+ 热函数每隔 `1–15 µs` 即跨函数 `BL` 侧退出，开启动态单函数 L3v2 提升反而略降帧率（`9.98 vs 10.89 FPS`）。因此默认关闭动态单函数 L3v2（`kEnableDynamicMtsbL3v2 = false`），保留全部基础设施与「Wave 6 MT-SB + 离线 `.wcache` AOT」最优组合。

### 2. 原生 WCM 模式高画质 30 帧偶发顿挫根因定位（PC 端后续优化项）
- 已定位原生 WCM 模式（可稳满 30 帧高画质，但转视角/进新场景出现类着色器编译顿挫）的三处根因：
  1. **主因**：`gfxstream` `VulkanQueueSubmitWithCommands` 进程全局 `seqno`（`VkEncoder.cpp:5415` / `VkDecoder.cpp:173,4638`）导致后台线程 `OP_vkCreateGraphicsPipelines` 编译 Maleoon 916 管线（20–150 ms）期间，主渲染线程 `vkQueueSubmit` 死等 `wait:vkSeqno`，把异步着色器编译强行串行卡死主画面。
  2. **次因**：`ResourceTracker.cpp` 未暴露 `VK_EXT_pipeline_creation_cache_control` / `VK_EXT_graphics_pipeline_library`，无法跳过缓存未命中管线的同步等待。
  3. **辅因**：无 `GlDirectMem` 下 `AF_UNIX` 影子显存逐 4 KiB 页 `memcmp` 扫描 + Socket 传输（`apply_guest_patches.py:230-334`）在高画质大贴图 Staging 上传帧叠加瞬时峰值。

### 3. 分发策略调整
- 暂停手机端 0-WCM FORT 模式继续深度压榨，后续改为：**PC 端主攻应用市场上架（聚焦原生 WCM 体验与上述 Vulkan 管线防卡顿优化），手机端通过 GitCode 渠道独立分发**。

---

## [0.2.0] (`1000200`) — 2026-12-11（多端合一发版就绪：PC/平板原生 + 手机 0-WCM FORT 加速 + 硬件视频解码直通）

### 1. 手机模式 0-WCM + FORT 混合加速与性能攻坚（Wave 1 – Wave 6D）
- **FORT Wasm AOT + MT-SB 双引擎（`PICv14`）**：
  - 实现 `arm64_jit_core`（PIC Wasm AOT 编译器 + `.wcache` 持久化缓存 + 4 核 Worker Isolate 共享 4 GiB 零拷贝 memfd 窗 + 热点优先 Chunk 0）与进程内 `MT-SB` 超级块解释器。
  - 修复 `libil2cpp.so` 64 MiB 快照限制与脱壳快照（Timing B）内存 ELF `.eh_frame` 精确函数表解析，支持《炉石传说》等大型 Unity 3D 游戏与哔哩哔哩闭源库。
  - 实现 **4 GiB 零拷贝 Arena**（修复 `hybrid_exec.c` 非零 `hint` 匿名 `mmap` 拒载问题，并在 `hybrid_linker` 为未签名 `.so` 接管 `malloc/calloc/realloc/free` 落窗）。
  - 实现 **离线预签名 SVC 跳板**、**Android ART 原生 AOT 提速（`speed` 编译）** 与 **JNI 快路径优化**。
- **跨平台基准测试套件（`SVBoxBench`）**：
  - 新增 `bench_suite/` 同源跨平台性能测试套件（鸿蒙原生 CLI + Android APK），覆盖 CPU、内存、I/O、未签名 `.so` 算力、4 GiB Arena、ART Java、JNI、SQLite 与 GLES/Vulkan，含 9 项 bit-exact 校验。
  - 手机模式（`org.svbox.android.phonetest`，0-WCM + FORT + 离线 SVC）实测相对鸿蒙原生 / 卓易通比例（`9/9` bit-exact，0 崩溃）：
    - `CPU SHA-256`：`1811.02 MB/s`（鸿蒙原生 `100.7%`）｜`内存带宽`：`21.30 GB/s`（`117.0%`）｜`顺序写`：`822.61 MB/s`（`99.9%`）｜`顺序读`：`3630.95 MB/s`（`96.2%`）
    - `整数密集 (4M)`：`23.96 ms`（`99.6%`）｜`4 核并行 (4T)`：`29.72 ms`（`105.1%`）｜`Arena malloc/free`：`12.48 ms`（`88.8%`）｜`Arena mmap(hint)`：`9.48 ms`（`97.8%`）｜`Arena memcpy`：`33.40 GB/s`（`80.5%`）
    - `SQLite 200 事务`：`302.60 tx/s`（卓易通 `127.7%`）｜`GLES 填充率`：`7502.70 MPix/s`（`93.7%`）｜`GLES DrawCall`：`179.95 k/s`（`98.0%`）｜`ART Java (20M)`：`75.63–79.77 ms`（`79.4–83.8%`）｜`JNI 桥接 (200K)`：`5.84–6.85 ms`（`69.2–81.2%`）

### 2. Android 14 `MediaCodec (Codec2 HAL)` → 鸿蒙 `AVCodec Kit` 硬件视频解码直通 + GPU YUV 着色器
- **宿主 `AvcodecBridge`（`ohos_bridge/src/avcodec_bridge.cpp`）**：
  - 对接鸿蒙原生 `OH_VideoDecoder`（`OMX.hisi.video.decoder.avc` / `OMX.hisi.video.decoder.hevc`），通过 `/ipc/avcodec.sock` + `SCM_RIGHTS` 8 槽位共享 `memfd` 帧环传输解码帧，并实时输出 `/ipc/avcodec_status.json`。
- **预签名 Android 14 Codec2 HIDL 服务（`codec2_hal/svbox_codec2_service.cpp`）**：
  - `-nostdlib` 独立编译，向 `hwservicemanager` 注册 `android.hardware.media.c2@1.2::IComponentStore/default`，以 `hw-accelerated=1, vendor=1, software-only=0, rank=1` 暴露 `c2.svbox.avc.decoder` 与 `c2.svbox.hevc.decoder`。
  - 修复 `SimpleC2Component` `enable_shared_from_this::__weak_this_` 初始化与 `std::__1::function` SBO `DefaultIntfDeleterClosure` ABI；`fetchGraphicBlock` 使用纯 `C2MemoryUsage::CPU_WRITE (4ULL)`。
- **GPU 硬件 YUV 着色器与零回读（`gralloc_old.cpp` + `renderControl_enc.cpp`）**：
  - 根因定位：此前无 Goldfish DMA 时，`gralloc_old.cpp` 在 `lock` 阶段做 6.2 MB `rcReadColorBuffer()` 回读，在 `unlock` 阶段跑标量 `yuv420p_to_rgb888()` 并传 6.2 MB RGB888，导致哔哩哔哩播放页仅 `10.0 fps`（顶栏 `4/60Hz`，最大抖动 `249 ms`）。
  - 修复：为 `YCbCr_420_888` / `YV12` 创建 `GL_RGBA8` + `FRAMEWORK_FORMAT_YUV_420_888` ColorBuffer，通过 `rcUpdateColorBufferWithSize_enc` 直传原始 YUV（带宽减半）交由宿主 Maleoon GPU `YUVConverter` 着色器转色，并针对写独占 Codec2 `C2GraphicBlock::map()` 跳过 `rcReadColorBufferYUV` 回读。
- **实测结果**：
  - 1080p60 高码率（64.8 Mbps）Surface 模式：`c2.svbox.avc.decoder` `532.28 ms`（`169.1 fps`）vs `c2.android.avc.decoder` `1202.99 ms`（`74.8 fps`），硬解吞吐达软解的 `226.1%`。
  - 哔哩哔哩真机播放页 `SurfaceView`：从 `10.0 fps`（`median 95–120 ms, max 249 ms`）提升至 **`28.4–29.5 fps`**（`median 33.4–33.5 ms, p90 36.0–49.4 ms, max 72.1 ms`），VPU+IPC 单帧仅 `0.57–0.60 ms`，`0` 错配日志、`0` 崩溃。

### 3. 手机模式窗口限制与全量中英文文案梳理
- **手机模式限制仅支持「传统模拟器（独立窗口）」**：
  - 在 `DeviceProfile.ets` 新增 `isPhoneStandaloneOnlyMode()` / `supportsFreeformAppWindow()` / `supportsMultiOpenWall()` 统一门控（覆盖 `phoneTargetBuild` 与手机/折叠屏形态）。
  - `InstanceModel.ets` 强制手机模式所有实例使用 `runMode='emulator'`、`displayHost='standalone'`、`fusionDeviceId=''`。
  - `Index.ets` / `AppsPage.ets` / `EmulatorWindowPage.ets` / `AppWindowAbility.ets`：隐藏「拆出独立窗口」「多开墙」「自由窗口」及桌面快捷方式入口；在应用中心点击应用自动在传统模拟器独立窗口中打开并执行 `LAUNCH_APP 0`；`AppWindowAbility` 增设兜底重定向。
  - `GlobalSettingsDialog.ets` / `DeviceSettingsDialog.ets` / `CreateInstanceDialog.ets`：手机模式下清晰说明当前仅支持传统模拟器独立窗口，自由窗口 / 应用融合模式将在后续版本开放。
- **UI 文案与 i18n 整理**：
  - 补全 `AppsPage.ets` 与 `BenchmarkDialog.ets` 剩余中英文 `tr()` 本地化；清理用户界面中的底层研发术语（`1.0×` / `零 JIT` / `WCM/W^X` / `phone-probe` / `gfxstream` / 过期拦截提示），统一展示「传统模拟器（独立窗口）」「应用融合（自由窗口）」「FORT 混合加速」。

### 4. Stage 1 存量缺陷修复与多端基础设施（已合入 `0.2.0`）
- **[#1 GMS 下载管理与统一入口]** `AndroidRuntime::SetSandboxFiles()` + `FirmwareManagerDialog` 纳入 `gms_full` / `gms_microg`。
- **[#2 自带 Files 及 SAF 导入导出白屏]** `svbox` `pb_proc_peer_call()` 解决 HongMeng `hidepid` 兄弟进程 `/proc/<pid>` 误判，Files 冷启 `770–818 ms` 秒开。
- **[#3 GMS / GSF ID 异常]** 同步根治 GSF Provider 超时与 GMS ANR，`GmsRegisterDialog` 新增 3 项状态胶囊与一键刷新。
- **[#4 切档/冷重启稳定性]** 修复 `gralloc_old.cpp` `rcEncoder()` 竞态、`gralloc_device_close` UAF 与 `QemuPipeStream` 缓冲。
- **[#5 原生鼠标滚轮 & 触摸板]** NDK `ARKUI_UIINPUTEVENT_TYPE_AXIS` → `InputBridge` → `SvboxWmAgent` `INJECT_SCROLL` 端到端打通。
- **[#6 兼容 HarmonyOS 6.1（API 23）]** 双 product 下调至 `compatibleSdkVersion: "6.1.0(23)"`。
- **[#7 应用中心未就绪误点拦截]** `appsBootCompleted` 门控与自动重拉。
- **[多端合一 `.app` 构建]** `scripts/build-unified-release-app.py` 统一产出 `entry-default.hap`（PC/平板）+ `entry-phone.hap` + `android14_core-phone.hsp`（手机端）。

---

## [0.1.2] (`1000002`) — 2026-12-03（历史基线）
- 实现全端 `HNP=0` 静态 ELF 加载方案（`rawfile/svbox_guest.tar.gz` + `UserspaceExecStaticElf`）。
- 支持 Android 14（64 位及 32/64 位）Vulkan/GLES 渲染、120Hz 刷新率、音频/输入法/文件共享/多开与桌面多窗口模式。
- 完成手机端三档架构硬件探测（Mate X8 / MatePad Air Z / MateBook Pro）及 `phone-vm` Wasm JIT 底座验证。
