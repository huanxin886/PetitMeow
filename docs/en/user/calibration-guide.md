# Live Calibration Guide (51 Anchors & `overrides/` Layer)

[简体中文](../../zh/user/calibration-guide.md) · **English** | [Home](../../../README.en.md) · [User Manual](manual.md) · [Backend Setup](setup-backends.md) · [Remote Control & Notifications](qqbot-guide.md) · [Local MCP Guide](mcp-guide.md) · [Changelog](../../../CHANGELOG.en.md)

PetitMeow ships with an offline **Live Calibration Mode** covering **51 slots (`18` point slots + `33` ROI slots)** and custom PNG template cropping. Every adjustment you save writes into `<piRoot>/overrides/`, taking top priority over bundled assets and surviving APK upgrades, SAF resource-pack imports, and Ed25519 hotfixes.

> [!TIP]
> **Do you actually need to calibrate?**
> - **Running in the `1280×720` background virtual display (Shizuku / Root)**: **No.** The virtual display renders a clean 16:9 `1280×720` frame with zero cutouts (`safe_insets = 0,0,0,0`). As long as in-game **UI Indent (`UI缩进`) = `0`**, all 51 built-in slots match 1:1 out of the box.
> - **Running in foreground mode on a physical screen**: Usually **no**, because `MatchHeight` 9-slice anchoring automatically scales for 19.5:9, 20:9, and 21:9 aspect ratios. Calibrate only when unusual camera cutouts, OEM game-bar insets, or non-zero UI margins shift taps off target.

---

## 1. How the 3-Layer `overrides/` Directory Preserves Your Setup

PetitMeow resolves coordinates, templates, and user assets in strict priority order:

1. **Layer 1: Persistent User Overrides (`<piRoot>/overrides/`)**
   - Resolution-matched profile: `<piRoot>/overrides/profiles/<width>x<height>.json`
   - Fallback override profile: `<piRoot>/overrides/profiles/default.json`
   - Cropped custom templates: `<piRoot>/overrides/images/<relative_path>.png`
2. **Layer 2: Hot-Imported Pack or Ed25519 Signed Hotfix** (applied via Settings without touching `overrides/`)
3. **Layer 3: Bundled APK Resource Baseline** ([`resource/resource/presets/default_anchors.json`](../../../resource/resource/presets/default_anchors.json) for `1280×720` plus the `resource_1080p` foreground/HD adaptation layer)

Upgrading the APK, syncing bundled resources, or applying a signed hotfix never deletes or overwrites `<piRoot>/overrides/`. You can also back up `overrides/` separately via **Export Calibration Pack (`.zip`)** or include it in **Settings -> Full User-Data Backup (`.zip`)**.

---

## 2. Opening Calibration Mode & Capturing Reference Frames

Launch **Calibration Mode** from either entry point:

- **Foreground floating control ball**: Expand `OverlayPanel` while inside *Petit Planet* and tap **Calibration Mode**.
- **In-app navigation**: Open PetitMeow **Home** or **Settings** and tap **Live Calibration**.

Select one of three local capture modes (temporary frames stay inside `cacheDir/calibration/` and are never uploaded):

| Capture Mode | When to Use It |
| :--- | :--- |
| **Instant Capture** | Static overworld HUD elements: cast/tool button, quick-food slot, `0` hunger badge, virtual joystick, tool bar toggle, top-left phone icon, or open dialogue bubbles. |
| **3-Second Countdown** | Gives you 3 seconds to switch back to *Petit Planet*, open an expanded menu (such as the curved right tool bar for `wheel_rod`), bring up the title screen, or hold an aim state. |
| **5-Frame Burst (`300ms` interval)** | Fast-moving visual cues: golden yellow hook `bite_icon`, red tension line `red_line`, yellow clamming tongs or bug-net prompts, rhythm banners/poses, `○ ○ ○` dialogue wait dots, or left-side catch toasts. |

### Canvas Controls

Once a frame freezes on the fullscreen landscape canvas:

- **Category chips**: Filter the 51 slots by **All**, **Fishing**, **Eating**, **Movement**, **Exploration**, **Dialogue**, **Daily**, **Startup**, **Rhythm**, or **Navigation**.
- **Burst frame switcher**: Step across the 5 captured frames at the top bar to pick the clearest moment before dragging boxes.
- **Pinch & pan**: Two-finger pinch to zoom into pixel edges; single-finger drag on blank space to pan.
- **Point slot (`Point`)**: Drag the crosshair center directly onto the target button center.
- **Region slot (`ROI`)**: Drag the four corner handles so the rectangle encloses the icon or OCR text with a small margin for animation jitter.
- **Crop & Save as Template**: On any template-backed ROI (see column 8 in Section 4.2), tap **Crop & Save as Template** to crop the current pixel content directly to `<piRoot>/overrides/images/<rel>.png`.

