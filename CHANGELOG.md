# 更新日志

**简体中文** · [English](CHANGELOG.en.md)

[返回首页](README.md) · [用户手册](docs/zh/user/manual.md) · [构建指南](BUILDING.md)

> **版本编号说明**：本仓库基于 `MaaFwApp` 二次开发（完整保留 `AGPL-3.0-only` 许可与上游署名），现已整理为干净的单提交基线，并通过 `VERSION_CODE_OFFSET = 560` 保持 `versionCode` 与 `v0.2.3-preview.<YYYYMMDD>.<build>` 严格单调递增（高于此前已发布的预览版 `553`/`554`）；首个正式 Git Tag 须 `>= v0.2.3`。下方 `0.1.0` 与 `0.2.0` 对应星布喵独立分叉后的历史里程碑与资源包版本（`resource/manifest.json`）。

## [待发布]

> 本次更新集中落地 **杂交花工作台与自动摆花**、**自动节奏挑战音频识别**、**便携厨具自动放置/收起与钓鱼自动烹饪补食**、**格连商店自动进店与每日卖鱼**、**白线砍树灵敏度自适应闭环与果园选树升级**、**钓鱼 `fish_det` v9 INT8 与鱼塘核心优化**，以及 **星订单整点提醒、微信 ClawBot 通知、繁体中文/英文适配与多类日常体验修复**。PI V2 资源包现包含 **39 项任务 · 6 大分组 · 8 套一键预设 · 304 项选项**。

### ✨ 新功能与核心升级

- **杂交花工作台与自动摆花**：新增杂交花工作台（支持多目标花色求解、日均产量预测、模拟退火排布优化，以及库存/花圃看板/日志持久化）与自动摆花视觉识别和执行动作。
- **自动节奏挑战（音频识别）**：新增节拍演奏音频识别与谱面追踪任务，并加固首轮节拍触发时机与重触发恢复机制。
- **便携厨具自动放置/收起与缺体力自动烹饪返海**：支持从背包自动放置便携厨具（内置安全纵坐标防线避免误丢弃）与用后自动收起；钓鱼体力不足时可自动烹饪补食并返回继续钓鱼，同时修复多处烹饪与钓鱼衔接细节。
- **格连商店自动寻路、每日卖鱼与批量采购加固**：新增格连商店每日卖鱼任务与自动进入格连室内商店寻路，并修复杂货页签下划线定位与批量采购稳定性问题。
- **白线砍树闭环升级与果园选树**：白线砍树新增侧移步进与灵敏度自适应闭环转向，以及连续 100 步无树自动停机保护；果园砍树新增选树路线、回执校验与每日账本。
- **钓鱼 `fish_det` v9 INT8 与鱼塘巡逻升级**：接入 `fish_det` v9 INT8 鱼影检测模型、自适应抛竿 v2 与校准准星；升级鱼塘内岸巡逻、3 次未命中水边兜底、面水转向、统一 `center_recheck` 与连钓等待、拐角平滑防卡滞、好友结算弹窗恢复及协力体力耗尽自动停机。
- **通知渠道扩展与防串扰机制**：新增星订单整点提醒与微信 ClawBot 推送渠道（含会话同步），补齐无渔获/炫彩鱼等多类告警，并落地跨任务通知防串扰保护（R1–R5）。
- **统计、图鉴与多语言支持**：统计页新增抛竿策略展示、收获同步、拾取物品 OCR 统计及友邻入住与每日待办联动；图鉴同步新增 OCR 文本归一化与未变页签跳过；新增繁体中文界面/OCR 支持及英文客户端词库与烹饪界面适配。

### 🐛 问题修复与体验优化

- **日常、补食、地图与启动恢复**：修复鱼塘水岸误判与暗色场景零体力复核，增强补食失败诊断与奇迹料理确认弹窗处理；兼容合并版通行证弹窗、大地图好友翻页与标签重试；新增常驻自动跳跃锁存、扩展日常交互动作及基于库存识别的做菜计划。
- **统计与协力边界修复**：修复跨日结转回滚异常，并过滤协力好友提示弹窗避免干扰正常流程。

## [0.3.11-beta.5] - 2026-12-20

> `v0.3.11-beta.5` 预览版合入 **图鉴全分类与子标签同步**、**白线砍树自动装备斧头与失轨扫寻恢复**、**鱼竿 HUD 与抛竿字形探针加固** 以及 **白线鱼塘拐角/连钓调优与远鱼过滤**。PI V2 资源包现包含 **37 项任务 · 6 大分组 · 8 套一键预设 · 293 项选项**。

### 🐛 问题修复与体验优化

- **图鉴全分类与子标签同步**：补齐图鉴同步覆盖的全部主分类与子标签页，同步增强 `AlbumProgressStore` 进度存储与 `AlbumHandbookPanel` 展示逻辑。
- **白线砍树自动装斧与失轨恢复**：新增自动装备斧头检测与失轨扫寻恢复机制，并清理合并了部分冗余砍树选项。
- **钓鱼探针加固与白线鱼塘调优**：加固鱼竿 HUD 与抛竿字形探针识别稳定性；白线鱼塘新增远端鱼影过滤、卡滞防翻转保护，并调优拐角转向与连钓节奏。

## [0.3.11-beta.4] - 2026-12-20

> `v0.3.11-beta.4` 预览版合入 **白线砍树低视角五类分割模式（含 `chop_viewgen_seg` INT8 量化版）**、**动态游戏 UID 音频过滤（同设备放歌不干扰）**、**海岸巡逻 r115–r142 连续 P/PD 边缘碰撞巡航与标准码头脱困**，以及 **白线鱼塘单滑拐角、4.0 自适应抛竿与全天候按钮基线差分**。PI V2 资源包现包含 **37 项任务 · 6 大分组 · 8 套一键预设 · 299 项选项**。

### ✨ 新功能与核心升级

- **白线砍树低视角模式与 `chop_viewgen_seg` INT8 模型**：同步接入低视角倒车沿线砍树模式（`Wood_RouteStyle` / `Wood_LowAnglePitchU`）与 5 类 480×288 语义分割模型（白线 / 内陆水 / 耕地 / 砍树地块），内置静态 INT8 QDQ 量化版（标准包节省约 1.26 MB，高精度原版归入 `models-fp32` 扩展包）与 `BackwardChopMemory` 防重复砍树记忆。
- **动态游戏 UID 音频隔离**：Root / Shizuku `AudioPolicy` 与无障碍 `AudioPlaybackCaptureConfiguration` 均按目标游戏包名动态解析 UID 过滤，隔离本机音乐、语音等其他应用音频，同设备外放音乐不再干扰上钩敲击检测。
- **海岸巡逻 r115–r142 连续 P/PD 巡航与标准码头脱困**：以连续 P/PD 边缘碰撞控制器替代布尔硬覆写守卫，优化全天候纯偏航贴浪巡航、潮间带 90° 转角防死锁与木栈桥预转向，重写标准码头 180° 视觉闭环掉头与三段出桥逻辑，并合入 r115 高置信度实线首次微调后快速放杆。
- **白线鱼塘钓鱼深度优化与 4.0 自适应策略**：新增 4.0 自适应抛竿策略分支与全天候按钮基线差分检测，升级鱼塘单滑拐角、纯前向巡线摇杆、放宽鱼影触达与夜间红线识别，过滤蓝灯瓷砖误判并加固干地半球取消抛竿与敲击超时保护。

## [0.3.11-beta.3] - 2026-12-20

> `v0.3.11-beta.3` 紧急修复 `v0.3.11-beta.2` 在 Root / Shizuku 模式下因 `REMOTE_SUBMIX` 抢占路由导致游戏无声音的问题，改为严格非独占旁路混音采集。

### 🐛 问题修复

- **修复 Root / Shizuku 钓鱼音频检测导致系统静音**：移除会独占截断系统外放的 `MediaRecorder.AudioSource.REMOTE_SUBMIX` 采集路径，改用 Android 10+ `AudioPolicy` + `AudioMix`（`ROUTE_FLAG_LOOP_BACK | ROUTE_FLAG_RENDER`）非独占旁路混音采集，并在退出或失败时确保反注册 `AudioPolicy`；无障碍模式继续使用 `MediaProjection` + `AudioPlaybackCaptureConfiguration`，ROM 不支持时静默降级为纯视觉等咬钩，绝不影响系统音频。

## [0.3.11-beta.2] - 2026-12-20

> `v0.3.11-beta.2` 预览版合入 **白线鱼塘水侧锁定、主动转视角与上钩敲击音效（默认开启）** 以及 **钓鱼 r112–r114 极速 HUD 探针与防抖安全放杆**。PI V2 资源包现包含 **37 项任务 · 6 大分组 · 8 套一键预设 · 297 项选项**。

### ✨ 新功能与核心升级

- **白线鱼塘水侧锁定与主动转视角**：统一镜头朝向与水侧基准，新增主动水侧旋转与巡线阻尼、防拐角镜头翻转与路沿卡死、实时水体掩码刷新及 6 向干地红钮安全取消抛竿，显著提升鱼塘连续寻鱼与抛竿命中率。
- **上钩敲击音效开关（默认开启）**：为 5 项钓鱼任务接入默认开启的上钩敲击音效识别与不应期防误触选项（`use_knock_audio`），并与强实线瞄准安全放杆保护协同工作。

### 🐛 问题修复

- **钓鱼 r112–r114 稳定性与收杆防护**：合入极速 HUD 探针、防往复抖动（anti-pingpong）与安全放杆逻辑；修复收杆完成后的黄圈连点循环，确保精准瞄准与偏心微调判定稳定通过。

## [0.3.11-beta.1] - 2026-12-19

> `v0.3.11-beta.1` 预览版合入 **海岸巡逻 r79–r111 全天候偏航与 v037 瞄准/咬钩优化**、**UI 视觉改版与聚光灯引导**、**Shizuku/Root 通用硬件熄屏保活**、**虚拟屏可拖拽贴边键盘按钮** 以及 **鱼影检测 3x256 LUT 实验性预处理**。PI V2 资源包保持 **37 项任务 · 6 大分组 · 8 套一键预设 · 292 项选项**。

### ✨ 新功能与核心升级

- **海岸巡逻全天候优化与 v037 瞄准升级（r79–r111）**：升级全天候（早/白/昏/夜）统一连续偏航控制，新增深海转角一级滑出脱困、浅滩防闪烁、大码头退出沿滩侧移及崖壁草坪先退海再 180° 掉头逻辑；合入 v037 极速精准抛竿 14 轮实机参数、防甩杆微调、多鱼场景强制先锁真实鱼影、严格金环咬钩判定与备忘录自动折叠。
- **UI 视觉改版、引导与硬件熄屏保活**：新增自定义主题样式与编辑器、顶部提示胶囊与防骗欢迎页、聚光灯新手引导、渔获统计切换动画与账号选择器；新增 Shizuku/Root 通用硬件熄屏保活并加固隐藏竞态与超时处理。
- **虚拟屏贴边键盘与鱼影 LUT 预处理**：虚拟屏手动预览新增可拖拽并自动吸附左右边缘的虚拟键盘触发按钮（移除旧回退输入法策略开关）；新增 `fish_det` 运行时 3x256 LUT 预处理、多环境预设及设置页折叠式实验开关。

### 🐛 问题修复与工程清理

- **卡滞优先断网检查与统计页防护**：海岸巡逻在画面零位移卡滞时优先触发节流断网/顶号兜底 OCR，避免在陌生暗色掉线弹窗上空跑脱困；修复渔获统计标签栏固有尺寸崩溃并同步更新 `fish_det` v8.1 / `chop_tile_seg` v2 模型 SHA-256；精简 CI 构建矩阵（移除 `arm64-nomodel` 变体）。

## [0.3.10] - 2026-12-18

> `v0.3.10` 正式版汇总 `beta.1`–`beta.2` 的 **进程内零 TCP Agent 架构**、**MaaFramework v6.0.0 与 R8 瘦身**、**120 FPS 光流预览补帧** 及 **S1–S7 全线功能对齐**，并在此基础上正式合入 **白线鱼塘钓鱼深度优化**、**海岸巡逻平滑偏航与大码头脱困架构**、**`fish_det` v8.1 & `chop_tile_seg` v2 INT8 模型升级**，以及 **Shizuku/Root 触控与无障碍自授权加固、任务队列容错自愈、自定义烹饪轮数（最高 10000 / 无限制）与炫彩/奇迹盛宴自动同步系统相册**。PI V2 资源包现包含 **37 项任务 · 6 大分组 · 8 套一键预设 · 292 项选项**。

### ✨ 新功能与核心升级

