# PetitMeow 系统架构与代码导览

**简体中文** · [English](../../en/dev/architecture.md) | [返回首页](../../../README.md) · [用户手册](../user/manual.md) · [更新日志](../../../CHANGELOG.md) · [构建指南](../../../BUILDING.md)

星布喵（PetitMeow）由 Kotlin + Jetpack Compose 客户端外壳、MaaFramework `v6.0.0` 调度器、进程内零 TCP C++20 四层 Agent 与模块化 PI V2 资源包组成；所有可选外部接口（本地 MCP、端侧 BYOK AI、自建遥测）均默认关闭且与核心执行链路解耦。

## 1. 端到端数据流与模块拓扑

```mermaid
flowchart TD
    subgraph SSOT["编译期模块化 PI V2 配置源"]
        ISrc["config/interface_src/ (meta + presets + 9 tasks + 16 options)"] -->|"scripts/build_interface_json.py"| IJson["resource/interface.json (63 任务 / 8 组 / 8 预设 / 436 选项)"]
        PJson["resource/resource/pipeline/*.json (15 份 v6 Pipeline)"] --> PiZip["三层 PI V2 资源根 (overrides > Ed25519 热更/SAF 包 > assets/pi.zip)"]
        IJson --> PiZip
    end

    subgraph Adapters["上层交互与自动化入口 (零互相耦合)"]
        UI["Jetpack Compose UI + 14 渠道通知 + 5 平台 BotBridge (:app)"]
        Proxy["scripts/mcp/petitmeow_mcp_proxy.py (PC stdio)"] -->|"adb forward / 显式 LAN"| MCP["mcp/ 本地 Streamable HTTP (68 工具 + 6 资源, 默认关闭)"]
        AI["ai/ 端侧 BYOK AI (Keystore AES-GCM + 审批门禁 + VLM, 默认关闭)"]
    end

    UI --> Cap["capability/ 无协议业务能力内核 (20 只读 + 24 配置写 + 24 虚拟屏控制)"]
    MCP --> Cap
    AI --> Cap

    UI --> Core[":core 配置合并 / SQLite v2 事件库 / 87 错误码 / 42-45C 温控 / 风险硬熔断"]
    Cap --> Core
    Core -.->|"双开关均默认关闭"| Tele["telemetry/ 自建端点 telemetry.petitmeow.cn"]

    Cap --> Runner["runner/ MaaFramework v6.0.0 调度器"]
    Runner --> Priv["privileged/ Shizuku 或 Root (MaaAndroidNativeController + 1280x720 虚拟屏/VDM)"]
    Runner --> A11y["accessibility/ 无障碍 + MediaProjection (MaaCustomController JNI 单指前台)"]
    Runner -->|"零 TCP 进程内 C API (12 符号)"| Inproc["libpetit_agent_inproc.so / libpetit_agent.so (--probe 8 项离线探针)"]

    subgraph CppAgent["agent/ C++20 四层零向上依赖架构"]
        L3["L3 petit_tasks + petit_blueprint_b0 (9 大任务域 / 60 CustomAction / 3 CustomRecognition)"] --> L2["L2 petit_services (OverlayGuard / PhoneMenu / Eat / Tool / Dialogue)"]
        L2 --> L1["L1 petit_perception (8 对双精度 ONNX + 内嵌准星/HUD INT8 + 4072 类背包识别 + NCNN)"]
        L1 --> L0["L0 petit_common (CoordMapper / 25 跨端 ErrorCode / 18 类 OpTracer / TouchGuard / NEON SAT)"]
    end

    Inproc --> L3
    L0 --> PiZip
```

### 关键架构边界

