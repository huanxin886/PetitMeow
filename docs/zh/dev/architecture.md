# PetitMeow 系统架构与目录导览

**简体中文** · [English](../../en/dev/architecture.md) | [返回首页](../../../README.md) · [用户手册](../user/manual.md) · [构建指南](../../../BUILDING.md)

本文档概述 PetitMeow（星布喵）的分层架构、Gradle 多模块职责、解耦的 MCP / BYOK AI 边界、自包含 C++20 Native Agent（7 模型直连 ORT 双精度推理 + `<=50%` 线程硬上限）、P0/P1 预览稳帧、S0.5 脱敏诊断与 PI V2 资源目录结构。

---

## 1. 总体分层架构

```mermaid
flowchart LR
    UI["Jetpack Compose UI (:app)"] --> Cap["capability/ 无协议业务内核"]
    UI --> Core[":core 配置/日志/ThermalGuardPolicy/RiskPopupCircuitBreaker"]

    subgraph ExtMCP["外部 MCP 通道 (默认关闭)"]
        Proxy["scripts/mcp/petitmeow_mcp_proxy.py (stdio)"] -->|"adb forward / opt-in LAN"| MCP["mcp/ 本地 Streamable HTTP (62 工具 + 6 资源)"]
    end

    subgraph OnDeviceAI["内置 BYOK AI 助手 (默认关闭)"]
        AI["ai/ OpenAI 兼容客户端 + Keystore AES-GCM + 审批门禁 + VLM 兜底"]
    end

    MCP --> Cap
    AI --> Cap

    Cap --> Runner["MaaFramework v5.16.1 Runner"]
    Runner --> Priv["Shizuku / Root (MaaAndroidNativeController + 720P/1080P 虚拟屏与主屏迁移)"]
    Runner --> A11y["无障碍 + MediaProjection (MaaCustomController JNI)"]
    Runner -->|"IPC"| Agent["agent/ libpetit_agent.so (C++20, 30 动作, 7 模型直连 ORT <=50% 核数)"]
    Cap -->|"--probe 8 ops"| Agent

    subgraph PIV2["三层 PI V2 资源解析"]
        Res1["1. overrides/ (校准/模板/模型变体)"] --> Res2["2. 热导入 resource.zip"] --> Res3["3. 内置 assets/pi.zip (720P + 1080P)"]
    end

    Agent --> PIV2
```

### 核心设计原则

1. **`capability/` 与双上层适配器彻底解耦**
   - `com.aliothmoon.maafw.capability` 封装全部无协议业务能力（任务配置原子读写、日志脱敏读取、S0.5 6 件诊断包 `export_diagnostic_bundle`、资源管理 `inspect_resources`/`manage_resources`、蓝图包只读与管理 `BlueprintTools`、离线 OCR、UID 遮黑、`AgentProbeBridge`、虚拟屏生命周期与受限触控）。
   - `mcp/` 与 `ai/` **零互相依赖**、**均默认关闭**、各自持久化到独立 `SharedPreferences`（`petit_mcp_settings` / `petit_ai_settings`），均不进入便携配置导出，且被 Android 云备份与换机迁移排除。
2. **双控后端统一抽象与显示/预览架构**
   - **Shizuku / Root**：经特权进程桥接 `MaaAndroidNativeController`，支持 Android 10+ 后台虚拟屏（`MaaFwVirtualDisplay`，`720P` `1280×720 @ 240dpi` / `1080P` `1920×1080 @ 280dpi`）、主屏前台与虚拟屏动态迁移及最多 5 触点并发多指；透传真实物理短边 `PETIT_DISPLAY_SHORT_SIDE` 与 `PETIT_DISPLAY_DPI`，保障 1080P 设备在框架 720P 截帧下仍按真实物理短边换算 DPI 灵敏度与速度上限；全局渠道解析由 `GameServerPackageResolver`（`official`/`bilibili`/`global`/`custom`）统一提供。
   - **无障碍 + MediaProjection**：通过 `app/src/main/native/custom_controller.cpp` 注册 `MaaCustomController` JNI 回调，调用 `AccessibilityService.dispatchGesture()` 与分段续接笔画；Agent 自动降级为前台单指与保守红线脉冲（`85ms / 195ms`），独立隔离无障碍运行状态。
   - **预览 P0/P1 观测与稳帧（`preview_contract.h` / `preview_pacer.h` / `bridge_preview.cpp`）**：默认严格保持 **`PreviewMode::kPassthroughOff`**（零额外帧队列开销）；仅在调试开关启用后开启 P0 逐帧观测与纯 C++17 P1 `RealFramePacer` 稳帧（支持触控抢占立即取消等待、单帧去重、Epoch 隔离与惰性 BGR24 转换），配套离线校验脚本 `scripts/preview_quality_validator.py`。
