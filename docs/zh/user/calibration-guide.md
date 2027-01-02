# 实机校准指南（51 槽位与 overrides 覆写层）

**简体中文** · [English](../../en/user/calibration-guide.md) | [返回首页](../../../README.md) · [用户手册](manual.md) · [后端配置](setup-backends.md) · [远程控制与通知](qqbot-guide.md) · [本地 MCP 指南](mcp-guide.md)

**绝大多数用后台虚拟屏的玩家不需要手动校准。**

只要你用 Shizuku 或 Root 开启了默认的 **`1280×720` 后台虚拟屏**（原生 16:9 画面，安全区 `safe_insets = 0,0,0,0`），并把游戏内 **「UI 缩进」调成 `0`**，内置的 **18 个点位（`points`）+ 33 个识别框（`rois`）共 51 个槽位** 与 51 张触屏模板天然 1:1 对齐，直接开跑即可。

只有遇到下面两种情况，才需要进纯离线的 **实机校准模式**：
1. 你用无障碍前台模式跑在 19.5:9、20:9、21:9 挖孔屏或折叠屏上，系统刘海与手势条把游戏两侧 HUD 往里挤偏了；
2. 游戏小版本热更微调了某个图标外观，你想直接在手机上截一张新模板覆盖内置图。

所有校准坐标与自定义裁剪模板都独立保存在 `<piRoot>/overrides/` 目录下，后续升级 APK、拉取 Ed25519 热更新包或导入离线资源包时都会原样保留，不会被冲掉。

---

## 1. 打开校准画布与 3 种抓拍方式

你可以从 **App 主页 / 设置页的「实机校准」入口**，或者 **前台悬浮球展开面板里的「校准模式」** 进入校准。所有抓拍帧仅暂存在应用私有缓存 `cacheDir/calibration/`，不会联网上传：

| 抓拍模式 | 适合抓什么画面 |
| :--- | :--- |
| **立即抓拍** | 站桩常驻界面：右下角抛竿大钮、食物槽、饥饿数字 `0`、左下虚拟摇杆、右侧工具轮盘、左上手机图标、普通对话气泡 |
| **3 秒倒计时** | 需要先切回游戏点开弹窗、停在登录标题页「开始游戏 / 进入游戏」，或单手按住蓄力瞄准的画面 |
| **连拍 5 帧（`300ms` 间隔）** | 一闪而过的瞬态提示：咬钩黄钩 `bite_icon`、鱼线绷红 `red_line`、沙滩钳子与捕虫黄标、节拍演奏横幅与阿莱动作、三点等待波浪 `○ ○ ○`、左侧渔获吐司 |

抓拍进入横屏冻结画布后的操作手法：
- **顶部筛选 Chip**：按 `全部 / 钓鱼 / 移动 / 探索 / 日常 / 启停 / 演奏` 分类过滤 51 个槽位，不用在长列表里盲翻；
- **连拍切帧**：连拍模式下在顶栏切换 5 张缩略帧，挑图标最亮、无残影的那一帧做基准；
- **双指缩放与单指平移**：放大后拖空白处看清按钮边缘；选中点位（Point）拖十字准星到圆钮正中，选中识别框（ROI）拖四角把目标完整框住并留一点呼吸边距；
- **裁剪保存为模板**：选中带绑定模板的 ROI 后点「裁剪保存为模板」，客户端会把框内图像直存到 `<piRoot>/overrides/images/<rel>`，下一轮任务立刻优先读取你截的新图。

### 1.1 单帧「四角自动校准」（`AutoCornerCalibrator`）

前台异形屏懒得逐个拖槽位时，先在游戏主世界无弹窗空闲画面（持竿或常驻按钮可见）抓拍 1 帧，点校准工具栏上的 **四角自动校准**：

1. 算法会在本地单帧上同时定位 4 处四角地标：左上手机按钮 `phone_button`、右上关闭簇 `close_button`、右侧工具栏 `tool_wheel`、左下摇杆 `joystick_center`，反推出当前屏幕比例与安全区实际缩进；
2. 算完先弹 **预览确认框**，列出 4 处地标的命中置信度与建议偏移量；你点确认才会写入 `overrides/`，点取消不改任何现有配置；
3. 自动校准落盘后，如果个别按钮差几个像素，直接在画布上微调对应单槽再点保存即可。