1. **模块化 PI V2 配置源与三层资源覆盖**
   - **编译期单一事实源**：所有任务、分组、预设与参数模板均维护在 `config/interface_src/`，由 `scripts/build_interface_json.py` 确定性编译为 `resource/interface.json`（当前 **63 项任务、8 大分组、8 套一键预设、436 项选项**），配合 `resource/resource/pipeline/*.json`（**15 份** MaaFramework v6 声明式 Pipeline）；CI 通过 `build_interface_json.py --check` 与 `check_pipeline_graph.py` 阻断手改漂移、悬挂节点与未注册动作。
   - **运行期三层资源解析（`ResourceResolver`）**：`overrides/`（用户实机校准的 `profiles/*.json`、裁剪模板 `images/*.png` 与高精度模型变体，跨 APK 升级与资源导入永久保留） **>** Ed25519 验签热更层（`pi/hotfix/` 配置层与 `pi/model-hotfix/` 模型层分开存放）及 SAF 导入包 **>** APK 内置 `assets/pi.zip`（含 `resource/` `1280×720` 标准基准 90 张模板与 `resource_1080p/` 52 文件指定前台/高清覆写层）。
2. **`capability/` 业务内核与 `mcp/`、`ai/` 彻底解耦**
   - `com.aliothmoon.maafw.capability` 统一实现与传输协议无关的业务能力：原子读写任务配置、脱敏日志查询、S0.5 6 件诊断包导出（`export_diagnostic_bundle`）、资源检查与热导入管理、星球蓝图包校验与预演（`BlueprintTools` 共 14 项工具）、岛屿地图覆写、离线 OCR、UID 遮黑、`AgentProbeBridge` 离线探针以及受限虚拟屏触控。
   - 全部 **68 项工具**按风险划分为三档权限：**20 项 `READ_ONLY`**、**24 项 `CONFIG_WRITE`**、**24 项 `VIRTUAL_DISPLAY_CONTROL`**，另暴露 **6 项只读资源**（权威计数记录于 `resource/manifest.json` 的 `mcp` 字段，并由 `CapabilityRegistryAndToolsTest` 强制与运行时注册表 1:1 核对）。
   - `mcp/`（本地零外部依赖 Streamable HTTP 服务，配纯标准库 PC 代理 `scripts/mcp/petitmeow_mcp_proxy.py`）与 `ai/`（内置 OpenAI 兼容 BYOK 助手）互相零引用、**默认均关闭**，各自存储在排除云备份与换机迁移的独立 `SharedPreferences`（`petit_mcp_settings` / `petit_ai_settings`）中，且不写入便携配置备份。
3. **双控后端、分辨率基准与按需预览稳帧**
   - **Shizuku / Root 特权后端**：连接 `MaaAndroidNativeController`，支持 Android 10+ 后台虚拟屏（`MaaFwVirtualDisplay` 及 Android 14+ VDM，标准运行基准统一为 **`1280×720 @ 240dpi`**；`hd_1080p` `1920×1080 @ 280dpi` 仅用于指定前台或高清适配场景）、主屏与虚拟屏动态迁移及最多 5 指并发触控。运行期同时注入物理短边 `PETIT_DISPLAY_SHORT_SIDE` 与 `PETIT_DISPLAY_DPI`，使高分屏设备在 720P 截帧下依然按真实物理像素密度换算转镜角速度与抛竿行程。多服包名由 `GameServerPackageResolver`（`official` / `bilibili` / `global` / `custom`）统一解析。
   - **无障碍 + MediaProjection 前台后端**：经 `app/src/main/native/custom_controller.cpp` 注册 `MaaCustomController` JNI 回调，调用 `AccessibilityService.dispatchGesture()` 分段续接笔画；Agent 自动退化为前台单指操作与保守红线脉冲（`85ms / 195ms`）。
   - **预览稳帧（`bridge_preview.cpp` / `preview_pacer.h`）**：默认固定为 `PreviewMode::kPassthroughOff`，零额外帧队列开销；仅在开启预览调优开关后启用 P0 帧延迟统计与 P1 `RealFramePacer` 稳帧（支持触控抢占即刻放行、重复帧去重与惰性 BGR24 转码）。

## 2. C++20 四层 Native Agent 与视觉推理运行时

`agent/CMakeLists.txt` 将原生代码拆分为四层零向上依赖的静态库，最终链接出两个 16KB（`0x4000`）页对齐的 Android 动态库（支持 `arm64-v8a` 与 `x86_64`）及两个宿主机测试/探针程序：

