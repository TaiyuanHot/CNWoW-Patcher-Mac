# CN-WoW Patcher for macOS

《魔兽世界》国服客户端 **macOS (Apple Silicon `arm64`)** 原生反和谐与载入界面修复工具，灵感与功能完全对齐 Windows 原版 [adavak/CNWoW_Patcher v1.11.0](https://github.com/adavak/CNWoW_Patcher/tree/v1.11.0)。

采用 **Swift / AppKit 原生界面 + 纯 C Mach VM 核心引擎**双层分离架构，零第三方依赖，**绝不修改或重签名暴雪官方客户端文件**。

---

## 核心功能

* **反和谐（魔兽 Forever `_forever_` & 正式服 `_retail_` & 怀旧服 `_classic_`）**
  * 新版国服客户端启动约 759ms 时会把 `overrideArchive` 默认值字节强制写为 `1`（导致传统改 `Config.wtf` / `/console` 失效）。
  * 本工具在游戏进程启动瞬间（自适应 500ms 省电 / 15ms 高速轮询捕获）通过 **`mach_vm_remap` 共享物理内存直写 + `QOS_CLASS_USER_INTERACTIVE` P 核调度 + `CVar*` 双重拦截**，以纳秒级响应拦截游戏写入 `1` 的瞬间并立刻压回 `0`，同时实时读取 `CVar` 运行值验证生效（连续压测 100% 命中，单次锁定仅耗时 ~0.6～0.8 秒，冷启动最长支持 8 秒动态等待）。
* **更新日志**
  * **怀旧服 MoP Classic 5.5.x 支持**：
    * 识别 `World of Warcraft Classic.app`（怀旧服 `_classic_`，熊猫人之谜 5.5.x 使用不同的 App / 可执行文件名）。
    * 修复新版 `CVarBool` 构造函数的自动校准：5.5.x 先把 `this`/默认值挪到 `x20`/`x19` 再 `strb w19, [x20, #0xC8]`，现改为跟踪寄存器拷贝（旧规则保留为回退）；运行时解密等待由 8 秒放宽到 30 秒。
    * 新增 `cnwow-probe refdump`，导出 `overrideArchive` 引用附近指令，方便适配新版本。
  * **v1.12.0（macOS 原生化大升级）**：
    * **极低功耗进程监控**：用单次 `sysctl(KERN_PROC_ALL)` 过滤取代全量 `proc_pidpath` 遍历（系统调用减少 99%+），并支持两档自适应频率（战网未运行时 500ms 省电待机，战网运行或点击启动时自动切 15ms 高速档）。
    * **全盘/全版本自动发现**：通过 macOS LaunchServices + `Battle.net.config` 自动识别装在任意目录或外置 SSD 上的魔兽客户端（`_forever_` / `_retail_` / `_classic_` / `_classic_era_` / `_classic_titan_` / `_anniversary_`），自动读取 `.flavor.info`。
    * **更安全的系统规范**：偏移缓存迁至 `root:wheel (0644)` 的 `/Library/Application Support/CN-WoW Patcher/offsets.tsv`；免密后台服务固定安装至 `/Library/PrivilegedHelperTools/com.cnwow.patcher.helper`，移动 `.app` 位置不再失效，且支持版本不一致检测与一键更新。
    * **Mac 原生交互**：新增主界面与菜单栏同步的**反和谐一键暂停/启用开关**（无需卸载后台服务），支持菜单栏直接「进入游戏」及**「隐藏 Dock 图标（仅菜单栏运行）」**模式。
  * **v1.11.2**：修复点击 App 内「进入游戏」按钮启动魔兽约 11 秒后触发 macOS 隐私框架（TCC 麦克风权限责任进程）崩溃 `SIGABRT` 的问题——改用 `NSWorkspace.shared.openApplication`（LaunchServices）以独立应用身份拉起 `World of Warcraft.app`，与战网启动行为完全一致。
  * **v1.11.1**：核心引擎升级为 `mach_vm_remap` 共享物理内存直写 + `CVar*` 双重拦截 + `Interactive` 调度优先级，解决后台服务偶发未命中问题（实测命中率 10/10 = 100%）；修复切换免密服务时可能出现双 `cnwow-helper` 实例的问题。
  * **v1.11.0**：首个 macOS Apple Silicon 原生版本，完整对齐上游 `v1.11.0`。
* **自动偏移校准 + UUID 缓存（兼容未来小更新）**
  * 已内置魔兽 Forever `1.60.1.71309`（`arm64`）实测偏移（`RVA 0x6326BD8`）与怀旧服 MoP `5.5.4.71317`（`arm64`，`LC_UUID 863CD6B9-…`）实测偏移（`RVA 0x57DF1B8`），零延迟生效。
  * 遇到新版本（新 Mach-O `LC_UUID`）时，自动扫描运行时解密后的 ARM64 `__TEXT,__text`，通过 `"overrideArchive"` 字符串的 `ADRP + ADD` 引用与 `CVarBool` 构造函数自动推导新版本偏移并缓存到 `/Library/Application Support/CN-WoW Patcher/offsets.tsv`。
  * **安全护栏**：写入前严格校验目标 RVA 必须位于 `__DATA` 可写段内，绝不触碰 `__TEXT` 代码段。
* **载入界面修复（仅正式服 `_retail_`，魔兽 Forever 与怀旧服自动跳过）**
  * 扫描私有可写堆内存修改 DB2 `Locale` 的 `ClientDisplayExpansion`（`6 → 11`，解除国服 7.0 军团载入界面锁定）。
  * 支持**混乱模式**（每次启动随机 1.0–12.0 历代登录界面；右键复选框可固定任意版本）。
* **原生 macOS 体验**
  * 顶部菜单栏常驻图标，关闭主窗口自动隐藏后台运行，支持多开独立处理。
  * 一键切换 **「免密后台服务」**（LaunchDaemon）：开启后双击 App 无需每次输密码，甚至不开主界面直接从战网进游戏也能后台自动生效。

---

## 系统前提（必读）

* **硬件与系统**：Apple Silicon Mac（M1 / M2 / M3 / M4 / M5 及后续全系 `arm64` 芯片，macOS 14.0+）。
* **SIP 调试限制**：暴雪官方 `World of Warcraft.app` 启用了 Hardened Runtime（无 `get-task-allow`），macOS 默认会阻止任何外部程序（包括 `root`）对其调用 `task_for_pid()`。因此使用前需在恢复模式**仅放开调试限制**（保留文件系统、内核扩展等其余全部 SIP 保护）：

### 恢复模式操作步骤（约 2 分钟）

1. 点左上角苹果菜单 → **关机**。
2. **长按电源键 / Touch ID 键不松手**，直到屏幕出现 **“正在载入启动选项”** 再松开。
3. 点击 **“选项”** → **“继续”** → 选择管理员账号并输入密码。
4. 顶部菜单栏点击 **“实用工具” → “终端”**，执行：
   ```bash
   csrutil enable --without debug
   ```
5. 执行完成后输入 `reboot` 回车重启回到系统。

> **如何随时还原出厂 SIP？** 再次进入恢复模式终端执行 `csrutil enable` 并重启即可 100% 恢复。

---

## 安装与使用

### 方式一：下载预编译版本（Releases）

1. 前往本仓库 **Releases** 页面下载 `CN-WoW-Patcher-Mac-*-arm64.zip` 并解压。
2. 将 `CN-WoW Patcher.app` 拖入「应用程序（`/Applications`）」文件夹。
3. **如遇“已损坏 / 无法验证开发者 / 双击打不开”**（由于未使用付费 Apple Developer 证书公证），在终端执行：
   ```bash
   xattr -cr "/Applications/CN-WoW Patcher.app"
   codesign --force --deep --sign - "/Applications/CN-WoW Patcher.app"
   ```
4. 双击打开 `CN-WoW Patcher.app`：
   * 首次打开会弹出系统密码框以启动底层核心服务（若希望以后免输密码，可点击右下角 **「安装免密服务」**）。
   * 保持程序运行（或已装免密后台服务），从**战网**或点击 App 内 **「▶ 进入游戏」** 启动游戏即可；状态栏变绿并显示 `已生效` 即成功。

### 方式二：从源码本地编译

需要已安装 Xcode Command Line Tools（`xcode-select --install`）：

```bash
git clone https://github.com/vecelli12/CNWoW-Patcher-Mac.git
cd CNWoW-Patcher-Mac
make app
rm -rf "/Applications/CN-WoW Patcher.app"   # 先删旧版：原地覆盖会导致签名缓存失效，核心服务启动即被系统杀掉
cp -R "build/CN-WoW Patcher.app" "/Applications/CN-WoW Patcher.app"
```

---

## 项目结构

```text
CNWoW-Patcher-Mac/
├── core/
│   ├── mach_patcher.h        # Mach VM 核心引擎公共接口
│   └── mach_patcher.c        # 进程发现、Mach-O 解析、ARM64 自动偏移校准、反和谐盲写、正式服载入界面扫描
├── helper/
│   └── cnwow_helper.c        # root 权限常驻/按需守护进程（Unix Socket IPC + UUID 偏移缓存）
├── cli/
│   └── cnwow_probe.c         # 命令行诊断、校准与验证探针（status / calibrate / dump / pin）
├── app/
│   └── main.swift            # 原生 Swift / AppKit 暗色界面与菜单栏托盘
├── scripts/
│   ├── build_app.sh          # 编译、生成图标、打包 .app 与本地签名脚本
│   └── make_icon.swift       # 原生 CoreGraphics 图标生成器
├── .github/workflows/
│   └── release.yml           # Apple Silicon (macos-15) 自动编译与 Release 发布
├── Makefile
├── LICENSE
└── README.md
```

---

## 致谢与免责声明

* **致谢**：核心反和谐思路、载入界面 DB2 内存签名与界面风格均参考自 [adavak/CNWoW_Patcher](https://github.com/adavak/CNWoW_Patcher)。
* **免责声明**：本工具仅修改游戏进程数据段/堆区中的显示配置，不修改代码段与磁盘文件，也不提供任何影响游戏平衡的功能；但修改运行中游戏内存仍存在触发暴雪反作弊检测（Warden）的理论风险，请自行评估并承担使用风险。