---

## 2. 九宫格安全区换算与 `overrides/` 读取优先级

默认基准定义在 [`resource/resource/presets/default_anchors.json`](../../../resource/resource/presets/default_anchors.json)，你的实机校准结果按分辨率落盘到：

```text
<piRoot>/overrides/profiles/<width>x<height>.json   # 最高优先：精确匹配当前帧物理分辨率
<piRoot>/overrides/profiles/default.json            # 次高优先：通用自定义兜底
<piRoot>/resource/presets/default_anchors.json      # 内置 1280×720 基准（hd_1080p 叠加 1920×1080 预设）
```

运行时采用 `MatchHeight`（基准短边 `refHeight = 720.0`）配合九宫格安全区锚点换算：

```text
safeRect = [left, top, width - left - right, height - top - bottom]
scale    = safeH / 720.0

点位 (px) = clamp((ax + dx * scale, ay + dy * scale), [0, width] × [0, height])
ROI  (px) = clamp((ax + x  * scale, ay + y  * scale, w * scale, h * scale), [0, width] × [0, height])
```

- **后台虚拟屏**：强制固定 `1280×720` 且 `PETIT_SAFE_INSETS = 0,0,0,0`，`scale = 1.0`。
- **前台物理屏**：客户端自动从 Android `WindowMetrics` 读取挖孔区（`DisplayCutout`）与系统手势导航条 insets 代入 `safeRect`。
- **九宫格锚点 `(ax, ay)`**：取值为 `top_left`、`top_center`、`top_right`、`center_left`、`center`、`center_right`、`bottom_left`、`bottom_center`、`bottom_right`，全部相对于扣掉挖孔后的 `safeRect` 边缘计算，保证宽屏拉长时左右两侧 HUD 贴边不跑位。

---

## 3. 全部 51 个校准槽位参考（`1280×720`、`safe_insets = 0` 实测基准）

### 3.1 点位槽位（`points`，共 18 个）

