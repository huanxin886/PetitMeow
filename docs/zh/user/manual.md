# PetitMeow（星布喵）用户手册

**简体中文** · [English](../../en/user/manual.md) | [返回首页](../../../README.md) · [更新日志](../../../CHANGELOG.md) · [构建指南](../../../BUILDING.md)

欢迎使用 PetitMeow（星布喵）。这是一款面向《星布谷地》（*Petit Planet*）Android 端的纯离线开源自动化客户端与资源包（基于 MaaFramework `v5.16.1` 与 Project Interface V2），内置 **30 项任务**（**6 个分组**）、**8 套一键预设** 与 **184 项可调参数**，支持官服 / B 服 / 国际服 / 自定义包名切换以及 Shizuku、Root、无障碍 + MediaProjection 三种运行后端。

> PetitMeow 是独立开源项目，仅通过图像识别与模拟触控交互，不读取或修改游戏内存、不篡改游戏文件。第三方自动化工具仍可能不符合游戏服务条款，使用前请自行评估风险。

## 目录

- [快速开始](#快速开始)
  - [硬件配置分级与「检查本机配置」](#硬件配置分级与检查本机配置)
- [主界面与任务队列](#主界面与任务队列)
- [运行后端与虚拟屏](#运行后端与虚拟屏)
- [日常领奖与福利](#日常领奖与福利)
- [自动钓鱼与定时赶海](#自动钓鱼与定时赶海)
- [3D 信标寻路](#3d-信标寻路)
- [常驻探索辅助](#常驻探索辅助)
- [资源包热导入与实机校准](#资源包热导入与实机校准)
- [本地 MCP 服务与 BYOK AI 助手](#本地-mcp-服务与-byok-ai-助手)
- [安全护机与隐私设置](#安全护机与隐私设置)
- [更新、日志与诊断](#更新日志与诊断)
- [常见问题](#常见问题)

---

## 快速开始

### 环境要求

- **系统版本**：Android 9 及以上（`minSdk 28`，`targetSdk 36`，应用 ID `io.github.huanxin886.petitmeow`）。后台虚拟屏需 **Android 10+** 及 Shizuku / Root 后端。
- **设备架构**：CI 默认提供 `arm64-v8a` 版本，并支持 `x86_64` 构建，内置 16 KB（`0x4000`）页对齐的原生 Agent `libpetit_agent.so`。
- **游戏客户端**：支持通过全局选项 **`Game_ClientServer`** 切换 **官服（`com.miHoYo.Planet`，默认）/ B 服（`com.miHoYo.Planet.bilibili`）/ 国际服（`com.HoYoverse.Planet`）/ 自定义包名（`Game_CustomPackage`）**，并自动联动启停与岛屿/蓝图任务（单任务仍可独立覆盖；内置识别以简体中文界面为基准）。
- **推荐画面配置**：
  - 优先使用 **`1280×720`（16:9 横屏，240 DPI）** 或 **`1920×1080`（280 DPI）后台虚拟屏**（内置 720P + 1080P 双层资源），支持后台虚拟屏与主屏前台动态迁移。
  - 在游戏内打开 **手机 → 设置 → 画面**，将 **`UI缩进` 设为 `0.0`**，并尽量关闭会大幅改变色温或亮度的第三方滤镜与系统护眼叠加层。

### 硬件配置分级与「检查本机配置」

客户端内置四档实时硬件与运行环境评估引擎（判定严格按 **`完全不可使用 > 可能存在问题 > 性能最好 > 推荐`** 优先级执行），综合了 **《星布谷地》官方安卓配置基线** 与 **PetitMeow 后台虚拟屏 + 本地多模型视觉推理（`≤50%` 核数并发）** 的实机负载：

- **《星布谷地》官方安卓配置参考**：
  - **官方最低**：骁龙 855 / 天玑 1000 / 麒麟 990 及以上（8 核 ARM64）、`6 GB` 内存、Android 9.0（`API 28`）及以上、预留 `≥ 12 GB` 可用存储；官方不支持手机模拟器。
  - **官方推荐**：骁龙 8 Gen 1 / 天玑 9000 / 麒麟 9010 及以上（主流旗舰大核 `≥ 3.0 GHz`，麒麟 9010 为 `12` 线程 `2.30 GHz` 低频高 IPC 架构）、`8 GB` 及以上内存、Android 16 及以上、预留 `≥ 12 GB` 可用存储（兼容鸿蒙）。
- **实机校准原则**：
  - **内核内存 carveout 校准**：Android `ActivityManager.MemoryInfo.totalMem` 会扣除 Modem/GPU 预留空间（`4 GB` 实测约 `3.5–3.9 GiB`，`6 GB` 约 `5.2–5.85 GiB`，`8 GB` 约 `7.2–7.8 GiB`，`12 GB+` 约 `10.8+ GiB`），下列内存门槛均按真实内核读数校准。
  - **CPU 核心主频与 SELinux 防误杀红线**：只读遍历 `cpu0..cpu(N-1)` 的 `cpufreq/cpuinfo_max_freq`（回退 `scaling_max_freq`）；若因 SELinux 限制无法读取主频（`≤ 0`），**绝不触发「完全不可使用」或「可能存在问题」启动警告**，仅阻止误晋升为「性能最好」（最高评为「推荐的配置」），并在体检弹窗中诚实标注「系统受限未能读取主频」。
  - **系统版本与剩余存储说明**：系统门槛参考官方最低 Android 9 / 推荐 Android 16，但结合本工具虚拟屏机制保留实机工程门槛（Android 10+ 推荐、Android 12+ 最佳），避免因官方推荐写 Android 16 而误判 Android 12–15 旗舰手机；存储检测面向**已装游戏后的剩余可用空间**（游戏本体官方另需预留 `≥ 12 GB` 存储）。

| 档位 | 精准准入门槛 | 预期体验与运行表现 | 手动启动策略 |
| :--- | :--- | :--- | :--- |
| **性能最好的配置** | 零阻断与零风险项，且同时满足：Android 12+（`API ≥ 31`）、64 位 ABI（`arm64-v8a` / `x86_64` 且无模拟器缺库）、真实 CPU **`(≥ 8 核且主频 ≥ 2.8 GHz)` 或 `(≥ 12 线程且主频 ≥ 2.3 GHz)`**（兼容麒麟 9010/9020 等低频高 IPC 旗舰）、内核总内存 `≥ 9.0 GiB`（`12 GB+` 标称）且当前可用 `≥ 2.5 GiB`、剩余存储 `≥ 6.0 GiB`（游戏本体另需 `≥ 12 GB`）、Shizuku / Root 可用且受管视觉模型全部就绪 | 后台 `720P`/`1080P` 虚拟屏 + 5 指原生多点触控 + `≥ 4` 线程双模型满速并发，长期挂机稳定流畅 | 静默直接启动（零打扰） |
| **推荐的配置** | 零阻断与零风险项，未同时达到全部旗舰门槛（典型区间：Android 10+ 参考官方推荐 Android 16 与虚拟屏机制、`≥ 4` 核且主频 `≥ 2.2 GHz` 或主频受限不可读时封顶此档、`8 GB` 标称内存即实测 `6.5–9.0 GiB`、可用内存 `≥ 1.0 GiB`、剩余存储 `≥ 2.0 GiB`、Shizuku / Root 可用且模型全部就绪） | 达官方推荐内存与主流大核主频基线：支持后台虚拟屏、原生多点触控与完整视觉识别，日常/钓鱼/赶海均可顺畅运行 | 静默直接启动（零打扰） |
| **可能存在问题的配置** | 未触发阻断项，但命中以下任意 1 项：Android 9（`API 28`，无后台虚拟屏）、`2–3` 核 CPU（推理上限仅 `1` 核，单线程串行）、CPU 最高主频 `1.6–2.2 GHz`（入门全小核或限频云机）、内核总内存 `4.5–6.5 GiB`（`6 GB` 标称，仅达游戏官方最低线，同开虚拟屏与视觉识别易杀后台）、当前空闲内存 `< 1.0 GiB` 或系统低内存、剩余存储 `0.5–2.0 GiB`、无障碍仅前台模式、所选 Shizuku/Root 未安装、缺少部分视觉模型、资源包仍在初始化或部分系统内存/存储指标读取受限 | 可启动运行，但可能出现卡顿、识别降速、仅前台受限、多点触控降级或后台被系统杀进程 | **启动前弹窗提示**（可勾选「永不提示」） |
| **完全不可使用的配置** | 命中以下任意 1 项即归入：低于 Android 9（`API < 28`）、纯 32 位 ABI、`x86_64` 模拟器安装缺原生桥接库的 APK、单核 CPU、CPU 最高主频 `< 1.6 GHz`、内核总内存 `< 4.5 GiB`（`≤ 4 GB` 标称，低于游戏官方 `6 GB` 最低线）、剩余存储 `< 512 MiB` 或资源包初始化失败损坏 | 原生组件无法加载、频繁 OOM 闪退或无法解包资源，强行运行极大概率立即失败 | **启动前强警示弹窗**（仍可手动确认强行启动或勾选「永不提示」） |

- **设置页一键自检**：前往 **设置 → 性能与温控守卫 → 检查本机配置**，设置行右侧会实时展示当前四档评级徽章与核心主频摘要；点击打开弹窗即可查看 8 项实测明细（系统 API、CPU ABI、真实核数与 `≤50%` 线程上限、CPU 最高主频与频簇 / SoC 型号、总/可用内存、剩余存储、控制后端状态、受管视觉模型数）、《星布谷地》官方基线说明、命中风险说明及完整四档标准，并可随时点击「重新检测」。
- **启动前风险提醒与「永不提示」**：
  - 仅在主界面或悬浮窗点击启动且实测评级为「可能存在问题的配置」或「完全不可使用的配置」时触发提醒（悬浮窗自动使用内嵌遮罩卡，避免系统浮窗崩溃）；定时任务与本地 MCP 后台调用天然豁免。
  - 若选择勾选「永不提示」并点击「仍然启动」，该标记仅保存在本机（**严禁随跨机配置备份导出/导入**）；后续随时可在 **设置 → 性能与温控守卫 → 检查本机配置** 弹窗中一键点击 **「恢复启动前风险提示」** 重新开启。
  - 仅点击「取消」时，无论是否临时勾选「永不提示」都不会写入落盘。
- **可折叠列式「分模型精度」**：在 **设置 → 性能与温控守卫 → 分模型精度** 默认折叠以保持设置页整洁（搜索定位时自动展开），折叠态直接展示已安装模型数与可切换项数；展开后按屏幕宽度自适应列对齐渲染各模型卡片（含等宽模型标识与当前生效精度徽章），无拥挤截断。

### 首次启动步骤

1. 获取最新的 `PetitMeow-<version>-arm64-v8a.apk` 并安装：可通过 [GitHub Releases](https://github.com/huanxin886/PetitMeow/releases) 永久免费直下（包含正式版、Beta 及每日预览版）；若国内访问 GitHub 缓慢，也可前往 [**Mirror酱高速下载**](https://mirrorchyan.com/zh/projects?rid=PetitMeow) 获取正式版与 Beta 预发布 Tag 版（应用内「设置 → 更新检查」同样支持配置 Mirror酱 CDK 一键加速更新）。
2. 首次启动会弹出欢迎与隐私声明（默认关闭遥测），阅读确认后进入主界面。
3. 前往 **设置 → 运行后端** 选择运行模式（推荐 **Shizuku**；无电脑或不想提权可选 **无障碍 + MediaProjection**），按引导授予通知（Android 13+）、电池优化「不受限制」及悬浮窗权限。详细步骤见 [后端配置与降级说明](setup-backends.md)。
4. 确认显示模式：
   - **后台虚拟屏（推荐）**：选择 `720P`（`1280×720`），并在任务队列顶部勾选 **启动并进入星布谷地（`PetitStartApp`）**。
   - **前台模式**：手动打开游戏并进入主世界可操作画面，可通过悬浮球启停任务。
5. 切换内置预设或勾选所需任务，展开调整参数后点击 **开始任务**。

### CI 预览版 APK 签名提示

- 正式版（`release.yml`）与官方 CI / 每日预览版（`ci.yml`、`nightly-preview.yml`，自 `v0.2.3-preview.20261207.562` 之后标注「正式 Release 签名」的构建）均使用 `huanxin886/PetitMeow` 持久化 Release Keystore 签名，**支持预览版与正式版之间直接覆盖升级**。官方签名公钥证书 SHA-256：`38:87:D9:63:02:D8:7B:F1:8D:48:71:39:CD:4B:4B:33:7B:51:86:01:41:D1:31:B1:65:AB:8F:AD:14:5D:46:67`（紧凑格式 `3887d96302d87bf18d487139cd4b4b337b51860141d131b165ab8fad145d4667`）。
- 若你当前安装的是更早期的**临时测试签名**预览版（`≤ v0.2.3-preview.20261207.562`）、本地 `debug.keystore` 包、PR 试构建包（`pr-check.yml` 有意不传入任何 Secrets）或未配置 `ANDROID_KEYSTORE_*` 的 Fork 仓库产物，跨签名升级时 Android 会拒绝覆盖安装。请先在 **校准模式** 导出校准包 `.zip`、在 **岛屿地图编辑器** 导出地图覆写 `.zip` 备份，卸载旧包后再安装新包，后续即可持续覆盖升级。

---

## 主界面与任务队列

### 单任务与队列执行

- 任务按 **6 个分组**组织（`game_control` 游戏启停、`routine` 日常领取、`periodic` 钓鱼与赶海、`mapping` 地图与采集、`assist` 常驻探索辅助、`developer` 开发与调试，默认折叠），共 **30 项任务**。
- 在主界面勾选任务后点击 **开始任务**，客户端会按列表自上而下顺序执行；也可单独触发某一条任务、拖拽调整执行顺序，或展开每条任务调整专属选项（共 **184 项参数**）。
- **任务页与快捷入口**：任务页已精简冗余顶栏，直接呈现可折叠分组、任务卡片状态徽章、**岛屿地图编辑器**入口与**星球蓝图包管理**入口。
- **页面队列循环**：支持为配置页设置循环开关、循环次数、轮次间隔秒数与遇错停止策略。
- **游戏启停与全局多服选择**：
  - 全局选项 `Game_ClientServer` 统一管理官服 / B 服 / 国际服 / 自定义包名，自动同步至 `PetitStartApp`、`PetitStopApp` 及岛屿/蓝图任务。
  - `PetitStartApp`（启动并进入星布谷地）：超时 `300s`、默认开启 `StartApp_AutoRelaunch`，自动串联 `PetitStartGame` 完成 2 帧 HUD 确认。
  - `PetitStopApp`（关闭星布谷地）：建议放在挂机队列末尾，仅按白名单关闭目标游戏包。

### 8 套内置一键预设

| 预设 ID | 中文名称 | 默认编排任务 | 适用场景 |
| :--- | :--- | :--- | :--- |
| `DailyClaims` | **日常领奖一条龙** | `PetitStartApp`、`PetitClaimMail`、`PetitClaimEvents`、`PetitClaimFootprints`、`PetitClaimEncyclopedia`、`PetitClaimBazaarDaily`、`PetitRedeemCodes`、`PetitStopApp` | 一键串联每日福利与签到；启动、兑换码与关闭默认取消勾选，按需开启 |
| `FixedFishing` | **定点自动钓鱼** | `PetitFixedFishing`、`PetitStopApp` | 面向水面持竿定点挂机（默认 `20` 竿、`v034_classic` 抛竿、ONNX 融合、补食、OCR 与红线温和脉冲） |
| `CoastalFishing` | **海岸巡逻海钓** | `PetitStartApp`、`PetitCoastalFishing`、`PetitStopApp`（默认关） | **正常海岸巡逻钓鱼预设（`PatrolOnly = off`）**：默认 `loop` 往返、`smart` 智能疾跑、`contour_2d`、`v034_classic` 抛竿、地图定位与缓存导航 |
| `CoastalPatrolAcceptance` | **纯海岸巡逻验收（零开图不钓鱼）** | `PetitCoastalFishing`（`PatrolOnly = on`） | 专用纯巡逻回归预设（关闭开图与缓存图，不抛竿），用于独立验证海岸巡逻与栈桥绕行 |
| `CoastalPickup` | **定时自动赶海** | `PetitCoastalPickup`、`PetitStopApp` | 沿沙滩双道巡逻 `5` 分钟，仅拾取贝壳与珊瑚枝、屏蔽雪球并联动钳子赶海（默认 `1` 轮） |
| `ExplorationFull` | **常驻探索全开** | `PetitExplorationAssist` | 手动跑图伴随辅助，默认开启节拍演奏、对话、吃食、收线、拾取、跳跃、钳子、捕虫与烹饪 9 项子功能 |
| `AutoWoodcutting` | **白线砍树** | `PetitAutoWoodcutting`、`PetitStopApp` | 默认 `Wood_SpeciesMode = shake_then_chop` 沿路面白色指引线自动摇果砍树，亦兼容岛屿全景缓存 |
| `InlandLakeFishing` | **鱼塘沿线钓鱼** | `PetitInlandLakeFishing`、`PetitStopApp` | 默认 `PondFish_RouteMaterial = white_line`、`PondFish_CastStrategy = v034_classic` 沿鱼塘路线巡航钓鱼 |

### 实时指标条、底部停靠日志、小地图卡片与悬浮球

- **实时遥测指标条（`@@PETIT:METRIC@@`）**：运行期间顶部/任务页实时展示 **FPS（当前 / P50 / P95）**、已执行步数、目标进度与模板匹配分。
- **紧凑实时小地图卡片（`LiveMinimapCard`）**：任务页内嵌当前缓存岛屿的缩略实时位姿与路径视图，点击即可进入全屏交互式 **岛屿地图编辑器（`IslandMapEditorScreen`）**。
- **底部停靠运行日志**：主界面底部实时展示当前阶段、识别命中、钓获/拾取计数与异常告警，可随时展开排查，或打开 **运行诊断面板（`RunDiagnosticsSheet`）** 查看历史报告与脱敏截图。
- **MAA 风格左栏公告弹窗**：首次加载或资源包版本更新时以 MAA 同款左侧竖向导航栏与圆角强调条样式呈现多节说明与注意事项，确认后可随时在设置/关于页重看。
- **定时任务与前台提醒**：定时页支持按时间计划自动启动指定配置页。系统会检查电池优化白名单等健康项；若当前处于**仅前台模式**（例如无障碍后端），会显示提醒——锁屏或未处于游戏前台时无法无人值守操作，建议定时挂机搭配 Shizuku / Root 后台虚拟屏使用。
- **悬浮球与透明悬浮小地图（`FloatingX`）**：提供可拖拽吸边悬浮球用于启停任务与一键进入校准；在 **Shizuku / Root 后台虚拟屏** 运行时（硬守卫 `(shizuku|root) && activeVirtualDisplayId > 0`），还可在主屏 `Display #0` 上开启透明悬浮小地图（支持点击穿透运行 ↔ 快捷编辑切换；无障碍模式下进程级自动隐藏）。

---

## 运行后端与虚拟屏

PetitMeow 支持 **三种截屏与触控后端**，可在 **设置 → 运行后端** 随时切换，底层通过环境变量 `PETIT_BACKEND_MODE` 告知 Native Agent：

| 对比项 | Shizuku（推荐） | Root | 无障碍 + MediaProjection |
| :--- | :--- | :--- | :--- |
| 权限来源 | 无线调试 / ADB（`shell` UID 2000） | Magisk / KernelSU / APatch | 普通应用 + 无障碍 + 录屏授权 |
| `PETIT_BACKEND_MODE` | `shizuku` | `root` | `accessibility` |
| 前台模式 | 支持 | 支持 | 支持 |
| 后台虚拟屏（Android 10+） | 支持（`720P` / `1080P`） | 支持（`720P` / `1080P`） | **不支持**（自动回退前台） |
| 触控通道 | `MaaAndroidNativeController` | `MaaAndroidNativeController` | `MaaCustomController`（JNI + `dispatchGesture`） |
| 多指并发 | 最多 5 触点（`contact 0..4`） | 最多 5 触点（`contact 0..4`） | 自动降级为分段单指（禁止冲突并发） |
| 钓鱼红线控线脉冲 | `45ms` 按住 / `115ms` 松开 | `45ms` 按住 / `115ms` 松开 | 自动放宽为 **`85ms` 按住 / `195ms` 松开** |

### 虚拟屏规格与 `PetitStartApp` 必选要求

- 内置两档虚拟屏预设（定义于 `petitmeow.pi-profile.yaml`）：
  - **`720P`（推荐）**：`1280×720`，`240 DPI`，`PETIT_SAFE_INSETS = 0,0,0,0`
  - **`1080P`**：`1920×1080`，`280 DPI`
- 新建的后台虚拟屏（`MaaFwVirtualDisplay`）初始没有任何应用画面。使用虚拟屏挂机时，**必须在队列开头勾选 `PetitStartApp`（启动并进入星布谷地）**：它会拉起 `com.miHoYo.Planet` 并自动串联 `PetitStartGame`，跳过白屏/黑屏过场、在检测到登录/验证弹窗时暂停等待手动处理、点击「开始游戏 / 进入游戏」，并**连续 2 帧确认主世界右上 HUD** 后才进入后续任务。

> 完整配对步骤、Root 授权、无障碍建图手动缩放与 Android 14–16 MediaProjection 细节请阅读 [后端配置与降级说明](setup-backends.md)。注意：无障碍前台模式下 **FloatingX 透明悬浮小地图会自动禁用并关闭**，执行建图/更新任务时会提示手动双指缩放到最小地图视角。

---

## 日常领奖与福利

游戏内日常周期均按每日 **`06:00` AM** 刷新（`DAILY_RESET_HOUR = 6`，日内节点为 `0 / 6 / 10 / 16 / 18 / 22` 点，非 `04:00`）。以下 **7 项**任务均位于 `routine`（日常领取）分组，可独立运行或组合编排：

| 任务 ID | 中文名称 | 核心行为 | 关键选项与安全护栏 |
| :--- | :--- | :--- | :--- |
| `PetitClaimMail` | **领取飞件箱** | 打开手机底栏飞件箱，自动切换分类并一键领取全部附件 | `Mail_DeleteRead`（默认 `off`，保留已读邮件；开启后领完删除） |
| `PetitClaimEvents` | **活动中心签到与领奖** | 进入活动中心处理签到页，并安全扫描其余带红点/可领按钮的活动页，优先点击「一键领取 / 全部领取」 | `Events_MaxRounds`；**严格排除付费与跳转关键词**：`购买`、`充值`、`前往`、`去完成`、`解锁`、`兑换`、`抽取`、`祈愿`，绝不误触商城或氪金项 |
| `PetitClaimFootprints` | **领取络米足迹** | 打开络米足迹手册，逐页领取已达成的常驻与每日足迹奖励 | `Footprints_MaxRounds`；自动关闭获得物品弹窗 |
| `PetitClaimEncyclopedia` | **领取万象收藏图鉴** | 进入万象收藏，识别带橙色礼盒角标（`gift_badge`）的分类、子页与里程碑并领取 | `Encyclopedia_MaxRounds`；仅领取已完成项 |
| `PetitClaimBazaarDaily` | **领取星空街市日常** | 在星空街市打开街市导览，领取「每日交游」下全部可领奖励 | `BazaarDaily_MaxRounds`；若当前位于本星，请先前往星空街市或配合寻路使用 |
| `PetitRedeemCodes` | **批量兑换礼包码** | 自动进入 **手机 → 设置 → 账号 → 兑换** 批量输入并提交 | `Redeem_UseBuiltin`（默认 `on`，读取 `resource/data/redeem_codes.json` 内置 **11 个国服公测兑换码**，2026-12-04 更新）+ `Redeem_CustomCodes`（自定义补充码，自动去重） |
| `PetitNpcChat` | **友邻 NPC 对话** | 面向友邻发起并推进多轮对话（支持 17 位友邻预设、重新锁定等待与胶囊状态机加固） | `NpcChat_TargetName`、`NpcChat_Rounds`（**8 档**：`1 / 5 / 10 / 20 / 50 / 100 / 150 / infinite` 无限轮直到手动停止）、`NpcChat_PreferGoldChoice`（默认 `on`）；自动避开 `送礼`、`赠送`、`传送`、`商店`、`购买`、`委托`、`拍照`、`星海航行`、`出海` 等高风险选项 |

---

## 自动钓鱼与定时赶海

本分组（`periodic`）包含 **5 项钓鱼任务** 与 **1 项定时赶海任务**。全部 5 张 `fishing/` 视觉模板均已替换为手机端 `1280×720` 原生样本。

### 5 项钓鱼任务与 1 项赶海任务

| 任务 ID | 中文名称 | 适用场景与站位 | 默认参数与特点 |
| :--- | :--- | :--- | :--- |
| `PetitFixedFishing` | **定点自动钓鱼** | 河塘、水池或固定海边钓点；面向水面持竿启动 | 默认 `20` 竿、4 套抛竿策略（默认 `v034_classic`）、`fish_det` v8 FP16-B/INT8 融合、背景差分收线、焕彩截图（默认遮黑 UID）与自动补食 |
| `PetitCoastalFishing` | **海岸巡逻海钓** | 本星或海岛沙滩、浅滩 | 默认正常钓鱼（`PatrolOnly = off`），默认启用 `beach_seg` 与 `coastal_seg` 四步安全双模协同（可涉水浅滩严隔于导航深海掩膜外），支持 `loop` / `one_way`、**3 档疾跑**（`smart` 智能降速 / `always` / `off`）、4 套抛竿策略、恒速转镜、二级脱卡、焕彩截图与**钓后保持持竿不再反复开工具栏** |
| `PetitRiverFishing` | **河道巡逻钓鱼** | 淡水河岸沿线巡逻钓河鱼 | 默认 `20` 条 / `15` 分钟；支持 `loop` / `one_way`、4 套抛竿策略、焕彩截图，自动过滤地图覆盖帧避免误判水面 |
| `PetitInlandLakeFishing` | **鱼塘沿线钓鱼** | 本星内陆鱼塘沿路巡航钓鱼（Issue `#473`） | 13 项选项，集成 `inland_seg`（FP32/INT8）内陆水域与白线 3 类分割并支持 `PondFish_RouteMaterial` **7 种路面材质**（`white_line` / `urban_asphalt` / `retro_street` / `square_stone` / `fan_stone` / `multi_road` / `custom`）、4 套抛竿策略（默认 `v034_classic`）、浮漂落水轮询确认、偏离有界回线与防涉水禁疾跑 |
| `PetitBazaarBridgeFishing` | **星空街市绕桥钓鱼** | 星空街市运河拱桥附近 | 支持 4 套抛竿策略与 `BazaarFish_AvoidCompetition`（默认 `on`，检测到同点位抢鱼时避让）；当前仍以常规定时路线巡航为主 |
| `PetitCoastalPickup` | **定时自动赶海** | 沙滩定时巡逻拾取与钳子赶海 | **双道防涉水偏移**，集成 15 类 `beachcombing_det` + `beachcombing_det_crop` 赶海检测（远距螯龙虾 `512×512` 裁窗复核、`{6, 9}` 警戒有界停等与 class 14 礁岩 4px 深海擦除，缺模型无缝回退 LAB 显著度）；默认 `shell_coral` 仅捡贝壳与珊瑚枝、**屏蔽雪球（`on`）**、**联动钳子赶海（`on`）**、缓存地图校准与二级脱卡；默认巡逻 `5` 分钟、轮次间隔 `30` 分钟、循环 `1` 轮 |

### 手机端核心触控、视觉与推理机制

- **恒定像素速度转镜与 1080P 物理短边 DPI 补偿（Issue `#10`）**：离散开环转镜硬封顶 `<= 650 px/s`（避开 Fling Boost 拐点），支持 `720P` / `1080P` 巡航限速与 DPI 斜率自动补偿（会话在线标定 > 全域标定缓存 > DPI 公式），并透传真实物理短边 `PETIT_DISPLAY_SHORT_SIDE`，保障 1080P 设备在框架 720P 截帧下灵敏度与速度上限依然精准。
- **196 点标定抛竿扇区与 4 套统一抛竿策略（Issue `#712`）**：全 5 种钓鱼任务均可在选项中切换 4 套抛竿策略：
  - **`v034_classic`（默认）**：0.3.4 经典轻转柔靠、咬钩立即长按起竿；
  - **`mobile_refined`**：严格鱼心距离护栏、双次偏心收心与停滞重靠岸；
  - **`center_recheck`**：零提前量 + 松手前无遮罩全帧复核微调；
  - **`flick_cast`**：甩枪直达 + 稳态观测复核松手。
  内置按竿前身体预对准（`|Δθ| <= 45°`）、Anti-Windup 限幅、`>=260ms` 静止防误转镜、`t=0.30s` 红球早停中止朝陆起手，以及**钓后保持持竿不再反复打开工具栏收竿**。
- **相位对齐静态红度背景差分（Issue `#482`）与红线控线**：`ReelBackgroundModel` 自动扣除静态红木栈桥/红灯柱/粉沙滩干扰；开启 `*_GentleRedline` 后 Shizuku / Root 执行 `45ms / 115ms` 温和点按，无障碍自动降级为 `85ms / 195ms`。
- **7 模型全双精度 ONNX、设置页动态切换与 `<=50%` CPU 线程上限**：彻底移除旧 `fish_n_640.onnx`，全量内置 **7 套视觉模型 × 原版 + 静态 QDQ U8S8 INT8 变体（共 14 份非 OCR `.onnx`）**：`coastal_seg`、`fish_det` v8、`reticle_cls`、`inland_seg`、`beach_seg`、`beachcombing_det`、`beachcombing_det_crop`（缺任意模型均平滑回退纯视觉）。可在 **设置 → 性能与温控守卫 → 分模型精度**（默认折叠列式卡片）按实际安装变体切换各模型精度，并受真实 CPU 总核数 `<= 50%`（最少 1 核）硬上限保护，避免挂机过热与卡顿。
- **焕彩渔获自动截图、来电挂断与零饥饿补食**：4 项主钓鱼任务（定点/海岸/河道/鱼塘）支持开启 `*_RadiantScreenshot` 自动保存焕彩渔获截图（默认开启 `*_RadiantScreenshotMaskUid` 涂黑右下角 UID）；同步内置 1.5s 节流来电自动挂断、月卡弹窗护栏、零饥饿自动补食与本地钓鱼统计账本。

---

## 3D 信标寻路

`PetitAutoNavigate`（自动信标寻路，位于 `assist` 分组）通过追踪屏幕内的任务/友邻 3D 靶心信标引导角色奔跑前往目标位置。

- **主要选项**：`Nav_TargetName`（目标友邻或地点名称）、`Nav_TimeoutS`（默认 `120s`）、`Nav_AllowSprint`（允许冲刺）、`Nav_AllowJump`（允许跳跃）。
- **信标识别**：使用手机端原生模板 `nav/beacon_bullseye.png`（`0.5×` 粗搜 + `1.0×` 椭圆掩膜精匹配，`CC ≥ 0.82`）在 `beacon_search` `(20, 40, 1240, 610)` 内定位目标。
- **俯仰极性自适应**：部分设备或控制设置下纵向拖屏与镜头上下方向相反。Agent 会记录 `last_pitch_dy` 与信标 Y 坐标变化方向，连续反向时自动翻转 `pitch_sign`（无需手动改配置）。
- **冲刺与卡死侧绕（Flanking）**：跑动期间按需点击 `sprint_button` `(962, 587)` 与 `jump_button` `(992, 411)`；若画面停滞卡在树木、栏杆或礁石前，自动交替向右（`+1`）/ 向左（`-1`）侧向绕行脱困。
- **后端差异**：
  - **Shizuku / Root（含后台虚拟屏）**：左手虚拟摇杆 `(266, 523)`、右手安全视角拖拽 `(660, 290)`（单段限幅 `|dx| ≤ 220, |dy| ≤ 130`，约 `5.0 px/deg`）与跳跃/冲刺可多指并发。
  - **无障碍前端**：自动降级为「单指短步推进 → 停步转视角 → 继续推进」，绝不注入冲突多指。

### 岛屿全景建图、白线砍树与星球蓝图只读预演

在 **`mapping`（地图与采集）** 与 **`assist`（常驻探索辅助）** 分组中提供以下地图建图、路线砍树与实验性蓝图规划能力：

| 任务 ID | 分组 | 中文名称 | 核心能力 |
| :--- | :--- | :--- | :--- |
| `PetitIslandMapInit` | `mapping` | **初始化岛屿地图** | 最大放大 `flat_grid` 平面逐格拼接 + BPP 208×144 地形融合与 1:1 规整裁框；Shizuku/Root 自动双指缩放，无障碍模式提示手动缩放 |
| `PetitIslandMapUpdate` | `mapping` | **增量更新岛屿地图** | 刚体配准并重采样回旧全景坐标系，内置摇果树防退化保护，**100% 保留 `user_overrides.json`** |
| `PetitAutoWoodcutting` | `assist` | **白线砍树** | 支持沿路面白色指引线直采（Issue `#427`，免强制开图，`Wood_SpeciesMode` 5 档：`all` / `shake_then_chop` / `shake_only` / `fruit_only` / `plain_only` + 低纹理光流兜底），同时兼容 `IslandPanoramaCache` + `user_overrides.json` 白/黑名单与 `06:00` 日切 |
| `PetitPlanetBlueprintBuild` | `mapping` | **星球蓝图自动建设（实验性）** | **实验性 / 仅只读规划预演**：支持蓝图包管理（`BlueprintPackManagerSheet`）、离线三方差异分析、KEEP 保护区校验与零触控 `dry_run` 拓扑分批预演；**当前实机自动建造（`verified_batch`）受 B1/B3 标定门禁 fail-closed 拦截，不会落指自动施工** |

- **应用内交互式地图编辑器（`IslandMapEditorScreen`）**：支持点击排除/恢复/强制包含单棵树、长按改写树种类型、拖拽框选 **白名单 `include_zones`** 与 **黑名单 `exclude_zones`**、手动新增节点、阻挡格画笔、30 步撤销、重置误报、SAF `.zip` 离线导出/导入，保存时原子递增 `revision++` 供运行中的 Agent 实时热重载。
- **双模小地图与主屏硬隔离**：除任务页内嵌的紧凑 `LiveMinimapCard` 外，Shizuku / Root 后台虚拟屏运行时可在主屏 `Display #0` 开启 **FloatingX 透明悬浮小地图**（硬守卫 `(shizuku|root) && activeVirtualDisplayId > 0`，`accessibility` 进程级自动隐藏），支持点击穿透运行态 ↔ 快捷编辑态一键切换。

> **状态边界**：M1–M4 与白线砍树/铺路/鱼塘钓鱼已在 `v0.3.5` 正式落地；`PetitPlanetBlueprintBuild` 当前仅开放蓝图包管理与零触控 `dry_run` 规划预演，自动落指建造需待后续实机标定门禁完成后评估开放。详见 [移动端图标资产与寻路索引](../dev/mobile-asset-and-nav-index.md)。

---

## 常驻探索辅助

### 综合调度器 `PetitExplorationAssist`（11 级优先级）

手动跑图游玩时，运行 **综合常驻探索辅助（`PetitExplorationAssist`）** 即可在后台轮询画面并按严格优先级执行伴随动作（`Explore_MaxMinutes = 0` 表示持续运行直到手动停止）。高优先级激活时会阻塞低优先级，并带冷却与退出保护期防止连环误触：

| 优先级 | 子功能 | 开关选项 | 冷却 / 保护机制 | `ExplorationFull` 默认 |
| ---: | :--- | :--- | :--- | :---: |
| **1** | 节拍演奏 | `Explore_EnableRhythm` | 命中即独占阻塞至本场结束，冷却 `2.0s` | 开 |
| **2** | 自动对话 | `Explore_EnableDialogue` | 激活时阻塞 3–11 项；退出后保留 `0.55s` 动作 / `0.60s` 吃食保护期 | 开 |
| **3** | 自动吃食 | `Explore_EnableAutoEat` | 冷却 `4.2s`（连续 2 次无恢复拉长至 `8.0s`），进食保护期 `2.4s` | 开 |
| **4** | 钓鱼自动收线 | `Explore_EnableAutoReel` | 冷却 `0.80s`，进食保护期内暂停 | 开 |
| **5** | 自动拾取 / 采集 | `Explore_EnablePickup` | 冷却 `0.24s`；模板 + 炭棕胶囊局部 OCR + 拒收签名缓存 | 开 |
| **6** | 自动跳跃 | `Explore_EnableAutoJump` | 冷却 `0.55s`，避开对话退出保护期 | 开 |
| **7** | 赶海钳子 | `Explore_EnableTongs` | 冷却 `0.75s`，与捕虫共享 `0.5×` 黄色候选且同帧互斥 | 开 |
| **8** | 自动捕虫 | `Explore_EnableBugCatch` | 冷却 `0.75s`，与钳子同框互判防串触发 | 开 |
| **9** | 自动烹饪 | `Explore_EnableCooking` | `15s` 武装窗，仅在主世界持竿 HUD 隐藏时触发 | 开 |
| **10** | 络米足迹顺手领 | `Explore_EnableFootprints` | 冷却 `1.60s`，仅打开足迹界面时触发，带 `header_signature` 防死循环 | 关（可手动开） |
| **11** | 万象收藏顺手领 | `Explore_EnableEncyclopedia` | 冷却 `1.60s`，与足迹同帧互斥，带 `header_signature` 防死循环 | 关（可手动开） |

### 8 项独立探索辅助任务

若只需要单一能力，也可以直接勾选以下独立任务：

- **`PetitAutoCooking`（自动烹饪）**：在灶台界面启动，默认上限 `20` 道（`Cooking_MaxDishes`），支持 `Cooking_SkipAnimation` 跳过动画与 `Cooking_AutoConfirm` 关闭「获得物品」和熟练度展示页。
- **`PetitAutoPickup`（自动拾取 / 采集）**：替代 PC 端 `[F]` 键帽检测，结合手机原生 `pickup_text.png` 模板与**炭棕交互胶囊快速检测器**，仅对胶囊局部运行离线 OCR；默认开启 `CoastalPickup_BlockSnowball` 拦截「拾取雪球」，并支持 `Pickup_Whitelist` / `Pickup_Blacklist` 自定义词表。NPC 对话、坐下、收回等非安全词会写入短期签名缓存，避免重复 OCR 或误触。
- **`PetitAutoBugCatch`（自动捕虫）**：在 `catch_search` 区域检测到黄色捕虫图标后，对 `cast_button` 执行 **`0.42s` 长按松手**捕获，并与钳子模板互判防止误触发。支持 `BugCatch_MaxCatches`、`BugCatch_AutoEat`、`BugCatch_MaxMinutes`。
- **`PetitAutoTongs`（自动钳子赶海）**：检测到黄色赶海钳图标后执行 **`0.42s` 长按松手**捕获，同样与捕虫图标同框互判防串触发。支持 `Tongs_MaxCatches`、`Tongs_AutoEat`、`Tongs_MaxMinutes`。
- **`PetitAutoRhythm`（自动节拍演奏）**：针对国服移动端 **30 FPS 锁帧**（`kLowFpsMedDtS = 0.034s`，单帧约 `33.3ms`）调优，支持单帧切姿确认与同键连击 `RETRIG`；视觉读取主持人姿态并在演奏阶段点击 `rhythm_key_a` / `w` / `d`（按键按住 `22ms`，抓帧锁止 `95ms`）。可通过 `Rhythm_ReplayBiasMs`（默认 **`-15ms`**）微调设备触控延迟。
- **`PetitAutoReel`（手动抛竿自动收线）**：手动抛竿后自动监测咬钩、高速收线、红线温和控线、零饥饿吃食与渔获名 OCR 统计。
- **`PetitAutoEat`（零饥饿自动吃食）**：**双轨检测**——同时监测右下角 `0` 体力橙色数字（`hunger_zero`）与顶部低体力暗条/提示吐司（`low_stamina_strip` / `low_stamina_toast`），空槽自动跳过；若误触发过饱确认弹窗，优先通过 OCR 定位「取消」（兜底点 `overeat_cancel`）安全取消。默认 `Food_MaxEatAttempts = 2`。
- **`PetitAutoDialogue`（自动对话推进）**：联合识别奶油底色气泡（`bubble_interior`）、右上引号（`bubble_quote`）与底部呼吸泪滴箭头（`continue_cream` / `continue_gold`）；遇到不可跳过演出三点波浪 `○ ○ ○`（`continue_dots`）自动等待，遇到右侧分支选项胶囊（`dialogue_choice`）时按 `Dialogue_PauseOnChoice` 默认暂停交由玩家选择。

> **模板采集提示**：部分场景门控模板（如 `rhythm/*.png`、`cook_*.png`、`food_*.png`、`gift_badge.png`、`continue_dots.png`）在当前版本暂沿用 PC 基准裁剪；如在真机命中偏低，可使用下方 **实机校准模式** 连拍裁剪覆写。

---

## 资源包热导入与实机校准

### 三层资源解析优先级

Native Agent 与客户端按以下顺序解析图像模板、锚点配置、模型与 Pipeline（高优先级命中即覆盖低优先级）：

1. **`<piRoot>/overrides/`（最高优先）**：存放用户实机校准的 `profiles/<width>x<height>.json`、`profiles/default.json` 与裁剪模板 `images/<rel>.png`。**升级 APK 或热导入新资源包时绝不清空。**
2. **热导入的 `resource.zip`**：在设置页导入的新版独立资源包，无需等待重新编译 APK 即可更新模板、兑换码或 Pipeline。
3. **APK 内置 `assets/pi.zip`（兜底）**：随安装包打包的默认离线资源包。

### 完整包与 `-lite` 精简包

| 资源包类型 | 包含内容 | 构建方式 / 适用场景 |
| :--- | :--- | :--- |
| **完整包（`.zip`）** | `interface.json`、`manifest.json`、720P + 1080P 双层资源、37 张模板、10 份 Pipeline、兑换码、**PP-OCRv6 small 模型**（`det.onnx`、`rec.onnx`、`keys.txt`）与 **7 套视觉模型全双精度（14 份非 OCR `.onnx`）**（`fish_det`、`coastal_seg`、`reticle_cls`、`inland_seg`、`beach_seg`、`beachcombing_det`、`beachcombing_det_crop` 及对应 `*_int8.onnx`） | 默认打包；适合首次安装或离线完整热更新 |
| **精简包（`*-lite.zip`）** | 排除 `resource/model/**/*.onnx`，保留脚本、模板、锚点、词典与数据文件 | `scripts/build-resource-pack.ps1 -NoModels` 或 Gradle `-PbundleModels=false`；体积更小，缺模型时自动纯视觉回退 |

### 实机校准模式（重构竖向面板 + 3 种抓拍 + 51 个槽位）

通过 **悬浮球面板 → 校准模式** 或 **App 设置 → 实机校准** 进入纯离线全屏横屏画布（抓拍图仅暂存本地 `cacheDir/calibration/`，绝不上传；手动 51 槽校准覆写与重解 PI 收纳于设置页默认折叠的开发者抽屉）：

- **3 种抓拍方式**：
  1. **立即抓拍**：适合常规常驻 HUD（钓竿钮、摇杆、手机菜单、对话气泡）。
  2. **3 秒倒计时**：适合切回游戏打开弹窗、标题页或按住蓄力浮标的画面。
  3. **连拍 5 帧（`300ms` 间隔）**：适合咬钩金光 `bite_icon`、鱼线变红、黄色钳子/捕虫图标、节拍横幅等瞬时状态。
- **重构校准面板与 51 个槽位**：升级为**竖向滚动面板 + 单槽/全量重置 + 图标与叠层大小实时预览**，完整覆盖 **`18` 个点位（`points`）+ `33` 个识别框（`rois`）**，采用 `MatchHeight` 九宫格安全区换算（基准高度 `refHeight = 720.0`，前台自动读取挖孔 `DisplayCutout` 与手势条 insets，虚拟屏 insets 为 `0,0,0,0`）。支持双指缩放、拖拽准星/矩形四角，以及直接裁剪保存模板 PNG 到 `overrides/images/`。
- **单帧四角自动校准（`AutoCornerCalibrator`）**：在空闲主世界抓拍帧上点击 **四角自动校准**，纯离线识别左上手机、右上 HUD、右侧工具列与左下摇杆 4 处地标并弹出 **预览确认对话框**，确认后才写入偏移覆写。
- **离线 Zip 导出 / 导入**：通过 Android SAF 将整个 `overrides/` 导出为 `.zip` 备份或分享给同机型玩家；导入时强制执行 **zip-slip 路径穿越校验**。

> 全部 51 个槽位的坐标表、默认锚点与首次校准推荐顺序见 [实机校准指南](calibration-guide.md)。

---

## 本地 MCP 服务与 BYOK AI 助手

> **彻底解耦声明**：**本地 MCP 服务（`mcp/`）** 与 **手机端 BYOK AI 助手（`ai/`）** 互相零依赖、完全独立，仅共同复用底层无协议业务内核 `capability/`。**两者均默认关闭**，配置分别存储在独立的 `SharedPreferences`（`petit_mcp_settings` 与 `petit_ai_settings`）中，且**不随主配置导出**。关闭其一不会影响另一项。

### 本地 MCP 服务（`mcp/`，默认关闭）

供 PC 或本机外部 AI 工具（Claude Code、Codex、Cursor 等）直接复用 PetitMeow 的运行后端与虚拟屏：

- **纯本地、零联网**：内置纯 JDK Streamable HTTP 服务，不依赖第三方 HTTP 库，不内置也不调用任何大模型 API。
- **62 个工具 + 6 个只读资源**（三档独立权限热生效，无需重启端口）：
  - `READ_ONLY`（**19 个工具**，开启 MCP 后默认放行）：状态、任务列表、选项、手册、备份、脱敏日志、健康检查、锚点、缓存岛屿查询，以及 **`export_diagnostic_bundle`**（S0.5 6 件脱敏诊断包）、**`inspect_resources`**（资源包/模型变体盘点）与 3 个蓝图只读工具（`blueprint_list_packs` / `blueprint_inspect_pack` / `blueprint_diff_and_plan`）。
  - `CONFIG_WRITE`（**19 个工具**，默认关闭）：增删改排任务、原子批量修改（自动备份）、锚点覆写、会话热覆盖、自定义礼包码、岛屿地图覆写（`set_map_overrides`）、**`manage_resources`** 与 4 个蓝图包管理工具。
  - `VIRTUAL_DISPLAY_CONTROL`（**24 个工具**，默认关闭）：严格锁定 `MaaFwVirtualDisplay`（`displayId > 0`），**禁止对主屏 `Display #0` 做无人值守触控**；截屏默认 `mask_uid=true` 涂黑右下角 UID；底层 `--probe` 支持 **8 项**离线视觉操作（含 `nav_detect` 与 `inspect_coastal_ai`），并包含受 B1/B3 标定门禁保护的 `blueprint_dispatch_build`。
  - **6 个只读资源**：`petitmeow://status`、`petitmeow://tasks`、`petitmeow://anchors`、`petitmeow://templates`、`petitmeow://manual` 与 **`petitmeow://blueprints/active`**。
- **接入方式**：
  - **`adb forward` 回环隧道（强烈推荐）**：仅监听 `127.0.0.1:18421`，搭配纯 Python 3 标准库 stdio 代理 `scripts/mcp/petitmeow_mcp_proxy.py` 与 `64` 位小写 hex Bearer 令牌使用。
  - **局域网 LAN 直连（需显式 Opt-in）**：开启前弹出风险确认，监听 `0.0.0.0:<port>`（明文 HTTP），**仅限受信任的私有局域网临时使用**，严禁在公共 Wi-Fi 下开启。

> 全部 62 个工具清单与客户端 JSON 配置模板见 [MCP 服务使用指南](mcp-guide.md)。

### 手机端 BYOK AI 助手（`ai/`，默认关闭）

面向希望在手机内直接用自有大模型做诊断与问答的用户（Bring Your Own Key）：

- **自填 OpenAI 兼容接口与硬件级密钥加密**：仅允许 `https://` 或显式本机 loopback HTTP 的 `baseUrl`。API Key 使用 **`AndroidKeyStore` + `AES/GCM/NoPadding`**（`256-bit` 密钥，别名 `maafw.ai-byok-key`，每次加密由 Keystore 生成 12-byte 随机 IV）封装后落盘，日志与异常严禁回显明文或密文片段。
- **显式知情同意弹窗**：总开关开启后必须先同意 `AiConsentDialog` 告知才会发起任何请求。
- **敏感工具人工审批门禁（`PendingToolApproval`）**：AI 对话可自动调用只读工具，但任何涉及配置写入或虚拟屏控制的工具调用都会挂起为**批准 / 拒绝卡片**，展示工具名与脱敏参数摘要，仅在用户手动点击「批准」后才按单一档位放行该次调用。
- **脱敏日志诊断**：发送前全量经 `TelemetryScrubber` 脱敏，过滤密钥、路径与隐私字段。
- **公告礼包码提取**：从粘贴的官方公告文本中提取兑换码，默认**掩码显示**（可手动切换显示明文），并可按需写入自定义兑换码列表。
- **VLM 慢通路异常兜底（默认关闭）**：仅用于异常卡死或未知弹窗研判，禁止用于高频钓鱼/寻路。强制执行五道硬守卫：
  1. 需同时开启总开关、知情同意、`vlmFallbackEnabled` 并配置 `visionModel`；
  2. **`≥ 15s` 冷却**（互斥锁防并发穿透）+ 每日调用额度限制；
  3. 发图前**强制经 `UidMasker` 涂黑右下角 UID**；
  4. **CAPTCHA / 反机器人硬阻断**：一旦命中验证码、滑块或人机验证特征立即返回 `BlockedCaptcha`，绝不返回任何点击坐标；
  5. **默认 `ADVISE_ONLY` 仅给文字建议**；即使切到 `SAFE_DISMISS`，命中 **付费 / 登出 / 消耗** 关键词或 `1280×720` 越界坐标时也会 fail-closed 拦截。

---

## 安全护机与隐私设置

- **RAII `TouchGuard` 触点保护**：Native Agent 所有按下/滑动/长按触控槽均由 `TouchGuard` 生命周期托管。无论任务正常结束、抛错、超时还是手动急停，析构时必然释放全部活跃触点，防止虚拟摇杆卡死或长按不抬手。
- **双音量键急停（`300ms`）**：开启辅助服务后，在任务运行期间（`isBusy`）**`300ms` 内同时按下音量上键 + 音量下键**，立即终止当前任务、释放全部触点并弹出提示。
- **温控降载与风控硬熔断（默认开启）**：`:core` 内置活跃的 **`ThermalGuardPolicy`**（可在设置页管理，默认开启：电池温度达 `42°C` 触发 3× 降载抽帧、达 `45°C` 暂停冷却，并在降温至 `41.5°C` / `40.5°C` 后迟滞恢复）与 **`RiskPopupCircuitBreaker`**（检测到 `@@PETIT:RISK@@` 异地顶号、人机验证码或账号异常提示时立即停机熔断）。
- **推理线程 `<=50%` 硬上限、可折叠分模型精度与本机配置检测**：基于真实 CPU 总核数自动钳制 ORT 线程上限（`max(1, floor(realCores * 50%))`）并结合核心最高主频与《星布谷地》官方基线进行四档硬件评估，在设置页提供默认折叠、自适应列对齐的分模型 `FP32` / `INT8` 动态切换列表，以及「检查本机配置」8 项实测明细与可重置的启动前风险提醒。
- **双 Opt-in 可选匿名遥测与 6 类涂黑诊断抓图包（均严格默认关闭）**：集成 `sentry-android-core`（已禁用 auto-init，锁定 `isSendDefaultPii = false`、`isAttachViewHierarchy = false`、`traces_sample_rate = 0.0`），主开关 `telemetryEnabled` 与独立二级开关 `telemetryAttachScreenshots` **均为默认 `false`** 且各自配有独立知情同意弹窗：
  - 仅开启 **主开关 `telemetryEnabled`** 时：匿名上报崩溃堆栈、经 `TelemetryScrubber` 脱敏的失败摘要与 `run_metrics`（**默认零截图**）。
  - 仅当用户额外主动开启 **二级开关 `telemetryAttachScreenshots`** 并确认后：本地启用统一的 **6 类涂黑诊断抓图包**（在 `.staging/` 完成右下角 UID 涂黑后再原子落盘，设置页直观显示样本数与字节数，支持一键导出脱敏 ZIP 或一键清空；单次失败事件最多附带 **1 张 `<= 250 KiB` 的涂黑 JPEG**）。
- **云备份与换机迁移排除**：`backup_rules.xml`（API ≤ 30）与 `data_extraction_rules.xml`（API 31+）已将 `petit_mcp_settings.xml`（MCP Bearer 令牌）、`petit_ai_settings.xml`（BYOK 加密 API Key）与 `unlock/`（录制的解锁手势）同时排除出 Android 云备份与换机数据迁移，敏感凭证永不离开本机。
- **`interface.json` 外链白名单**：资源包校验脚本（`scripts/build-resource-pack.ps1`）与 CI 强制限制 `interface.json` 中的 `http(s)://` 外链——仅放行顶层 `github` 仓库地址与 `telemetry.sentry.dsn`（标准 HTTPS Sentry / GlitchTip DSN），并校验零附件采样率；其余任何键名或键值出现外链均直接拦截报错。

---

## 更新、日志与诊断

### 应用内更新与 ABI 匹配规则

- 客户端内置 GitHub Releases 更新检查（`GitHubUpdate.kt` / `UpdateVersion.kt`），完整兼容 **SemVer 2.0.0 预览版**（例如 `v0.2.3-preview.<YYYYMMDD>.<commitCount>`），并在更新弹窗中自动剥离 Release 正文的下载表注释块。
- **Mirror酱高速下载与加速更新**：正式版与 Beta 预发布 Tag 版已接入 [**Mirror酱（资源 ID：`PetitMeow`）**](https://mirrorchyan.com/zh/projects?rid=PetitMeow) 自动同步。首次下载若 GitHub 访问缓慢可直接前往 [已有 Mirror酱 CDK？前往 Mirror酱 高速下载](https://mirrorchyan.com/zh/projects?rid=PetitMeow)；应用内「设置 → 更新检查」同样支持切换 Mirror酱通道并填入 CDK 一键加速更新。GitHub Releases 永久免费直下（每日 / CI 自动预览版仅发布于 GitHub Releases）。
- **ABI 挑包规则**：
  - 安装**单 ABI 包**（如 CI 默认产出的 `PetitMeow-<version>-arm64-v8a.apk`）时，优先匹配同 ABI 资产（`arm64-v8a` → `arm64` → `aarch64`），找不到时回退到 `universal` 通用包。
  - 安装 **`universal` 通用包**（文件名不含任何 ABI 标记）时，**只匹配 `universal` 包**，不会自动降级换成单 ABI 包。
  - 详见 [CI / CD 工作流说明](../dev/ci-workflows.md)。

### S0.5 统一脱敏 6 件诊断包与运行诊断面板（`RunDiagnosticsSheet`）

- **S0.5 统一脱敏 6 件诊断包**：即使从未启动任务（`executionId == null`，例如 Shizuku 或授权阶段出错），也可通过设置页或 MCP `export_diagnostic_bundle` 一键导出包含 **`manifest.json`、`summary.txt`、`events.jsonl`、`progress.json`、`display.json`、`config.redacted.json`** 的脱敏 `.zip`（附可选涂黑证据图与近 7 天框架日志，不含明文凭据/密码）。
- 每次运行会自动向 `<piRoot>/debug/runs/<run_id>/report.json` 写入本地诊断报告（**最多保留近 30 次运行**，并在日志导出 ZIP 中一并打包）。
- 打开 **运行诊断面板（`RunDiagnosticsSheet`）** 可按标签查看：
  - **指标摘要**：FPS（当前 / P50 / P95）、步数、目标与匹配分；
  - **错误与建议**：附上下文排查提示，支持一键 **脱敏复制**；
  - **UID 涂黑截图画廊**：支持双指缩放查看本次运行保存的错误/调试截帧（右下角 UID 已遮黑）。
- 在设置或日志页点击 **导出日志**，客户端会按 `petitmeow.pi-profile.yaml` 的配置收集 App 运行日志、运行报告与 **`debug/**/*.log`（仅保留近 7 天）** 并打包到你选择的本地位置，全程不自动上传。提交 GitHub Issue 前请确认已隐藏个人账号信息。

### `PetitInspectUI` 离线界面快照

- 展开任务分组末尾的 **`developer`（开发与调试）**，运行 **界面诊断快照（`PetitInspectUI`）**（可自定义标签 `Inspect_Tag`，默认 `manual`）。
- 它会纯离线抓取当前帧并向 `<piRoot>/debug/inspect/` 写出 **BMP 诊断图 + OCR JSON 报告**（文件名 `inspect_<tag>_<timestamp>.*`），方便排查按钮偏移、OCR 误识或提交机型适配反馈。

---

## 常见问题

### 1. 为什么切勿对游戏发送系统返回键（`keyevent 4`）？

在《星布谷地》Android 客户端中，发送系统返回键（`adb shell input keyevent 4`）会**直接终止 Unity 进程**导致闪退。PetitMeow 所有返回/关闭操作均通过识别界面右上角 `close_x` 按钮或安全兜底点位完成；请勿在手动调试或外部脚本中发送 `keyevent 4`。

### 2. Android 14–16 使用无障碍后端时，MediaProjection 怎么选？

弹出录屏/投屏授权框时，请务必选择 **「整个屏幕」**，不要选「单个应用」，否则悬浮球切页或弹出系统窗口会导致截屏中断。此外，每次重启服务后系统重新请求一次授权属于 Android 14–16 原生安全限制，并非 Bug。

### 3. Android 13+ 开启无障碍服务提示「受限设置」怎么办？

侧载 APK 默认会被系统锁定无障碍权限。请打开系统 **设置 → 应用 → PetitMeow（应用信息）→ 点击右上角 `⋮` 菜单 → 允许受限设置**，验证锁屏密码后再返回 **无障碍 → 已下载的应用** 开启 **PetitMeow 辅助服务**。

### 4. 安装新的 CI 预览版 APK 提示「应用未安装 / 签名冲突」？

`huanxin886/PetitMeow` 现已配置持久化 Release Keystore，自 `v0.2.3-preview.20261207.562` 之后标注「正式 Release 签名」的预览版与正式版可直接覆盖升级。若遇签名冲突，通常是因为旧包为早期临时签名预览版（`≤ v0.2.3-preview.20261207.562`）、本地 `debug.keystore` 包、PR 试构建包或未配置密钥的 Fork 产物：请先在 **实机校准模式** 导出校准 `.zip` 并在 **岛屿地图编辑器** 导出地图 `.zip` 备份，卸载旧版 PetitMeow 后安装新 APK，再导入备份恢复（此后即可直接覆盖升级）。

### 5. 为什么游戏画面锁定在 30 FPS？会影响识别或节拍演奏吗？

经实机核查，当前国服 Android 版 **设置 → 画面**（共 13 项设置）没有独立「帧率」选项，客户端默认 30 FPS。PetitMeow 的咬钩采样、单指浮标瞄准与节拍演奏音符解析器（`kLowFpsMedDtS = 0.034s`、默认 `replay_bias_ms = -15`）均已按 30 FPS 调优；如节拍略早或略晚，可在任务选项微调 `Rhythm_ReplayBiasMs`。

### 6. 按钮点击整体向内偏移怎么处理？

请先检查游戏内 **手机 → 设置 → 画面 → `UI缩进`** 是否为 **`0.0`**。非零缩进会把四周 HUD 按钮向屏幕中央推挤，造成默认锚点偏移。若确需保留挖孔屏缩进，请进入 **实机校准模式** 拖动对应点位与 ROI 并保存。

### 7. `PetitStartApp` 一直停在启动或登录画面不往下走？

- 若画面处于纯白/纯黑加载过场，Agent 会自动等待（不会误判进服）。
- 若弹出账号登录、扫码、协议确认或人机验证窗口，Agent 会主动进入 **`manual_login_guard` 暂停状态**并输出提示，请手动完成登录后继续（如超时可适当调大 `StartApp_TimeoutS`，默认 `300s`）。

### 8. 挂机一段时间后 PetitMeow 被系统杀后台怎么办？

1. 在系统设置中将 PetitMeow 电池策略设为 **「不受限制 / 无限制」**（定时页健康检查可直达）。
2. 允许 PetitMeow 发送通知（Android 13+），保证前台保活服务（FGS）持续可见。
3. 在国产 ROM（如 HyperOS / MIUI、ColorOS、OriginOS）中，建议同时在多任务界面锁定 PetitMeow 卡片并开启自启动权限。

### 9. 钓鱼、内陆与赶海 ONNX 模型放在哪里？使用精简包能正常运行吗？

当前版本已彻底移除旧版 `fish_n_640.onnx`，全量内置 **7 套可选视觉模型 × 原版 + 静态 QDQ U8S8 INT8 变体（共 14 份非 OCR `.onnx`）**，相对 `<piRoot>/resource/` 路径如下：

- `model/detect/fishing/fish_det.onnx` & `fish_det_int8.onnx`（v8 鱼影与金鱼主检测）
- `model/coastal/coastal_seg.onnx` & `coastal_seg_int8.onnx`（海岸水体与木码头语义分割）
- `model/coastal/reticle_cls.onnx` & `reticle_cls_int8.onnx`（抛竿圈四分类）
- `model/coastal/beach_seg.onnx` & `beach_seg_int8.onnx`（沙滩与浅滩 4 类语义分割，默认与 `coastal_seg` 协同）
- `model/inland/inland_seg.onnx` & `inland_seg_int8.onnx`（内陆水域与白线 3 类语义分割）
- `model/detect/beachcombing/beachcombing_det.onnx` & `beachcombing_det_int8.onnx`（赶海 15 类全图目标检测）
- `model/detect/beachcombing/beachcombing_det_crop.onnx` & `beachcombing_det_crop_int8.onnx`（赶海远距螯龙虾 `512×512` 局部复核检测）

以上模型均为**可选项**：若导入 `*-lite.zip` 精简包或缺少任意模型文件，钓鱼、巡海与赶海任务均会自动平滑回退到传统纯视觉算法正常运行；如需启用双精度模型推理，请导入完整版资源包或在 `<piRoot>/overrides/model/` 中按对应路径放置自定义变体，并在设置页「分模型精度」折叠抽屉中自由切换。离线文字识别必需文件位于 `model/ocr/{det.onnx, rec.onnx, keys.txt}`。

### 10. 有官方 QQ 交流群或开发群吗？

有，目前设有两个免费官方 QQ 群：

- **官方交流群**：`152598498`（日常使用交流、答疑与经验分享，免费开放）。
- **官方开发群**：`1139544355`（参与开发、提交 PR / 实机校准样本与问题协作，**入群需通过 GitHub 验证**）。

PetitMeow 本体永久开源免费（`AGPL-3.0-only`），无任何付费群或软件授权码，官方免费安装包通过 [GitHub Releases](https://github.com/huanxin886/PetitMeow/releases)（`huanxin886/PetitMeow`）发布（同时提供可选的第三方 [Mirror酱高速下载](https://mirrorchyan.com/zh/projects?rid=PetitMeow)，资源 ID `PetitMeow`），谨防倒卖。

---

**延伸阅读**：[后端配置与降级说明](setup-backends.md) · [实机校准指南](calibration-guide.md) · [MCP 服务使用指南](mcp-guide.md) · [系统架构与目录导览](../dev/architecture.md) · [CI / CD 工作流说明](../dev/ci-workflows.md) · [移动端图标资产与寻路索引](../dev/mobile-asset-and-nav-index.md)
