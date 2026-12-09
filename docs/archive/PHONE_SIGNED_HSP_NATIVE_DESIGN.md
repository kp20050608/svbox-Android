# SVBox 鸿蒙手机端「Tier 1S：HSP 签名原生 1.0× + JIT 保底拦截」架构设计记录

> **日期**：2026-12-06  
> **状态**：**核心内核机制已在真机 Mate X8 正式版（`normal_hap`, `debug=false`, 无 WCM, 无 FORT）100% 实测通过（`phone-probe v7`）**  
> **设计原则**：Android 14 全系统与第三方 Java/Kotlin App 全部跑在 **HSP 官方签名 `1.0×` 原生 ARM64**；**JIT（Wasm TurboFan / Tier 3）退居纯保底拦截角色**，仅在进程尝试映射未签名第三方 APK `.so` 触发 `-EACCES` 时介入。  
> **安全与合规红线**：零宿主匿名 `PROT_EXEC` / 零 `ALLOW_WRITABLE_CODE_MEMORY` / 零 `PR_HM_JIT` / 零本地自签名绕过 / `rootfs14/` 100% 只读零修改。

---

## 1. 真机实测硬证据（HUAWEI Mate X8 正式版 `normal_hap`）

- **测试包**：`release-out/phone-probe-v7-phone_tablet_2in1-0.1.3-1000003-release-signed.app`（`svbox模拟器Release.p7b`，`bundle=org.svbox.android`，`debug=false`）
- **测试设备**：`HUAWEI Mate X8 (phone)` · `Kirin9050Pro` (16 核) · `OpenHarmony-7.0.0.111` (API 26) · `HongMeng Kernel 1.13.0` · `SELinux=o:r:normal_hap:s0`
- **实测日志**：`release-out/测试结果(新).txt` + `Signed 1.0x` 组实测（2026-12-05T18:03:20Z）

| 探针 ID | Mate X8 正式版实测结果 | 架构意义 |
|---|---|---|
| **`G0_SIGNED_ENV`** | `signedLibs=OK`, `mmap_rwx=22(EINVAL)`, `mprot_rx=22(EINVAL)` | 确认处于无 WCM、无 W^X 的手机正式版最严内核沙盒 |
| **`G2_SIGNED_ANDROID_LIBC`** | **`mmap(RX)=PASS`, `abs(-12345)=12345`, 1000 万次调用 `16.76 ms`** | 不经 `dlopen`，直接 `open + mmap(PROT_READ\|PROT_EXEC)` 映射随包签名的原版 Android 14 `libc.so`，**1.0× 原生 ARM64 满血执行（1.68 ns/次）** |
| **`G3_SIGNED_SECCOMP_SVC`** | **`status=0x0`, `mmap=0`, `seccomp=0`, `fake_pid=77777`** | 原版 Android `libc.so` `__getpid()` 真实执行 `svc #0`，被 `SECCOMP_RET_TRAP (SIGSYS)` 零改代码页精准拦截并注入返回值 |
| **`G4_SIGNED_ANDROID_OAT`** | **`mmap(RX)=PASS (err=0)`** | 原版 Android 14 ART AOT `.oat`（`boot-core-libart.oat`）可直接随包签名并 `PROT_READ\|PROT_EXEC` 原生映射 |
| **`G5_SIGNED_LINKER64_MAP_FIXED`** | **`R=0`, `RX_FIXED=0`, `RW_FIXED=0`, `RELRO_R=0`** | 原版 Android 14 `linker64` 全段按精确相对偏移 `MAP_FIXED` 加载 + `GNU_RELRO` `mprotect(R)` 100% 通过 |
| **`E1` / `E4` / `E5` / `F2`** | `fork()=PASS`, `SECCOMP_RET_TRAP=PASS`, `SIGSEGV=PASS`, `Vulkan 1.4 / GLES3 / ashmem=PASS` | 完整 Android 多进程 + 系统调用虚拟化 + 缺页保底拦截 + 硬件 GPU 直通底座全部齐备 |

> **合规说明（关于 `G1` 与自签名边界）**：鸿蒙手机正式版内核强制校验华为 CA 信任链签发的代码签名（通过 HAP/HSP 外层 `code_sign_block` 由系统安装时绑定至 `/data/storage/el1/bundle/.../libs/arm64/*.so`）。**不允许也绝不使用本地自签名 ELF**；本架构全部可执行系统镜像均通过官方上架的 HAP + 按需分发 HSP（`moduleInstallManager`）合法签名下发。