3. **自包含 C++20 Native Agent（`agent/`）与受控 7 模型直连 ORT 推理**
   - 静态核心库 `petit_core` 零 OpenCV 依赖，提供 **30 个 C++ 自定义动作**（对应 `interface.json` 除 `PetitStartApp`/`PetitStopApp` 外的 28 个任务动作，外加 `PetitStartGame` 与 `PetitCoastalMicroStep`）、整数积分图（SAT）+ 零漂移方差 + ARMv8-A NEON + `2×` 金字塔模板匹配（`image_match.cpp`）、Issue `#10` 恒定像素速度转镜与 `PETIT_DISPLAY_SHORT_SIDE` 物理短边 DPI 补偿、Issue `#712` 196 点标定抛竿扇区与 4 套统一抛竿策略（含钓后保持持竿不再反复开工具栏）、Issue `#482` `ReelBackgroundModel` 相位对齐背景差分、白线砍树 `#427` / 标定铺路 `#470` / 独立鱼塘 `inland_seg` 白线钓鱼 `#473`、默认启用 `beach_seg` 四步安全双模协同（浅滩隔离出导航 `ocean.mask_small`）、15 类 `beachcombing_det*` 赶海分层检测（`beach_vision.cpp`）、`nav/` 全景建图与寻路、`blueprint/` B0/B1 离线校验与 `dry_run` 拓扑预演、RAII `TouchGuard` 与分阶段采样帧率控制。
   - **ONNX 7 模型全套双精度与 `<=50%` 真实 CPU 核数硬上限**：`CoastalAiBundle` 统一托管 **7 套直连 ONNX Runtime 视觉模型**（每套均内置原版 FP32/FP16 与静态 QDQ U8S8 `*_int8.onnx` 变体，共 **14 份非 OCR `.onnx`**；旧 `fish_n_640.onnx` 已彻底移除，缺模型自动平滑回退纯视觉）：`coastal_seg`（海岸/木码头）、`fish_det`（v8 鱼影/金鱼）、`reticle_cls`（抛竿圈四分类）、`inland_seg`（内陆水域与白线 3 类分割）、`beach_seg`（沙滩/浅滩 4 类分割，默认启用与 `coastal_seg` 四步安全双模协同并保持导航深海掩膜无浅滩污染）、`beachcombing_det`（15 类全图赶海检测）与 `beachcombing_det_crop`（远距螯龙虾 `512×512` 裁窗复核，配合 `{6, 9}` 警戒有界停等与 class 14 礁岩 4px 深海擦除）。MaaFramework 的 `InferenceEp`（`auto/cpu/ncnn`）独立控制 OCR 等框架托管推理。App 端 `CpuTopologyProbe`（读取 `/sys/devices/system/cpu/{possible,present,cpu[0-9]+}` 屏蔽大小核在线抖动）与 C++ `compute_ort_hard_cap` 共同强制 `maxAllowedThreads = max(1, (realCores * 50) / 100)`，上限为 1 核时锁定低占串行保护并禁止双模型并发推理；设置页以默认折叠的响应式列式卡片展示全部 7 模型精度并按 `overrides/` 与内置变体动态切换，同步内置四档本机配置体检（`DeviceConfigEvaluator` / `AndroidDeviceHardwareProbe`）、风险启动前提醒与 MAA 左边栏样式公告弹窗。
   - 可执行目标 `libpetit_agent.so`（支持 Android **`arm64-v8a` 与 `x86_64`**，强制 **16 KB `0x4000` ELF `PT_LOAD` 段对齐**）**仅动态链接 `libMaaAgentServer.so`**（及系统库 `log` / `z` / `dl`），运行时按需 `dlopen` 加载 `libonnxruntime.so`。
   - 内置离线 **`--probe` 协议**（同时提供宿主机 `petit_probe` 可执行文件），开放 **8 项纯离线视觉探针操作**：
     - `inspect_water_vision`：海岸/河道分割（含 `beach_seg` 协同与浅滩隔离）、鱼影与海滩采集物检测
     - `inspect_coastal_ai`：全部 7 套视觉 ONNX 模型（14 份变体：`coastal_seg` / `fish_det` / `reticle_cls` / `inland_seg` / `beach_seg` / `beachcombing_det` / `beachcombing_det_crop`）独立离线推理诊断
     - `match_template_region`：多尺度模板匹配（`CCoeffNormed` + `1-SqDiffNormed`）
     - `sample_region_colors`：ROI 的 BGR/HSV 统计、奶油气泡与炭棕胶囊占比
     - `detect_incoming_call`：右上角友邻来电红绿连通域检测
     - `detect_game_state`：单帧全场景状态汇总（对话/气泡/胶囊/跳跃/咬钩/金环/捕虫/浮标/体力/来电/鱼影）
     - `test_template`：裁剪候选模板并在正/负样本帧上批量评分
     - `nav_detect`：离线地图/导航检测（`mode = objects | arrow | dhash | all`，输出体素对象、玩家箭头与岛屿指纹）
