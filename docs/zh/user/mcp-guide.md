# 手机端本地 MCP 服务使用指南

**简体中文** · [English](../../en/user/mcp-guide.md) | [返回首页](../../../README.md) · [用户手册](manual.md) · [后端配置](setup-backends.md) · [实机校准](calibration-guide.md) · [远程控制与通知](qqbot-guide.md)

星布喵内置了一个零第三方网络库依赖的纯本地 MCP（Model Context Protocol）Streamable HTTP 服务（包路径 `com.aliothmoon.maafw.mcp`）。开启后，电脑上的 Claude Code、Codex、Cursor 等支持 MCP 的开发工具可以通过 `adb forward` 回环隧道直连手机，直接复用星布喵已经绑好的 Shizuku / Root / 无障碍后端与 `1280×720` 后台虚拟屏，帮你查日志、批量改任务参数、校准模板，或是给岛屿做零触控的星球蓝图差分预演。

> [!IMPORTANT]
> **MCP 服务与手机端内置 BYOK AI 助手完全独立**：两者仅在代码层共用无协议的底层能力注册表 `capability/`，互不依赖。MCP 服务 **默认关闭、零外网请求、不内置也不调用任何大模型 API**；它的端口和令牌单独存在 `SharedPreferences("petit_mcp_settings")`，不会随普通配置导出，也不会被系统云备份同步走。

---

## 1. 能力概览（68 个工具 + 6 个只读资源）

68 个工具按风险划分为三档独立开关。打开 MCP 总开关后，默认只放行第 1 档只读工具；第 2 档配置写入和第 3 档虚拟屏触控默认关闭，在设置页随点随开，**热切换立即生效，不用重启端口**。

### 1.1 只读诊断档 `READ_ONLY`（20 个工具，默认开启）

| # | 工具名 | 作用与返回内容 |
| ---: | :--- | :--- |
| 1 | `get_setup_status` | 读取应用版本、运行阶段、当前后端、已开权限档、虚拟屏就绪态、激活方案与前置检查结果 |
| 2 | `list_tasks` | 列出面向玩家的公开任务清单（屏蔽 `developer*` 内部组，单独放行 `PetitInspectUI`） |
| 3 | `get_task_options` | 查询指定任务的参数 schema、可选分支、默认值与当前生效值 |
| 4 | `read_manual` | 按章节读取内置离线手册与权限档统计 |
| 5 | `list_config_backups` | 按时间倒序列出自动配置快照（最多保留最近 20 份） |
| 6 | `read_recent_logs` | 读取经过过滤、去重和 `TelemetryScrubber` 全量脱敏的近期运行日志 |
| 7 | `list_error_snapshots` | 按时间倒序列出 `on_error/` 与 `mcp_captures/` 下的本地脱敏截图及元信息 |
| 8 | `verify_runtime_health` | 校验 `libpetit_agent.so`、MaaFramework 原生库、51 张模板、ONNX 模型 SHA-256 与遥测关闭状态 |
| 9 | `get_task_status` | 非阻塞轮询当前任务或队列的执行阶段、耗时、历史记录与脱敏进度 |
| 10 | `get_session_overrides` | 查看当前内存中临时挂载的 `pipeline_override` 热覆盖项 |
| 11 | `get_device_and_backend_info` | 读取机型、Android API、物理分辨率与挖孔安全区 insets、后端连接态、电量（`battery_pct` / `battery_charging`）与前台服务状态 |
| 12 | `get_anchor_overrides` | 查询 18 个点位 + 33 个 ROI 的 `1280×720` 默认值、当前屏幕换算像素与 `overrides/` 实机覆写值 |
| 13 | `list_cached_islands` | 列出 `<piRoot>/cache/islands/` 下已建图的岛屿缓存（显示名、树木与对象计数、`revision` 版本号、框选区数量、更新时间） |
| 14 | `get_island_map_summary` | 查询指定 `island_id` 的树种统计、白/黑名单生效树数、今日已砍进度、步速标定常量与实时位姿（自动省去角色名明文，仅返回布尔值 `has_self_player_name`） |
| 15 | `export_diagnostic_bundle` | 打包导出 S0.5 标准 6 件套脱敏诊断包（`manifest.json`、`summary.txt`、`events.jsonl`、`progress.json`、`display.json`、`config.redacted.json`），未跑过任务也能随时导出 |
| 16 | `inspect_resources` | 盘点当前 PI 资源包版本、已装 FP32/FP16/INT8 模型变体、模板清单与完整性状态 |
| 17 | `blueprint_list_packs` | 列出本地已导入的星球蓝图包及当前激活包（只读） |
| 18 | `blueprint_inspect_pack` | 查看指定星球蓝图包的元数据、图元明细与 `KEEP` 保护区矩形（只读） |
| 19 | `blueprint_diff_and_plan` | 离线执行星球蓝图三方差分、`KEEP` 保护区校验、8 态进度统计与拓扑分批预演（纯离线零触控） |
| 20 | `blueprint_list_materials` | 列出全部 29 种星球铺路材质与 15 种白线印花（含匹配 RGB、色系分组、CSV 编码，支持关键词过滤） |

