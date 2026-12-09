# SVBox 鸿蒙多端容器架构与「原生 + 混合 JIT」工程经验手册（Android / `svboxl` 通用）

> **适用范围**：`svbox-Android`（Android 容器）与后续规划的 **`svboxl`（HarmonyOS Linux 容器）** 及同类基于 `svbox` 底座的鸿蒙用户态容器项目。  
> **沉淀日期**：2026-12-06  
> **核验基线**：HarmonyOS 6.1+（API 23–26），已通过 **PC（`HAD-W32`）**、**商用云手机（0 敏感权限 Release 签名，`Maleoon 955`）** 及 **本机 0-ACL 并存包（`org.svbox.android.phonetest`）** 全链路实测验证。

---

## 1. 鸿蒙多端安全与执行权限硬边界（实测定论）

| 能力 / 机制 | PC (`2in1`) 发布版 | 平板 (`tablet`) 发布版 | 手机 (`phone`) 0-ACL 发布版 | 手机 (`phone`) FORT 发布版 | 手机坚盾守护模式 |
|---|---|---|---|---|---|
| **`ALLOW_WRITABLE_CODE_MEMORY` (WCM)** | 可申请 | 可申请 | **无** | **无** | **无** |
| **`ALLOW_EXECUTABLE_FORT_MEMORY` (FORT)** | 不需要 | 不需要 | **无** | **有（需 AGC 审批）** | **被系统全局禁用** |
| **`HNP (hnpPackages)`** | 支持 | 商用不开放 | 商用不开放 | 商用不开放 | 商用不开放 |
| **匿名 `mmap/mprotect(PROT_EXEC)` & `PR_HM_JIT`** | 可用 | 可用 | **拒绝（`EINVAL`/`EACCES`）** | **拒绝** | **拒绝** |
| **文件直映官方签名 `el1/bundle/libs/arm64/*.so` (`RX`)** | **1.0× 原生** | **1.0× 原生** | **1.0× 原生** | **1.0× 原生** | **1.0× 原生** |
| **`OH_JSVM` Wasm TurboFan JIT + `WasmCache`** | 可用 | 可用 | jitless | **可用（~0.79×–0.95×）** | **被系统禁用** |
| **进程 `ptrace`（如 `crash_dump64`）** | 受限 | 受限 | **拒绝 (`EACCES`)** | **拒绝** | **拒绝** |
| **分发形态** | AppGallery `.app` 或 **Developer ID（`,DevID`）独立直装 `.app`** | AppGallery `.app` | AppGallery 单 `.app` 分端 | AppGallery 单 `.app` 分端 | 同左 |

> **关键结论**：
> 1. 全端统一保持 **`HNP = 0`**，避免平板与手机兼容性割裂；
> 2. 同一个 `.csr`（EC P-256）既可申请 AppGallery 发布证书（`,Release` + `app_gallery`），也可用于申请 PC 独立分发 **Developer ID 证书**（`,DevID` + `developer_id`，`Contents/<bundle>/*-signed.hap` + `manifest.json` 形态，极适合 `svboxl` 开源/官网直下分发）。

---

## 2. 终极两模式产品架构（定型原则）

对外只保留**两种清晰模式**，放弃重型全系统慢速模拟（不再对外暴露 3–4 档混杂模式）：

1. **原生运行（Pure Native）**
   - **PC / 平板**：Tier 1 全原生 `1.0×`（无签名限制，任意 ELF/JIT 直跑）；
   - **手机（0-ACL 或坚盾守护模式）**：Tier 1S 官方签名 HSP 纯原生 `1.0×`（**完全无 JIT**）：
     - Android / Linux 系统底座与预签 ELF、AOT 代码、纯脚本/字节码解释器（如 ART `Nterp`、Python/Lua/Ruby/Shell 解释器）全部跑在 **1.0× 原生**；
     - **坚盾守护模式直接拒绝 JIT**：检测到无 FORT 时，不强行切慢速全机模拟器，系统与签名/纯脚本应用保持 `1.0×` 原生；当用户尝试加载未签名私有原生 `.so` 时直接拒绝（`-EACCES`）并在 UI 弹出清晰提示。
2. **混合 JIT（Hybrid Native + FORT Wasm JIT）**（手机获批 `ALLOW_EXECUTABLE_FORT_MEMORY` 后的主力模式）
   - **系统底座（99% 代码）**：继续跑 **Tier 1S 官方签名原生 `1.0×`**；
   - **第三方开源共享库**：优先走 **直通匹配桥接**（精确哈希 / 原生签名 HSP / 源码级编译 `.wasm`）；
   - **未签名闭源原生二进制 / `.so`（及热点 `.odex` / 动态 JIT 代码）**：进程内按需拦截 → **`OH_JSVM` FORT Wasm JIT + `WasmCache`** 近原生执行；
   - **解释器定位**：退居进程内极简兜底（仅处理冷函数首调或极少数 Wasm 边缘指令，绝不接管全系统）。

---

## 3. Tier 1S 零-WCM 签名原生直行（`1.0×`）核心原语与踩坑清单