4. **三层 PI V2 资源解析与双分辨率支持**
   - `overrides/`（用户实机校准的 `profiles/*.json`、`images/*.png` 与自定义模型变体，升级/热导入永久保留） **>** 热导入 `resource.zip` **>** APK 内置 `assets/pi.zip`（含 `resource/` 720P 基准与 `resource_1080p/` 38 文件高分覆写层）。

---

## 2. Gradle 模块清单

| 模块 / 构建 | 路径 | 职责 |
| :--- | :--- | :--- |
| `:app` | `app/` | 主 Android 应用（Kotlin + Jetpack Compose + Material 3 + Koin + JNI `src/main/native/`），聚合 `blueprint/`、`capability/`、`config/`、`dataset/`、`mcp/`、`ai/`、`map/`、`calibration/`、`accessibility/`、`overlay/`、`privileged/`、`root/`、`telemetry/`、`update/`、`ui/` |
| `:core` | `core/` | PI 配置合并与镜像、SQLite 日志存储、`ThermalGuardPolicy`（42°C/45°C 温控保护）、`RiskPopupCircuitBreaker`（`@@PETIT:RISK@@` 异地顶号/验证码硬熔断）与共享缓冲工具 |
| `:hidden-api` | `modules/hidden-api/` | Android 隐藏 API 编译期存根（`compileOnly` / 单测 mock），供特权服务调用虚拟屏与输入注入接口 |
| `:annotation-api` | `modules/annotation-api/` | Preferences DataStore schema 注解声明（`@PrefSchema` / `@PrefKey`） |
| `:ksp-processor` | `modules/ksp-processor/` | 编译期 KSP 处理器，根据注解生成类型安全的 DataStore 偏好读写代码 |
| `:semi-icons` | `modules/semi-icons/` | Semi Design 矢量图标资源与 `SemiIconRes` 封装 |
| `:macrobenchmark` | `modules/macrobenchmark/` | 真机启动/渲染基准测试与 Baseline Profile 生成器（`mergeIntoMain = true`） |
| `:testapp` | `modules/testapp/` | 端到端真机控制链路靶子应用（横屏输入框页，用于验证 `InputText` 等控制通路） |
| `build-logic` | `build-logic/` | 独立 included build 约定插件（`maafw.android.*`、`maafw.pi.assets`、`maafw.agent.runtime`、`PiAssetsValidator`、`VerifyR8KeepsTask`、`GitVersion`） |

> SDK 与工具链基线集中定义在 `build-logic` 的 `AndroidCommon.kt`：`compileSdk = 37`、`targetSdk = 36`、`minSdk = 28`、Java / Kotlin JVM Target `17`；MaaFramework 版本锁定于 `.maafwversion`（`v5.16.1`）。

---