- **白线鱼塘钓鱼全链路优化**：固化实机验证的 `PondTuningConfig` 参数与三元融合抛竿/巡线控制，新增 `pond_cast_audit` 抛竿审计、`pond_patrol_guard` 沿线守卫与干地红钮下拉取消抛竿机制，显著提升白线鱼塘连续钓鱼效率与抗偏航稳定性。
- **海岸巡逻平滑偏航与大码头脱困**：重构海岸巡逻平滑偏航伺服与大码头视觉闭环脱困模块（`large_dock_escape`），统一纯偏航三态巡海逻辑并加固码头发散与卡死自救。
- **INT8 视觉模型升级（`fish_det` v8.1 / `chop_tile_seg` v2）**：同步升级鱼影检测 v8.1 与砍树地块分割 v2 INT8 模型（清理冗余 opset 导入），白线砍树补齐迟滞分割、背后揭示复砍防死循环与离场冷却防护。
- **日常体验与相册同步增强**：自动烹饪新增自定义轮数输入（支持 `0` 无限制，上限提升至 `10000`）；炫彩渔获与奇迹盛宴截图自动同步至系统相册；任务队列接入失败容错与自动恢复；手动预览新增内置输入法回退开关。

### 🐛 稳定性与底层修复

- **Shizuku / Root 触控与权限自授权加固**：加固 Shizuku/Root 触控同步、单调时间戳与 30 FPS 摇杆驻留防吞触；在 Root / Shizuku 环境下自动完成受限无障碍自授权并限制后台重试次数，避免重复弹窗干扰。
- **烹饪、补食与子页面逃逸修复**：烹饪轮次退出前校验领奖遮罩与置灰按钮并自愈残留领奖页；自动补食改为短按快捷食槽并补齐背包异常恢复；新增全局子页面逃逸兜底，主世界就绪探针可识别展开的工具抽屉。

## [0.3.10-beta.2] - 2026-12-17

> `v0.3.10-beta.2` 预览版完成 **进程内 Agent 零 TCP 架构**、**MaaFramework v6.0.0 升级与 Release R8 瘦身**、**120 FPS 光流预览补帧**、**设置页抽屉式重构**、**S1–S7 全线功能对齐（INT8 视觉模型、渔获统计图表、UID 与相册自动同步、自定义序列与自动冲刺、暖纸主题）** 以及 **v037 极速精准抛竿与触控抬手修复**。PI V2 资源包现包含 **37 项任务 · 6 大分组 · 8 套一键预设 · 291 项选项**。

### ✨ 新功能与架构升级

- **进程内 Agent 与 MaaFramework v6.0.0**：37 项自定义 Action 全面迁入进程内直接注册，消除 `127.0.0.1` 回环 TCP 帧拷贝开销；底层升级至 MaaFramework v6.0.0（`arm64-v8a` / `x86_64`），引入单调 `FrameStamp` 帧戳与显示代际重置，并开启 Release R8 混淆瘦身。
- **内置预览 120 FPS 补帧档位**：预览流畅度设置扩展为 4 档，新增 120 FPS 光流 3 子帧插值与 `Surface.setFrameRate(120f)` 适配，支持 `<90Hz` 刷新率或 `42°C` 高温阶梯自动降级。
- **全线功能对齐与视觉模型升级**：上线 INT8 量化视觉模型（内陆水域分割 v7、鱼影检测 v8、砍树地块分割）与鱼塘水岸 2D 寻路；新增渔获统计趋势图表、9 位 UID 管理与相册自动同步、自定义动作序列与原位恢复编辑、探索自动冲刺、自动白线砍树最大步数护栏与自动跳跃、`WARM_PAPER` 暖纸主题及 5 渠道通知增强；设置页重构为抽屉分组并同步搜索索引。

### 🐛 问题修复

- **v037 极速精准抛竿与 `touchUp(0,0)` 修复**：引入 `V037SessionGainPrior` 会话增益先验、2D 欧氏距离 deadbeat、3 步蓄力斜坡与 6 步平滑取消抛竿（至 `(1218,336)`），新增 HUD 抛竿按钮扇形掩膜并收紧河岸逼近距离；修复 `DriverClass` 在 `touchUp(0,0)` 哨兵事件时丢失上次有效坐标的问题。
- **v6 离线 OCR 控制器回退与日志加固**：修复 MaaFramework v6 缺少 `libMaaDbgControlUnit.so` 导致离线 OCR 控制器创建返回空指针的问题，自动回退至内置 `MaaCustomController` 回调表；补齐日志导出 `.tmp` 过滤、`.log.gz` 支持与 `PostStop` 竞态防护。

## [0.3.10-beta.1] - 2026-12-16

> `v0.3.10-beta.1` 预览版合入**内置预览稳帧与光流补帧（默认关闭的危险设置）**，并修复 MuMu 等模拟器与部分 Android 15 设备上游戏被启动或漂移到物理主屏、随后被误报为虚拟屏断开的问题。

### ✨ 新功能

- **内置预览稳帧与 60 FPS 补帧（实验性，默认关闭）**：全局设置新增「危险设置」开关，开启前需二次确认；基于 VSync 节拍稳帧，并以 GLES 3.0 光流在两帧间插入中间帧。温度过高、画中画或手动操作时会立即退回原始帧，预览角标同时显示真实帧率与补帧状态。设备不支持 GLES 3.0 或着色器初始化失败时自动回退为仅稳帧。

### 🐛 问题修复

- **游戏漂移到物理主屏时自动拉回虚拟屏**：监听任务栈变化，发现游戏离开虚拟屏后在毫秒级内拉回，并限制重试频率防止循环；手动切回主屏或停止任务时立即停止监听，不会与手操抢屏。Android 14 及以上新增一档兼容的独立显示组配置。
- **错屏不再误报断开**：游戏短暂离开虚拟屏时先在不触碰物理主屏的前提下原地恢复，冷启动最多 2 次、运行中最多 1 次，仍失败才停止。诊断页新增独立的「游戏离开虚拟屏」提示，说明虚拟屏与 Shizuku 并未断开，并引导 Android 15 / MuMu 用户开启 Root 后端与「Root 保权 (uid=0)」获得更稳定的隔离。

## [0.3.9] - 2026-12-16

> `v0.3.9` 正式版紧急修复海岸巡逻海钓选择 `v037_fast_precise`（0.3.7 极速精准）抛竿策略时启动预检误报 `[CONFIG_INVALID_ENUM]` 导致无法开始的 P0 缺陷，并同步合入 **QQ 官方 Bot 交互式菜单按钮、统一远程任务流控引擎与 Telegram / Discord / KOOK 多渠道双向指令监听**。

### 🐛 关键问题修复

- **修复海岸巡逻 `v037_fast_precise` 策略启动拒收（P0）**：在 `PiPipelineDeepMerger` 的 `VALID_CAST_STRATEGIES` 枚举白名单补齐 `"v037_fast_precise"`，与 `resource/interface.json` 及 C++ `cast_strategy.hpp` 完全对齐，并补全 5 项抛竿策略在 `PetitCoastalFishing` 的端到端 S1 预检回归单测。

### ✨ 新功能与体验升级

- **QQ 官方 Bot 交互菜单与远程任务流控**：新增交互式快捷菜单按钮、单任务启停与指定运行（`onlyInstanceId`）、自动流配置切换、本轮/今日渔获进度速览及统一卡片排版，并配套中英文 QQ Bot 接入指南。
- **Telegram / Discord / KOOK 多渠道双向远程指令**：新增统一 `RemoteCommandEngine` 与三渠道监听器（设置页独立开关，全部严格默认关闭、零静默联网、常量时间管理员鉴权），支持原生按钮交互并在关闭或重载时完整回收心跳协程与连接。

## [0.3.8] - 2026-12-16

> `v0.3.8` 正式版聚焦高发实机稳定性修复与挂机体验升级：新增**钓鱼「络米足迹」全局统一时间领取**、**渔获统计「分次」独立视图与单场管理**及**海钓浅滩/沙滩鱼影硬拒滤波**；集中根治对话胶囊误判、打开地图误进「指引」、亮海面不补食与 4 体力双口误吃、鱼塘沿线钓鱼 8 秒误停、切任务黑屏/自杀、运行期虚拟屏触控静默失效、预览触控卡滞与定点钓鱼视角漂移等实机故障。PI V2 资源包现包含 **32 项任务 · 6 大分组 · 8 套一键预设 · 257 项选项**。

### ✨ 新功能与核心升级

- **钓鱼「络米足迹」全局统一时间领取**：新增全局选项 `Global_FootprintsUnifiedPolicy`（默认每日定点 `05:50`，支持间隔/混合/即时）；定点、海岸巡逻、河道与鱼塘沿线 4 项钓鱼任务完整保留独立时间设置，并在各自总开关下新增「使用统一时间领取」受控子开关（默认开启，总开关关闭时隐藏全部子项），减少频繁开窗对钓鱼节奏的干扰。
- **渔获统计「分次」独立视图与单场管理**：渔获统计页新增「分次」时间维度、模式筛选胶囊与 `< 上一场 / 下一场 >` 场次切换条，支持点击任意历史场次卡片直接聚焦该次独立 KPI、品质分布、收益估算与鱼种榜单，并补齐带回滚保护的事务式单场删除。
- **海钓浅滩/沙滩鱼影硬拒滤波**：反转海洋鱼影水域掩膜仅保留纯深海并扣除浅滩、潮间带与沙滩区域，叠加无分割暖沙排除兜底与门控一票否决（禁用空洞救活与 6px 容差），显著降低海钓浅滩/沙滩误判鱼影（不影响内陆河、鱼塘与街市）。

### 🐛 关键问题修复

- **对话胶囊误判与点地图误进「指引」修复**：收缩 `dialogue_choice` ROI 并左扩右上角 HUD 识别框以避开动作按钮与中轴提示，完善危险界面词与无显式退出词零盲点保护；删除旧手机地图盲点坐标，强制校验手机界面展开、精确匹配独立「地图」图标并正向验证大地图开启，误入指引或其他全屏页自动点 `×` 退出。
- **自动补食双缺陷与鱼塘沿线钓鱼修复**：改善亮海面快捷食槽判定并放开钓鱼场景隐藏食槽拦截、前置鱼竿装配、收紧亮沙误判并新增 4 体力防双口重吃护栏；移除鱼塘沿线钓鱼 `pond_water_ahead` 8 秒误停改用土壤保护水掩膜切线微调避让，扩展抛竿覆盖并加固工具栏 OCR 与俯仰锁定。
- **切任务黑屏/应用自杀修复与虚拟屏触控原地自愈**：串行化显示电源锁并统一排队任务 `QueuedIdleHandoff` 交棒语义，以 `moveAppTaskToBack()` 替代生产 `finishAndRemoveTask()` 根治切任务关屏与误杀前台服务；新增 Shizuku/Root 虚拟屏运行期触控静默失效 L1–L3 原地自愈（严禁重建虚拟屏或触碰物理主屏 Display `#0`，内置 10s 冷却与熔断保护），同步修复预览松手延迟、按住移动与定点钓鱼钓后视角回正。

## [0.3.7] - 2026-12-16

> `v0.3.7` 正式版汇总 `beta.1`–`beta.4` 全部重构与优化成果，并在此基础上新增可选 **`v037_fast_precise`（0.3.7 极速精准）** 抛竿策略、**海岸巡逻平滑偏航与码头深度脱困**、**鱼塘沿线钓鱼窄柏油路修复（Issue `#19`）与 `inland_seg` v4 INT8 懒加载**以及**白线砍树流程强化**；同步完成虚拟屏触控/API 30 过期帧恢复、遥测脱敏流式压缩隐私闭环、兑换码 5 秒冷却与主动做菜探针优化。PI V2 资源包现包含 **32 项任务 · 6 大分组 · 8 套一键预设 · 250 项选项**。

### ✨ 新功能与核心升级

- **钓鱼抛竿策略扩展（`v037_fast_precise`）与链路加固**：新增可选「0.3.7 极速精准」抛竿算法（基于 `0.3.4` 底盘叠加 DPI 标称增益阻尼首跳、在途指令延迟补偿与可达性预判，5 项钓鱼任务默认仍保持稳定 `v034_classic`）；同步拆分 `20s`/`60s` 超时分轨与三账本结算、加固实虚线准星门控并优化魔鬼鱼收竿占空比。
- **海岸巡逻平滑偏航与码头脱困**：引入 `smooth_turn_servo` 平滑巡航偏航控制器与俯仰保护，新增宽码头绕行、大小码头视觉闭环脱困回正及桥柱卡死向海侧移兜底，并补齐配套单元测试。
- **鱼塘沿线钓鱼（Issue `#19`）与 `inland_seg` v4 INT8**：修复一格宽城市柏油路导致鱼塘沿线钓鱼误偏停机问题，并切换至 `inland_seg` v4 INT8 懒加载模型以降低内存占用。
- **白线砍树流程加固**：优化白线砍树循迹与异常恢复逻辑，提升长时间砍树稳定性。

