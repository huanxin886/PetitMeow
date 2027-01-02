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
- **分辨率基准**：默认后台虚拟屏锁定 `1280×720`（240 DPI），游戏内 `UI缩进 = 0`，简体中文界面。**除「探索常驻辅助」外，其余所有自动化任务均只支持 `1280×720` 分辨率**，不建议随意关闭后台模式。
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

- **架构与视觉核心（MaaFramework `v6.0.0`）**：零 TCP 进程内 Agent、90 秒空闲 ORT 会话回收与 NNAPI 硬件加速；内置 **9 对双精度 ONNX 视觉模型（18 个文件）** 与 **PP-OCRv6 small**，覆盖简体中文、繁体中文与英文客户端词库；支持 **Ed25519 双层热更新** 与完整用户数据 `.zip` 一键备份。
- **多服启动、日常领奖与商店补给（15 项）**：全局支持官服、B 服、国际服与自定义包名，覆盖飞件箱、活动中心签到（严避付费/抽卡）、络米足迹（支持定时领取）、万象收藏与全六大类图鉴同步、星空街市日常、星码拜访、礼包码在线同步与分 UID 记忆兑换、打开流星、17 友邻对话、格连商店批量采购/每日卖鱼勾选（硬锁不点出售）与体力食物自动补给。
- **五场景自动钓鱼**：覆盖定点、海岸（r115–r142 连续 P/PD 巡航与码头脱困）、河道、鱼塘（`inland_seg_v7` 温泉水面与 7 种路面极速连钓）与星空街市绕桥钓鱼。内置 **5 套抛竿策略**（含 `4.0 全时段自适应`）、默认开启的**敲击音频上钩检测 + 动态游戏 UID 音频隔离（同机放歌不干扰）**、星订单巡逻联动、炫彩自动截图（默认遮黑 UID）与便携厨具自动补食。
- **采集、砍树、采花与制作演奏**：双道沙滩定时赶海（联动钳子/屏蔽雪球）、白线低视角五类分割砍树（`chop_viewgen_seg` + 自动装斧 + 果园选树 + 100 步无树停机）、白线自动采花（`3×3`/`3×2`）、多菜规划自动烹饪（自由烹饪什锦菜/批量探索/榨汁机排鱼排肉/绝不耗炫彩食材）、手工 5 连制作与 24 首内置谱面音频节奏挑战。
- **离线工作台与统一收获账本**：内置 **杂交花工作台**（多目标求解、产量预测与模拟退火排布）、**食谱工作台**、**图鉴手册** 与 **统一收获账本**（`06:00` 游戏日切分、多账号隔离、`loomix.fun` 直卖 vs 时鱼汤收益对比、自定义动作序列与定时排班）。
- **多后端运行、实时预览与 5 大远程机器人**：支持 Shizuku（推荐）、Root（含云手机 `uid=0` 保权触控）与无障碍三种后端；提供 720P/1080P 后台虚拟屏、一键无损迁移回主屏、画中画 PiP、悬浮键盘、OLED 纯黑屏保、虚拟屏防 15 FPS 焦点增强与 4 套主题；支持 **QQ 官方机器人 v2 / 微信 ClawBot / Telegram / Discord / KOOK** 远程控制与 **14 个通知渠道**（R1–R5 防串扰）。
- **本地 MCP、BYOK AI 与自建匿名遥测**：本地 MCP（62 工具 + 6 资源）与 BYOK AI 助手均默认关闭；遥测已全面迁移至自建 `telemetry.petitmeow.cn`（主开关与二级截图开关均严格默认关闭，单次抓图 `<= 250 KiB` 且遮黑 UID）。

<details>
<summary>查看全部 48 项任务、8 大分组、8 套一键预设与 314 项选项</summary>

### 一键预设（8 套）

| 预设标识 | 中文名称 | 默认编排内容 |
| :--- | :--- | :--- |
| `DailyClaims` | 日常领奖一条龙 | 飞件箱 + 活动中心 + 络米足迹 + 万象收藏图鉴 + 星空街市日常（可选附带启动 / 兑换码 / 关游戏） |
| `FixedFishing` | 定点自动钓鱼 | 面向水面持竿即开（默认 20 竿）：自动瞄准、ONNX 鱼影、音频上钩、自动吃食与红线温和脉冲 |
| `CoastalFishing` | 海岸巡逻海钓 | 岛上任意位置一键开钓（默认 20 条 / 15 分钟往返）：连续 P/PD 巡航、码头脱困与星订单联动 |
| `CoastalPatrolAcceptance` | 纯海岸巡逻验收 | 零开图不钓鱼专用回归方案，用于验证海岸巡逻与栈桥绕行 |
| `CoastalPickup` | 定时自动赶海 | 默认沿双道沙滩巡逻 5 分钟，仅拾取贝壳与珊瑚枝、屏蔽雪球并联动钳子赶海 |
| `ExplorationFull` | 常驻探索全开 | 开启节拍、对话、吃食、收线、拾取、跳跃、钳子、捕虫、烹饪 9 项伴随辅助 |
| `AutoWoodcutting` | 自动砍树 | 沿白线自动摇果与砍树并拾取，无需建图（支持自动装斧与果园选树） |
| `InlandLakeFishing` | 鱼塘沿线钓鱼 | 沿白线或 7 种路面材质巡航鱼塘，默认 15 分钟或 20 条停止 |