## 3. 仓库目录树

```text
PetitMeow/
├── app/                          # 主 Android 客户端（Compose UI / Koin / 后端 / MCP / AI）
│   └── src/main/
│       ├── java/com/aliothmoon/maafw/
│       │   ├── accessibility/    # 无障碍控制器桥接与 MediaProjection 截屏会话
│       │   ├── ai/               # 独立 BYOK AI 助手（默认关闭，Keystore AES-GCM / 审批门禁 / VLM）
│       │   ├── blueprint/        # 蓝图包存储、三方差异对比与只读规划预演（BlueprintPackStore / BlueprintDiffService）
│       │   ├── bridge/           # 特权进程输入/截屏桥接与 P0/P1 预览契约
│       │   ├── calibration/      # 51 槽位重构校准面板（竖滑/重置/图标预览）、AutoCornerCalibrator 与 SAF zip
│       │   ├── capability/       # 无协议业务能力内核（含 DiagnosticBundleTool/ResourceManagementTools/BlueprintTools/IslandMapTools）
│       │   ├── config/           # 全局渠道包名解析（GameServerPackageResolver）与跨端配置语义哈希
│       │   ├── dataset/          # 6 类运行期脱敏诊断抓图总装（.staging/ 先涂黑 UID 再原子落盘）
│       │   ├── map/              # 岛屿地图模型/仓库、交互画布、框选编辑器与 ViewModel
│       │   ├── mcp/              # 独立本地 Streamable HTTP MCP Server（62 工具 + 6 资源，默认关闭）
│       │   ├── overlay/          # FloatingX 悬浮球、FloatingMinimapController 悬浮小地图、边框与息屏保护
│       │   ├── privileged/       # Shizuku / Root 生命周期、权限网关与守护
│       │   ├── project/          # PI V2 解析、三层资源加载、模型变体扫描与 ETag 描述拉取
│       │   ├── root/             # Root UserService 启动引导
│       │   ├── runner/           # MaaFramework 任务/队列调度器、CpuTopologyProbe、DeviceConfigEvaluator、PetitAgentEnv 与 LiveRunMetrics
│       │   ├── schedule/         # 定时任务与健康检查
│       │   ├── telemetry/        # 双 Opt-in Sentry 上报、S0.5 6 件诊断包导出、TelemetryScrubber 与 RunDiagnosticsStore
│       │   ├── ui/               # Compose 页面（主页/任务/蓝图/校准/日志/定时/MAA 左栏公告/四档体检与折叠 7 模型精度设置）
│       │   └── update/           # GitHub Releases / Mirror酱更新与 SemVer 2.0.0 ABI 挑包
│       ├── native/               # JNI 层（custom_controller.cpp、bridge_*.cpp、bridge_preview.cpp、preview_pacer.h、agent_exec.c）
│       └── res/xml/              # backup_rules.xml / data_extraction_rules.xml 等安全配置
├── core/                         # 共享纯 JVM/Android 核心模块（ThermalGuardPolicy、RiskPopupCircuitBreaker、PI 合并与日志）
├── agent/                        # 自包含 C++20 Native Agent（CMake + Ninja + CTest）
│   ├── CMakeLists.txt            # petit_core / libpetit_agent.so / petit_agent_tests / petit_probe
│   ├── include/petit/            # 公共头文件（cast_strategy / beach_vision / reel_background / virtual_joystick / runtime_shot / nav/ / blueprint/）
│   ├── src/                      # 30 个自定义动作、视觉算子、CoastalAiBundle 7 模型 ORT、beach_vision / paving / task_pond 与 --probe（8 ops）
│   │   ├── nav/                  # 全景拼接、岛屿缓存、位姿估计、A*/TSP、白线砍树（task_woodcutting.cpp）与导航动作
│   │   └── blueprint/            # B0/B1 离线蓝图校验、拓扑分批与 dry_run 只读规划预演
│   └── tests/                    # 宿主机离线单元测试与 probe_main.cpp
├── resource/                     # PI V2 资源根目录（打包为 assets/pi.zip 与独立资源包）
│   ├── interface.json            # 30 任务 / 6 分组 / 8 预设 / 184 选项声明（含全局 Game_ClientServer）
│   ├── manifest.json             # 版本、模板计数与 17 项模型/OCR SHA-256 清单
│   ├── LICENSE & THIRD_PARTY_NOTICES.md
│   ├── resource_1080p/           # 1080P 原生高分资源覆写层（38 文件）
│   └── resource/
│       ├── data/redeem_codes.json                             # 内置 11 个国服公测兑换码
│       ├── image/{dialogue,exploration,fishing,nav,rhythm,ui}/  # 37 张触屏视觉模板
│       ├── model/ocr/{det.onnx,rec.onnx,keys.txt}             # PP-OCRv6 small（必需）
│       ├── model/coastal/{coastal_seg,reticle_cls,beach_seg}[_int8].onnx  # 海岸/抛竿圈/沙滩浅滩 3 组双精度
│       ├── model/inland/{inland_seg,inland_seg_int8}.onnx     # 内陆水域与白线分割双精度
│       ├── model/detect/fishing/{fish_det,fish_det_int8}.onnx # fish_det v8 FP16-B + 静态 QDQ U8S8 INT8
│       ├── model/detect/beachcombing/beachcombing_det[_crop][_int8].onnx  # 15 类赶海全图与局部复核双精度
│       ├── pipeline/*.json                                    # 10 份 MaaFramework Pipeline 入口定义（含 nav_map.json、blueprint.json）
│       └── presets/default_anchors.json                       # 18 点位 + 33 ROI 默认安全区锚点
├── ai/skills/petitmeow-setup/    # 面向外部 AI 客户端的 MCP 接入 Skill（SKILL.md）
├── scripts/                      # 构建、校验、贡献者同步、量化、预览稳帧、视觉基准与 MCP 代理脚本
│   ├── build-agent.ps1           # 交叉编译 arm64-v8a / x86_64 libpetit_agent.so（16KB 校验）与宿主机 ctest
│   ├── build-resource-pack.ps1   # 组装完整 / -lite 资源包、校验 URL 白名单与 SHA-256
│   ├── check_i18n_strings.py     # i18n 字符串与允许表校验（配 chinese_literal_allowlist.tsv）
│   ├── check_workflow_shell.py   # GitHub Actions workflow run 块 bash 语法门禁
│   ├── ci_preview_version.py     # SemVer 2.0.0 预览版号计算（配 test_ci_preview_version.py）
│   ├── preview_quality_validator.py  # P0/P1 虚拟屏预览稳帧离线校验器（配单测）
│   ├── quantize_onnx_models.py   # 统一 ONNX 静态 QDQ INT8 量化 CLI（配单测）
│   ├── setup_maa_framework.py    # 拉取并缓存指定版本 MaaFramework 预编译库
│   ├── sync_contributors.py      # 双仓贡献者合并同步（生成 contributors.json/CONTRIBUTORS.md/双语 README，配单测）
│   ├── vision_benchmark.py       # 离线视觉回归基准（0 FP 硬门禁，配 schema 与单测）
│   └── mcp/                      # 纯 Python 3 标准库 MCP stdio 代理及单测
│       ├── petitmeow_mcp_proxy.py
│       └── test_petitmeow_mcp_proxy.py
├── build-logic/                  # Gradle 约定插件与 R8 / PI 资产校验任务
├── gradle/                       # Gradle Wrapper 与 libs.versions.toml
├── licenses/                     # 上游与第三方开源许可原文
├── modules/                      # 内部 Gradle 辅助子模块（坐标不变）
│   └── {annotation-api,hidden-api,ksp-processor,macrobenchmark,semi-icons,testapp}/
├── docs/                         # 分类双语文档（README.md + zh/{user,dev} + en/{user,dev}）
├── .github/                      # CI/CD workflows 与双语 ISSUE_TEMPLATE / PR 模板
├── petitmeow.pi-profile.yaml     # PI V2 打包配方、虚拟屏预设与日志收集规则
└── THIRD_PARTY_NOTICES.md        # 第三方组件与模型校验清单（三副本 LF 同步）
```

