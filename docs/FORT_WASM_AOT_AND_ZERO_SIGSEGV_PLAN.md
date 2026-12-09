# SVBox 手机端下一代性能攻坚执行方案：全自动零 `SIGSEGV` 静态打桩 + 4 GiB 统一低地址窗 + 位置无关（PIC）整库 Wasm AOT 预编译

> **文档性质**：可直接交由研发 Agent（Neon）分阶段落地的工程执行规范  
> **制定日期**：2026-12-08  
> **前置共识**：`ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY`（FORT）作为手机主力形态核心权限（易申请）；采用**「以离线/安装期/脱壳后预编译时间，换取运行期极速启动与游戏近原生稳态性能」**的核心策略。  
> **适用范围**：`svbox-Android`（HarmonyOS 手机 0-WCM + FORT 主力版 / 0-ACL 坚盾兜底版）及底层通用容器 `svbox`（100% 通用 POSIX，供后续 `svboxl` 直接复用）。

---

## 一、 现状诊断与核心架构转向

### 1.1 为什么当前版本“可用但不好用”？
在 `HAD-W32` 本机手机模拟包（`org.svbox.android.phonetest`，0-WCM + FORT）上，当前哔哩哔哩冷启约 `4s`、《炉石传说》进 3D 酒馆大门约 `35s`（CPU `440% user / 200% sys`），距离“丝滑好用（App 1.5~2s 秒开、重度游戏 <10s 启动且 60fps 稳态）”存在三大根因：

1. **现有 Wasm L3 形同虚设（真实游戏利用率 < 1%，且重启缓存 100% 失效）**：
   - **ASLR 废掉持久化缓存**：[bridge_entry.cpp](../hap/entry/src/main/cpp/hybrid_runtime/bridge_entry.cpp) 第 689 行将当次运行随机基址 `regs->pc` 混入 `fhash`，且 [wasm_dbt_compiler.cpp](../arm64_jit_core/src/wasm_dbt_compiler.cpp) 将绝对 `funcPc` 硬编码进生成代码——**每次重启 App 基址一变，磁盘 `WasmCache` 全部失效**，更无法在安装期提前预编译。
   - **单函数粒度 + 遇 `BL` 退出 + 跨进程全局锁 RPC**：每次调用抢全局 `g_rpc_lock`、跨进程 `futex` 往返（`~10 µs`），函数内只要遇到一次 `BL/BLR` 就退回容器进程；而真实 C++/C# 代码每 20~30 条指令就有一次调用，导致 99% 的函数无法跑在 Wasm 中（炉石仅 9 个纯计算循环留存 L3）。
   - **512 MiB 共享窗与 64 位原生内存割裂**：Android 进程的 Scudo 堆、ART 对象堆、普通 `pthread` 栈均分布在 512 MiB `memfd` 之外，Unity `libil2cpp.so` 一追对象指针即触发 `slow_load` 预算熔断并被永久拉黑（`state = 3`）。
2. **进程内无 JIT 引擎（T0 + `superblock_pack`）已触及间接跳转物理上限**：
   - **定论**：`loop_kernels.cpp`（Layer B 整循环核）在固定算法紧循环（如 XOR 解密、`memcpy`、矩阵点积）上可达 `1.0×` 原生；但对占 90% CPU 的通用业务代码（如数十万个 C# 方法），`musttail_engine.cpp` 每条（或每小撮）指令仍需一次间接跳转 `BR x16` + 内存数组 `reg[]` 读写，物理天花板锁死在原生 **`25%–35%`**，靠继续堆砌碎片超块无法突破组合爆炸。
3. **跨界 `SIGSEGV` 仍吃掉巨量内核态（炉石 `200% sys`）+ Java 层困在纯解释（`Nterp`）**：
   - [callsite_patches.json](../scripts/callsite_patches.json) 仅手工覆盖 5 个库的 33 个点位，大量系统库间接回调（`BLR/BR`）及部分出向返回（`RET`）仍在触发 `~35 µs/次` 的内核 `SIGSEGV`。
   - 手机端强制 `pm.dexopt.*=verify` 且无 JIT，第三方 App 的 Java/Kotlin 代码 100% 跑在 `Nterp` 解释器上，无任何 AOT 加速。

### 1.2 架构定型（三大支柱，职责彻底厘清）