### 1.2 配置与资产写入档 `CONFIG_WRITE`（24 个工具，默认关闭）

所有落盘写操作在修改前都会自动生成快照备份，参数校验不过关直接整批回滚拒绝写入。

| # | 工具名 | 作用与安全约束 |
| ---: | :--- | :--- |
| 21 | `set_task_enabled` | 勾选或取消指定任务（写前自动备份） |
| 22 | `add_task` | 向方案页插入公开任务（支持指定插入下标与初始参数） |
| 23 | `remove_task` | 从方案页移除指定任务实例（写前自动备份） |
| 24 | `reorder_tasks` | 按完整实例 ID 列表重排任务执行顺序（缺项、重项或含未知 ID 直接拒写） |
| 25 | `set_task_option` | 校验并修改单个任务的指定选项值 |
| 26 | `set_page_loop` | 配置方案队列循环规则（`enabled` / `count` / `interval_secs` / `stop_on_error`） |
| 27 | `apply_task_config_batch` | 原子批量执行 `1..50` 步配置变更；先在深拷贝上全量校验，任一步报错零落盘，全过只留 1 份备份 |
| 28 | `restore_config_backup` | 按严格文件名正则校验并恢复历史配置备份（恢复前先自动备份当前状态） |
| 29 | `manage_session_overrides` | 增删查清内存态 `pipeline_override` 临时热覆盖（最多 64 条，重启即清） |
| 30 | `reload_runtime` | 空闲态下重验 `interface.json`、热重载资源包并刷新离线 OCR 会话 |
| 31 | `set_anchor_override` | 原子写入单个点位或 ROI 校准覆写（强校验 `Anchor` 枚举与 720P 边界） |
| 32 | `reset_anchor_overrides` | 按单键、模块或全量重置校准覆写（重置前自动备份） |
| 33 | `manage_redeem_codes` | 查询、追加、删除或清空自定义兑换码（自动与内置码去重并返回脱敏摘要） |
| 34 | `set_map_overrides` | 原子更新指定缓存岛屿的 `user_overrides.json`（黑白名单框、单树排除/强砍、重置误检、清选区），写前自动存一份 `user_overrides.backup.json` 并自增 `revision++` 触发 Agent 热重载 |
| 35 | `manage_resources` | 切换或恢复内置资源包变体并核验部署状态 |
| 36 | `blueprint_upsert_pack` | 创建或更新本地 `world-cell-v1` 星球蓝图包定义 |
| 37 | `blueprint_import_pack_json` | 校验 JSON 载荷并导入为本地星球蓝图包 |
| 38 | `blueprint_set_active_pack` | 切换当前激活的星球蓝图包 |
| 39 | `blueprint_delete_pack` | 删除指定的本地星球蓝图包 |
| 40 | `blueprint_replace_material` | 批量替换蓝图内的铺路材质/色系，或按 CIELAB DE2000 / `tileArt` RGB 自动映射成账号已解锁材质（严保 `KEEP` 区并重排 `3×3` 笔刷） |
| 41 | `blueprint_import_road_plan` | 导入电脑端 `island-roads-v1` JSON 或 `tileArt` CSV 铺路图，按最优 `3×3` 笔刷编译为 `world-cell-v1` 蓝图包 |
| 42 | `blueprint_set_position` | 按 `top_left` 或 `center` 对齐把整套蓝图平移重锚到指定 `(anchor_gx, anchor_gz)`（目标格、范围与 `KEEP` 区同步平移） |
| 43 | `blueprint_auto_plan_site` | 扫描缓存岛屿 BPP 地形与高程栅格，在指定象限自动挑出最平坦开阔的建址并输出整平评估（可选一键应用到推荐坐标） |
| 44 | `blueprint_extract_region` | 从实机游戏 UBLK 缓存或岛屿 BPP 地形 1:1 反向提取指定区域的现成多层蓝图（高程、水体、路面材质与定向白线印花），方便复刻平移 |