### 1-Frame 4-Corner Auto-Calibration (`AutoCornerCalibrator`)

Before adjusting 51 slots by hand on an ultrawide or cutout phone, run **4-Corner Auto-Calibrate** first:

1. Stand idle in the overworld with no popups blocking the HUD and capture a clean single frame.
2. Tap **4-Corner Auto-Calibrate** in the calibration toolbar. PetitMeow matches four corner landmarks offline: top-left phone button (`phone_button`), top-right HUD area (`close_button`), right tool/food column (`tool_wheel`), and bottom-left virtual joystick (`joystick_center`).
3. Review the **preview confirmation dialog** showing landmark confidence scores and derived safe-area offsets.
4. Tap **Confirm** to write the derived profile (canceling leaves existing overrides untouched), then fine-tune any single slot if needed.

---

## 3. `MatchHeight` 9-Slice Safe-Area Coordinate Scaling

All 51 default coordinates in [`default_anchors.json`](../../../resource/resource/presets/default_anchors.json) are measured against a `1280×720` (`refHeight = 720.0`) reference frame and anchored to one of nine safe-area reference points (`top_left`, `top_center`, `top_right`, `center_left`, `center`, `center_right`, `bottom_left`, `bottom_center`, `bottom_right`):

```text
safeRect = [left, top, width - left - right, height - top - bottom]
scale    = safeH / 720.0

Point (px) = clamp((ax + dx * scale, ay + dy * scale), [0, width] × [0, height])
ROI   (px) = clamp((ax + x  * scale, ay + y  * scale, w * scale, h * scale), [0, width] × [0, height])
```

- **Background virtual display (`1280×720`)**: Passes `PETIT_SAFE_INSETS = 0,0,0,0`, so `scale = 1.0` and every slot resolves to its exact `1280×720` pixel column below.
- **Foreground physical display**: Reads live `DisplayCutout` and system gesture-bar insets from Android `WindowMetrics` so left/right HUD elements track inward alongside the game's own safe-area layout.

---

## 4. Complete 51-Slot Reference (`1280×720`, `safe_insets = 0` Baseline)

### 4.1 Point Slots (`points`, 18 Total)