```text
┌──────────────────────────────────────────────────────────────────────────────┐
│ 支柱 1：零 SIGSEGV 静态打桩跨界层（把 200% sys 内核税压到 < 5%）              │
│  • 离线签名期 BL 共享桩（按寄存器 X0..X29 去重，单库 < 720B 覆盖数千处 BLR）   │
│  • 出向调用 100% 绑定预签名返回蹦床 LR（物理 x30 绝不裸露未签名地址）          │
├──────────────────────────────────────────────────────────────────────────────┤
│ 支柱 2：封版保留 T0 + superblock_pack（零延迟冷启动 & 脱壳推进器 & 坚盾保底） │
│  • 保持现有 asm_exec_core.S + loop_kernels.cpp + musttail_engine.cpp 稳定封版│
│  • 负责：① 首启加壳解密（Layer B 0.1s 破壳） ② 冷门一次性代码 0ms 零等待执行 │
│          ③ AOT 后台编译完成前的无缝过渡      ④ 坚盾守护模式（无 FORT）100% 保底│
├──────────────────────────────────────────────────────────────────────────────┤
│ 支柱 3：4 GiB 统一低地址窗 + 整库/分片 PIC Wasm AOT → 免签 .wcache 机器码     │
│  • App 进程堆/栈/未签名 .so RW 段统一收入 4GiB 对齐 memfd 窗（零减法直访 mem0）│
│  • 仅针对标准 AAPCS64 闭源 .so 离线静态重编译为 PIC 大模块 Wasm（严禁编 .odex）│
│  • 函数内寄存器晋升 Wasm Local + 死 NZCV 消除 + 模块内 BL 原生直调不出 Wasm   │
│  • 借系统 libjsvm.so (FORT) 离线导出免签 .wcache 原生机器码，启动 0.01ms 瞬载 │
└──────────────────────────────────────────────────────────────────────────────┘
```

---

## 二、 必须严守的注意事项与工程红线（Neon 执行前必读！）

> **[!CAUTION] 以下 7 条红线在任何阶段均不得违反，每阶段提交前必须用自动化脚本逐项核验！**

1. **`svbox` 仓库 100% 通用 POSIX 纯净度铁律**：
   - `/storage/Users/currentUser/Workspace/svbox` 的 `git diff` 中 **严禁出现任何** `Android`、`HarmonyOS`、`ohos`、`bionic`、`zygote`、`dalvik`、`art`、`jsvm`、`il2cpp` 等业务耦合词汇或逻辑。
   - 所有在 `svbox` 中新增的能力（如 4 GiB 低地址共享 Arena 接管）必须设计为 100% 通用 Linux 容器参数（例如 `--hybrid-arena-size`、`--hybrid-arena-base`、`--hybrid-arena-min-uid`），确保未来 Linux 容器 `svboxl` 零修改直接复用。
2. **商用手机包安全与兼容红线**：
   - `entry-phone` 与 `phoneLocal` **严禁声明** `ALLOW_WRITABLE_CODE_MEMORY`（0-WCM）；
   - 全端保持 **`HNP = 0`**、`compatibleSdkVersion = "6.1.0(23)"`（`minAPIVersion = 60100023`）；
   - `rootfs14/` 目录保持 **只读 0 字节修改**（所有系统库预签名打桩只能在 `scripts/stage-signed-hsp.py` 打包副本阶段进行，绝不污染源 `rootfs14/`）。
3. **本机测试环境纪律（严禁用 PC 主包代替手机包测性能/兼容性！）**：
   - PC 主包（`org.svbox.android`）拥有 WCM 权限，会静默走匿名可执行页回退从而掩盖手机端崩溃。
   - **所有开发与验收必须在并存的 `phoneLocal` 包（`org.svbox.android.phonetest`，通过 `scripts/build-phone-local-2in1.py` 开启 `SVBOX_PHONE_ADD_FORT=1` 构建）上实测！**
   - 本机安装必须动态读取端口并走 `hda`：
     ```bash
     PORT=$(param get persist.hdc.port | tr -d '[:space:]')
     /data/service/hnp/bin/hda install <path.hap_or_app> --target "127.0.0.1:${PORT}"
     ```
   - Hvigor 构建注意：`hap/oh_modules` 的 `realpath` 必须位于 `hap/` 目录内，严禁软链到工程外部（否则 ArkCompiler 漏编字节码导致启动崩溃）。
4. **严禁破坏或重写已稳定的 `superblock_pack` 与 T0 汇编核**：
   - `superblock_pack/` 与 `hybrid_runtime/asm_exec_core.S` 已封版作为 T0 冷路径底座，**禁止推倒重构或继续无休止堆砌零散超块**；仅允许为其修复明确的出向 `LR` 漏网点或增加 AOT 入口衔接钩子。
