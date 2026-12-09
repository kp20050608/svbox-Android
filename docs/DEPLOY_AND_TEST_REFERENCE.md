# SVBox 构建、签名与多端（PC / Pad / 手机 / 云调试）部署参考

> 本文件作为 `svbox-Android` 项目级持久化操作记忆，记录已实测验证的构建、签名与多端安装（含 **使用 `hda` 直接签装到鸿蒙 Pad / 手机 / 云调试**）方法，避免重复踩坑。

---

## 1. 工具链环境变量（HarmonyOS PC 本机）

```bash
export CLT=/data/service/hnp/hmos-clt.org/hmos-clt_1.0.0
export DEVECO_SDK_HOME=$CLT/sdk
export PATH=$CLT/node/bin:$CLT/ohpm/bin:$CLT/hvigor/bin:$PATH
export TMPDIR=/tmp
```

- `hda` 稳定路径：`/data/service/hnp/bin/hda`（不在默认 `PATH` 中）。
- **重要**：每次修改原生 C++ 代码后，构建前先清掉 `hap/entry/build/default/{outputs,intermediates/package,intermediates/stripped_native_libs}`，防止 Hvigor 增量 `ProcessLibs` 打包旧版 `.so`。

---

## 2. 使用 `hda` 签名并安装到不同目标设备

### 2.1 安装到 **远程鸿蒙 Pad（平板）或手机**（无线调试 / 局域网 `IP:PORT`）
`hda` 支持直接把任意未签名 `.hap` 经无线调试签名并推送安装到鸿蒙 Pad / 手机（自动读取 `module.json5` 中的权限/ACL 并生成对应设备的调试 Provision）：

```bash
# 直接签名并安装到远程 Pad（支持自动获取目标设备 UDID 并签发调试 Profile）
/data/service/hnp/bin/hda install <path.hap> --target "<PAD_IP>:<PAD_PORT>"

# 如需额外追加 Provision ACL（可重复传多个 --acl）：
/data/service/hnp/bin/hda install <path.hap> \
  --target "<PAD_IP>:<PAD_PORT>" \
  --acl ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY

# 安装后直接远程拉起应用 & 查看 WARN/ERROR 日志与崩溃日志：
hdc -t "<PAD_IP>:<PAD_PORT>" shell aa start -b org.svbox.android -a EntryAbility
hdc -t "<PAD_IP>:<PAD_PORT>" hilog -x | grep -iE "svbox|SvboxAndroid|EntryAbility" | tail -n 80
hdc -t "<PAD_IP>:<PAD_PORT>" shell ls -lt /data/log/faultlog/faultlogger/ | head -n 15
```

### 2.2 仅签名不安装（用于 **华为云调试 Pad / 手机** 上传）
华为云调试上传 `.hap` 需要已签名包；使用 `hda --keep-signed` 即可快速签出调试包（不触发本机 `bm install`）：

```bash
# 默认复用运行中的鸿蒙调试助手（HDAssistant）签名材料，2 秒出包
/data/service/hnp/bin/hda install <unsigned.hap> \
  --keep-signed <out-debug-signed.hap>

# 为指定云手机/云平板 UDID 签发（若云调试平台不自动重签）
/data/service/hnp/bin/hda install <unsigned.hap> \
  --udid "<DEVICE_UDID>" \
  --keep-signed <out-cloud-signed.hap>

# 带受限 ACL（例如手机端 JSVM Wasm JIT 的 FORT 权限）
/data/service/hnp/bin/hda install <unsigned.hap> \
  --acl ohos.permission.kernel.ALLOW_EXECUTABLE_FORT_MEMORY \
  --keep-signed <out-fort-signed.hap>
```

### 2.3 安装到 **本机鸿蒙 PC**
```bash
# 先唤醒鸿蒙调试助手以复用原证书（避免 9568332 签名冲突）
aa start -b com.hdassistant.app -a EntryAbility
PORT=$(param get persist.hdc.port | tr -d '[:space:]')
/data/service/hnp/bin/hda install <path.hap> --target "127.0.0.1:${PORT}"
aa start -b org.svbox.android -a EntryAbility
```

> 注意：`persist.hdc.port` 随无线调试开关变化，必须动态 `param get` 读取，不可写死；不可省略 `--target`（否则回退 `bm install` 失败）。

---

## 3. 正式 Release `.app` / `.hap` 打包与签名

使用项目内已验证脚本（自动清理原生缓存、构建 Release、核验 `libentry.so` 符号、`deviceTypes=['2in1','tablet']`、0 HNP、并用 `signing-release/` 签名和 `verify-app` 校验）：

```bash
python3 /storage/Users/currentUser/Workspace/svbox-Android/scripts/sign-release-app.py
```

产出目录（已在 `.gitignore` 中排除，绝不提交）：
- `release-out/svbox-Android-<ver>-<code_ver>-release-signed.app`（AGC 上架包）
- `release-out/svbox-Android-<ver>-<code_ver>-release-signed.hap`（本地/Pad Release 验证包）

---

## 4. Pad（平板）排查注意事项

- `svbox-Android` 当前 `module.json5` 的 `deviceTypes` 为 `["2in1", "tablet"]`；
- 涉及 PC 专属能力（如 `StatusBarTray` 状态栏托盘、`READ_WRITE_DESKTOP_DIRECTORY` 桌面目录）在平板上可能行为不同或不可用，复现测试版问题时优先拉取：
  1. `/data/log/faultlog/faultlogger/*org.svbox.android*`（`jscrash` / `cppcrash` / `appfreeze`）；
  2. `hilog -x | grep -iE "svbox|SvboxAndroid|EntryAbility|StatusBar"`；
  3. 应用沙盒内运行日志（`filesDir` 下的 `svbox` / `binderd` / `daemon` 日志）。
- 如需无电脑直连排查用户反馈问题，可在 UI 设置页提供「一键导出诊断日志包」功能（打包 sandbox 日志 + 设备信息 + 最近报错摘要）。
