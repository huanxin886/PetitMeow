# PetitMeow 移动端视觉资产索引与地图寻路架构

**简体中文** · [English](../../en/dev/mobile-asset-and-nav-index.md) | [返回首页](../../../README.md) · [用户手册](../user/manual.md) · [更新日志](../../../CHANGELOG.md) · [构建指南](../../../BUILDING.md)

- **基线版本**：`v0.4.13`（MaaFramework `v6.0.0`）
- **标准基准分辨率**：`1280 × 720`（横屏 16:9 后台虚拟屏统一基准；`resource_1080p/` 仅用于指定前台或 `hd_1080p` 适配场景）
- **上游算法参照**：[`architect9331/MaaPetit`](https://github.com/architect9331/MaaPetit)（只读参照）

## 1. 视觉模板、内嵌分类器与模型总览

### 1.1 现役磁盘模板与分层目录（`90` 张 720P + `52` 文件 1080P）

| 目录（相对 `resource/resource/image/`） | 720P 数量 | 资产构成与主要消费者 |
| :--- | ---: | :--- |
| `ui/` | 8 | 关闭 `X`、手机底栏邮件/设置、账号页签、橙色礼盒角标、背包飞流星/漂流星图标、回家按钮（`perception/claim_vision.cpp`、`maa_agent_recognitions.cpp`、`tasks/routine/task_open_meteors.cpp`） |
| `fishing/` | 5 | 持竿圆钮、抛竿未锁/锁中浮标、金色水滴黄钩咬钩图标及保留的轮盘钓竿图标（`services/tool_service.cpp`、`perception/bobber_vision.cpp`、`tasks/fishing/bite_detector.cpp`） |
| `exploration/` | 39 | 赶海钳/捕虫网水滴图标、草地/沙滩「拾取」胶囊、金色双环跳跃按钮、体力/快捷食物槽与随身料理包 7 张模板、中英双语烹饪与奇迹盛宴确认弹窗 20 张模板、手作台 3 张模板，以及 `planet_gift/` 自动星球赠礼 5 张模板 |
| `dialogue/` | 4 | 对话框右上角引号、奶油/金色呼吸泪滴继续箭头、剧情三点等待图标（`perception/dialogue_detector.cpp`） |
| `nav/` | 2 | 大世界追踪信标靶心与星湾 NPC 头像锚点（`perception/claim_vision.cpp`） |
| `neighbors/` | 12 | 12 位星湾友邻 `128×128` 离线头像资源（供 App 友邻目录、喜好扫描与小卡片离线展示） |
| `rhythm/` | 20 | 节拍挑战「仔细聆听/演奏」横幅、主持人 9 姿态、自由按键 `free_press_w`、曲目卡头与街市/舞台 7 张报名牌模板（`perception/rhythm_vision.cpp`、`perception/rhythm/`） |
| **720P 合计** | **90** | 另有 `resource/resource_1080p/` 覆写层共 **52 个文件**（51 张 1080P 模板 + `default_anchors.json`） |

- **永久拦截的 4 张 PC 键帽模板**（移动端无键盘键帽，由 `scripts/build-resource-pack.ps1` 硬门禁拒绝入包）：`exploration/cook_skip_esc.png`、`exploration/food_z_key.png`、`exploration/interact_f.png`（移动端由炭棕交互胶囊检测器 `detect_dark_interact_pills` + OCR 替代）、`fishing/tool_tab.png`。
- **纯 C++ 内嵌静态 INT8 分类器（零磁盘 `.onnx`）与模型清单**：
  - **内嵌常驻分类器**：4 类抛竿准星分类器 `ReticleTinyClassifier`（`agent/src/perception/reticle_tiny_classifier.cpp`，已淘汰磁盘 `reticle_cls.onnx`）与 25 类统一 HUD / 工具图标分类器 `HudIconTinyClassifier`（`agent/src/perception/hud_icon_tiny_classifier.cpp`，同时服务进游多槽位门控、鱼塘、斧头、跳跃与浅底关闭 `X`）。
  - **统一背包/花卉识别**：`BackpackItemRecognizer`（`agent/src/perception/onnx/backpack_item_recognizer.cpp`，支持 v3.2 背包 `4,072` 类与花卉 `186` 类原型库）。
  - **`manifest.json` 19 项磁盘模型**：8 对双精度视觉模型（`fish_det`、`coastal_seg`、`beach_seg`、`inland_seg_v7`、`chop_tile_seg`、`chop_viewgen_seg`、`beachcombing_det`、`beachcombing_det_crop` 的原版与 `_int8.onnx` 共 16 份）+ 3 项必需 PP-OCRv6 small（`det.onnx`、`rec.onnx`、`keys.txt`）；字节大小与 SHA-256 真源见 [`resource/manifest.json`](../../../resource/manifest.json) 与 [`THIRD_PARTY_NOTICES.md`](../../../THIRD_PARTY_NOTICES.md)。

### 1.2 初始 37 张核心基础模板的手机原生替换基线

| 分类 | 基线总数 | 已替为手机原生（`1280×720`） | 沿用 PC 模板（场景门控待补采） | 暂未接入 C++ |
| :--- | ---: | ---: | ---: | ---: |
| `ui/` | 5 | **4** | 1 | 0 |
| `fishing/` | 5 | **5**（100%） | 0 | 1（`wheel_rod_icon.png`） |
| `exploration/` | 10 | **3** | 7 | 0 |
| `dialogue/` | 4 | **3**（75%） | 1 | 0 |
| `nav/` | 2 | **2**（100%） | 0 | 1（`npc_aisashani.png`） |
| `rhythm/` | 11 | 0 | 11 | 0 |
| **合计** | **37** | **17**（45.9%） | **20**（54.1%） | **2** |

---

## 2. 核心 37 张基础模板调用点与阈值索引（`agent/src/` 真实路径）

### 2.1 `ui/`（5 张基础模板 + 3 张新增扩展模板）

| 相对路径 | 尺寸 / 通道 | 状态 | 来源样本 | `agent/src/` 调用位置 | ROI / 尺度 / 阈值 | 说明 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `ui/close_x.png` | `44×38 RGB` | 手机原生 | `03_settings.png` | `perception/claim_vision.cpp:90,93`; `tasks/lifecycle/task_recovery.cpp:185` | `close_x (1150,0,130,100)` / 5 尺度 / 灰度 CC>=0.78 | 设置/邮件/活动/地图右上关闭 `X`（实测 >=0.92，配 `hud_icon_tiny` 双尺度复核） |
| `ui/phone_mail.png` | `39×31 RGB` | 手机原生 | `21b_phone_after_mail.png` | `perception/claim_vision.cpp:97,100`; `maa_agent_recognitions.cpp:86` | `phone_dock (100,565,470,140)` / 5 尺度 / 灰度 CC>=0.74 | 手机底栏飞件箱（无「新」角标干净态） |
| `ui/phone_settings.png` | `42×42 RGB` | 手机原生 | `21b_phone_after_mail.png` | `perception/claim_vision.cpp:104,107`; `maa_agent_recognitions.cpp:87` | `phone_dock (100,565,470,140)` / 5 尺度 / 灰度 CC>=0.74 | 手机底栏设置齿轮 |
| `ui/settings_account.png` | `40×40 RGB` | 手机原生 | `03_settings.png` | `perception/claim_vision.cpp:111,114` | 左竖栏 `(20,95,100,420)` / 5 尺度 / 灰度 CC>=0.72 | 设置左侧竖排胶囊「账号」 |
| `ui/gift_badge.png` | `20×20 RGB` | PC 沿用 | N/A | `perception/claim_vision.cpp:83,86`; `maa_agent_recognitions.cpp:85` | 足迹/万象 ROI / 5 尺度 / 白丝带预筛 + HSV 橙色 + CC>=0.78 | 抓拍时无未领橙色礼盒角标，待出现可领状态时补采 |

> `ui/` 目录另新增 `ui/meteor_flying.png`、`ui/meteor_drifting.png`（调用点：`maa_agent_recognitions.cpp:102-103`、`tasks/routine/task_open_meteors.cpp:355,363`）与 `ui/return_home.png`（调用点：`tasks/lifecycle/recovery_visit_unstuck.cpp:123`、`tasks/routine/task_claim_basic.cpp:729`）。

### 2.2 `fishing/`（5 张：5 张全部为手机原生）

| 相对路径 | 尺寸 / 通道 | 状态 | 来源样本 | `agent/src/` 调用位置 | ROI / 尺度 / 阈值 | 说明 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `fishing/rod_action_icon.png` | `64×64 L` | 手机原生 | `30_holding_rod.png` | `services/tool_service.cpp:62,125`; `tasks/fishing/core/fishing_hud_probe.cpp:19,24` | `rod_action (1108,304,114,112)` / 5 尺度 / 灰度 CC>=0.62 | 右侧 `(1165,360)` 换工具圆钮（抛竿等待时隐藏，正样本 `0.992..1.000`） |
| `fishing/cast_bobber_miss.png` | `30×38 RGB` | 手机原生 | `40_bobber_hold.png` | `perception/bobber_vision.cpp:150,154` | `fish_detect (32,92,1216,493)` / 6 尺度 `0.80..1.16` / 白度高通 CC>=0.56 | 长按 `(1136,546)` 蓄力时的白色未锁定浮标 |
| `fishing/cast_bobber_hit.png` | `30×38 RGB` | 手机原生 | `81_aim_2.png` | `perception/bobber_vision.cpp:142,146` | 同上 + `ReticleTinyClassifier` 准星四分类 | 锁中鱼影弹出纯白实心椭圆环瞬间 |
| `fishing/bite_icon.png` | `26×34 RGB` | 手机原生 | `82_bite_hit.png` | `tasks/fishing/bite_detector.cpp:378,390` | `bite_search (80,40,1120,620)` / 30Hz 零缩放黄钩检测 + 8 尺度 CC>=0.78 & Sq>=0.70 | 金色水滴深棕鱼钩（独立帧 `CC=0.995, Sq=0.998`，拒收灰色信标与四角误检） |
| `fishing/wheel_rod_icon.png` | `46×46 L` | 手机原生（保留） | `29_tool_wheel.png` | 暂未引用（`services/tool_service.cpp` 走 OCR + `hud_icon_tiny`） | N/A | 展开态工具栏「钓竿」图标，保留备用 |

### 2.3 `exploration/`（10 张基础模板；目录实盘已扩至 39 张）

| 相对路径 | 尺寸 / 通道 | 状态 | 来源样本 | `agent/src/` 调用位置 | ROI / 尺度 / 阈值 | 说明 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `exploration/tongs_catch_icon.png` | `53×58 RGBA` | 手机原生 | `78a_urchin_icon.png` | `perception/exploration_vision.cpp:902,917`; `perception/tongs_catch_detector.cpp:197`; `services/tool_service.cpp:91` | `catch_search (240,100,800,460)` / 0.5× HSV 黄团 + 5 尺度 BGR+Alpha CC>=0.82 | 独立帧实测 `0.997..0.998`，水滴 Alpha 实心率 `0.690` |
| `exploration/bug_catch_icon.png` | `53×58 RGBA` | 手机原生 | `91_user_bug_1280x720.png` | `perception/exploration_vision.cpp:909,917`; `perception/tongs_catch_detector.cpp:205`; `services/tool_service.cpp:81` | 同上（与 `tongs` 同框互比防串触发） | 虚拟屏 16:9 采集，可择机替换为无损活虫原帧 |
| `exploration/pickup_text.png` | `84×36 RGB` | 手机原生 | `66a_coral_near.png` | `perception/exploration_vision.cpp:693,698` | `pickup_prompt (650,240,500,320)` / 灰度 CC>=0.86 & Sq>=0.88 | 草地与沙滩样本均 `1.000`；非「拾取」胶囊走炭棕检测 + OCR |
| `exploration/food_empty.png` | `33×30 RGB` | PC 沿用 | N/A | `perception/food_vision.cpp:224,230` | `food_slot (1118,210,94,94)` / 灰度 CC>=0.78 | 快捷食物槽清空显示叉勺占位符时补采 |
| `exploration/food_zero_mask.png` | `15×20 L` | PC 沿用 | N/A | `perception/food_vision.cpp:215,221` | `hunger_zero (1078,234,46,46)` / HSV 橙色 + CC>=0.76 | 体力耗尽为橙色 `0` 时补采 |
| `exploration/food_no_stamina.png` | `66×24 L` | PC 沿用 | N/A | `perception/food_vision.cpp:233,239` | `low_stamina_strip (585,192,110,38)` / 灰度 CC>=0.78 | 0 体力挥竿/挥钳触发「没有力气」提示条时补采 |
| `exploration/cook_skip_icon.png` | `22×21 RGBA` | PC 沿用 | N/A | `perception/exploration_vision.cpp:318`; `tasks/craft_shop/cooking_vision.cpp:402`; `tasks/craft_shop/crafting_vision.cpp:67` | `cook_skip (1080,10,180,80)` / 灰度+Alpha CC>=0.76 | 烹饪或制作过程右上角「跳过」按钮 |
| `exploration/cook_reward_continue.png` | `102×21 RGB` | PC 沿用 | N/A | `perception/exploration_vision.cpp:325`; `tasks/craft_shop/cooking_vision.cpp:408` | `BottomCenter(-110,-100,220,80)` / 灰度 CC>=0.72 | 烹饪结算底部「点击继续」（英文版配 `_en.png`） |
| `exploration/cook_reward_title.png` | `80×29 RGB` | PC 沿用 | N/A | `perception/exploration_vision.cpp:332`; `tasks/craft_shop/cooking_vision.cpp:406` | `TopCenter(-95,130,195,85)` / 灰度 CC>=0.72 | 烹饪结算顶部金色标题（英文版配 `_en.png`） |
| `exploration/cook_showcase_leaves.png` | `210×44 RGB` | PC 沿用 | N/A | `perception/exploration_vision.cpp:339`; `tasks/craft_shop/cooking_vision.cpp:403` | `BottomLeft(0,-54,225,54)` / 灰度 CC>=0.76 | 烹饪展示页左下角绿叶装饰条 |

### 2.4 `dialogue/`（4 张：3 张原生 / 1 张沿用）

| 相对路径 | 尺寸 / 通道 | 状态 | 来源样本 | `agent/src/` 调用位置 | ROI / 阈值 | 实测得分与校准说明 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `dialogue/bubble_quote.png` | `31×21 RGBA` | 手机原生 | `126b_dlg_ready.png` `@(942,495)` | `perception/dialogue_detector.cpp:48,54` | `(926,480,68,50)` / 1.0× BGR+Alpha Sq>=0.95 & CC>=0.88 | 已写入 [`coord_mapper.cpp:75`](../../../agent/src/common/runtime/coord_mapper.cpp) 与 [`default_anchors.json:170`](../../../resource/resource/presets/default_anchors.json)；9/9 正样本 `1.0000`，194 负样本 0 误报 |
| `dialogue/continue_cream.png` | `23×18 RGBA` | 手机原生 | `126b_dlg_ready.png` `@(629,687)` | `perception/dialogue_detector.cpp:58` | `dialogue_arrow (615,682,50,36)` / 1.0× Sq>=0.91 & CC>=0.72 | 实心掩膜 `opaque=0.717` 零背景渗透；独立帧 `1.0000/0.9999`，194 负样本 0 误报 |
| `dialogue/continue_gold.png` | `23×18 RGBA` | 手机原生 | `126c_dlg_gold.png` `@(629,693)` | `perception/dialogue_detector.cpp:58` | `dialogue_arrow (615,682,50,36)` / 1.0× Sq>=0.91 & CC>=0.72 | 与 `cream` 联判覆盖 12 帧呼吸周期 `12/12` 命中（最低 `Sq=0.9637, CC=0.9213`） |
| `dialogue/continue_dots.png` | `46×16 RGBA` | PC 沿用 | N/A | `perception/dialogue_detector.cpp:73,80` | `dialogue_dots (605,662,70,33)` / 1.0× Sq>=0.91 & CC>=0.75 | 仅不可跳过剧情演出出现三点等待波浪，C++ 同时配备 `dialogue_dots_geom` 几何兜底 |

手机端 `1280×720` 对话区 ROI 对照（定义于 [`agent/src/common/runtime/coord_mapper.cpp:74-80`](../../../agent/src/common/runtime/coord_mapper.cpp) 与 [`default_anchors.json:163-204`](../../../resource/resource/presets/default_anchors.json)）：

- `bubble_interior`：`(360, 535, 560, 145)`，奶油底色占比稳定在 `0.836..0.985`（阈值 `>= 0.62`）。
- `bubble_quote`：`{Anchor::BottomCenter, 286.0, -240.0, 68.0, 50.0}`，对应 720P `(926, 480, 68, 50)`。
- `dialogue_choice`：`{Anchor::CenterRight, -610.0, -232.0, 430.0, 382.0}`，对应 720P `(670, 128, 430, 382)`，避开右上 HUD、右下动作键与中央吐司条，完整覆盖右侧炭黑选项胶囊。
- `dialogue_text`：`{Anchor::BottomCenter, -315.0, -200.0, 625.0, 145.0}`，对应 720P `(325, 520, 625, 145)`，完整容纳手机端 3 行对话文字并集 `(340, 536, 430, 112)`。

### 2.5 `nav/` 与 `rhythm/`（2 张导航 + 11 张基础节拍模板）

| 相对路径 | 尺寸 / 通道 | 状态 | `agent/src/` 调用位置 | ROI / 阈值与说明 |
| :--- | :--- | :--- | :--- | :--- |
| `nav/beacon_bullseye.png` | `32×32 RGB` | 手机原生 | `perception/claim_vision.cpp:1093,1098` | `beacon_search (20,40,1240,610)` / 0.5× 粗搜 + 1.0× 椭圆掩膜 CC>=0.82 |
| `nav/npc_aisashani.png` | `64×64 RGB` | 手机原生（保留） | 暂未接入 C++ | 采自地图底栏第 5 格 `(594,602)`，保留供地图 NPC 定位扩展 |
| `rhythm/banner_listen.png` | `256×46 RGBA` | PC 沿用 | `perception/rhythm_vision.cpp:79,86` | `rhythm_banner (500,176,280,58)`，「仔细聆听」阶段横幅 |
| `rhythm/banner_play.png` | `148×46 RGBA` | PC 沿用 | `perception/rhythm_vision.cpp:82,87` | `rhythm_banner (500,176,280,58)`，「演奏」阶段横幅 |
| `rhythm/host_{idle_1,idle_2,a,a_on,d,d_on,w,w_in,w_on}.png`（9 张） | `140×180 RGB` | PC 沿用 | `perception/rhythm_vision.cpp:91-99` | `rhythm_host (570,330,140,180)`，节拍挑战现已同步接入 24 首内置谱面音频识别与 `free_press_w.png` 自由按键检测 |

---

## 3. 游戏内手机 18-App + 5-Dock 实测坐标（`1280×720` 虚拟屏）

游戏手机面板机身范围为 `x=126..591, y=12..710`，左上关闭 `X` 中心 `(72,62)`（框 `(53,43,54,52)`），4 列图标中心横坐标依次为 `x = 198 / 305 / 412 / 519`。**严禁发送 Android `keyevent 4`（返回键）**，否则会直接终止 Unity 游戏进程。

### 3.1 18-App 网格坐标

| 行列位置 | 应用名称 | 720P 坐标（顶态 / 滚到底态） | 实采状态 | 关闭方式与运行期注意事项 |
| :--- | :--- | :--- | :--- | :--- |
| Row 1 Col 1 | `奇物商城` | 顶 `(198,192)` | 已实采（5 页签） | 含付费商品，`OverlayGuard` 与 `PetitSafeClaimButtonReco` 遇付费词零点击阻断 |
| Row 1 Col 2 | `星海唤舟` | 顶 `(305,192)` | 已实采 | 抽卡入口，自动化流程严禁触发抽卡消耗 |
| Row 1 Col 3 | `活动中心` | 顶 `(412,192)` | 已实采（8 页签） | 推荐 4 胶囊 + 发现 4 胶囊，右上关闭 `(1212,46)` |
| Row 1 Col 4 | `络米足迹` | 顶 `(519,192)` | 已实采 + 复核 | 右上关闭 `(1212,47)`；支持整点/半小时定时批量领取 |
| Row 2 Col 1 | `万象收藏` | 顶 `(198,316)` | 已实采 + 复核 | 右上关闭 `(1212,47)`；`PetitAlbumSync` 完成后必须连退子页与手机菜单回大世界 HUD |
| Row 2 Col 2 | `穿搭` | 顶 `(305,316)` | 已实采 | 首次进入有「妆发」引导高亮 |
| Row 2 Col 3 | `友呼` | 顶 `(412,316)` | 已实采（2 页签） | 星空过客 / 星空好友；平时无红绿接听键 |
| Row 2 Col 4 | `星湾` | 顶 `(519,316)` | 已实采 | 对应大世界右上 HUD `(1060,51)` |
| Row 3 Col 1 | `问田` | 顶 `(198,445)` / 底 `(198,266)` | 已实采 | 奶油底界面（已纳入对话检测负样本集） |
| Row 3 Col 2 | `星订单` | 顶 `(305,445)` / 底 `(305,266)` | 已实采 | 点击 `(1210,48)` 关闭后会**直接退回大世界**（不回手机菜单） |
| Row 3 Col 3 | `备忘录` | 顶 `(412,445)` / 底 `(412,266)` | 已实采 | 大世界左侧备忘录追踪栏已加入 `PhoneMenuTrackerExclude` 防误判 |
| Row 3 Col 4 | `小栖地` | 顶 `(519,445)` / 底 `(519,266)` | 已实采 | 点击 `(1210,48)` 关闭后会**直接退回大世界** |
| Row 4 Col 1 | `创想卡集` | 底 `(198,392)` | 已实采 | 奶油底界面负样本 |
| Row 4 Col 2 | `地图` | 底 `(305,392)`（中段 `(282,570)`） | 已实采 | 展开动画 `>1.2s`，脚本需等待约 `2.0s` 再采样 |
| Row 4 Col 3 | `生活指南` | 底 `(412,392)` | 已实采 | 奶油底界面负样本 |
| Row 4 Col 4 | `相机` | 底 `(519,392)` | 已实采 | 首次引导需先点左侧镜头栏 `(80,362)`，再点右上 `(1230,44)` 退出 |
| Row 5 Col 1 | `相册` | 底 `(198,516)` | 已实采 | 游戏内置相册页 |
| Row 5 Col 2 | `脱离` | 底 `(305,516)` | 常规禁点 | 强制脱离卡死传送，仅限二级脱困状态机显式调用 |

### 3.2 底部 5-Dock 栏坐标（框 `(158,612,400,83)`）

| 槽位 | 图标名称 | 720P 中心坐标 | 状态 | 界面细节与安全边界 |
| :---: | :--- | :--- | :--- | :--- |
| 1 | `设置` | `(200,650)` | 已实采（5 子页） | 左竖栏 `x=70`：`控制(157)` / `画面(231)` / `声音(300)` / `语言(369)` / `账号(436)`；关闭 `(1212,46)`；Android 画面设置共 13 项，无独立帧率开关 |
| 2 | `公告` | `(278,650)` | 已实采（2 页签） | 关闭 `(1090,95)` |
| 3 | `客服` | `(358,650)` | 跳过 | 外部 WebView 页面，自动化不触碰 |
| 4 | `邮件` | `(436,650)` | 已实采 | 飞件箱；关闭 `(1212,46)` |
| 5 | `切换/登出` | `(518,650)` | **严禁点击** | 防止清除当前账号登录态 |

全局日常刷新整点为每日 **06:00**（UTC+8，日内刷新点 `00 / 06 / 10 / 16 / 18 / 22` 时）。

---

## 4. 地图与寻路子系统对照（PC `MaaPetit` vs Android `PetitMeow`）

| 子系统 | PC `MaaPetit` 参照实现 | Android `PetitMeow` C++20 现役实现（`agent/src/`） | 当前状态 |
| :--- | :--- | :--- | :--- |
| **大地图拼接与定位** | `MapViewSession`、`detect_map_player_arrow`、`IslandPanoramaCache`、`CoastDeadReckoner` | `tasks/nav/`：`flat_grid` 最大放大拼接 + 线性光阴影校正 + BPP `208×144` 地形融合 + `IslandPanoramaCache` + 单次亚像素标定 + 4 叉堆 A\* / 双层 EDT 障碍净空 + `SpotTour` 加权选点与有向 `2-opt/Or-opt` 路径规划 | 已上线 |
| **手机端开图入口** | 键盘 `M` 键 | 左上手机钮 `(62,34)` -> 地图 `(282,570)` / `(305,392)`；底栏页签「友邻 `(152,497)` / 设施 `(302,497)` / 房屋 `(448,497)`」；NPC 卡「寻找」`(1101,499)`；右上关闭 `(1212,46)` | 已完成测绘 |
| **实时小地图与禁区编辑** | 无客户端小地图 | 应用内 `LiveMinimapCard` / `IslandMapEditorScreen`（支持框选禁区与标注任务开始点）+ 虚拟屏专属 `FloatingMinimapController`（硬守卫 `(shizuku \| root) && activeVirtualDisplayId > 0`） | 已上线 |
| **摇杆、转镜与抛竿控制** | Win32 `WASD` + 鼠标相对位移 | `tasks/explore/virtual_joystick.cpp`（多指触控 + 无障碍单指降级）、`<=650 px/s` 恒速转镜 + `PETIT_DISPLAY_SHORT_SIDE` 物理短边 DPI 补偿、全屏抛竿拖拽（`max_stick_radius_720=420`）+ `v040_adaptive` 全时段自适应抛竿 | 已上线 |
| **白线砍树、铺路与六池/鱼塘** | 白线砍树、铺路材质分类、沿线鱼塘 + `inland_seg` | `tasks/woodcutting/`（白线 + 低视角 `chop_viewgen_seg` + 果园选树 + 独立拾取 `task_woodcut_pickup.cpp`）、`tasks/fishing/paving.cpp`（7 类昼夜路面）、`tasks/fishing/task_pond.cpp`（`inland_seg_v7` + `hud_icon_tiny`）与 `tasks/fishing/six_pond/`（全天候掩膜 + SDF 双排六池连钓 + 可选极速抛竿） | 已上线 |
| **海岸巡海、赶海与卡滞自愈** | 光流 + ORB 里程计 + 桥钓 IPM+SIFT | `tasks/fishing/patrol/` 与 `tasks/explore/`：`beach_seg` 浅滩隔离、`terrain_zones.bin` 跨岛真浅滩分类与弓字形三模式扫滩、15 类 `beachcombing_det*` 多帧预判、大码头中心线 Dijkstra 脱困，以及统一三态运动观测卡滞引擎（`common/vision/motion_observability.cpp`） | 已上线 |
| **星球蓝图建设** | 无 | `tasks/blueprint/` + `capability/BlueprintTools.kt`（14 项 MCP 工具）：默认只读 `dry_run` 预演；`verified_batch` 受 B1/B3 标定门禁保护，支持显式授权 L3 实时视觉标定后执行 29 色道路/白线印章与四阶段地形水体自动施工（`blueprint_live_runner.cpp`） | 已上线（默认只读门禁） |

---

**相关文档**：[系统架构导览](architecture.md) · [CI / CD 工作流说明](ci-workflows.md) · [源码构建指南](../../../BUILDING.md) · [实机校准指南](../user/calibration-guide.md)
