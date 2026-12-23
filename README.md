<div align="center">

<img src="resource/resource/icon.png" alt="PetitMeow" width="160" height="160" />

<h1>星布喵 (PetitMeow)</h1>

**简体中文** · [English](README.en.md)

面向《星布谷地》（*Petit Planet*）的 Android 端开源自动化助手

[![版本](https://img.shields.io/github/v/release/huanxin886/PetitMeow?include_prereleases&label=release&color=2f7d57)](https://github.com/huanxin886/PetitMeow/releases)
[![Mirror酱高速下载](https://img.shields.io/badge/Mirror%E9%85%B1-%E9%AB%98%E9%80%9F%E4%B8%8B%E8%BD%BD-3b82f6)](https://mirrorchyan.com/zh/projects?rid=PetitMeow)
[![CI](https://img.shields.io/github/actions/workflow/status/huanxin886/PetitMeow/ci.yml?branch=main&label=CI)](https://github.com/huanxin886/PetitMeow/actions/workflows/ci.yml)
[![Stars](https://img.shields.io/github/stars/huanxin886/PetitMeow?color=d6a24a)](https://github.com/huanxin886/PetitMeow/stargazers)
[![下载量](https://img.shields.io/github/downloads/huanxin886/PetitMeow/total?color=4a9f76)](https://github.com/huanxin886/PetitMeow/releases)
[![平台](https://img.shields.io/badge/platform-Android%209%2B%20arm64--v8a%20%7C%20x86__64-237483)](https://github.com/huanxin886/PetitMeow/releases)
[![许可](https://img.shields.io/badge/license-AGPL--3.0--only-54665e)](LICENSE)

[官方网站](https://petitmeow.cn) · [GitHub 下载](https://github.com/huanxin886/PetitMeow/releases) · [Mirror酱高速下载](https://mirrorchyan.com/zh/projects?rid=PetitMeow) · [用户手册](docs/zh/user/manual.md) · [更新日志](CHANGELOG.md) · [构建指南](BUILDING.md) · [贡献者名单](CONTRIBUTORS.md)

</div>

---

PetitMeow（星布喵）是基于 [MaaFramework](https://github.com/MaaXYZ/MaaFramework) 与 [MaaFwApp](https://github.com/Aliothmoon/MaaFwApp) 构建的 Android 开源小助手，面向《星布谷地》（*Petit Planet*）提供日常领奖、多场景自动钓鱼、定时赶海、白线砍树与岛屿建图、友邻对话、常驻探索辅助、实机校准与本地 AI / MCP 调试能力。

- **应用包名**：`io.github.huanxin886.petitmeow`
- **系统要求**：Android 9+（后台虚拟屏需 Android 10+ 及 Shizuku / Root）
- **支持渠道**：默认官服（`com.miHoYo.Planet`），全局支持切换 B 服（`com.miHoYo.Planet.bilibili`）、国际服（`com.HoYoverse.Planet`）或自定义包名
- **推荐基准**：`1280×720`（240 DPI）或 `1920×1080`（280 DPI），游戏内 `UI缩进 = 0`，简体中文界面
- **四档硬件配置**：内置「性能最好的配置 / 推荐的配置 / 可能存在问题的配置 / 完全不可使用的配置」实时检测（设置页「检查本机配置」可查看本机实测明细与四档门槛；低配或兼容性问题在启动前提醒，支持「永不提示」与随时恢复），详情见 [硬件配置分级](docs/zh/user/manual.md#硬件配置分级与检查本机配置)

### 配置要求与分级说明

参考《星布谷地》官方安卓配置要求（**官方最低**：骁龙 855 / 天玑 1000 / 麒麟 990 及以上、6 GB 内存、Android 9+、预留 ≥ 12 GB 存储，官方不支持手机模拟器；**官方推荐**：骁龙 8 Gen 1 / 天玑 9000 / 麒麟 9010 及以上、8 GB+ 内存、Android 16+、预留 ≥ 12 GB 存储），并结合 PetitMeow 后台虚拟屏与本地多模型视觉识别开销校准（已装游戏后仅检测剩余存储，系统门槛沿用虚拟屏机制，不因官方推荐 Android 16 而误判 Android 12–15 旗舰机型；SELinux 限制读不到主频时不触发风险提醒，最高评为推荐档）：

| 分级 | 系统与架构 | 处理器与主频 / 内存 | 剩余存储与运行环境 | 典型体验与启动策略 |
| :--- | :--- | :--- | :--- | :--- |
| **性能最好的配置** | Android 12+（API ≥ 31），`arm64-v8a` / `x86_64` | ≥ 8 核且主频 ≥ 2.8 GHz（或 ≥ 12 线程 ≥ 2.3 GHz 高 IPC 旗舰）、12 GB+ 标称内存（实测 ≥ 9.0 GiB 且可用 ≥ 2.5 GiB） | 剩余存储 ≥ 6.0 GiB（游戏本体另需 ≥ 12 GB）；Shizuku / Root 虚拟屏可用且视觉资源完整 | 后台虚拟屏与多线程并发全开，长期挂机流畅稳定；静默直接启动 |
| **推荐的配置** | Android 10+（API ≥ 29，参考官方推荐 Android 16 并结合虚拟屏机制），64 位架构 | ≥ 4 核且主频 ≥ 2.2 GHz（主频受限不可读时最高评为此档）、8 GB 标称内存（实测 ≥ 6.5 GiB 且可用 ≥ 1.0 GiB） | 剩余存储 ≥ 2.0 GiB（游戏本体另需 ≥ 12 GB）；Shizuku / Root 可用且视觉资源完整 | 达游戏官方推荐内存基线，支持后台虚拟屏与完整识别能力；静默直接启动 |
| **可能存在问题的配置** | Android 9（API 28，无后台虚拟屏）或环境降级 | 2–3 核（仅单线程串行）、主频 1.6–2.2 GHz 偏低、6 GB 标称内存（实测 4.5–6.5 GiB，仅达游戏最低线易杀后台）或当前可用 < 1.0 GiB | 剩余存储 0.5–2.0 GiB、无障碍仅前台模式、提权后端未就绪或视觉资源不全 | 可启动，但存在卡顿、仅前台受限或系统杀后台风险；启动前弹窗提醒 |
| **完全不可使用的配置** | 低于 Android 9、纯 32 位架构或模拟器缺 64 位原生库 | 单核处理器、主频 < 1.6 GHz，或内核总内存 < 4.5 GiB（≤ 4 GB 标称档，低于游戏官方 6 GB 最低线） | 剩余存储 < 512 MiB，或资源包初始化损坏 | 极易闪退、内存溢出或无法加载原生组件；启动前强提醒拦截 |

## 下载与安装

| 下载渠道 | 入口链接 | 收录版本 | 说明 |
| :--- | :--- | :--- | :--- |
| **GitHub Releases（免费）** | [前往 GitHub Releases 免费下载](https://github.com/huanxin886/PetitMeow/releases) | 正式版 / Beta / 每日与 CI 预览版 | 永久免费直下，应用内默认更新源，提供 `.sha256` 与 `SHA256SUMS.txt` |
| **Mirror酱（高速加速）** | [前往 Mirror酱高速下载](https://mirrorchyan.com/zh/projects?rid=PetitMeow) | 正式版 / Beta 预发布 Tag 版（自动同步） | 国内高速分发（资源 ID：`PetitMeow`），应用内「设置 → 更新检查」支持填入 CDK 一键更新 |

- 安装包默认提供 `arm64-v8a`（`PetitMeow-<version>-arm64-v8a.apk`），同时支持 `x86_64` 与 `universal` 构建。
- 可选离线资源包支持在设置页通过系统文件选择器热导入，不覆盖用户的 `overrides/` 个人校准与自定义配置（提供完整版与体积更小的精简版）。
- 首次使用请阅读 [快速开始](docs/zh/user/manual.md#快速开始) 与 [后端配置指南](docs/zh/user/setup-backends.md)。

<details>
<summary>APK 签名与覆盖升级说明</summary>

`huanxin886/PetitMeow` 已配置持久化 Release Keystore（公钥证书 SHA-256：`38:87:D9:63:02:D8:7B:F1:8D:48:71:39:CD:4B:4B:33:7B:51:86:01:41:D1:31:B1:65:AB:8F:AD:14:5D:46:67`）。自 `v0.2.3-preview.20261207.562` 之后由官方工作流构建并标注「正式 Release 签名」的预览版与正式版共用同一证书，**支持直接覆盖升级**。若从更早的临时签名预览版、本地调试包或未配置密钥的 Fork 迁移，请先在「实机校准模式」导出校准 `.zip`、在「岛屿地图编辑器」导出地图 `.zip` 备份，卸载旧包后再安装一次即可。

</details>

## 功能概览

- **多服启动与完整进服流程**：全局支持切换官服、B 服、国际服与自定义包名，自动拉起游戏、点击标题、处理热更新重拉、拦截白屏与协议弹窗，连续确认主世界界面后开始后续任务。
- **日常领奖与友邻互动（7 项）**：覆盖飞件箱、活动中心签到领奖（严格避开付费/充值/抽卡/跳转项）、络米足迹、万象收藏图鉴、星空街市日常、内置与自定义礼包码批量兑换，以及自动找友邻聊天（支持 `1` 至 `150` 轮或无限轮直到手动停止）。
- **五场景自动钓鱼**：支持定点自动钓鱼、海岸巡逻海钓、河道巡逻钓鱼、独立鱼塘沿线钓鱼与星空街市绕桥钓鱼。内置 4 套抛竿策略（默认经典策略，含身体预对准、防撞边限幅、红球早停及钓后保持持竿不再反复开工具栏）、恒速转镜与多分辨率 DPI 自适应、静态背景干扰扣除收线、海钓 3 档智能疾跑、焕彩渔获自动截图（默认遮黑右下角 UID）、友邻来电自动挂断、零饥饿自动补食与本地渔获统计账本。
- **定时双道沙滩赶海**：沿双道沙滩防涉水巡逻，默认仅拾取贝壳与珊瑚枝、屏蔽雪球、联动钳子赶海，并支持缓存地图校准与二级脱离卡死。
- **白线砍树、铺路识别与岛屿建图**：支持沿路面白色指引线直接摇果砍树（无需强制开图），识别 7 种昼夜路面材质支撑鱼塘与路线任务；提供岛屿全景建图、增量更新、应用内交互式小地图编辑器（白/黑名单框选、单点编辑、30 步撤销与 `.zip` 导入导出）、虚拟屏透明悬浮小地图与 3D 信标寻路。
- **常驻探索辅助（11 级优先级调度）**：支持手动跑图伴随辅助或单项独立运行，涵盖自动拾取采集、自动烹饪、自动捕虫、自动钳子赶海、自动节拍演奏、手动抛竿自动收线、零饥饿自动吃食与自动对话推进。
- **星球蓝图规划与离线预演（实验性 / 只读）**：内置蓝图包管理、三方差异对比、保护区校验与零触控 `dry_run` 拓扑分批预演；实机自动施工当前受标定门禁拦截，仅提供只读规划预演，不执行落指建造。
- **多后端运行、内置预览与实机校准**：支持 Shizuku（推荐）、Root 与无障碍 + MediaProjection 三种后端；提权模式支持 720P / 1080P 后台虚拟屏及与主屏前台动态迁移，并提供实时预览与重构后的竖向滚动实机校准面板（51 个点位/区域槽位、单槽重置、图标大小预览、单帧四角自动校准与 `.zip` 备份导入导出）。
- **本地 MCP 服务与独立 BYOK AI 助手**：二者默认关闭、彼此零耦合。本地 MCP 暴露 62 个工具与 6 个只读资源（三档热生效权限、回环 `adb forward` 代理与 Bearer 令牌鉴权）；BYOK AI 助手支持使用用户自有 OpenAI 兼容接口进行人工审批对话、脱敏日志诊断与公告兑换码提取。
- **护机保护、性能优化与脱敏诊断**：内置退出自动抬手、双音量键 300ms 急停、默认开启的温控降载/暂停与风控弹窗熔断保护；设置页支持实时本机配置四档检测、启动前风险提示（可设永不提示并随时恢复）、按设备核心数限制资源占用（≤ 50%）以及可折叠列式识别精度切换；内置 S0.5 统一 6 件脱敏诊断包（未启动任务也可一键导出）与双开关默认关闭的可选匿名遥测及 6 类涂黑诊断抓图包。

<details>
<summary>查看全部 30 项任务与 8 套一键预设</summary>

### 一键预设（8 套）

| 预设标识 | 中文名称 | 默认编排内容 |
| :--- | :--- | :--- |
| `DailyClaims` | 日常领奖一条龙 | 飞件箱 + 活动中心 + 络米足迹 + 万象收藏图鉴 + 星空街市日常（附可选启动 / 兑换码 / 关游戏） |
| `FixedFishing` | 定点自动钓鱼 | `PetitFixedFishing` 默认 20 竿，开启自动瞄准、`v034_classic` 抛竿、补食、渔获识别与红线温和脉冲 |
| `CoastalFishing` | 海岸巡逻海钓 | `PetitCoastalFishing` 正常钓鱼预设（`PatrolOnly = off`），默认往返巡逻、`smart` 智能疾跑、`v034_classic` 抛竿、地图定位与缓存导航 |
| `CoastalPatrolAcceptance` | 纯海岸巡逻验收（零开图不钓鱼） | 专用巡海回归预设（`PatrolOnly = on`、关闭开图与缓存图），用于独立验证海岸巡逻与栈桥绕行 |
| `CoastalPickup` | 定时自动赶海 | `PetitCoastalPickup` 默认 5 分钟、仅拾取贝壳与珊瑚枝、屏蔽雪球并联动钳子赶海 |
| `ExplorationFull` | 常驻探索全开 | `PetitExplorationAssist` 开启节拍演奏、对话、吃食、收线、拾取、跳跃、钳子、捕虫、烹饪 9 项伴随辅助 |
| `AutoWoodcutting` | 白线砍树 | `PetitAutoWoodcutting` 默认 `shake_then_chop` 沿白线自动摇果与砍树（附可选启动 / 关游戏） |
| `InlandLakeFishing` | 鱼塘沿线钓鱼 | `PetitInlandLakeFishing` 默认 `white_line` 路面材质与 `v034_classic` 抛竿策略沿鱼塘巡航钓鱼 |

### 任务清单（30 项 · 6 大分组 · 184 个选项）

| 分组 | # | Task 名 | 中文名称 | 说明 |
| :--- | ---: | :--- | :--- | :--- |
| **游戏启停** (`game_control`) | 1 | `PetitStartApp` | 启动并进入星布谷地 | 按全局 `Game_ClientServer` 拉起官服 / B 服 / 国际服 / 自定义包名，串联进服状态机并确认主世界界面 |
| | 2 | `PetitStopApp` | 关闭星布谷地 | 按白名单停止目标游戏进程（联动 `Game_ClientServer`） |
| **日常领取** (`routine`) | 3 | `PetitClaimMail` | 领取飞件箱 | 依次领取日常飞件与系统飞件，可选删除已读 |
| | 4 | `PetitClaimEvents` | 活动中心签到与领奖 | 遍历红点页签与七日七盏茶，严格排除购买 / 充值 / 前往 / 解锁 / 兑换 / 抽取 / 祈愿 |
| | 5 | `PetitClaimFootprints` | 领取络米足迹 | 自动定位并循环领取常驻与每日足迹奖励 |
| | 6 | `PetitClaimEncyclopedia` | 领取万象收藏图鉴 | 扫描礼物角标并领取已完成图鉴奖励 |
| | 7 | `PetitClaimBazaarDaily` | 领取星空街市日常 | 自动领取星空街市日常面板奖励 |
| | 8 | `PetitRedeemCodes` | 批量兑换礼包码 | 读取内置 11 个公测码 + 自定义码并汇总结果 |
| | 9 | `PetitNpcChat` | 友邻 NPC 对话 | 17 位友邻预设、8 档轮次（`1`～`150` 或 `infinite` 无限手动停）与重锁等待 |
| **钓鱼与赶海** (`periodic`) | 10 | `PetitFixedFishing` | 定点自动钓鱼 | 支持 4 套抛竿策略、品质筛选、背景差分收线、焕彩截图与自动补食 |
| | 11 | `PetitCoastalFishing` | 海岸巡逻海钓 | 多光照海岸往返 / 单程寻鱼海钓，支持 4 套抛竿、3 档疾跑、二级脱卡与钓后保持持竿 |
| | 12 | `PetitRiverFishing` | 河道巡逻钓鱼 | 内陆河道沿岸巡逻钓鱼，支持 4 套抛竿策略与焕彩截图 |
| | 13 | `PetitInlandLakeFishing` | 鱼塘沿线钓鱼 | 独立鱼塘沿线巡航钓鱼，支持 7 种路面材质识别、浮漂落水确认、有界回线与 4 套抛竿策略 |
| | 14 | `PetitBazaarBridgeFishing` | 星空街市绕桥钓鱼 | H 形路线四桥角巡航，支持 4 套抛竿策略与避让其他玩家 |
| | 15 | `PetitCoastalPickup` | 定时自动赶海 | 双道沙滩防涉水拾取贝壳与珊瑚枝、屏蔽雪球、联动钳子、缓存地图校准与二级脱卡 |
| **地图与采集** (`mapping`) | 16 | `PetitIslandMapInit` | 初始化岛屿地图 | 最大放大平面逐格拼接与地形融合（提权自动双指缩放，无障碍提示手动缩放） |
| | 17 | `PetitIslandMapUpdate` | 增量更新岛屿地图 | 刚体配准重采样至既有全景帧，100% 保留 `user_overrides.json` |
| | 18 | `PetitPlanetBlueprintBuild` | 星球蓝图自动建设（实验性） | **实验性 / 仅只读规划预演**：蓝图包管理、三方差异对比、保护区校验与零触控 `dry_run` 预演（自动施工受标定门禁拦截） |
| **常驻探索辅助** (`assist`) | 19 | `PetitExplorationAssist` | 综合常驻探索辅助 | 11 级优先级并发调度，含互斥与冷却保护期 |
| | 20 | `PetitAutoCooking` | 自动烹饪 | 跳过烹饪动画、蓝品放行并确认出锅奖励 |
| | 21 | `PetitAutoPickup` | 自动拾取 / 采集 | 交互胶囊识别 + 本地文字门控、雪球屏蔽与黑白名单 |
| | 22 | `PetitAutoBugCatch` | 自动捕虫 | 识别捕虫提示并 0.42s 蓄力松手捕获 |
| | 23 | `PetitAutoTongs` | 自动钳子赶海 | 识别赶海钳提示并 0.42s 蓄力松手捕获 |
| | 24 | `PetitAutoRhythm` | 自动节拍演奏 | 30 FPS 适配，听音记录姿态并三键回放 |
| | 25 | `PetitAutoReel` | 手动抛竿自动收线 | 手动抛竿后自动监测咬钩并脉冲控线收竿 |
| | 26 | `PetitAutoEat` | 零饥饿自动吃食 | 双轨检测 0 体力与低体力提示，过饱自动取消 |
| | 27 | `PetitAutoDialogue` | 自动对话推进 | 识别对话气泡并推进，遇到分支选项默认暂停 |
| | 28 | `PetitAutoNavigate` | 自动信标寻路 | 3D 靶心信标追踪、俯仰自适应、自动寻海与卡死绕行 |
| | 29 | `PetitAutoWoodcutting` | 白线砍树 | 沿路面白色指引线直采（5 档树种模式），同时兼容岛屿全景缓存与框选名单 |
| **开发与调试** (`developer`) | 30 | `PetitInspectUI` | 界面诊断快照 | 纯离线保存诊断图像与识别报告至本地 `debug/inspect/` |

</details>

<details>
<summary>查看三后端支持对比</summary>

详细授权步骤与 Android 14–16 权限说明见 [后端配置指南](docs/zh/user/setup-backends.md)。

| 后端模式 | 需要 Root / 电脑 | 后台虚拟屏与主屏迁移 | 多指巡逻移动 | 钓鱼红线脉冲 | 适用建议 |
| :--- | :--- | :---: | :--- | :--- | :--- |
| **Shizuku（推荐）** | 无线调试即可（Android 11+ 免电脑） | 支持（720P / 1080P + 主屏迁移） | 并发多指（摇杆 + 视角 + 动作） | 精准 `45ms` 按住 / `115ms` 松开 | 综合体验最佳，支持息屏 / 切后台挂机 |
| **Root** | 需要 Root 授权 | 支持（720P / 1080P + 主屏迁移） | 并发多指（摇杆 + 视角 + 动作） | 精准 `45ms` 按住 / `115ms` 松开 | 已 Root 设备免无线调试配对 |
| **无障碍 + MediaProjection** | 无需 Root、无需 Shizuku | 仅前台模式 | 自动降级为分段单指移动 | 自动降级保守 `85ms` / `195ms` | 零提权快速体验；防手势队列堆积 |

</details>

<details>
<summary>查看三层资源包与本地 MCP / BYOK AI 摘要</summary>

- **三层资源解析**：用户实机覆写层（`<piRoot>/overrides/`，升级与热导入永久保留） > 设置页热导入资源包（SAF 离线导入，带路径安全校验） > APK 内置资源包（含 720P 与 1080P 双层资源）。详细目录结构与架构细节见 [架构设计与模块说明](docs/zh/dev/architecture.md)，第三方资源与校验清单见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
- **本地 MCP 服务（默认关闭，62 工具 + 6 资源）**：纯本地 Streamable HTTP 服务，默认监听 `127.0.0.1:18421`（支持 opt-in 局域网），拒收 `Origin` 头、校验 `Host` 白名单、256-bit Bearer 令牌鉴权；权限分为 `READ_ONLY`（19 工具，默认开启）、`CONFIG_WRITE`（19 工具，默认关闭）与 `VIRTUAL_DISPLAY_CONTROL`（24 工具，默认关闭，严禁无人值守操控主屏），提供 `petitmeow://status`、`tasks`、`anchors`、`templates`、`manual`、`blueprints/active` 6 个只读资源与零依赖 Python stdio 代理 [scripts/mcp/petitmeow_mcp_proxy.py](scripts/mcp/petitmeow_mcp_proxy.py)。详见 [MCP 使用指南](docs/zh/user/mcp-guide.md)。
- **独立 BYOK AI 助手（默认关闭）**：使用用户自填的 OpenAI 兼容接口与自有 API Key（AndroidKeyStore 硬件加密且排除出云备份/换机迁移），敏感工具调用须经人工审批确认，日志与图像默认脱敏并涂黑右下角 UID，硬拦截验证码、付费与登出操作。

</details>

## 开源声明与安全说明

- **独立开源项目**：PetitMeow 由独立开发者维护，基于 [Aliothmoon/MaaFwApp](https://github.com/Aliothmoon/MaaFwApp) 二次开发，并参考 [architect9331/MaaPetit](https://github.com/architect9331/MaaPetit) 与 [mywen35-beep/XXB](https://github.com/mywen35-beep/XXB) 的公开算法与通用模板，与上述作者及游戏官方均无隶属、授权或合作关系。
- **纯视觉模拟触控**：仅通过系统截屏与模拟触控接口运行，不读取、不注入、不修改任何游戏进程内存或网络封包。
- **默认关闭遥测与隐私保护**：默认关闭启动自动检查更新；内置可选崩溃与失败诊断上报（主开关与二级截图开关均严格默认关闭，各自独立弹窗确认），主开关默认零截图，二级开关统一落盘本地 6 类 UID 涂黑诊断抓图包并支持随时查看、导出或清空；MCP 令牌与 BYOK 密钥均排除出云备份与换机迁移。
- **永久免费防倒卖**：本项目完全免费开源，无任何付费群或本体授权码；官方免费渠道为 [GitHub Releases](https://github.com/huanxin886/PetitMeow/releases)（同时提供可选第三方 [Mirror酱高速下载](https://mirrorchyan.com/zh/projects?rid=PetitMeow)）。如在第三方渠道付费购买，请立即申请退款并举报。
- **风险自担**：一切开发旨在学习与交流，请合理使用并自行承担账号与设备相关风险；《星布谷地》名称与相关素材权利归原权利人所有。

## 文档导航

- 用户文档：[完整用户手册](docs/zh/user/manual.md) · [后端配置指南](docs/zh/user/setup-backends.md) · [实机校准指南](docs/zh/user/calibration-guide.md) · [本地 MCP 使用指南](docs/zh/user/mcp-guide.md)
- 开发参考：[构建指南](BUILDING.md) · [系统架构与目录导览](docs/zh/dev/architecture.md) · [CI / CD 工作流说明](docs/zh/dev/ci-workflows.md) · [移动端资产与寻路索引](docs/zh/dev/mobile-asset-and-nav-index.md) · [文档总目录](docs/README.md)

## 交流与参与开发

- **官方交流群（QQ）**：`152598498`（日常使用交流、答疑与经验分享，免费开放）
- **官方开发群（QQ）**：`1139544355`（参与开发、提交 PR 与实机样本协作，入群需通过 GitHub 验证）
- **问题反馈与 PR**：请提交 [GitHub Issue](https://github.com/huanxin886/PetitMeow/issues)（上传截图前请确认已遮盖右下角 UID 且不含敏感信息）；本地构建环境与测试命令见 [构建指南](BUILDING.md)。

---

## 致谢

- [Aliothmoon/MaaFwApp](https://github.com/Aliothmoon/MaaFwApp)（`AGPL-3.0-only`）：Android 宿主客户端基础框架。
- [architect9331/MaaPetit](https://github.com/architect9331/MaaPetit)（`AGPL-3.0-only`）：核心视觉算法参考、通用无键帽模板与公测兑换码清单。
- [mywen35-beep/XXB](https://github.com/mywen35-beep/XXB)（`GPL-3.0-only`）：钓鱼咬钩图标（`bite_icon.png`）与红线张力防断线检测思路。
- [MaaXYZ/MaaFramework](https://github.com/MaaXYZ/MaaFramework)（`LGPL-3.0-only`）：跨平台图像识别与自动化核心运行时。
- [MaaXYZ/MaaCommonAssets](https://github.com/MaaXYZ/MaaCommonAssets)（`MIT`） / [PaddlePaddle/PaddleOCR](https://github.com/PaddlePaddle/PaddleOCR)（`Apache-2.0`）：离线文字识别组件与词典。
- [RikkaApps/Shizuku](https://github.com/RikkaApps/Shizuku)：免 Root ADB 提权运行时。
- [getsentry/sentry-java](https://github.com/getsentry/sentry-java)（`sentry-android-core`，`MIT`）：默认关闭的可选匿名崩溃与脱敏失败诊断 SDK。

### 贡献者（本项目与上游源版）

<!-- CONTRIBUTORS:START -->
> 以下名单由 [`scripts/sync_contributors.py`](scripts/sync_contributors.py) 自动合并同步并排除机器人账号，完整双仓贡献表见 [CONTRIBUTORS.md](CONTRIBUTORS.md)。
>
> 共 **74** 位贡献者（本项目 **2** 位 · 上游源版 **74** 位 · 双仓重合 **2** 位） · 更新时间：`2026-12-23T12:49:16Z`

<table>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/huanxin886" title="huanxin886 (1126 commits)"><img src="https://avatars.githubusercontent.com/u/318361438?v=4&amp;s=128" width="64" height="64" alt="huanxin886" style="border-radius: 50%;" /><br /><sub><b>huanxin886</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/MirrorChyanDesu" title="MirrorChyanDesu (2 commits)"><img src="https://avatars.githubusercontent.com/u/277286474?v=4&amp;s=128" width="64" height="64" alt="MirrorChyanDesu" style="border-radius: 50%;" /><br /><sub><b>MirrorChyanDesu</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/architect9331" title="architect9331 (404 commits)"><img src="https://avatars.githubusercontent.com/u/139700833?v=4&amp;s=128" width="64" height="64" alt="architect9331" style="border-radius: 50%;" /><br /><sub><b>architect9331</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/XiYue-FireFly" title="XiYue-FireFly (107 commits)"><img src="https://avatars.githubusercontent.com/u/190439337?v=4&amp;s=128" width="64" height="64" alt="XiYue-FireFly" style="border-radius: 50%;" /><br /><sub><b>XiYue-FireFly</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/CsuCook1e" title="CsuCook1e (103 commits)"><img src="https://avatars.githubusercontent.com/u/54241665?v=4&amp;s=128" width="64" height="64" alt="CsuCook1e" style="border-radius: 50%;" /><br /><sub><b>CsuCook1e</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/CoffeeRong" title="CoffeeRong (102 commits)"><img src="https://avatars.githubusercontent.com/u/45674719?v=4&amp;s=128" width="64" height="64" alt="CoffeeRong" style="border-radius: 50%;" /><br /><sub><b>CoffeeRong</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Kimor4h" title="Kimor4h (89 commits)"><img src="https://avatars.githubusercontent.com/u/151509587?v=4&amp;s=128" width="64" height="64" alt="Kimor4h" style="border-radius: 50%;" /><br /><sub><b>Kimor4h</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/ShengFelixL" title="ShengFelixL (58 commits)"><img src="https://avatars.githubusercontent.com/u/127023283?v=4&amp;s=128" width="64" height="64" alt="ShengFelixL" style="border-radius: 50%;" /><br /><sub><b>ShengFelixL</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/asd285924" title="asd285924 (55 commits)"><img src="https://avatars.githubusercontent.com/u/74653946?v=4&amp;s=128" width="64" height="64" alt="asd285924" style="border-radius: 50%;" /><br /><sub><b>asd285924</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/yayoinoyume" title="yayoinoyume (29 commits)"><img src="https://avatars.githubusercontent.com/u/111715843?v=4&amp;s=128" width="64" height="64" alt="yayoinoyume" style="border-radius: 50%;" /><br /><sub><b>yayoinoyume</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/sssxks" title="sssxks (26 commits)"><img src="https://avatars.githubusercontent.com/u/30371455?v=4&amp;s=128" width="64" height="64" alt="sssxks" style="border-radius: 50%;" /><br /><sub><b>sssxks</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/fisHarly0" title="fisHarly0 (19 commits)"><img src="https://avatars.githubusercontent.com/u/188205924?v=4&amp;s=128" width="64" height="64" alt="fisHarly0" style="border-radius: 50%;" /><br /><sub><b>fisHarly0</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/6078HITHEDAY" title="6078HITHEDAY (13 commits)"><img src="https://avatars.githubusercontent.com/u/87463573?v=4&amp;s=128" width="64" height="64" alt="6078HITHEDAY" style="border-radius: 50%;" /><br /><sub><b>6078HITHEDAY</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/SPSn-lgtm" title="SPSn-lgtm (13 commits)"><img src="https://avatars.githubusercontent.com/u/204900167?v=4&amp;s=128" width="64" height="64" alt="SPSn-lgtm" style="border-radius: 50%;" /><br /><sub><b>SPSn-lgtm</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/kyl126" title="kyl126 (12 commits)"><img src="https://avatars.githubusercontent.com/u/183383893?v=4&amp;s=128" width="64" height="64" alt="kyl126" style="border-radius: 50%;" /><br /><sub><b>kyl126</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Tastror" title="Tastror (12 commits)"><img src="https://avatars.githubusercontent.com/u/74226084?v=4&amp;s=128" width="64" height="64" alt="Tastror" style="border-radius: 50%;" /><br /><sub><b>Tastror</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Yue-huo" title="Yue-huo (12 commits)"><img src="https://avatars.githubusercontent.com/u/283314968?v=4&amp;s=128" width="64" height="64" alt="Yue-huo" style="border-radius: 50%;" /><br /><sub><b>Yue-huo</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/elcamxrazor" title="elcamxrazor (11 commits)"><img src="https://avatars.githubusercontent.com/u/123707939?v=4&amp;s=128" width="64" height="64" alt="elcamxrazor" style="border-radius: 50%;" /><br /><sub><b>elcamxrazor</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/orikami048" title="orikami048 (11 commits)"><img src="https://avatars.githubusercontent.com/u/334114640?v=4&amp;s=128" width="64" height="64" alt="orikami048" style="border-radius: 50%;" /><br /><sub><b>orikami048</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/R-umia" title="R-umia (10 commits)"><img src="https://avatars.githubusercontent.com/u/13710148?v=4&amp;s=128" width="64" height="64" alt="R-umia" style="border-radius: 50%;" /><br /><sub><b>R-umia</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/rickytheoldtree" title="rickytheoldtree (9 commits)"><img src="https://avatars.githubusercontent.com/u/94957102?v=4&amp;s=128" width="64" height="64" alt="rickytheoldtree" style="border-radius: 50%;" /><br /><sub><b>rickytheoldtree</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/Daydreamer114" title="Daydreamer114 (8 commits)"><img src="https://avatars.githubusercontent.com/u/74444214?v=4&amp;s=128" width="64" height="64" alt="Daydreamer114" style="border-radius: 50%;" /><br /><sub><b>Daydreamer114</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/LoTwT" title="LoTwT (8 commits)"><img src="https://avatars.githubusercontent.com/u/50254496?v=4&amp;s=128" width="64" height="64" alt="LoTwT" style="border-radius: 50%;" /><br /><sub><b>LoTwT</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/sdpd2333" title="sdpd2333 (8 commits)"><img src="https://avatars.githubusercontent.com/u/83894472?v=4&amp;s=128" width="64" height="64" alt="sdpd2333" style="border-radius: 50%;" /><br /><sub><b>sdpd2333</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/zoumkfl" title="zoumkfl (8 commits)"><img src="https://avatars.githubusercontent.com/u/199773866?v=4&amp;s=128" width="64" height="64" alt="zoumkfl" style="border-radius: 50%;" /><br /><sub><b>zoumkfl</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Fire1nRain" title="Fire1nRain (7 commits)"><img src="https://avatars.githubusercontent.com/u/10319645?v=4&amp;s=128" width="64" height="64" alt="Fire1nRain" style="border-radius: 50%;" /><br /><sub><b>Fire1nRain</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/MuLin4396" title="MuLin4396 (7 commits)"><img src="https://avatars.githubusercontent.com/u/137163268?v=4&amp;s=128" width="64" height="64" alt="MuLin4396" style="border-radius: 50%;" /><br /><sub><b>MuLin4396</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Dmao233" title="Dmao233 (6 commits)"><img src="https://avatars.githubusercontent.com/u/164994318?v=4&amp;s=128" width="64" height="64" alt="Dmao233" style="border-radius: 50%;" /><br /><sub><b>Dmao233</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/doanbactam" title="doanbactam (5 commits)"><img src="https://avatars.githubusercontent.com/u/24356000?v=4&amp;s=128" width="64" height="64" alt="doanbactam" style="border-radius: 50%;" /><br /><sub><b>doanbactam</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Fisnetia" title="Fisnetia (5 commits)"><img src="https://avatars.githubusercontent.com/u/52440333?v=4&amp;s=128" width="64" height="64" alt="Fisnetia" style="border-radius: 50%;" /><br /><sub><b>Fisnetia</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Fortypercents" title="Fortypercents (5 commits)"><img src="https://avatars.githubusercontent.com/u/108000315?v=4&amp;s=128" width="64" height="64" alt="Fortypercents" style="border-radius: 50%;" /><br /><sub><b>Fortypercents</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/warabin55" title="warabin55 (5 commits)"><img src="https://avatars.githubusercontent.com/u/20001255?v=4&amp;s=128" width="64" height="64" alt="warabin55" style="border-radius: 50%;" /><br /><sub><b>warabin55</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/yiboTvT" title="yiboTvT (5 commits)"><img src="https://avatars.githubusercontent.com/u/149085063?v=4&amp;s=128" width="64" height="64" alt="yiboTvT" style="border-radius: 50%;" /><br /><sub><b>yiboTvT</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/citiao1" title="citiao1 (4 commits)"><img src="https://avatars.githubusercontent.com/u/76021171?v=4&amp;s=128" width="64" height="64" alt="citiao1" style="border-radius: 50%;" /><br /><sub><b>citiao1</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/thxnhhxy" title="thxnhhxy (4 commits)"><img src="https://avatars.githubusercontent.com/u/191706580?v=4&amp;s=128" width="64" height="64" alt="thxnhhxy" style="border-radius: 50%;" /><br /><sub><b>thxnhhxy</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/Xyend4y" title="Xyend4y (4 commits)"><img src="https://avatars.githubusercontent.com/u/119501625?v=4&amp;s=128" width="64" height="64" alt="Xyend4y" style="border-radius: 50%;" /><br /><sub><b>Xyend4y</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/cb8010d6" title="cb8010d6 (3 commits)"><img src="https://avatars.githubusercontent.com/u/53855466?v=4&amp;s=128" width="64" height="64" alt="cb8010d6" style="border-radius: 50%;" /><br /><sub><b>cb8010d6</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/KojikaBB" title="KojikaBB (3 commits)"><img src="https://avatars.githubusercontent.com/u/98436829?v=4&amp;s=128" width="64" height="64" alt="KojikaBB" style="border-radius: 50%;" /><br /><sub><b>KojikaBB</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Tortes" title="Tortes (3 commits)"><img src="https://avatars.githubusercontent.com/u/23111595?v=4&amp;s=128" width="64" height="64" alt="Tortes" style="border-radius: 50%;" /><br /><sub><b>Tortes</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/TrixieMaaBot" title="TrixieMaaBot (3 commits)"><img src="https://avatars.githubusercontent.com/u/371541252?v=4&amp;s=128" width="64" height="64" alt="TrixieMaaBot" style="border-radius: 50%;" /><br /><sub><b>TrixieMaaBot</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Yuncan050115" title="Yuncan050115 (3 commits)"><img src="https://avatars.githubusercontent.com/u/64594860?v=4&amp;s=128" width="64" height="64" alt="Yuncan050115" style="border-radius: 50%;" /><br /><sub><b>Yuncan050115</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/ByteColtX" title="ByteColtX (2 commits)"><img src="https://avatars.githubusercontent.com/u/24908800?v=4&amp;s=128" width="64" height="64" alt="ByteColtX" style="border-radius: 50%;" /><br /><sub><b>ByteColtX</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/drnarika" title="drnarika (2 commits)"><img src="https://avatars.githubusercontent.com/u/38784494?v=4&amp;s=128" width="64" height="64" alt="drnarika" style="border-radius: 50%;" /><br /><sub><b>drnarika</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/FH0328" title="FH0328 (2 commits)"><img src="https://avatars.githubusercontent.com/u/194080845?v=4&amp;s=128" width="64" height="64" alt="FH0328" style="border-radius: 50%;" /><br /><sub><b>FH0328</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/gujiaming0813" title="gujiaming0813 (2 commits)"><img src="https://avatars.githubusercontent.com/u/48669030?v=4&amp;s=128" width="64" height="64" alt="gujiaming0813" style="border-radius: 50%;" /><br /><sub><b>gujiaming0813</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Rhenus-Re" title="Rhenus-Re (2 commits)"><img src="https://avatars.githubusercontent.com/u/63099121?v=4&amp;s=128" width="64" height="64" alt="Rhenus-Re" style="border-radius: 50%;" /><br /><sub><b>Rhenus-Re</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/sah0716" title="sah0716 (2 commits)"><img src="https://avatars.githubusercontent.com/u/50413451?v=4&amp;s=128" width="64" height="64" alt="sah0716" style="border-radius: 50%;" /><br /><sub><b>sah0716</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/temple-dian" title="temple-dian (2 commits)"><img src="https://avatars.githubusercontent.com/u/189944420?v=4&amp;s=128" width="64" height="64" alt="temple-dian" style="border-radius: 50%;" /><br /><sub><b>temple-dian</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/xuejiehsuej" title="xuejiehsuej (2 commits)"><img src="https://avatars.githubusercontent.com/u/143425743?v=4&amp;s=128" width="64" height="64" alt="xuejiehsuej" style="border-radius: 50%;" /><br /><sub><b>xuejiehsuej</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/Yumek077" title="Yumek077 (2 commits)"><img src="https://avatars.githubusercontent.com/u/160375776?v=4&amp;s=128" width="64" height="64" alt="Yumek077" style="border-radius: 50%;" /><br /><sub><b>Yumek077</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/213LD" title="213LD (1 commit)"><img src="https://avatars.githubusercontent.com/u/59762281?v=4&amp;s=128" width="64" height="64" alt="213LD" style="border-radius: 50%;" /><br /><sub><b>213LD</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/azureghost" title="azureghost (1 commit)"><img src="https://avatars.githubusercontent.com/u/30318484?v=4&amp;s=128" width="64" height="64" alt="azureghost" style="border-radius: 50%;" /><br /><sub><b>azureghost</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/baiyunc30" title="baiyunc30 (1 commit)"><img src="https://avatars.githubusercontent.com/u/145310922?v=4&amp;s=128" width="64" height="64" alt="baiyunc30" style="border-radius: 50%;" /><br /><sub><b>baiyunc30</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/CuteLeaf" title="CuteLeaf (1 commit)"><img src="https://avatars.githubusercontent.com/u/43440669?v=4&amp;s=128" width="64" height="64" alt="CuteLeaf" style="border-radius: 50%;" /><br /><sub><b>CuteLeaf</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/GuMaoDDA" title="GuMaoDDA (1 commit)"><img src="https://avatars.githubusercontent.com/u/194652405?v=4&amp;s=128" width="64" height="64" alt="GuMaoDDA" style="border-radius: 50%;" /><br /><sub><b>GuMaoDDA</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/IzonIcy" title="IzonIcy (1 commit)"><img src="https://avatars.githubusercontent.com/u/182447816?v=4&amp;s=128" width="64" height="64" alt="IzonIcy" style="border-radius: 50%;" /><br /><sub><b>IzonIcy</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/KatoMashiro" title="KatoMashiro (1 commit)"><img src="https://avatars.githubusercontent.com/u/181577653?v=4&amp;s=128" width="64" height="64" alt="KatoMashiro" style="border-radius: 50%;" /><br /><sub><b>KatoMashiro</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/kongxia114" title="kongxia114 (1 commit)"><img src="https://avatars.githubusercontent.com/u/102587532?v=4&amp;s=128" width="64" height="64" alt="kongxia114" style="border-radius: 50%;" /><br /><sub><b>kongxia114</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/ksksmsn" title="ksksmsn (1 commit)"><img src="https://avatars.githubusercontent.com/u/89383045?v=4&amp;s=128" width="64" height="64" alt="ksksmsn" style="border-radius: 50%;" /><br /><sub><b>ksksmsn</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/KwoskySu" title="KwoskySu (1 commit)"><img src="https://avatars.githubusercontent.com/u/159249069?v=4&amp;s=128" width="64" height="64" alt="KwoskySu" style="border-radius: 50%;" /><br /><sub><b>KwoskySu</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/KyotoBai" title="KyotoBai (1 commit)"><img src="https://avatars.githubusercontent.com/u/56709124?v=4&amp;s=128" width="64" height="64" alt="KyotoBai" style="border-radius: 50%;" /><br /><sub><b>KyotoBai</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/liangchara" title="liangchara (1 commit)"><img src="https://avatars.githubusercontent.com/u/369040925?v=4&amp;s=128" width="64" height="64" alt="liangchara" style="border-radius: 50%;" /><br /><sub><b>liangchara</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Messenger001" title="Messenger001 (1 commit)"><img src="https://avatars.githubusercontent.com/u/103085969?v=4&amp;s=128" width="64" height="64" alt="Messenger001" style="border-radius: 50%;" /><br /><sub><b>Messenger001</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/ninhua" title="ninhua (1 commit)"><img src="https://avatars.githubusercontent.com/u/87905129?v=4&amp;s=128" width="64" height="64" alt="ninhua" style="border-radius: 50%;" /><br /><sub><b>ninhua</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/scarletkc" title="scarletkc (1 commit)"><img src="https://avatars.githubusercontent.com/u/50803289?v=4&amp;s=128" width="64" height="64" alt="scarletkc" style="border-radius: 50%;" /><br /><sub><b>scarletkc</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Sonder9999" title="Sonder9999 (1 commit)"><img src="https://avatars.githubusercontent.com/u/134832350?v=4&amp;s=128" width="64" height="64" alt="Sonder9999" style="border-radius: 50%;" /><br /><sub><b>Sonder9999</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/SunGang-pine" title="SunGang-pine (1 commit)"><img src="https://avatars.githubusercontent.com/u/71001425?v=4&amp;s=128" width="64" height="64" alt="SunGang-pine" style="border-radius: 50%;" /><br /><sub><b>SunGang-pine</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/XUANCAIYajiji" title="XUANCAIYajiji (1 commit)"><img src="https://avatars.githubusercontent.com/u/275796239?v=4&amp;s=128" width="64" height="64" alt="XUANCAIYajiji" style="border-radius: 50%;" /><br /><sub><b>XUANCAIYajiji</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/YbwElysia" title="YbwElysia (1 commit)"><img src="https://avatars.githubusercontent.com/u/162689705?v=4&amp;s=128" width="64" height="64" alt="YbwElysia" style="border-radius: 50%;" /><br /><sub><b>YbwElysia</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/yuyi2003" title="yuyi2003 (1 commit)"><img src="https://avatars.githubusercontent.com/u/111360938?v=4&amp;s=128" width="64" height="64" alt="yuyi2003" style="border-radius: 50%;" /><br /><sub><b>yuyi2003</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/yypsybs" title="yypsybs (1 commit)"><img src="https://avatars.githubusercontent.com/u/16793175?v=4&amp;s=128" width="64" height="64" alt="yypsybs" style="border-radius: 50%;" /><br /><sub><b>yypsybs</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Zero-AIRI" title="Zero-AIRI (1 commit)"><img src="https://avatars.githubusercontent.com/u/186377311?v=4&amp;s=128" width="64" height="64" alt="Zero-AIRI" style="border-radius: 50%;" /><br /><sub><b>Zero-AIRI</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/zongziren" title="zongziren (1 commit)"><img src="https://avatars.githubusercontent.com/u/60023310?v=4&amp;s=128" width="64" height="64" alt="zongziren" style="border-radius: 50%;" /><br /><sub><b>zongziren</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/zwc1783355231" title="zwc1783355231 (1 commit)"><img src="https://avatars.githubusercontent.com/u/76057282?v=4&amp;s=128" width="64" height="64" alt="zwc1783355231" style="border-radius: 50%;" /><br /><sub><b>zwc1783355231</b></sub></a></td>
  </tr>
</table>

- **本项目（[`huanxin886/PetitMeow`](https://github.com/huanxin886/PetitMeow)）**：[huanxin886](https://github.com/huanxin886) (`1106+20`) · [MirrorChyanDesu](https://github.com/MirrorChyanDesu) (`1+1`)
- **上游源版（[`architect9331/MaaPetit`](https://github.com/architect9331/MaaPetit)）**：[architect9331](https://github.com/architect9331) (`404`) · [XiYue-FireFly](https://github.com/XiYue-FireFly) (`107`) · [CsuCook1e](https://github.com/CsuCook1e) (`103`) · [CoffeeRong](https://github.com/CoffeeRong) (`102`) · [Kimor4h](https://github.com/Kimor4h) (`89`) · [ShengFelixL](https://github.com/ShengFelixL) (`58`) · [asd285924](https://github.com/asd285924) (`55`) · [yayoinoyume](https://github.com/yayoinoyume) (`29`) · [sssxks](https://github.com/sssxks) (`26`) · [fisHarly0](https://github.com/fisHarly0) (`19`) · [6078HITHEDAY](https://github.com/6078HITHEDAY) (`13`) · [SPSn-lgtm](https://github.com/SPSn-lgtm) (`13`) · [kyl126](https://github.com/kyl126) (`12`) · [Tastror](https://github.com/Tastror) (`12`) · [Yue-huo](https://github.com/Yue-huo) (`12`) · [elcamxrazor](https://github.com/elcamxrazor) (`11`) · [orikami048](https://github.com/orikami048) (`11`) · [R-umia](https://github.com/R-umia) (`10`) · [rickytheoldtree](https://github.com/rickytheoldtree) (`9`) · [Daydreamer114](https://github.com/Daydreamer114) (`8`) · [LoTwT](https://github.com/LoTwT) (`8`) · [sdpd2333](https://github.com/sdpd2333) (`8`) · [zoumkfl](https://github.com/zoumkfl) (`8`) · [Fire1nRain](https://github.com/Fire1nRain) (`7`) · [MuLin4396](https://github.com/MuLin4396) (`7`) · [Dmao233](https://github.com/Dmao233) (`6`) · [doanbactam](https://github.com/doanbactam) (`5`) · [Fisnetia](https://github.com/Fisnetia) (`5`) · [Fortypercents](https://github.com/Fortypercents) (`5`) · [warabin55](https://github.com/warabin55) (`5`) · [yiboTvT](https://github.com/yiboTvT) (`5`) · [citiao1](https://github.com/citiao1) (`4`) · [thxnhhxy](https://github.com/thxnhhxy) (`4`) · [Xyend4y](https://github.com/Xyend4y) (`4`) · [cb8010d6](https://github.com/cb8010d6) (`3`) · [KojikaBB](https://github.com/KojikaBB) (`3`) · [Tortes](https://github.com/Tortes) (`3`) · [TrixieMaaBot](https://github.com/TrixieMaaBot) (`3`) · [Yuncan050115](https://github.com/Yuncan050115) (`3`) · [ByteColtX](https://github.com/ByteColtX) (`2`) · [drnarika](https://github.com/drnarika) (`2`) · [FH0328](https://github.com/FH0328) (`2`) · [gujiaming0813](https://github.com/gujiaming0813) (`2`) · [Rhenus-Re](https://github.com/Rhenus-Re) (`2`) · [sah0716](https://github.com/sah0716) (`2`) · [temple-dian](https://github.com/temple-dian) (`2`) · [xuejiehsuej](https://github.com/xuejiehsuej) (`2`) · [Yumek077](https://github.com/Yumek077) (`2`) · [213LD](https://github.com/213LD) (`1`) · [azureghost](https://github.com/azureghost) (`1`) · [baiyunc30](https://github.com/baiyunc30) (`1`) · [CuteLeaf](https://github.com/CuteLeaf) (`1`) · [GuMaoDDA](https://github.com/GuMaoDDA) (`1`) · [IzonIcy](https://github.com/IzonIcy) (`1`) · [KatoMashiro](https://github.com/KatoMashiro) (`1`) · [kongxia114](https://github.com/kongxia114) (`1`) · [ksksmsn](https://github.com/ksksmsn) (`1`) · [KwoskySu](https://github.com/KwoskySu) (`1`) · [KyotoBai](https://github.com/KyotoBai) (`1`) · [liangchara](https://github.com/liangchara) (`1`) · [Messenger001](https://github.com/Messenger001) (`1`) · [ninhua](https://github.com/ninhua) (`1`) · [scarletkc](https://github.com/scarletkc) (`1`) · [Sonder9999](https://github.com/Sonder9999) (`1`) · [SunGang-pine](https://github.com/SunGang-pine) (`1`) · [XUANCAIYajiji](https://github.com/XUANCAIYajiji) (`1`) · [YbwElysia](https://github.com/YbwElysia) (`1`) · [yuyi2003](https://github.com/yuyi2003) (`1`) · [yypsybs](https://github.com/yypsybs) (`1`) · [Zero-AIRI](https://github.com/Zero-AIRI) (`1`) · [zongziren](https://github.com/zongziren) (`1`) · [zwc1783355231](https://github.com/zwc1783355231) (`1`)
<!-- CONTRIBUTORS:END -->

## Star History

<a href="https://www.star-history.com/#huanxin886/PetitMeow&Date">
 <picture>
   <source media="(prefers-color-scheme: dark)" srcset="https://api.star-history.com/svg?repos=huanxin886/PetitMeow&type=Date&theme=dark" />
   <source media="(prefers-color-scheme: light)" srcset="https://api.star-history.com/svg?repos=huanxin886/PetitMeow&type=Date" />
   <img alt="Star History Chart" src="https://api.star-history.com/svg?repos=huanxin886/PetitMeow&type=Date" />
 </picture>
</a>

## 开源许可

本项目源码采用 **[AGPL-3.0-only](LICENSE)** 许可协议。第三方组件、图像模板与资产清单及独立许可详见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) 和 [licenses/](licenses/)。
