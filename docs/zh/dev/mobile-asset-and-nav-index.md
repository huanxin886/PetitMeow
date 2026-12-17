# PetitMeow 手机端全量图标资源索引与地图寻路架构报告

**简体中文** · [English](../../en/dev/mobile-asset-and-nav-index.md) | [返回首页](../../../README.md) · [用户手册](../user/manual.md) · [更新日志](../../../CHANGELOG.md) · [构建指南](../../../BUILDING.md)

> 更新日期：2026-12-14 | 基准分辨率：`1280 × 720`（横屏 16:9，支持 720P + 1080P 双层资源，Android 后台虚拟屏 `MaaFwVirtualDisplay`）
> 只读参照基准：[`architect9331/MaaPetit`](https://github.com/architect9331/MaaPetit)（未作任何修改）

## 1. 图标与模板资源总览

| 分类 | 总数 | 已替换为手机原生（`1280×720`） | 仍沿用 PC 模板（场景门控待补采） | 孤儿（C++ 未引用） |
| :--- | ---: | ---: | ---: | ---: |
| `ui/` | 5 | **4** | 1 | 0 |
| `fishing/` | 5 | **5**（100% 完成） | 0 | 1（`wheel_rod_icon.png`） |
| `exploration/` | 10 | **3** | 7 | 0 |
| `dialogue/` | 4 | **3**（75% 完成） | 1 | 0 |
| `nav/` | 2 | **2**（100% 完成） | 0 | 1（`npc_aisashani.png`） |
| `rhythm/` | 11 | 0 | 11 | 0 |
| **合计** | **37** | **17**（45.9%） | **20**（54.1%） | **2** |

- **故意剔除的 PC 键帽模板（4 张，Android 无键盘键帽）**：`exploration/cook_skip_esc.png`、`exploration/food_z_key.png`、`exploration/interact_f.png`（手机端由炭棕交互胶囊快速检测器 `detect_dark_interact_pills` 替代）、`fishing/tool_tab.png`。
- **模型与数据文件（7 视觉模型 × 双精度 = 14 份非 OCR `.onnx` + 3 份 OCR 资产，全部内置就绪）**：
  - 钓鱼与海岸：`model/detect/fishing/fish_det.onnx`（v8 FP16-B，`6,404,834 B`）+ `fish_det_int8.onnx`（`3,921,885 B`）、`model/coastal/coastal_seg.onnx`（`7,650,710 B`）+ `coastal_seg_int8.onnx`（`2,349,824 B`）、`model/coastal/reticle_cls.onnx`（`224,536 B`）+ `reticle_cls_int8.onnx`（`71,470 B`）、`model/coastal/beach_seg.onnx`（`8,089,795 B`）+ `beach_seg_int8.onnx`（`2,463,175 B`）。
  - 内陆与赶海：`model/inland/inland_seg.onnx`（`7,650,710 B`）+ `inland_seg_int8.onnx`（`2,597,763 B`）、`model/detect/beachcombing/beachcombing_det.onnx`（`6,424,825 B`）+ `beachcombing_det_int8.onnx`（`3,985,498 B`）、`model/detect/beachcombing/beachcombing_det_crop.onnx`（`6,347,959 B`）+ `beachcombing_det_crop_int8.onnx`（`3,831,738 B`）。
  - 必需 OCR 与图标：`model/ocr/det.onnx`（`9,893,172 B`）、`model/ocr/rec.onnx`（`21,146,753 B`）、`model/ocr/keys.txt`（`74,947 B`）、`icon.png`（`512×512 RGBA`）。

---

## 2. 全量 37 张模板索引表

### 2.1 `ui/`（5 张：4 原生 / 1 PC 沿用）

| 相对路径 | 尺寸 / 通道 | 状态 | 来源样本 | C++ 主要调用点 | ROI / 尺度 / 阈值 | 触发与补采条件 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `ui/close_x.png` | `44×38 RGB` | **手机原生** | `03_settings.png` | `claim_vision.cpp:49,274`; `task_start_game.cpp:396` | `close_x (1150,0,130,100)` / 5 尺度 / 灰度 CC≥0.78 | 设置/邮件/活动/地图右上关闭 X（实测 ≥0.92） |
| `ui/phone_mail.png` | `39×31 RGB` | **手机原生** | `21b_phone_after_mail.png` | `claim_vision.cpp:52,278`; `task_routine.cpp:143` | `phone_dock (100,565,470,140)` / 5 尺度 / 灰度 CC≥0.74 | 手机底栏飞件箱（零「新」角标） |
| `ui/phone_settings.png` | `42×42 RGB` | **手机原生** | `21b_phone_after_mail.png` | `claim_vision.cpp:55,282`; `task_routine_extra.cpp:300` | `phone_dock (100,565,470,140)` / 5 尺度 / 灰度 CC≥0.74 | 手机底栏设置齿轮 |
| `ui/settings_account.png` | `40×40 RGB` | **手机原生** | `03_settings.png` | `claim_vision.cpp:58,286`; `task_routine_extra.cpp:320` | 左竖栏 `(20,95,100,420)` / 5 尺度 / 灰度 CC≥0.72 | 设置左侧竖排胶囊「账号」 |
| `ui/gift_badge.png` | `20×20 RGB` | PC 沿用 | — | `claim_vision.cpp:46,147`; `task_routine.cpp:476+` | 足迹/万象 ROI / 5 尺度 / HSV 橙色+灰度 CC≥0.78 | 测试抓拍（`125d_footprints_check`/`125e_encyclopedia_check`）复核时尚无橙色礼盒角标，待可领奖时补采 |

### 2.2 `fishing/`（5 张：5 原生 — 全部替换完成）

| 相对路径 | 尺寸 / 通道 | 状态 | 来源样本 | C++ 主要调用点 | ROI / 尺度 / 阈值 | 备注 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `fishing/rod_action_icon.png` | `64×64 L` | **手机原生** | `30_holding_rod.png` | `tasks.cpp:221`; `task_fishing.cpp:30`; `task_patrol.cpp:45` | `rod_action (1108,304,114,112)` / 5 尺度 / 灰度 CC≥0.62 | 右侧 `(1165,360)` 换工具圆钮（抛竿等待时消失，正样本 `0.992~1.000`） |
| `fishing/cast_bobber_miss.png` | `30×38 RGB` | **手机原生** | `40_bobber_hold.png` | `bobber_vision.cpp:122` | `fish_detect (32,92,1216,493)` / 6 尺度 `0.80..1.16` / 白度高通 CC≥0.56 | 长按 `(1136,546)` 蓄力白色未锁定浮标 |
| `fishing/cast_bobber_hit.png` | `30×38 RGB` | **手机原生** | `81_aim_2.png` | `bobber_vision.cpp:115`; `task_fishing_aim.cpp:109` | 同上 + `classify_ring` (`rx≈58, ry≈40`) | 瞄准锁中鱼影弹出纯白实心椭圆环瞬间 |
| `fishing/bite_icon.png` | `26×34 RGB` | **手机原生** | `82_bite_hit.png` | `bite_detector.cpp:24`; `task_fishing.cpp:543` | `bite_search (80,40,1120,620)` / 8 尺度 `0.72..1.30` / BGR CC≥0.78 & Sq≥0.70 | 纯金水滴内部深棕鱼钩（独立帧 `81_bite_hit` 实测 `CC=0.995, Sq=0.998`）；另有 `(1136,546)` 外圈金环双保险 |
| `fishing/wheel_rod_icon.png` | `46×46 L` | **手机原生（孤儿）** | `29_tool_wheel.png` | C++ 未引用（`tasks.cpp:69` 用 OCR） | N/A | 工具栏展开态「钓竿」图标，保留供后续扩展 |

### 2.3 `exploration/`（10 张：3 原生 / 7 PC 沿用）

| 相对路径 | 尺寸 / 通道 | 状态 | 来源样本 | C++ 主要调用点 | ROI / 尺度 / 阈值 | 触发与补采条件 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `exploration/tongs_catch_icon.png` | `53×58 RGBA` | **手机原生** | `78a_urchin_icon.png` | `exploration_vision.cpp:477`; `task_assist.cpp:393`; `task_patrol_pickup.cpp:182` | `catch_search (240,100,800,460)` / 0.5× HSV 黄标+5 尺度 BGR+Alpha CC≥0.82 | 独立帧 `74b/79b/79d` 实测 `0.997~0.998`；水滴 Alpha 实心率 `0.690` |
| `exploration/bug_catch_icon.png` | `53×58 RGBA` | **手机原生** | `91_user_bug_1280x720.png` + 无损水滴掩膜 | `exploration_vision.cpp:480`; `task_assist.cpp:401` | 同上 + 与 `tongs` 同框互判防串触发 | 用户实机虚拟屏截图 16:9 还原，后续遇活虫可再替为无损 PNG 原帧 |
| `exploration/pickup_text.png` | `84×36 RGB` | **手机原生** | `66a_coral_near.png` | `exploration_vision.cpp:375`; `task_assist.cpp:325`; `task_patrol_pickup.cpp:194` | `pickup_prompt (650,240,500,320)` / 灰度 CC≥0.86 & Sq≥0.88 | 草地 `61a` 与沙滩 `66a` 均 `1.000`；非「拾取」胶囊由炭棕检测器+OCR 覆盖 |
| `exploration/food_empty.png` | `33×30 RGB` | PC 沿用 | — | `food_vision.cpp:151,352` | `food_slot (1118,210,94,94)` / 灰度 CC≥0.78 | 快捷食物槽清空显示叉勺占位符时补采（测试抓拍时槽位尚未清空） |
| `exploration/food_zero_mask.png` | `15×20 L` | PC 沿用 | — | `food_vision.cpp:143,194` | `hunger_zero (1078,234,46,46)` / HSV 橙色+CC≥0.76 | 体力耗尽为橙色 `0` 时补采（测试抓拍时体力尚未归零） |
| `exploration/food_no_stamina.png` | `66×24 L` | PC 沿用 | — | `food_vision.cpp:159,284` | `low_stamina_strip (585,168,110,34)` / 灰度 CC≥0.78 | 0 体力挥竿/挥钳触发「没有力气」提示条时补采 |
| `exploration/cook_skip_icon.png` | `22×21 RGBA` | PC 沿用 | — | `exploration_vision.cpp:101` | `cook_skip (1080,10,180,80)` / 灰度+Alpha CC≥0.76 | 灶台开火烹饪右上角「跳过」按钮 |
| `exploration/cook_reward_continue.png` | `102×21 RGB` | PC 沿用 | — | `exploration_vision.cpp:104` | `BottomCenter(-110,-100,220,80)` / 灰度 CC≥0.72 | 烹饪奖励弹窗底部「点击继续」 |
| `exploration/cook_reward_title.png` | `80×29 RGB` | PC 沿用 | — | `exploration_vision.cpp:107` | `TopCenter(-95,130,195,85)` / 灰度 CC≥0.72 | 烹饪奖励弹窗顶部金色标题 |
| `exploration/cook_showcase_leaves.png` | `210×44 RGB` | PC 沿用 | — | `exploration_vision.cpp:110` | `BottomLeft(0,-54,225,54)` / 灰度 CC≥0.76 | 烹饪展示左下角绿叶装饰条 |

### 2.4 `dialogue/`（4 张：3 原生 / 1 PC 沿用 — `bubble_quote` 与 `dialogue_text` ROI 已同步修正）

| 相对路径 | 尺寸 / 通道 | 状态 | 来源样本 | C++ 主要调用点 | ROI / 阈值 | 实测分数与 ROI 说明 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `dialogue/bubble_quote.png` | `31×21 RGBA` | **手机原生** | `126b_dlg_ready.png` `@(942,495)` | `dialogue_detector.cpp:24,306` | **`(926,480,68,50)`**（旧 `(890,512,52,42)`） / 1.0× BGR+Alpha Sq≥0.95 & CC≥0.88 | `opaque=0.998`；旧默认偏左 `-49px` 偏下 `+24px`（`CC=0.000` 必漏检），**已同步更新至 `coord_mapper.cpp` 与 `default_anchors.json`**；9/9 正样本 **`1.0000/1.0000`**，194 负样本 **0 误报**（最坏 `0.8890/0.5844`） |
| `dialogue/continue_cream.png` | `23×18 RGBA` | **手机原生** | `126b_dlg_ready.png` `@(629,687)` | `dialogue_detector.cpp:33,332` | `(615,682,50,36)` / 1.0× Sq≥0.91 & CC≥0.72 | 实心掩膜 `opaque=0.717`（零背景渗透，合成黑/白/绿/沙均 `1.0000`）；与 `gold` 为同一呼吸泪滴双极值，独立帧 `126e` `1.0000/0.9999`，194 负样本 **0 误报** |
| `dialogue/continue_gold.png` | `23×18 RGBA` | **手机原生** | `126c_dlg_gold.png` `@(629,693)` | `dialogue_detector.cpp:33,332` | `(615,682,50,36)` / 1.0× Sq≥0.91 & CC≥0.72 | 实心掩膜 `opaque=0.717`；12 帧呼吸周期（`y=687..710`）联判 **`12/12 HIT`**（最低 **`Sq=0.9637, CC=0.9213`**），`ready0` `0.9977/0.9968`、`ready5` `1.0000/1.0000` |
| `dialogue/continue_dots.png` | `46×16 RGBA` | PC 沿用 | — | `dialogue_detector.cpp:44,280` | `(605,662,70,33)` / 1.0× Sq≥0.91 & CC≥0.75 | 普通 NPC 聊天与逐字打字态（`126a`）全程无三点波浪 `○ ○ ○`，仅剧情演出不可跳过等待态出现；C++ 已有 `dialogue_dots_geom` 几何检测兜底 |

> **手机端 `dialogue` 全量 ROI 对照（`1280×720` 实测与 `coord_mapper.cpp` / `default_anchors.json` 现状）**：
> - `bubble_body` 干净框 `(281, 468, 720, 234)`（中心 `x=640.0`，奶油底 `RGB [236, 234, 212]`），`bubble_interior (360, 535, 560, 145)` 命中良好（`0.836~0.985 >= 0.62`）。
> - **`bubble_quote`（已落地）**：实测 `(942, 495, 31, 21)`，已由旧 `(890, 512, 52, 42)` 更新为 `{Anchor::BottomCenter, 286.0, -240.0, 68.0, 50.0}`（`(926, 480, 68, 50)`，`coord_mapper.cpp:89` & `default_anchors.json:170-176`）。
> - **`dialogue_text`（已落地）**：5 帧 3 行文字并集 `(340, 536, 430, 112)`，已由旧 `(370, 540, 530, 128)`（左裁 30px、顶切 4px）扩至 `{Anchor::BottomCenter, -315.0, -200.0, 625.0, 145.0}`（`(325, 520, 625, 145)`，`coord_mapper.cpp:93` & `default_anchors.json:198-204`）。
> - `dialogue_arrow`：默认 `(615, 682, 50, 36)` 已覆盖 `12/12` 呼吸帧（`x=629..651, y=687..710`），可选上扩至 `(615, 678, 50, 40)`。
> - `dialogue_choice`：`126d_dlg_choices.png` 5 条炭黑胶囊（`x=892..1102, y=103..418`）**5/5** 落在默认 `(650, 80, 560, 500)` 内并通过 `find_choice_pills` 判定。

### 2.5 `nav/`（2 张：2 原生 — 全部替换完成）

| 相对路径 | 尺寸 / 通道 | 状态 | 来源样本 | C++ 主要调用点 | ROI / 阈值 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `nav/beacon_bullseye.png` | `32×32 RGB` | **手机原生** | `57_world_beacon.png` | `claim_vision.cpp:402`; `task_patrol_pickup.cpp:436` | `beacon_search (20,40,1240,610)` / 0.5× 粗搜+1.0× 椭圆掩膜 CC≥0.82 |
| `nav/npc_aisashani.png` | `64×64 RGB` | **手机原生（孤儿）** | `54_map.png`（底栏第 5 格 `(594,602)`） | C++ 暂未引用（待 P1 `map_session` 接入） | 与旧 PC 模板 `1.15×` 对齐相关系数 `0.958` |

### 2.6 `rhythm/`（11 张：0 原生 / 11 PC 沿用）

| 相对路径 | 尺寸 / 通道 | 状态 | C++ 主要调用点 | 补采条件 |
| :--- | :--- | :--- | :--- | :--- |
| `rhythm/banner_listen.png` | `256×46 RGBA` | PC 沿用 | `rhythm_vision.cpp:58,112` | 派对节拍演奏「仔细聆听」横幅 |
| `rhythm/banner_play.png` | `148×46 RGBA` | PC 沿用 | `rhythm_vision.cpp:61,112` | 派对节拍演奏「演奏」横幅 |
| `rhythm/host_{idle_1,idle_2,a,a_on,d,d_on,w,w_in,w_on}.png`（9 张） | `140×180 RGB` | PC 沿用 | `rhythm_vision.cpp:67-84,135` | 派对节拍演奏主持人 9 种姿态 |

---

## 3. 手机端完整 18-App + 5-Dock 实机测绘表（后台虚拟屏 `MaaFwVirtualDisplay`，`1280×720`）

> 手机机身 `x=126..591, y=12..710`；左上关闭 `X (72,62)`（框 `(53,43,54,52)`）；4 列中心 `x = 198 / 305 / 412 / 519`。**安全覆盖：17/17 安全 App + 3/3 安全 Dock 全部实采完毕**。**严禁使用 `keyevent 4`**（会杀掉 Unity 进程）。

### 3.1 18-App 网格清单

| 位置（行×列） | 图标名称 | 实测坐标（顶态 / 底态） | 实采状态 | 代表样本 | 关闭 `X` / 备注 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| Row 1 Col 1 | `奇物商城` | 顶 `(198,192)` | 已实采（全 5 页） | `104_shop_main`, `112a~d` | 含新人福利/种星月卡/热卖/海哨/星果；未付费 |
| Row 1 Col 2 | `星海唤舟` | 顶 `(305,192)` | 已实采 | `105_star_voyage` | 抽卡入口，未抽卡 |
| Row 1 Col 3 | `活动中心` | 顶 `(412,192)` | 已实采（全 8 页） | `106a~c`, `113a~c` | 推荐 4 胶囊 + 发现 4 胶囊 |
| Row 1 Col 4 | `络米足迹` | 顶 `(519,192)` | 已实采 + 复核 | `23`, `27`, `125d` | 右上 `(1212,47)`；常驻/每日均无橙色 `gift_badge` |
| Row 2 Col 1 | `万象收藏` | 顶 `(198,316)` | 已实采 + 复核 | `24`, `125e` | 右上 `(1212,47)`；测试抓拍时仅见黄色「新」角标，无橙色礼盒角标 |
| Row 2 Col 2 | `穿搭` | 顶 `(305,316)` | 已实采 | `107_wardrobe` | 含首次「妆发」引导高亮 |
| Row 2 Col 3 | `友呼` | 顶 `(412,316)` | 已实采（全 2 页） | `114`, `114b` | 星空过客 / 星空好友（无红绿拨号钮） |
| Row 2 Col 4 | `星湾` | 顶 `(519,316)` | 已实采 | `115_stellar_bay` | 对应右上 HUD `(1060,51)` |
| Row 3 Col 1 | `问田` | 顶 `(198,445)` / 底 `(198,266)` | 已实采 | `116_farming_app` | 奶油底负样本 |
| Row 3 Col 2 | `星订单` | 顶 `(305,445)` / 底 `(305,266)` | 已实采 | `117_star_express` | 点 `(1210,48)` **直接退回大世界** |
| Row 3 Col 3 | `备忘录` | 顶 `(412,445)` / 底 `(412,266)` | 已实采 | `118_memo` | — |
| Row 3 Col 4 | `小栖地` | 顶 `(519,445)` / 底 `(519,266)` | 已实采 | `119_habitat` | 点 `(1210,48)` **直接退回大世界** |
| Row 4 Col 1 | `创想卡集` | 底 `(198,392)` | 已实采 | `120_diy_handbook` | 奶油底负样本 |
| Row 4 Col 2 | `地图` | 底 `(305,392)`（中段 `(282,570)`） | 已实采 | `54/55/60b/60c/62` | 展开过渡 >1.2s，建议等 `2.0s` |
| Row 4 Col 3 | `生活指南` | 底 `(412,392)` | 已实采 | `121_life_guide` | 奶油底负样本 |
| Row 4 Col 4 | `相机` | 底 `(519,392)` | 已实采 | `122_camera` | 首次引导需先点左侧镜头栏 `(80,362)`，再点 `X (1230,44)` 退出 |
| Row 5 Col 1 | `相册` | 底 `(198,516)` | 已实采 | `123_album` | — |
| Row 5 Col 2 | `脱离` | 底 `(305,516)` | **禁止点击** | — | 强制脱离卡死传送，避免破坏当前位置 |

### 3.2 底部 5-Dock 清单（`(158,612,400,83)`）

| 槽位 | 图标名称 | 中心坐标 | 实采状态 | 代表样本 | 备注 |
| :---: | :--- | :--- | :--- | :--- | :--- |
| 1 | `设置` | `(200,650)` | 已实采（全 5 子页） | `03`, `04`, `125a`, `125a2`, `125b`, `125c` | 左竖栏 `x=70`：`控制(157)/画面(231)/声音(300)/语言(369)/账号(436)`；关闭 `X (1212,46)` |
| 2 | `公告` | `(278,650)` | 已实采（全 2 页） | `124`, `124b` | 关闭 `X (1090,95)` |
| 3 | `客服` | `(358,650)` | 跳过 | — | 外链 WebView，无需采集 |
| 4 | `邮件` | `(436,650)` | 已实采 | `21_mail` | 飞件箱；关闭 `X (1212,46)` |
| 5 | `切换/登出` | `(518,650)` | **严禁点击** | — | 避免清除登录态 |

### 3.3 关键系统核实与对照

- **「设置 → 画面」全量 13 项（`125a` + `125a2`）**：以「着色器质量」首尾衔接，依次为 `图像质量` / `渲染精度` / `抗锯齿` / `锐化` / `阴影质量` / `特效质量` / `着色器质量` / `贴图质量` / `街市最大同屏人数(10)` / `星球最大同屏人数(8)` / `泛光(关)` / `后期效果` / `UI缩进(0.0)`；**当前 Android 版本无独立「帧率」选项**。
- **「种星月卡」与全局刷新时钟**：
  - 测试抓拍（`112a_shop_tab2_card.png`）环境尚未开通月卡（¥18/30日：立刻得 180 星果、每日领 40 露芽、最多累积 3 天），故月卡每日领奖弹窗暂无法触发。
  - 全局日常刷新时钟为 **06:00 AM**（`DAILY_RESET_HOUR = 6`，日内刷新 `(0, 6, 10, 16, 18, 22)`，非 04:00 AM；见只读参照 `architect9331/MaaPetit` 的 `agent/daily/catalog.py:17-18`）。
- **PC 端实拍来电浮窗对照**：手机端「友呼」（`114` / `114b`）平时无红绿接听/挂断拨号钮；对照 `MaaPetit` PC 端来电浮窗草坡参考样本（`1280×720`），已完成红绿连通域基准分析并落地至 C++ `detect_incoming_call_popup` 与离线探针 `detect_incoming_call`（`0/199` 移动端负样本误报）。
- **仍缺时间 / 事件门控项清单（20 张 PC 沿用模板 + 动态弹窗）**：
  1. `ui/gift_badge.png`（1）：需足迹/万象出现可领橙色礼盒角标。
  2. `exploration/food_{empty,zero_mask,no_stamina}.png`（3）：需在体力归零并清空快捷食物槽时补采。
  3. `exploration/cook_{skip_icon,reward_title,reward_continue,showcase_leaves}.png`（4）：需在灶台开火烹饪消耗食材。
  4. `dialogue/continue_dots.png`（1）：需进入含不可跳过动画/转身等待的剧情对话。
  5. `rhythm/{banner_listen,banner_play,host_*.png}`（11）：需触发限时派对节拍演奏活动。
  6. 动态事件弹窗：种星月卡每日领取弹窗（需开通月卡后采集）、06:00 跨日刷新弹窗、手机端实拍 NPC 来电浮窗。

---

## 4. 地图与寻路架构对比（`MaaPetit` vs `PetitMeow`）

| 子模块 | `MaaPetit`（PC 只读基准） | `PetitMeow`（Android C++ 现状） | 状态 |
| :--- | :--- | :--- | :--- |
| **大地图定位 (`map_player_loc`)** | `MapViewSession` 开关图、海岸进度、`detect_map_player_arrow` 橙色三角、4 向扫图、`IslandPanoramaCache`、`CoastDeadReckoner`、240s 死路记忆 | **M2–M4 已落地**：`flat_grid` 最大放大拼接 + BPP 208×144 地形融合 + `IslandPanoramaCache` + `PoseEstimator2D` + 连通分量 2-opt TSP / 加权 A*，并通过统一 `NavSession` 接入海岸巡钓、赶海、捕虫、NPC 寻路与砍树 | **M2–M4 已落地** |
| **小地图 / 朝向** | 游戏无角落小地图，靠大地图箭头 + 信标 | 游戏本身无小地图；**M3 已落地客户端双模实时小地图**（应用内 `LiveMinimapCard` / `IslandMapEditorScreen` + 虚拟屏 `FloatingMinimapController` 透明悬浮窗，硬守卫 `(shizuku\|root) && activeVirtualDisplayId > 0`） | **M3 已落地** |
| **任务追踪信标 (`beacon_bullseye`)** | `start_map_tracking` 开图点亮 + `BeaconNavigator` + `SPRINT_GLOW_ROI` 金边闭环 + 海侧 `flank` | 已通过 `NavSession` 集成 `BeaconDetector`、`run_auto_navigate_with_nav`、`navigate_to_coast` 自动寻海与 3 级返海兜底 | **M4 已落地** |
| **白线砍树 / 标定铺路 / 鱼塘钓鱼** | 上游 `#427` 白线砍树、`#470` 铺路材质识别、`#473` 鱼塘沿线钓鱼 + `inland_seg` | **v0.3.5 已落地**：`task_woodcutting.cpp` 支持白线直采 + 全景缓存双轨；`paving.cpp` 识别 7 种昼夜路面材质；`task_pond.cpp` / `line_route.cpp` 集成 `inland_seg`（FP32/INT8）3 类内陆水域与白线分割（白线禁开运算、水体 3×3 椭圆开运算） | **v0.3.5 已落地** |
| **手机端大地图入口与实测坐标** | PC `M` 键 | 左上手机 `(62,34)` → 第 4 行第 2 列地图 `(282,570)`（展开过渡 >1.2s，建议等 `2.0s`）；页签「友邻 `(152,497)` / 设施 `(302,497)` / 房屋 `(448,497)`」；设施 #2「港口一级」码头 `(242,602)`（仅居中定位，无传送）；NPC 卡片「寻找」`(1101,499)`（点击后自动退回手机菜单）；关闭 `X` `(1212,46)` | **已完成手机端测绘** |
| **摇杆移动 / 跳跃 / 转镜与抛竿标定** | Win32 `WASD` + 鼠标相对移动 | `VirtualJoystick`（3 槽位 + 单指无障碍降级）；Issue `#10` 恒定像素速度转镜（硬封顶 `<=650 px/s` + `PETIT_DISPLAY_SHORT_SIDE` 1080P 物理短边 DPI 补偿斜率）；Issue `#712` 196 点抛竿扇区（`(1132,526)@720P`、`R_max=120 px`、Anti-Windup `114 px`、身体预对准 `|Δθ|<=45°`、`t=0.30s` 红球早停、4 套抛竿策略与钓后保持持竿） | **v0.3.5 已落地** |
| **卡死脱困与巡钓/赶海状态机** | 光流 + ORB 里程计 + 遮阳伞折返 + 桥钓 `BazaarBridgeLocalizer` IPM+SIFT | 海岸巡钓落地 `contour_2d` 距离场巡海、默认启用 `beach_seg` 四步安全双模协同（可涉水浅滩严隔于导航 `ocean.mask_small` 之外）、15 类 `beachcombing_det*` 赶海分层检测（含 `{6, 9}` 有界停等与 class 14 礁岩 4px 深海擦除）、木码头包络绕行、二级脱离卡死与 `#482` 相位对齐背景差分收线；桥钓仍以定时路线/巡航为主 | **海岸/赶海已强化；桥钓常规巡航** |
| **星球蓝图建设 (`PetitPlanetBlueprintBuild`)** | — | **B0/B1 只读底座已落地**：`BlueprintPackManagerSheet`、`BlueprintDiffService`、8 个 MCP 蓝图工具、`petitmeow://blueprints/active` 与零触控 `dry_run` 预演；`verified_batch` 实机自动施工受 B1/B3 标定门禁拦截 | **实验性 / 只读预演** |
| **语义分割 / 多类检测模型** | 7 模型生态（`fish_det` / `coastal_seg` / `reticle_cls` / `inland_seg` / `beach_seg` / `beachcombing_det*`） | **v0.3.5 全量落地（旧 `fish_n_640.onnx` 已移除）**：全部 **7 套模型 × 原版 + 静态 QDQ U8S8 INT8（14 份非 OCR `.onnx`）** 直连 ORT，受 `<=50%` 真实 CPU 核数硬上限管控，支持设置页折叠列式分模型精度切换与 `--probe inspect_coastal_ai` | **7 模型全双精度落地** |

## 5. 分阶段演进路线

- **P0 / P0.5（`v0.2` 已落地）**：单指浮标瞄准与下滑取消；`ensure_rod_equipped` 帧差护栏；`bite_icon` 手机原生 + 外圈金环双保险；`0.42s` 赶海钳/捕虫网；炭棕交互胶囊 + OCR；`17/37`（`45.9%`）原生手机模板与 `bubble_quote`/`dialogue_text` ROI 同步；`detect_incoming_call` 自动挂断。
- **`v0.3.0 – v0.3.4` M1–M4（已落地）**：NEON / 整数 SAT 热路径与 `scripts/vision_benchmark.py`（`0 FP` 门禁）；`flat_grid` 最大放大建图 + BPP 208×144 地形融合 + `NavSession` 统一导航迁移；双模小地图与交互编辑器、`AutoCornerCalibrator`、本地钓鱼统计账本、二级脱离卡死与浅滩深海隔离。
- **`v0.3.5`（当前正式版全量落地）**：彻底移除旧 `fish_n_640.onnx`，全量内置 **7 套视觉模型 × 原版 + 静态 INT8 QDQ 双精度（14 份非 OCR `.onnx`）**，配套设置页折叠列式精度切换、`<=50%` 真实 CPU 核数硬上限、四档本机配置体检/启动前风险提醒与 MAA 左栏公告；落地内陆 `inland_seg` 白线鱼塘钓鱼 `#473`、默认启用 `beach_seg` 四步安全双模协同（浅滩严隔于导航深海掩膜外）、15 类 `beachcombing_det*` 赶海分层检测、`PETIT_DISPLAY_SHORT_SIDE` 1080P 物理短边 DPI 修复、`#10` 恒速转镜、`#712` 196 点抛竿扇区与 4 套抛竿策略（含钓后保持持竿）、`#482` 背景差分收线、`#427` 白线砍树与 `#470` 7 材质铺路；扩充至 **30 任务 / 8 预设 / 184 选项 / 62 MCP 工具 + 6 资源 / 8 `--probe`（新增 `inspect_coastal_ai`）**，并落地星球蓝图 B0/B1 只读包管理与 `dry_run` 预演（自动施工仍受 B1/B3 标定门禁拦截）。
- **M5（持续推进）**：补齐蓝图 B1/B3 实机标定门禁评估，并择机补采剩余 **20/37** 张时间/事件门控手机原生模板（`continue_dots.png`、`gift_badge.png`、`food_*`、`cook_*`、`rhythm/*`）。