### 1.3 虚拟屏控制与视觉探针档 `VIRTUAL_DISPLAY_CONTROL`（24 个工具，默认关闭）

> [!WARNING]
> 本档位默认硬锁后台虚拟屏 `MaaFwVirtualDisplay`（`displayId > 0`），**严禁在无人看守时操控手机物理主屏 `Display #0`**。所有抓帧工具默认 `mask_uid=true`，在内存里先把右下角 UID 区域（`1010..1280, 675..720`）涂黑再输出。无障碍前台模式仅支持单指手势，调用 `game_multi_touch` 会直接返回 `unsupported_backend`。

底层 C++ 离线探针（`libpetit_agent.so --probe` / 宿主机 `petit_probe`）同步支持 **8 项离线视觉分析**：`inspect_water_vision`、`inspect_coastal_ai`（8 对双精度视觉 ONNX 模型离线推理诊断）、`match_template_region`、`sample_region_colors`、`detect_incoming_call`、`detect_game_state`、`test_template` 与 `nav_detect`（支持 `objects | arrow | dhash | all` 四种模式）。

| # | 工具名 | 作用与安全约束 |
| ---: | :--- | :--- |
| 45 | `get_virtual_display_status` | 查询后台虚拟屏 `displayId`、分辨率/DPI、目标游戏安装态与顶层 Activity |
| 46 | `capture_game_screen` | 抓取虚拟屏单帧画面（默认遮黑右下角 UID，可选叠加坐标网格 `draw_grid`、切 `jpeg` 压缩与返回 `inline_base64` 图像块） |
| 47 | `move_camera` | 从右侧安全区 `(660, 290)` 按限幅拆段平滑拖动镜头（支持传像素 `dx`/`dy` 或角度 `degrees`） |
| 48 | `game_click` | 按 `1280×720` 归一化坐标执行点击或定时长按（`try/finally` 保证异常必抬手） |
| 49 | `run_task_entry` | 同步阻塞执行单个公开任务（`5..300s` 超时保护） |
| 50 | `start_task` | 异步启动单个公开任务（超时范围 `10..28800s`） |
| 51 | `start_task_queue` | 异步顺序执行 `1..20` 项任务队列（支持设循环次数与起始下标） |
| 52 | `stop_task` | 平滑停止当前正在跑的任务或队列并释放触点 |
| 53 | `restart_task` | 停掉旧任务 + 可选执行 `reload_runtime` + 重新拉起指定任务或当前方案 |
| 54 | `inspect_water_vision` | 调 C++ 探针做单帧海岸/河道水面分割、鱼影检测与沙滩采集物识别 |
| 55 | `ocr_game_region` | 用内置 PP-OCRv6 离线识别指定区域文字（自动剔除右下角 UID 框并脱敏） |
| 56 | `sample_region_colors` | 统计指定 ROI 的 BGR/HSV 均值极值、通道比差、奶油气泡色占比与炭棕交互胶囊色占比 |
| 57 | `match_template_region` | 在指定区域跑多尺度模板匹配（同时输出 `CCoeffNormed` 与 `1-SqDiffNormed` 分数） |
| 58 | `detect_game_state` | 单帧全状态快检（对话、气泡、交互胶囊、跳跃标、咬钩标、捕虫/钳子标、浮标、零体力、友呼来电、鱼影） |
| 59 | `manage_virtual_display` | 创建、重建、关闭 `MaaFwVirtualDisplay`，或在虚拟屏内拉起、切回、强停目标游戏包 |
| 60 | `game_joystick_move` | 控制左下摇杆 `(266, 523)` 按角度、8 方位或 `dx,dy` 持续走位（可选联动跳跃） |
| 61 | `game_swipe` | 单指平滑插值滑动（`try/finally` 保证抬手） |
| 62 | `game_hold_and_capture` | 按住指定坐标蓄力不放的同时抓拍画面（专治钓鱼抛竿瞄准圈、潜行等按住才出现的 UI 采样） |
| 63 | `game_multi_touch` | 受限双指捏合缩放手势（占用触点槽 `0/1`，单次上限 `<= 2s`） |
| 64 | `game_input_text` | 向虚拟屏内已获焦点的游戏输入框注入文本（自动校验目标包名防串窗，可选收起 Unity 底部输入条，日志脱敏） |
| 65 | `capture_burst_frames` | 高速连拍或条件触发抓帧（单次 `2..20` 帧，默认遮黑 UID） |
| 66 | `crop_and_test_template` | 从抓拍帧裁剪候选小图，当场在正/负样本帧上跑 C++ 匹配打分，达标后可选直存 `overrides/images/` |
| 67 | `wait_for_ui_state` | 服务端轮询等待指定 OCR 文本、模板命中、画面静止或 `detect_game_state` 条件成立（`1..30s`） |
| 68 | `blueprint_dispatch_build` | 派发星球蓝图任务（实验性保护：支持零触控 `dry_run` 预演；`verified_batch` 自动落指施工当前受 B1/B3 实机视觉标定门禁 fail-closed 硬拦截，固定返回 `zero_touch_guaranteed` / `calibration_gate_blocked`） |