| 层级 / 目标 | CMake 目标 | 源码路径 | 职责与硬约束 |
| :--- | :--- | :--- | :--- |
| **L0 基础运行时** | `petit_json_lite`、`petit_common` | `agent/src/common/{input,io,json,math,runtime,text,vision}/` | 安全区坐标映射 `CoordMapper`（`coord_mapper.cpp`）、三层 `ResourceResolver`、25 项跨端 `ErrorCode`（`error.hpp`）、18 类零分配耗时追踪 `OperationTracer`、RAII 防粘连 `TouchGuard`（`touch_guard.cpp`）、整数积分图 SAT + ARMv8 NEON 模板匹配（`image_match.cpp`）、定点 HSV 查找表、`FrameBufferPool` 与三态运动观测引擎（`motion_observability.cpp`） |
| **L1 感知与推理** | `petit_perception` | `agent/src/perception/`（含 `onnx/`、`flower/`、`lexicon/`、`rhythm/`） | 单帧共享缓存 `ScopedFramePerception`、`FrameMotionGate` 静止分割复用、跨帧 ROI 像素指纹 OCR 短路缓存、8 对双精度 ONNX 视觉模型直连 ORT（`dlopen("libonnxruntime.so")` + ABI/ISA 图缓存 `ort_cache.cpp`）、可选 `libncnn.so` 动态 C-API（`ncnn_session.cpp`）、纯 C++ 内嵌静态 INT8 分类器（4 类抛竿准星 `ReticleTinyClassifier` 与 25 类全工具 `HudIconTinyClassifier`）、`4,072` 类统一背包/花卉识别器 `BackpackItemRecognizer` 以及 24 首节拍音频/谱面识别 |
| **L2 跨任务服务** | `petit_services` | `agent/src/services/` | `OverlayGuard`（付费/退出风险词零点击拦截、月卡/季卡每日福利自动领取、友邻来电挂断、断线重连）、`PhoneMenuService`、`DialogueService`、`EatService`（含随身料理包自动续槽与奇迹盛宴弹窗防误触）、`ToolService` 与 `GuardArbiter` |
| **L3 业务任务域** | `petit_blueprint_b0`、`petit_tasks`（别名 `petit_core`） | `agent/src/tasks/{blueprint,craft_shop,explore,fishing,flower,lifecycle,nav,routine,woodcutting}/` | 9 大任务域实现，向 MaaFramework 注册 **60 个 `CustomAction`**（`maa_agent_actions.cpp`）与 **3 个薄 `CustomRecognition`**（`PetitSafeClaimButtonReco`、`PetitGiftBadgeReco`、`PetitMeteorItemReco`，位于 `maa_agent_recognitions.cpp`） |
| **进程内零 TCP 库** | `libpetit_agent_inproc.so` | `agent/src/maa_agent_runtime.cpp` | 导出 **12 个 C API 符号**（`inproc_agent_api.h`），由宿主进程直接加载回调，零本地 TCP 序列化开销；`build-agent.ps1` 强制校验其零静态 `libMaaFramework.so` / `libMaaAgentServer.so` 依赖 |
| **独立进程与探针** | `libpetit_agent.so` / 宿主机 `petit_probe` | `agent/src/maa_agent_cli_stub.cpp`、`tasks/lifecycle/probe_runner.cpp` | 子进程 TCP 兼容模式及 `--probe` 离线视觉探针（开放 `inspect_water_vision`、`inspect_coastal_ai`、`match_template_region`、`sample_region_colors`、`detect_incoming_call`、`detect_game_state`、`test_template`、`nav_detect` 共 **8 项离线操作**） |

### 视觉模型编制与 `<=50%` 真实 CPU 核数上限