### 运行时岛屿缓存磁盘布局（`<piRoot>/cache/islands/<island_id>/`）

C++ `island_cache` 与 Kotlin `IslandMapRepository` 共享同一原子落盘目录（OOM 安全 `pano_rect.png` 解码限幅 `<= 2048px`）：

| 文件 | 用途 |
| :--- | :--- |
| `pano_rect.png` | 经 `H_rect` 梯形校正与蛇形拼接的全岛正射全景图 |
| `pano_meta.json` | 岛屿元数据、尺寸、指纹与更新时间（MCP 摘要省略 `self_player_name`，仅输出 `has_self_player_name`） |
| `grid.bin` | 通行/代价栅格（二进制 magic `"PMGD"`，version `1`，支持压缩） |
| `objects.json` | `ClassicalVoxelObjectDetector` 检出的树木、果树、障碍等对象清单 |
| `user_overrides.json` | 用户编辑覆写（`include_zones` 白名单、`exclude_zones` 黑名单、`excluded_ids`、`force_included_ids`、类型改写、阻挡格与自增 `revision` 供 Agent 零重启热重载） |
| `user_overrides.backup.json` | `set_map_overrides` 写入前生成的上一份原子备份 |
| `calibration.json` | 岛屿跑速/视角安全射线自动标定常量 |
| `daily_progress.json` | 按 `06:00`（UTC+8）重置的每日砍树/摇果进度 |
| `minimap_state.json` | 实时位姿、目标与路径状态快照（供 `LiveMinimapCard` 与 `FloatingMinimapController` 渲染） |