| # | Slot Key | UI Label (CN / EN) | Group | Anchor | Default `(dx, dy)` | `1280×720` Pixel | Placement Notes |
| ---: | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| 1 | `cast_button` | 抛竿 / 主工具按钮 (Cast / Primary Tool) | Fishing | `bottom_right` | `(-144, -174)` | `(1136, 546)` | Center of the large bottom-right primary tool circle (`184×184`); holding turns it into the bobber aim stick. |
| 2 | `eat_button` | 快捷吃食按钮 (Quick Eat) | Eating | `bottom_right` | `(-115, -463)` | `(1165, 257)` | Center of the right-side fork/spoon quick-food circle (`94×94`, auto-hides briefly while swinging an axe). |
| 3 | `dialogue_continue` | 对话继续点击点 (Dialogue Continue) | Dialogue | `bottom_center` | `(0, -100)` | `(640, 620)` | Inside the bottom dialogue bubble, well left of right-side choice pills. |
| 4 | `tool_wheel` | 工具栏切换按钮 (Tool Bar Toggle) | Fishing | `bottom_right` | `(-115, -360)` | `(1165, 360)` | Center of the right-side round tool-bar toggle (`96×96`). |
| 5 | `wheel_rod` | 工具栏钓竿槽位 (Fishing Rod Slot) | Fishing | `top_right` | `(-242, 63)` | `(1038, 63)` | Use 3s Countdown with the curved right tool bar expanded; center on the `钓竿` pill (frame-diff guard blocks tapping `星湾` when collapsed). |
| 6 | `overeat_cancel` | 过饱确认「取消」 (Overeat Cancel) | Eating | `center_right` | `(-482, 130)` | `(798, 490)` | Fallback cancel point when overeating (OCR locates `取消` first). |
| 7 | `joystick_center` | 左手虚拟摇杆中心 (Virtual Joystick Center) | Movement | `bottom_left` | `(266, -197)` | `(266, 523)` | Neutral center of the bottom-left movement stick (`216×216`), clear of Android's edge back-gesture strip. |
| 8 | `camera_drag_center` | 右手视角拖动起点 (Camera Drag Origin) | Movement | `center_right` | `(-620, -70)` | `(660, 290)` | Open mid-right sky/ground area; drags clamp per segment to `|dx|<=220, |dy|<=130` (`~5.0 px/deg` yaw). |
| 9 | `interact_button` | 交互 / 拾取按钮 (Interact / Pickup) | Exploration | `center_right` | `(-482, 60)` | `(798, 420)` | Center of the right charcoal-brown interact capsule `(678, 388, 241, 63)`. |
| 10 | `jump_button` | 跳跃按钮 (Jump Button) | Movement | `bottom_right` | `(-288, -309)` | `(992, 411)` | Center of the round jump button (`136×136`). |
| 11 | `sprint_button` | 冲刺按钮 (Sprint Button) | Movement | `bottom_right` | `(-318, -133)` | `(962, 587)` | Center of the bottom-right sprint button (`84×84`). |
| 12 | `phone_button` | 手机菜单按钮 (Phone Menu Button) | Daily | `top_left` | `(62, 34)` | `(62, 34)` | Inside the top-left phone icon, avoiding the expanded close `×` region `(53..107, 43..95)`. |
| 13 | `close_button` | 通用关闭「×」 (Generic Close ×) | Daily | `top_right` | `(-68, 46)` | `(1212, 46)` | Fallback close tap when template matching on `close_x` misses. |
| 14 | `title_start_button` | 标题开始 / 进入游戏 (Title Start / Enter) | Startup | `bottom_center` | `(0, -130)` | `(640, 590)` | Fallback tap point for `开始游戏` / `进入游戏` on the login screen. |
| 15 | `reward_dismiss` | 奖励弹窗继续点击点 (Reward Dismiss) | Daily | `bottom_center` | `(0, -45)` | `(640, 675)` | Safe bottom margin for `点击屏幕继续` reward popups without hitting buttons underneath. |
| 16 | `rhythm_key_a` | 节拍演奏左键（A） (Rhythm Left Key A) | Rhythm | `bottom_center` | `(-180, -110)` | `(460, 610)` | Center of the left rhythm performance key. |
| 17 | `rhythm_key_w` | 节拍演奏中键（W） (Rhythm Middle Key W) | Rhythm | `bottom_center` | `(0, -110)` | `(640, 610)` | Center of the middle rhythm performance key. |
| 18 | `rhythm_key_d` | 节拍演奏右键（D） (Rhythm Right Key D) | Rhythm | `bottom_center` | `(180, -110)` | `(820, 610)` | Center of the right rhythm performance key. |

### 4.2 ROI Slots (`rois`, 33 Total)