### 8 大分组与 48 项任务总览（共 314 项选项）

1. **游戏启停** (`game_control`, 2)：`PetitStartApp`、`PetitStopApp`
2. **日常领取** (`routine`, 13)：`PetitClaimMail`、`PetitClaimEvents`、`PetitClaimFootprints`、`PetitClaimEncyclopedia`、`PetitAlbumSync`、`PetitClaimBazaarDaily`、`PetitVisitStarCode`、`PetitRedeemCodes`、`PetitOpenMeteors`、`PetitNpcChat`、`PetitShopBulkBuy`、`PetitGlenSellDailyFish`、`PetitStaminaResupply`
3. **自动钓鱼** (`periodic`, 5)：`PetitFixedFishing`、`PetitCoastalFishing`、`PetitRiverFishing`、`PetitInlandLakeFishing`、`PetitBazaarBridgeFishing`
4. **采集与赶海** (`gathering`, 6)：`PetitCoastalPickup`、`PetitAutoTongs`、`PetitAutoBugCatch`、`PetitAutoPickup`、`PetitAutoWoodcutting`、`PetitAutoFlowerPicking`
5. **制作与演奏** (`crafting`, 4)：`PetitAutoCooking`、`PetitAssistCrafting`、`PetitAutoRhythm`、`PetitRhythmChallenge`
6. **地图与实用工具** (`mapping`, 6)：`PetitIslandMapInit`、`PetitIslandMapUpdate`、`PetitPlanetBlueprintBuild`、`PetitAutoNavigate`、`PetitAutoRecovery`、`PetitCustomSequence`
7. **常驻探索辅助** (`assist`, 4)：`PetitExplorationAssist`、`PetitAutoReel`、`PetitAutoEat`、`PetitAutoDialogue`
8. **开发与调试** (`developer`, 8)：`PetitInspectUI` + 7 项实验性扩展日常（`PetitExtStarAnchor`、`PetitExtYunguoCommission`、`PetitExtCropMarket`、`PetitExtPhoto78`、`PetitExtRebelStone`、`PetitExtNpcGift`、`PetitExtLucaTree`）

> 逐项详细参数与避坑提速技巧请查阅 [完整用户手册](docs/zh/user/manual.md)。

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

- 用户文档：[完整用户手册](docs/zh/user/manual.md) · [后端配置指南](docs/zh/user/setup-backends.md) · [实机校准指南](docs/zh/user/calibration-guide.md) · [远程控制与通知指南](docs/zh/user/qqbot-guide.md) · [本地 MCP 使用指南](docs/zh/user/mcp-guide.md)
- 开发参考：[构建指南](BUILDING.md) · [系统架构与目录导览](docs/zh/dev/architecture.md) · [CI / CD 工作流说明](docs/zh/dev/ci-workflows.md) · [移动端资产与寻路索引](docs/zh/dev/mobile-asset-and-nav-index.md) · [文档总目录](docs/README.md)

## 交流与参与开发