### 🐛 稳定性、隐私与日常任务修复

- **虚拟屏触控与 Android 壳层加固**：完善按槽位触控租约隔离与预览兜底、API 30 可信通道与过期帧自愈、`displayGroupId == 0` 保活与权限处理，以及并发状态、诊断导出与页面导航健壮性。
- **遥测隐私闭环与按需懒加载**：优化截图上传重构为脱敏单图流式压缩传输并闭环 `NET-01..04` 隐私审计项；对齐实机校准逻辑并统一 AI 模型按需懒加载。
- **日常任务细节修复**：兑换码提交修复弹窗重开并强制 `5s` 冷却；主动做菜跳过冗余主世界探针；商店采购与通用任务封堵盲点弹窗与模糊误购风险。

## [0.3.7-beta.4] - 2026-12-15

> 本预览版在 `v0.3.7-beta.3` 基础上迎来全新 **ARC 极简风格体系与可视化样式卡**、**QQ 官方 Bot 双向指令与通知渠道**、**自建高性能三通道遥测接入（彻底替代 Sentry Cloud）**；重点修复 `beta.3` 预览手操点击失效 P0 回归、冷启动白屏 5 秒误杀与云手机高位触点兜底，补齐 Issue `#16`（断线误记「未知渔获」）、`#17`（HyperOS 3 / Android 15 锁屏诊断与低帧摇杆防吞触）、`#18`（顶号检测全任务覆盖）三大高频故障，上线 **30 Hz 按钮小 ROI 黄波极速提竿**，并将**定点自动钓鱼**升级为「鱼影识别按需抛竿 + 海钓策略复用 + 钓后自动回正对着水面」；PI V2 资源包扩展至 **32 项任务 · 6 大分组 · 8 套一键预设 · 242 项选项**。

### ✨ 新功能与体验重构

- **ARC 风格体系与直选样式卡**：保留原版默认样式并清理 4 套历史冗余样式与 `:semi-icons` 模块，新增完整支持亮色 / 暗色 / 纯黑 OLED（WCAG AA）与等宽数字的 **ARC** 旗舰风格与克制动效；设置页升级为所见即所得并排样式预览卡，同步重构首页（含 `<440dp` 窄屏响应式布局）、任务工作台、渔获统计与设置分区。
- **QQ 官方 Bot 双向渠道（`/信息` 与 `/状态`）**：接入 QQ 官方 Bot API v2（Keystore 加密凭据、单飞令牌刷新、Markdown 自动降级纯文本与并发安全 WebSocket 网关），支持主动推送格式化运行通知及私聊发送 `/信息` 获取脱敏 OpenID、管理员鉴权发送 `/状态` 查询当前实时运行状态、进度与次数。
- **自建三通道遥测接入与隐私强化**：全面迁移至自建 `telemetry.petitmeow.cn`（崩溃/ANR 信封、gzip 匿名运行与渔获汇总、独立优化截图包直传彻底解耦），保持默认关闭零静默联网与纯内存有界队列（主开关关闭立即取消在途请求并清空队列、零落盘、不覆盖系统代理），构建期通过 CI Secrets 动态区分正式版与预览版采集密钥，仓库内零明文密钥。
- **30 Hz 按钮小 ROI 黄波极速提竿**：锁定 `cast_stick_center` 紧凑小区域，采用纯整数双环 LUT（单帧均值 `0.014 ms`，覆盖暗光内金环与外扩黄波，187 张实机样本 Recall 100% / 0 误报）、动态基线、4 象限防反光/日落误触与 30 Hz Deadline 调度，清除每帧冗余模板匹配并解除定点/鱼塘抛竿后前置盲等，将咬钩响应压至毫秒级。
- **定点自动钓鱼全面升级（鱼影识别 + 海钓策略 + 钓后回正水面）**：统一覆盖海洋 / 运河 / 河湖鱼塘四类水域识别（无模型精简版明确告警并切纯视觉门控，严禁无鱼盲抛），新增独立等鱼状态机（连续 2 帧复检确认、金鱼优先、不消耗步数配额、0 左摇杆位移），复用海钓 `v034_classic` 抛竿策略与严格命中取消机制，并在每轮钓后以纯右侧安全区滑屏平滑修正视角重新对准水面；新增 `Fishing_RequireFishShadow` 与 `Fishing_PostCatchRecenterWater` 默认开启子项。

### 🐛 关键问题修复（P0 与 Issues #16 / #17 / #18）

- **P0 预览触控失灵、冷启动白屏误杀与云手机预览修复**：将 `InputLeaseManager` 改造为真正的按 `contact` 槽位隔离（自动任务低位 / 预览手操高位 `15..8` 协同放行，精准逐指补发 `touchUp` 不再误发全屏 `ACTION_CANCEL`），修复 `PetitAutoReel` 等运行期预览手操无响应；放宽 `PetitStartApp`/`PetitStartGame` 冷启动白屏熔断窗至 `28s` 并打通 `stop_signal.json` 停止归因，杜绝将白屏熔断误报成「被用户停止」；解除 `PreviewShellGestureTracker` 硬编码 `contact==0` 限制，恢复云手机高位预览手操兜底。
- **Issue #16（钓鱼断线误判「未知渔获」）**：采集 `run_reel_loop` 退出过渡期 `center_toast` 裁剪帧、红线张力状态与相对基线白字空间异或弹出证据，扩充 9 项断线词与兼容 16:10 下移横幅的扩展 ROI 并屏蔽左栏备忘录干扰；抽离统一 Fail-Closed 收竿结算器覆盖全部钓鱼链路，彻底废除空证默认上鱼与「未知渔获」误记，并正确归入 `hooked_lost` 漏斗统计。
- **Issue #18（顶号检测不工作）**：加固 16:10 多尺度弹窗视觉门控并新增 `8s` 低频无条件 OCR 兜底，扩充 31 项硬阻断顶号词严防含「请重新登录」弹窗误走自动重连；解除海岸巡逻 `4s` 兜底对无海面的错误死锁；封堵意外对话自愈、商店采购与兑换码提交在节流窗内误点「退出游戏」/「确定」风险；将顶号熔断与 `network_fatal` 透传补齐至砍树、烹饪、制作、商店、兑换码、NPC 聊天、探索辅助等全部任务循环。
- **Issue #17（HyperOS 3 / Android 15 锁屏诊断与低帧摇杆防吞触）**：修复诊断包导出纳入有界脱敏 `debug/logcat/*` 并处理多根目录重名消歧，建屏与结束节点实落 `displaySummary`（且严格隔离前台模式）；`DisplayHazards` 检出 `displayGroupId == 0` / 缺少 `ALWAYS_UNLOCKED` 时清晰提示改用内置纯黑屏保；细化 API 34+ 建屏 5 档降级；`VirtualJoystick::reseat()` 阶梯抬升低帧起步驻留至 `75ms/90ms` 防止 15 FPS 同帧吞触。

## [0.3.7-beta.3] - 2026-12-15

> 本预览版在 `v0.3.7-beta.2` 基础上实现 **APK 安装包体积锐减超 51%**（标准离线 `arm64-v8a` 从 `121.44 MiB` 压至 `58.38 MiB`）并正式增发 **`arm64-nomodel` 无模型精简包（`30.94 MiB`）**与可选高精度 `FP32` 扩展包；重点修复云手机 API 29 触控完全无效与退出虚拟屏锁 15 帧问题并补齐 20+ 全链路诊断遥测；同步完成 4 路 P1 稳定性与安全加固、11 轮真机日常领奖一条龙热修、隐式主世界探针清晰引导及旧配置自动清理机制。

### ✨ 新功能与发版优化

- **包体深度瘦身（`-51.9%`）与无模型精简版增发**：开启 Release 资源/多语言/DEX 压缩、剔除 6 个零引用底层原生库、8-bit 调色板无损压缩图标、PaddleOCR `det`/`rec` 无损权重转换（实测 11/11 文本 100% 逐字一致），标准离线包改为主力 `INT8` 视觉 + `FP16-B` OCR，Android Release Native Agent 启用 ThinLTO（`arm64-v8a` `libpetit_agent.so` 缩至 `5.23 MB` 且保持 16KB 页对齐）；CI 增发极致小包体 `PetitMeow-<ver>-arm64-nomodel.apk` 与可选 `PetitMeow-models-fp32-v<ver>.zip`，并对应用内更新选择器完成新老客户端防误选数学隔离。
- **云手机触控兜底、保留 Root 兼容与退屏 15 帧全链路优化**：新增纯参数化 `ShellTouchFallback`（严格限定 `displayId > 0`，绝不触碰主屏 Display `#0`，并在 `StaleFrameGuard` 阻断时中止派发），解决云手机 API 29 `INJECT_EVENTS` 拒绝导致点击/滑动完全失效问题；新增可选「保留 Root 兼容模式」（默认关闭，仅放行 UID `0`/`2000`）；修复启动任务缺失后台唤醒、新增退出预览 3 秒防抖与 120 秒独立组宽限、提供可选后台虚拟屏焦点增强开关（拒跑/退屏即时归还 Display `#0` 焦点）；`display.json` 新增 20+ 帧率/刷新率降级/触控诊断字段（未观测诚实输出 `null`），诊断包补齐双重脱敏 `app_tail.log` 并严格按 `executionId` 隔离 `report.json` 防止跨轮次串包。
- **隐式主世界探针友好提示与配置自动清理**：当队列未勾选「启动游戏」且游戏不在前台时，隐式主世界检查不再裸报 `PetitStartGame` 失败，改为展示清晰中文操作指引，并补传 `ExecutionResult.Failed` 首因码修复诊断包 `primaryFailure: null`；移除业务层旧配置兼容别名，配置加载自动忽略并裁剪写回已废除键（保护未激活条件子项与用户输入）。

### 🚀 稳定性、导航与日常一条龙修复

- **钓鱼与海岸巡逻强化（P1-4）**：接入 `#536` 连 2 过冲降级、`#603` 单竿/跨竿抛竿距离校准持久化与 `RouteRecast`（5 大钓鱼任务坚守稳定 `v034_classic` 默认抛竿）、`#382` `52px` 绕码头与 `#468` `1.5s` 倒退自救，闭环 12 项巡海与触控状态机中等风险项。
- **建图导航与视角稳定（P1-6）**：修复高程数据传递与 `elevation.bin` 跳跃代价、缓存代次原子发布与重载防脏读、实机 `b_only` 地图保护、接入纯 C++20 `#414` 光流俯仰控制器与 `#385` 回家后步进校准。
- **Android 壳层、日常一条龙真机热修与工具链提速（P1-7A/B）**：落地多指触控租约隔离（零 AIDL 改动）、会话代次防过期帧竞态与 20 项壳层/日常中等风险修复；完成真机 11 轮日常一条龙热修（手机子应用退出回大世界、万象收藏回主桌 `2.5s` 等待、兑换码深色键盘兜底、独立自动对话播报与双通道付费禁词硬阻断）；引入共享 `ccache`、Gradle 并行单测、16 分片 CTest 及 `preBuild` 重资产剥离，大幅缩短本地开发与回归耗时。

## [0.3.7-beta.2] - 2026-12-15

> 本预览版在 `v0.3.7-beta.1` 基础上集中落地主动 5 连做菜、手工制作 5 连、商店 4 页签自定义多商品批量采购、跨 `06:00` 场次拆分与合规渔获收益测算、12 渠道协议级格式化通知、络米足迹动态轮询与钓鱼细分嵌套定时领取，并完成白线鱼塘钓鱼三大根因修复、虚拟屏手操 15 帧链路修复、实机 3/3 好友拜访返码头脱困升级及全量 100 张模板无损优化与原生实机替换；PI V2 资源包扩展至 **32 项任务 · 6 大分组 · 8 套一键预设 · 240 项选项 · 50 组（100 张 720P/1080P）无损视觉模板**。

### ✨ 新功能

