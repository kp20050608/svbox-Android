# SVBox 演进路线图与架构决议（0.2.0 → 0.3.0 FORT 混合 JIT → `svboxl` 复用）

> **更新日期**：2026-12-06  
> **配套跨项目经验手册**：[HARMONYOS_HYBRID_NATIVE_WASM_PLAYBOOK.md](HARMONYOS_HYBRID_NATIVE_WASM_PLAYBOOK.md)（沉淀供 `svbox-Android` 与后续 Linux 版 `svboxl` 共同复用）  
> **当前发布版本**：`0.2.0 (1000200)` — **PC/平板 + 商用 0 敏感权限云手机均已实机启动成功并达到 1.0× 原生性能**  
> **首版发布形态**：单 AppID（`org.svbox.android`）单一 `.app` 多端合包（API 23，符合 [faqs-access-control-24](https://developer.huawei.com/consumer/cn/doc/harmonyos-faqs/faqs-access-control-24)）：
> - `entry-default.hap`：`["2in1", "tablet"]`，WCM ACL，**原生运行（Tier 1 `1.0×`）**；
> - `entry-phone.hap`：`["phone"]`，**0 敏感 ACL**，**原生运行（Tier 1S `1.0×`）**；
> - `android14_core-phone.hsp`：`["phone"]`，`deliveryWithInstall: false`，`strip: false`，收录 **1,376 个官方签名 ARM64 ELF**（含 7 个系统/APEX APK 的 15 个内嵌 `.so` 切片，共 2,385 条映射）；
> - 本机并存联调包：`phoneLocal` 产品（`org.svbox.android.phonetest`，「SVBox 手机测试」，`["phone", "2in1"]`，0 敏感 ACL），可在 PC 本机与主包并存，100% 复现商用 0-WCM 手机内核约束。

---

## 一、核心架构定型（已收口）

经过真机与商用云手机实测验证，产品与底层架构正式收口为 **「两模式 + 四级库直通 + 坚盾纯原生」**：

1. **对外仅保留两种清晰模式**
   - **原生运行（Pure Native）**：
     - PC / 平板：Tier 1 全原生 `1.0×`；
     - 手机无 FORT / **坚盾守护模式**：Tier 1S 官方签名 HSP 纯原生 `1.0×`（**完全无 JIT**；系统、AOT 框架、纯 Java/Kotlin 应用与签名直通库满血原生运行；遇到未签名私有 `.so` 直接拒绝并在 UI 弹出清晰提示，绝不崩溃、不切全机慢速模拟器）。
   - **混合 JIT（Hybrid Native + FORT Wasm JIT）**（手机获批 `ALLOW_EXECUTABLE_FORT_MEMORY` 后的主力模式）：
     - Android 系统底座（99% 代码）保持 **Tier 1S 原生 `1.0×`**；
     - 第三方原生共享库走 **四级瀑布加速**：
       1. **L1 精确哈希整库直通** → `1.0×` 原生；
       2. **L2-A 轻量稳定开源库原生签名 HSP**（`libc++_shared`/`zlib`/`zstd`/`lz4`/`libpng`/`libjpeg`/`libwebp`/`sqlite3`）→ `1.0×` 原生（坚盾模式也生效）；
       3. **L2-B 重型/多版本开源库源码级编译 `.wasm`**（FFmpeg 4/5/6/7、OpenSSL 1.1/3.x、Lua 5.1/5.3/5.4、FreeType、OpenAL 等，`clang --target=wasm32 -msimd128 -O3` + `OH_JSVM` FORT + `WasmCache`）→ **~0.85×–0.95× 近原生**，零 HSP 体积膨胀、可按需下发与热更新；
       4. **L3 闭源私有 `.so`（Unity `libil2cpp.so` / `libunity.so` / App 私有 JNI）与热 `.odex`** → 进程内 `mmap(RX)` 拦截 + GOT/PLT 跳板 + `4 GiB memfd Memory 0` 共享窗 + **`OH_JSVM` ARM64→Wasm DBT + `WasmCache`**（~0.75×–0.85×）。
     - 轻量解释器仅作为进程内极简兜底，不再作为独立用户模式对外暴露。

---

## 二、已完成里程碑（`0.2.0` Release）

- **Stage 1（PC / 平板稳定与功能补齐）✅**：`gralloc_old` 竞态清零、GMS/GSF 完整跑通、自带 Files 与游戏导入导出秒开（`pb_proc_peer_call`）、鼠标滚轮与触控板原生滚动、API 23 兼容、应用中心刷新修复。
- **Stage 2（多端合一 `.app` 与 0-ACL 手机签名直行）✅**：单 `.app` 自动化打包/签名/5 项审计；实现 `svbox` 通用 `--ro-file-map` 4 列字节区间切片映射，一举解决 `TetheringNext` / `NetworkStack` / `MediaProvider` / `ExtServices` / `WebView` 等 7 个系统 APK 内嵌 `.so` 映射问题；新增 `phoneLocal`（`org.svbox.android.phonetest`）本机零 WCM 并存联调包。
- **Stage 3（三维度基准中心 + 手机全屏 UI）✅**：同源零-libc 静态 PIE `libsvbox_bench_guest.so`（主机 vs 容器真同源 1.0× 对比）、多设备参考标准、配置上限折算、16 项 ARM64 ISA 与 EGL/GLES3/Vulkan 特性对比、集成环境检测与 JSON 导出、手机全屏桌面与悬浮球。
- **Stage 4（商用云手机 0-ACL 真机首跑验证）✅ 核心已通**：0 敏感权限商用云手机（`Maleoon 955`）Tier 1S 完整拉起桌面并跑出真 1.0× 原生性能（CPU `1,971 MB/s`、内存 `19.59 GB/s`、存储读 `3,352 MB/s`）。剩余项为常规上架前细节复核（平板真机复核 + 多轮应用体验与隐私合规自查）。

---

## 三、下一阶段路线图（`0.3.0`：为 `ALLOW_EXECUTABLE_FORT_MEMORY` 申请落地混合 JIT 闭环）

> 目标：在正式提交 AGC `ALLOW_EXECUTABLE_FORT_MEMORY` 申请前，先在 **`org.svbox.android.phonetest`（`phoneLocal` + `SVBOX_PHONE_ADD_FORT=1`）** 上完整实现并真机跑通「混合 JIT + 第三方共享库直通桥接 + 坚盾模式纯原生降级」，产出可录屏演示、可量化的对比证据。

### M1：进程内未签名 `.so` 捕获 + 坚盾拒载提示（`svbox` + 宿主桥） ✅ 已完成
- `svbox`（100% 通用 POSIX，`SVBOX_PURITY_OK`，`svboxl` 直接复用）：
  - 新增 `--ro-exec-policy compat|strict|hybrid`、`--exec-deny-log`、`--hybrid-bridge`、`--hybrid-rpc-sock`（`PAYLOAD_ABI_VERSION=34`，`HYBRID_BRIDGE_FIXED_BASE=0x3f50000000`）；
  - `ro_file_map.c` + `vfs_ops.c` 支持 L1 `#sha256:` 内容哈希直通与 L2-A `#soname:` 同名直通，`vfs_procfs.c` 修复 `/proc/self/fd` 优先回溯原始打开路径以兼容 Android 14 `vndk` / `classloader-namespace`；
  - `dispatch.c` 补齐两项通用底层修复：① `file_priv_vma` 追踪 + `-EPERM/-EINVAL/-EACCES` 兜底，消除鸿蒙内核对私有文件 VMA `mprotect(..., RWX)` 触发 `code_protect` 30.6 秒阻塞与静默解密失败（《炉石传说》`dlopen("libil2cpp.so")` 由 **`30,679 ms` 降至 `168 ms`**，提速 **`182.6×`**）；② `strict`/`hybrid` 模式下放行已签名只读代码段的 `mprotect(RX)` 并支持已降级 JIT 缓存写入窗口 `mprotect(RW)`。

### M2：进程内混合 JIT 引擎（FORT `OH_JSVM` Wasm JIT + `WasmCache`） ✅ 已完成
- 零-libc 静态签名桥接库 `libsvbox_hybrid_bridge.so`（25 KB `ET_DYN` PIE，0 `DT_NEEDED`，`HYBRID_OP_FAULT` 懒扫描 `.dynsym` + 嵌套加载库扫描）；
- 宿主独立进程 `HybridJitServer`（`OH_JSVM` FORT 探针、可复用 256 MiB 稀疏 `mem0` + 零拷贝 `memfd` 别名映射、`mem1` 寄存器页、L2-B 源码 Wasm 调度、L3 ARM64→Wasm32 DBT + `WasmDiskCache`、4 列 `exec_deny.log` 解析）。
- 在 `org.svbox.android.phonetest`（0-WCM + `ALLOW_EXECUTABLE_FORT_MEMORY`）实机验证：`tier1Hw=0, T1S=1 (1376 ELFs), FORT=1, l2b=1 (7/7 exports, wcache=HIT)`，完整启动 Android 14 桌面（`sys.boot_completed=1`）。

### M3：第三方开源共享库分层直通匹配桥接（原生 HSP + 源码 `.wasm`） ✅ 已完成
- **L1 + L2-A（`stage-signed-hsp.py --profile runtime`）**：`unique_so=1,376`（0 额外体积），`manifest_entries=3,772`（含 `l1_sha256=1,376`、`l2a_soname=11` 覆盖 `libz`/`liblz4`/`libpng`/`libjpeg`/`libsqlite`/`libexpat`/`libopus`，运行时自动补齐 `vndk.v34` 别名共 `3,893` 条映射）；
- **L2-B（`scripts/build-wasm-bridges.py`）**：生成并比特级校验 `libsvbox_wasm_codec.wasm`（2,353 B，导出 `crc32`/`adler32`/`lz4_decompress_safe`/`xxh64`/`xxh32`/`fnv1a64`/`svbox_wasm_bench_mix` 7 个接口），打包进 `rawfile/wasm_libs/` 并由 `MyAbilityStage.ets` 释放。

### M4：两模式 UI 收敛与 FORT 权限申请交付（上半截 ✅ 已完成，下半截待实测后推进）
- **M4 上半截 ✅ 已完成**：设置页、首页与后端统一收敛为 **「原生运行（`native`）」** 与 **「混合 JIT（FORT，`hybrid_jit`）」** 两种模式；无 FORT / 坚盾模式自动锁定纯原生无 JIT；新增 `exec_deny.log` 拒载 Toast 提示与基准中心 `hybridJitStats` 展示。
- **M4 下半截（待用户实测后进行）**：AGC `ALLOW_EXECUTABLE_FORT_MEMORY` 最终申请文档、对比录屏与演示包整理。

---

## 四、中长期演进（`0.4.0+` & `svboxl` Linux 版）

| 方向 | 核心规划 |
|---|---|
| **`0.4.0` 自定义 GSI 与 `.odex` 加速** | 开启第三方 App `pm.dexopt.install=speed-profile`，复用 M2/M3 管线直接加速热 Java `.odex`；上线 GSI 三层分层匹配（大版本固定底座 + ROM 增量 HSP + 混合 JIT），扩展 Android 15 |
| **`svboxl`（HarmonyOS Linux 容器）** | 直接复用 `svbox` 通用底座 + 本手册全部多端经验：PC 端支持 WCM 原生 `1.0×` 及 **Developer ID（`,DevID`）独立直装分发**；手机端用 `linux_core.hsp` 实现 0-ACL `1.0×` 原生 Linux 终端/桌面，配合同一套 **L2-A 原生 HSP + L2-B 源码 `.wasm` + L3 FORT 混合 JIT** 支持用户 `apt`/`pip`/`cargo` 新增未签名原生程序与库 |