---

## 2. 总体分层架构：原生为主，JIT 仅作保底拦截

```
┌──────────────────────────────────────────────────────────────────────────────┐
│                     SVBox 手机端（无 WCM / 无 PR_HM_JIT）                      │
├──────────────────────────────────────────────────────────────────────────────┤
│ 主包 entry.hap (~17 MiB)                                                     │
│  ├─ ArkTS UI / GPU 桥 (libgfxstream_host.so) / 宿主守护进程 (propd/binderd)    │
│  ├─ 签名原生启动链：libsvbox_tramp.so (4KB) + libsvbox_loader.so +            │
│  │                 libsvbox_payload.so（全程零 mprotect(+X)）                 │
│  └─ SVBox 注入 HAL 签名库（19 个 64 位 ELF，~5 MiB：EGL/GLES/Vulkan/Audio/WM）│
├──────────────────────────────────────────────────────────────────────────────┤
│ 按需分发 HSP：android14_bins.hsp（经 AppGallery moduleInstallManager 下载）   │
│  ├─ strip: false（100% 字节级保留原始 ELF / .oat / .odex 校验和）             │
│  ├─ libs/arm64-v8a/libsva_<sha256_16>.so（Android 14 热集/全量系统二进制）    │
│  └─ signed_elf_map.txt（容器内规范路径 -> libsva_<hash>.so 映射表）           │
├──────────────────────────────────────────────────────────────────────────────┤
│ 运行态两层执行分工                                                            │
│  1) 95%–100% 主路径：HSP 官方签名 1.0× 原生 ARM64 + pure seccomp (SIGSYS)     │
│     • Android 14 全系统服务 / 桌面 / Settings / HWUI / ART / boot-framework.oat│
│     • 第三方 APK 的 Java / Kotlin (DEX) 跑在 1.0× 原生 libart.so (Nterp)      │
│  2) 最后 5% 保底拦截（JIT Fallback Interceptor）：                            │
│     • 仅当客机 mmap(PROT_EXEC) 映射外部未签名第三方 APK .so 遭内核 -EACCES 时  │
│     • 降级为 PROT_READ + 登记 unsigned_exec_ranges[] → 取指 SIGSEGV 精准拦截  │
│     • 移交保底引擎（进程内直访 64-bit Tier 3 + 热点整函数 TurboFan Wasm JIT）  │
│     • 调回 libc/libart/libGLES 等系统库时立刻切回 1.0× 原生 ARM64 执行        │
└──────────────────────────────────────────────────────────────────────────────┘
```

---

## 3. 容易漏掉的 8 个关键工程细节（避坑清单）

### 细节 1：`svbox_guest.tar.gz` 里的 19 个自研注入 ELF 必须一并签名
除了 `rootfs14/` 里的 Android 系统 ELF，SVBox 还向容器注入了 `hap/entry/src/main/resources/rawfile/svbox_guest.tar.gz` 中的 **19 个 64 位 ELF（总计 ~5 MiB）**：
- **GPU 客机驱动链（14 个）**：`libandroidemu.so`、`libOpenglCodecCommon.so`、`lib_renderControl_enc.so`、`libGLESv1_enc.so`、`libGLESv2_enc.so`、`libvulkan_enc.so`、`libOpenglSystemCommon.so`、`libGoldfishProfiler.so`、`libEGL_emulation.so`、`libGLESv1_CM_emulation.so`、`libGLESv2_emulation.so`、`gralloc.ranchu.so`、`hwcomposer.ranchu.so`、`vulkan.ranchu.so`
- **系统桥接与 HAL（5 个）**：`libsvbox_wm_jni.so`、`audio.primary.svbox.so`、`svbox-audio-service`、`svbox-cameraserver`、`svbox-sensors-service`

若漏签这 19 个文件，`SurfaceFlinger` / `HWUI` / `Audio` 启动时 `mmap(RX)` 会立刻 `EACCES`。它们体积很小，直接编入主包或 HSP 的 `libs/arm64-v8a/` 并写入 `signed_elf_map.txt` 即可。