---

## 4. 安全与隐私边界速查

| 边界项 | 实现位置 | 保障措施 |
| :--- | :--- | :--- |
| 触点防粘连 | `agent/src/touch_guard.cpp` | RAII `TouchGuard` 退出/异常/急停必然抬手 |
| 温控与风控熔断 | `core/.../ThermalGuardPolicy.kt` + `RiskPopupCircuitBreaker.kt` | **默认开启的活跃保护**：电池温度达 `42°C` 触发 3× 降载抽帧、`45°C` 暂停冷却（迟滞恢复 `41.5°C` / `40.5°C`）；检测到 `@@PETIT:RISK@@`（异地顶号/人机验证码/账号异常）立即停机熔断 |
| 推理线程硬上限 | `runner/CpuTopologyProbe.kt` + `agent/src/coastal_ai.cpp` | 读取 `/sys/devices/system/cpu/` 推算真实总核数，强制 ORT 线程 `<= max(1, floor(realCores * 50%))`，上限为 1 核时禁止双模型并发 |
| 蓝图只读门禁 | `agent/src/blueprint/` + `capability/BlueprintTools.kt` | `PetitPlanetBlueprintBuild` 与 `blueprint_dispatch_build` 仅允许只读规划与 `dry_run` 预演；`verified_batch` 实机施工在 B1/B3 标定门禁处 fail-closed 安全拦截（`zero_touch_guaranteed`） |
| 主屏隔离 | `capability/VirtualDisplayTools.kt` + `overlay/FloatingMinimapController.kt` | `VIRTUAL_DISPLAY_CONTROL` 强制锁定 `displayId > 0`，禁止无人值守触控 `Display #0`；`FloatingMinimapController` 透明悬浮小地图硬守卫 `(shizuku\|root) && activeVirtualDisplayId > 0`，`accessibility` 下进程级自动关闭 |
| UID 隐私保护 | `capability/UidMasker.kt` + `agent/src/radiant_screenshot.cpp` | MCP 截屏默认 `mask_uid=true`；BYOK VLM、焕彩渔获截图（默认）、`RunDiagnosticsSheet`、6 类诊断抓图（`.staging/` 先涂黑再原子落盘）与可选失败截图均遮黑右下角 UID |
| 密钥与令牌 | `ai/AiSecretCipher.kt` + `res/xml/*backup*` | API Key 按端点隔离并经 `AndroidKeyStore` `AES/GCM/NoPadding` 加密；MCP/AI `SharedPreferences` 与 `unlock/` 排除云备份与换机迁移 |
| 遥测与 S0.5 诊断 | `telemetry/TelemetryController.kt` + `dataset/DatasetCaptureStore.kt` + `LogExportService.kt` | **双 Opt-in（均默认关闭）**：主开关 `telemetryEnabled` 仅附脱敏 `run_metrics`（**默认零截图**）；仅当独立二级开关 `telemetryAttachScreenshots` 经单独同意弹窗开启后，才落盘 6 类涂黑诊断抓图包且失败最多附 1 张 `<= 250 KiB` 涂黑 JPEG；S0.5 统一 6 件脱敏诊断包（`manifest.json` / `summary.txt` / `events.jsonl` / `progress.json` / `display.json` / `config.redacted.json`）在未启动任务时也可一键导出 |
| 资源包安全 | `scripts/build-resource-pack.ps1` + 校准导入 | `interface.json` 严格外链白名单；模型 SHA-256 校验；校准包 `.zip` 导入防 zip-slip |
| CI 审批隔离 | `.github/workflows/pr-check.yml` | PR 须经 `pr-approval` 人工批准，严格 `contents: read` 且绝不透传 Secrets |