- **模型编制**：`resource/manifest.json` 共管理 **19 项磁盘模型资产**，包含 **3 项必需 PP-OCRv6 small 文件**（`det.onnx`、`rec.onnx`、`keys.txt`，由 MaaFramework `InferenceEp` 托管）与 **8 对双精度非 OCR 视觉模型（共 16 份 `.onnx`）**：`fish_det`（6 类鱼影/金鱼）、`coastal_seg`（海岸水体/木码头）、`beach_seg`（沙滩/浅滩 4 类分割，将可涉水浅滩隔离出深海导航掩膜）、`inland_seg_v7`（内陆水域/白线/耕种土路 4 类分割）、`chop_tile_seg`（砍树点 3 类分割）、`chop_viewgen_seg`（砍树低视角 5 类分割）、`beachcombing_det`（15 类赶海全图检测）与 `beachcombing_det_crop`（`512×512` 局部裁窗复核）。标准包默认内置 8 份静态 QDQ INT8 变体，原版高精度模型独立打包于 `PetitMeow-models-fp32-v<ver>.zip` 供按需放进 `overrides/model/`；缺失可选模型时自动回退至纯经典视觉管线。
- **线程与内存硬约束**：App 侧 `CpuTopologyProbe.kt` 读取 `/sys/devices/system/cpu/{possible,present,cpu[0-9]+}` 获取不受大小核休眠抖动影响的真实核心数，与 C++ `compute_ort_hard_cap` 共同强制 `maxAllowedThreads = max(1, (realCores * 50) / 100)`（上限为 1 核时禁止双模型并行推理），搭配 ARM64 中核能效亲和绑定（`cpu_affinity.cpp`）与 **90 秒空闲 ORT 会话自动卸载**，控制长时挂机发热与内存驻留。

## 3. 跨端可观测性与 87 项稳定错误码契约

Kotlin `:core` 与 C++ Agent 共用结构化观测契约（`OBSERVABILITY_SCHEMA_VERSION = 2`）：

- **87 项统一错误码目录（`ObservabilityErrorCode.catalog`）**：集中声明于 `core/src/main/kotlin/io/github/huanxin886/petitmeow/core/logging/ObservabilitySchema.kt`，每条绑定触发阶段（`stage`）、所属模块（`module`）、必填证据键（`requiredEvidenceKeys`）、重试策略（`NO_RETRY` / `LIMITED_RETRY` / `USER_ACTION_REQUIRED` / `DEGRADE_AND_CONTINUE`）及界面提示键，由 4 个子域汇总而成：
  1. **外壳授权、虚拟屏、进游与日志码（38 项）**：定义于 `ObservabilitySchema.kt`（涵盖 `AUTH_*`、`SERVICE_BIND_*`、`PI_*`、`DISPLAY_*`、`CAPTURE_STALE`、`APP_START_*`、`WORLD_HUD_TIMEOUT`、`PATROL_*`、`OCR_*` 等）。
  2. **跨端同源分级错误码（24 项 `CrossEndErrorCodes.kt` + `STORAGE_DUAL_CORRUPTION`）**：与 C++ `agent/include/petit/common/runtime/error.hpp` 中的 **`petit::ErrorCode` 全部 25 个非 `None` 枚举值** 1:1 严格对应，覆盖 `ENV_*`（2）、`MODEL_*`（7）、`PERCEPTION_*`（3）、`GUARD_*`（6）、`STORAGE_*`（2）与 `TASK_*`（5）。
  3. **统一存储与链式迁移码（10 项 `StorageErrorCode`）**：覆盖主备双写镜像、损坏自动恢复、迁移快照与路径安全校验。
  4. **配置预检与运行期 ACK 硬拒码（15 项 `PiConfigErrorCode`）**：覆盖 JSON/枚举/范围校验、跨端语义哈希失配、乱序/超时 ACK 与 ORT 自旋违例拦截。
- **跨端耗时类别锁死**：C++ `op_category_name()`（`op_span.hpp`）输出的 18 类耗时标签与 Kotlin `OP_TIMING_ALLOWED_CATEGORIES`（`OpTimingModels.kt`）由 `scripts/check_arch_gates.py` 强制 1:1 校验，并透传 `trace_id` / `span_id` 关联单次运行全链路事件。

## 4. Gradle 模块与仓库目录结构

### Gradle 模块划分

