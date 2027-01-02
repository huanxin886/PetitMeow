# PetitMeow Mobile Visual Asset Index & Navigation Architecture

[简体中文](../../zh/dev/mobile-asset-and-nav-index.md) · **English** | [Home](../../../README.en.md) · [User Manual](../user/manual.md) · [Changelog](../../../CHANGELOG.en.md) · [Build Guide](../../../BUILDING.en.md)

- **Baseline Version**: `v0.4.13` (MaaFramework `v6.0.0`)
- **Standard Resolution Baseline**: `1280 × 720` (landscape 16:9 baseline for background virtual displays; `resource_1080p/` applies only to designated foreground or `hd_1080p` scenarios)
- **Upstream Algorithm Reference**: [`architect9331/MaaPetit`](https://github.com/architect9331/MaaPetit) (read-only reference)

## 1. Visual Templates, Embedded Classifiers & Model Inventory

### 1.1 On-Disk Templates by Directory (`90` 720P PNGs + `52`-File 1080P Layer)

| Directory (under `resource/resource/image/`) | 720P Files | Contents & Primary Consumers |
| :--- | ---: | :--- |
| `ui/` | 8 | Top-right close `X`, phone dock Mail/Settings icons, Account tab, orange gift badge, flying/drifting meteor icons, and Return Home button (`perception/claim_vision.cpp`, `maa_agent_recognitions.cpp`, `tasks/routine/task_open_meteors.cpp`) |
| `fishing/` | 5 | Equipped-rod button, unlocked/locked cast bobbers, gold-teardrop yellow-hook bite icon, and reserved tool-wheel rod icon (`services/tool_service.cpp`, `perception/bobber_vision.cpp`, `tasks/fishing/bite_detector.cpp`) |
| `exploration/` | 39 | Tongs and bug-net teardrops, grass/sand `拾取` (Pick up) capsule, dual-ring jump icon, 7 stamina/food-slot and portable food-bag templates, 20 bilingual cooking and Miracle Feast modal templates, 3 crafting templates, and 5 `planet_gift/` helper templates |
| `dialogue/` | 4 | Bubble top-right quote mark, cream/gold pulsing continue teardrops, and cutscene three-dot wait wave (`perception/dialogue_detector.cpp`) |
| `nav/` | 2 | Overworld tracking-beacon bullseye and Stellar Bay NPC map icon (`perception/claim_vision.cpp`) |
| `neighbors/` | 12 | `128×128` offline portraits for all 12 Stellar Bay neighbors (used by the in-app Neighbor Directory, preference scanner, and compact config cards) |
| `rhythm/` | 20 | Rhythm event Listen/Play banners, 9 host pose templates, `free_press_w` prompt, song-card header, and 7 stage/plaza sign-up board templates (`perception/rhythm_vision.cpp`, `perception/rhythm/`) |
| **720P Total** | **90** | Paired with `resource/resource_1080p/` containing **52 files** (51 1080P PNG templates + `default_anchors.json`) |

- **4 permanently blocked PC keycap templates** (Android has no keyboard keycaps; rejected at build time by `scripts/build-resource-pack.ps1`): `exploration/cook_skip_esc.png`, `exploration/food_z_key.png`, `exploration/interact_f.png` (replaced on mobile by `detect_dark_interact_pills` + OCR), and `fishing/tool_tab.png`.
- **Embedded C++ static INT8 classifiers (zero `.onnx` on disk) & ONNX suite**:
  - **Embedded resident classifiers**: 4-class cast-reticle classifier `ReticleTinyClassifier` (`agent/src/perception/reticle_tiny_classifier.cpp`, retiring on-disk `reticle_cls.onnx`) and 25-class unified HUD/tool classifier `HudIconTinyClassifier` (`agent/src/perception/hud_icon_tiny_classifier.cpp`, accelerating startup HUD gating, pond fishing, axe detection, jump prompts, and light-background close `X`).
  - **Unified item & flower recognition**: `BackpackItemRecognizer` (`agent/src/perception/onnx/backpack_item_recognizer.cpp`, covering v3.2 `4,072` backpack item classes and `186` flower prototypes).
  - **19 `manifest.json` model entries**: 8 dual-precision vision model pairs (`fish_det`, `coastal_seg`, `beach_seg`, `inland_seg_v7`, `chop_tile_seg`, `chop_viewgen_seg`, `beachcombing_det`, and `beachcombing_det_crop` base + `_int8.onnx` = 16 files) + 3 required PP-OCRv6 small assets (`det.onnx`, `rec.onnx`, `keys.txt`). Exact byte sizes and SHA-256 digests live in [`resource/manifest.json`](../../../resource/manifest.json) and [`THIRD_PARTY_NOTICES.md`](../../../THIRD_PARTY_NOTICES.md).

### 1.2 Original 37-Template Mobile Capture Baseline

| Category | Baseline Total | Mobile Native (`1280×720`) | PC Carryover (Scene-Gated) | Unreferenced in C++ |
| :--- | ---: | ---: | ---: | ---: |
| `ui/` | 5 | **4** | 1 | 0 |
| `fishing/` | 5 | **5** (100%) | 0 | 1 (`wheel_rod_icon.png`) |
| `exploration/` | 10 | **3** | 7 | 0 |
| `dialogue/` | 4 | **3** (75%) | 1 | 0 |
| `nav/` | 2 | **2** (100%) | 0 | 1 (`npc_aisashani.png`) |
| `rhythm/` | 11 | 0 | 11 | 0 |
| **Total** | **37** | **17** (45.9%) | **20** (54.1%) | **2** |

---

## 2. Core 37-Template Call Sites & Thresholds (Verified `agent/src/` Paths)

### 2.1 `ui/` (5 Baseline Templates + 3 Extended Templates)

| Relative Path | Size / Mode | Status | Source Sample | `agent/src/` Call Sites | ROI / Scales / Threshold | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `ui/close_x.png` | `44×38 RGB` | Mobile Native | `03_settings.png` | `perception/claim_vision.cpp:90,93`; `tasks/lifecycle/task_recovery.cpp:185` | `close_x (1150,0,130,100)` / 5 scales / gray CC>=0.78 | Top-right close `X` across Settings/Mail/Events/Map (measured >=0.92, cross-checked by `hud_icon_tiny`) |
| `ui/phone_mail.png` | `39×31 RGB` | Mobile Native | `21b_phone_after_mail.png` | `perception/claim_vision.cpp:97,100`; `maa_agent_recognitions.cpp:86` | `phone_dock (100,565,470,140)` / 5 scales / gray CC>=0.74 | Phone dock Mailbox icon without unread badge |
| `ui/phone_settings.png` | `42×42 RGB` | Mobile Native | `21b_phone_after_mail.png` | `perception/claim_vision.cpp:104,107`; `maa_agent_recognitions.cpp:87` | `phone_dock (100,565,470,140)` / 5 scales / gray CC>=0.74 | Phone dock Settings gear icon |
| `ui/settings_account.png` | `40×40 RGB` | Mobile Native | `03_settings.png` | `perception/claim_vision.cpp:111,114` | Left rail `(20,95,100,420)` / 5 scales / gray CC>=0.72 | Settings left vertical capsule `账号` (Account) |
| `ui/gift_badge.png` | `20×20 RGB` | PC Carryover | N/A | `perception/claim_vision.cpp:83,86`; `maa_agent_recognitions.cpp:85` | Footprints/Encyclopedia ROI / 5 scales / white-ribbon prefilter + HSV orange + CC>=0.78 | Recapture when an unclaimed orange gift badge appears on mobile |

> `ui/` also includes `ui/meteor_flying.png` and `ui/meteor_drifting.png` (`maa_agent_recognitions.cpp:102-103`, `tasks/routine/task_open_meteors.cpp:355,363`) plus `ui/return_home.png` (`tasks/lifecycle/recovery_visit_unstuck.cpp:123`, `tasks/routine/task_claim_basic.cpp:729`).

### 2.2 `fishing/` (5 Templates: 100% Mobile Native)

| Relative Path | Size / Mode | Status | Source Sample | `agent/src/` Call Sites | ROI / Scales / Threshold | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `fishing/rod_action_icon.png` | `64×64 L` | Mobile Native | `30_holding_rod.png` | `services/tool_service.cpp:62,125`; `tasks/fishing/core/fishing_hud_probe.cpp:19,24` | `rod_action (1108,304,114,112)` / 5 scales / gray CC>=0.62 | Right-side `(1165,360)` tool-switch round button (hidden while cast line waits; positives `0.992..1.000`) |
| `fishing/cast_bobber_miss.png` | `30×38 RGB` | Mobile Native | `40_bobber_hold.png` | `perception/bobber_vision.cpp:150,154` | `fish_detect (32,92,1216,493)` / 6 scales `0.80..1.16` / whiteness high-pass CC>=0.56 | White unlocked bobber while holding `(1136,546)` to aim |
| `fishing/cast_bobber_hit.png` | `30×38 RGB` | Mobile Native | `81_aim_2.png` | `perception/bobber_vision.cpp:142,146` | Same ROI + 4-class `ReticleTinyClassifier` | Solid white oval ring shown when aim locks onto a fish shadow |
| `fishing/bite_icon.png` | `26×34 RGB` | Mobile Native | `82_bite_hit.png` | `tasks/fishing/bite_detector.cpp:378,390` | `bite_search (80,40,1120,620)` / 30Hz zero-resize yellow-hook detector + 8 scales CC>=0.78 & Sq>=0.70 | Gold teardrop with dark-brown hook (independent frame `CC=0.995, Sq=0.998`; rejects gray quest beacons and HUD corners) |
| `fishing/wheel_rod_icon.png` | `46×46 L` | Mobile Native (Reserved) | `29_tool_wheel.png` | Unreferenced (`services/tool_service.cpp` uses OCR + `hud_icon_tiny`) | N/A | Expanded tool-bar `钓竿` (Fishing Rod) icon kept for future use |

### 2.3 `exploration/` (10 Baseline Templates; 39 Total Files on Disk)

| Relative Path | Size / Mode | Status | Source Sample | `agent/src/` Call Sites | ROI / Scales / Threshold | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `exploration/tongs_catch_icon.png` | `53×58 RGBA` | Mobile Native | `78a_urchin_icon.png` | `perception/exploration_vision.cpp:902,917`; `perception/tongs_catch_detector.cpp:197`; `services/tool_service.cpp:91` | `catch_search (240,100,800,460)` / 0.5× HSV yellow blob + 5 scales BGR+Alpha CC>=0.82 | Independent frames scored `0.997..0.998`; teardrop alpha fill ratio `0.690` |
| `exploration/bug_catch_icon.png` | `53×58 RGBA` | Mobile Native | `91_user_bug_1280x720.png` | `perception/exploration_vision.cpp:909,917`; `perception/tongs_catch_detector.cpp:205`; `services/tool_service.cpp:81` | Same ROI (cross-compared with `tongs` in the same box to prevent false triggers) | Restored at 16:9 from virtual-display capture |
| `exploration/pickup_text.png` | `84×36 RGB` | Mobile Native | `66a_coral_near.png` | `perception/exploration_vision.cpp:693,698` | `pickup_prompt (650,240,500,320)` / gray CC>=0.86 & Sq>=0.88 | Scored `1.000` on grass and sand; non-`拾取` capsules route through dark-capsule detector + OCR |
| `exploration/food_empty.png` | `33×30 RGB` | PC Carryover | N/A | `perception/food_vision.cpp:224,230` | `food_slot (1118,210,94,94)` / gray CC>=0.78 | Capture when the quick-food slot empties to the fork/spoon placeholder |
| `exploration/food_zero_mask.png` | `15×20 L` | PC Carryover | N/A | `perception/food_vision.cpp:215,221` | `hunger_zero (1078,234,46,46)` / HSV orange + CC>=0.76 | Capture when stamina hits orange `0` |
| `exploration/food_no_stamina.png` | `66×24 L` | PC Carryover | N/A | `perception/food_vision.cpp:233,239` | `low_stamina_strip (585,192,110,38)` / gray CC>=0.78 | Capture when acting at `0` stamina displays the `没有力气` (No stamina) strip |
| `exploration/cook_skip_icon.png` | `22×21 RGBA` | PC Carryover | N/A | `perception/exploration_vision.cpp:318`; `tasks/craft_shop/cooking_vision.cpp:402`; `tasks/craft_shop/crafting_vision.cpp:67` | `cook_skip (1080,10,180,80)` / gray+Alpha CC>=0.76 | Top-right `跳过` (Skip) button during cooking or crafting |
| `exploration/cook_reward_continue.png` | `102×21 RGB` | PC Carryover | N/A | `perception/exploration_vision.cpp:325`; `tasks/craft_shop/cooking_vision.cpp:408` | `BottomCenter(-110,-100,220,80)` / gray CC>=0.72 | Bottom `点击继续` prompt on cooking result modal (paired with `_en.png`) |
| `exploration/cook_reward_title.png` | `80×29 RGB` | PC Carryover | N/A | `perception/exploration_vision.cpp:332`; `tasks/craft_shop/cooking_vision.cpp:406` | `TopCenter(-95,130,195,85)` / gray CC>=0.72 | Top gold header on cooking result modal (paired with `_en.png`) |
| `exploration/cook_showcase_leaves.png` | `210×44 RGB` | PC Carryover | N/A | `perception/exploration_vision.cpp:339`; `tasks/craft_shop/cooking_vision.cpp:403` | `BottomLeft(0,-54,225,54)` / gray CC>=0.76 | Bottom-left leaf ornament on cooking showcase screen |

### 2.4 `dialogue/` (4 Templates: 3 Native / 1 Carryover)

| Relative Path | Size / Mode | Status | Source Sample | `agent/src/` Call Sites | ROI / Threshold | Measured Scores & Calibration Notes |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `dialogue/bubble_quote.png` | `31×21 RGBA` | Mobile Native | `126b_dlg_ready.png` `@(942,495)` | `perception/dialogue_detector.cpp:48,54` | `(926,480,68,50)` / 1.0× BGR+Alpha Sq>=0.95 & CC>=0.88 | Synced in [`coord_mapper.cpp:75`](../../../agent/src/common/runtime/coord_mapper.cpp) and [`default_anchors.json:170`](../../../resource/resource/presets/default_anchors.json); 9/9 positives `1.0000`, 0/194 false positives |
| `dialogue/continue_cream.png` | `23×18 RGBA` | Mobile Native | `126b_dlg_ready.png` `@(629,687)` | `perception/dialogue_detector.cpp:58` | `dialogue_arrow (615,682,50,36)` / 1.0× Sq>=0.91 & CC>=0.72 | Solid mask `opaque=0.717` with zero background bleed; independent frame `1.0000/0.9999`, 0/194 false positives |
| `dialogue/continue_gold.png` | `23×18 RGBA` | Mobile Native | `126c_dlg_gold.png` `@(629,693)` | `perception/dialogue_detector.cpp:58` | `dialogue_arrow (615,682,50,36)` / 1.0× Sq>=0.91 & CC>=0.72 | Joint evaluation with `cream` hits `12/12` pulsing frames (min `Sq=0.9637, CC=0.9213`) |
| `dialogue/continue_dots.png` | `46×16 RGBA` | PC Carryover | N/A | `perception/dialogue_detector.cpp:73,80` | `dialogue_dots (605,662,70,33)` / 1.0× Sq>=0.91 & CC>=0.75 | Appears only during unskippable cutscene waits; backed up by `dialogue_dots_geom` geometric detector |

Mobile `1280×720` dialogue ROIs (defined in [`agent/src/common/runtime/coord_mapper.cpp:74-80`](../../../agent/src/common/runtime/coord_mapper.cpp) and [`default_anchors.json:163-204`](../../../resource/resource/presets/default_anchors.json)):

- `bubble_interior`: `(360, 535, 560, 145)`, cream background ratio `0.836..0.985` (threshold `>= 0.62`).
- `bubble_quote`: `{Anchor::BottomCenter, 286.0, -240.0, 68.0, 50.0}` -> `(926, 480, 68, 50)`.
- `dialogue_choice`: `{Anchor::CenterRight, -610.0, -232.0, 430.0, 382.0}` -> `(670, 128, 430, 382)`, avoiding top-right HUD, bottom-right action buttons, and center toasts while covering right-side choice capsules.
- `dialogue_text`: `{Anchor::BottomCenter, -315.0, -200.0, 625.0, 145.0}` -> `(325, 520, 625, 145)`, covering the full 3-line mobile text union `(340, 536, 430, 112)`.

### 2.5 `nav/` & `rhythm/` (2 Navigation + 11 Baseline Rhythm Templates)

| Relative Path | Size / Mode | Status | `agent/src/` Call Sites | ROI / Threshold & Notes |
| :--- | :--- | :--- | :--- | :--- |
| `nav/beacon_bullseye.png` | `32×32 RGB` | Mobile Native | `perception/claim_vision.cpp:1093,1098` | `beacon_search (20,40,1240,610)` / 0.5× coarse + 1.0× ellipse mask CC>=0.82 |
| `nav/npc_aisashani.png` | `64×64 RGB` | Mobile Native (Reserved) | Unreferenced in C++ | Cropped from map bottom bar slot 5 `(594,602)` for future map-NPC targeting |
| `rhythm/banner_listen.png` | `256×46 RGBA` | PC Carryover | `perception/rhythm_vision.cpp:79,86` | `rhythm_banner (500,176,280,58)`, `仔细聆听` (Listen Carefully) banner |
| `rhythm/banner_play.png` | `148×46 RGBA` | PC Carryover | `perception/rhythm_vision.cpp:82,87` | `rhythm_banner (500,176,280,58)`, `演奏` (Play) banner |
| `rhythm/host_{idle_1,idle_2,a,a_on,d,d_on,w,w_in,w_on}.png` (9 files) | `140×180 RGB` | PC Carryover | `perception/rhythm_vision.cpp:91-99` | `rhythm_host (570,330,140,180)`, complemented by 24 built-in audio beat charts and `free_press_w.png` detection |

---

## 3. In-Game Phone 18-App + 5-Dock Coordinates (`1280×720` Virtual Display)

The in-game phone bezel spans `x=126..591, y=12..710` with top-left close `X` at `(72,62)` (box `(53,43,54,52)`) and 4 icon column centers at `x = 198 / 305 / 412 / 519`. **Never inject Android `keyevent 4` (Back)** because it terminates the Unity game process immediately.

### 3.1 18-App Grid Coordinates

| Grid Slot | App Name (CN / EN) | 720P Coords (Top / Scrolled) | Status | Exit Behavior & Runtime Notes |
| :--- | :--- | :--- | :--- | :--- |
| Row 1 Col 1 | `奇物商城` (Curio Shop) | Top `(198,192)` | Captured (5 tabs) | Contains paid items; `OverlayGuard` and `PetitSafeClaimButtonReco` block spend keywords with zero taps |
| Row 1 Col 2 | `星海唤舟` (Star Voyage) | Top `(305,192)` | Captured | Gacha portal; never triggered by automation |
| Row 1 Col 3 | `活动中心` (Event Center) | Top `(412,192)` | Captured (8 tabs) | 4 Recommended + 4 Discover tabs; top-right close `(1212,46)` |
| Row 1 Col 4 | `络米足迹` (Loomi Footprints) | Top `(519,192)` | Captured + verified | Top-right close `(1212,47)`; supports hourly / half-hourly scheduled claiming |
| Row 2 Col 1 | `万象收藏` (Encyclopedia) | Top `(198,316)` | Captured + verified | Top-right close `(1212,47)`; `PetitAlbumSync` exits subpages and the phone menu back to overworld HUD |
| Row 2 Col 2 | `穿搭` (Wardrobe) | Top `(305,316)` | Captured | Shows first-time Makeup/Hair tutorial highlight |
| Row 2 Col 3 | `友呼` (Friend Call) | Top `(412,316)` | Captured (2 tabs) | Visitors / Friends; no red/green call buttons when idle |
| Row 2 Col 4 | `星湾` (Stellar Bay) | Top `(519,316)` | Captured | Matches top-right overworld HUD `(1060,51)` |
| Row 3 Col 1 | `问田` (Farming) | Top `(198,445)` / Bottom `(198,266)` | Captured | Cream-background negative sample for dialogue checks |
| Row 3 Col 2 | `星订单` (Star Orders) | Top `(305,445)` / Bottom `(305,266)` | Captured | Tapping close `(1210,48)` **exits straight to overworld** (bypasses phone menu) |
| Row 3 Col 3 | `备忘录` (Memo) | Top `(412,445)` / Bottom `(412,266)` | Captured | Left overworld memo tracker is excluded via `PhoneMenuTrackerExclude` |
| Row 3 Col 4 | `小栖地` (Habitat) | Top `(519,445)` / Bottom `(519,266)` | Captured | Tapping close `(1210,48)` **exits straight to overworld** |
| Row 4 Col 1 | `创想卡集` (DIY Handbook) | Bottom `(198,392)` | Captured | Cream-background negative sample |
| Row 4 Col 2 | `地图` (Map) | Bottom `(305,392)` (mid `(282,570)`) | Captured | Expand animation `>1.2s`; wait `~2.0s` before sampling |
| Row 4 Col 3 | `生活指南` (Life Guide) | Bottom `(412,392)` | Captured | Cream-background negative sample |
| Row 4 Col 4 | `相机` (Camera) | Bottom `(519,392)` | Captured | First-time tutorial requires tapping left lens rail `(80,362)` before close `(1230,44)` |
| Row 5 Col 1 | `相册` (Album) | Bottom `(198,516)` | Captured | In-game photo album |
| Row 5 Col 2 | `脱离` (Unstuck) | Bottom `(305,516)` | Restricted | Forced unstuck teleport; invoked only by the tier-2 unstuck recovery FSM |

### 3.2 Bottom 5-Dock Coordinates (Box `(158,612,400,83)`)

| Slot | Icon Name (CN / EN) | 720P Center | Status | UI Layout & Safety Rules |
| :---: | :--- | :--- | :--- | :--- |
| 1 | `设置` (Settings) | `(200,650)` | Captured (5 tabs) | Left rail `x=70`: Controls `(157)` / Graphics `(231)` / Audio `(300)` / Language `(369)` / Account `(436)`; close `(1212,46)`; Android Graphics has 13 options and no standalone FPS toggle |
| 2 | `公告` (Announcements) | `(278,650)` | Captured (2 tabs) | Close `(1090,95)` |
| 3 | `客服` (Support) | `(358,650)` | Skipped | External WebView; untouched by automation |
| 4 | `邮件` (Mail) | `(436,650)` | Captured | Mailbox; close `(1212,46)` |
| 5 | `切换/登出` (Switch / Logout) | `(518,650)` | **Forbidden** | Never tapped to preserve the active login session |

Global daily reset occurs at **06:00** (UTC+8, with intraday refreshes at `00 / 06 / 10 / 16 / 18 / 22`).

---

## 4. Map & Navigation Subsystem Comparison (PC `MaaPetit` vs Android `PetitMeow`)

| Subsystem | PC `MaaPetit` Reference | Android `PetitMeow` C++20 Implementation (`agent/src/`) | Status |
| :--- | :--- | :--- | :--- |
| **Panorama stitching & localization** | `MapViewSession`, `detect_map_player_arrow`, `IslandPanoramaCache`, `CoastDeadReckoner` | `tasks/nav/`: max-zoom `flat_grid` stitching + linear-light shading correction + BPP `208×144` terrain fusion + `IslandPanoramaCache` + one-shot subpixel calibration + 4-ary heap A\* / dual-layer EDT obstacle clearance + `SpotTour` set-cover and directed `2-opt/Or-opt` routing | Active |
| **Mobile world-map entry** | Keyboard `M` key | Top-left phone button `(62,34)` -> Map `(282,570)` / `(305,392)`; bottom tabs Neighbors `(152,497)` / Facilities `(302,497)` / Houses `(448,497)`; NPC card Locate `(1101,499)`; close `(1212,46)` | Mapped |
| **Live minimap & zone editor** | No client minimap | In-app `LiveMinimapCard` / `IslandMapEditorScreen` (include/exclude zones and task start-point pin) + virtual-display `FloatingMinimapController` (hard-guarded by `(shizuku \| root) && activeVirtualDisplayId > 0`) | Active |
| **Joystick, camera yaw & casting** | Win32 `WASD` + relative mouse delta | `tasks/explore/virtual_joystick.cpp` (multi-touch + single-finger Accessibility fallback), `<=650 px/s` constant-speed yaw + `PETIT_DISPLAY_SHORT_SIDE` physical DPI scaling, full-screen cast drag (`max_stick_radius_720=420`) + `v040_adaptive` all-day casting | Active |
| **Woodcutting, paving, pond & 6-pond** | White-line woodcutting, road classification, pond fishing + `inland_seg` | `tasks/woodcutting/` (white-line + low-angle `chop_viewgen_seg` + orchard selection + standalone `task_woodcut_pickup.cpp`), `tasks/fishing/paving.cpp` (7 day/night road materials), `tasks/fishing/task_pond.cpp` (`inland_seg_v7` + `hud_icon_tiny`), and `tasks/fishing/six_pond/` (all-weather mask + SDF 6-pond chain fishing + optional Turbo Cast) | Active |
| **Coastal patrol, beachcombing & stall engine** | Optical flow + ORB odometry + bridge IPM+SIFT | `tasks/fishing/patrol/` & `tasks/explore/`: `beach_seg` shoal isolation, `terrain_zones.bin` cross-island true-shoal classifier with 3-mode serpentine sweeps, 15-class `beachcombing_det*` multi-frame tracking, large-pier centerline Dijkstra escape, and unified tri-state motion stall engine (`common/vision/motion_observability.cpp`) | Active |
| **Planet blueprint construction** | None | `tasks/blueprint/` + `capability/BlueprintTools.kt` (14 MCP tools): defaults to read-only `dry_run`; `verified_batch` is gated by B1/B3 calibration and supports explicit L3 live visual calibration handoff for 29-tile road/white-line stamping and 4-phase terrain/water construction (`blueprint_live_runner.cpp`) | Active (read-only default gate) |

---

**Related Docs**: [System Architecture](architecture.md) · [CI / CD Workflows](ci-workflows.md) · [Build Guide](../../../BUILDING.en.md) · [Calibration Guide](../user/calibration-guide.md)