5. **ARM64 ABI 与硬件安全铁律**：
   - **`x18` 寄存器严禁触碰**：Android Bionic 将 `x18` 用作 ShadowCallStack，所有手写汇编桩、打桩代码及 C++ 编译必须严格保持 `-ffixed-x18`。
   - **ARMv8.3 PAC/FPAC 规范地址**：任何自定义返回哨兵地址必须满足 38-bit 用户态规范地址（高位 `[63:39] == 0`，如 `0x0000003F500000xxULL`），严禁使用 `0xDEAD...` 等非规范高位地址以免触发硬件 `AUTIASP` `SIGILL`。
   - **反作弊/加固壳指针完整性**：严禁对网易壳/腾讯壳保护的 `ArtMethod` 或全局函数指针做破坏性覆写；跨界拦截优先依靠系统库侧 `SVBXCSH` 静态代码打桩（不改动任何函数指针值）。
6. **严禁盲目全量打桩函数内 `BR Xn`（防破坏 `switch-case` 跳转表）**：
   - 系统库中的 `BR Xn` 大多是编译器生成的函数内 `switch` 跳转表或 `.plt` 桩！自动化打桩工具必须**全量覆盖外部间接调用 `BLR Xn`**，而对 `BR Xn` **必须严格过滤掉 `.plt` 段与函数内 `ADR/ADRP + LDR* + ADD + BR` 跳转表模式**，仅对尾调用（Tail-Call）或 `PROF_SEGV_SRC` 实测确认的跨库 `BR` 点位打桩！
7. **Boehm GC（Unity `SIGPWR` / `SIGXCPU`）与 ART 栈回溯安全边界（严禁将 `.odex` 纳入 Wasm AOT！）**：
   - Unity `libil2cpp.so` 依赖 Boehm GC 向所有线程发 `SIGPWR` 暂停并扫描线程栈与寄存器。任何 Wasm 执行循环必须在回边保留轻量级 `pause_flag` 安全点，且活跃根指针必须在暂停或跨界调阻塞函数前同步可见，杜绝 GC 死锁或误回收导致的随机 UAF。
   - **严禁将 `dex2oat64` 编译出的 `.odex` Quick 机器码喂入 Wasm AOT**：ART Quick `.odex` 使用非标 ABI（`x19 = Thread*`、`[sp, #0] = ArtMethod*`），且 ART Moving GC 与异常抛出（`StackVisitor::WalkStack` → `OatQuickMethodHeader::Contains(pc)` → `StackMap` + `Context::DoLongJump`）强依赖真实物理线程栈与物理 PC。将 `.odex` 放入 JSVM Wasm 执行会直接破坏 ART GC 根扫描与异常 `DoLongJump`。PIC Wasm AOT **严格限定于已越过 JNI `ManagedStack` 锚点边界的标准 AAPCS64 未签名原生 `.so`**。

---

## 三、 分阶段实施路线与详细技术规范

### Phase 1：零膨胀共享桩 `patch_callsites.py` v2 + 出向签名 `LR` 收口（目标：彻底消灭 `SIGSEGV` 内核税）

#### 1.1 痛点与突破原理
当前 [patch_callsites.py](../scripts/patch_callsites.py) 为**每一处** `BLR Xn` 生成独立的 36 字节桩，挤在 RX `PT_LOAD` 末尾 4 KiB 页空隙（slack）中，超过几十个点位就会报 `cave overflows RX page slack`。

**v2 零膨胀共享桩方案**：
将目标点位 `site_va` 处的 `BLR Xn` 直接替换为 **`BL shared_blr_stub_Xn`**（单条 `BL` 指令由硬件在 1 周期内自动设置 `x30 = site_va + 4`！）：
- 按目标寄存器 `n ∈ {0..17, 19..29}` 去重（永不打桩 `x18`；`x30` 极罕见可单独处理），**整个 `.so` 无论有 100 处还是 8,000 处 `BLR`，总共最多只需 29 个共享桩（29 × 24B ≈ 696 字节）**，100% 轻松装入现有 4 KiB RX 页尾空隙，零文件膨胀、零段偏移变化！
- **通用寄存器（`n != 16, 17`）24 字节共享桩模板**：
  ```asm
  shared_blr_stub_xN:                 // 进入时硬件已设好 x30 = site_va + 4！
      adrp  x17, hook_slot_page
      ldr   x17, [x17, #hook_slot_off]
      cbnz  x17, 1f
      br    xN                        // hook 未激活(init/system_server)：x30 已是 site_va+4，直接 BR 零额外跳转！
  1:  mov   x16, xN                   // x16 = target_pc, x30 = site_va + 4
      br    x17                       // 尾跳至 svbox_callsite_dispatch
  ```