- **主动 5 连自动做菜（`PetitAutoCooking`）**：提供完整配置（支持主动连续做菜与仅辅助跳过确认双模式、白/蓝/紫/金四档食材品质上限且硬拦截炫彩与未知槽位、可选每轮自动拉满 5 份制作并拉满后重检 2 帧品质、最大轮数与奇迹盛宴 UID 遮挡自动截图），引入 6 张实机无损 720P/1080P 模板并按移动端实测校准槽位与高品提醒弹窗 ROI，内置 2 帧防误判稳定性复核。
- **手工制作 5 连（`PetitAssistCrafting`）与探索辅助联动**：新增独立手工制作任务与 `PetitExplorationAssist` 互斥联动开关（防与烹饪同帧双点共享跳过图标及工作台奶油底板误阻），支持主动/辅助模式、可选每轮自动拉满 5 次制作、最大轮数、复用跳过动画图标与自动点击继续/收下，引入 3 张实机无损模板。
- **商店 4 页签自定义多商品批量采购（`PetitShopBulkBuy`）**：Android 端新增按商店页面 4 个页签（`备忘所需`、`杂货小物`、`缤纷园艺`、`服饰家居`）分组的自定义多商品列表编辑器（支持预设点选、自由增删多个自定义商品名，前后端按 UTF-8 码点 `<=40` 严格对齐）；C++ 端采用移动端实测 100% 命中商品名称条 OCR 定位、修正 4 页签下划线扫描防碰卡片顶边、以暖米灰弹窗 OCR + 合并总价余额校验替代旧式青蓝判定、支持单件限购免滑直购与多份滑块自动拉满及 4 步对话安全退店。
- **跨 `06:00` 游戏日场次拆分 + 合规渔获收益测算**：`FishingStatsStore` 按本地 `06:00` 自动切分跨日挂机场次（兼容旧账本 `schemaVersion=1`，旧片标记 `rolloverSplit=true` 无幽灵片）并锁定 4 层收竿率 `100.0%` 封顶；新增基于 `loomix.fun` 纯数值鱼价表（CC BY-NC-SA 4.0 非商用署名，139/139 现网鱼全命中）的 `FishProfitEstimator` 与统计页 `ProfitEstimateCard`（支持直卖/时鱼汤对比与星级权重/焕彩口径切换）。
- **12 渠道按各自协议格式化通知与运行期原子许可**：重构全部 12 路通知格式化（ServerChan Markdown、Telegram 闭合 HTML、Discord/Webhook 语义色条 Embed、DingTalk 双空格防折叠、KOOK CardMessage 自动降级、SMTP RFC-2046 HTML+CID 截图、Bark APNs 4KB 硬限、Qmsg/V3 纯文本精排卡片、Gotify Markdown、CustomWebhook 单次安全 JSON 转义），接入实时渔获收益估算、手动停机推送、周期进度节流、简洁模式、单渠道暂停自动推送与运行期收件人指纹冻结校验（Astra `05-05`）。
- **络米足迹 `0.8s` 动态轮询双确认 + 钓鱼嵌套细分定时/间隔领取**：顶栏常驻/每日角标拆为独立小 ROI 避开选中黄胶囊串色；弃用固定等待改每 `0.8s` 有界轮询，领取前双重确认加载稳定 + 礼盒角标 + 亮黄可点态，领取后核验状态变更，退页正向确认大世界 HUD（彻底杜绝盲计、误标完成与未闭窗恢复钓鱼）；定点/海岸/河道/鱼塘 4 类钓鱼任务 `*_AutoClaimFootprints` 升级为 PI V2 嵌套子设置（关闭时子项完全隐藏，开启后细分触发模式 `interval`/`scheduled`/`hybrid`/`realtime`、空闲隙避让与领取范围），同步新增 `#563` 钓鱼诊断漏斗与 `p50/p95` 耗时日志。
- **便携餐食包误开 3 次熔断与常驻探索防呆**：引入 4 张 `food_bag_*` 实机无损模板，落地便携餐食包误开检测清理与连续 3 次误开熔断暂停（仅由真实恢复体力连 2 次重置，杜绝空闲轮询击穿）；兼容移动端挥斧期快捷食物槽动态隐藏不误判空食；补齐拾取 `tap`/`hold`/`step_forward` 与细分开关（精确「打开」防误触冰箱）、对话 `150ms` 关窗防回弹（含手点关窗、有界 `Typing`/波浪点解死锁及两帧胶囊稳定防绕黑名单）。

### 🚀 优化与修复

- **白线鱼塘钓鱼三大根因彻底修复**：新增 `route_cruise` 解耦多指持续持杆推进与疾跑按钮（单指无障碍自动降级），彻底消除每帧抬指导致的分段卡顿；放宽 `body_bridge` 适配宽帽披风等长服饰遮挡（严守共线/横向偏移/开放水体拒桥）；新增耕土保护水掩膜防止深色树冠误判成水抹除树下白线并引入 6 帧防落水树冠惯性；解除 `kMaxGuideBackSteps` 对弯角重获连坐、封死 180° 拉锯绕障边界并修正正常 90° 拐角冲过头不倒车；为 `pond_movement_stalled` 补齐守卫化 `reseat` + 无水侧正交绕障自愈；低核预算下 `inland_seg` `auto` 优先选用 `INT8`（异常无感回退 FP32）。
- **虚拟屏手操锁 15 帧全链路代码修复**：API 34+ 反射构建 `VirtualDisplayConfig.Builder.setRequestedRefreshRate(60f)`（全异常安全回退旧接口）；修复兼容档纯手操期误停保活问题（引入 30s 有界触摸续租保活，绝不触碰主屏 Display `#0`，息屏/断预览/停屏立刻释放）；将高刷 `touchMove` 经 16ms 按指合并并剥离出 `SessionViewModel` 串行主队列，触点覆层 32ms 节流不丢 `DOWN`/`UP`/多指顺序；`GameFpsMonitor` 透明区分 `SF`/`CAP` 真实采样源并在持续低帧时提供非阻塞「切回主屏」快捷引导。
- **好友拜访返码头脱困升级并移除海钓「脱离卡死」按钮**：基于实机 3/3 (100%) 后台虚拟屏闭环标定升级 `try_unstuck_recovery`（手机 → 友呼 → 星空好友 → 互动 → 拜访星球 → 离友呼安全跳过 → 顶栏暖棕木门回家 + 确认 → 实证返航本岛码头 → 压全俯视角 → 北出码头 → 东向充裕缓冲且遇阻自适应西向 → `+180°` 视觉锁海推进/360° 环扫至海岸线 → 背离码头侧转 `90°` 交棒巡海），彻底移除海钓与海岸赶海使用手机设置菜单「脱离卡死」按钮的逻辑与冗余配置项（历史配置残留 `enable_menu_unstuck` 保持静默兼容不报错）。
- **模板无损优化、实机替换与移动端低体力双 Bug 修复**：新增纯数学无损优化器 `scripts/optimize_templates.py`（严格对齐 `png_loader.cpp` 解码契约，100 张 720P/1080P 模板零像素误差），原地替换 7 张高频占位模板为实机原生版；修复移动端饥饿橙色 `0` 像素上限（`135 → 190`）与 6 处低体力提示条 ROI 偏高 `25px` 导致的漏检；同步完成 Astra 梯队 A 速赢（恢复直道智能疾跑、20:9 宽屏海鱼初筛、调度升序、后台校准禁回退主屏、断联触控清理上报）与 5 项 Android `medium` 稳定性修复（`ScheduleStrategyStore`、`LogExportService`、`AutoOpsGuardHook`、`WallpaperStore`、`OkHttpUpdateDownloader`）。

### 🔧 CI 与工程安全加固

- **发布签名与脚本安全收口**：`release.yml` 彻底封堵临时 `ephemeral` 签名流入正式 Release 与 Mirror酱，`_build-and-check.yml` 强制 `apksigner` 验签并补全 `:build-logic:convention:test` 与 `:core:testDebugUnitTest`；清理开发脚本硬编码令牌与个人路径、`setup_maa_framework.py` 增补 SHA-256 原子切换、`build-agent.ps1` 引入 `agent-dist/.variant-manifest.json` 变体隔离防 Debug/Release 混装，统一递增 `PETIT_ABI_LAYOUT_REV=2026121501` 并同步双 ABI `libpetit_agent.so`。

## [0.3.7-beta.1] - 2026-12-15

> 本预览版在 `v0.3.5` 基础上整合官方硬件基线与 CPU 主频体检、版本驱动 CI 发版、游戏内断线自动重连、海岸无鱼获自动停机与中断归因、4 类 `480×288` 内陆分割模型升级及按需在线兑换码同步；PI V2 资源包扩展至 **30 项任务 · 6 大分组 · 8 套一键预设 · 187 项选项**。

### ✨ 新功能

- **结合《星布谷地》官方标准与 CPU 主频的四档配置体检**：`CpuTopologyProbe` 新增只读 CPU 最高主频、高频核心数与频簇探测（API 31+ 参考展示 SoC），`DeviceConfigEvaluator` 对齐官方最低 6 GB / 推荐 8 GB 内存 carveout 基线与四档主频门槛（`<1.6 GHz` 阻断、`1.6–2.2 GHz` 警告、`>=2.2 GHz` 推荐、`>=8 核 && >=2.8 GHz` 或 `>=12 线程 && >=2.3 GHz` 最优，SELinux 无法读频时绝不误报风险并封顶推荐）；设置页体检弹窗扩充为 8 项实测明细并新增官方基线对照卡。
- **游戏内网络断线自动重连守卫（`NetworkReconnectGuard`）**：在日常、巡海、鱼塘、定点钓鱼与赶海任务外层边界挂载纯离线移动端动态 ROI 断线识别与安全重连（10 分钟最多 3 次滑窗限流、90s 入服超时、退回标题页自动重登与 2 帧回主世界校验）；对人工登录/验证码/扫码/异地顶号、支付充值与纯退出弹窗执行无条件前置零点击硬阻断，命中风险词即时触发 `@@PETIT:RISK@@` 熔断并保留 `network_fatal` 中断归因。
- **海岸巡逻「无鱼获自动停止」+ `VisitUnstuck` 联动与中断落账**：新增 `CoastalFish_NoCatchStopMin`（默认 `5` 分钟，可选 `0/3/5/8/10/15`），精准剔除暂停、过场加载、脱卡与重连耗时，仅确认上鱼时重置计时与恢复复位额度；开局寻岸失败、巡逻丢海与无鱼获超时共享 1 次拜访回家复位机会，无额度时安全收竿并记录 `no_catch_timeout` / `coast_search_failed` / `network_fatal` 至 `FishingStatsStore`（向后兼容旧账本）。
- **内陆 `inland_seg` 升级 4 类 `480×288` v6 + 静态 INT8 量化与鱼塘/砍树升级**：升级 `inland_seg.onnx` 至 4 类 `480×288`（新增 `tilled_soil` 耕地通道引导白线并同步生成 99.59% 像素一致率的静态 QDQ `inland_seg_int8.onnx`），同步更新三副本 `THIRD_PARTY_NOTICES.md`；鱼塘新增自下而上鱼影优先排序、`DEAD_END=3` 与拐弯脱线重获、3 帧模糊月卡/季卡遮挡纯触控恢复及可选直道疾跑（`PondFish_EnableSprint`，默认关闭，严格先推满左摇杆再副指点按疾跑）；白线砍树新增 `TreeChopping_LineDetector`（默认 `cv`，可选 `ai` 复用 4 类白线并支持缺模型回退）。
- **按需在线兑换码同步与哈希分 UID 记忆**：新增设置页与 `PetitRedeemCodes` 入口「在线兑换码」管理弹窗（`RedeemCodeSyncRepository`，严格零后台静默联网，仅手动点击或显式开启运行前同步拉取，支持 UTC+8 `expires_at` 过期过滤与本地离线回退），运行期将右下角 UID 即时经 `SHA-256` 截断为 `acct_<16hex>` 桶自动跟随并跳过已兑码（零明文 UID 落盘/入日志，且不进入便携导出白名单）；同步补齐电话面板空白加载期防误关等待。
- **钓鱼目标品质开放「金鱼优先（`gold_priority`）」**：打通 C++ 枚举校验与 `interface.json` 配置（覆盖定点、海钓与鱼塘任务），全部 5 大钓鱼任务默认抛竿策略继续保持 `v034_classic`。

### 🚀 优化与修复

- **日常领奖、遮挡弹窗与鱼典修复**：修复 `FishRarityCatalog` 中 `"金黄突额隆头鱼"` 命中 `EXTRA_FISH_NAMES` 短路未归一至金鱼表的问题；修复万象收藏 `PetitClaimEncyclopedia` 固定左上角 `header_roi` 导致滚动 2 步停滞的问题并补齐新增记录跳过、双列卡片与大礼盒扫描；修复 `PetitClaimBazaarDaily` 不在星空街市时直接失败的问题（改为先自动寻路交互传送街市）；补齐 `"季卡每日赠礼"` 与唯一候选安全 `"点击空白处关闭"` 遮挡恢复。

