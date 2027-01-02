<div align="center">

<img src="resource/resource/icon.png" alt="PetitMeow" width="160" height="160" />

<h1>星布喵 (PetitMeow)</h1>

**简体中文** · [English](README.en.md)

面向《星布谷地》（*Petit Planet*）的 Android 端开源自动化助手与本地工具箱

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

星布喵（PetitMeow，包名 `io.github.huanxin886.petitmeow`）是基于 [MaaFramework](https://github.com/MaaXYZ/MaaFramework)（`v6.0.0`）与 [MaaFwApp](https://github.com/Aliothmoon/MaaFwApp) 开发的《星布谷地》（*Petit Planet*）Android 开源助手。通过 Shizuku 或 Root 开启 `1280×720` 后台虚拟屏后，游戏可以安静挂在后台钓鱼、赶海、砍树、做菜领奖，不影响你在前台正常用手机。

- **运行环境**：Android 9+（后台虚拟屏需 Android 10+ 搭配 Shizuku 或 Root；零提权支持无障碍 + 录屏前台运行）。应用内「设置 → 检查本机配置」提供实时四档硬件体检，门槛明细见 [硬件配置分级](docs/zh/user/manual.md#硬件配置分级与检查本机配置)。
- **多服与多语词库**：默认官服（`com.miHoYo.Planet`），全局选项一键切 B 服（`com.miHoYo.Planet.bilibili`）、国际服（`com.HoYoverse.Planet`）或自定义包名；识别词库支持简体中文、繁体中文与英文客户端。
- **分辨率基准**：**后台虚拟屏与全自动视觉任务标准基准为 `1280×720`（720P，240 DPI）**，游戏内需设 `UI 缩进 = 0` 并锁 30 FPS（开箱免校准）；内置 `hd_1080p`（`1920×1080`）资源层仅用于指定高分前台或特定高清模板场景。

## 下载与三分钟上手

| 下载渠道 | 入口 | 收录范围与更新方式 |
| :--- | :--- | :--- |
| **GitHub Releases（免费）** | [前往 GitHub Releases 下载](https://github.com/huanxin886/PetitMeow/releases) | 正式版 / Beta / CI 预览版，应用内默认免费更新源，附 `SHA256SUMS.txt` |
| **Mirror酱（国内高速）** | [前往 Mirror酱高速下载](https://mirrorchyan.com/zh/projects?rid=PetitMeow) | 自动同步正式版与 Beta 版（资源 ID：`PetitMeow`），应用内支持填入 CDK 高速更新 |

1. **装对安装包架构**：手机真机下 `arm64-v8a`；电脑端模拟器下 `x86_64`（拿不准可下 `universal`）。可选离线资源包（`pi.zip` 完整版 / `pi-nomodels.zip` 精简版）可在设置页热导入，不会覆盖 `overrides/` 下的个人校准与地图数据。
2. **配好执行后端**：Android 11+ 真机推荐免电脑无线调试启动 **Shizuku**（Android 10 用电脑插线跑一次 `adb` 引导即可），详见 [后端与厂商保活指南](docs/zh/user/setup-backends.md)。
3. **选预设开跑**：把游戏内 `UI 缩进` 设为 `0`，回星布喵「任务」页选好预设点开始；按 **音量减键**（或 `300ms` 内双音量键同按）随时物理急停。首次开跑前请看一遍 [三分钟快速开始与必查清单](docs/zh/user/manual.md#快速开始)。

<details>
<summary>APK 签名指纹与覆盖升级说明</summary>

官方构建统一使用持久化 Release 签名（证书 SHA-256：`38:87:D9:63:02:D8:7B:F1:8D:48:71:39:CD:4B:4B:33:7B:51:86:01:41:D1:31:B1:65:AB:8F:AD:14:5D:46:67`）。自 `v0.2.3-preview.20261207.562` 起，所有带正式签名的预览版与正式版均可直接覆盖安装。若从早期临时签名包、本地自编译包或他人 Fork 迁移，请先在设置页导出全量用户数据 `.zip`（或单独导出校准 `.zip` 与地图 `.zip`），卸载旧包重装后再导入恢复。

</details>

## 核心能力速览（v0.4.13）

当前版本内置 **63 项任务（8 大分组）· 8 套一键预设 · 436 项可调参数 · 8 对双精度视觉 ONNX 模型 + 3 项 PP-OCRv6 small 资产 · 68 个本地 MCP 工具 + 6 个只读资源**：

- **日常领奖、社交与格连商店（`game_control` 2 项 + `routine` 20 项）**：多服自动进退游戏；飞件箱、活动签到（硬屏蔽充值抽卡）、络米足迹统一策略、万象收藏领奖与六大类图鉴同步、星空街市日常、礼包码按需同步与分号记忆、开流星；每日好友发表情、星湾友邻寻路送礼与只读喜好扫描、17 位友邻多轮对话、家具 8 色轮换染色；背包六页签盘点、格连商店批量买货、货架只读扫店、每日渔获与成菜扫价预选（永久硬锁不点出售）及便携厨具体力补给。
- **六场景自动钓鱼（`periodic` 6 项）**：覆盖定点、海岸 `2D` 等高线贴浪巡航、内陆河道、白线与多路面鱼塘（`inland_seg_v7` 支持夜间温泉水、沿塘水岸与环塘内岸）、星空街市绕桥礼貌避让，以及双排六池蓝图免校准顺时针极速连钓（`PetitSixPondFishing`）。默认开启碰钩音频检测与游戏 UID 音频隔离（同机放歌零干扰）、温和红线脉冲与炫彩鱼获涂黑 UID 自动截图。
- **赶海、砍树、花田、做菜与演奏（`gathering` 8 项 + `crafting` 9 项）**：`3+1` 模式定时赶海（P/PD + 缓存地图弓字形扫真浅滩，屏蔽雪球联动钳子）；白线低视角五类分割砍树（自动换斧、林区选树码、100 步无树停机）与专职捡木头水果任务；白线范围采花与自动摆花；多菜规划烹饪、10 分位性价比凑整做菜、灶台库存/菜谱只读扫描与独立探索（永不烧炫彩食材）、手工图桌 99 件队列制作及 24 首谱面节拍挑战。
- **岛屿建图、蓝图预演与常驻伴随（`mapping` 6 项 + `assist` 4 项 + `developer` 8 项）**：`A+B` 地形缓存岛屿建图与编辑器框选、实验性星球蓝图三方差分只读预演（`dry_run`）、3D 信标寻路、拜访回家脱卡、可视化自定义动作序列、11 级优先级手动跑图伴随助手，以及离线诊断快照与 7 项实验性扩展日常。
- **玩家工作台与统一收获账本**：不挂机也能随时离线查算（支持全拼与拼音首字母搜索）：内置**在线多服广场**（国服聚合站 / Gameta 五频道、购物清单在售反查、菜价提醒、一键飞星码）、**菜谱工作台**（165 道菜、逐星留鱼、螃蟹护栏）、**杂交花与 10 色花朵染色工作台**、**农作物焕彩诱变与配肥 N-P-K 倒计时**、**1055 家具 + 776 服饰生活制造台**、**星海 32 创想卡与星锚规划器**、**317 生物实时钟捕捉计划器**、**10 位星湾友邻手册**及按 `06:00` 日切的**统一收获账本**（`loomix.fun` 直卖 vs 时鱼汤收益对比）。
- **进程内 C++20 引擎、远程机器人与本地 MCP**：零 TCP 进程内 Native Agent，支持 ARM64 `NCNN` / `ORT INT8` / 防自旋 `ORT CPU` 多后端推理、中核能效亲和性与 90 秒空闲会话卸载，内置 Ed25519 验签双层热更新；提供 **QQ 官方 Bot v2 / 微信 ClawBot / Telegram / Discord / KOOK** 远程指令、**14 个通知推送渠道**、**68 工具本地 MCP 服务**与独立 BYOK AI 助手（远程、MCP 与 AI 全部默认关闭）。

## 开源声明与隐私安全

- **独立开源项目**：PetitMeow 由独立开发者维护，基于 [Aliothmoon/MaaFwApp](https://github.com/Aliothmoon/MaaFwApp) 二次开发，并参考 [architect9331/MaaPetit](https://github.com/architect9331/MaaPetit) 与 [mywen35-beep/XXB](https://github.com/mywen35-beep/XXB) 的公开算法与无键帽通用模板，与上述上游作者及游戏官方均无隶属、授权或合作关系。
- **纯视觉模拟触控**：仅调用 Android 系统截屏与模拟触控接口，不读取、不注入、不修改任何游戏进程内存或网络数据包。
- **双开关默认关闭的自建遥测**：启动自动检查更新、主遥测开关与二级截图开关**全部严格默认关闭**（服务端为自建 `telemetry.petitmeow.cn`）。只开主开关时零截图；仅在额外单独确认开启二级开关后，才允许 12 类运行期场景在内存内先涂黑右下角 UID 缩放压缩后逐帧直传，以及失败事件最多附带 1 张 `<= 250 KiB` 涂黑 JPEG，关闭即刻停采并清空队列。MCP 令牌与机器人/BYOK 密钥均硬件加密且排除出系统云备份。
- **永久免费防倒卖**：本项目按 `AGPL-3.0-only` 完全免费开源，无付费群、无卡密授权。官方免费渠道为 [GitHub Releases](https://github.com/huanxin886/PetitMeow/releases)（辅以可选第三方国内加速 [Mirror酱](https://mirrorchyan.com/zh/projects?rid=PetitMeow)），遇到收费倒卖请立即退款举报。
- **使用风险自担**：本项目仅供技术学习与交流，请合理使用并自行承担账号与设备风险；《星布谷地》名称与相关游戏素材权利归原权利人所有。

## 文档导航

- **玩家手册**：[完整用户手册（63 任务 · 工作台 · 调优 · 排障）](docs/zh/user/manual.md) · [后端配置与厂商保活](docs/zh/user/setup-backends.md) · [实机校准（51 槽位）](docs/zh/user/calibration-guide.md) · [远程机器人与 14 通知渠道](docs/zh/user/qqbot-guide.md) · [手机端本地 MCP 指南](docs/zh/user/mcp-guide.md)
- **开发文档**：[源码构建指南](BUILDING.md) · [系统架构与模块导览](docs/zh/dev/architecture.md) · [CI / CD 工作流说明](docs/zh/dev/ci-workflows.md) · [移动端视觉资产与寻路索引](docs/zh/dev/mobile-asset-and-nav-index.md) · [文档中心总目录](docs/README.md)

## 交流与问题反馈

- **官方玩家交流群（QQ）**：`152598498`（免费开放，日常答疑与挂机经验交流）
- **官方开发协作群（QQ）**：`1139544355`（代码 PR 与实机样本协作，入群需验证 GitHub 账号）
- **提交 Issue 与诊断包**：反馈 Bug 请前往 [GitHub Issues](https://github.com/huanxin886/PetitMeow/issues)。请在「任务页 → 日志」点 **导出** 生成 `petit_diag_*.zip`，发送前核对文件名时间戳确认为刚失败那一轮（别误传旧包），并附上 **手机型号、系统版本与所用后端**（手截图片上传前请先打码遮住右下角 UID）。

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
> 共 **80** 位贡献者（本项目 **2** 位 · 上游源版 **80** 位 · 双仓重合 **2** 位） · 更新时间：`2027-01-02T10:24:50Z`

<table>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/huanxin886" title="huanxin886 (1687 commits)"><img src="https://avatars.githubusercontent.com/u/318361438?v=4&amp;s=128" width="64" height="64" alt="huanxin886" style="border-radius: 50%;" /><br /><sub><b>huanxin886</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/MirrorChyanDesu" title="MirrorChyanDesu (2 commits)"><img src="https://avatars.githubusercontent.com/u/277286474?v=4&amp;s=128" width="64" height="64" alt="MirrorChyanDesu" style="border-radius: 50%;" /><br /><sub><b>MirrorChyanDesu</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/architect9331" title="architect9331 (406 commits)"><img src="https://avatars.githubusercontent.com/u/139700833?v=4&amp;s=128" width="64" height="64" alt="architect9331" style="border-radius: 50%;" /><br /><sub><b>architect9331</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/ShengFelixL" title="ShengFelixL (170 commits)"><img src="https://avatars.githubusercontent.com/u/127023283?v=4&amp;s=128" width="64" height="64" alt="ShengFelixL" style="border-radius: 50%;" /><br /><sub><b>ShengFelixL</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/XiYue-FireFly" title="XiYue-FireFly (130 commits)"><img src="https://avatars.githubusercontent.com/u/190439337?v=4&amp;s=128" width="64" height="64" alt="XiYue-FireFly" style="border-radius: 50%;" /><br /><sub><b>XiYue-FireFly</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/CoffeeRong" title="CoffeeRong (122 commits)"><img src="https://avatars.githubusercontent.com/u/45674719?v=4&amp;s=128" width="64" height="64" alt="CoffeeRong" style="border-radius: 50%;" /><br /><sub><b>CoffeeRong</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/CsuCook1e" title="CsuCook1e (120 commits)"><img src="https://avatars.githubusercontent.com/u/54241665?v=4&amp;s=128" width="64" height="64" alt="CsuCook1e" style="border-radius: 50%;" /><br /><sub><b>CsuCook1e</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/Kimor4h" title="Kimor4h (89 commits)"><img src="https://avatars.githubusercontent.com/u/151509587?v=4&amp;s=128" width="64" height="64" alt="Kimor4h" style="border-radius: 50%;" /><br /><sub><b>Kimor4h</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/asd285924" title="asd285924 (55 commits)"><img src="https://avatars.githubusercontent.com/u/74653946?v=4&amp;s=128" width="64" height="64" alt="asd285924" style="border-radius: 50%;" /><br /><sub><b>asd285924</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/yayoinoyume" title="yayoinoyume (40 commits)"><img src="https://avatars.githubusercontent.com/u/111715843?v=4&amp;s=128" width="64" height="64" alt="yayoinoyume" style="border-radius: 50%;" /><br /><sub><b>yayoinoyume</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/sssxks" title="sssxks (27 commits)"><img src="https://avatars.githubusercontent.com/u/30371455?v=4&amp;s=128" width="64" height="64" alt="sssxks" style="border-radius: 50%;" /><br /><sub><b>sssxks</b></sub></a></td>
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
    <td align="center" valign="top" width="110"><a href="https://github.com/temple-dian" title="temple-dian (10 commits)"><img src="https://avatars.githubusercontent.com/u/189944420?v=4&amp;s=128" width="64" height="64" alt="temple-dian" style="border-radius: 50%;" /><br /><sub><b>temple-dian</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Fire1nRain" title="Fire1nRain (9 commits)"><img src="https://avatars.githubusercontent.com/u/10319645?v=4&amp;s=128" width="64" height="64" alt="Fire1nRain" style="border-radius: 50%;" /><br /><sub><b>Fire1nRain</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/MuLin4396" title="MuLin4396 (9 commits)"><img src="https://avatars.githubusercontent.com/u/137163268?v=4&amp;s=128" width="64" height="64" alt="MuLin4396" style="border-radius: 50%;" /><br /><sub><b>MuLin4396</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/rickytheoldtree" title="rickytheoldtree (9 commits)"><img src="https://avatars.githubusercontent.com/u/94957102?v=4&amp;s=128" width="64" height="64" alt="rickytheoldtree" style="border-radius: 50%;" /><br /><sub><b>rickytheoldtree</b></sub></a></td>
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
    <td align="center" valign="top" width="110"><a href="https://github.com/chestnutf1" title="chestnutf1 (4 commits)"><img src="https://avatars.githubusercontent.com/u/59132326?v=4&amp;s=128" width="64" height="64" alt="chestnutf1" style="border-radius: 50%;" /><br /><sub><b>chestnutf1</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/citiao1" title="citiao1 (4 commits)"><img src="https://avatars.githubusercontent.com/u/76021171?v=4&amp;s=128" width="64" height="64" alt="citiao1" style="border-radius: 50%;" /><br /><sub><b>citiao1</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Xyend4y" title="Xyend4y (4 commits)"><img src="https://avatars.githubusercontent.com/u/119501625?v=4&amp;s=128" width="64" height="64" alt="Xyend4y" style="border-radius: 50%;" /><br /><sub><b>Xyend4y</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/cb8010d6" title="cb8010d6 (3 commits)"><img src="https://avatars.githubusercontent.com/u/53855466?v=4&amp;s=128" width="64" height="64" alt="cb8010d6" style="border-radius: 50%;" /><br /><sub><b>cb8010d6</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/CuteLeaf" title="CuteLeaf (3 commits)"><img src="https://avatars.githubusercontent.com/u/43440669?v=4&amp;s=128" width="64" height="64" alt="CuteLeaf" style="border-radius: 50%;" /><br /><sub><b>CuteLeaf</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/KojikaBB" title="KojikaBB (3 commits)"><img src="https://avatars.githubusercontent.com/u/98436829?v=4&amp;s=128" width="64" height="64" alt="KojikaBB" style="border-radius: 50%;" /><br /><sub><b>KojikaBB</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/RedContritio" title="RedContritio (3 commits)"><img src="https://avatars.githubusercontent.com/u/25874478?v=4&amp;s=128" width="64" height="64" alt="RedContritio" style="border-radius: 50%;" /><br /><sub><b>RedContritio</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Tortes" title="Tortes (3 commits)"><img src="https://avatars.githubusercontent.com/u/23111595?v=4&amp;s=128" width="64" height="64" alt="Tortes" style="border-radius: 50%;" /><br /><sub><b>Tortes</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/TrixieMaaBot" title="TrixieMaaBot (3 commits)"><img src="https://avatars.githubusercontent.com/u/371541252?v=4&amp;s=128" width="64" height="64" alt="TrixieMaaBot" style="border-radius: 50%;" /><br /><sub><b>TrixieMaaBot</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Yuncan050115" title="Yuncan050115 (3 commits)"><img src="https://avatars.githubusercontent.com/u/64594860?v=4&amp;s=128" width="64" height="64" alt="Yuncan050115" style="border-radius: 50%;" /><br /><sub><b>Yuncan050115</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/ByteColtX" title="ByteColtX (2 commits)"><img src="https://avatars.githubusercontent.com/u/24908800?v=4&amp;s=128" width="64" height="64" alt="ByteColtX" style="border-radius: 50%;" /><br /><sub><b>ByteColtX</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/drnarika" title="drnarika (2 commits)"><img src="https://avatars.githubusercontent.com/u/38784494?v=4&amp;s=128" width="64" height="64" alt="drnarika" style="border-radius: 50%;" /><br /><sub><b>drnarika</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/FH0328" title="FH0328 (2 commits)"><img src="https://avatars.githubusercontent.com/u/194080845?v=4&amp;s=128" width="64" height="64" alt="FH0328" style="border-radius: 50%;" /><br /><sub><b>FH0328</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/gujiaming0813" title="gujiaming0813 (2 commits)"><img src="https://avatars.githubusercontent.com/u/48669030?v=4&amp;s=128" width="64" height="64" alt="gujiaming0813" style="border-radius: 50%;" /><br /><sub><b>gujiaming0813</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/ksksmsn" title="ksksmsn (2 commits)"><img src="https://avatars.githubusercontent.com/u/89383045?v=4&amp;s=128" width="64" height="64" alt="ksksmsn" style="border-radius: 50%;" /><br /><sub><b>ksksmsn</b></sub></a></td>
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

- **本项目（[`huanxin886/PetitMeow`](https://github.com/huanxin886/PetitMeow)）**：[huanxin886](https://github.com/huanxin886) (`1666+21`) · [MirrorChyanDesu](https://github.com/MirrorChyanDesu) (`1+1`)
- **上游源版（[`architect9331/MaaPetit`](https://github.com/architect9331/MaaPetit)）**：[architect9331](https://github.com/architect9331) (`406`) · [ShengFelixL](https://github.com/ShengFelixL) (`170`) · [XiYue-FireFly](https://github.com/XiYue-FireFly) (`130`) · [CoffeeRong](https://github.com/CoffeeRong) (`122`) · [CsuCook1e](https://github.com/CsuCook1e) (`120`) · [Kimor4h](https://github.com/Kimor4h) (`89`) · [asd285924](https://github.com/asd285924) (`55`) · [yayoinoyume](https://github.com/yayoinoyume) (`40`) · [sssxks](https://github.com/sssxks) (`27`) · [fisHarly0](https://github.com/fisHarly0) (`19`) · [6078HITHEDAY](https://github.com/6078HITHEDAY) (`16`) · [Daydreamer114](https://github.com/Daydreamer114) (`14`) · [Tastror](https://github.com/Tastror) (`14`) · [SPSn-lgtm](https://github.com/SPSn-lgtm) (`13`) · [kyl126](https://github.com/kyl126) (`12`) · [Yue-huo](https://github.com/Yue-huo) (`12`) · [elcamxrazor](https://github.com/elcamxrazor) (`11`) · [orikami048](https://github.com/orikami048) (`11`) · [R-umia](https://github.com/R-umia) (`10`) · [temple-dian](https://github.com/temple-dian) (`10`) · [Fire1nRain](https://github.com/Fire1nRain) (`9`) · [MuLin4396](https://github.com/MuLin4396) (`9`) · [rickytheoldtree](https://github.com/rickytheoldtree) (`9`) · [LoTwT](https://github.com/LoTwT) (`8`) · [sdpd2333](https://github.com/sdpd2333) (`8`) · [zoumkfl](https://github.com/zoumkfl) (`8`) · [thxnhhxy](https://github.com/thxnhhxy) (`7`) · [Dmao233](https://github.com/Dmao233) (`6`) · [doanbactam](https://github.com/doanbactam) (`6`) · [zwc1783355231](https://github.com/zwc1783355231) (`6`) · [Fisnetia](https://github.com/Fisnetia) (`5`) · [Fortypercents](https://github.com/Fortypercents) (`5`) · [warabin55](https://github.com/warabin55) (`5`) · [yiboTvT](https://github.com/yiboTvT) (`5`) · [chestnutf1](https://github.com/chestnutf1) (`4`) · [citiao1](https://github.com/citiao1) (`4`) · [Xyend4y](https://github.com/Xyend4y) (`4`) · [cb8010d6](https://github.com/cb8010d6) (`3`) · [CuteLeaf](https://github.com/CuteLeaf) (`3`) · [KojikaBB](https://github.com/KojikaBB) (`3`) · [RedContritio](https://github.com/RedContritio) (`3`) · [Tortes](https://github.com/Tortes) (`3`) · [TrixieMaaBot](https://github.com/TrixieMaaBot) (`3`) · [Yuncan050115](https://github.com/Yuncan050115) (`3`) · [ByteColtX](https://github.com/ByteColtX) (`2`) · [drnarika](https://github.com/drnarika) (`2`) · [FH0328](https://github.com/FH0328) (`2`) · [gujiaming0813](https://github.com/gujiaming0813) (`2`) · [ksksmsn](https://github.com/ksksmsn) (`2`) · [Rhenus-Re](https://github.com/Rhenus-Re) (`2`) · [sah0716](https://github.com/sah0716) (`2`) · [xuejiehsuej](https://github.com/xuejiehsuej) (`2`) · [Yumek077](https://github.com/Yumek077) (`2`) · [213LD](https://github.com/213LD) (`1`) · [azureghost](https://github.com/azureghost) (`1`) · [baiyunc30](https://github.com/baiyunc30) (`1`) · [GuMaoDDA](https://github.com/GuMaoDDA) (`1`) · [IzonIcy](https://github.com/IzonIcy) (`1`) · [KartikSgh](https://github.com/KartikSgh) (`1`) · [KatoMashiro](https://github.com/KatoMashiro) (`1`) · [kongxia114](https://github.com/kongxia114) (`1`) · [KwoskySu](https://github.com/KwoskySu) (`1`) · [KyotoBai](https://github.com/KyotoBai) (`1`) · [liangchara](https://github.com/liangchara) (`1`) · [Messenger001](https://github.com/Messenger001) (`1`) · [mx6436](https://github.com/mx6436) (`1`) · [ninhua](https://github.com/ninhua) (`1`) · [scarletkc](https://github.com/scarletkc) (`1`) · [Sonder9999](https://github.com/Sonder9999) (`1`) · [SproutNan](https://github.com/SproutNan) (`1`) · [SunGang-pine](https://github.com/SunGang-pine) (`1`) · [XUANCAIYajiji](https://github.com/XUANCAIYajiji) (`1`) · [YbwElysia](https://github.com/YbwElysia) (`1`) · [Ycituss](https://github.com/Ycituss) (`1`) · [yuyi2003](https://github.com/yuyi2003) (`1`) · [yypsybs](https://github.com/yypsybs) (`1`) · [Zero-AIRI](https://github.com/Zero-AIRI) (`1`) · [zongziren](https://github.com/zongziren) (`1`)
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
