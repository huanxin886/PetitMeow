# PetitMeow Complete User Manual (v0.4.13)

[简体中文](../../zh/user/manual.md) · **English** | [Home](../../../README.en.md) · [Backend Setup](setup-backends.md) · [Live Calibration](calibration-guide.md) · [Remote Control & Notifications](qqbot-guide.md) · [Local MCP Guide](mcp-guide.md) · [Changelog](../../../CHANGELOG.en.md)

> [!IMPORTANT]
> **Free & Open-Source Notice**: PetitMeow is permanently free and open source under `AGPL-3.0-only`, with no paid groups, license keys, or feature paywalls. Official builds are published on [GitHub Releases](https://github.com/huanxin886/PetitMeow/releases), with an optional CDN mirror on [MirrorChyan](https://mirrorchyan.com/en/projects?rid=PetitMeow) (`rid=PetitMeow`). If you paid a third-party seller for this app, request a refund and report the listing.

---

## Quick Start

Most Android 10+ phones get up and running in **3 steps (~3 minutes)** with zero manual coordinate calibration:

1. **Authorize an execution backend** (**Settings -> Execution Backend**):
   - **Shizuku (Recommended)**: Uses Android 11+ on-device Wireless Debugging (or a one-time PC `adb` command per reboot on Android 10) to run *Petit Planet* silently inside a `1280×720` background virtual display while you use other apps or turn off the screen.
   - **Root**: Zero-pairing setup on rooted phones, emulators, and cloud phones (if an Android 10 cloud phone shows video yet ignores taps, turn on **Root Privileged Touch `uid=0`**).
   - **Accessibility + MediaProjection**: Zero-privilege foreground mode on Android 9+ (on Android 13+, allow restricted settings in App Info first; on Android 14–16, always pick **Entire screen** in the capture dialog).
   - Full per-OS and OEM keep-alive instructions: [Backend Setup Guide](setup-backends.md).
2. **Set two in-game display baselines**:
   - Open in-game **Phone -> Settings -> Display**, set **UI Indent (`UI缩进`) to `0`**, and lock frame rate to **30 FPS**.
   - **Keep background mode at `1280×720` (720P, 240 DPI)**: `1280×720` is the standard baseline resolution for the background virtual display and all full-automation vision tasks. The bundled `hd_1080p` (`1920×1080`) asset layer applies only to designated foreground/high-DPI adaptation scenarios (such as foreground companion exploration assist). Simplified Chinese, Traditional Chinese, and English client lexicons are supported.
3. **Pick a preset and tap Start**:
   - Open the **Tasks** tab, apply one of the **8 built-in presets**, and tap **Start**.
   - **Emergency Stop at any time**: Press **Volume Down** during a run (or press **Volume Up + Volume Down together within `300ms`** from any screen when Accessibility is enabled) to halt immediately and release every touch contact via RAII `TouchGuard`.

### 30-Second Pre-Run Checklist

Verify these six points before hitting **Start** to avoid 90% of first-run issues:

- **Idle overworld HUD**: Stand in the open world with no active dialogue, backpack, map, or reward popup blocking the screen (unless a task specifically asks you to start at a stove, crafting table, or shop shelf).
- **`1280×720` background virtual display active**: Keep background mode enabled at its default `1280×720` baseline for full automation, and check **`PetitStartApp`** when launching a cold game session into the virtual display.
- **HarmonyOS / EMUI "Smart resolution" turned off**: On Huawei/Honor devices, turn off **Smart resolution** under system **Settings -> Display & brightness -> Screen resolution** so off-screen surfaces do not rescale mid-run.
- **No clickable overlay on top-left `(62, 34)`**: Close third-party FPS meters or OEM game-booster pills that sit over the top-left in-game phone icon. Also remove *Petit Planet* from OEM Game Turbo / Game Space (see [OEM Keep-Alive Table](setup-backends.md#5-oem-background-keep-alive--game-booster-pitfalls)).
- **Teleport to Galactic Bazaar first for Bazaar tasks**: Your home planet has no top-right Bazaar Guide button, so `PetitClaimBazaarDaily`, `PetitBazaarBridgeFishing`, and `PetitRhythmChallenge` require arriving at Galactic Bazaar first.
- **Quick food & battery exemption**: Equip stamina food in your quick-eat slot before long fishing/gathering sessions, and set battery usage to **Unrestricted** for both PetitMeow and Shizuku.

### Quick Preset Decision Path

Not sure which of the **8 built-in presets** to load first? Match your goal below:

| Your Goal | Preset to Pick (`ID`) | Where to Stand & Prerequisites | Default Queued Tasks & Stop Behavior |
| :--- | :--- | :--- | :--- |
| Sweep daily mail, check-ins, footprints, omnidex & bazaar | **Daily Claims Suite** (`DailyClaims`) | Idle overworld (teleport to Bazaar if claiming Bazaar daily) | `PetitClaimMail` + `PetitClaimEvents` + `PetitClaimFootprints` + `PetitClaimEncyclopedia` + `PetitClaimBazaarDaily` (`PetitStartApp`, `PetitRedeemCodes`, and `PetitStopApp` pre-added unchecked for one-tap opt-in). |
| Fish at one spot without moving | **Fixed Auto-Fishing** (`FixedFishing`) | Stand facing water with rod equipped | `PetitFixedFishing` (`20` casts default, `v040_adaptive`, ONNX fish shadow + knock-audio hook + auto-eat + `45ms/115ms` gentle red-line pulse). |
| Cruise the entire island coastline hands-free | **Coastal Patrol Fishing** (`CoastalFishing`) | Anywhere on your island (auto-navigates to coast first) | `PetitStartApp` + `PetitCoastalFishing` (`coastal_visual` 2D contour patrol, `v040_adaptive`, smart sprint, knock-audio hook; unlimited until custom stop or `5m` no-catch guard). |
| Test shoreline obstacle bypass without fishing | **Pure Coastal Patrol Acceptance** (`CoastalPatrolAcceptance`) | Standing near the shoreline | `PetitStartApp` + `PetitCoastalFishing` (`PatrolOnly = on`, map-nav & auto-eat disabled) to verify continuous shoreline tracking and pier turns. |
| Collect shells, coral & tongs creatures on a timer | **Timed Coastal Pickup** (`CoastalPickup`) | Anywhere on your island (auto-navigates to coast) | `PetitCoastalPickup` (`5 min` / `1` cycle default, `hybrid_pd_map` shoal sweep, shells & coral only, snowballs blocked, clamming tongs chained). |
| Shake fruit & chop trees along a white-line road | **Auto Woodcutting** (`AutoWoodcutting`) | Start of your soil road + green-field white line | `PetitAutoWoodcutting` (`white_line` route, `3.5s` chop hold, `07:00–16:00` sun compensation, auto-equip axe, auto-pickup & auto-eat; no island map init required). |
| Patrol paved or white-line inland fish ponds | **Inland Lake Fishing** (`InlandLakeFishing`) | Start of continuous pond white line or paved path, camera tilted down | `PetitInlandLakeFishing` (`white_line` route, `v040_adaptive`, `inland_seg_v7` hot-spring/pond water segmentation; stops at open path end or custom catch/time cap). |
| Play manually while PetitMeow handles QTEs & prompts | **Full Exploration Assist** (`ExplorationFull`) | Active foreground or interactive preview session | `PetitExplorationAssist` enabling 9 concurrent helpers: rhythm, dialogue (pauses on choices), auto-eat, auto-reel, pickup (snowballs off), jump, tongs, bug net, and cooking skip. |

---

## Table of Contents

1. [Hardware Configuration Tiers & Device Check](#hardware-configuration-tiers--device-check)
2. [Main Interface & Task Queue](#main-interface--task-queue)
3. [All 63 Tasks Across 8 Groups](#all-63-tasks-across-8-groups)
4. [Auto-Fishing Deep Dive](#auto-fishing-deep-dive)
5. [Gathering, Woodcutting, Flowers, Cooking & Rhythm](#gathering-woodcutting-flowers-cooking--rhythm)
6. [Workbenches, Aggregator Plaza, Island Map & Blueprints](#workbenches-aggregator-plaza-island-map--blueprints)
7. [High-Frequency Option Tuning, Virtual Display & ONNX Benchmark](#high-frequency-option-tuning-virtual-display--onnx-benchmark)
8. [Ed25519 Hotfixes, Resource Packs & Full Backup](#ed25519-hotfixes-resource-packs--full-backup)
9. [Privacy, Self-Hosted Telemetry & Diagnostics](#privacy-self-hosted-telemetry--diagnostics)
10. [Troubleshooting Matrix (FAQ)](#troubleshooting-matrix-faq)

---

## Hardware Configuration Tiers & Device Check

Open **Settings -> Check Device Config** to inspect your phone's Android API level, 64-bit ABI, CPU core count and clock speed, kernel/free RAM, post-install free storage, backend authorization, and ONNX asset health. Ratings are calibrated against *Petit Planet*'s official Android specifications (**Official Minimum**: Snapdragon 855 / Dimensity 1000 / Kirin 990, 6 GB RAM, Android 9+, `>= 12 GB` game storage; **Official Recommended**: Snapdragon 8 Gen 1 / Dimensity 9000 / Kirin 9010, 8 GB+ RAM, Android 16+) plus PetitMeow's virtual display and local vision overhead. When SELinux hides CPU clock frequencies, PetitMeow caps the badge at **Recommended** without showing false startup warnings.

| Tier | Hardware & Runtime Thresholds | Expected Behavior |
| :--- | :--- | :--- |
| **Best Performance** | Android 12+ (API `>= 31`), `arm64-v8a` / `x86_64`, `>= 8` cores @ `>= 2.8 GHz` (or `>= 12` threads @ `>= 2.3 GHz`), 12 GB+ nominal RAM (`>= 9.0 GiB` kernel, `>= 2.5 GiB` free), `>= 6.0 GiB` free storage after game install, Shizuku/Root ready | Smooth multi-thread ONNX inference and long unattended background virtual-display runs; starts silently. |
| **Recommended** | Android 10+ (API `>= 29`), 64-bit ABI, `>= 4` cores @ `>= 2.2 GHz` (ceiling when clock read is OS-restricted), 8 GB nominal RAM (`>= 6.5 GiB` kernel, `>= 1.0 GiB` free), `>= 2.0 GiB` free storage, Shizuku/Root available | Full `1280×720` background virtual display and vision model concurrency; starts silently. |
| **May Have Issues** | Android 9 (foreground-only), 2–3 cores, `1.6–2.2 GHz` clock, 6 GB nominal RAM (`4.5–6.5 GiB` kernel, LMK eviction risk), `< 1.0 GiB` free RAM, `0.5–2.0 GiB` free storage, Accessibility-only mode, or partial vision assets | Runnable with lower frame rates, foreground-only limits, or background eviction risk; shows a pre-start warning (with resettable "Never prompt again"). |
| **Unusable** | Below Android 9, 32-bit-only `armeabi-v7a`, emulator missing `x86_64` native libs, single-core or `< 1.6 GHz` CPU, `< 4.5 GiB` total RAM (`<= 4 GB` class), `< 512 MiB` free storage, or corrupted resource pack | Native library load errors or out-of-memory crashes expected; displays a strong blocking warning before start. |

---

## Main Interface & Task Queue

PetitMeow organizes daily operation across four primary areas plus quick search:

- **Home**: Displays Shizuku / Root / Accessibility connection readiness, active virtual display status (`Ready`, `Task running`, `Off-display`), announcement updates, and shortcut tiles into offline/online workbenches and Live Calibration.
- **Tasks**:
  - **Profile Switcher & Queue**: Create multiple named profiles (for example "Morning Dailies", "Overnight Six-Pond", "White-Line Timber"), toggle tasks on or off, drag to reorder, tap any task to edit its options, and configure **Page Loop** (`count`, `interval_secs`, `stop_on_error`).
  - **Quick Options -> Auto Settings**: Houses the **Disable Live Preview** toggle when background virtual-display mode is active (stops UI video rendering to cut heat while keeping background AI vision running).
  - **Petit Planet Tools**: Direct launcher for all 15+ built-in workbenches (**Aggregator Plaza**, **Flower Workbench**, **Recipe Workbench**, **Crop & Compost Center**, **Living & Crafting**, **Starsea Handbook**, **Neighbors Handbook**, **Creature Encyclopedia**, **Galactic Bazaar**, **Daily Checklist**, **Blueprint Packs**, **Live Island Minimap**, **Harvest Stats**, **Local Gallery**, and **Redeem Codes**).
  - **Logs & Run Diagnostics**: Multi-tab diagnostics sheet (**Summary**, **Timing Cards**, **Logs**, **Screenshots**) with one-tap **`petit_diag_*.zip`** export.
  - **Task Scheduler**: Time-based profile triggers with screen wake/unlock helper, foreground app blacklist (skips scheduled launch while blacklisted apps are active), trigger history log, and one-tap OEM autostart deep-linking.
- **Stats (Unified Harvest Ledger)**: Tracks catches, beach pickups, cast-strategy hit rates, and `loomix.fun` coin profits partitioned by the **`06:00` game day** and isolated per game account.
- **Settings & Pinyin Search**:
  - Use the top **Search settings** bar in **Settings** to jump straight to any backend, display, thermal, inference, notification, MCP, or backup control.
  - Across **Aggregator Plaza**, **Living & Crafting**, **Starsea Handbook**, **Neighbors Handbook**, **Crop Workbench**, and **Creature Encyclopedia**, every search box supports offline **Pinyin Search** (`PinyinSearch`): match Chinese items by full pinyin (`shiyutang`), initials (`syt` for 时鱼汤, `lc` for 凉草, `sgtz` for 手工图桌), `v`/`u` umlaut equivalence (`lvxrk` or `luxrk` for 绿向日葵), or mixed Hanzi + initials (`凉草db`), while preserving exact 8-letter uppercase Star Code lookups.

### Global Options (Shared Across Tasks)

1. **`Game_ClientServer` (Game Server / Client)**: Globally selects **Official CN** (`com.miHoYo.Planet`, default), **Bilibili** (`com.miHoYo.Planet.bilibili`), **Global** (`com.HoYoverse.Planet`), or **Custom** (`Game_CustomPackage`). Automatically propagates to `PetitStartApp`, `PetitStopApp`, `PetitIslandMapInit`, `PetitIslandMapUpdate`, `PetitAutoWoodcutting`, `PetitPlanetBlueprintBuild`, and **Aggregator Plaza** region defaults. Individual start/stop tasks can still override it locally.
2. **`Global_FootprintsUnifiedPolicy` (Unified Loomi Footprints Claim Policy)**: Shared by all fishing tasks that enable `AutoClaimFootprints` with `UseUnifiedTime = on`, preventing mid-bite menu interruptions. Supports **`scheduled`** (`05:50` daily pre-reset batch claim, default), **`periodic`** (top-of-hour `hourly` or `half_hourly` natural clock boundaries + `05:50` catch-up), **`interval`** (`30–240 min`, default `60 min`), **`hybrid`** (interval + daily `05:50` floor), and **`realtime`** (immediate badge trigger).

---

## All 63 Tasks Across 8 Groups

The `v0.4.13` resource pack defines **63 tasks · 8 groups · 8 presets · 436 options**. Expand any group below for starting prerequisites, safety hard-locks, and key parameters.

### Group 1: Game Control (`game_control`, 2 Tasks)

| # | Task ID | UI Name & What It Does | Key Options & Guardrails |
| ---: | :--- | :--- | :--- |
| 1 | `PetitStartApp` | **Launch & Enter Petit Planet**: Starts the target package inside the active display (or `1280×720` virtual display), taps Start/Enter Game, handles hot-update restarts, waits safely on login CAPTCHAs, dismisses entry notices, and confirms 2 consecutive overworld HUD frames. | `StartApp_Server` (`follow_global` default), `StartApp_TimeoutS` (`60–900s`, default `300s`), `StartApp_AutoRelaunch` (`on` waits 3s and relaunches after in-game update prompts). |
| 2 | `PetitStopApp` | **Close Petit Planet**: Force-stops the allowlisted game package after dailies or overnight runs to save battery. | `StopApp_Server` (`follow_global` default). |

### Group 2: Routine, Social, Scanning & Glenn Shop (`routine`, 20 Tasks)

| # | Task ID | UI Name & Starting Screen | Key Options & Safety Hard-Locks |
| ---: | :--- | :--- | :--- |
| 3 | `PetitClaimMail` | **Claim Mailbox** (overworld): Opens Phone -> Mailbox, claims both Daily and System mail tabs, and closes reward modals. | `Mail_DeleteRead` (`off` default keeps mail history; `on` deletes read mail after claiming). |
| 4 | `PetitClaimEvents` | **Event Center Check-In & Claims** (overworld): Sweeps red-dot event tabs and 7-day tea check-in cards. | `Events_MaxRounds` (`1–30`, default `6`). **Hard-locked to skip** purchase, top-up, redirect, unlock, exchange, gacha, and wish buttons. |
| 5 | `PetitClaimFootprints` | **Claim Loomi Footprints** (overworld): Follows orange jump arrows and gift badges across permanent and daily tabs, verifying badge disappearance to prevent loops. | `Footprints_Scope` (`all` permanent + daily default, or `daily_only`), `Footprints_MaxRounds` (`1–100`, default `40`). |
| 6 | `PetitClaimEncyclopedia` | **Claim Omnidex Rewards** (overworld): Scans collection gift badges and tab signatures to claim newly completed milestones. | `Encyclopedia_MaxRounds` (`1–100`, default `30`). |
| 7 | `PetitAlbumSync` | **Sync Omnidex Progress** (overworld): Pages through all **6 categories** (Creatures [Aquatic/Land/Shore], Plants, Furniture, Clothing, Dishes, Misc) including scrollable left sub-tabs and grayscale-vs-color unlock checks, with resume support. | `AlbumSync_Categories` (`all` or single category/sub-type), `AlbumSync_Speed` (`0` Slow to `3` Turbo, default `1` Standard), `AlbumSync_Overwrite` (`off` union merge default; `on` overwrites selected category). |
| 8 | `PetitClaimBazaarDaily` | **Claim Galactic Bazaar Daily** (must stand in **Galactic Bazaar**): Claims daily panel rewards and clears popups. | `BazaarDaily_MaxRounds` (`1–50`, default `12`), `BazaarDaily_AutoReturnHome` (`off` stays in Bazaar; `on` teleports back to your home planet afterward). |
| 9 | `PetitVisitStarCode` | **Star Code Visit** (overworld, or one-tap from **Aggregator Plaza**): Visits a target planet by 4–32 char Star Code with automatic log redaction. | `StarVisit_Code` (supports hyphens, masked in UI/logs), `StarVisit_SkipAnimation` (`Yes` default skips flight cutscene). |
| 10 | `PetitRedeemCodes` | **Batch Redeem Gift Codes** (overworld): Enters Settings -> Account -> Redeem, claims **11 built-in open-beta codes** plus custom codes, remembers redeemed hashes per UID, and logs valid/used/expired counts. | `Redeem_UseBuiltin` (`on` default), `Redeem_CustomCodes` (comma- or space-separated list; also manageable in **Petit Planet Tools -> Redeem Codes**). |
| 11 | `PetitOpenMeteors` | **Auto-Open Meteors** (overworld): Opens Backpack -> Consumables and opens Flying and/or Drifting Meteors for postcard rewards. | `Meteor_Types` (`all`, `flying`, `drifting`), `Meteor_MaxOpen` (`0` unlimited up to 500 hard cap, or `10`/`20`/`50`/`100`). |
| 12 | `PetitDailyFriendChat` | **Daily Friend Chat** (idle overworld): Opens Phone -> Friend Call -> Star Friends and sends emoji greetings across your friend list. | `FriendChat_FilterEnabled` (`off` greets all friends; `on` enables OCR full-name **Allowlist** or **Blocklist**), `FriendChat_EmojiMode` (`random` or `fixed` row/column). |
| 13 | `PetitDailyNeighbor` | **Daily Neighbor Visit & Gifting** (overworld): Checks Phone -> Map -> Neighbors for unfinished daily chat/gift checkmarks, tracks blue beacons (including entering/exiting neighbor houses), gifts favorite items across **12 neighbor preference profiles**, and writes the Daily Neighbor Report. | Per-neighbor chat/gift cards (`DailyNeighbor_Plan`), `DailyNeighbor_PreferFavorite` (`on`), `DailyNeighbor_GiftCategory` (`auto` across all 6 bag tabs while protecting radiant/non-allowlisted gold items), `DailyNeighbor_GiftItems` priority list, `DailyNeighbor_NavTimeout` (`60s`), plus optional `AcceptRequests`, `UseSpecialAbility` (Medowlyn/Dorjelang/Rebella/Harpeno free abilities; zero paid/gem taps), and `InviteCompanion`. |
| 14 | `PetitNeighborPreferenceScan` | **Scan Stellar Bay Neighbor Preferences** (neighbor profile screen or launched from **Stats / Neighbors Handbook**): Read-only page scan of **10 Stellar Bay neighbors** syncing love/like/dislike unlocks and settled status into your local **Neighbors Handbook**. | Zero options required; strictly read-only with zero paid interactions. |
| 15 | `PetitBackpackScan` | **6-Tab Full Backpack Scan** (open backpack, or auto-open): Scans Consumables, Planting & Materials, Creatures, Clothing, Furniture, and Others using the local NCNN item classifier + glyph digit reader + OCR fallback to sync **Living & Crafting** inventory. | `BackpackScan_Tabs` (`all` or single tab), `BackpackScan_AutoOpen` (`off` requires backpack open; `on` taps Backpack from HUD). **Safety abort**: halts immediately if opened inside Glenn's sell screen. |
| 16 | `PetitFurnitureDyeing` | **Furniture Dyeing for Loomi Footprints** (Backpack -> Furniture tab or open dye screen): Rotates 8 dye swatches skipping the active gold-bordered swatch, verifies confirmation popups across 2 consecutive frames, and farms dyeing footprints. | `FurnitureDyeing_Rounds` (`1–999`, default `5`), `FurnitureDyeing_StartColor` (`auto` or swatch `0..7`). **Hard-blocks store/payment popups** and stops immediately when `色彩罐头不足` (insufficient dye cans) appears. |
| 17 | `PetitNpcChat` | **Neighbor NPC Multi-Round Chat** (near NPC or overworld): Runs `1–999` or `infinite` dialogue loops for affinity/footprint milestones with **17 neighbor shortcuts** or custom name matching. | `NpcChat_Target` (`any` or preset neighbor), `NpcChat_TargetName`, `NpcChat_NavMode` (`auto` pathfinds if not in front; `nearby_only` stays put indoors), `NpcChat_Rounds` (`1`..`250`, `custom` `1–999`, or `rounds_infinite`). |
| 18 | `PetitShopBulkBuy` | **Glenn Shop Bulk Purchase** (inside Glenn's shop, or auto-navigate): Buys preset or custom items across all 4 shop tabs (`备忘所需`, `杂货小物`, `缤纷园艺`, `服饰家居`), drags quantity sliders to each item's cap, skips sold-out/insufficient-coin items, and exits cleanly via a 4-step dialogue chain. | `ShopBuy_ItemsList` (defaults to meat, eggs, milk: `groceries:肉,groceries:蛋,groceries:奶`), `ShopBuy_MaxBatch` (`Yes`), `ShopBuy_Loops` (`5`..`50` or `custom`, default `10`), `ShopBuy_AutoClose` (`Yes`), `ShopBuy_AutoNavigate` (`No` default; `Yes` walks to Glenn from overworld). |
| 19 | `PetitShopItemScan` | **Glenn Shop Shelf Scanner** (Glenn's shop shelf screen, or launched from **Aggregator Plaza**): Read-only scan of daily items, coin prices, and sold-out tags across Fashion & Home, Garden, and Groceries. | `ShopItemScan_Tabs` (`all`, `fashion`, `garden`, `groceries`), `ShopItemScan_AutoPublishDraft` (`on` writes a local **Aggregator Plaza** draft banner for manual review; **never buys, sells, or uploads silently**). |
| 20 | `PetitGlenSellDailyFish` | **Glenn Daily Fish Pre-Selector** (Glenn's Sell screen): Checks boxes for today's caught fish while honoring per-slot reserve counts and skipping undonated or radiant fish. | `GlenSell_QuotaMode` (`TodayQuota` default, `Unlimited`, or `AllSpecies` which forces reserve `>= 1`), `GlenSell_ExcludeUndonated` (`Yes`), `GlenSell_ExcludeRadiant` (`Yes`), `GlenSell_ReserveCount` (`Keep0`/`Keep1`/`Keep2`/`Keep5` per bag slot). **Permanently hard-locked never to tap Sell**; you review and confirm manually. |
| 21 | `PetitGlenSellDishes` | **Glenn Dish Price Scan & Pre-Selector** (Glenn's Sell screen, or launched from **Recipe Workbench**): Either scans per-slot dish prices and stamina back to the **Dish Disposal** panel (`scan`), or pre-selects dishes matching a disposal plan after verifying unit prices (`preselect`). | `GlenSellDishes_Mode` (`scan` default or `preselect`), `GlenSellDishes_PlanJson` (dispatched by Recipe Workbench), `GlenSellDishes_ProtectBuff` (`Yes` skips buff dishes), `GlenSellDishes_ProtectMiracle` (`Yes` skips Miracle Feasts). **Permanently hard-locked never to tap Sell**. |
| 22 | `PetitStaminaResupply` | **Automated Stamina Food Resupply** (overworld): Walks to Glenn's shop to buy meat and eggs, deploys portable cookware outdoors, cooks stamina dishes (default Steamed Meat Pie with Egg `肉饼蒸蛋`), and stows the cookware afterward. | `StaminaResupply_Recipe` (5 stamina recipes), `StaminaResupply_CookRounds` (`1–200`, default `20`), `StaminaResupply_MaxQuality` (`blue` default; **never uses radiant ingredients**), `StaminaResupply_BuyIngredients` (`on`), `StaminaResupply_ReturnToCoast` (`off` default; `on` walks back to shore). |

### Group 3: Auto-Fishing (`periodic`, 6 Tasks)

| # | Task ID | Scenario & Starting Position | Key Features & Options |
| ---: | :--- | :--- | :--- |
| 23 | `PetitFixedFishing` | **Fixed-Spot Fishing**: Stand facing water with rod equipped. | `Fishing_MaxCasts` (`1–200`, default `20`) or `Fishing_CustomStop`, 6 cast strategies (`v040_adaptive` default), `Fishing_TargetQuality` (`all`, `gold_priority`, `small`, `medium`, `large`, `golden`), `Fishing_UseOnnx`, `Fishing_UseKnockAudio`, `Fishing_GentleRedline`, `Fishing_AutoEat`, `Fishing_RadiantScreenshot`. |
| 24 | `PetitCoastalFishing` | **Coastal Patrol Fishing**: Stand by the sea (or anywhere on the island with `CoastalFish_MapNavToStart = on`). | `CoastalFish_NavMode` (`coastal_visual` r115–r142 2D contour P/PD patrol, `map_patrol`, or `white_line`), 180-deg pier/harbor visual exit, `CoastalFish_ContinuousSprint` (`smart` default / `always` / `off`), `CoastalFish_NoCatchStopMin` (`5m` default), `CoastalFish_VisitUnstuck` + `CoastalFish_VisitStarCode`, Star Order patrol check & Loomi Footprints linkage. |
| 25 | `PetitRiverFishing` | **River Patrol Fishing**: Stand beside an inland natural river. | `RiverFish_NavMode` (`river_visual` default, `map_patrol`, `white_line`), `RiverFish_PatrolMode` (`loop` / `one_way`), ONNX river water segmentation + fish shadow detection, knock-audio bite, and auto-eat. |
| 26 | `PetitInlandLakeFishing` | **Inland Pond Line Fishing**: Stand at the start of a continuous pond-side path with camera pitched down. | `PondFish_NavMode` (`white_line` default or `map_patrol`), `PondFish_RouteMaterial` (`white_line`, `urban_asphalt`, `retro_street`, `square_stone`, `fan_stone`, `multi_road`, or `custom` HSV), `inland_seg_v7` hot-spring/night-water 4-class model, dry-bank safe cancel, `PondFish_FastBite` (`240×240` bobber ROI), `PondFish_NoCatchNotify` (`5m`), `PondFish_AutoAcceptVisit` (2-frame friend allowlist). |
| 27 | `PetitBazaarBridgeFishing` | **Galactic Bazaar Bridge Fishing**: Stand at any corner or entrance of the Galactic Bazaar arch bridge. | Cruises an H-shaped route across all 4 bridge corners; `BazaarFish_AvoidCompetition` (`on` politely skips corners occupied by other fishing players). |
| 28 | `PetitSixPondFishing` | **Dual-Row Six-Pond Clockwise Fishing**: Dedicated **native 16:9 zero-calibration** mode for standard 6-pond blueprints. Stand anywhere on the deck where pond water is visible. | Locks onto water geometry across all seasons (including snow reset) and loops clockwise across 4 stations (`a1 -> a2 -> b1 -> b2`). Includes `SixPond_TurboCastV4` (`on` default, pre-biased right-pond camera & concurrent station transitions), `SixPond_TravelFood` (`on` eats during cross-deck walks), `SixPond_FastBite` (`on`), `SixPond_StopLimits` (`max_catches` / `laps`), `SixPond_RouteOnly` (1-lap dry test), and `SixPond_AutoAcceptVisit`. |

### Group 4: Gathering, Woodcutting & Flowers (`gathering`, 8 Tasks)

| # | Task ID | Scenario & How It Works | Key Options |
| ---: | :--- | :--- | :--- |
| 29 | `PetitCoastalPickup` | **Timed Coastal Pickup**: Dual-lane anti-wade beachcombing for shells and coral branches while chaining clamming tongs and blocking winter snowballs. | **3+1 `CoastalPickup_NavMode` options** (`hybrid_pd_map` recommended, `coastal_visual`, `map_patrol`, `white_line`), `CoastalPickup_PatrolMinutes` (`5m`), `CoastalPickup_IntervalMinutes` (`30m`), `CoastalPickup_MaxCycles` (`1`, or `0` continuous), `CoastalPickup_BlockSnowball` (`on`), `CoastalPickup_EnableTongs` (`on`). |
| 30 | `PetitAutoTongs` | **Auto Clamming Tongs**: Half-res yellow candidate pre-filter + 5-scale masked template match for clamming prompts (`0.42s` hold-and-release). | `Tongs_MaxCatches` (`0` unlimited), `Tongs_AutoEat` (`on`), `Tongs_MaxMinutes` (`0` continuous). |
| 31 | `PetitAutoBugCatch` | **Auto Bug Catching**: Half-res yellow pre-filter + 5-scale masked template match to swing the bug net automatically. | `BugCatch_MaxCatches` (`0` unlimited), `BugCatch_AutoEat` (`on`), `BugCatch_MaxMinutes` (`0` continuous). |
| 32 | `PetitAutoPickup` | **Auto Pickup / Harvest**: Charcoal-brown interact capsule detector + local OCR signature cache (never misclicks NPCs, chairs, or `"打开冰箱"` compound furniture prompts). | `Pickup_TriggerMode` (`tap` for shells, `hold` for flowers, `step_forward` for wood drops), independent switches for `AllowPick` (`on`), `AllowHarvest` (`off`), `AllowSnowball` (`off`), `AllowOpen` (`off` exact `"打开"` chests only), plus `Whitelist` / `Blacklist`. |
| 33 | `PetitAutoWoodcutting` | **Auto Woodcutting**: Follows `耕种土路` (soil road) stamped with `绿茵场` (green-field white line) and `原始沙土路` (sand chop stations) using 5-class `chop_viewgen_seg`, auto-equips axe, shakes fruit first, chops timber, and auto-stops after 100 empty-tree steps. | `Wood_RouteStyle` (`white_line` default, `low_angle_backward` for tall canopies, or `orchard_select` using exported `Wood_OrchardCode`), `Wood_LineWalk` (`forward`, `side_left`, `side_right`), `Wood_HoldChopSeconds` (`3.5s`), `Wood_SunHours` (`07:00–16:00`), `Wood_MapNavToStart`. |
| 34 | `PetitWoodcutPickup` | **Standalone Forest Drop Pickup**: Walks your white-line orchard route strictly to collect leftover wood and fruit drops (**never swings an axe, never consumes food**). | `WoodcutPickup_WalkMode` (`forward` default, `side`, `low_angle`), `WoodcutPickup_MaxMinutes` (`30m` default; also auto-finishes early after **2 consecutive loops with zero new drops** and guards against full-bag stalls). |
| 35 | `PetitAutoFlowerPicking` | **White-Line Auto Flower Picking**: Cruises straight white-line segments without swinging the camera, pauses every N steps to turn left/right toward flowerbeds, holds `拾取` for `3×3` / `3×2` area harvesting (skipping picked buds), and sweeps corners automatically. | `Flower_NavMode` (`white_line` or `map_patrol`), `Flower_LineDetector` (`ai` semantic segmentation resists white lilies, or `cv`), `Flower_HarvestSides` (`both`, `left`, `right`), `Flower_StepsPerStop` (`2` default for `3×3` overlap), `Flower_HoldPickupSeconds` (`0.85s`), `Flower_DeadEndMode` (`stop` / `uturn` / `loop`), `Flower_PatrolOnly`. |
| 36 | `PetitFlowerPlacement` | **Automated Flower Layout Placement**: In build/planting mode, drags flower plants onto grid cells according to a **Flower Workbench** JSON plan (prioritizing current bag page, preview checks, and breakpoint resume), or scans held flower stock. | `FlowerPlacement_Mode` (`place` up to `15×15` plots, or `scan` inventory), `FlowerPlacement_PlanJson` (one-tap dispatched from **Flower Workbench**). |

### Group 5: Crafting, Cooking & Rhythm (`crafting`, 9 Tasks)

| # | Task ID | Scenario & How It Works | Key Options & Ingredient Guards |
| ---: | :--- | :--- | :--- |
| 37 | `PetitAutoCooking` | **Auto Cooking** (stove screen): Multi-dish plan execution or continuous `5x` batch cooking (`+` max-out) with 2-frame ingredient quality verification, or `assist_only` animation skip. | `Cooking_Mode` (`auto_cook` / `assist_only`), `Cooking_Plan` (populated from **Recipe Workbench**), `Cooking_MaxQuality` (`blue` default; **permanently blocks radiant/unknown ingredients**), `Cooking_StopWhenDailyFull` (stops dish once daily proficiency caps), `Cooking_MiracleFeastScreenshot` (UID-masked PNG under `overrides/cooking_screenshots/miracle_feast`). |
| 38 | `PetitValueCook` | **Value-Rounding Auto-Cook** (stove Free Cooking screen): Uses `ingredient_tiers.json` (`392` entries) and the perfect-proficiency `×1.2` decile rounding formula `floor((raw_total × 12 + 5) / 10)` to pick multi-ingredient combos that gain extra rounded coins per pot. | `ValueCook_Least` (`best` `+0.4` coins/dish default, `good` `+0.2`, `even` `>= 0`), `ValueCook_MaxPortions` (`0` until exhausted), difficulty gates for `FruitTier` (`tree`..`limited`), `VegetableTier` (`bamboo`..`bred`), `FishTier` (`home`..`limited`), `FlowerTier` (`shop`..`limited`), `ValueCook_MaxQuality` (`white` default; **never uses radiant**), `ValueCook_MaxStars` (`2★` default), `ValueCook_Keep` per-star reserve, `ValueCook_Preview` (zero-touch dry calculation). |
| 39 | `PetitCookingInventoryScan` | **Scan Cooking Pantry** (stove Free Cooking ingredient list): Read-only page scan of ingredient star tiers and stack counts into **Recipe Workbench** (`Unread` slots preserved safely; never starts cooking). | Zero options; strictly read-only. |
| 40 | `PetitCookingRecipeScan` | **Scan Cooking Recipes** (stove Recipe catalog): Read-only traversal across all 4 recipe tabs syncing Chef Level, unlocked dishes, proficiency bars, and unmastered flags into **Recipe Workbench** without touching Omnidex marks. | Zero options; strictly read-only. |
| 41 | `PetitRecipeExplore` | **Standalone Recipe Exploration** (stove screen): Discovers unlearned recipes under strict quality, reserve, and crab anti-burn guards. | `RecipeExplore_Mode`: `hint` (**zero-click, zero-cost** hint extraction, default), `current` (single dish), `pending` (batch unmastered), or `catalog` (full 4-tab sweep). `RecipeExplore_MaxQuality` (`blue` default), `RecipeExplore_Reserve` (`1` default), `RecipeExplore_MaxRuns` (`5`). **Radiant creatures and unknown modals are always auto-cancelled**. |
| 42 | `PetitAssistCrafting` | **Workbench Batch Crafting**: Active `5x` (`+` max-out) continuous crafting or `assist_only` skip/continue helper. | `Crafting_Mode` (`auto_craft` / `assist_only`), `Crafting_MaxBatch` (`Yes`), `Crafting_MaxRounds` (`unlimited` or `5..50`), `Crafting_SkipAnimation`, `Crafting_AutoContinue`. |
| 43 | `PetitCraftQueue` | **Crafting Table Queue Production** (at `手工图桌` crafting table, or dispatched from **Living & Crafting**): Locates queued furniture items and crafts batches up to `99` per item with 2-frame quantity verification and 2-frame settlement checks. | `CraftQueue_PlanJson` (e.g. `{"queue":[{"name":"简木板桥","count":2}]}`). Halts immediately on any count mismatch so materials are never double-spent, and syncs completion back to the **Living & Crafting** queue. |
| 44 | `PetitAutoRhythm` | **Auto Rhythm Performance**: Recognizes listen/play banners, 9 host poses, and game audio across **24 calibrated rhythm charts**, replaying `A` / `W` / `D` keys optimized for 30 FPS mobile capture. | `Rhythm_MaxSongs` (`0` continuous), `Rhythm_ReplayBiasMs` (`-100..100ms`, default `-15ms` lead compensation), `Rhythm_EnableAudio` (`on` default; silent visual fallback). |
| 45 | `PetitRhythmChallenge` | **Looping Rhythm Challenge (Galactic Bazaar)**: Repeatedly registers, matches, clicks early-start when `< 4` players after `Interval`, performs the song, settles rewards, and visually pathfinds back to the signboard. | `RhythmChallenge_Rounds` (`1–9999`, default `2`), `RhythmChallenge_Interval` (early-start retry seconds, default `60s`). |

### Group 6: Mapping, Blueprints & Utilities (`mapping`, 6 Tasks)

| # | Task ID | Purpose & Behavior | Key Options |
| ---: | :--- | :--- | :--- |
| 46 | `PetitIslandMapInit` | **Initialize Island Map**: Stitches a full top-down island panorama and fuses UBLK/BPP terrain elevation & walkability caches while preserving manual zones. | `MapInit_TerrainSource` (`a_plus_b` screenshot + game terrain cache default, `a_only`, `b_only`), `MapInit_SweepMode` (`flat_grid` max-zoom `16×16` region-load stitching default, `adaptive_ocean`, `fixed_grid`), `MapInit_PreserveOverrides` (`on`), `MapInit_ManualZoomGraceS` (`8s` on Accessibility). |
| 47 | `PetitIslandMapUpdate` | **Incremental Island Map Update**: Re-scans your island by fingerprint (or `MapUpdate_IslandId`) to refresh fruit-bearing states and tree positions while keeping 100% of `user_overrides.json`. | `MapUpdate_TerrainSource` (`a_plus_b`), `MapUpdate_SweepMode` (`flat_grid`), `MapUpdate_IslandId`. |
| 48 | `PetitPlanetBlueprintBuild` | **Planet Blueprint Auto-Build (Experimental / Gate-Protected)**: Evaluates the active `world-cell-v1` blueprint pack under `overrides/blueprints/` with 3-way diffing and `KEEP` zone protection. | `Blueprint_Source` (`active_pack`, `user_upload`, `ai_mcp`), `Blueprint_ExecutionMode` (**defaults to zero-touch `dry_run`**; `verified_batch` is fail-closed blocked unless island-binding and B1/B3 visual calibration gates pass), `Blueprint_BatchLimit` (`1`/`3`/`5`/`10` cells), `Blueprint_ConflictPolicy` (`pause_on_any` default), `Blueprint_VerifyIslandMatch` (`on`). |
| 49 | `PetitAutoNavigate` | **Auto Beacon Navigation**: Closed-loop joystick + yaw/pitch tracking toward an on-screen 3D bullseye/NPC beacon or toward the coastline (`coast`), with adaptive pitch polarity and flank unstuck. | `Nav_TargetType` (`npc` / `coast`), `Nav_TargetName`, `Nav_TimeoutS` (`120s`), `Nav_AllowSprint` (`on`), `Nav_AllowJump` (`on`), `Nav_CheckpointDensity` (`low` / `medium` / `high`). |
| 50 | `PetitAutoRecovery` | **Auto Unstuck Recovery**: Standalone recovery via friend/Star-Code planet visit + return home + custom step sequence, or local `in_place_move` unstuck without opening the phone. | `AutoRecovery_CustomMovement` (`visit_return_move` default or `in_place_move`), `AutoRecovery_UseStarCode`, `AutoRecovery_Movements` (JSON `[direction, seconds]` steps, max 20). |
| 51 | `PetitCustomSequence` | **Custom Action Sequence**: Visual builder executing move, wait, normalized `1280×720` tap, and OCR text-tap steps with single-step preview, virtual-display isolation, scheduler support, and remote bot `/start [N]` triggers. | `CustomSeq_StepsJson` (edited visually in the sequence editor). |

### Group 7: Companion Exploration Assist (`assist`, 4 Tasks)

| # | Task ID | Companion Role | Key Options & Circuit Breakers |
| ---: | :--- | :--- | :--- |
| 52 | `PetitExplorationAssist` | **All-in-One Companion Assist**: 11-tier priority scheduler running alongside manual play (Rhythm > Dialogue > Auto-Eat > Auto-Reel > Planet Gift > Pickup > Jump > Tongs/Bug Net > Cooking/Crafting Skip > Optional Footprints/Omnidex). | 26 granular switches (`Explore_PauseOnChoice = on` pauses on dialogue choices; `Explore_PickupAllowSnowball = off`; `Explore_EnablePlanetGift = off` optional Friendship Surprise Box gifting with 5s cooldown). |
| 53 | `PetitAutoReel` | **Manual Cast + Auto-Reel**: You aim and cast manually; PetitMeow watches both the yellow hook icon and knock/splash audio, pulses red-line tension, dismisses new-species cards, and logs OCR catch names. | `AutoReel_MaxCatches` (`0` continuous), `AutoReel_ReelTimeoutS` (`60s`, raise to `75–100s` for giant gold rays), `AutoReel_UseKnockAudio` (`on`), `AutoReel_GentleRedline` (`on`). |
| 54 | `PetitAutoEat` | **Zero-Stamina Auto-Eat**: Dual-track watcher for the orange hollow `0` stamina digit and top low-stamina toasts. Tolerates temporary food-slot hiding during axe swings and cancels overeat modals. | `Food_MaxEatAttempts` (`1–5`, default `2`). **3x accidental portable-meal-pack circuit breaker** auto-closes the pack and halts eating if the quick slot is empty. |
| 55 | `PetitAutoDialogue` | **Auto Dialogue Advance**: Advances cream dialogue bubbles with a `150ms` close-rebound guard, pauses during `○ ○ ○` wait waves, and pauses (or applies sensitive-keyword blocklists) on choice pills. | `Dialogue_PauseOnChoice` (`on` recommended), `Dialogue_TapWhileTyping` (`on`). |

### Group 8: Diagnostics & Experimental Extended Dailies (`developer`, 8 Tasks)

- **56. `PetitInspectUI` (UI Diagnostic Snapshot)**: Captures the current game frame and writes an offline PP-OCRv6 inspection report into `<appFiles>/debug/inspect/` (tagged via `Inspect_Tag`, alphanumeric/`_`/`-` up to 32 chars) for adapting new screens without network uploads.
- **57–63. Experimental Extended Single Dailies** (all include today-completed skip checks and zero-click payment/battle-pass popup blocks):
  - `PetitExtStarAnchor`: Daily Star Anchor limited exchange (`ExtStarAnchor_Limit`: `1` default or `3`).
  - `PetitExtYunguoCommission`: Yunguo Interstellar Express order delivery (`ExtYunguo_MaxOrders`: `1–5`, default `2`).
  - `PetitExtCropMarket`: Crop market high-premium sell trigger (`ExtCropMarket_MinRatio`: `150%` default or `200%`).
  - `PetitExtPhoto78`: Photo 78 & Little Corner daily browse check-in (`ExtPhoto78_BrowseCount`: `1–20`, default `5`).
  - `PetitExtRebelStone`: Daily Rebel Stone interaction & collection.
  - `PetitExtNpcGift`: Single-interaction daily NPC gift trigger.
  - `PetitExtLucaTree`: Daily Luca Tree watering, harvesting, and claim interaction.

---

## Auto-Fishing Deep Dive

### 1. Choosing the Right Fishing Mode & Cast Strategy

- **Standard Cast Strategies**:
  - **`v040_adaptive` (4.0 All-Day Adaptive, Default)**: Handles shifting dawn, midday, sunset, and night water reflections across coast, river, and hot-spring ponds.
  - **`v037_fast_precise` (0.3.7 Fast Precise)**: Shorter aim-to-release lock time for high catches per hour on clear shorelines.
  - **`v034_classic`**: Pre-cast body alignment with early red-knob abort.
  - **`mobile_refined` / `center_recheck` / `flick_cast`** (plus `adaptive_flick`, `independent_reticle`, and six-pond `predictive_flick`): Alternative touch-curve profiles.
  - **Cast falls short or overshoots after switching display mode?** Open **Settings -> Experimental -> Reset Cast Distance Gain Cache** so the adaptive controller re-learns clean distance gains.
- **Dual-Row Six-Pond Turbo Mode (`PetitSixPondFishing`)**:
  - Built specifically for standard dual-row 6-pond blueprints in **native 16:9** (`1280×720` virtual display). Stand anywhere on the pond platform where water is visible: the agent aligns to shoreline geometry across all seasons, loops clockwise through stations `a1 -> a2 -> b1 -> b2`, enables `SixPond_TurboCastV4` (pre-biasing right-side camera angles away from screen edges), eats while walking across sides (`SixPond_TravelFood`), and resets cleanly on snow terrain. Run `SixPond_RouteOnly = on` for 1 lap first if you want to verify a freshly built pond deck.
- **Practical Speedup Tweaks**:
  - If your character is already standing on the beach, river bank, or pond white line, turn **off `MapNavToStart` ("Use Map Navigation to Start Point")** to skip opening the world map on launch.
  - On tight jagged coastlines or narrow pond corners where sprinting overshoots fish shadows, switch **`ContinuousSprint`** from `always` to `smart` or `off` (`EnableSprint = off` on short ponds) for higher first-cast lock accuracy.
  - When targeting heavy gold rays (such as large rare stingrays / 花尾燕魟), raise **`ReelTimeoutS`** from `60s` to `75–100s` so long red-line tug-of-war cycles never time out prematurely.

### 2. Music-Safe Knock-Audio Bite Detection

- `UseKnockAudio` is **enabled by default** across all 6 fishing modes and `PetitAutoReel`.
- On Android 10+, PetitMeow captures audio filtered strictly by the target game's dynamic UID via non-exclusive `AudioPolicy` loopback-and-render (Shizuku / Root) or `AudioPlaybackCapture` (Accessibility).
- **Zero interference with music or videos**: Playing music, podcasts, or videos in other apps on the same phone neither triggers false bites nor mutes *Petit Planet*. Once knock audio is heard, fish-swim-away false aborts are suppressed; if `8 seconds` (`7.5s` in Six-Pond) pass with zero knocks, the rod reels in early to re-cast instead of waiting out the full `20s` timeout. Muted phones or unsupported ROMs fall back silently to pure 30 Hz yellow-hook vision.

### 3. Star Orders, Unified Footprints & Radiant Gallery

- Patrol intervals can check **Star Orders** automatically (filtered by minimum base reward and up to 4 Do-Not-Disturb time windows).
- Enable `AutoClaimFootprints` with `UseUnifiedTime = on` to batch Loomi Footprints claims at `05:50` (or hourly/half-hourly idle gaps) without interrupting active casts, returning automatically to locked top-down camera pitch afterward.
- Turning on **`RadiantScreenshot`** saves non-overwriting PNG snapshots of radiant catches (viewable in **Petit Planet Tools -> Local Gallery**).

---

## Gathering, Woodcutting, Flowers, Cooking & Rhythm

- **Beachcombing 3+1 Navigation Modes (`PetitCoastalPickup`)**:
  1. **`hybrid_pd_map` (`P/PD + Cached Map Hybrid`, Recommended)**: Reads your cached island terrain (auto-discovered on Shizuku/Root) to locate true wide beach shoals for serpentine multi-pass sweeps while ignoring razor-thin wave strips; falls back automatically to pure-vision P/PD if no map cache exists yet.
  2. **`coastal_visual` (`Pure-Vision P/PD Coastal Patrol`)**: Zero-map shoreline hugging dedicated to clamming tongs (paired with `PetitAutoTongs`), intentionally skipping inland shell/coral walks so you never drift off the waterline.
  3. **`map_patrol` (`Cached-Map Beach Nav`)**: Waypoint-driven beach patrol across cached island contours.
  4. **`white_line` (`White-Line / Tile Route Compat`)**: Follows player-laid shoreline paths.
- **Two-Stage Woodcutting + Drop Collection (`PetitAutoWoodcutting` + `PetitWoodcutPickup`)**:
  - Lay `耕种土路` (soil road) stamped with `绿茵场` (green-field white line) and place `原始沙土路` (raw sand tiles) at chop stations. `PetitAutoWoodcutting` uses the 5-class `chop_viewgen_seg` model, auto-equips your axe, shakes fruit before chopping, compensates for dawn/dusk tint via `Wood_SunHours` (`07:00–16:00`), supports `side_left`/`side_right` strafing or `low_angle_backward` for tall south-side canopies, and supports `orchard_select` tree codes.
  - Pair it in a queue with **`PetitWoodcutPickup`**: walks the same white line without swinging an axe or eating food to sweep any occluded timber/fruit drops, stopping automatically after 2 clean empty laps.
- **Value-Cook vs Planned Auto-Cook (`PetitValueCook` vs `PetitAutoCooking`)**:
  - Use **`PetitAutoCooking`** when cooking specific buff dishes, gift dishes, or proficiency targets exported from **Recipe Workbench** (`Cooking_StopWhenDailyFull = Yes` moves to the next dish as soon as daily mastery caps).
  - Use **`PetitValueCook`** at the Free Cooking stove screen to convert surplus common fruit, crops, home fish, and shop flowers into maximum coins: it exploits the `×1.2` perfect-proficiency rounding step (`best` = only combos gaining `+0.4` rounded coins per pot) while respecting your difficulty-tier ceilings, star cap (`1–3★`), per-star `Keep` count, and permanent radiant-ingredient block.

---

## Workbenches, Aggregator Plaza, Island Map & Blueprints

Open **Home** or **Tasks -> Petit Planet Tools** to access PetitMeow's integrated planning suites. All catalogs work offline except **Aggregator Plaza**'s live regional feeds.

### 1. Online Multi-Server Aggregator Plaza (`Aggregator Plaza`)

- **5 Switchable Server Feeds**: Top-bar region pill switches between **CN Aggregator** (full read/write publishing, likes, my posts, and seller identities) and read-only global feeds (**Gameta Asia**, **Gameta US**, **Gameta EU**, **Gameta CHT**), pre-matched to your `Game_ClientServer` package.
- **5 Market Channels**: **Glenn Shop** (with multi-tag drawer, Pinyin search, and **Uncollected only** filter cross-checked against your synced Omnidex), **Crop Prices**, **Featured Flowers**, **Consignment** (with sold-out marking), and **Wanted**. Every listing provides one-tap **Copy Star Code** and **Visit Now** (launches `PetitVisitStarCode` directly).
- **Shopping List & Live Seller Match (`offersToday`)**: Add target furniture, clothing, or garden items (Pinyin supported) and tap **Check Today's Sellers** to cross-match active Glenn Shop listings offering your items today.
- **Crop Price Alerts**: Opt-in (off by default) target-price rules per crop with manual **Check Now** evaluation and direct shortcut to **Notification Settings**.
- **Zero-Silent-Upload Shop Scan & Share-Image OCR Bridge**: Tap the top-bar storefront icon to run `PetitShopItemScan` (or the scanner icon to run offline PP-OCRv6 on a saved share screenshot). Results land in a local **Pending Scan Draft** review banner; nothing is ever published online until you review and click Submit.

### 2. Planet Blueprint Packs & Canvas Editor (`Blueprint Packs`)

- **Persistent Storage**: Packs live under `<piRoot>/overrides/blueprints/` in the `world-cell-v1` coordinate contract (`USER_UPLOAD` or `AI_MCP`) and survive all APK/resource upgrades.
- **4 Ways to Import or Author**:
  1. Upload `.json`, `.zip`, PC `island-roads-v1` JSON, or `tileArt` `.csv` road plans via Android SAF (compiled with optimal `3×3` brush packing).
  2. **Image to Blueprint**: Pick any PNG/JPG reference image, choose target grid dimensions and `(gx, gz)` anchor, and match across **29 road paving materials** and **15 white-line stamps** using **CIELAB ΔE2000** (recommended) or `tileArt` weighted RGB with isolated-pixel despeckling.
  3. **Blueprint Canvas & Material Replacer**: Paint with `1×1` / `3×3` brushes, toggle Daylight vs Match-RGB view, replace single materials or entire color groups, or run **Map Unlocked Tiles** to remap locked road types to your closest unlocked tiles via CIELAB ΔE2000 without touching `KEEP` protected cells.
  4. **AI / MCP Declarative Planning**: Use the built-in BYOK AI Assistant or MCP tools (`blueprint_upsert_pack`, `blueprint_auto_plan_site`, `blueprint_extract_region`) to extract existing UBLK/BPP road layouts or find flat open build sites automatically.
- **Map Location Picker & Read-Only 8-State 3-Way Diff**: Tap **Pick Build Location on Island Map** to place the footprint visually on your cached island panorama, then expand **Diff Preview** to audit `Satisfied` (`Existing` / `Verified`), `Pending`, `Unknown`, `Waiting Sync`, `Blocked`, `Misplaced`, `Conflict`, and `KEEP` zone integrity. `PetitPlanetBlueprintBuild` defaults strictly to zero-touch `dry_run`.

### 3. Island Map Editor & `Display #0` FloatingX Minimap

- Run `PetitIslandMapInit` (`a_plus_b` + `flat_grid` max-zoom region-load stitching) once to build `<piRoot>/cache/islands/<island_id>/`.
- Open **Interactive Map Editor** to inspect tree species and terrain walkability, drag **`include_zones`** ("harvest inside boxed area only") or **`exclude_zones`**, toggle individual trees, and export/import `petitmeow_island_<id>.zip` archives. Every edit increments `user_overrides.json` `revision++` for live zero-restart C++ agent hot-reload.
- While running in a Shizuku/Root background virtual display (`displayId > 0`), toggle **Floating minimap** to project a transparent FloatingX radar on `Display #0` supporting instant pass-through vs zone-edit switching.

### 4. Hybrid Flower Workbench & Hair Dye Chart (`Flower Workbench`)

- **Multi-Target Layout Solver**: Supports shared-parent multi-recipe solving under empirical **M3 Initiator Lock** or **M1 Pair Lock** models, **Exact DP** / **Deterministic MC** daily yield distributions, friend/NPC watering bonuses, **Shared Daily Quality Cap `[10/10/8/6]`**, **Strict zero byproduct** color-isolation mode, custom obstacle painting, and single-chunk load-cap warnings.
- **Stock, Roadmap & Auto-Placement**: Enter held stock (or paste flower scan JSON; Glenn infinite seeds marked `∞`) to get multi-generation breeding roadmaps, then tap **Launch Auto Placement** to trim empty borders (up to `15×15`) and dispatch `PetitFlowerPlacement`.
- **Hair Dye Tab**: Interactive dye matrix, 6-shade hair color swatches, and two-flower bloom-cost calculator (two-tone hybrids count toward either dye color).

### 5. Recipe Workbench & Dish Disposal (`Recipe Workbench`)

- Browse **165 recipes** filtered by appliance (**Pot**, **Oven**, **Juicer**), category (Simple, Signature, Banquet, Secret, Free, Miracle, Mysterious), quality, **No rare ingredients**, **Craftable only**, stamina/coin efficiency, net profit, and Chef Lv.4+ **Miracle Feast** trigger recommendations, complete with neighbor gift reaction badges.
- **Perfect Sale Price Calculator & Pantry Rules**: Computes `floor((raw_total × 12 + 5) / 10)` across `1★/2★/3★` candidate ingredients; configures **Crab anti-burn guard**, a **395-ingredient hard exclusion list**, per-star all-fish minimum reserves (`Keep N` or `Keep all ∞`), and reusable custom ingredient groups.
- **One-Tap Task Dispatch**: Trigger `PetitCookingInventoryScan`, `PetitCookingRecipeScan`, `PetitRecipeExplore`, generate/append `Cooking_Plan` directly into `PetitAutoCooking`, or run `PetitGlenSellDishes` (`scan` prices or `preselect` disposal batches).

### 6. Crop & Compost Center (`Compost Timers` & `N-P-K Planner`)

- **6-Bin Compost Timers**: Track up to 6 concurrent fermentation barrels using official bag-tier durations (or mid-batch custom remaining minutes) with local due notifications and dual-corruption backup quarantine/recovery.
- **N-P-K Planner & Deadline Reverse Wizard**: Choose between a 3-step **Deadline Reverse Planner** (enter your latest pickup time and Planting Level cap to pick the highest bag tier that finishes on time) and the **Full Calculator**:
  - **Prolific Fertilizer**: Base `50%` weight (highest when neither hidden threshold triggers; keep `K < 2` or `N = 0, P = 0` with pure wood/flowers or pure weeds).
  - **Superior Fertilizer**: Hidden threshold **`N >= 8` and `K >= 2`** adds **`+20%`** (highest priority; e.g., 2 Withered Seedlings, or 8 basic fruits + 4 weeds).
  - **Fast-Grow Fertilizer**: Hidden threshold **`P >= 6` and `K >= 2`** (with `N < 8`) adds **`+20%`** (e.g., 3 basic fish/bugs + 4 weeds, or 12 free beach shells + 4 weeds).
  - Enforces the `50`-item barrel cap and starts a bin timer directly from your chosen plan.

### 7. Living & Crafting, Starsea, Neighbors, Checklist & Harvest Ledger

- **Living & Crafting Workbench**: 4 Pinyin-searchable tabs (**Catalog**, **Wishlist**, **Backpack** synced via `PetitBackpackScan`, and **Craft Queue** with coin-profit rankings and one-tap `PetitCraftQueue` production).
- **Starsea Handbook & Planner**: 4 tabs covering **Islets** visit tracking, **Abundant Chests** & all **32 Idea Cards**, **Star Anchor** multi-target islet recommender (ranks Hexia, Taffeh, Snowfall, and Encounter islets by your missing flowers, specialties, insects, fish, and cards), and **Dreamcrown** giant-crop king rates, `2×2` independent `2+1` layout, shovel tips, and the 4 plantable-road warnings.
- **Neighbors Handbook & Creature Encyclopedia**: Tracks all **10 Stellar Bay neighbors** (settled marks and gift preferences synced by `PetitNeighborPreferenceScan`), plus **317 creatures** across **27 handbook sets** with live active-window clocks and **Galactic Bazaar** rotation/profit helpers.
- **Daily Checklist**: Live reset countdown across 4 server clocks (**CN UTC+8**, **Asia UTC+8**, **Europe UTC+1**, **America UTC-5**), **Auto-check when tasks succeed** (ticks off mailbox, events, footprints, omnidex, and bazaar items automatically), custom multi-step daily items, and one-tap deep jumps into workbenches.
- **Unified Harvest Ledger (Stats Tab)**: Groups sessions by the `06:00` game day with per-account isolation, comparing `loomix.fun` **Direct Sell vs Time-Fish Soup** coin value alongside cast-strategy hit rates and shoreline pickup totals.

---

## High-Frequency Option Tuning, Virtual Display & ONNX Benchmark

- **Disable Live Preview for Cool Overnight Runs**: While running in background virtual-display mode, open **Tasks -> Quick Options -> Auto Settings** and toggle **Disable Live Preview**. Background C++ vision and touches continue unaffected at full FPS while UI GPU blitting drops to zero.
- **4 UI Themes & Pure-Black OLED Screensaver**: Switch between `DEFAULT` (Warm Stone), `ARC`, `WARM_PAPER`, and `CUSTOM` (with custom wallpaper crop), and use the **Pure-Black OLED Screensaver** whenever a ROM lands the virtual display in `display group 0` (where pressing the hardware power button would pause rendering).
- **Thermal & CPU Protections (`Settings -> Performance & Experimental`)**:
  - **Smart Thermal Guard** (On by default): Throttles recognition cadence at `42°C` and pauses cleanly at `45°C`.
  - **CPU Core Cap**: Caps inference threads at `<= 50%` of physical cores to keep foreground apps responsive.
  - **Fish-Det Night LUT Preprocess**: Turn on only for pitch-dark night water; leave off during daytime.
  - **Preview 60/120 FPS Optical Flow Interpolation**: Off by default; auto-disables on `< 90 Hz` displays or `>= 42°C`.
- **Vision Engine & Inference Backend Tuning (`Settings -> Inference`)**:
  - Built on **MaaFramework `v6.0.0`** with an in-process zero-TCP C++20 agent, 90s idle ORT session reaper, resident C++ 4-class INT8 **`ReticleTinyClassifier`** & 25-class **`HudIconTinyClassifier`** (zero on-disk `.onnx` weights), **PP-OCRv6 small** (`det.onnx`, `rec.onnx`, `keys.txt`), and **8 dual-precision ONNX vision model pairs (16 non-OCR `.onnx` files)**: `fish_det`, `coastal_seg`, `inland_seg_v7`, `chop_tile_seg`, `chop_viewgen_seg`, `beach_seg`, `beachcombing_det`, and `beachcombing_det_crop` (each shipping FP32/FP16 + static QDQ INT8 variants), plus optional `mobile_exp/` fast NCNN/INT8 scene assets.
  - **Inference Backend Selector**:
    - **`Auto (Recommended, Default)`**: Uses NCNN-first on `arm64-v8a` phones and `ORT INT8`-first on `x86_64` emulators when Mobile Fast Models are active, and non-spinning ORT CPU for classic models.
    - **`NCNN (Fast First)`**: Prioritizes NCNN across architectures (backpack recognition always uses NCNN).
    - **`CPU (Stable Compatibility)`**: Forces **`ORT INT8` CPU** execution. Switch to **`CPU`** immediately if an emulator or custom ROM driver exhibits crashes, blank masks, or severe jitter under hardware acceleration.
  - **On-Device `ONNX Model Benchmark`**: Open **Settings -> ONNX Model Benchmark** to test all local `.onnx` models offline across configurable thread counts, warmup rounds, and timed runs, returning combined and per-model `Load`, `P50`, `P95`, and `P99` latencies (`Excellent` / `Good` / `Fair` / `Slow`) with one-tap JSON report copy.

---

## Ed25519 Hotfixes, Resource Packs & Full Backup

- **3-Layer Asset Precedence**: `<piRoot>/overrides/` (your calibration profiles, cropped templates, screenshots, and blueprints, never overwritten) > Ed25519 hotfix or SAF-imported resource pack > APK bundled baseline.
- **Ed25519 Signed Dual-Layer Hotfixes**: Apply signed pipeline/config hotfixes (`petitmeow-hotfix-v*.zip`) and individual or batch ONNX model updates (`petitmeow-models-manifest-v*.json`) inside **Settings -> Resource Management** without reinstalling the APK. (MirrorChyan hotfix channels were retired in `v0.3.11`; full APK updates remain available on both GitHub Releases and MirrorChyan CDK.)
- **Offline Resource Packs (`pi.zip` / `pi-nomodels.zip`) & FP32 Extension Note**:
  - Every standard APK already bundles all required models and templates. Import standalone packs via Android SAF only when hot-swapping offline or testing lite builds.
  - **Do not import `PetitMeow-models-fp32-v*.zip` through the in-app resource pack picker**; extract FP32 `.onnx` files manually into `<piRoot>/overrides/model/` when benchmarking desktop/flagship FP32 overrides.
- **Full User-Data Backup (`.zip`)**: One-tap export and transactional restore (with automatic rollback on corrupted archives) covering all task profiles, custom sequences, 51-slot calibration overrides, cropped ROI PNGs, harvest stats, and planet blueprints.

---

## Privacy, Self-Hosted Telemetry & Diagnostics

- **Pure Screen-Capture & Touch Simulation**: PetitMeow never reads, hooks, injects, or alters *Petit Planet* process memory, game files, or network packets.
- **Dual Opt-In Self-Hosted Telemetry (`telemetry.petitmeow.cn`)**:
  - Startup update checks, the **Master Telemetry Toggle**, and the **Secondary Diagnostic Screenshot Toggle** are all **off by default** behind separate informed-consent dialogs (Sentry Cloud was removed in `v0.3.7-beta.4`).
  - Turning on only the master toggle sends scrubbed crash/error metadata with **zero screenshots**.
  - Only when you explicitly enable the secondary screenshot toggle does PetitMeow stream **12 runtime categories of in-memory UID-masked resized diagnostic frames** plus **at most 1 UID-masked JPEG (`<= 250 KiB`) per failure event**. Turning the toggle off immediately halts capture and purges any queued uploads.
- **S0.5 Redacted Diagnostic Bundle (`petit_diag_*.zip`)**: Available offline at any time (even before starting a task) from **Tasks -> Logs -> Export** or **Run Diagnostics -> Export Offline Debug ZIP**. Packs 6 scrubbed files (`manifest.json`, `summary.txt`, `events.jsonl`, `progress.json`, `display.json`, `config.redacted.json`) with UIDs, Star Codes, tokens, and API keys stripped.

---

## Troubleshooting Matrix (FAQ)

| Symptom | Root Cause | Concrete Fix |
| :--- | :--- | :--- |
| **Taps miss buttons or HUD icons never match** | Running on a non-matching foreground resolution, non-zero in-game UI Indent, or an FPS pill covering `(62, 34)`. | 1. Run full automation inside the default **`1280×720` background virtual display**.<br>2. Set in-game **Phone -> Settings -> Display -> UI Indent (`UI缩进`) = `0`**.<br>3. Close top-left FPS/game-bar overlays.<br>4. If foreground mode is required on an ultrawide cutout screen, run **4-Corner Auto-Calibrate** in [Live Calibration](calibration-guide.md). |
| **Pre-check warns `"Smart resolution" is enabled` (Huawei / Honor)** | HarmonyOS / EMUI Smart Resolution dynamically rescales background surfaces and invalidates `1280×720` templates. | Open system **Settings -> Display & brightness -> Screen resolution** and turn **off Smart resolution**. |
| **Huawei / HarmonyOS (Android 12 / API 31) background mode drops taps** | The ROM denies independent-focus virtual displays, causing focus contention with `Display #0`. | Follow the downgrade banner at the top of **Tasks** to switch to foreground mode, or run on a device/emulator with independent virtual-display focus. |
| **Tasks pause as soon as you lock the phone with the power button** | Log shows `landed in main group 0` (Compatibility mode): the ROM tied the virtual display to the primary lock state. | Do not press the hardware lock button; tap PetitMeow's **Pure-Black OLED Screensaver** instead, or test `VDM (experimental)` under **Settings -> Virtual display mode**. |
| **Background virtual display is stuck at 15 FPS** | ColorOS / HyperOS background surface throttling or OEM Game Space interference. | 1. Enable **Virtual Display Focus Boost** in PetitMeow Settings.<br>2. Remove *Petit Planet* from OEM **Game Turbo / Game Space / Ultra Game Mode**.<br>3. Turn off Live Preview under **Tasks -> Quick Options -> Auto Settings**. |
| **Shizuku disconnects mid-run or after reboot** | OEM battery killer terminated `shizuku_server`, or an Android 10 phone rebooted. | Set both **PetitMeow** and **Shizuku** battery usage to **Unrestricted**, enable **Autostart**, and lock them in Recents (see [OEM Keep-Alive Guide](setup-backends.md#5-oem-background-keep-alive--game-booster-pitfalls)). On Android 10, re-run the one-time PC `adb` start command after reboots. |
| **Xiaomi / Redmi / POCO: Shizuku shows Connected, yet zero taps register** | MIUI / HyperOS blocks `shell` input injection until the secondary security toggle is enabled. | Open **Developer options** (with SIM inserted and Mi Account signed in) and enable **USB debugging (Security settings)**. |
| **Android 13+ greys out PetitMeow in Accessibility settings** | Android Restricted Settings blocks sideloaded APKs until explicitly permitted. | Open system **Settings -> Apps -> PetitMeow -> top-right menu (⋮) -> Allow restricted settings**, then enable Accessibility. |
| **Android 14–16 foreground capture freezes or turns black on popups** | **A single app** was chosen in the MediaProjection prompt instead of **Entire screen**. | Stop the task, start again, and pick **Entire screen** in the system screen-capture dialog. |
| **Android 10 cloud phone renders preview video, yet ignores touches** | Cloud-phone ROM restricts virtual-display input injection to UID `0`. | Switch **Execution Backend** to **Root** and turn on **Root Privileged Touch (`uid=0`)** in Settings. |
| **`PetitClaimBazaarDaily` aborts right after starting** | Character is still on the home planet, where no top-right Bazaar Guide icon exists. | Teleport into **Galactic Bazaar** first, then start the task. |
| **Fishing or woodcutting stops early with no crash** | Intentional safety circuit breaker: broken rod/axe durability, full backpack, empty quick-food slot (3x meal-pack guard), `5m` no-catch guard, or `100`-step empty-tree stop. | Check **Tasks -> Logs / Run Diagnostics -> Summary** for the exact stop reason, repair tools or restock quick food, and resume. |
| **Emulator crashes with `INSTALL_FAILED_NO_MATCHING_ABIS` or ONNX glitches** | Installed `arm64-v8a` APK on an `x86_64`-only PC emulator, or emulator GPU/NNAPI driver mishandles quantized ops. | Install `PetitMeow-<ver>-x86_64.apk` (or `universal.apk`), switch **Settings -> Inference** to **`CPU` (`ORT INT8`)**, and verify in **ONNX Model Benchmark**. |
| **Bobber casts consistently fall short or overshoot water shadows** | Stale adaptive cast-gain cache after changing display resolution or cast strategy. | Tap **Settings -> Experimental -> Reset Cast Distance Gain Cache** and use `v040_adaptive`. |

### How to Export a Clean Bug Report (`petit_diag_*.zip`)

1. Right after reproducing an issue, open **Tasks -> Logs -> Export** (or **Run Diagnostics -> Export Offline Debug ZIP**) to save `petit_diag_<timestamp>.zip`.
2. Verify the filename timestamp matches the failed run.
3. Attach `petit_diag_*.zip` along with your **phone/emulator model**, **Android / ROM version**, and **active backend** (`Shizuku` / `Root` / `Accessibility`) to a [GitHub Issue](https://github.com/huanxin886/PetitMeow/issues) or share it in the free Official Community QQ Group (`152598498`). Mask your bottom-right UID on any manually taken phone screenshots before posting publicly.