- **`x16` / `x17` 专用无损共享桩模板**（利用 AAPCS64 16B 对齐栈暂存，绝不破坏目标地址）：
  ```asm
  shared_blr_stub_x17:
      stp   x16, x17, [sp, #-16]!
      adrp  x17, hook_slot_page
      ldr   x17, [x17, #hook_slot_off]
      cbnz  x17, 1f
      ldp   x16, x17, [sp], #16
      br    x17
  1:  ldr   x16, [sp, #8]             // 取出原 x17 放入 x16 (target_pc)
      add   sp, sp, #16               // 恢复原始 sp（保留原栈帧传参布局！）
      br    x17                       // 尾跳至 svbox_callsite_dispatch (注意先暂存 dispatch 地址或用 x17)
  ```
  *(注：实现 `shared_blr_stub_x17` 时注意最后两步先用 `[sp]` 交换好寄存器再 `add sp, sp, #16; br`，写完必须配单元测试逐寄存器校验栈与寄存器零污染！)*
- **大体积 `.so`（若代码段 > 128 MiB 超出单条 `BL` 范围）**：自动检测段大小，绝大多数系统库（`libart.so` ~10 MB、`libc.so` ~1.5 MB、`libc++.so` ~1 MB）均远小于 128 MiB，脚本对每处 `abs(stub_va - site_va) < 128 MiB` 做强断言。

#### 1.2 全自动离线扫盘工具 `scripts/auto_discover_callsites.py`
1. 自动扫描 `rootfs14` 中所有高频桥接系统库：
   - 第一优先级必扫：`libart.so`（含 `art_quick_invoke_stub`、`art_quick_invoke_static_stub`、`Nterp` JNI 调用点、全部 JNI 入口）、`libc.so`、`libc++.so`、`libandroid_runtime.so`、`libutils.so`、`libbinder.so`、`libbinder_ndk.so`、`linker64`、`libaaudio_internal.so`、`libaudioclient.so`、`libEGL.so`、`libGLESv2.so`、`libvulkan.so`、`libwebviewchromium_plat_support.so`。
2. 静态识别规则：
   - 扫描 `.text` 可执行节内所有 `BLR Xn`（排除 `.plt` 节，排除 `n == 18`）；
   - 结合实机运行哔哩哔哩 + 《炉石传说》导出的 `PROF_SEGV_SRC` 日志，将捕获到的全部剩余 `C:`（入向调用）与确认属于跨库尾跳的 `O:`（`BR Xn` 尾调用，严格剔除函数内 `switch` 跳转表）自动合并生成增强版 `scripts/callsite_patches.json`。
3. **出向返回（`R:` 类 `SIGSEGV`）清零**：
   - 审计 `hybrid_runtime/native_call_tramp.S`、`asm_helpers.cpp`、`bridge_entry.cpp` 与 `superblock_pack/src/musttail_engine.cpp`，确保**所有**从未签名代码调用已签名系统函数的出口均压入已签名的返回蹦床地址作为物理 `x30`，彻底消灭系统函数 `RET` 回未签名页引发的 `SIGSEGV`。

#### 1.3 Phase 1 验收门禁
- `patch_callsites.py` 主机单测覆盖 `X0..X17, X19..X29` 全部共享桩路径；
- `org.svbox.android.phonetest` 跑通 `test_hybrid_jit_e2e.py`、哔哩哔哩、《炉石传说》；
- 炉石运行期 `PROF_ENTRY` / `PROF_CALLSITE` 中 `segv` 计数相比打桩前下降 **> 98%**，CPU 内核态 `sys%` 由 `~200%` 降至 **`< 15%`**，0 崩溃。

---

### Phase 2：App 进程级 `4 GiB` 自然对齐统一低地址内存窗（Unified 4 GiB Low-VA Arena）

#### 2.1 核心目标与零开销寻址数学设计
解决 Wasm32 `Memory 0` 最大 `4 GiB`（`mem64 = no`）无法直访 Android 64 位堆栈的根本矛盾：

- **4 GiB 自然对齐基址选型**：
  在 `svbox`（通用 POSIX 层，`src/payload/logic/hybrid_exec.c` + `dispatch.c`）中，为满足条件的目标进程预留一块 **4 GiB 自然对齐** 的虚拟地址窗口，例如：
  `ARENA_BASE = 0x0000000100000000ULL`（若被占用则依次尝试 `0x2_00000000`、`0x3_00000000`、`0x4_00000000`），底层绑定一个 `4 GiB` 稀疏 `memfd`（`ftruncate(fd, 4GiB)`，内核按需分配物理页，初始物理内存占用为 **0 KB**）。