| # | 槽位键名 | 中文名称 | 分组 | 九宫格锚点 | 默认 `(dx, dy)` | `1280×720` 坐标 | 实机校准要点 |
| ---: | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| 1 | `cast_button` | 抛竿 / 主工具按钮 | 钓鱼 | `bottom_right` | `(-144, -174)` | `(1136, 546)` | 对准右下角主工具大圆钮正心（直径约 `184×184`），长按会变成浮标瞄准摇杆 |
| 2 | `eat_button` | 快捷吃食按钮 | 吃食 | `bottom_right` | `(-115, -463)` | `(1165, 257)` | 对准右侧叉勺快捷食物圆钮中心（`94×94`，静置或挥斧时会暂时收起） |
| 3 | `dialogue_continue` | 对话继续点击点 | 对话 | `bottom_center` | `(0, -100)` | `(640, 620)` | 放在底部奶油色对话气泡正文区，避开右侧分支选项胶囊 |
| 4 | `tool_wheel` | 工具栏切换按钮 | 钓鱼 | `bottom_right` | `(-115, -360)` | `(1165, 360)` | 对准右侧工具轮切换圆钮中心（`96×96`） |
| 5 | `wheel_rod` | 工具栏钓竿槽位 | 钓鱼 | `top_right` | `(-242, 63)` | `(1038, 63)` | 先点开右侧弧形工具栏再抓拍，对准「钓竿」胶囊中心（代码带帧差护栏防误点「星湾」） |
| 6 | `overeat_cancel` | 过饱确认「取消」 | 吃食 | `center_right` | `(-482, 130)` | `(798, 490)` | 过饱弹窗兜底取消点（常规优先走 OCR 找「取消」二字） |
| 7 | `joystick_center` | 左手虚拟摇杆中心 | 移动摇杆 | `bottom_left` | `(266, -197)` | `(266, 523)` | 对准左下固定摇杆静止圆心（`216×216`），离屏幕最左边缘留足距离防触发系统侧滑返回 |
| 8 | `camera_drag_center` | 右手视角拖动起点 | 移动摇杆 | `center_right` | `(-620, -70)` | `(660, 290)` | 放在画面中右空白无按钮区；底层单段限幅 `\|dx\|<=220, \|dy\|<=130` 自动拆段拖动 |
| 9 | `interact_button` | 交互 / 拾取按钮 | 探索采集 | `center_right` | `(-482, 60)` | `(798, 420)` | 靠近掉落物或友邻弹出炭棕色交互胶囊 `(678, 388, 241, 63)` 时抓拍，对准胶囊中心 |
| 10 | `jump_button` | 跳跃按钮 | 移动摇杆 | `bottom_right` | `(-288, -309)` | `(992, 411)` | 对准右下发光跳跃圆钮中心（`136×136`） |
| 11 | `sprint_button` | 冲刺按钮 | 移动摇杆 | `bottom_right` | `(-318, -133)` | `(962, 587)` | 对准右下角奔跑冲刺小圆钮中心（`84×84`） |
| 12 | `phone_button` | 手机菜单按钮 | 日常领奖 | `top_left` | `(62, 34)` | `(62, 34)` | 对准左上角手机图标内部，避开展开手机后的关闭 `×` 区 `(53..107, 43..95)` |
| 13 | `close_button` | 通用关闭「×」 | 日常领奖 | `top_right` | `(-68, 46)` | `(1212, 46)` | 右上角通用关闭兜底点（常规优先走 `close_x` 模板匹配） |
| 14 | `title_start_button` | 标题开始 / 进入游戏 | 启动 | `bottom_center` | `(0, -130)` | `(640, 590)` | 登录标题页「开始游戏 / 进入游戏」兜底点击点 |
| 15 | `reward_dismiss` | 奖励弹窗继续点击点 | 日常领奖 | `bottom_center` | `(0, -45)` | `(640, 675)` | 落在底部「点击屏幕继续」空白条，避开背后界面按钮 |
| 16 | `rhythm_key_a` | 节拍演奏左键（A） | 节拍演奏 | `bottom_center` | `(-180, -110)` | `(460, 610)` | 对准演奏界面左键圆心 |
| 17 | `rhythm_key_w` | 节拍演奏中键（W） | 节拍演奏 | `bottom_center` | `(0, -110)` | `(640, 610)` | 对准演奏界面中键圆心 |
| 18 | `rhythm_key_d` | 节拍演奏右键（D） | 节拍演奏 | `bottom_center` | `(180, -110)` | `(820, 610)` | 对准演奏界面右键圆心 |

### 3.2 识别框槽位（`rois`，共 33 个）