---

## 5. `v0.3.5` 架构演进状态

- **已落地（M1–M4 + `v0.3.5` 视觉/推理/诊断/多服全栈升级）**：
  - **M1–M4 视觉热路径、全景建图与统一导航**：`image_match.cpp` 整数 SAT + NEON + `2×` 金字塔与 `scripts/vision_benchmark.py`（`0 FP` 门禁）；`flat_grid` 最大放大建图 + BPP 208×144 地形融合 + `NavSession` 统一迁移；双模交互小地图、重构校准面板与单帧四角自校准。
  - **7 模型视觉生态、钓鱼与赶海全栈升级**：彻底移除旧 `fish_n_640.onnx`，全量内置 **7 套视觉模型 × 原版 + 静态 QDQ U8S8 INT8 变体（共 14 份非 OCR `.onnx`）**，配套设置页折叠列式精度切换与 `<=50%` 真实 CPU 核数硬上限；落地内陆 `inland_seg` 白线鱼塘钓鱼 `#473`、默认启用 `beach_seg` 四步安全双模协同（浅滩严隔于导航 `ocean.mask_small` 之外）、15 类 `beachcombing_det` + `beachcombing_det_crop` 赶海分层检测（含 `{6, 9}` 有界停等与 class 14 礁岩 4px 擦除）、`PETIT_DISPLAY_SHORT_SIDE` 1080P 物理短边 DPI 修复、Issue `#10` 恒速转镜、`#712` 196 点抛竿扇区与 4 套抛竿策略（含钓后保持持竿）、`#482` 相位对齐背景差分、焕彩截图、3 档海钓疾跑、白线砍树 `#427` 与标定铺路 `#470`（7 种路面材质）。
  - **四档本机配置体检、观测与多服蓝图底座**：落地四档本机配置实时体检（`DeviceConfigEvaluator` / `AndroidDeviceHardwareProbe`）、风险启动前提醒（可本机「永不提示」且不入导出白名单）与 MAA 左边栏样式公告弹窗；落地 `GameServerPackageResolver`（官服/B 服/国际服/自定义）、前台/虚拟屏迁移、P0/P1 默认关闭预览稳帧、S0.5 6 件脱敏诊断包、6 类涂黑诊断抓图包、`ThermalGuardPolicy` + `RiskPopupCircuitBreaker` 保护、星球蓝图 B0/B1 只读包管理与 `dry_run` 预演，以及 **62 个 MCP 工具 + 6 个只读资源 + 8 项 `--probe`**。
- **下一步**：
  - **星球蓝图实机标定门禁（B1/B3）**：在补齐真机放置坐标与状态验证门禁前，`verified_batch` 保持只读 fail-closed 拦截。
  - **M5 门控模板与多类轻量模型**：继续补采剩余 20/37 张场景门控手机原生模板并推进多类轻量模型迭代（详见 [移动端图标资产与寻路索引](mobile-asset-and-nav-index.md)）。

---

**相关文档**：[用户手册](../user/manual.md) · [后端配置与降级说明](../user/setup-backends.md) · [实机校准指南](../user/calibration-guide.md) · [MCP 服务使用指南](../user/mcp-guide.md) · [CI / CD 工作流说明](ci-workflows.md) · [移动端图标资产与寻路索引](mobile-asset-and-nav-index.md)