| # | Slot Key | UI Label (CN / EN) | Group | Anchor | Default `(x, y, w, h)` | `1280×720` Pixel Box | Template Override Path (`overrides/images/`) |
| ---: | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| 1 | `bite_search` | 黄钩咬钩图标搜索区 (Bite Icon Search) | Fishing | `center` | `(-560, -320, 1120, 620)` | `(80, 40, 1120, 620)` | `fishing/bite_icon.png` |
| 2 | `red_line` | 鱼线变红检测区 (Red-Line Detection) | Fishing | `center` | `(-560, -260, 1120, 480)` | `(80, 100, 1120, 480)` | None |
| 3 | `fish_detect` | 鱼影检测区（YOLO） (Fish Shadow YOLO) | Fishing | `center` | `(-608, -268, 1216, 493)` | `(32, 92, 1216, 493)` | None |
| 4 | `rod_action` | 持竿动作图标框 (Rod Action Icon) | Fishing | `bottom_right` | `(-172, -416, 114, 112)` | `(1108, 304, 114, 112)` | `fishing/rod_action_icon.png` |
| 5 | `hunger_zero` | 零饥饿数字 `0` 框 (Zero-Stamina `0`) | Eating | `bottom_right` | `(-202, -486, 46, 46)` | `(1078, 234, 46, 46)` | `exploration/food_zero_mask.png` |
| 6 | `food_slot` | 快捷食物槽图标框 (Quick Food Slot) | Eating | `bottom_right` | `(-162, -510, 94, 94)` | `(1118, 210, 94, 94)` | `exploration/food_empty.png` |
| 7 | `low_stamina_strip` | 低体力暗条预检框 (Low-Stamina Dark Strip) | Eating | `top_center` | `(-55, 168, 110, 34)` | `(585, 168, 110, 34)` | `exploration/food_no_stamina.png` |
| 8 | `low_stamina_toast` | 低体力吐司框 (Low-Stamina Toast) | Eating | `top_center` | `(-260, 148, 520, 74)` | `(380, 148, 520, 74)` | None |
| 9 | `center_toast` | 中央提示吐司 OCR 框 (Center Toast OCR) | Core / Fishing | `top_center` | `(-380, 110, 760, 250)` | `(260, 110, 760, 250)` | None |
| 10 | `bubble_interior` | 对话气泡奶油底色框 (Bubble Cream Interior) | Dialogue | `bottom_center` | `(-280, -185, 560, 145)` | `(360, 535, 560, 145)` | None |
| 11 | `bubble_quote` | 对话气泡引号框 (Bubble Quote Mark) | Dialogue | `bottom_center` | `(286, -240, 68, 50)` | `(926, 480, 68, 50)` | `dialogue/bubble_quote.png` |
| 12 | `dialogue_choice` | 分支选项胶囊框 (Dialogue Choice Pills) | Dialogue | `center_right` | `(-630, -280, 560, 500)` | `(650, 80, 560, 500)` | None |
| 13 | `dialogue_dots` | 三点等待波浪框 (Wait Dots `○ ○ ○`) | Dialogue | `bottom_center` | `(-35, -58, 70, 33)` | `(605, 662, 70, 33)` | `dialogue/continue_dots.png` |
| 14 | `dialogue_arrow` | 泪滴继续箭头框 (Teardrop Continue Arrow) | Dialogue | `bottom_center` | `(-25, -38, 50, 36)` | `(615, 682, 50, 36)` | `dialogue/continue_cream.png` |
| 15 | `dialogue_text` | 新图鉴对白 OCR 框 (Dialogue Text OCR) | Fishing / Dialogue | `bottom_center` | `(-315, -200, 625, 145)` | `(325, 520, 625, 145)` | None |
| 16 | `catch_toast` | 左侧获得鱼名 OCR 框 (Catch Toast OCR) | Fishing | `center_left` | `(55, 20, 220, 68)` | `(55, 380, 220, 68)` | None |
| 17 | `overeat_choice` | 过饱确认选项框 (Overeat Confirm Choices) | Eating | `center_right` | `(-630, -100, 560, 280)` | `(650, 260, 560, 280)` | None |
| 18 | `title_btn` | 标题开始 / 进入按钮 OCR 框 (Title Button OCR) | Startup | `bottom_center` | `(-160, -175, 320, 95)` | `(480, 545, 320, 95)` | None |
| 19 | `top_right_hud` | 右上角主世界 HUD 框 (Top-Right HUD) | Startup / Core | `top_right` | `(-420, 0, 420, 120)` | `(860, 0, 420, 120)` | None |
| 20 | `phone_dock` | 手机底栏 Dock 框 (Phone Bottom Dock) | Daily | `bottom_left` | `(100, -155, 470, 140)` | `(100, 565, 470, 140)` | `ui/phone_mail.png` / `ui/phone_settings.png` |
| 21 | `phone_apps` | 手机应用网格 OCR 框 (Phone App Grid OCR) | Daily | `top_left` | `(90, 140, 505, 450)` | `(90, 140, 505, 450)` | None |
| 22 | `center_dialog` | 中央确认 / 更新 / 登录弹窗框 (Center Modal Dialog) | Startup / Daily | `center` | `(-320, -180, 640, 380)` | `(320, 180, 640, 380)` | None |
| 23 | `reward_prompt` | 奖励弹窗「点击继续」框 (Reward Tap-to-Continue) | Daily | `bottom_center` | `(-220, -160, 440, 150)` | `(420, 560, 440, 150)` | None |
| 24 | `reward_title` | 奖励弹窗标题 OCR 框 (Reward Title OCR) | Daily | `top_center` | `(-160, 110, 320, 95)` | `(480, 110, 320, 95)` | None |
| 25 | `close_x` | 右上角关闭按钮「×」框 (Top-Right Close ×) | Daily | `top_right` | `(-130, 0, 130, 100)` | `(1150, 0, 130, 100)` | `ui/close_x.png` |
| 26 | `catch_search` | 黄色钳子 / 捕虫图标搜索区 (Tongs / Bug Icon Search) | Exploration | `center` | `(-400, -260, 800, 460)` | `(240, 100, 800, 460)` | `exploration/tongs_catch_icon.png` / `bug_catch_icon.png` |
| 27 | `pickup_prompt` | 拾取 / 采集交互胶囊框 (Pickup / Interact Capsule) | Exploration | `center_right` | `(-630, -120, 500, 320)` | `(650, 240, 500, 320)` | `exploration/pickup_text.png` |
| 28 | `item_tag` | 地上物品名牌 OCR 框 (Ground Item Tag OCR) | Exploration | `center` | `(-320, -210, 640, 410)` | `(320, 150, 640, 410)` | None |
| 29 | `jump_prompt` | 黄色跳跃提示框 (Yellow Jump Prompt) | Exploration | `bottom_right` | `(-356, -377, 136, 136)` | `(924, 343, 136, 136)` | None |
| 30 | `cook_skip` | 烹饪跳过按钮框 (Cooking Skip Button) | Exploration | `top_right` | `(-200, 10, 180, 80)` | `(1080, 10, 180, 80)` | `exploration/cook_skip_icon.png` |
| 31 | `rhythm_banner` | 演奏听音 / 回放横幅框 (Rhythm Listen / Play Banner) | Rhythm | `top_center` | `(-140, 176, 280, 58)` | `(500, 176, 280, 58)` | `rhythm/banner_play.png` / `banner_listen.png` |
| 32 | `rhythm_host` | 演奏主持人姿态匹配框 (Rhythm Host Pose Box) | Rhythm | `center` | `(-70, -30, 140, 180)` | `(570, 330, 140, 180)` | `rhythm/host_idle_1.png` |
| 33 | `beacon_search` | 寻路信标靶心搜索区 (Beacon Bullseye Search) | Navigation | `center` | `(-620, -320, 1240, 610)` | `(20, 40, 1240, 610)` | `nav/beacon_bullseye.png` |