- **为什么必须 4 GiB 自然对齐？（零减法硬件直访）**：
  当 `ARENA_BASE = (uint64_t)ARENA_HI32 << 32`（低 32 位全为 `0`）时，对于任意 64 位 Guest 指针 `ptr`：
  - **是否在窗内判断**：`(uint32_t)(ptr >> 32) == ARENA_HI32`（仅比较高 32 位！）；
  - **在 Wasm `Memory 0` 中的偏移量**：**`offset32 = (uint32_t)ptr`**（直接截断取低 32 位 `i32.wrap_i64`！**0 次 64 位减法、0 次软件页表查找**！）。

#### 2.2 纳管范围与安全隔离（保持 `svbox` 100% 通用 POSIX）
1. **仅对专有化后的普通应用进程激活**：
   - 在 `svbox` 新增通用选项 `--hybrid-arena-gb 4` 与 `--hybrid-arena-min-uid 10000`。
   - `init`、`zygote64`（`uid=0`）、`system_server`（`uid=1000`）**完全不激活** `memfd` 托管，零系统开销、零跨应用内存共享风险。
   - 当 `zygote64` `fork()` 出子进程并调用 `setresuid`/`setuid` 切换至 `uid >= 10000` 后（或首次映射未签名可执行段时），初始化该进程专属的 `4 GiB` 稀疏 `memfd`。
2. **拦截纳管三类动态内存分配**：
   - **未签名 `.so` 的全部 `PT_LOAD` 段（RW 代码镜像 + `.data` + `.bss`）**：由 `hybrid_linker` / `hybrid_exec` 优先分配在 Arena 内；
   - **应用匿名读写内存（`mmap(NULL, len, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANON, -1, 0)`）**：涵盖 Bionic Scudo `malloc/new` 分配的全部 C++/Il2Cpp 对象堆与 **`pthread_create` 新建线程栈**！将其转换为在 `4 GiB` `memfd` 空闲区间上的 `MAP_SHARED | MAP_FIXED` 分配（维护进程内轻量级位图/伙伴页分配器）；
   - **物理内存回收闭环**：拦截落在该 Arena 区间内的 `munmap` 与 `madvise(..., MADV_DONTNEED / MADV_FREE)`，同步对 `memfd` 执行 `fallocate(arena_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_keep_size, off, len)`，确保长时运行游戏绝不泄漏物理 RAM！
   - **进程内再 `fork()` 防护**：若已激活 `MAP_SHARED` Arena 的应用进程自己又调用了非 `CLONE_VM` 的 `fork()`，子进程对 Arena 的写操作不可污染父进程（可在 `fork` 后子进程重置或对非主渲染子进程关闭 Arena 托管）。
3. **窗外指针无损慢路径（绝不因此拉黑函数！）**：
   - 极少数不在 `[ARENA_BASE, ARENA_BASE + 4GiB)` 内的指针（如 `zygote` 继承的主线程初始栈、只读系统常量区、ART 低 4GB Java 堆对象），走高 32 位不匹配分支调用宿主读写回调，**严禁像旧版那样读 8 次就永久降级整个函数**。

#### 2.3 Phase 2 验收门禁
- `svbox` 单元测试验证 4 GiB 对齐分配、`munmap`/`MADV_DONTNEED` `PUNCH_HOLE` 物理页释放、以及 `fork()` 隔离；
- `svbox` `git diff` 纯净度检查 **0 违规**；
- 在 `org.svbox.android.phonetest` 跑《炉石传说》与哔哩哔哩，统计未签名代码访存地址命中 `[ARENA_BASE, ARENA_BASE + 4GiB)` 的比例达到 **> 95%**，内存占用平稳无泄漏。

---

### Phase 3：`OH_JSVM` 低延迟执行拓扑决胜探针（同进程 vs 1:1 共享 4GB 无锁伴生 Runner）

> **[!IMPORTANT] 必须先用最小探针实测裁决，严禁未验证就直接大改主工程！**

由于容器内 App 是由 Bionic `zygote64` `fork` 出来的（`userspace_exec` 启动容器时已卸载宿主初始 musl 映射），Neon 需编写独立快速验证探针对比以下两种拓扑，限时择优定型：

- **拓扑 A（同进程双动态加载器挂载宿主 `/system/lib64/ndk/libjsvm.so`）**：
  - 验证能否在 Bionic App 进程内独立映射 `/lib/ld-musl-aarch64.so.1` 加载 `libjsvm.so`，通过 ~10 条汇编指令保存/切换 `tpidr_el0`（Bionic TLS ↔ Musl TLS）实现 **同进程 `~80 ns` Wasm ↔ Native 互调**。
  - **必过压力项**：4 个 JSVM Isolate 并发编译/执行 + 模拟 Boehm GC 高频发送 `SIGPWR` 信号 + ART 隐式 NullCheck `SIGSEGV` 连续压测 30 秒。若 V8 内部 `pthread` / 信号栈与 Bionic 存在任何底层冲突，**立即放弃拓扑 A，启用拓扑 B**。