### 细节 2：关闭 HSP 的 `DoNativeStrip`（`strip: false`）与 `/proc/self/maps` 路径反映射
1. **必须关闭 `strip`**：Hvigor 默认 `DoNativeStrip` 会裁切 `.so` 节区。对 `.oat`/`.odex` 文件而言，`boot.art` 和 ART `OatFileAssistant` 会严格校验文件大小和校验和；对普通 `.so` 而言，`fstat(st_size)` 也需与 `rootfs14/` 一致。因此在 HSP `build-profile.json5` 中必须配置 `strip: false`，保证 100% 字节级一致。
2. **必须反映射 `/proc/self/maps`**：`libart.so`、`libunwindstack`、`dladdr` 和 WebView 会读取 `/proc/self/maps` 查找自身 `.so`/`.oat` 的容器路径。`svbox` 的虚拟 `/proc/self/maps` 过滤器必须把 `/data/storage/el1/bundle/.../libsva_<hash>.so` 反向还原为容器内规范路径（如 `/system/framework/arm64/boot-framework.oat`）。
3. **符号链接去重**：按 `SHA-256` 去重打包后，`/system/lib64/libc.so` 与 `/apex/com.android.runtime/lib64/bionic/libc.so` 指向同一份签名文件（同 `st_dev`/`st_ino`），天然满足 `linker64` 去重语义。

### 细节 3：封堵 4 个运行期动态生成未签名机器码的“隐形炸弹”
在无 WCM 手机上，任何运行期试图生成新机器码并 `mprotect(+X)` / `mmap(RX)` 的行为都会失败，必须全部收敛到安全原生路径：
1. **ART 运行时 JIT**：保持 `dalvik.vm.usejit=false`（系统 `.oat`/`.odex` 已原生执行，第三方 Java 跑在 `1.0×` 原生 `Nterp` 上）。
2. **`dex2oat` 安装期生成未签名 `.odex`（高危坑！）**：默认 `pm.dexopt.install=speed-profile` 会在 `/data/app/.../oat/arm64/base.odex` 中编译出未签名机器码，二次启动时 ART `mmap(RX)` 必报 `EACCES`！手机 Tier 1S 必须设为：
   - `pm.dexopt.install=verify`
   - `pm.dexopt.install-fast=verify`
   - `pm.dexopt.install-bulk=verify`
   - `pm.dexopt.bg-dexopt=verify`
   - `pm.dexopt.first-boot=verify`
   - `pm.dexopt.post-boot=verify`
   使 `dex2oat` 仅生成零 `.text` 的验证元数据（`.vdex`），彻底杜绝未签名 `.odex`！
3. **Chromium WebView V8 JIT**：WebView 默认为 V8 `CodeRange` 调用 `mprotect(RWX/RX)`，无 WCM 下必触发 `SIGTRAP`。手机 Tier 1S 需为 WebView 启用 `--js-flags=--jitless`（V8 Ignition 跑在 `1.0×` 原生 ARM64，登录页与网页完全流畅且零崩）。
4. **32 位 `zygote32` / `qemu-arm`**：手机 Tier 1S 默认纯 64 位（`ro.zygote=zygote64`），避免启动依赖 `mprotect(+X)` 的 32 位翻译器 `qemu-arm` / `tango`。

### 细节 4：鸿蒙外层 Seccomp `SECCOMP_RET_KILL` 优先级注意项
Mate X8 实测确认鸿蒙外层 Seccomp 对 `clone3 (435)` 和 `unshare (97)` 施加 `SECCOMP_RET_KILL`。因为多过滤器叠加按最严格动作生效（`KILL < TRAP < ERRNO < ALLOW`），`svbox` 内层过滤器对 `clone3`/`unshare` 的 `ERRNO(-ENOSYS)` 或 `TRAP` **无法覆盖外层 `KILL`**。
- Bionic `libc.so` 实际走 `clone`（不调 `clone3`），且 PC/平板 `zygote64` 及 App 已在 `--no-inline-patch` 下长期零触发；
- 但启动脚本与 `webview_zygote` 等需要确认在全量 `--no-inline-patch` 下同样零调用 `unshare`/`clone3`（如有极个别守护进程调用 `unshare`，可在构建期检查或走保底拦截）。