- **官方交流群（QQ）**：`152598498`（日常使用交流、答疑与经验分享，免费开放）
- **官方开发群（QQ）**：`1139544355`（参与开发、提交 PR 与实机样本协作，入群需通过 GitHub 验证）
- **问题反馈与 PR**：请提交 [GitHub Issue](https://github.com/huanxin886/PetitMeow/issues)。排查故障时，请在「任务页 → 日志」点 **导出** 打包当前轮次诊断包（`petit_diag_*.zip`），发送前核对文件名时间是否为刚刚那次失败（避免误发旧包），并顺手附上**手机型号与系统版本**（上传截图前请确认已遮盖右下角 UID 且不含敏感信息）；本地构建环境与测试命令见 [构建指南](BUILDING.md)。

---

## 致谢

- [Aliothmoon/MaaFwApp](https://github.com/Aliothmoon/MaaFwApp)（`AGPL-3.0-only`）：Android 宿主客户端基础框架。
- [architect9331/MaaPetit](https://github.com/architect9331/MaaPetit)（`AGPL-3.0-only`）：核心视觉算法参考、通用无键帽模板与公测兑换码清单。
- [mywen35-beep/XXB](https://github.com/mywen35-beep/XXB)（`GPL-3.0-only`）：钓鱼咬钩图标（`bite_icon.png`）与红线张力防断线检测思路。
- [MaaXYZ/MaaFramework](https://github.com/MaaXYZ/MaaFramework)（`LGPL-3.0-only`）：跨平台图像识别与自动化核心运行时（`v6.0.0`）。
- [MaaXYZ/MaaCommonAssets](https://github.com/MaaXYZ/MaaCommonAssets)（`MIT`） / [PaddlePaddle/PaddleOCR](https://github.com/PaddlePaddle/PaddleOCR)（`Apache-2.0`）：离线文字识别组件与词典。
- [RikkaApps/Shizuku](https://github.com/RikkaApps/Shizuku)：免 Root ADB 提权运行时。
- 自建遥测端点 `telemetry.petitmeow.cn`：双开关严格默认关闭的可选匿名崩溃与脱敏失败诊断上报（自 `v0.3.7-beta.4` 起替代 Sentry Cloud）。

### 贡献者（本项目与上游源版）

<!-- CONTRIBUTORS:START -->
> 以下名单由 [`scripts/sync_contributors.py`](scripts/sync_contributors.py) 自动合并同步并排除机器人账号，完整双仓贡献表见 [CONTRIBUTORS.md](CONTRIBUTORS.md)。
>
> 共 **80** 位贡献者（本项目 **2** 位 · 上游源版 **80** 位 · 双仓重合 **2** 位） · 更新时间：`2027-01-02T00:54:18Z`

<table>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/huanxin886" title="huanxin886 (1655 commits)"><img src="https://avatars.githubusercontent.com/u/318361438?v=4&amp;s=128" width="64" height="64" alt="huanxin886" style="border-radius: 50%;" /><br /><sub><b>huanxin886</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/MirrorChyanDesu" title="MirrorChyanDesu (2 commits)"><img src="https://avatars.githubusercontent.com/u/277286474?v=4&amp;s=128" width="64" height="64" alt="MirrorChyanDesu" style="border-radius: 50%;" /><br /><sub><b>MirrorChyanDesu</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/architect9331" title="architect9331 (406 commits)"><img src="https://avatars.githubusercontent.com/u/139700833?v=4&amp;s=128" width="64" height="64" alt="architect9331" style="border-radius: 50%;" /><br /><sub><b>architect9331</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/ShengFelixL" title="ShengFelixL (154 commits)"><img src="https://avatars.githubusercontent.com/u/127023283?v=4&amp;s=128" width="64" height="64" alt="ShengFelixL" style="border-radius: 50%;" /><br /><sub><b>ShengFelixL</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/XiYue-FireFly" title="XiYue-FireFly (129 commits)"><img src="https://avatars.githubusercontent.com/u/190439337?v=4&amp;s=128" width="64" height="64" alt="XiYue-FireFly" style="border-radius: 50%;" /><br /><sub><b>XiYue-FireFly</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/CoffeeRong" title="CoffeeRong (122 commits)"><img src="https://avatars.githubusercontent.com/u/45674719?v=4&amp;s=128" width="64" height="64" alt="CoffeeRong" style="border-radius: 50%;" /><br /><sub><b>CoffeeRong</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/CsuCook1e" title="CsuCook1e (117 commits)"><img src="https://avatars.githubusercontent.com/u/54241665?v=4&amp;s=128" width="64" height="64" alt="CsuCook1e" style="border-radius: 50%;" /><br /><sub><b>CsuCook1e</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/Kimor4h" title="Kimor4h (89 commits)"><img src="https://avatars.githubusercontent.com/u/151509587?v=4&amp;s=128" width="64" height="64" alt="Kimor4h" style="border-radius: 50%;" /><br /><sub><b>Kimor4h</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/asd285924" title="asd285924 (55 commits)"><img src="https://avatars.githubusercontent.com/u/74653946?v=4&amp;s=128" width="64" height="64" alt="asd285924" style="border-radius: 50%;" /><br /><sub><b>asd285924</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/yayoinoyume" title="yayoinoyume (38 commits)"><img src="https://avatars.githubusercontent.com/u/111715843?v=4&amp;s=128" width="64" height="64" alt="yayoinoyume" style="border-radius: 50%;" /><br /><sub><b>yayoinoyume</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/sssxks" title="sssxks (26 commits)"><img src="https://avatars.githubusercontent.com/u/30371455?v=4&amp;s=128" width="64" height="64" alt="sssxks" style="border-radius: 50%;" /><br /><sub><b>sssxks</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/fisHarly0" title="fisHarly0 (19 commits)"><img src="https://avatars.githubusercontent.com/u/188205924?v=4&amp;s=128" width="64" height="64" alt="fisHarly0" style="border-radius: 50%;" /><br /><sub><b>fisHarly0</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/6078HITHEDAY" title="6078HITHEDAY (16 commits)"><img src="https://avatars.githubusercontent.com/u/87463573?v=4&amp;s=128" width="64" height="64" alt="6078HITHEDAY" style="border-radius: 50%;" /><br /><sub><b>6078HITHEDAY</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Daydreamer114" title="Daydreamer114 (14 commits)"><img src="https://avatars.githubusercontent.com/u/74444214?v=4&amp;s=128" width="64" height="64" alt="Daydreamer114" style="border-radius: 50%;" /><br /><sub><b>Daydreamer114</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/Tastror" title="Tastror (14 commits)"><img src="https://avatars.githubusercontent.com/u/74226084?v=4&amp;s=128" width="64" height="64" alt="Tastror" style="border-radius: 50%;" /><br /><sub><b>Tastror</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/SPSn-lgtm" title="SPSn-lgtm (13 commits)"><img src="https://avatars.githubusercontent.com/u/204900167?v=4&amp;s=128" width="64" height="64" alt="SPSn-lgtm" style="border-radius: 50%;" /><br /><sub><b>SPSn-lgtm</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/kyl126" title="kyl126 (12 commits)"><img src="https://avatars.githubusercontent.com/u/183383893?v=4&amp;s=128" width="64" height="64" alt="kyl126" style="border-radius: 50%;" /><br /><sub><b>kyl126</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Yue-huo" title="Yue-huo (12 commits)"><img src="https://avatars.githubusercontent.com/u/283314968?v=4&amp;s=128" width="64" height="64" alt="Yue-huo" style="border-radius: 50%;" /><br /><sub><b>Yue-huo</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/elcamxrazor" title="elcamxrazor (11 commits)"><img src="https://avatars.githubusercontent.com/u/123707939?v=4&amp;s=128" width="64" height="64" alt="elcamxrazor" style="border-radius: 50%;" /><br /><sub><b>elcamxrazor</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/orikami048" title="orikami048 (11 commits)"><img src="https://avatars.githubusercontent.com/u/334114640?v=4&amp;s=128" width="64" height="64" alt="orikami048" style="border-radius: 50%;" /><br /><sub><b>orikami048</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/R-umia" title="R-umia (10 commits)"><img src="https://avatars.githubusercontent.com/u/13710148?v=4&amp;s=128" width="64" height="64" alt="R-umia" style="border-radius: 50%;" /><br /><sub><b>R-umia</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/Fire1nRain" title="Fire1nRain (9 commits)"><img src="https://avatars.githubusercontent.com/u/10319645?v=4&amp;s=128" width="64" height="64" alt="Fire1nRain" style="border-radius: 50%;" /><br /><sub><b>Fire1nRain</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/MuLin4396" title="MuLin4396 (9 commits)"><img src="https://avatars.githubusercontent.com/u/137163268?v=4&amp;s=128" width="64" height="64" alt="MuLin4396" style="border-radius: 50%;" /><br /><sub><b>MuLin4396</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/rickytheoldtree" title="rickytheoldtree (9 commits)"><img src="https://avatars.githubusercontent.com/u/94957102?v=4&amp;s=128" width="64" height="64" alt="rickytheoldtree" style="border-radius: 50%;" /><br /><sub><b>rickytheoldtree</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/temple-dian" title="temple-dian (9 commits)"><img src="https://avatars.githubusercontent.com/u/189944420?v=4&amp;s=128" width="64" height="64" alt="temple-dian" style="border-radius: 50%;" /><br /><sub><b>temple-dian</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/LoTwT" title="LoTwT (8 commits)"><img src="https://avatars.githubusercontent.com/u/50254496?v=4&amp;s=128" width="64" height="64" alt="LoTwT" style="border-radius: 50%;" /><br /><sub><b>LoTwT</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/sdpd2333" title="sdpd2333 (8 commits)"><img src="https://avatars.githubusercontent.com/u/83894472?v=4&amp;s=128" width="64" height="64" alt="sdpd2333" style="border-radius: 50%;" /><br /><sub><b>sdpd2333</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/zoumkfl" title="zoumkfl (8 commits)"><img src="https://avatars.githubusercontent.com/u/199773866?v=4&amp;s=128" width="64" height="64" alt="zoumkfl" style="border-radius: 50%;" /><br /><sub><b>zoumkfl</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/thxnhhxy" title="thxnhhxy (7 commits)"><img src="https://avatars.githubusercontent.com/u/191706580?v=4&amp;s=128" width="64" height="64" alt="thxnhhxy" style="border-radius: 50%;" /><br /><sub><b>thxnhhxy</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Dmao233" title="Dmao233 (6 commits)"><img src="https://avatars.githubusercontent.com/u/164994318?v=4&amp;s=128" width="64" height="64" alt="Dmao233" style="border-radius: 50%;" /><br /><sub><b>Dmao233</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/doanbactam" title="doanbactam (6 commits)"><img src="https://avatars.githubusercontent.com/u/24356000?v=4&amp;s=128" width="64" height="64" alt="doanbactam" style="border-radius: 50%;" /><br /><sub><b>doanbactam</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/zwc1783355231" title="zwc1783355231 (6 commits)"><img src="https://avatars.githubusercontent.com/u/76057282?v=4&amp;s=128" width="64" height="64" alt="zwc1783355231" style="border-radius: 50%;" /><br /><sub><b>zwc1783355231</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Fisnetia" title="Fisnetia (5 commits)"><img src="https://avatars.githubusercontent.com/u/52440333?v=4&amp;s=128" width="64" height="64" alt="Fisnetia" style="border-radius: 50%;" /><br /><sub><b>Fisnetia</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Fortypercents" title="Fortypercents (5 commits)"><img src="https://avatars.githubusercontent.com/u/108000315?v=4&amp;s=128" width="64" height="64" alt="Fortypercents" style="border-radius: 50%;" /><br /><sub><b>Fortypercents</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/warabin55" title="warabin55 (5 commits)"><img src="https://avatars.githubusercontent.com/u/20001255?v=4&amp;s=128" width="64" height="64" alt="warabin55" style="border-radius: 50%;" /><br /><sub><b>warabin55</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/yiboTvT" title="yiboTvT (5 commits)"><img src="https://avatars.githubusercontent.com/u/149085063?v=4&amp;s=128" width="64" height="64" alt="yiboTvT" style="border-radius: 50%;" /><br /><sub><b>yiboTvT</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/citiao1" title="citiao1 (4 commits)"><img src="https://avatars.githubusercontent.com/u/76021171?v=4&amp;s=128" width="64" height="64" alt="citiao1" style="border-radius: 50%;" /><br /><sub><b>citiao1</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Xyend4y" title="Xyend4y (4 commits)"><img src="https://avatars.githubusercontent.com/u/119501625?v=4&amp;s=128" width="64" height="64" alt="Xyend4y" style="border-radius: 50%;" /><br /><sub><b>Xyend4y</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/cb8010d6" title="cb8010d6 (3 commits)"><img src="https://avatars.githubusercontent.com/u/53855466?v=4&amp;s=128" width="64" height="64" alt="cb8010d6" style="border-radius: 50%;" /><br /><sub><b>cb8010d6</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/chestnutf1" title="chestnutf1 (3 commits)"><img src="https://avatars.githubusercontent.com/u/59132326?v=4&amp;s=128" width="64" height="64" alt="chestnutf1" style="border-radius: 50%;" /><br /><sub><b>chestnutf1</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/CuteLeaf" title="CuteLeaf (3 commits)"><img src="https://avatars.githubusercontent.com/u/43440669?v=4&amp;s=128" width="64" height="64" alt="CuteLeaf" style="border-radius: 50%;" /><br /><sub><b>CuteLeaf</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/KojikaBB" title="KojikaBB (3 commits)"><img src="https://avatars.githubusercontent.com/u/98436829?v=4&amp;s=128" width="64" height="64" alt="KojikaBB" style="border-radius: 50%;" /><br /><sub><b>KojikaBB</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/Tortes" title="Tortes (3 commits)"><img src="https://avatars.githubusercontent.com/u/23111595?v=4&amp;s=128" width="64" height="64" alt="Tortes" style="border-radius: 50%;" /><br /><sub><b>Tortes</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/TrixieMaaBot" title="TrixieMaaBot (3 commits)"><img src="https://avatars.githubusercontent.com/u/371541252?v=4&amp;s=128" width="64" height="64" alt="TrixieMaaBot" style="border-radius: 50%;" /><br /><sub><b>TrixieMaaBot</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Yuncan050115" title="Yuncan050115 (3 commits)"><img src="https://avatars.githubusercontent.com/u/64594860?v=4&amp;s=128" width="64" height="64" alt="Yuncan050115" style="border-radius: 50%;" /><br /><sub><b>Yuncan050115</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/ByteColtX" title="ByteColtX (2 commits)"><img src="https://avatars.githubusercontent.com/u/24908800?v=4&amp;s=128" width="64" height="64" alt="ByteColtX" style="border-radius: 50%;" /><br /><sub><b>ByteColtX</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/drnarika" title="drnarika (2 commits)"><img src="https://avatars.githubusercontent.com/u/38784494?v=4&amp;s=128" width="64" height="64" alt="drnarika" style="border-radius: 50%;" /><br /><sub><b>drnarika</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/FH0328" title="FH0328 (2 commits)"><img src="https://avatars.githubusercontent.com/u/194080845?v=4&amp;s=128" width="64" height="64" alt="FH0328" style="border-radius: 50%;" /><br /><sub><b>FH0328</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/gujiaming0813" title="gujiaming0813 (2 commits)"><img src="https://avatars.githubusercontent.com/u/48669030?v=4&amp;s=128" width="64" height="64" alt="gujiaming0813" style="border-radius: 50%;" /><br /><sub><b>gujiaming0813</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/ksksmsn" title="ksksmsn (2 commits)"><img src="https://avatars.githubusercontent.com/u/89383045?v=4&amp;s=128" width="64" height="64" alt="ksksmsn" style="border-radius: 50%;" /><br /><sub><b>ksksmsn</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/RedContritio" title="RedContritio (2 commits)"><img src="https://avatars.githubusercontent.com/u/25874478?v=4&amp;s=128" width="64" height="64" alt="RedContritio" style="border-radius: 50%;" /><br /><sub><b>RedContritio</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Rhenus-Re" title="Rhenus-Re (2 commits)"><img src="https://avatars.githubusercontent.com/u/63099121?v=4&amp;s=128" width="64" height="64" alt="Rhenus-Re" style="border-radius: 50%;" /><br /><sub><b>Rhenus-Re</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/sah0716" title="sah0716 (2 commits)"><img src="https://avatars.githubusercontent.com/u/50413451?v=4&amp;s=128" width="64" height="64" alt="sah0716" style="border-radius: 50%;" /><br /><sub><b>sah0716</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/xuejiehsuej" title="xuejiehsuej (2 commits)"><img src="https://avatars.githubusercontent.com/u/143425743?v=4&amp;s=128" width="64" height="64" alt="xuejiehsuej" style="border-radius: 50%;" /><br /><sub><b>xuejiehsuej</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Yumek077" title="Yumek077 (2 commits)"><img src="https://avatars.githubusercontent.com/u/160375776?v=4&amp;s=128" width="64" height="64" alt="Yumek077" style="border-radius: 50%;" /><br /><sub><b>Yumek077</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/213LD" title="213LD (1 commit)"><img src="https://avatars.githubusercontent.com/u/59762281?v=4&amp;s=128" width="64" height="64" alt="213LD" style="border-radius: 50%;" /><br /><sub><b>213LD</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/azureghost" title="azureghost (1 commit)"><img src="https://avatars.githubusercontent.com/u/30318484?v=4&amp;s=128" width="64" height="64" alt="azureghost" style="border-radius: 50%;" /><br /><sub><b>azureghost</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/baiyunc30" title="baiyunc30 (1 commit)"><img src="https://avatars.githubusercontent.com/u/145310922?v=4&amp;s=128" width="64" height="64" alt="baiyunc30" style="border-radius: 50%;" /><br /><sub><b>baiyunc30</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/GuMaoDDA" title="GuMaoDDA (1 commit)"><img src="https://avatars.githubusercontent.com/u/194652405?v=4&amp;s=128" width="64" height="64" alt="GuMaoDDA" style="border-radius: 50%;" /><br /><sub><b>GuMaoDDA</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/IzonIcy" title="IzonIcy (1 commit)"><img src="https://avatars.githubusercontent.com/u/182447816?v=4&amp;s=128" width="64" height="64" alt="IzonIcy" style="border-radius: 50%;" /><br /><sub><b>IzonIcy</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/KartikSgh" title="KartikSgh (1 commit)"><img src="https://avatars.githubusercontent.com/u/56961805?v=4&amp;s=128" width="64" height="64" alt="KartikSgh" style="border-radius: 50%;" /><br /><sub><b>KartikSgh</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/KatoMashiro" title="KatoMashiro (1 commit)"><img src="https://avatars.githubusercontent.com/u/181577653?v=4&amp;s=128" width="64" height="64" alt="KatoMashiro" style="border-radius: 50%;" /><br /><sub><b>KatoMashiro</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/kongxia114" title="kongxia114 (1 commit)"><img src="https://avatars.githubusercontent.com/u/102587532?v=4&amp;s=128" width="64" height="64" alt="kongxia114" style="border-radius: 50%;" /><br /><sub><b>kongxia114</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/KwoskySu" title="KwoskySu (1 commit)"><img src="https://avatars.githubusercontent.com/u/159249069?v=4&amp;s=128" width="64" height="64" alt="KwoskySu" style="border-radius: 50%;" /><br /><sub><b>KwoskySu</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/KyotoBai" title="KyotoBai (1 commit)"><img src="https://avatars.githubusercontent.com/u/56709124?v=4&amp;s=128" width="64" height="64" alt="KyotoBai" style="border-radius: 50%;" /><br /><sub><b>KyotoBai</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/liangchara" title="liangchara (1 commit)"><img src="https://avatars.githubusercontent.com/u/369040925?v=4&amp;s=128" width="64" height="64" alt="liangchara" style="border-radius: 50%;" /><br /><sub><b>liangchara</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Messenger001" title="Messenger001 (1 commit)"><img src="https://avatars.githubusercontent.com/u/103085969?v=4&amp;s=128" width="64" height="64" alt="Messenger001" style="border-radius: 50%;" /><br /><sub><b>Messenger001</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/mx6436" title="mx6436 (1 commit)"><img src="https://avatars.githubusercontent.com/u/96968598?v=4&amp;s=128" width="64" height="64" alt="mx6436" style="border-radius: 50%;" /><br /><sub><b>mx6436</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/ninhua" title="ninhua (1 commit)"><img src="https://avatars.githubusercontent.com/u/87905129?v=4&amp;s=128" width="64" height="64" alt="ninhua" style="border-radius: 50%;" /><br /><sub><b>ninhua</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/scarletkc" title="scarletkc (1 commit)"><img src="https://avatars.githubusercontent.com/u/50803289?v=4&amp;s=128" width="64" height="64" alt="scarletkc" style="border-radius: 50%;" /><br /><sub><b>scarletkc</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/Sonder9999" title="Sonder9999 (1 commit)"><img src="https://avatars.githubusercontent.com/u/134832350?v=4&amp;s=128" width="64" height="64" alt="Sonder9999" style="border-radius: 50%;" /><br /><sub><b>Sonder9999</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/SproutNan" title="SproutNan (1 commit)"><img src="https://avatars.githubusercontent.com/u/74034860?v=4&amp;s=128" width="64" height="64" alt="SproutNan" style="border-radius: 50%;" /><br /><sub><b>SproutNan</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/SunGang-pine" title="SunGang-pine (1 commit)"><img src="https://avatars.githubusercontent.com/u/71001425?v=4&amp;s=128" width="64" height="64" alt="SunGang-pine" style="border-radius: 50%;" /><br /><sub><b>SunGang-pine</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/XUANCAIYajiji" title="XUANCAIYajiji (1 commit)"><img src="https://avatars.githubusercontent.com/u/275796239?v=4&amp;s=128" width="64" height="64" alt="XUANCAIYajiji" style="border-radius: 50%;" /><br /><sub><b>XUANCAIYajiji</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/YbwElysia" title="YbwElysia (1 commit)"><img src="https://avatars.githubusercontent.com/u/162689705?v=4&amp;s=128" width="64" height="64" alt="YbwElysia" style="border-radius: 50%;" /><br /><sub><b>YbwElysia</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Ycituss" title="Ycituss (1 commit)"><img src="https://avatars.githubusercontent.com/u/34626499?v=4&amp;s=128" width="64" height="64" alt="Ycituss" style="border-radius: 50%;" /><br /><sub><b>Ycituss</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/yuyi2003" title="yuyi2003 (1 commit)"><img src="https://avatars.githubusercontent.com/u/111360938?v=4&amp;s=128" width="64" height="64" alt="yuyi2003" style="border-radius: 50%;" /><br /><sub><b>yuyi2003</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/yypsybs" title="yypsybs (1 commit)"><img src="https://avatars.githubusercontent.com/u/16793175?v=4&amp;s=128" width="64" height="64" alt="yypsybs" style="border-radius: 50%;" /><br /><sub><b>yypsybs</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Zero-AIRI" title="Zero-AIRI (1 commit)"><img src="https://avatars.githubusercontent.com/u/186377311?v=4&amp;s=128" width="64" height="64" alt="Zero-AIRI" style="border-radius: 50%;" /><br /><sub><b>Zero-AIRI</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/zongziren" title="zongziren (1 commit)"><img src="https://avatars.githubusercontent.com/u/60023310?v=4&amp;s=128" width="64" height="64" alt="zongziren" style="border-radius: 50%;" /><br /><sub><b>zongziren</b></sub></a></td>
  </tr>
</table>

- **本项目（[`huanxin886/PetitMeow`](https://github.com/huanxin886/PetitMeow)）**：[huanxin886](https://github.com/huanxin886) (`1634+21`) · [MirrorChyanDesu](https://github.com/MirrorChyanDesu) (`1+1`)
- **上游源版（[`architect9331/MaaPetit`](https://github.com/architect9331/MaaPetit)）**：[architect9331](https://github.com/architect9331) (`406`) · [ShengFelixL](https://github.com/ShengFelixL) (`154`) · [XiYue-FireFly](https://github.com/XiYue-FireFly) (`129`) · [CoffeeRong](https://github.com/CoffeeRong) (`122`) · [CsuCook1e](https://github.com/CsuCook1e) (`117`) · [Kimor4h](https://github.com/Kimor4h) (`89`) · [asd285924](https://github.com/asd285924) (`55`) · [yayoinoyume](https://github.com/yayoinoyume) (`38`) · [sssxks](https://github.com/sssxks) (`26`) · [fisHarly0](https://github.com/fisHarly0) (`19`) · [6078HITHEDAY](https://github.com/6078HITHEDAY) (`16`) · [Daydreamer114](https://github.com/Daydreamer114) (`14`) · [Tastror](https://github.com/Tastror) (`14`) · [SPSn-lgtm](https://github.com/SPSn-lgtm) (`13`) · [kyl126](https://github.com/kyl126) (`12`) · [Yue-huo](https://github.com/Yue-huo) (`12`) · [elcamxrazor](https://github.com/elcamxrazor) (`11`) · [orikami048](https://github.com/orikami048) (`11`) · [R-umia](https://github.com/R-umia) (`10`) · [Fire1nRain](https://github.com/Fire1nRain) (`9`) · [MuLin4396](https://github.com/MuLin4396) (`9`) · [rickytheoldtree](https://github.com/rickytheoldtree) (`9`) · [temple-dian](https://github.com/temple-dian) (`9`) · [LoTwT](https://github.com/LoTwT) (`8`) · [sdpd2333](https://github.com/sdpd2333) (`8`) · [zoumkfl](https://github.com/zoumkfl) (`8`) · [thxnhhxy](https://github.com/thxnhhxy) (`7`) · [Dmao233](https://github.com/Dmao233) (`6`) · [doanbactam](https://github.com/doanbactam) (`6`) · [zwc1783355231](https://github.com/zwc1783355231) (`6`) · [Fisnetia](https://github.com/Fisnetia) (`5`) · [Fortypercents](https://github.com/Fortypercents) (`5`) · [warabin55](https://github.com/warabin55) (`5`) · [yiboTvT](https://github.com/yiboTvT) (`5`) · [citiao1](https://github.com/citiao1) (`4`) · [Xyend4y](https://github.com/Xyend4y) (`4`) · [cb8010d6](https://github.com/cb8010d6) (`3`) · [chestnutf1](https://github.com/chestnutf1) (`3`) · [CuteLeaf](https://github.com/CuteLeaf) (`3`) · [KojikaBB](https://github.com/KojikaBB) (`3`) · [Tortes](https://github.com/Tortes) (`3`) · [TrixieMaaBot](https://github.com/TrixieMaaBot) (`3`) · [Yuncan050115](https://github.com/Yuncan050115) (`3`) · [ByteColtX](https://github.com/ByteColtX) (`2`) · [drnarika](https://github.com/drnarika) (`2`) · [FH0328](https://github.com/FH0328) (`2`) · [gujiaming0813](https://github.com/gujiaming0813) (`2`) · [ksksmsn](https://github.com/ksksmsn) (`2`) · [RedContritio](https://github.com/RedContritio) (`2`) · [Rhenus-Re](https://github.com/Rhenus-Re) (`2`) · [sah0716](https://github.com/sah0716) (`2`) · [xuejiehsuej](https://github.com/xuejiehsuej) (`2`) · [Yumek077](https://github.com/Yumek077) (`2`) · [213LD](https://github.com/213LD) (`1`) · [azureghost](https://github.com/azureghost) (`1`) · [baiyunc30](https://github.com/baiyunc30) (`1`) · [GuMaoDDA](https://github.com/GuMaoDDA) (`1`) · [IzonIcy](https://github.com/IzonIcy) (`1`) · [KartikSgh](https://github.com/KartikSgh) (`1`) · [KatoMashiro](https://github.com/KatoMashiro) (`1`) · [kongxia114](https://github.com/kongxia114) (`1`) · [KwoskySu](https://github.com/KwoskySu) (`1`) · [KyotoBai](https://github.com/KyotoBai) (`1`) · [liangchara](https://github.com/liangchara) (`1`) · [Messenger001](https://github.com/Messenger001) (`1`) · [mx6436](https://github.com/mx6436) (`1`) · [ninhua](https://github.com/ninhua) (`1`) · [scarletkc](https://github.com/scarletkc) (`1`) · [Sonder9999](https://github.com/Sonder9999) (`1`) · [SproutNan](https://github.com/SproutNan) (`1`) · [SunGang-pine](https://github.com/SunGang-pine) (`1`) · [XUANCAIYajiji](https://github.com/XUANCAIYajiji) (`1`) · [YbwElysia](https://github.com/YbwElysia) (`1`) · [Ycituss](https://github.com/Ycituss) (`1`) · [yuyi2003](https://github.com/yuyi2003) (`1`) · [yypsybs](https://github.com/yypsybs) (`1`) · [Zero-AIRI](https://github.com/Zero-AIRI) (`1`) · [zongziren](https://github.com/zongziren) (`1`)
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