### 🔧 CI 与发版机制

- **版本驱动 CI 发版（彻底取消 `preview` 拼接与普通提交自动发版）**：重构 `.github/workflows/ci.yml`（`CI (Version Release)`）与 `scripts/ci_preview_version.py` 并移除 `nightly-preview.yml`；普通代码/文档提交推送 `main` 不再触发编译或发版，仅当 `resource/manifest.json` 与 `resource/interface.json` 的 `version` 一致且更新为全新 SemVer 版本号时，才自动构建三架构 APK 与双资源包并直接按 `v<version>` 命名发布（含预发布后缀自动标为 Pre-release，无后缀自动标为正式版）。

## [0.3.5] - 2026-12-14

> 正式整合 `v0.3.5-beta.1` / `v0.3.5-beta.2` 以来全部钓鱼视觉、模型双精度、路线任务、推理管控、诊断隐私与多渠道能力；PI V2 资源包扩展至 **30 项任务 · 6 大分组 · 8 套一键预设 · 184 项选项 · 10 份 Pipeline JSON · 30 个 C++ 自定义动作 · 8 项离线 `--probe` · 62 个 MCP 工具 + 6 个只读资源**。

### ✨ 新功能

- **多服包名全局选择（官服 / B 服 / 国际服 / 自定义）**：新增全局选项 `Game_ClientServer`（`GameServerPackageResolver` 单一事实源），支持 `official`（`com.miHoYo.Planet`）、`bilibili`（`com.miHoYo.Planet.bilibili`）、`global`（`com.HoYoverse.Planet`）与 `custom`（`Game_CustomPackage`），自动联动启动/停止游戏及岛屿/蓝图相关任务（单任务仍可独立覆盖）。
- **7 套视觉模型全量内置 + 全套静态 INT8 QDQ 双精度变体（共 14 份非 OCR `.onnx`）**：彻底移除旧 `fish_n_640.onnx`，全量打包 `fish_det`（v6 FP32 `12,706,988 B`）、`coastal_seg`（`@3754c25`）、`reticle_cls`（`@a326d64`）、`inland_seg`、`beach_seg`、`beachcombing_det`、`beachcombing_det_crop` 以及全部 7 项静态 QDQ U8S8 INT8 量化变体（`*_int8.onnx`），配套统一量化脚本 `scripts/quantize_onnx_models.py`、兼容目录回退解析及 `--probe inspect_coastal_ai` 7 模型全量诊断。
- **内陆 `inland_seg` 白线鱼塘钓鱼集成**：为 `PetitInlandLakeFishing`（`task_pond.cpp` / `line_route.cpp` / `water_fish_vision.cpp`）集成 `inland_seg`（FP32/INT8）3 类内陆水域与白线语义分割（白线严禁开运算、仅水域做 `3×3` 椭圆开运算），结合 7 种路面材质提升内陆鱼塘沿线巡航与水域判定稳定性。
- **默认启用 `beach_seg` 四步安全双模协同与浅滩导航隔离**：海岸分割默认开启 `beach_seg` 与 `coastal_seg` 四步安全双模协同（Step 1 木码头与 HUD 盲区擦除、Step 2a 真绿草/夜星草防内陆草坡误报、Step 3 夕阳反光海面双模互证、Step 2b/4 浅滩拓扑过滤与沙滩愈合），并严格将可涉水浅滩隔离出导航深海墙 `ocean.mask_small`（独立写入 `beach_shoal_mask_small` 并并入 `tidal_mask_small`）。
- **15 类赶海检测双模型（`beachcombing_det` + `beachcombing_det_crop`）**：新增 `beach_vision.{hpp,cpp}` 接入 15 类全图赶海检测与 `512×512` 远距螯龙虾裁窗二次复核，内置分层置信度门控、干沙滩装饰贝壳抑制、`{6, 9}` 举钳警戒有界停等守卫（上限 `4.5s` + `3.0s` 冷却绕离）与 class 14 `reef_rock` `4px` 深海掩膜擦除；缺模型时无缝回退既有 LAB 显著度检测。
- **设置页 7 模型折叠列式精度切换与 `<=50%` 真实 CPU 核数硬上限**：新增 `CpuTopologyProbe`（解析 `/sys/devices/system/cpu/{possible,present,cpu[0-9]+}` 屏蔽大小核在线抖动）与 C++ `compute_ort_hard_cap`，双端强制 ORT 线程上限 `max(1, (realCores * 50) / 100)`（上限为 1 核时锁定低占串行保护）；「分模型精度」升级为默认折叠的响应式列式模型卡列表（覆盖全部 7 个受管模型，按内置与 `overrides/` 实际变体动态切换 `FP32` / `INT8` 精度，且不进入便携导出白名单）。
- **四档本机配置实时检测、启动前风险拦截与 MAA 左边栏公告弹窗**：新增纯 Kotlin 四档评估引擎 `DeviceConfigEvaluator`（严格优先级 `UNUSABLE > MAY_HAVE_ISSUES > OPTIMAL > RECOMMENDED`）与 `AndroidDeviceHardwareProbe`，在设置页「性能与温控守卫」新增「检查本机配置」入口与详情弹窗（展示 7 项实测指标、完整四档标准与一键恢复启动提醒）；手动启动任务命中风险档位时在主界面弹窗或悬浮窗内嵌遮罩卡提醒（支持不入导出白名单的「永不提示」，定时任务与 MCP 天然豁免）；同步将 `MaaAnnouncementDialog` 改造为 MAA 同款左侧竖向导航栏与圆角强调条样式。
- **4 套统一抛竿策略与 196 点标定抛竿扇区（Issue `#712`）**：全量 5 种钓鱼任务统一支持 4 套抛竿策略——`v034_classic`（默认 0.3.4 经典算法）、`mobile_refined`（严格鱼心护栏与双次收心）、`center_recheck`（松手前全帧复核微调）与 `flick_cast`（甩枪直达）；引入 196 点真机标定常量（摇杆圆心 `(1132, 526)@720P`、`R_max=120 px`、Anti-Windup `114 px`、`>=260ms` 静止门槛避开 Unity 250ms 误转镜、身体锁定扇区 `[173, 510] px × [±55°]`、按竿前身体预对准 `|Δθ| <= 45°`、`t=0.30s` 红球像素早停与 DPI 逆增益 `K_inv`）。
- **恒定像素速度转镜与 DPI 补偿（Issue `#10`）**：离散开环转镜硬封顶 `<= 650 px/s` 避开 Fling Boost 拐点（`720P` 巡航 `540 px720/s`、`1080P` 巡航 `420 px720/s` / 物理 `630 px/s`），统一在线标定与 DPI 补偿斜率优先级（`720P@240dpi: 0.215 deg/px720`、`1080P@280dpi: 0.264 deg/px720`）。
- **白线砍树 `#427`、标定铺路 `#470` 与独立鱼塘沿线钓鱼 `#473`**：新增第 30 项任务 `PetitInlandLakeFishing`（第 8 预设 `InlandLakeFishing`，支持 7 种路面材质 `white_line` / `urban_asphalt` / `retro_street` / `square_stone` / `fan_stone` / `multi_road` / `custom` 与浮漂落水确认、有界回线）；`PetitAutoWoodcutting` 升级为白线引导砍树（`Wood_SpeciesMode` 5 档、低纹理光流兜底，同时保留全景缓存能力）；新增第 8 预设 `CoastalPatrolAcceptance`（独立纯海岸巡逻验收，恢复 `CoastalFishing` 预设 `PatrolOnly=off` 正常钓鱼）。
- **相机相位对齐静态红度背景差分（Issue `#482`）与焕彩渔获截图**：新增 `ReelBackgroundModel`（1/4 降采样 Hann 相位对齐 + `>=0.30s` 最小红度扣除栈桥/红灯柱/粉沙滩静态干扰）；4 项主要钓鱼任务新增独立开关的焕彩渔获自动截图（支持自定义目录路径安全校验与默认开启的右下角 UID 涂黑）。
- **海钓 3 档跑步模式与友邻 NPC 对话扩展至 150 轮/无限**：`CoastalFish_ContinuousSprint` 支持 `smart`（默认智能疾跑）/ `always` / `off`；`NpcChat_Rounds` 扩展为 8 档（`1` / `5` / `10` / `20` / `50` / `100` / `150` / `infinite` 手动停止），加固重新锁定等待与对话胶囊状态机。
- **星球蓝图包管理与离线预演（`PetitPlanetBlueprintBuild`，实验性只读）**：新增 `BlueprintPackManagerSheet`、`BlueprintDiffService`、8 个 MCP 蓝图工具与 `petitmeow://blueprints/active` 资源，支持蓝图包导入/管理、三方差异对比、KEEP 保护区校验与零触控 `dry_run` 拓扑分批预演；实机自动施工（`verified_batch`）当前处于 B1/B3 标定门禁只读拦截状态（`zero_touch_guaranteed`）。
- **S0.5 统一 6 件脱敏诊断包与 6 类涂黑诊断抓图包**：新增 `export_diagnostic_bundle` MCP 工具与一键脱敏导出（即使任务未启动 `executionId == null` 也可导出 `manifest.json`、`summary.txt`、`events.jsonl`、`progress.json`、`display.json`、`config.redacted.json`）；双重默认关闭遥测二次截图开关整合 6 类运行期诊断抓图 ZIP 包（`.staging/` 先涂黑右下角 UID 再原子落盘，支持查看样本数/大小、一键导出与清空）。
- **前台/主屏模式解锁、虚拟屏迁移与 P0/P1 预览稳帧架构**：支持前台主屏与 `720P` / `1080P` 后台虚拟屏切换迁移；新增默认关闭（`PreviewMode::kPassthroughOff`）的 P0 逐帧观测与纯 C++17 P1 `RealFramePacer` 稳帧架构（触控抢占、去重、Epoch 隔离、惰性 BGR24）及离线 `scripts/preview_quality_validator.py` 校验器。
- **按键校准面板重构与动态贡献者列表**：校准界面升级竖向滚动面板、槽位重置与图标/叠层大小预览；「关于」页接入动态双仓贡献者头像列表（支持离线内置快照回退）。
- **MCP 能力与离线探针扩展**：MCP 服务扩充至 **62 个工具（19 `READ_ONLY` / 19 `CONFIG_WRITE` / 24 `VIRTUAL_DISPLAY_CONTROL`）+ 6 个只读资源**（新增 `export_diagnostic_bundle`、`inspect_resources`、`manage_resources` 与 8 个蓝图工具）；`libpetit_agent.so --probe` 扩充至 **8 项**（新增 `inspect_coastal_ai`）。

### 🚀 优化与修复

- **1080P 物理短边 `PETIT_DISPLAY_SHORT_SIDE` DPI 修复**：通过 `PetitAgentEnv` 透传前台与虚拟屏真实物理短边像素 `PETIT_DISPLAY_SHORT_SIDE` 至 C++ `VirtualJoystick` 与 `cast_strategy`，修复框架 720P 截帧下 1080P 高分设备 DPI 补偿灵敏度与转镜/抛竿速度上限按截帧高度误算的问题。
- **钓后保持持竿不再反复开工具栏**：修复海钓全 4 套抛竿策略在每次钓鱼尝试结束后主动打开工具栏收竿的问题（已持钓竿可直接巡海移动），同步修正收线兜底最新帧传入。
- **温控与风控保护现状同步**：`:core` 的 `ThermalGuardPolicy`（`42°C` 触发 3× 降载抽帧、`45°C` 暂停冷却、迟滞恢复 `41.5°C` / `40.5°C`）与 `RiskPopupCircuitBreaker`（`@@PETIT:RISK@@` 异地顶号/人机验证码/账号风险立即停机熔断）及设置页温控开关（默认开启）均为当前生效保护机制。
- **海岸巡逻、栈桥绕行与运行可靠性加固**：持续优化木码头包络冷却与急刹、黎明/黄昏粉沙与潮滩误判过滤、巨石死锁脱困、单调时钟帧等待、执行 ID 绑定停机确认、无障碍独立运行态隔离、前台服务停止限时保障、地图切换回滚守护、配置解析错误回滚、宽屏黑边过滤与启动协议弹窗防误点；优化任务页布局（精简冗余顶栏）。
- **NDK 29 双 ABI 16KB 页对齐与构建增强**：支持 `arm64-v8a` 与 `x86_64` 双 ABI，完整保留 16KB（`0x4000`）ELF `PT_LOAD` 页对齐校验，修复 `:core` R8 序列化保留规则。

### 🔧 CI 与文档