### 细节 5：`svbox` 自身 4 处 `PROT_EXEC` 彻底清零 + 保留 `[vdso]`
全库扫描结果（`svbox/` + `hap/entry/src/main/cpp/`）仅需改造 4 处即可彻底零 `mprotect(+X)` / 零 `PR_HM_JIT`：
1. **`userspace_exec.cpp`**：`userspace_exec_tramp.S` 单独编为 4 KB 签名 `libsvbox_tramp.so`，`svbox` 编为签名 `libsvbox_loader.so`，`PF_X` 段直接 `mmap(fd, PROT_READ|PROT_EXEC, MAP_PRIVATE|MAP_FIXED)`；清理旧 VMA 时务必**保留内核 `[vdso]`**（维持 `33.8 ns` `clock_gettime` 与 `__kernel_rt_sigreturn`）。
2. **`svbox/src/loader/elf_load.c`（Payload）**：将 `payload.bin` 编为签名 `libsvbox_payload.so` 通过 `--payload` 传入，`R E` 段直接 `MAP_FIXED` 映射到 `PAYLOAD_FIXED_BASE`，仅对 `RW` 段做 `R_AARCH64_RELATIVE` 重定位（`.text` 零重定位）。
3. **`svbox/src/loader/elf_load.c` + `vfs_exec.c`（客机 ELF & `linker64`）**：`--no-inline-patch` 下，`PF_X` 且 `p_filesz == p_memsz` 的段直接 `mmap(start, size, PROT_READ|PROT_EXEC, MAP_FIXED|MAP_PRIVATE, fd, p_offset)`，跳过匿名拷贝与 `mprotect_exec()`。
4. **`vfs_bridge.c` + `dispatch.c`**：`openat` 命中 `signed_elf_map` 时透明返回签名 `.so` 只读 fd；`dispatch.c` 对签名文件 `mmap(PROT_READ|PROT_EXEC)` 原样透传内核（绝不转成匿名 `RW + mprotect_exec`）。

### 细节 6：HSP 体积精简与拆包策略（不必盲塞 620 MiB）
- `rootfs14/` 全量 ARM64 ELF 为 **`1,372` 个（`619.9 MiB` 未压缩）**，**`0 / 1,372` 对齐异常**，除未用的 `/system/bin/snapuserd` 外 **1,371 / 1,372 全为标准 PIE `ET_DYN`**。
- 其中 `/vendor`（`145.2 MiB`）和冷门系统工具包含大量 SVBox 从未加载过的真机硬件 HAL。
- **优化策略**：先在 PC Tier 1 上采集一次「开机 → 桌面 → Settings → 常用应用」真实打开过的 ELF 访问列表，按需分层打包：
  - **热集核心 HSP（`android14_core.hsp`）**：仅包含实际会加载的 ~350–450 个 ELF + 19 个 SVBox HAL（压缩后预计仅 **~80–120 MiB**），一次按需下载极快；
  - 若极冷门系统 CLI 未进热集，自动落入保底拦截，零崩溃且包体轻盈。
  - 若需 100% 零回退，也可拆分为 2 个按需 HSP（`android14_core.hsp` + `android14_ext.hsp`）覆盖全量 1,371 个 ELF。

### 细节 7：HSP 解压路径动态探测（不写死单一路径）
- 入口 HAP 的 `.so` 在 `/data/storage/el1/bundle/libs/arm64/`；
- 按需 HSP（如 `android14_core`）的 `.so` 在设备上的实际安装目录（如 `/data/storage/el1/bundle/<hspName>/libs/arm64/` 或共享目录）应在启动阶段由 ArkTS 通过 `context.bundleCodeDir` + `moduleInstallManager.getInstalledModule()` 动态探测并传给 C++ 运行时，绝不硬编码。

### 细节 8：「JIT 保底拦截」的原生 ↔ 模拟跨界核心难点（64 位原生 VA 兼容）
Phase 2 中，第三方未签名 `.so` 在**原生 `1.0×` 进程内**按如下闭环执行：
1. `dispatch.c` 拦截 `mmap(PROT_EXEC)` 返回 `-EACCES` → 改为 `PROT_READ` 映射，把 `[addr, addr+len)` 记入 `unsigned_exec_ranges[]` 并向 `linker64` 返回成功；
2. 原生代码首次跳入该区域触发 `SIGSEGV (SEGV_ACCERR)`（Mate X8 单次约 `153 µs`）→ 为避免后续每次调用都陷落 `SIGSEGV`，在首次拦截后可将可写数据页中的 **`.got.plt` 槽位 / `JNINativeMethod` 函数指针**直接替换为轻量 C++ 跳板桩（纯 `RW` 数据修改，无需 `PROT_EXEC`），将原生↔保底跨界开销从 `153 µs` 压至 **`~70–140 ns`（提速千倍）**；
3. 保底引擎执行到 `pc ∉ unsigned_exec_ranges[]`（`ret` 或调用原生 PLT 函数）时，写回寄存器并无缝切回 `1.0×` 原生 ARM64 执行！
   - *进阶延伸（`.vdex` + `.odex → .wasm` 一鱼两吃，零改 AOSP `dex2oat`/`libart`）*：
     - **不直接魔改 AOSP `dex2oat` 源码加 Wasm 后端**（原因：AOSP `art/` 百万行强耦合、且 ART 并发 GC 强依赖原生 ARM64 栈帧布局与精确 `StackMap`，V8 Wasm 栈帧无法直接喂给 ART GC，同时改造 `dex2oat` 仍覆盖不了游戏私有 `.so`）。
     - **更优雅的零改方案**：Phase 1 先用 `pm.dexopt.install=verify`（`.vdex` + `1.0×` 原生 `Nterp`）保证稳定快速落地；Phase 2 `elf2wasm` 就绪后，允许原版 `dex2oat` 生成 **`speed-profile` 的 `.vdex`（冷方法）+ `.odex`（热方法高度优化的 ARM64 ELF + 完整 ART `StackMap`）**，仅把 `.odex` 未签名的 `.text` 段交由与游戏 `.so` **完全同一套 `elf2wasm` 转成 `.wasm` + `WasmCache`** 执行！
     - 优势：① `dex2oat`/`libart.so`/`rootfs14/` 一行不改；② 保留 guest 栈帧与 PC，ART GC `StackMap` / 异常展开 / Deopt 100% 原生兼容；③ **同一套 `elf2wasm` 同时吃下第三方私有 `.so` 与第三方热 Java `.odex`**！