- **拓扑 B（100% 零冲突保底方案：Per-App 1:1 宿主 `JsvmAotRunner` + 4 GiB `MAP_SHARED` 零拷贝内存 + 每线程无锁 SPSC 自旋通道）**：
  - 宿主侧为目标 App 绑定专属 `JsvmAotRunner`（多 Isolate Worker 池），通过 `SCM_RIGHTS` 将 Phase 2 的 **4 GiB `memfd`** 直接零拷贝映射为所有 Worker 的 `WebAssembly.Memory(shared: true, maximum: 65536)`（包括 Guest 栈也在该 4 GiB 窗内，**彻底废除旧版 1.5 KiB `stagedStack` 拷贝**！）；
  - **废除全局 `g_rpc_lock`**：在共享控制区为每个活跃线程分配独立 64B 对齐的 **SPSC 无锁槽位**，采用 **256 次 `yield` 用户态自旋 + 超时 `futex` 睡眠**，将单次跨界延迟从 `10~15 µs` 压至 **`~350–500 ns`**；
  - 配合 Phase 4 的「大模块闭环 Wasm」（内部千次 `BL` 及 `memcpy`/`memset`/`libm` 全在 Wasm 内部跑完，一帧 16.6 ms 仅跨界数十次，总跨界耗时 `< 0.03 ms/帧`）。

---

### Phase 4：位置无关（PIC）整库/分片静态二进制重编译器（`.so` → PIC `.wasm` → 免签 `.wcache`）

在 `arm64_jit_core/` 中新建或升级为工业级静态重编译器 `wasm_aot_compiler.{h,cpp}`（用预编译时间换极致 TurboFan 机器码质量）：

#### 4.1 100% 位置无关（PIC）与永久有效 `.wcache`
1. **彻底剥离 ASLR 地址**：
   - Wasm 模块内部所有代码地址、跳转目标、`ADRP` 页偏移、`ADR` 偏移均使用**相对于 `.so` 加载基址的偏移量 `rel_off`**；
   - 运行期 `.so` 的实际加载基址 `so_base`（以及 `arena_hi32`）作为 Wasm 实例的 Global / 调用参数传入：`effective_va = so_base + rel_off`。
2. **内容寻址缓存键**：
   - `.wcache` 磁盘缓存 Key 严格定义为：`SHA256(compiler_abi_ver || so_build_or_content_hash || chunk_id)`；
   - **效果**：预编译一次永久落盘，App 无论重启多少次、ASLR 基址如何随机变化，`OH_JSVM_CompileWasmModule(..., cachedBlob, ...)` **100% 命中，单模块反序列化加载 `< 0.1 ms`**！

#### 4.2 整库分片（Chunked Whole-Library Module）与零退出内部调用
1. **全量函数边界提取**：
   - 解析 `.eh_frame` 提取全部精确函数区间 `[start_off, end_off)`；对极少数无 `.eh_frame` 条目的内部叶函数，通过全库 `BL imm26` 直接调用目标扫描补全。
2. **分片多函数打包（256 ~ 512 个函数 / Chunk Wasm Module）**：
   - **同 Chunk 内 `BL target`**：直接生成 Wasm 原生 **`call $func_k`**（尾跳转 `B target` 生成 **`return_call $func_k`**），V8 TurboFan 直接编译为原生 ARM64 `BL`，**0 查表、0 退出**！
   - **跨 Chunk `BL` 与间接 `BLR Xn`（C++ 虚表 / C# 委托 / 函数指针）**：
     - 在 4 GiB 共享窗头部维护一张只读 **二级页表索引 `FuncDispatchTable`**（将 `rel_off >> 2` 映射至 `(chunk_id, wasm_table_idx)`）；
     - 同 Chunk 命中直接走 Wasm `call_indirect`（`~5 ns`）；跨 Chunk 在同一个 JSVM Worker 内直接链式派发，**全程不退回容器解释器**！
   - **常见叶库函数直接内联进 Wasm**：
     - 重定位表（`.rela.plt` / `.rela.dyn`）指向 `memcpy`、`memmove`、`memset`、`memcmp`、`strlen`、`strcmp`、`fabs`、`sqrtf`、`sinf`、`cosf`、`floorf`、`ceilf` 等无系统副作用函数时，直接在 Wasm 模块内生成对应 `memory.copy` / `memory.fill` / Wasm 浮点指令或本地快路径，**0 次外部跨界**！