| 模块 / 构建 | 路径 | 核心职责 |
| :--- | :--- | :--- |
| `:app` | `app/` | 主 Android 应用（Kotlin + Jetpack Compose + Material 3 + Koin + JNI `app/src/main/native/`），承载 UI 工作台、多服广场、蓝图管理、51 槽位校准、三后端控制、本地 MCP、端侧 BYOK AI、5 平台 BotBridge、14 渠道通知、Ed25519 热更与自建遥测 |
| `:core` | `core/` | PI 配置合并、SQLite v2 结构化日志库、87 项 `ObservabilityErrorCode`、`ThermalGuardPolicy`（42°C 降频 / 45°C 暂停冷却）、`RiskPopupCircuitBreaker`（`@@PETIT:RISK@@` 异地顶号/验证码即刻停机）与安全存储工具 |
| `:hidden-api` | `modules/hidden-api/` | `compileOnly` Android 隐藏 API 编译存根（供特权进程调用虚拟屏与输入注入接口，单测可 Mock） |
| `:annotation-api` | `modules/annotation-api/` | DataStore 偏好设置 Schema 注解（`@PrefSchema` / `@PrefKey`） |
| `:ksp-processor` | `modules/ksp-processor/` | 编译期 KSP 代码生成器，生成类型安全的 DataStore 读写访问器 |
| `:semi-icons` | `modules/semi-icons/` | Semi Design 矢量图标资源与 `SemiIconRes` 绑定 |
| `:macrobenchmark` | `modules/macrobenchmark/` | 真机冷启动/渲染基准测试与 Baseline Profile 生成器 |
| `:testapp` | `modules/testapp/` | 横屏文本输入靶子应用，用于真机端到端验证 `InputText` 与触控注入 |
| `build-logic` | `build-logic/` | 独立 included build 约定插件（`maafw.android.*`、`maafw.pi.assets`、`maafw.agent.runtime`、`PiAssetsValidator`、`VerifyR8KeepsTask`、`GitVersion`） |

### 仓库核心目录树

```text
PetitMeow/
├── app/src/main/
│   ├── java/com/aliothmoon/maafw/
│   │   ├── accessibility/        # 无障碍手势控制器与 MediaProjection 抓帧会话
│   │   ├── ai/                   # 端侧 BYOK AI 助手（默认关闭，Keystore AES-GCM / 审批门禁 / VLM）
│   │   ├── blueprint/            # 星球蓝图包存储、三方差异对比与选址规划（BlueprintPackStore / BlueprintDiffService）
│   │   ├── bridge/               # 特权进程输入/抓帧桥接与 P0/P1 预览契约
│   │   ├── calibration/          # 51 槽位实机校准面板、AutoCornerCalibrator 与 SAF 导入导出
│   │   ├── capability/           # 无协议业务能力内核（68 工具 + 6 资源注册真源）
│   │   ├── config/               # 多服包名解析（GameServerPackageResolver）与跨端配置语义哈希
│   │   ├── cooking/ creature/ crop/  # 烹饪扫描探索桥接、生物/作物图鉴与工作台状态管理
│   │   ├── dataset/              # 12 类运行期脱敏诊断采图流控（内存内涂黑 UID 缩放后直传）
│   │   ├── map/                  # 岛屿全景地图仓库、交互画布与禁区/起跑点框选编辑器
│   │   ├── mcp/                  # 本地零依赖 Streamable HTTP MCP Server（默认关闭）
│   │   ├── overlay/              # 悬浮控制球、虚拟屏专属透明小地图与 OLED 纯黑防误触屏保
│   │   ├── privileged/ & root/   # Shizuku / Root 权限网关、UserService 守护与 Android 14+ VDM 虚拟屏
│   │   ├── project/              # PI V2 解析、三层资源加载、Ed25519 双层热更验签与模型变体扫描
│   │   ├── runner/               # MaaFramework 调度器、CpuTopologyProbe、四档硬件体检与实时指标
│   │   ├── schedule/             # 精确闹钟定时执行、跨天窗口与冷启动存活巡检
│   │   ├── telemetry/            # 双开关默认关闭自建遥测（telemetry.petitmeow.cn）与 S0.5 6 件诊断包
│   │   ├── ui/                   # Compose 界面（主页/任务/蓝图/校准/日志/统计/食谱/花朵/配肥/待办/多服广场/设置）
│   │   └── update/               # GitHub Releases（支持可选 Token + ETag 缓存）与 Mirror酱 CDK 更新器
│   └── native/                   # JNI 桥接（custom_controller.cpp、bridge_preview.cpp、preview_pacer.h 等）
├── core/                         # 纯 JVM/Android 共享内核（ObservabilitySchema、CrossEndErrorCodes、温控与风控熔断）
├── config/interface_src/         # 模块化 PI V2 声明源（meta.json、presets.json、tasks/*.json、options/*.json）
├── agent/                        # 自包含 C++20 四层 Native Agent（CMake + Ninja + CTest）
│   ├── include/petit/            # 分层公共头文件（common/、perception/、services/、blueprint/、coastal/、explore/、nav/）
│   ├── src/
│   │   ├── common/               # L0 坐标映射、25 错误码、18 类耗时追踪、TouchGuard、NEON SAT 算子与三态运动观测
│   │   ├── perception/           # L1 帧缓存、8 对 ONNX 直连 ORT、NCNN、内嵌准星/HUD 分类器、背包识别与节拍音频
│   │   ├── services/             # L2 弹窗风控守卫、手机菜单、对话、补食与工具切换服务
│   │   ├── tasks/                # L3 9 大任务域（blueprint / craft_shop / explore / fishing / flower / lifecycle / nav / routine / woodcutting）
│   │   ├── maa_agent_actions.cpp       # 60 个 CustomAction 统一注册表
│   │   └── maa_agent_recognitions.cpp  # 3 个声明式 Pipeline 薄 CustomRecognition
│   └── tests/                    # 宿主机离线单测套件与 probe_main.cpp
├── resource/                     # PI V2 资源包根（63 任务 / 8 组 / 8 预设 / 436 选项 / 15 Pipeline / 90 张 720P 模板 + 52 文件 1080P 层）
├── scripts/                      # 构建、静态门禁、模块化 interface 编译、资源打包、量化、视觉基准与 MCP stdio 代理
├── build-logic/                  # Gradle 约定插件、PI 资产校验与 R8 Keep 类核验任务
├── modules/                      # 6 个内部辅助模块（annotation-api / hidden-api / ksp-processor / macrobenchmark / semi-icons / testapp）
└── .github/workflows/            # 9 个 CI/CD、Ed25519 热更新、贡献者同步与 Mirror酱发布工作流
```