4. **核心注意点（64 位地址空间与游戏高性能零拷贝共享窗）**：
   - 原生进程内的栈、堆、对象指针是真实 **40 位 64-bit 地址**（如 `0x60_xxxx_xxxx`），而 Wasm `Memory 0` 是 32 位索引（最大 4 GiB）。
   - **零拷贝统一地址窗解法（专为游戏 `libunity.so`/`libil2cpp.so` 满速设计）**：
     - 在 `svbox` `dispatch.c` 中，将游戏/应用进程的匿名 `mmap` 堆、栈与未签名 `.so` 数据段优先分配在一段由 `memfd` 支撑的 **`4 GiB` 连续虚拟地址窗 `[mem0_base, mem0_base + 4 GiB)`**（Mate X8 `A3` 与 `C5` 均已验证支持 4 GiB 懒分配 `shared: true`）；
     - **原生 `1.0×` 代码（`libc` / `libart` / `libGLES` / `libvulkan`）** 直接用 64 位原地址访问（零开销）；
     - **保底 TurboFan Wasm（`libil2cpp.so` / `libunity.so`）** 只需 1 条 `off = i32(ptr - mem0_base)` 即可单指令零 TLB 直访 `Memory 0`（仅极少数落在窗外的只读常量走慢路径），**与原生系统库、GPU 零拷贝共享同一块物理内存**！
   - **两级保底组合**：第一级为进程内零拷贝直访 64 位指针的 `[[clang::musttail]]`（冷启动零编译延迟、100% 兼容）；第二级为针对热点函数/游戏私有 `.so` 的 **`.eh_frame` 整函数静态重编译 TurboFan Wasm（NEON 1:1 映射 `SIMD128`、`WasmCache` 落盘二次 `0.01 ms` 加载）**。

---

## 4. 分阶段实施路线与验收目标

| 阶段 | 核心内容 | 验收标准 |
|---|---|---|
| **Phase 1A** | 零 WCM `svbox` 改造（`libsvbox_tramp.so` + `libsvbox_loader.so` + `libsvbox_payload.so` + `elf_load.c`/`vfs_exec.c`/`vfs_bridge.c`/`dispatch.c` 签名 `MAP_FIXED` 透传 + `/proc/self/maps` 反映射 + `dex2oat=verify` / WebView `jitless`） | **已完成 & 已验证**（原 PC/平板 Tier 1 零回归；`svbox` 175/175 核心单测通过且主线 100% 纯净，无 Android/HarmonyOS 耦合） |
| **Phase 1B** | 新增按需分发 `android14_core` HSP 模块与只读自动打包脚本（覆盖 `rootfs14` 热集/全量 ELF + 17 个 SVBox 64 位 guest HAL，`strip: false`） | **已完成 & 已实机验收**（`rootfs14/` 零改动；本机零 WCM、零 `PR_HM_JIT`、零 FORT 完整启动 Android 14 到真桌面 + Settings，9.80s 开机 / 437–506ms 冷启 / 120Hz 0.20% 掉帧） |
| **Phase 1C** | 手机正式版（Mate X8 `normal_hap`）全链路实机验收 | Mate X8 正式版无 WCM、无 FORT 下启动 Android 14 真桌面与 Settings，视觉截图 + 帧率核验 |
| **Phase 2** | 进程内 `mmap(RX) == -EACCES` + `SIGSEGV` 保底拦截引擎（直访 64-bit 原生内存 `musttail` + 热点整函数 TurboFan Wasm JIT） | 安装带私有未签名 `.so` 的第三方 APK，系统库与 Java 保持 `1.0×` 原生，私有 `.so` 零崩溃平滑运行 |