### 1.4 只读 MCP Resources（6 个）

| 资源 URI | MIME 类型 | 返回内容 |
| :--- | :--- | :--- |
| `petitmeow://status` | `application/json` | 等同调用 `get_setup_status` |
| `petitmeow://tasks` | `application/json` | 等同调用 `list_tasks` |
| `petitmeow://anchors` | `application/json` | 等同调用 `get_anchor_overrides`（18 点位 + 33 ROI） |
| `petitmeow://templates` | `application/json` | 内置 51 张模板与 `overrides/images/` 自定义覆写清单 |
| `petitmeow://manual` | `text/markdown` | 内置用户手册与校准指南汇总文本 |
| `petitmeow://blueprints/active` | `application/json` | 当前激活的星球蓝图包摘要与只读差分规划状态 |

---

## 2. 电脑端真机接入步骤

仓库自带零第三方依赖的纯 Python 3 标准库 stdio 代理脚本 [`scripts/mcp/petitmeow_mcp_proxy.py`](../../../scripts/mcp/petitmeow_mcp_proxy.py)，不用 `pip install` 任何包。该代理会自动绕过电脑系统 HTTP 代理、禁绝 3xx 重定向、剥离 `Origin` 头，并对标准错误流输出做令牌脱敏。

### 2.1 推荐方案：`adb forward` 本机回环隧道

手机端保持 **「局域网 LAN 绑定」关闭**，服务端只监听手机回环地址 `127.0.0.1:18421`，所有报文走 USB / 无线 ADB 隧道直通，同 Wi-Fi 下的其他设备完全扫不到端口。