### 岛屿地图缓存落盘结构（`<piRoot>/cache/islands/<island_id>/`）

C++ `agent/src/tasks/nav/island_cache.cpp` 与 Kotlin `IslandMapRepository` 共享同一原子落盘目录（`pano_rect.png` 解码限幅 `<= 2048px` 防 OOM）：

| 文件 | 用途 |
| :--- | :--- |
| `pano_rect.png` | 经 `H_rect` 梯形校正拼接的全岛正射全景图 |
| `pano_meta.json` | 岛屿尺寸、dHash 指纹与更新时间（MCP 摘要自动剥离玩家昵称，仅返回 `has_self_player_name`） |
| `grid.bin` | 通行与代价栅格（二进制魔数 `"PMGD"`，version `1`） |
| `terrain_zones.bin` | 跨岛真浅滩与地形分区只读侧车文件（供赶海弓字形扫滩与深海隔离使用） |
| `objects.json` | 体素检测器检出的树木、果树与静态障碍清单 |
| `user_overrides.json` / `.backup.json` | 用户框选的白名单/黑名单区域、起跑点、阻挡格与单调递增 `revision`（写前自动生成原子备份，Agent 零重启热加载） |
| `calibration.json` | 单岛移动速度与镜头安全射线自动标定参数 |
| `daily_progress.json` | 按每日 `06:00`（UTC+8）重置的砍树与摇果进度账本 |
| `minimap_state.json` | 实时位姿、当前目标与规划路径快照（驱动应用内 `LiveMinimapCard` 与虚拟屏 `FloatingMinimapController`） |

## 5. 安全、防误触与隐私硬护栏