---

## 5. Step 1–3 落地实现与本机零 WCM/零 FORT 实机验收结果（2026-12-06）

### 5.1 实现清单与主线纯净度审计
1. **Step 1A — `svbox` 通用 POSIX 容器原语（主线 100% 纯净，0 处 Android/HarmonyOS 代码或字符串）**：
   - 新增独立无 libc 哈希映射模块 `src/payload/logic/ro_file_map.c`（`--ro-file-map FILE` 通用只读文件覆盖映射，带原子自旋锁与 `O(1)` 正/反向查找）。
   - `src/loader/{options.c,paths.c,main.c,elf_load.c}`：支持 `--ro-file-map FILE` 与外部 `--payload PATH` 透传继承，并在 `--no-inline-patch` 下优先使用文件直映 `MAP_FIXED | MAP_PRIVATE` 映射只读/可执行段（零 `mprotect(+X)`）。
   - `src/payload/logic/{dispatch.c,vfs_exec.c,vfs_ops.c,vfs_procfs.c,vfs_walk.c}`：
     - `dispatch.c` 在 `--seccomp-backstop --no-inline-patch` 下对非可写文件 `mmap(PROT_READ|PROT_EXEC)` 优先直通 `passthrough(__NR_mmap)`；
     - `vfs_ops.c` + `vfs_procfs.c` 在 `ro_file_map` 只读重定向时通过 `pb_vfd_record()` 记录精确 guest 路径，并在 `/proc/self/fd/<N>` 读取时校验底层宿主机路径一致性（防 FD 复用陈旧路径，同时保持 `1072 B` 小栈安全）；
     - `vfs_walk.c` 通过 `ro_file_map_reverse()` 完整反映射 `/proc/self/maps`（guest 侧 `0` 条宿主机 `libsva_` 路径泄漏）。
   - **纯度与回归验证**：`svbox` 新增/修改行 grep 审计 **`0` 命中** Android/HarmonyOS/HSP 相关字样；`check_payload_abi` (5/5)、`backstop` (2/2)、`small_stack` (4/4)、`proc_links` (3/3)、`test_exec` (22/22)、`test_paths` (57/57)、`test_svc` (84/84) **共 175/175 全部 PASS**。
2. **Step 1B — 零 WCM 签名 `svbox` 启动链（`svbox-Android`）**：
   - `userspace_exec_tramp.S` + `userspace_exec.cpp` 升级为文件直映签名 `libentry.so` 跳板与 `direct_ok=1` 直映签名 `libsvbox_loader.so`（全程零 `mprotect(+X)`、零 `PR_HM_JIT`）。
   - `libsvbox_loader.so` 与 `libsvbox_payload.so` 打包至 `hap/entry/libs/arm64-v8a/`（跳过 `DoNativeStrip`，参与官方 HAP 签名）。
3. **Step 2 — 按需分发 `android14_core` HSP 与只读打包脚本**：
   - 新增 `scripts/stage-signed-hsp.py`（对 `rootfs14/` 严格只读，0 字节修改）：按 SHA-256 去重打包 `1,365` 个唯一签名 `.so`（`483.6 MiB` 原始体积），并生成包含 `2,360` 条映射的 `signed_elf_manifest.tsv`（含 1,357 个 rootfs ELF + 17 个 SVBox guest HAL + 729 个符号链接别名，不增加任何 `.so` 体积）。
   - 新增 `hap/android14_core/` HSP 模块（`deliveryWithInstall: false`，`strip: false`），并接入 `phone_vm_bridge.{h,cpp}`、`android_runtime.{h,cpp}`、`MyAbilityStage.ets` 及设置 UI（`tier1s_signed_hsp`）。