以下全部已在 `svbox` 主线以 **100% 通用 POSIX 原语**落地（`0` 处 Android/HarmonyOS 耦合），**`svboxl` 可直接零改复用**：

1. **`svbox` 自身彻底零 `PROT_EXEC`**：
   - `libsvbox_loader.so`、`libsvbox_payload.so` 放进 `entry/libs/arm64-v8a/`（`strip.exclude` 保留入口与段结构），由 `userspace_exec` 直接文件映射 `el1/bundle/libs/arm64/`（零匿名 `mprotect(+X)`、零 `PR_HM_JIT`）；
   - 必须保留宿主 `[vdso]`，并将 `svbox` 外部 `--payload` 指向官方签名 `libsvbox_payload.so`。
2. **`--ro-file-map` 整文件 + 4 列字节区间切片映射（关键突破）**：
   - **2 列整文件**：`<guest_path>\t<signed_host_so>` — 拦截 `openat`/`execve` 直接重定向到 `/data/storage/el1/bundle/<hsp>/libs/arm64/libsva_<sha256>.so`；
   - **4 列字节区间切片**：`<guest_path>\t<signed_host_so>\t<offset_hex>\t<len_hex>` — 解决 **未签名归档内嵌页对齐 ELF**（如 Android `extractNativeLibs=false` 的 `TetheringNext.apk` / `NetworkStack.apk` / `MediaProvider.apk` / `ExtServices.apk` / `webview.apk`，以及未来 `svboxl` 里 AppImage / SquashFS / zipapp / wheel 内嵌 `.so`）在 `mmap(PROT_READ|PROT_EXEC, fd, offset)` 时被手机内核拒掉的致命问题；`dispatch.c::map_exec_ro_slice()` 自动按 `(guest_path, offset, len)` 命中切片直映签名 ELF。
3. **SHA-256 去重与动态链接器 namespace 隔离**：
   - 相同内容的 ELF 去重为同一 `libsva_<hash>.so` 时，仅靠宿主机路径反查会返回错误 alias（触发 Android `linker64` namespace 校验失败）；
   - 必须在 `vfs_ops.c` 打开时通过 `pb_vfd_record()` 记录真实 guest 路径，并在 `/proc/self/fd/<N>` 读回时校验底层 host 路径一致性；同时在 `/proc/self/maps` 通过 `ro_file_map_reverse()` 完整反映射（`0` 条 `libsva_` 宿主机路径泄漏）。
4. **符号链接实体化补全**：
   - 解包工具常把 `/bin/sh -> busybox`、`/system/bin/getprop -> toolbox` 等符号链接实体化为普通副本，若清单未收录其路径会触发系统隔离弹窗或 `EACCES`；打包脚本须自动遍历 rootfs 所有符号链接，为指向已签 ELF 的全部别名补录映射（`0` 字节体积增量）。
5. **无 `ptrace` 环境下的进程内崩溃诊断（`--fault-log`）**：
   - 手机沙盒拒绝 `ptrace`，原生 crash dump 工具（`crash_dump64` / `gdb`）无法附着；
   - `svbox/src/payload/logic/integrity.c` 内置无 `ptrace` 信号包裹器，进程内直接采集 `PC`、`PC_INSN`、`LR`、`SP`、`rlim_stack`、`ADDR_MAP`、`SP_MAP`、`PC_MAP`、`LR_MAP` 与带栈界保护的 `BT`，并按 `(pid, sig, page)` 去重防止受管运行时信号刷屏。
6. **容器内运行时零-JIT 安全基线**：
   - Android：`dalvik.vm.usejit=false`、`pm.dexopt.*=verify`、WebView `--js-flags=--jitless`；
   - Linux (`svboxl`) 对应策略：无 FORT 模式下，V8/Node 默认 `--jitless`、LuaJIT 换标准 Lua 或 `-joff`、Python/Ruby/Perl/PHP/Bash/Rust/Go/C 编译产物（静态或已签名系统库）直接 1.0× 原生跑，无需 JIT。

---

## 4. 第三方原生共享库「四级瀑布直通 + 混合加速」体系

解决用户在手机端安装任意第三方应用/软件包（Android APK `.so` 或 Linux `apt`/`pip`/`npm` 原生扩展 `.so`）的核心方法论：