#### 4.3 用离线编译时间换极致代码生成质量（4 项关键编译优化）
1. **SSA / 函数级寄存器晋升（Register Promotion）**：
   - 废除“每条 ARM64 指令读写一次 `Memory 1` 寄存器表”的低效模式！
   - 在每个函数内将用到的 `x0..x28`、`x29(fp)`、`x30(lr)`、`sp` 及 `v0..v31` 声明为 **Wasm 局部变量（`local i64` / `local v128`）**；仅在函数入口按调用约定加载参数寄存器、在跨外部未知调用或退出时写回 `Memory 1`。V8 TurboFan 会将这些局部变量直接分配至宿主手机的 31 个物理 ARM64 寄存器！
2. **死标志位消除（Dead `NZCV` Elimination）**：
   - 编译单个函数前做一次反向活跃性分析（Backward Liveness Pass）：对于 `ADDS`/`SUBS`/`ANDS`/`CMP`，若后续路径在 `NZCV` 被下一条指令覆写前没有任何 `B.cc`/`CSEL`/`CSINC`/`CCMP`/`ADC`/`SBC` 读取标志位，**完全不生成 `NZCV` 计算指令**（可砍掉约 75%~85% 的冗余标志位运算）。
3. **硬件 `SIMD128` 与 `Atomics` 1:1 映射**：
   - 将高频标量 FP 与 128-bit NEON 向量运算（`FADD`/`FMUL`/`FMLA`/`VADD`/`VSUB`/`VMUL`/`VAND`/`VORR`/`VEOR`/`VSHL`/`USHR`/`LD1`/`ST1`/`LDP Q`/`STP Q`）直接翻译为 Wasm `v128` SIMD 指令；
   - 将 `LDAXR`/`STLXR`/`LDADD`/`CAS` 翻译为 Wasm `shared` 内存上的 `i32/i64.atomic.rmw.*` 硬件原子指令。
4. **4 GiB 对齐零减法访存代码模板**：
   - 对每条访存指令生成紧凑快慢双路径：
     ```wasm
     ;; Fast path (>95% hit): (addr >> 32) == arena_hi32 -> direct i32.wrap_i64 load/store on Memory 0!
     local.get $addr64
     i64.const 32
     i64.shr_u
     i32.wrap_i64
     global.get $arena_hi32
     i32.eq
     if (result i64)
       local.get $addr64
       i32.wrap_i64
       i64.load 0   ;; V8 uses hardware 4GiB guard page -> single ARM64 LDR instruction!
     else
       local.get $addr64
       call $host_slow_load64
     end
     ```

#### 4.4 Phase 4 验收门禁
- 离线将真实商业闭源库（哔哩哔哩 `libijkffmpeg.so` / `libkntr.so`、Unity 测试库）整库分片编译为 `.wasm` + 导出 `.wcache`；
- 重启容器改变 ASLR 基址后，`.wcache` 命中率 **100%**，单模块加载耗时 **`< 1 ms`**；
- 计算与对象遍历基准测试吞吐从当前 `musttail` 的 `~15%–25%` 跃升至 **`65%–85%` 原生速度**，且 100% 通过等价性校验。

---

### Phase 5：全自动预编译产品闭环（安装期 `.so` AOT + 首启脱壳快照 AOT + Java 纯数据 `.art` App Image 预热）

1. **时机 A — APK 安装期自动预编译（面向 85%+ 未加壳应用，首次打开即满速）**：
   - 监听容器内 `PackageManager` 新装/更新 APK 事件（或在应用中心安装流程收尾时）；
   - 自动提取 `lib/arm64-v8a/*.so`，跳过已命中 L1/L2-A 官方签名直通池的库，对剩余未签名 `.so` 启动多核并行后台预编译（4 核并行跑 `wasm_aot_compiler` + `OH_JSVM_CompileWasmFunction(JSVM_WASM_OPT_HIGH)` + `CreateWasmCache` 落盘）；
   - UI 提供非阻塞进度提示（「正在预编译原生加速缓存 XX%」），用户即使在预编译中途直接点开应用，未编完分片由 T0 + `superblock_pack` 零卡顿顶上，编完分片即时原子挂载至 `TrampMeta.fast_target`！
2. **时机 B — 首启脱壳明文快照 AOT（专克《炉石传说》网易壳/腾讯壳等加密 `.so`）**：
   - 当 `svbox` 监测到大型加壳 `.so`（如 `libil2cpp.so`）完成内存原地解密并调用 `mprotect(..., PROT_READ | PROT_EXEC)`（或段写静默稳定后）时，将该段解密后的明文代码镜像连同段偏移元数据安全转储至沙盒私有缓存 `files/aot_decrypted_snapshots/<pkg>/`；
   - 后台空闲核心自动对该明文快照执行分片 PIC Wasm AOT 生成 `.wcache`；
   - **二次启动时**：壳解密刚完成触发 `mprotect(RX)` 的瞬间，按解密后代码页哈希直接 **`0.01 ms` 批量挂载预编译好的 `.wcache` 机器码**！