### 5.2 本机 HarmonyOS PC（`HAD-W32`）零 WCM + 零 `PR_HM_JIT` + 零 FORT 实机验收数据
测试包构建条件：`SVBOX_ZERO_WCM_TEST=1`、`ACL=4`（**无 `ALLOW_WRITABLE_CODE_MEMORY`、无 `ALLOW_EXECUTABLE_FORT_MEMORY`**），运行期探针实证：
- `HardwareProbe(T1): tier1Hw=0 (Zero-WCM test build, PR_HM_JIT disabled)`
- `HardwareProbe(T1S): available=1 (1365 signed ELFs, 2360 manifest entries, missing=0)`
- `HardwareProbe(T2): tier2Hw=0 (Wasm jitless mode)`
- `AnonExecProbe (no PR_HM_JIT): mmap_rwx_err=22 mprotect_rx_err=22 exec_ok=0`

| 验收指标 | Tier 1S（零 WCM/零 FORT 实测） | Tier 2（Wasm JIT + Cache 历史基线） | Tier 3（零 JIT 历史基线） | 核验状态 |
|---|---:|---:|---:|---|
| Android 14 冷启动（`BootWorker → WmAgent online`） | **9.80 s**（`aa start` 起 **11.19 s**） | ~140 s | >240 s | **PASS（100% 一次启动无重试）** |
| `sys.boot_completed` / `User #0` / 桌面焦点 | `1` / `RUNNING_UNLOCKED` / `QuickstepLauncher` | 同左 | 同左 | **PASS（视觉截图核验）** |
| `pm list packages`（114 个包） | **230.4 ms** | ~3.5 s | ~8 s | **PASS** |
| `Settings` 冷启动 #1（`am start -W`） | **506 ms**（WaitTime 509 ms） | ~9–12 s | >25 s | **PASS（视觉截图核验）** |
| `Settings` 冷启动 #2（`am start -W`） | **437 ms**（WaitTime 441 ms） | ~6–8 s | >20 s | **PASS** |
| `Settings` 热启动（Home → Settings） | **56 ms**（WaitTime 58 ms） | ~0.8–1.2 s | ~3 s | **PASS** |
| `Settings` 6 次滑动（120Hz `dumpsys gfxinfo`，495 帧） | **Janky 1/495 (0.20%)**，P50 **5ms** / P90 **6ms** / P95 **8ms** / P99 **13ms**，Missed Vsync **0** | 30–60fps | <15fps | **PASS（满帧 120Hz）** |
| 安全与稳定性（`BssQuarantineDialog` / `cppcrash` / `FATAL` / `libsva_` 泄漏） | **全部 0** | 0 | 0 | **PASS** |

### 5.3 实机调试期间修复的 6 个关键工程边界
1. **`ProbeSignedHspOnce()` 误抽只读 `.oat`**：99 个 verify-mode `.oat` ELF 不含 `PF_X && !PF_W` 段导致 `ENOEXEC(8)`；改为遍历直到找到真实含 `RX !W` `PT_LOAD` 的 `libsva_*.so` 执行 `mmap(RX)` 探针。
2. **`MyAbilityStage.ets` 提前返回漏提清单**：`guest_bundle` 版本未变时 `stageGuestRawfileBundle()` 提前 `return`；拆分为独立的 `stageSignedElfManifest()` 在 `onCreate()` 无条件提取。
3. **去重 `.so` 触发 `linker64` namespace 校验失败**：相同 SHA-256 的 `/apex/...` 与 `/system/lib64/...` 共用同一 `libsva_*.so`，反向查找返回 `/apex/...` 导致 `(default)` namespace 拒绝；在 `svbox` `vfs_ops.c` / `vfs_procfs.c` 中用 `pb_vfd_record()` 记录真实打开的 guest 路径并加宿主机路径校验防止 FD 复用错配。
4. **解包实体化符号链接触发 `BssQuarantineDialog`**：设备侧解包将 `/system/bin/getprop -> toolbox` 等 729 个符号链接实体化为普通文件，未命中原清单；在 `stage-signed-hsp.py` 补齐全部 729 个符号链接别名（0 字节 `.so` 增量），彻底清零所有 `BssQuarantineDialog`。
5. **`SIGSYS` 处理路径去大栈数组**：`vfs_procfs.c` 中移除 4 KiB 栈数组，改为复用 `Bridge` 堆内缓冲区 `b->proc_guest`，显著降低 `SIGSYS` 信号栈峰值占用。
6. **偶发「系统核心意外退出」（`system_server` / `NDK MediaCodec_` 启动期 `SIGSEGV SEGV_MAPERR ...030` 或 Scudo `SIGABRT`）**：通过 `svbox --fault-log` 8 帧 FP 栈回溯 + `/proc/self/maps` 捕获到精确根因——`gpu/third_party/goldfish-opengl-r/system/gralloc/gralloc_old.cpp` 中进程全局单例 `sHostCon` 在 `createOrGetHostConnection()` 释放 `s_gralloc_init_lock` 时 `m_rcEnc` 仍为空，随后所有 gralloc 入口宏在无锁状态下并发调用 `hostCon->rcEncoder() -> queryGLExtensions() -> QemuPipeStream::allocBuffer(4 MiB) -> realloc(m_buf, 4.5 MiB)`，导致两线程对同一 `m_buf` 并发 `realloc`/UAF（一线程释放并被新线程栈复用，另一线程在 `scudo::reallocate` `memcpy` 中踩到未映射页或触发 Scudo abort）；此外 `gralloc_device_close()` 无锁 `delete sHostCon` 亦存在 UAF 风险。修复方案（同步持久化至 `gpu/android_guest/apply_guest_patches.py`）：
   - `gralloc_old.cpp`：`createOrGetHostConnection()` 在持有 `s_gralloc_init_lock` 期间完成 `con->lock(); con->rcEncoder(); con->unlock();` 后再发布 `sHostCon`；移除 `gralloc_device_close()` 中的 `delete sHostCon`（与 `gralloc_30.cpp` 一致保持进程生命周期存活）；
   - `HostConnection.cpp`：`rcEncoder()` 全部初始化完成后再赋值 `m_rcEnc`，并修复 `queryVersion()` 误用 `m_rcEnc` 而非入参 `rcEnc` 的空指针解引用；
   - `QemuPipeStream.cpp`：构造函数初始 `m_bufsize(bufSize + kReadSize)`（4.5 MiB），并在首次 `malloc` 更新 `m_bufsize`，消除每次新建 `HostConnection` 时的无意义 `4 MiB -> 4.5 MiB` `realloc`+`memcpy`。
   - 实机回归验证：零 WCM Tier 1S 模式下连续 5 次冷重启并每轮切换性能参数（内存 4G/6G、syscall `adaptive`/`pure_seccomp`、刷新率 60/90/120Hz），**5/5 全部 10–11 s 一次启动成功**，`zygote_crash=0`、`logcat -b crash=0`、`fault.log=0 B`。