| # | 槽位键名 | 中文名称 | 分组 | 九宫格锚点 | 默认 `(x, y, w, h)` | `1280×720` 像素框 | 可覆写模板路径（`overrides/images/`） |
| ---: | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| 1 | `bite_search` | 黄钩咬钩图标搜索区 | 钓鱼 | `center` | `(-560, -320, 1120, 620)` | `(80, 40, 1120, 620)` | `fishing/bite_icon.png` |
| 2 | `red_line` | 鱼线变红检测区 | 钓鱼 | `center` | `(-560, -260, 1120, 480)` | `(80, 100, 1120, 480)` | 无 |
| 3 | `fish_detect` | 鱼影检测区（YOLO） | 钓鱼 | `center` | `(-608, -268, 1216, 493)` | `(32, 92, 1216, 493)` | 无 |
| 4 | `rod_action` | 持竿动作图标框 | 钓鱼 | `bottom_right` | `(-172, -416, 114, 112)` | `(1108, 304, 114, 112)` | `fishing/rod_action_icon.png` |
| 5 | `hunger_zero` | 零饥饿数字 `0` 框 | 吃食 | `bottom_right` | `(-202, -486, 46, 46)` | `(1078, 234, 46, 46)` | `exploration/food_zero_mask.png` |
| 6 | `food_slot` | 快捷食物槽图标框 | 吃食 | `bottom_right` | `(-162, -510, 94, 94)` | `(1118, 210, 94, 94)` | `exploration/food_empty.png` |
| 7 | `low_stamina_strip` | 低体力暗条预检框 | 吃食 | `top_center` | `(-55, 168, 110, 34)` | `(585, 168, 110, 34)` | `exploration/food_no_stamina.png` |
| 8 | `low_stamina_toast` | 低体力吐司框 | 吃食 | `top_center` | `(-260, 148, 520, 74)` | `(380, 148, 520, 74)` | 无 |
| 9 | `center_toast` | 中央提示吐司 OCR 框 | 基础 / 钓鱼 | `top_center` | `(-380, 110, 760, 250)` | `(260, 110, 760, 250)` | 无 |
| 10 | `bubble_interior` | 对话气泡奶油底色框 | 对话 | `bottom_center` | `(-280, -185, 560, 145)` | `(360, 535, 560, 145)` | 无 |
| 11 | `bubble_quote` | 对话气泡引号框 | 对话 | `bottom_center` | `(286, -240, 68, 50)` | `(926, 480, 68, 50)` | `dialogue/bubble_quote.png` |
| 12 | `dialogue_choice` | 分支选项胶囊框 | 对话 | `center_right` | `(-630, -280, 560, 500)` | `(650, 80, 560, 500)` | 无 |
| 13 | `dialogue_dots` | 三点等待波浪框 | 对话 | `bottom_center` | `(-35, -58, 70, 33)` | `(605, 662, 70, 33)` | `dialogue/continue_dots.png` |
| 14 | `dialogue_arrow` | 泪滴继续箭头框 | 对话 | `bottom_center` | `(-25, -38, 50, 36)` | `(615, 682, 50, 36)` | `dialogue/continue_cream.png` |
| 15 | `dialogue_text` | 新图鉴对白 OCR 框 | 钓鱼 / 对话 | `bottom_center` | `(-315, -200, 625, 145)` | `(325, 520, 625, 145)` | 无 |
| 16 | `catch_toast` | 左侧获得鱼名 OCR 框 | 钓鱼 | `center_left` | `(55, 20, 220, 68)` | `(55, 380, 220, 68)` | 无 |
| 17 | `overeat_choice` | 过饱确认选项框 | 吃食 | `center_right` | `(-630, -100, 560, 280)` | `(650, 260, 560, 280)` | 无 |
| 18 | `title_btn` | 标题开始 / 进入按钮 OCR 框 | 启动 | `bottom_center` | `(-160, -175, 320, 95)` | `(480, 545, 320, 95)` | 无 |
| 19 | `top_right_hud` | 右上角主世界 HUD 框 | 启动 / 基础 | `top_right` | `(-420, 0, 420, 120)` | `(860, 0, 420, 120)` | 无 |
| 20 | `phone_dock` | 手机底栏 Dock 框 | 日常领奖 | `bottom_left` | `(100, -155, 470, 140)` | `(100, 565, 470, 140)` | `ui/phone_mail.png` / `ui/phone_settings.png` |
| 21 | `phone_apps` | 手机应用网格 OCR 框 | 日常领奖 | `top_left` | `(90, 140, 505, 450)` | `(90, 140, 505, 450)` | 无 |
| 22 | `center_dialog` | 中央确认 / 更新 / 登录弹窗框 | 启动 / 日常 | `center` | `(-320, -180, 640, 380)` | `(320, 180, 640, 380)` | 无 |
| 23 | `reward_prompt` | 奖励弹窗「点击继续」框 | 日常领奖 | `bottom_center` | `(-220, -160, 440, 150)` | `(420, 560, 440, 150)` | 无 |
| 24 | `reward_title` | 奖励弹窗标题 OCR 框 | 日常领奖 | `top_center` | `(-160, 110, 320, 95)` | `(480, 110, 320, 95)` | 无 |
| 25 | `close_x` | 右上角关闭按钮「×」框 | 日常领奖 | `top_right` | `(-130, 0, 130, 100)` | `(1150, 0, 130, 100)` | `ui/close_x.png` |
| 26 | `catch_search` | 黄色钳子 / 捕虫图标搜索区 | 探索采集 | `center` | `(-400, -260, 800, 460)` | `(240, 100, 800, 460)` | `exploration/tongs_catch_icon.png` / `bug_catch_icon.png` |
| 27 | `pickup_prompt` | 拾取 / 采集交互胶囊框 | 探索采集 | `center_right` | `(-630, -120, 500, 320)` | `(650, 240, 500, 320)` | `exploration/pickup_text.png` |
| 28 | `item_tag` | 地上物品名牌 OCR 框 | 探索采集 | `center` | `(-320, -210, 640, 410)` | `(320, 150, 640, 410)` | 无 |
| 29 | `jump_prompt` | 黄色跳跃提示框 | 探索采集 | `bottom_right` | `(-356, -377, 136, 136)` | `(924, 343, 136, 136)` | 无 |
| 30 | `cook_skip` | 烹饪跳过按钮框 | 探索采集 | `top_right` | `(-200, 10, 180, 80)` | `(1080, 10, 180, 80)` | `exploration/cook_skip_icon.png` |
| 31 | `rhythm_banner` | 演奏听音 / 回放横幅框 | 节拍演奏 | `top_center` | `(-140, 176, 280, 58)` | `(500, 176, 280, 58)` | `rhythm/banner_play.png` / `banner_listen.png` |
| 32 | `rhythm_host` | 演奏主持人姿态匹配框 | 节拍演奏 | `center` | `(-70, -30, 140, 180)` | `(570, 330, 140, 180)` | `rhythm/host_idle_1.png` |
| 33 | `beacon_search` | 寻路信标靶心搜索区 | 寻路 | `center` | `(-620, -320, 1240, 610)` | `(20, 40, 1240, 610)` | `nav/beacon_bullseye.png` |