- **双语 README 贡献者自动同步 CI**：升级 `scripts/sync_contributors.py` 与 `.github/workflows/sync-contributors.yml`（每日 `19:30 UTC` + `main` 非 bot 推送 + 手动触发），自动合并本仓与上游源版贡献者（过滤机器人，0-diff 幂等）并同步更新 `contributors.json`、`CONTRIBUTORS.md`、`README.md` 与 `README.en.md`。
- **Release 分类更新说明与文档全面同步**：`release.yml` 支持按提交信息自动生成分类更新说明；全面更新中英双语 `README`、`BUILDING`、`CHANGELOG`、架构文档、用户手册、MCP 指南、CI 说明、资产导航索引、Setup Skill 与三副本 `THIRD_PARTY_NOTICES.md`。

## [0.3.5-beta.2] - 2026-12-13

- 新增全局多服包名选择（官服 / B 服 / 国际服 / 自定义）与跨端配置语义哈希统一；
- 升级 `fish_det` / `coastal_seg` 模型，重构按键校准面板（竖滑、重置与图标/叠层预览），精简任务页顶栏；
- 接入「关于」页动态贡献者头像列表与 `sync-contributors.yml` 同步工作流，优化栈桥对称绕行与疾跑摇杆恢复。

## [0.3.5-beta.1] - 2026-12-13

- 实装 S0.5 统一 6 件脱敏诊断包与 `export_diagnostic_bundle` MCP 工具；
- 新增海钓持续疾跑选项与视觉巡逻闭环、MCP 显示 ID / 手动预设持久化与退出清理、特权目录授权防崩与日志 UUID 脱敏。

## [0.3.4] - 2026-12-11

### ✨ 新功能与改进