---

## 6. 补充架构决议与首版本发布路线衔接（2026-12-06）

1. **HSP 按需分发边界（官方 API 26 核验）**：`moduleInstallManager.fetchModules()` 支持运行时按需拉取 `deliveryWithInstall: false` 的 HSP，但**不支持通过代码单独卸载单个 HSP**（仅随主应用卸载），且按需 HSP 须预置在同一 `.app` 内。
2. **HNP / Debug 签名 / `userspace_exec` 边界**：
   - HNP 在商用生态中仅 PC (`2in1`) 开放，手机与常规平板无论 Debug 还是 Release 签名均不开放，项目全端保持 **`HNP=0`**；
   - `userspace_exec` 的「匿名内存拷贝 + `mprotect(+X)`」在 PC/平板发布版（WCM）及手机 Debug 侧载版（`PR_HM_JIT`）可用，在手机 Release 发布版不可用；而升级后的「**文件直映签名 `el1/bundle/libs/arm64/*.so`**」路径在手机 Release 发布版（零 WCM）下完全可行；
   - PC 传统模式已收敛文件直映 `RX` 边界（`userspace_exec.cpp` 限 `/data/storage/el1/bundle/`，`svbox` 限 `--ro-file-map` / `--payload`），避免对 `el2` 未签名文件直映 `RX` 触发取指期 `CODE_SIGN SIGKILL`（PC Release 跨模式切换 4/4 全过）。
3. **第三方 `.so`、游戏引擎与自定义 GSI 统一演进**：
   - **高频开源中间件（FFmpeg/zstd/OpenSSL/Lua/FreeType 等）**：可在 Phase 2 结合 **PLT/GOT 函数级 Wrapper** 直通已签名原生 `1.0×` 实现，无需整包 `.so` 字节一致；
   - **闭源游戏引擎（Unity/UE）与未命中签名池的自定义 GSI ELF**：统一走 Phase 2 `elf2wasm` + JSVM **`OH_JSVM_CreateWasmCache` 持久化 `.wcache`**（PC/平板导入任意自定义 GSI 则直接 Tier 1 原生 `1.0×` 无任何签名限制）。
4. **首版本（v1.0）发布计划与手机 UI 优化路线**：详见独立文档 [`docs/V1_RELEASE_ROADMAP.md`](V1_RELEASE_ROADMAP.md)。