3. **时机 C — 第三方 App Java/Kotlin 层合规冷启加速（`verify` + 纯数据 `.art` App Image，绝不编 `.odex` 进 Wasm）**：
   - 保持 `pm.dexopt.*=verify`（0 字节未签名 `.odex` 机器码，Java 方法 100% 运行在 `android14_core.hsp` 已官方签名的 `libart.so` 原生 ARM64 汇编 `ExecuteNterpImpl` 上，100% 兼容 ART Moving GC、`StackVisitor` 与异常 `DoLongJump`）；
   - 在应用首启落盘 Startup Profile 后（或优化阶段），驱动 `dex2oat64 --compiler-filter=verify` 结合启动 Profile 预生成纯数据 **`.art` App Image（仅 `PROT_READ | PROT_WRITE` 数据映射，0 `PROT_EXEC`）**，提前固化启动期高频 `Class`、`DexCache`、`String` 及直指 `ExecuteNterpImpl` 的 `ArtMethod` 入口，削减 Java 冷启动类解析与校验耗时。
4. **顺手扩充纯净签名 L1 直通池（`third_party_signed_libs/`）**：
   - 除已收录的多版本 NDK `libc++_shared.so` 外，排查主流高频同哈希通用闭源/开源引擎库（如常见固定版本的 `libflutter.so`、纯净 ABI 的 `libzstd`/`liblz4`/`libwebp`/`libpng`/`libjpeg-turbo`/`libsqlite3`），凡 SHA-256 精确命中的直接走 L1 官方签名 `1.0×` 原生直映，省去 AOT 编译时间与内存。

---

## 四、 最终量化目标与总验收清单

在 `HAD-W32` 本机手机模拟环境（`org.svbox.android.phonetest`，0-WCM + `ALLOW_EXECUTABLE_FORT_MEMORY`）及真机上达到以下指标方可结项：

| 验收维度 | 当前基线 | 目标达成线 |
| --- | --- | --- |
| **跨界 `SIGSEGV` 与内核态开销** | 炉石 `~200% sys` | 跨界 `SIGSEGV` 削减 **> 98%**，稳态 **`sys < 15%`** |
| **哔哩哔哩（`tv.danmaku.bili`）启动与滑动** | 冷启 `~4.0s` | AOT 后冷启 **`≤ 2.0s`**，信息流与弹幕视频滑动丝滑无掉帧 |
| **《炉石传说》（`com.blizzard.wtcg.hearthstone`）** | 进 3D 酒馆大门 `~35s`，L3 仅 9 函数 | 首启脱壳正常完成；AOT `.wcache` 生成后二次冷启 **`≤ 10–12s`**，3D 旅馆与对局稳态满帧 |
| **`.wcache` 跨重启 ASLR 命中率** | `0%`（绑定 `funcPc` 每次失效） | **`100%` 命中**（纯 PIC 内容寻址，加载 `< 1 ms`/分片） |
| **未签名闭源 C++/Il2Cpp 综合算力** | `~15%–25%` 原生（`musttail`） | **`65%–85%` 原生**（TurboFan 机器码 + 4GB 零拷贝窗） |
| **合规与纯净度审计** | 通过 | `svbox` **0 业务耦合**、`rootfs14/` **0 修改**、商用包 **0-WCM / HNP=0 / API 23**、坚盾无 FORT 模式无缝回退 T0 不崩溃 |

---

## 五、 推荐给 Neon 的执行顺序与工作纪律

1. **按阶段串行交付，每阶段独立编译、独立实机跑分验收，严禁跨阶段一次性改几千行再联调**：
   `Phase 1（共享桩清零 SIGSEGV）` ➔ `Phase 2（4 GiB 对齐低地址窗）` ➔ `Phase 3（JSVM 拓扑最小探针裁决）` ➔ `Phase 4（PIC 分片 Wasm AOT 编译器）` ➔ `Phase 5（安装期/脱壳后 .so 预编译管线 & 纯数据 .art 预热）`。
2. 每完成一个 Phase，必须同时运行：
   - 主机侧单测（`superblock_pack` / `patch_callsites` / `wasm_aot_compiler` 等价性测试）；
   - `tests/test_hybrid_jit_e2e.py`；
   - `org.svbox.android.phonetest` 真机哔哩哔哩 + 《炉石传说》实测，记录前后量化指标与 `/data/log/faultlog/faultlogger/` 零新崩溃证明至 `docs/EXPERIENCE_LOG.md`。