| 防护项 | 源码位置 | 执行机制 |
| :--- | :--- | :--- |
| 触点防粘连 | `agent/src/common/input/touch_guard.cpp` + `privileged/` | RAII `TouchGuard` 在退出、异常、超时或急停时必然抬起全部触点，并按 `displayId` 隔离槽位 + Android 14+ 卡死触点自愈 |
| 温控与账号风控熔断 | `core/.../ops/AutoOpsPolicy.kt`（`ThermalGuardPolicy` + `RiskPopupCircuitBreaker`） | 默认开启：电池达 `42°C` 触发 `3×` 抽帧降载、`45°C` 暂停冷却（`41.5°C` / `40.5°C` 迟滞恢复）；识别到 `@@PETIT:RISK@@`（异地顶号/验证码/账号异常）或付费确认词立即零点击阻断停机 |
| 推理线程硬上限 | `app/.../runner/CpuTopologyProbe.kt` + `agent/src/perception/onnx/coastal_ai.cpp` | 按 `/sys/devices/system/cpu/` 真实总核数锁定 ORT 线程 `<= max(1, floor(realCores * 50%))`，1 核上限时禁止双模型并发 |
| 星球蓝图安全门禁 | `app/.../capability/BlueprintTools.kt` + `agent/src/tasks/blueprint/` | 默认固定为只读 `dry_run` 预演（零触控）；`verified_batch` 实机自动施工默认受 B1/B3 标定门禁 fail-closed 拦截，仅在通过标定门禁或显式声明 `verify_island_match=false` + `conflict_policy="skip_unknown_safe_only"` 交由 L3 实时视觉标定时才允许执行 |
| 主屏防误触隔离 | `app/.../capability/VirtualDisplayTools.kt` + `overlay/FloatingMinimapController.kt` | `VIRTUAL_DISPLAY_CONTROL` 工具强制要求 `displayId > 0`，严禁在无人值守下触控主屏 `Display #0`；透明悬浮小地图仅在 `(shizuku \| root) && activeVirtualDisplayId > 0` 时挂载，无障碍模式下进程级关闭 |
| 全链路 UID 遮黑与脱敏 | `app/.../capability/UidMasker.kt` + `agent/src/common/runtime/telemetry_redact.cpp` + `tasks/craft_shop/radiant_screenshot.cpp` | C++/Kotlin 7 键同步脱敏且本地路径零明文 UID；MCP 抓图默认 `mask_uid=true`；BYOK VLM、焕彩渔获截图、游戏手机顶栏 UID、诊断面板与遥测采图均先在内存内涂黑 UID |
| 密钥加密与备份隔离 | `app/.../ai/AiSecretCipher.kt` + `res/xml/*backup*` + 通知备份白名单 | AI API Key 与 Bot 令牌经 `AndroidKeyStore` `AES/GCM/NoPadding` 加密；MCP/AI 配置排除云备份与便携导出，通知配置导出执行正向字段白名单脱敏；Webhook 推送带 SSRF 防护与有界 DNS 解析 |
| 自建遥测与 S0.5 诊断包 | `app/.../telemetry/TelemetryController.kt` + `dataset/DatasetCaptureStore.kt` + `scripts/check_arch_gates.py` | 指向自建 `telemetry.petitmeow.cn`，`telemetryEnabled` 与 `telemetryAttachScreenshots` **双开关默认关闭**（由 `check_arch_gates.py` 静态校验 + `io.sentry.auto-init="false"`）；仅开启主开关时只传脱敏指标（零截图），仅在用户单独同意二级截图开关后才允许 12 类场景内存涂黑 UID 缩放压缩直传；S0.5 6 件脱敏诊断包支持未跑任务时直接离线导出 |
| 系统代理尊重与 CI 隔离 | `scripts/check_arch_gates.py` + `.github/workflows/pr-check.yml` | 生产代码严禁出现 `Proxy.NO_PROXY`；外部与同仓 PR 一律先停在 `pr-approval` 人工审批环境，仅授予 `contents: read` 且零 Secrets 透传 |

---

**延伸阅读**：[源码构建指南](../../../BUILDING.md) · [CI / CD 工作流说明](ci-workflows.md) · [移动端资产与寻路索引](mobile-asset-and-nav-index.md) · [本地 MCP 服务指南](../user/mcp-guide.md) · [实机校准指南](../user/calibration-guide.md)