1. 在手机星布喵进入 **「设置 → MCP 服务」**，打开总开关并点 **复制令牌**（64 位小写十六进制字符串）；
2. 在 Claude Code、Cursor 或 Codex 的 MCP 配置文件中填入以下模板（手机设置页也支持一键复制现成 JSON）：

```json
{
  "mcpServers": {
    "petitmeow-mobile": {
      "command": "python",
      "args": [
        "scripts/mcp/petitmeow_mcp_proxy.py",
        "--adb-forward",
        "--local-port",
        "18421",
        "--remote-port",
        "18421",
        "--token-env",
        "PETITMEOW_MCP_TOKEN"
      ],
      "env": {
        "PETITMEOW_MCP_TOKEN": "<粘贴你复制的64位hex令牌>"
      }
    }
  }
}
```

- 电脑同时插了多台安卓设备或模拟器时，在 `args` 里追加 `"--serial", "<设备序列号>"`；
- `adb` 没加进系统 `PATH` 时，追加 `"--adb-path", "C:/platform-tools/adb.exe"`。

### 2.2 备选方案：受信任私有局域网 LAN 直连（需手动开启）

> [!CAUTION]
> 打开局域网绑定后，手机会监听 `0.0.0.0:18421` 且走明文 HTTP。**只允许在家里自己的路由器下临时调试使用，严禁在校园网、酒店、咖啡馆等公共 Wi-Fi 开启**。用完随手关掉 LAN 开关并点一次「轮换令牌」。

1. 在手机「设置 → MCP 服务」打开 **局域网 LAN 绑定** 并确认风险提示，记下状态栏显示的手机局域网 IPv4（如 `192.168.1.42`）；
2. 将客户端配置中的 `--adb-forward` 参数组换成直连 URL：

```json
{
  "mcpServers": {
    "petitmeow-mobile": {
      "command": "python",
      "args": [
        "scripts/mcp/petitmeow_mcp_proxy.py",
        "--url",
        "http://192.168.1.42:18421/mcp",
        "--token-env",
        "PETITMEOW_MCP_TOKEN"
      ],
      "env": {
        "PETITMEOW_MCP_TOKEN": "<粘贴你复制的64位hex令牌>"
      }
    }
  }
}
```

### 2.3 接入后的典型三步工作流

把仓库内的 [`ai/skills/petitmeow-setup/SKILL.md`](../../../ai/skills/petitmeow-setup/SKILL.md) 放进你本地 AI 客户端的 skills 目录后，AI 会自动遵守以下安全排障套路：

1. **只读摸底**：先调 `get_setup_status`、`verify_runtime_health` 与 `read_recent_logs`，确认 Shizuku/Root 已连上、8 对视觉模型哈希完好，定位上一轮卡在哪个动作节点；
2. **原子改配或蓝图预演**：按需打开手机端 `CONFIG_WRITE` 开关，用 `apply_task_config_batch` 一次性改完抛竿策略、足迹统一时间和做菜品质护栏（生成单份备份可随时 `restore_config_backup` 回退）；或者调 `list_cached_islands` + `blueprint_import_road_plan` + `blueprint_diff_and_plan` 做零触控的 8 态蓝图差异预演；
3. **后台虚拟屏验帧**：需要实机试跑时再打开 `VIRTUAL_DISPLAY_CONTROL`，调 `manage_virtual_display` 确保游戏在 `displayId > 0` 的 `1280×720` 虚拟屏内，配合 `start_task`、`capture_game_screen`（自动涂黑 UID）与 `detect_game_state` 验证识别效果。

---

## 3. HTTP 协议端点与 6 道安全门禁

服务端协议版本为 `2025-03-26`（MCP Streamable HTTP / JSON-RPC 2.0），服务端名称 `petitmeow-mobile-mcp`。