```text
第三方未签名原生 .so / 二进制加载请求
 ├── [L1] 精确哈希 / 同源直通（1.0× 原生，0 开销）
 │     SHA-256 命中签名 HSP 库 → mmap(RX) 透明直映
 │
 ├── [L2-A] 轻量高频稳定开源库 → 官方签名原生 HSP（1.0× 原生，坚盾模式可用）
 │     如 libc++_shared / libstdc++ / zlib / zstd / lz4 / libpng / libjpeg / libwebp / sqlite3
 │     总体积小（<10–15 MB）、ABI 极其稳定，且涵盖 C++ 异常运行时，原生直通最稳
 │
 ├── [L2-B] 重型 / 多版本碎片开源库 → 源码级编译 .wasm（0.85×–0.95×，FORT OH_JSVM）
 │     如 FFmpeg 4/5/6/7、OpenSSL 1.1/3.x、Lua 5.1/5.3/5.4、FreeType、HarfBuzz、OpenAL、Box2D
 │     • clang --target=wasm32 -msimd128 -O3 源码直编（非 DBT），零寄存器模拟开销
 │     • 纯数据文件不占 HSP 体积，支持多版本共存、按需云端下载与热更新
 │     • 与闭源 DBT 共享同一块 4 GiB Memory 0，实现 Wasm ↔ Wasm 零跨界直调（~2–5 ns）
 │
 └── [L3] 闭源私有 .so / 动态生成代码 → 进程内拦截 + ARM64→Wasm DBT（~0.75×–0.85×，FORT OH_JSVM）
       • mmap(RX) 遭 -EACCES → 降级 PROT_READ 并登记 unsigned_exec_ranges[]
       • 首次跳入经 SIGSEGV 捕获，随后热替换可写 .got.plt / JNINativeMethod 指针（跨界 153µs → ~100ns）
       • 按 .eh_frame 整函数编译为 Wasm（NEON→SIMD128 / Atomics / TailCall）并落盘 WasmCache（0.01ms 命中）
       • 进程匿名堆/栈/数据段优先分配在 4 GiB memfd 连续窗，原生 64-bit 与 Wasm 32-bit 零拷贝共享内存
       • C 回调接口（qsort / sqlite3_exec / AVIOContext 等）走统一 Callback Trampoline 路由回客机 PC
       • 若处于坚盾模式（无 FORT）：直接拒绝未签名私有代码并给宿主 UI 弹友好提示（不崩溃）
```

---

## 5. 彻底消除「PC 能过、手机挂掉」不一致性的测试铁律

1. **根因教训**：PC 主包自带 WCM 权限，`svbox` 的 `map_exec_copy()` 会在直接 `mmap(RX)` 失败后静默回退到匿名 `mprotect(+X)` 并悄悄成功，掩盖漏签的 ELF（如 APK 内嵌 `.so`）。
2. **标准解法（`svbox-Android` 与 `svboxl` 通用）**：
   - **独立 0-ACL 本机并存测试产品（`phoneLocal`）**：在主工程中定义独立 `product`（不同 `bundleName`，如 `org.svbox.android.phonetest`，不同应用名，在 `entry-phone` 0 敏感 ACL 基础上仅追加 `2in1` 设备类型 + `android14_core` 随包安装），并将 ArkTS 中所有跨 Ability `Want` 的 `bundleName` 统一改为 `getAppBundleName()` 动态获取；
   - **结果**：在 PC 本机上可以与主包同时安装、同时运行，内核层直接强制零 WCM 约束，任何漏签 ELF 本机 10 秒内暴露，再也不用每次靠云手机盲测。
   - **FORT 联调同理**：对 `phoneLocal` 开启 `SVBOX_PHONE_ADD_FORT=1`，即可在 PC 本机同时验证 **0-WCM + 有 FORT（混合 JIT）** 与 **0-WCM + 无 FORT（坚盾纯原生）** 两种真实手机形态。

---

## 6. 面向未来 Linux 容器版（`svboxl`）的直接复用清单

有了上述沉淀，后续启动 **`svboxl`** 时超过 80% 的核心难题已经提前打通：

| `svboxl` 核心模块 | 直接复用的资产与经验 |
|---|---|
| **通用用户态容器内核** | `svbox` 100% 通用 POSIX（`--ro-file-map` 整文件+切片、`--payload`、`--seccomp-backstop`、`--proctab`、`pb_proc_peer_call`、`/proc` 伪造、`--fault-log`、虚拟网络栈）——**零改动直接复用** |
| **PC 端分发与体验** | PC/平板带 WCM 直接 `1.0×` 跑任意 Debian/Ubuntu/Alpine/Arch + GCC/Clang/Rust/Docker-like 根文件系统；支持 **Developer ID（`,DevID`）独立直装 `.app`** 官网分发 |
| **手机端 0-ACL 纯原生模式** | `linux_core.hsp` 签名打包轻量发行版底座（`musl`/`glibc` + `busybox`/`coreutils` + `bash`/`zsh` + `openssh` + `git` + `python3` + `vim`/`tmux` + `Xwayland`/`Mesa`），0 敏感权限即可在手机上 **1.0× 满速原生跑 Linux 终端与桌面** |
| **手机端 FORT 混合 JIT 模式** | 当用户在 `svboxl` 里执行 `apt install` / `pip install` / `cargo build` 运行新编译或下载的未签名二进制与 `.so` 时：常用开源 `.so` 走 **L1/L2-A 原生 HSP + L2-B 源码 `.wasm`**，用户自编或闭源二进制走 **L3 FORT `OH_JSVM` Wasm JIT + `WasmCache`** |
| **图形与基准诊断体系** | 复用 `GfxstreamBridge` / `XComponent` / 滚轮与触控板轴事件 / 同源零-libc 静态 PIE 本机 vs 容器三维度性能基准中心 |