---

## 5. Symptom-Driven Calibration Order

Instead of editing every slot, fix only the module showing offsets:

1. **Phone menu or popups fail to open/close**: Check `phone_button` (make sure no third-party FPS overlay sits on `(62, 34)`), `phone_dock`, `phone_apps`, `close_x`, `close_button`, and `reward_dismiss`.
2. **Fishing fails to detect equipped rod or quick food**: Verify `cast_button`, `rod_action`, `eat_button`, `food_slot`, and `hunger_zero`. If `rod_action` misses your client's rod icon, crop the white rod silhouette inside `rod_action` to `overrides/images/fishing/rod_action_icon.png`.
3. **False bites or missed bites**: Capture the bite splash with **5-Frame Burst**, tighten `bite_search` away from bright gold HUD badges, and optionally re-crop `fishing/bite_icon.png`.
4. **Patrol movement or camera rotation stalls**: Check `joystick_center` (keep clear of the left back-gesture inset), `camera_drag_center`, `jump_button`, `sprint_button`, and `beacon_search`.
5. **Foreground exploration assist misses pickups or tongs**: Verify `interact_button`, `pickup_prompt`, `item_tag`, `catch_search`, `cook_skip`, and `jump_prompt`.
6. **Dialogue stalls or rhythm notes drift**: Check `bubble_interior`, `bubble_quote`, `dialogue_choice`, `dialogue_dots`, and `dialogue_arrow` for dialogue; check `rhythm_banner`, `rhythm_host`, and `rhythm_key_a` / `w` / `d` for rhythm (adjust `Rhythm_ReplayBiasMs` between `-100` and `100` ms for audio latency before moving keys).

> [!NOTE]
> Advanced users connected via the local MCP bridge can also inspect, benchmark, and write overrides programmatically using `get_anchor_overrides`, `set_anchor_override`, `reset_anchor_overrides`, and `crop_and_test_template`. See the [Local MCP Server Guide](mcp-guide.md).

---

## 6. Exporting, Sharing & Resetting Calibration Packs

- **Export Calibration Pack (`.zip`)**: Bundles your entire `<piRoot>/overrides/` folder to a local `.zip` file via Android's system file picker (SAF) for device migration or sharing with players on the exact same phone model and resolution.
- **Import Calibration Pack (`.zip`)**: Validates every archive entry against path-traversal (`..`) attacks before extracting into `<piRoot>/overrides/`.
- **Reset Overrides**: Reset individual slots, a single category, or the entire resolution profile inside Calibration Mode to return cleanly to the `default_anchors.json` baseline.