- (平面最大放大建图与规整方框对齐) 新增 `flat_grid` 最大放大逐格拼接与 BPP 208x144 地形融合，海洋感知平滑外推彻底消除左侧黑边锯齿、45° 深海拼缝与左下角沙滩外推错位；新增 `frame_pano_to_grid_box` 使全景图与 208x144 网格 1:1 规整对齐，并精简建图配置（移除扫图网格尺寸与自动标定步速）。
- (缓存地图优先寻路与赶海校准) 修复最大放大平面图（`flat_max_zoom`）在 `NavSession::try_attach` 误缩至最小档的问题，启用缓存地图且数据就绪时优先使用缓存地图进行海岸寻路与赶海周期校准/A* 归岸。
- (二级脱离卡死，Issue #7) 为海岸巡逻海钓与定时自动赶海新增两级脱卡选项（一级默认开：游戏菜单脱离卡死+开图重定位；二级默认关：可选星空码或离线好友拜访后回家，内置 90s 冷却与最多 2 次上限）。

## [0.3.2] - 2026-12-09

### 🐛 Bug 修复与优化

- (根治浅滩不可钓滞留与红圈死循环) 全链路分离纯深海与赶海浅滩分割结果，杜绝海岸巡海卡死在不可抛竿浅滩：
  - **纯深海掩膜双路径隔离**：在 ONNX 与经典回退两条路径均独立保留原始深海掩膜 `raw_deep_mask_small` 与 `raw_deep_ocean_ratio`，不再让 Branch 7b 青绿赶海浅滩回退污染鱼影水域门控、涉水拉回与浅滩脱困计数；同步收紧 ONNX 鱼影水域容差至 `6px`，彻底杜绝把浅滩海草/暗斑当成鱼影。
  - **平视扫海与地图返海深海到位校验**：浅滩脱困直行开启纯深海早停（`require_deep_ocean_stop=true`），平视扫海与 `SurfAwareOceanCheck::arrived_at_coast()` / Tier-2 校验均要求纯深海占比达标并排除纯天空帧，避免在浅滩原地 0.1s 假锁跳过地图返海。
  - **持续红圈与「离水面近一点/无法钓鱼」快退**：新增 `AimCastStatus::CastRejected` / `FishAttemptResult::CastRejected`，瞄准与等咬钩复用既有节流 OCR 识别拒抛提示并对持续红圈（`>=10 帧 && >=1.2s`）立即中止，海钓连续 2 次浅滩拒抛自动触发无冷却地图返海或掉头驶离，定点钓鱼命中拒抛直接 `RejectCastSpot` 安全停机；同时前置 `14s` 浅滩滞留计时并在涉水失线时自动向内陆退回干滩重算航向。
- (CI 静态门禁修复) 统一 `fishing_stats_month_label` 英文占位符为 `%1$d-%2$d`，并在 `scripts/check_i18n_strings.py` 豁免纯游戏内 OCR 鱼种词典文件 `FishRarityCatalog.kt`，修复正式版 `Tag Release` 流水线校验报错。

## [0.3.1] - 2026-12-09

### ✨ 新功能

- (本地钓鱼统计账本与可视化页面) 新增跨进程持久化钓鱼统计（`ledger.json` + `.bak` 原子回滚写守卫，按设备本地 `06:00` 日切并归入当次开局日），首页「今日渔获」摘要卡片、设置页「钓鱼统计」完整报表页（总览、历史趋势、鱼种排行榜与单日/清空管理），并在 C++ Agent 端通过 `@@PETIT:METRIC@@` 实时上报模式、抛竿、上鱼、脱钩、鱼种与稀有度（完整兼容简体与繁体中文鱼种名解析）。
- (对齐上游 `MaaPetit v0.2.1`–`v0.2.2` 全量钓鱼与海岸 AI 能力) 完整接入并移动端适配 `coastal_seg.onnx`、`fish_det.onnx`、`reticle_cls.onnx` 轻量 FP16 ONNX 推理套件与纯 C++20 `OrtSession`：
  - **海岸巡海纯视觉+ONNX 接管、近距立体巨石掉头与丢海地图返海**：抵达海边后切回 2D 距离场等高线巡海 + 4-DOF 陆地地标里程计；新增 `detect_close_3d_boulder_block` 前方大面积近距离立体巨石/岩崖检测（7 重护栏严排暖色沙滩、亮白雪地、低矮小礁石与左右可通行空隙，结合视觉停滞 >=2.6s 自动 S-curve 优雅掉头）；周围视野彻底找不到海时自动切入 3 级地图寻路（含预留 35% 超时配额的 M 图 360° 外海方位兜底）直返海岸，不再原地瞎转。
  - **「络米足迹」常驻+每日快捷领奖与自定义停止条件**：新增 0-OCR `ClaimVision::find_footprints_yellow_cards` 亮金黄成就卡片定位与右下角礼包一键跳转循环（点击礼包跳转 → 精准点黄卡 → 确认角标熄灭，同步清理常驻与每日领奖，杜绝盲滑与顶栏死循环）；完整移植自定义目标条数/最长时长停机、断线/脱钩防误计护栏与任务左栏自动取消追踪（配置项扩展至 142 项）。
  - **正式接入 Mirror酱（`PetitMeow`）加速更新源**：在 `petitmeow.pi-profile.yaml`、`resource/interface.json`、官网与 README 全量启用 `mirrorchyan_rid = PetitMeow` 高速镜像分发，同步刷新应用与文档蜡笔风「雀可」图标及主题样式折叠抽屉。

### 🚀 优化与修复

- (瞄准对心锁鱼与单调轨迹追踪) 升级 `aim_and_cast_reticle_guarded`：实时鱼影位置同步前置到 `Hit` 判定之前，采用 1.35× 透视加权椭圆距离要求浮标压向鱼身中心再松手（擦边亮圈先柔和微调居中，并记忆近距最佳亮圈位防微调脱靶），修复 `FishTrajectoryTracker` 在遮挡漏检期间因速度衰减导致的预测鱼位倒拉回退问题，同时封顶遮挡豁免窗口并确保非严格模式下触限仍安全取消。
- (白描边手游鱼影召回与稳态红线收竿) 在 `water_fish_vision.cpp` 提前执行外环 8 点水域支持校验以救回手游青白描边造成的内部掩膜空洞真鱼影；收竿红线检测采用 2 帧静态背景红抑制与 155ms 稳态放线节拍；全量 5 种钓鱼模式统一升级为 **主按钮外圈金环毫秒级短路（扩展呼吸半径 `{65,72,78,86}` 与暗光容限）+ HSV 门控精搜**，实机等咬钩恢复至 ~14 FPS。
- (浅滩平视脱困与移除热控模块) 新增极浅白浪滩平视脱困与闭环 `center_camera_on_fish` 转屏居中对鱼；按用户要求彻底移除所有电池温度监控、热控降频/暂停逻辑及相关设置与遥测字段；加固 `TouchGuard` 抬起失败触点状态保留与 `release.yml` 正式版标签校验；离线单测扩充至 140+ 项、视觉金标基准 101/101（`0 FP`）全绿。

## [0.3.0] - 2026-12-08

### ✨ 新功能

- (统一寻路架构全面升级、自动寻海与友邻聊天全特性) 完整移植并移动端适配 `pr/woodcutting-minimap` 全部 9 轮实机调教算法与上游 `MaaPetit v0.2.0` / PR `#33` 核心特性，将全部 9 项导航相关任务统一规整至 `petit::nav::NavSession`（`Woodcutting` / `CoastalFishing` / `RiverFishing` / `BazaarFishing` / `CoastalPickup` / `BugCatch` / `TongsCatch` / `NpcChat` / `AutoNavigate` / `NavigateToCoast`）：
  - **球面全景建图与地形升级**：四边见海自适应扫图（最高 `12×8`，暗角深海与角落重试）、球面+针孔解析逆投影 LUT、同态高通去暗角、3-DOF 多父节点图 + Huber SE(2) IRLS 闭环平差、6-DOF 仿射海礁精配、紧包围盒 Voronoi 窄缝去条纹融合、折叠/退化缓存与更新失配拒写守卫；升级展平果树找回、青顶屋保真、4 向悬崖/深海/测地线瀑布栅格、危险边软绕行缓冲（`>=2.2`/`>=4.5`）与平地标定走廊搜索。
  - **全屏零盲区定位、多速度标定、夜间砍树与自动寻海**：全屏 3 级定位器 + 4 向离屏箭头环（修 `by=81` 顶边与 `x<54` 左下盲区，实机圆角箭头最小外接三角形 + 对称离群边比规则）、统一视口→全景高通配准映射、VO 空间分桶防浮标假卡与防雪地假停滞、非正前移动航向护栏、多速度平地标定、未知朝向校准、暗夜 3D 树干检测与单挥试探砍树；新增 `NavSession::navigate_to_coast` / `PetitAutoNavigate(target_type="coast")`（实机已见海直出 → 缓存岛外海 A* 直达 → 无缓存 M 图 360° 外海方位兜底）并在「一键海钓」/「赶海」开局默认启用 `auto_nav_to_coast`。
  - **上游 `v0.2.0` 巡海钓鱼与 PR `#33` 友邻聊天**：移植纯 C++20 精确 L2 EDT 2D 距离场等高线纯追踪（`shore_mode="contour_2d"` 默认）、半岛对岸海忽略、脚前水走廊凹湾门控、旋转感知弧线进度、远海地平线返海、绕障中止海向回退、`SmoothTurnServo` `0.48s` 后退掉头、日落 `13×13` Top-Hat 红圈、`#52` 空闲防吞食预检、`#53` 抛竿缺体力收竿补食重锁、做菜蓝品放行 + `(590,660)` 安全点击与 `【焕彩】` 识别；补齐 `PetitNpcChat` 17 位友邻预设、4 对双向异体字别名、手机端 M 图自动选人点追踪、非目标名牌 1 次退出拒接、`2×` 硬超时 + 取消弹窗 3 次熔断、免输入偏好规则与暗色胶囊兜底。
  - **Android 小地图全景缓存自动失效与配置同步**：新增 `PanoCacheTracker` 与 `loadLatestActiveMinimapState` 水位线防劫持机制，重扫/切岛后自动热替换 `IslandMapViewModel` 与 `FloatingMinimapController` 全景底图与格网；`interface.json` 扩展至 136 项选项并对齐 9 项任务区域标签。
- (岛屿建图与自动砍树摇果 · M2) 扩展 MAA PI V2 资源包至 **28 项任务、6 大分组（新增 `mapping` 地图与采集）、6 套一键预设（新增 `AutoWoodcutting` 自动砍树摇果）、120 个选项、27 个 C++ 自定义动作与 9 份 Pipeline JSON（新增 `nav_map.json`）**：
  - `PetitIslandMapInit`：最小缩放 `3×3`–`4×4` 蛇形拖扫、`H_rect` 梯形矫正拼接、岛屿指纹识别与安全射线步速自标定（Shizuku/Root 自动双指捏合，无障碍提示手动缩放）。
  - `PetitIslandMapUpdate`：刚体配准重采样至上一版全景帧，摇空果树 `<=0.45` 格防退化，100% 保留 `user_overrides.json`。
  - `PetitAutoWoodcutting`：读取 `IslandPanoramaCache` 与 `user_overrides.json`（支持白名单 `include_zones`「仅砍框选区域」与 `revision` 实时热重载），结合 `PoseEstimator2D`、连通分量 2-opt TSP + 加权 A* 与 `06:00` UTC+8 日切完成摇果/砍树与地面掉落物清扫。
- (双模小地图与四角自校准 · M3) 新增应用内 Compose 交互地图编辑器（`IslandMapEditorScreen` + `TasksScreen` 紧凑 `LiveMinimapCard`：点按排除/恢复/强选、长按改类、拖拽白名单 `include_zones` 与黑名单 `exclude_zones`、新增节点、禁行刷、30 步撤销、重置误报、SAF `.zip` 导出/导入与原子 `revision++` 热重载）；新增 `Display #0` 虚拟屏 **FloatingX** 透明悬浮小地图（硬守卫 `(shizuku|root) && activeVirtualDisplayId > 0`，无障碍模式进程级自动收起，支持穿透运行 ↔ 快捷编辑）；校准模式新增单帧 **四角自动校准**（`AutoCornerCalibrator`）。
- (任务界面与调试截图检视器) 任务页新增分类 `FilterChip` 栏、搜索框与可折叠分组（筛选态禁用拖拽重排）、详情徽章与地图编辑器快捷入口；新增 `@@PETIT:METRIC@@` 实时指标条（FPS `cur/P50/P95`、电池温度与热控档位、步数、目标数、匹配分）；新增本地 `debug/runs/<run_id>/report.json`（保留近 30 次，随诊断 ZIP 导出）与 `RunDiagnosticsSheet`（指标、错误与上下文提示、脱敏复制及双指缩放 UID 遮黑截图画廊）。
- (双重 Opt-In 遥测隐私) 升级诊断上报为双重默认关闭（`telemetryEnabled` 与二次 `telemetryAttachScreenshots` 均默认 `false`，配有各自独立知情同意弹窗）：主开关仅在失败上报中附加本地脱敏 `run_metrics`（默认零截图）；仅当显式开启二次截图开关后，单次失败才会附加至多 1 张经 `UidMasker.maskBottomRightUid` 遮黑右下角 UID 的 JPEG（`<= 250 KiB`，`masked_error_snapshot.jpg`，`isSendDefaultPii=false`、`isAttachViewHierarchy=false`）。
- (MCP 与 `--probe` 扩展) MCP 服务扩展至 **51 个工具 + 5 个只读资源**（`READ_ONLY` `14`：新增 `list_cached_islands`、`get_island_map_summary`；`CONFIG_WRITE` `14`：新增 `set_map_overrides`；`VIRTUAL_DISPLAY_CONTROL` `23`）；`libpetit_agent.so --probe` 扩展至 **7 项操作**（新增 `nav_detect`）。

### 🚀 优化

- (鱼影检测模型瘦身) 正式采纳 `fp16-weights` 量化版 `fish_n_640.onnx`（`9.34 MiB -> 4.75 MiB`，APK 净减约 `3.88 MiB`，20 帧真机海钓实测 `mean_iou=0.9995`、`18/18` 召回零误框、CPU `p50=28.7 ms`，兼容全量 ARMv8 设备），同步更新 `manifest.json`、`THIRD_PARTY_NOTICES.md` 三副本与双语构建清单校验值。
- (全应用大厂风 UI 样式选择与 Debug 日志控制台) 扩展 `ThemeStyle` 为 **5 套可即时切换的全应用样式**（原生星布 `DEFAULT`、飞书简约 `SEMI_DESIGN`、苹果风极简液态 `APPLE_HIG`、谷歌风质感跃动 `MATERIAL_EXPRESSIVE`、控制台精密工坊 `LINEAR_STUDIO`），涵盖真实色阶/圆角/描边/阴影/按压弹簧/等宽数字 `tnum`、4 种底栏形态与设置页微缩实时预览选择器（`ThemeStylePicker`，完整适配亮/暗/纯黑 OLED 与横竖屏）；全面升级实时与历史 Debug 日志控制台（`RunLogFilter` + `LogConsoleBar`：级别/6 通道筛选、关键词与带步数预算防 ReDoS 正则搜索、折叠组错误上下跳转、舒适/紧凑/等宽终端密度、时钟/`+Δms`/累计时间切换、`debugMode` 缓冲扩容至 2000、`details_json` 格式化与单条/全量保留任务归属的脱敏文本/JSONL 复制，`LogExportService` 调试态附匿名 `diagnostics_index.json`）；同步修复 `train_petit_detector.py` opset 18 `fp16` 动态 `Resize`、`fp16-weights` 权重存储（实测省 `3.88 MiB`、`mean_iou=0.9995`）与旧 3 类 `[7, 8400]` 自动转置。
- (多类 ONNX 底座、金标基准与技术债清零 · M5 离线部分) 扩展 `fish_onnx` / `ort_fish_engine` 支持 9 类统一 YOLO 解码（`[1, N, 6]` / `[1, 4+C, N]` / `[1, N, 4+C]`，兼容旧 3 类 `fish_n_640.onnx` `0..2`）与 `MaaNeuralDetect` 多类参数/解析；在 `maa_agent_main.cpp` 接入 `PETIT_INFERENCE_EP`（`MaaResourceSetOption` `Auto/Cpu/Ncnn`）与 `petit_multi_n.onnx → fish_n_640.onnx` 自动回退；`task_nav_actions.cpp` 接入 `FallbackVoxelObjectDetector`（缺模型/异常/空输出自动回退经典检测器）；`inspect_water_vision` 新增匿名 `nn_models` 元数据；新增 `scripts/{petit_detector_classes.json,build_mobile_golden.py,train_petit_detector.py,test_m5_ml_scripts.py}`（UID 强制涂黑金标集生成、RTX 4060 训练/伪标注/FP16-INT8 量化与一致性校验、`70 MiB` 体积门禁，`.gitignore` 增加 `/.venv-ml/`）；同步清零 3 项 Kotlin 低优技术债（`TelemetryController` 注入 `ioDispatcher`、`IslandMapRepository.backupOverrides` 加锁原子写、`ReadOnlyDiagnostics` 双语路径修正与去重）。
- (既有任务导航统一迁移 · M4) 抽出共享 `petit::nav::NavSession`（`nav_session.{hpp,cpp}`，消除 `task_nav_actions.cpp` 305 行重复实现与巡逻重复辅助函数，含停止窗口 RAII 关图与零标定 `0.25°/px` 回退），将 `PetitCoastalFishing`、`PetitCoastalPickup`、`PetitAutoBugCatch`、`PetitNpcChat` 及 `run_auto_navigate_with_nav` 统一接入 `IslandPanoramaCache`、`PoseEstimator2D`、`include_zones`/`exclude_zones` 热重载与 `<=12 Hz` 实时 `minimap_state.json`（兼容 `BackendMode::Accessibility` 单指 260ms 步进、消除同行走同转镜头 `yaw` 重复累计、无缓存 100% 静默回退旧逻辑；`NpcChat`/`AutoNavigate` 原始目标名与自由输入 OCR 文本全量脱敏，改用 FNV-1a 进程内锚点键）。
- (视觉热路径 · M1) `image_match.cpp` 升级为精确整数 SAT + 零漂移方差 + ARMv8-A NEON + `2×` 金字塔；`ThermalPolicy` 提升至 `WaitBite=18 FPS`（降频 `9`）/ `Reel=26 FPS`（降频 `13`）；`WaitBite` 引入 `<2,000 px` 守门员快筛（宿主机 `0.0039 ms/frame`）+ 周期性安全精检；`Reel` 引入 `±96×±64` 动态追踪窗；`fish_n_640.onnx` 新增 HUD 摇杆/按键预遮罩与 `InferenceEp`（`auto/cpu/ncnn`）。

### 🐛 Bug 修复

- (沙滩采集物识别 · M1) 修复 `detect_beach_collectibles` 漏检问题（`66a_coral_near` `0 -> 3`，128 张非沙滩负样本保持 `0 FP`）。

### 📚 文档

- (CI 持久化签名) 为 `huanxin886/PetitMeow` 启用持久化 Release Keystore（`ANDROID_KEYSTORE_*` Secrets，RSA-4096），`v0.2.3-preview.20261207.562` 之后的官方预览版与正式版共用同一证书支持直接覆盖升级，并在双语文档公示公钥证书 SHA-256 指纹与一次性迁移说明（`pr-check.yml` 保持零 Secrets）。
- (v0.3 双语同步) 同步更新根目录 `README`、`CHANGELOG`、`BUILDING`、分类 `docs/{zh,en}/{user,dev}/`、`.github` 模板与 `ai/skills/petitmeow-setup/SKILL.md`，覆盖 M1–M3、28 任务 / 6 分组 / 6 预设 / 120 选项、MCP 51 工具、双模小地图、调试检视器与双重 opt-in 遥测说明。
- (双语文档) 参考 `architect9331/MaaPetit` 的视觉排版与章节结构，全面重写并补齐中英双语根目录文档（`README`、`CHANGELOG`、`BUILDING`）及 `docs/` 专项手册。
- (社区模板) 新增 `.github/ISSUE_TEMPLATE/`（Bug 反馈、功能建议、机型校准与模板补采、文档改进与 `config.yml`）与 `.github/PULL_REQUEST_TEMPLATE.md` 标准化中英双语预设模板。
- (资产校正) 同步文档中过期的 `bubble_quote` / `dialogue_text` 锚点 ROI 坐标，并将鱼影模型路径统一更正为 `resource/model/detect/fishing/fish_n_640.onnx`。

### 🔧 CI 与工程

- (离线视觉基准 · M1) 新增 `scripts/vision_benchmark.py`（`0 FP` 硬门禁）、`scripts/vision_benchmark.schema.json` 与 `scripts/test_vision_benchmark.py`，并纳入 CI Python 单元测试流水线。
- (目录规整) 将 6 个内部 Gradle 辅助子模块收拢至 `modules/`（`settings.gradle.kts` 保持原模块坐标不变），将 MCP stdio 代理脚本移入 `scripts/mcp/`，并将 `docs/` 分类整理为 `zh/{user,dev}` 与 `en/{user,dev}`（附 `docs/README.md` 双语总导航）；`THIRD_PARTY_NOTICES.md` 三副本同步修正 `resource/model/detect/fishing/fish_n_640.onnx` 路径。
- (历史整合) 整合为干净的单初始 GPG 签名提交（保留完整 `AGPL-3.0-only` 许可与上游署名），新增 `VERSION_CODE_OFFSET = 560` 防止 `versionCode` 与预览版号降级，并将 MCP 代理单测纳入 CI。
- (仓库清理) 归档本地调试样本目录 `samples/`、构建输出 `dist/` 以及已废弃的上游 `MaaFwApp` 模板文件。
- (忽略规则) 扩展 `.gitignore`，补充本地签名密钥与凭据文件、Gradle/NDK/CMake 构建产物、抓帧缓存与临时文件拦截规则。

## [0.2.3-preview.20261207.553] - 2026-12-07

### ✨ 新功能

- (本地 MCP 服务) 新增零第三方 HTTP 依赖、默认关闭的本地 Streamable HTTP（JSON-RPC 2.0）控制桥 `mcp/`（默认监听 `127.0.0.1:18421`，支持 opt-in 局域网），强制拒绝任意 `Origin`、校验 `Host` 白名单、禁用 HTTP 3xx 重定向，采用 256-bit 恒定时间 Bearer 令牌与独立 `specialUse` 前台服务；配套纯 Python 3 标准库 PC stdio 代理 `scripts/mcp/petitmeow_mcp_proxy.py` 与 `ai/skills/` 技能说明。（`e8b6a80`） @huanxin886
- (能力内核) 新增无协议业务能力层 `capability/`，统一暴露 **48 个工具**（`READ_ONLY` 12 / `CONFIG_WRITE` 13 / `VIRTUAL_DISPLAY_CONTROL` 23，三档热生效）与 **5 个只读资源**，提供 AIDL `94..104` 文件型截帧、`UidMasker` 右下角 UID 遮黑、20 份自动配置备份轮转、原子批量配置编辑、`OfflineOcrEngine`（MaaFramework PP-OCRv6）与 `AgentProbeBridge`。（`e8b6a80`） @huanxin886
- (BYOK AI 助手) 新增与 MCP **彻底解耦、默认关闭**的内置 BYOK AI 助手 `ai/`：使用 AndroidKeyStore `AES/GCM/NoPadding` 加密保存用户自有 API Key（排除出云备份与换机迁移）、禁用重定向、通过 `MaaFloatingNoticeDialog` 完成知情同意；支持 `PendingToolApproval` 人工确认对话、一键脱敏日志诊断、公告兑换码提取以及默认关闭的 UID 遮黑 VLM 慢通路兜底（硬拦截 CAPTCHA、付费与登出）。（`e8b6a80`） @huanxin886
- (离线视觉探针) 为 `libpetit_agent.so` 新增离线 `--probe` 命令行模式（6 项视觉探测操作，NDK 29 16KB 页对齐），便于无实机侵入下批量回归模板与分割算法。（`e8b6a80`） @huanxin886
- (结构化实时日志) 新增 stdout `@@PETIT:INFO|OK|WARN|ERR@@` 结构化日志通道并接入默认进度页，覆盖全部 24 个 C++ 自定义动作的中文实时进度、心跳、汇总、取消状态与计数器。（`072219e`） @huanxin886
- (自动拾取) 完成移动端自动拾取/采集：新增不透明炭棕胶囊检测器 + OCR 门控 + 扩展安全交互词表（含「采摘 / 摇树 / 挖掘」）。（`072219e`） @huanxin886
- (可选匿名诊断) 引入默认关闭（opt-in）的 `sentry-android-core` `8.58.0` 崩溃与失败诊断上报（兼容自建 GlitchTip），强制禁用 `auto-init`、零截图/零附件（`failure_attachments_sample_rate = 0.0`）、本地 PII 脱敏并配备知情同意弹窗。（`072219e`） @huanxin886

### 🚀 优化

- (原生手游模板) 在 `MaaFwVirtualDisplay`（`1280×720`）上系统采图，累计将 **17/37** 张模板替换为原生手游裁图：首批完成 14 张（含全部 `fishing/` 与 `nav/` 模板，C++ 探针 `112/112 PASS`），随后新增 3 张原生对话模板（`0/194 FP`），并同步 `camera_drag_center (660, 290)`、`jump_button (992, 411)`、`bubble_quote` 与 `dialogue_text` 等实机锚点。（`072219e`、`e8b6a80`） @huanxin886
- (自动钓鱼与防干扰) 移植弹性 HSV 连通域「友邻来电」检测器（`0/199 FP`）并在钓鱼/巡逻任务中接入 1.5s 节流自动挂断；收紧月卡推广遮罩弹窗拦截；新增单指浮漂瞄准摇杆与取消滑动、工具栏帧差防误触星湾图标、抛竿按钮金环咬钩兜底（`0/149 FP`）、0.42s 蓄力松手捕虫/钳子赶海与竞争边距校验、分段 `drag_camera`、摇杆遮罩及沙滩采集物转向。（`072219e`、`e8b6a80`） @huanxin886
- (界面交互) 将 `RunLogPanel` 底部停靠到 `TaskWorkspace`（支持全屏/分屏/折叠切换与底部折叠摘要栏），并在 `RunLogRows` 中将任务间尾部 `Info` 进度行归入下一张任务卡；将欢迎公告由底部弹窗改为居中悬浮 `MaaAnnouncementDialog`（1085/1085 i18n 键一致）。（`1591900`） @huanxin886
- (更新与合规) 应用内更新源默认指向 GitHub Releases（未配置 RID 时置灰不可选通道）；随包内嵌完整 `AGPL-3.0-only` `LICENSE` 与 `THIRD_PARTY_NOTICES.md`，支持原生 Compose `MaaFloatingNoticeDialog` 查阅；移除 `resource/interface.json` 欢迎语与任务描述中的 PC 键帽措辞。（`072219e`、`3db9737`） @huanxin886

### 🐛 Bug 修复

- (启动白屏误判) 修复 `image_match.cpp` `CCoeffNormed` 中 IEEE-754 float32 截断与积分图相消导致纯白（255）启动闪屏误得 `+1.0` 的缺陷：全 3 条路径补齐最小方差守卫，要求 `TemplateHudProbe::rod_match_score` 局部标准差 `>= 12`；加固 `PetitStartGame` 对健康忠告/加载文本/隐私协议/进服公告的拦截，仅在非白屏（中心标准差 `>= 18` 且已点击进入或耗时 `>= 8s`）时允许纯图标 HUD 兜底（C++ 单测 34/34 PASS）。（`1591900`） @huanxin886
- (日常任务适配) 适配手机端布局下的手机菜单入口、多尺度 UI 模板匹配与礼包码兑换流程，补齐 `test_v2_tasks.cpp` 与 `CoordMathTest.kt` 回归用例。（`9e34a9c`） @huanxin886
- (特权后端竞态) 修复 `ProcessServiceConnectorBackend.kt` 写入 `activeLaunch` 前即启动连接协程的竞态条件，改为惰性启动。（`7ed2cca`） @huanxin886
- (能力层与 AI 修复) 修复 `RoutingRunnerPort.start()` 状态同步竞态、`AiChatOrchestrator` 的 `tool_calls` 闭包与 `CancellationException` 传播问题，以及 C++ 路径反斜杠穿越校验与月卡推广弹窗误判。（`e8b6a80`） @huanxin886

### 📚 文档

- (资产与工作流文档) 新增 [docs/zh/dev/mobile-asset-and-nav-index.md](docs/zh/dev/mobile-asset-and-nav-index.md)（37 张模板资产索引与导航架构对比）、[docs/zh/dev/ci-workflows.md](docs/zh/dev/ci-workflows.md)（CI/CD 与审批门禁说明）与 [docs/zh/user/mcp-guide.md](docs/zh/user/mcp-guide.md)（48 工具 + 5 资源使用指南）。（`072219e`、`3db9737`、`e8b6a80`） @huanxin886

### 🔧 CI 与工程

- (完整 CI/CD 流水线) 新增 `_build-and-check.yml`（复用校验/编译/打包）、`ci.yml`（push 自动构建）、`pr-check.yml`（`environment: pr-approval` 人工审批门禁、零 Secrets）、`nightly-preview.yml`（每日 03:00 UTC+8 条件兜底预发布）、`release.yml`（正式 Tag 强签名发版）以及 `scripts/ci_preview_version.py` 及其单元测试。（`3db9737`） @huanxin886
- (推送自动预发布) `ci.yml` 在 `main` push 构建完成后零重复编译自动发布 GitHub Pre-release（幂等更新并写入 `<!-- petitmeow-commit: <sha> -->` 标记），`nightly-preview.yml` 自动跳过已发布提交。（`959a092`） @huanxin886
- (跨平台与换行符修复) 修复 `build-agent.ps1` / `build-resource-pack.ps1` 在 Linux `pwsh` 下的反斜杠路径、剥离 `build-agent.ps1` 既有 UTF-8 BOM 并加入跨平台 16KB（`0x4000`）ELF `PT_LOAD` 对齐校验；新增 `.gitattributes` 锁定 `keys.txt`、`data/*.json`、三份 `THIRD_PARTY_NOTICES.md`、`gradlew` 与 `*.sh` 为 LF，并在 `BuildSettings.kt` 中优先采纳 `-Pbuild.releaseAbi`；以 `PETIT_REPO_RESOURCE_DIR` 替换 C++ 单测中的硬编码 Windows 路径；CI 改用预装 Android `cmdline-tools`（替代 `setup-android@v3`）并固定 `sdkmanager` 包名为 `platforms;android-37.0` 与 `build-tools;36.1.0`。（`3db9737`、`614a5a8`、`a3c9507`、`355f250`、`15c28cc`） @huanxin886

## [0.2.0] - 2026-12-06

### ✨ 新功能

- (任务矩阵扩展) 将 MAA PI V2 资源包扩展至 **5 大分组、25 项任务、5 套一键预设、97 个选项**与 **51 个校准槽位**（18 点位 + 33 ROI，10 个校准分类 Chip，1081/1081 i18n 键一致）。（`f01a3ca`） @huanxin886
- (进服状态机) 升级 `PetitStartApp` → `PetitStartGame` 状态机：点击「开始游戏」与「进入游戏/点击进入」、支持热更新/重启自动重拉起、遇登录/短信验证弹窗安全暂停、关闭进服弹窗，连续 2 帧确认主世界 HUD 后方才成功。（`f01a3ca`） @huanxin886
- (C++20 Agent 全面扩展) 扩展至 24 个自定义动作（宿主机单测 33/33 PASS，`arm64-v8a` 16KB 页对齐）：
  - 多指 `VirtualJoystick`（`contact 0` 摇杆、`contact 1` 镜头拖动、`contact 2` 动作按键、RAII `TouchGuard` 与无障碍单指降级）。
  - 全套日常领奖（飞件箱、活动中心消费词拦截、络米足迹、万象收藏图鉴、星空街市日常、内置 11 个公测兑换码、友邻 NPC 对话）。
  - 海岸 / 河道 / 星空街市绕桥巡逻钓鱼、多光照水域与鱼影融合（解除 `B-G >= 12` 硬锁），以及 `NeuralNetworkDetect` 接入 `model/detect/fishing/fish_n_640.onnx`。
  - 定时双道防涉水沙滩赶海、3D 信标寻路、11 级优先级综合常驻探索辅助（烹饪 / 拾取 / 捕虫 / 钳子 / 30 FPS 节拍演奏 / 自动收线）与 `PetitInspectUI` 离线诊断快照。（`f01a3ca`） @huanxin886

### 🚀 优化

- (30 FPS 锁帧调优) 在 `GameFpsWatcher` 中静音 `<30 FPS` 低帧率警告（保留实时 FPS 显示），并将 `TapHoldPolicy` 的 `PAD_BELOW_FPS` 从 `30f` 下调至 `18f`。（`f01a3ca`） @huanxin886
- (切页流畅度) 将 `ResourcePackManager.isCustomPackInstalled()` 与 `ThermalPreferences.load()` 移至 `Dispatchers.IO` 并改用 `collectAsStateWithLifecycle()`；首帧 350ms 后常驻 4 个顶层 `HorizontalPager` 页签消除切换掉帧；仅在 `ACCESSIBILITY` 后端注册 `MediaProjection` 启动器；将 debug Compose tracing 收到 `-PenableComposeTracing=true` 开关后。（`bc1d4fd`） @huanxin886

### 🔧 CI 与工程

- (NDK 29 与默认包名) `scripts/build-agent.ps1` 优先选择 **Android NDK 29+（LLVM 20）**，避免 NDK 27（LLVM 18）`llvm-strip` 破坏 `patchelf` 处理后的 `libopencv_world4.so` 16KB `PT_LOAD` 对齐；将 `PetitStartApp` / `PetitStopApp` 默认包名设为实测国服包名 `com.miHoYo.Planet`。（`bc1d4fd`） @huanxin886

## [0.1.0] - 2026-12-06

### ✨ 新功能

- (Android MVP 首发) 基于 `Aliothmoon/MaaFwApp` 独立分叉并重塑为 **星布喵 (PetitMeow)**（`io.github.huanxin886.petitmeow`），采用 `AGPL-3.0-only` 许可并附带 `THIRD_PARTY_NOTICES.md` 与 `licenses/`。（`65c671b`） @huanxin886
- (零遥测改造) 移除上游默认遥测并默认关闭 `autoCheckUpdate`，确保零静默联网。（`65c671b`） @huanxin886
- (三后端支持) 在 Shizuku 与 Root 之外新增第三后端 **无障碍服务 + MediaProjection**（通过 MaaFramework `CustomController` JNI `libcustom_controller.so` 实现）。（`65c671b`） @huanxin886
- (C++20 Native Agent) 新增自包含 `agent/` → `libpetit_agent.so`（16KB 页对齐），包含 `MatchHeight` 安全区 `CoordMapper`、三层 `ResourceResolver`、RAII `TouchGuard`、`BackendCapability` 自适应节拍、日落适配咬钩与红线脉冲钓鱼、零饥饿自动吃食、自动对话推进与 `FishOnnxDetector` 预留接口。（`65c671b`） @huanxin886
- (实机校准模式) 内置冻结抓帧校准界面（立即 / 3 秒 / 5 帧连拍、双指缩放、拖拽点位与 ROI、模板 PNG 裁剪及 `.zip` 离线导入导出）。（`65c671b`） @huanxin886
- (三层资源包与安全护机) 落地解耦 MAA PI V2 资源包（37 张无 PC 键帽模板、`PP-OCRv6 small`、`fish_n_640.onnx`）、保留 `overrides/` 的 SAF 热导入与 `-PbundleModels=false` 构建开关；在 `RunForegroundService` 中实现电池温控守卫（`≥44°C` 降频 / `≥47°C` 暂停）与双音量键急停。（`65c671b`） @huanxin886