| 请求方法与路径 | 用途 |
| :--- | :--- |
| `POST /mcp` | JSON-RPC 2.0 主入口：处理 `initialize`、`ping`、`notifications/initialized`（返回 `202 Accepted`）、`tools/list`、`tools/call`（支持 `text` 与 `image` base64 复合块及 `isError`）、`resources/list`、`resources/read` |
| `GET /mcp/v1/health` | 鉴权通过后返回运行健康摘要 `{"ok":true,"version":"...","port":...,"bind_host":"...","lan_opt_in":...,"tiers":[...]}` |
| `GET /mcp/v1/tools` | 鉴权通过后返回当前已开启权限档放行的工具摘要数组 |

每条 HTTP 请求按固定顺序过 6 道硬门禁，任一不满足立即断连：

1. **零容忍拦截 `Origin` 头**：只要携带 `Origin` 请求头（不区分大小写）一律回 `403 Forbidden`，防止浏览器网页通过 DNS Rebinding 或跨站请求调用本地接口。
2. **`Host` 严格白名单**：默认只认 `127.0.0.1:<port>`、`localhost:<port>`、`[::1]:<port>`；仅在显式开启 `lanOptIn=true` 时额外放行手机当前活跃局域网卡的 IPv4 `<lan_ip>:<port>`，其余一律 `403 Forbidden`。
3. **256-bit Bearer 常量时间校验**：令牌强制 64 位小写 hex，用 `MessageDigest.isEqual` 做定长字节比对，防计时侧信道猜解；失败回 `401 Unauthorized` + `WWW-Authenticate: Bearer`，日志与响应绝不回显令牌原文。
4. **防请求走私与报文限流**：同时带 `Transfer-Encoding` 和 `Content-Length` 直接拒收；请求头上限 `16 KiB`（超限回 `431`），请求体上限 `2 MiB`（超限回 `413`），单连接读超时 `SO_TIMEOUT = 15s`，有界工作线程池满载回 `503`。
5. **禁重定向与无缓存响应头**：服务端与 Python 代理双向禁止任何 HTTP 3xx 重定向；全部响应强制附带 `Cache-Control: no-store`、`X-Content-Type-Options: nosniff`、`Connection: close`。
6. **敏感剪贴板与一键轮换**：UI 界面默认掩码显示令牌（仅露首尾各 4 位）；在 Android 13+ 点复制时自动打上 `EXTRA_IS_SENSITIVE` 隐私剪贴板标记；点「轮换令牌」后旧令牌当场失效（`401`），通知栏常驻一键「停止 MCP」按钮。

---

## 4. 备份隔离、后台保活与代理自测

- **云备份与换机迁移硬排除**：MCP 令牌落在 `shared_prefs/petit_mcp_settings.xml`，已在 [`app/src/main/res/xml/backup_rules.xml`](../../../app/src/main/res/xml/backup_rules.xml)（API <= 30）和 [`app/src/main/res/xml/data_extraction_rules.xml`](../../../app/src/main/res/xml/data_extraction_rules.xml)（API 31+ 的 `cloud-backup` 与 `device-transfer`）中显式 `<exclude>`。如果你手动压缩 `Android/data/io.github.huanxin886.petitmeow/files/` 发给别人排查问题，记得先删掉临时抓帧目录 `mcp_captures/` 与配置备份目录 `ai-backups/`。
- **独立保活服务与 Android 14+ 降级**：MCP 开启期间由独立的轻量前台服务 `McpControlBridgeService`（`foregroundServiceType="specialUse"`）维持端口存活，不跟任务执行服务绑死。若在 Android 14+ 后台被系统 `appop` 策略拦下前台服务启动，应用不会闪退，会自动降级为「仅星布喵进程存活期间监听」并在设置页挂出提示徽章。
- **端口修改与代理脚本自测**：默认端口 `18421` 被占用时，可在设置页改成 `1024..65535` 内的任意空闲端口（同步改掉客户端 `--remote-port` 或 `--url`）。电脑端可用以下命令跑一遍代理脚本单元测试：
  ```bash
  python -m unittest scripts/mcp/test_petitmeow_mcp_proxy.py
  ```