---

## 4. 前台异形屏按症状校准顺序

真遇到识别偏位时，先跑一遍 **四角自动校准**，再按出问题的模块针对性检查：

1. **进不了服或开不了手机领奖**：查 `phone_button`（注意别压到展开后的关闭叉）、`phone_dock`、`phone_apps`、`close_x`、`reward_dismiss` 与 `top_right_hud`。还要确认左上角没有被第三方帧率悬浮窗挡住。
2. **不抛竿、认不出持竿状态或不自动吃食**：查 `cast_button`、`rod_action`、`eat_button`、`food_slot`、`hunger_zero`。若因为分辨率缩放认不出钓竿图标，在持竿态框准 `rod_action` 里的白色钓竿，点「裁剪保存为模板」生成 `overrides/images/fishing/rod_action_icon.png`。
3. **咬钩漏提或环境亮光误提**：用「连拍 5 帧」抓鱼咬钩蹦出黄色感叹号的那一帧，把 `bite_search` 边缘往里收一点避开顶部与侧边金色 UI 装饰，必要时重裁 `fishing/bite_icon.png`。
4. **海岸巡逻撞墙、跑偏或找不到信标**：核对 `joystick_center`（别贴太左触发系统返回手势）、`camera_drag_center`、`jump_button`、`sprint_button` 与 `beacon_search`。
5. **常驻探索不捡东西或不挥网**：核对 `interact_button`、`pickup_prompt`、`item_tag`、`catch_search`、`cook_skip`。
6. **节拍挑战漏键**：核对 `rhythm_banner`、`rhythm_host` 与底部 `rhythm_key_a` / `w` / `d` 三键圆心；按键位置准但时机偏慢或偏快时，直接去任务选项调 `Rhythm_ReplayBiasMs`（默认 `-15` 毫秒）。

---

## 5. 离线导出与导入校准包（`.zip`）

- **导出备份**：在校准页点 **导出校准包**，通过系统文件选择器将整个 `<piRoot>/overrides/` 打包成 `.zip` 存到手机本地。换机、重装或从早期的临时签名调试包迁移到官方正式签名包之前，先导出一份即可保留全套校准与模板。
- **导入恢复**：点 **导入校准包** 选择本地 `.zip`，客户端会先做 zip-slip 路径穿越安全校验，通过后再解包写回 `overrides/`。同机型玩家之间也可以直接离线互传这套 `.zip`。
