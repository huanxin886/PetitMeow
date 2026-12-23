# PetitMeow Complete User Manual (v0.3.11)

[简体中文](../../zh/user/manual.md) · **English** | [Home](../../../README.en.md) · [Backend Setup](setup-backends.md) · [Live Calibration](calibration-guide.md) · [Remote Control & Notifications](qqbot-guide.md) · [Local MCP Guide](mcp-guide.md) · [Changelog](../../../CHANGELOG.en.md)

> **Free & Open-Source Notice**: PetitMeow is 100% free and open source under `AGPL-3.0-only`—**no paid groups, no license keys, no paywalls**. Official free downloads are on [GitHub Releases](https://github.com/huanxin886/PetitMeow/releases), with an optional regional accelerator on [MirrorChyan](https://mirrorchyan.com/en/projects?rid=PetitMeow) (`rid=PetitMeow`). If you paid anyone for this app, request a refund and report the seller immediately.

---

## Quick Start

First-time users can get running in **3 steps (~3 minutes)**. Most phones work **out of the box with zero manual calibration**:

1. **Choose & authorize an execution backend** (**Settings → Execution Backend**):
   - **Shizuku (Strongly Recommended)**: PC-free wireless debugging on Android 11+ unlocks **background virtual display**, letting you use other apps while the game runs silently.
   - **Root**: Zero-pairing on rooted phones or cloud phones (on Android 10 cloud phones where touches don't register, enable **Root Privileged Touch `uid=0`**).
   - **Accessibility + MediaProjection**: Zero-elevation quick start (foreground only; on Android 14–16 always select **Entire screen** in the capture dialog).
   - Step-by-step instructions: [Backend Setup Guide](setup-backends.md).
2. **Apply 2 in-game baseline settings**:
   - Set in-game **UI Indent (`UI缩进`) = `0`** (most important—prevents misaligned taps);
   - Lock frame rate to **30 FPS** (all 100 bundled 720P/1080P lossless templates are tuned for 30 FPS). Simplified Chinese, Traditional Chinese, and English client lexicons are supported.
3. **Pick a preset & tap Start**:
   - Open the **Tasks** tab, select one of the **8 built-in presets** (e.g., Daily Claims Suite, Inland Lake Fishing, Coastal Patrol Fishing, Auto Woodcutting), and tap **Start**.
   - **Emergency Stop anytime**: Press **Volume Down** (or **Volume Up + Volume Down within `300ms`** with Accessibility enabled) to stop immediately and release all contacts cleanly.

> **Pro Fishing Speedup Tip (Must Read)**:
> In fishing task options, **disabling Sprint (「疾跑」)** and **disabling Use Map Navigation (「使用地图寻路」)** dramatically increases fishing efficiency!

---

## Table of Contents

1. [Hardware Configuration Tiers & Device Check](#hardware-configuration-tiers--device-check)
2. [One-Click Presets (8)](#one-click-presets-8)
3. [All 48 Tasks Across 8 Groups](#all-48-tasks-across-8-groups)
4. [Auto-Fishing Deep Dive (5 Modes · 5 Cast Strategies · Audio Hook)](#auto-fishing-deep-dive)
5. [Gathering, Woodcutting, Flower Picking, Cooking & Rhythm](#gathering-woodcutting-flower-picking-cooking--rhythm)
6. [Offline Workbenches & Unified Harvest Ledger](#offline-workbenches--unified-harvest-ledger)
7. [Virtual Display, Live Preview & Device Protection](#virtual-display-live-preview--device-protection)
8. [Ed25519 Hotfixes, Resource Packs & Full Backup](#ed25519-hotfixes-resource-packs--full-backup)
9. [Privacy, Self-Hosted Telemetry & Diagnostics](#privacy-self-hosted-telemetry--diagnostics)
10. [Troubleshooting (FAQ)](#troubleshooting-faq)

---

## Hardware Configuration Tiers & Device Check

Open **Settings → Check Device Config** to inspect your live OS version, CPU cores/clock, real free RAM, remaining storage, backend readiness, and vision assets. Thresholds are calibrated against *Petit Planet*'s official Android requirements (Minimum: Snapdragon 855 / Dimensity 1000 / Kirin 990, 6 GB RAM, Android 9+, ≥ 12 GB storage; Recommended: Snapdragon 8 Gen 1 / Dimensity 9000 / Kirin 9010, 8 GB+ RAM) plus PetitMeow's local vision runtime:

| Tier | Criteria | Experience & Startup Behavior |
| :--- | :--- | :--- |
| **Best Performance** | Android 12+, 64-bit, ≥ 8 cores @ ≥ 2.8 GHz (or ≥ 12 threads @ ≥ 2.3 GHz), 12 GB+ nominal RAM (≥ 2.5 GiB free), ≥ 6.0 GiB free storage, Shizuku/Root ready | Full virtual-display & multi-thread concurrency; starts silently |
| **Recommended** | Android 10+, 64-bit, ≥ 4 cores @ ≥ 2.2 GHz (max tier when CPU clock is SELinux-restricted), 8 GB nominal RAM (≥ 1.0 GiB free), ≥ 2.0 GiB free storage, Shizuku/Root available | Meets virtual-display and full vision requirements; starts silently |
| **May Have Issues** | Android 9 (foreground-only), 2–3 cores, 1.6–2.2 GHz clock, 6 GB RAM (eviction risk), < 1.0 GiB free RAM, 0.5–2.0 GiB free storage, or Accessibility-only | Runnable, but prone to lag or eviction; prompts before start (resettable "Never prompt again") |
| **Unusable** | Below Android 9, 32-bit-only, single-core, < 1.6 GHz, < 4.5 GiB total RAM (≤ 4 GB class), < 512 MiB free storage, or corrupted assets | High OOM or native-load crash risk; strong warning before start |

---

## One-Click Presets (8)

| Preset ID | Label | Default Queue & Use Case |
| :--- | :--- | :--- |
| `DailyClaims` | **Daily Claims Suite** | Mailbox + Events + Loomi Footprints + Encyclopedia + Galactic Bazaar daily (optional launch / gift codes / stop app) |
| `FixedFishing` | **Fixed Auto-Fishing** | Stand facing water with rod equipped (default 20 casts): auto-aim, ONNX fish detection, knock-audio hook, auto-eat & gentle red-line pulse |
| `CoastalFishing` | **Coastal Patrol Fishing** | Start from anywhere on the island (default 20 catches / 15 min): continuous P/PD coastal patrol, pier/dock exit & optional Star Order checks |
| `CoastalPatrolAcceptance` | **Pure Coastal Patrol Acceptance** | No-map, no-fishing regression preset to verify uninterrupted shoreline cruising & obstacle bypass |
| `CoastalPickup` | **Timed Coastal Pickup** | 5-minute dual-lane anti-wade beach patrol collecting shells & coral branches, blocking snowballs, and chaining clamming tongs |
| `ExplorationFull` | **Full Exploration Assist** | Companion mode for manual play enabling 9 helpers (rhythm, dialogue, eat, reel, pickup, jump, tongs, bug catch, cooking) |
| `AutoWoodcutting` | **Auto Woodcutting** | Follows road white lines to shake fruit and chop trees with auto-pickup (no map init needed; auto-equips axe) |
| `InlandLakeFishing` | **Inland Lake Fishing** | Cruises pond paths (white line or 7 road materials) with `inland_seg_v7` hot-spring water support and fast chain fishing |

---

## All 48 Tasks Across 8 Groups

The `v0.3.11` PI V2 resource pack ships **48 tasks · 8 groups · 8 presets · 314 options** (`Game_ClientServer` globally selects Official `com.miHoYo.Planet` / Bilibili `com.miHoYo.Planet.bilibili` / Global `com.HoYoverse.Planet` / Custom package):

| Group | # | Task Name | Description |
| :--- | ---: | :--- | :--- |
| **1. Game Control** (`game_control`, 2) | 1 | `PetitStartApp` | Launches the selected `Game_ClientServer` client, handles hot-update relaunches/popups, and confirms 2 consecutive overworld HUD frames |
| | 2 | `PetitStopApp` | Force-stops the allowlisted target game package |
| **2. Routine** (`routine`, 13) | 3 | `PetitClaimMail` | Claims daily and system mail sequentially (optional read deletion) |
| | 4 | `PetitClaimEvents` | Claims red-dot event tabs and 7-day tea check-in; strictly skips purchase/top-up/gacha/redirect buttons |
| | 5 | `PetitClaimFootprints` | Claims permanent & daily Loomi Footprints; supports scheduled `05:50` / hourly / half-hourly triggers |
| | 6 | `PetitClaimEncyclopedia` | Scans gift badges and claims completed Encyclopedia rewards |
| | 7 | `PetitAlbumSync` | Syncs all 6 album categories & sub-tabs into the offline Album Handbook (skips unchanged tabs) |
| | 8 | `PetitClaimBazaarDaily` | Claims Galactic Bazaar daily panel rewards |
| | 9 | `PetitVisitStarCode` | Visits a friend's planet using a Star Code |
| | 10 | `PetitRedeemCodes` | Redeems gift codes with on-demand online sync and per-UID hash memory |
| | 11 | `PetitOpenMeteors` | Automatically opens flying/drifting meteors in your backpack |
| | 12 | `PetitNpcChat` | Chats with 17 preset neighbors (`1`–`150` rounds or `infinite` until stopped) |
| | 13 | `PetitShopBulkBuy` | Auto-enters Glenn's indoor shop and bulk-buys custom items across all 4 tabs |
| | 14 | `PetitGlenSellDailyFish` | Auto-selects Glenn's daily high-value fish—**hard-locked never to tap Sell** so you review and confirm manually |
| | 15 | `PetitStaminaResupply` | Buys meat/eggs at Glenn's, auto-deploys portable cookware to cook stamina food, and stows cookware afterward |
| **3. Auto-Fishing** (`periodic`, 5) | 16 | `PetitFixedFishing` | Spot fishing with 5 cast strategies, knock-audio bite detection, background-subtracted reeling, radiant screenshots & auto-eat |
| | 17 | `PetitCoastalFishing` | r115–r142 continuous P/PD coastal patrol, standard/large harbor 180° visual exit & Star Order patrol linkage |
| | 18 | `PetitRiverFishing` | Inland river patrol fishing with 5 cast strategies and radiant screenshots |
| | 19 | `PetitInlandLakeFishing` | Fast white-line pond chain fishing, `inland_seg_v7` hot-spring water, 7 road materials & dry-bank safe cancel |
| | 20 | `PetitBazaarBridgeFishing` | H-shaped 4-corner arch bridge patrol with player avoidance |
| **4. Gathering** (`gathering`, 6) | 21 | `PetitCoastalPickup` | Dual-lane anti-wade beach pickup for shells & coral, snowball block, tongs chaining & two-tier unstuck |
| | 22 | `PetitAutoTongs` | Detects clamming tongs prompt and executes 0.42s hold-and-release |
| | 23 | `PetitAutoBugCatch` | Detects bug prompt and executes 0.42s hold-and-release |
| | 24 | `PetitAutoPickup` | Interact capsule detection + local OCR gating, snowball block & allow/block lists |
| | 25 | `PetitAutoWoodcutting` | Low-angle 5-class segmentation (`chop_viewgen_seg`), auto-equip axe, rail-sweep recovery, orchard tree selection & 100-step empty-tree stop |
| | 26 | `PetitAutoFlowerPicking` | White-line automated flower picking in `3×3` / `3×2` grids |
| **5. Crafting & Rhythm** (`crafting`, 4) | 27 | `PetitAutoCooking` | Multi-dish planning, inventory/recipe scan, free-cooking mixed dishes, batch exploration, juicer fish/meat exclusion, up to 10,000/unlimited rounds, never consumes radiant ingredients |
| | 28 | `PetitAssistCrafting` | Workbench 5x batch crafting helper |
| | 29 | `PetitAutoRhythm` | Audio beat recognition calibrated to 24 built-in rhythm charts |
| | 30 | `PetitRhythmChallenge` | Galactic Bazaar looping rhythm challenge |
| **6. Mapping & Utilities** (`mapping`, 6) | 31 | `PetitIslandMapInit` | Max-zoom flat tile stitching & terrain fusion with in-app minimap editor |
| | 32 | `PetitIslandMapUpdate` | Rigid alignment update preserving 100% of `user_overrides.json` |
| | 33 | `PetitPlanetBlueprintBuild` | **Experimental / Read-Only Preview**: blueprint packs, 3-way diff & zero-touch `dry_run` (live placement blocked by calibration gate) |
| | 34 | `PetitAutoNavigate` | 3D bullseye beacon tracking, adaptive pitch polarity & stall flank bypass |
| | 35 | `PetitAutoRecovery` | Auto-recovery via visit-home-and-move or in-place unstuck |
| | 36 | `PetitCustomSequence` | Visual custom action sequence builder with scheduling & remote bot triggers |
| **7. Exploration Assist** (`assist`, 4) | 37 | `PetitExplorationAssist` | 11-level priority scheduler with 3x accidental portable-meal-pack circuit breaker |
| | 38 | `PetitAutoReel` | Auto-monitors bite and reels after manual casts |
| | 39 | `PetitAutoEat` | Dual-track zero/low-stamina eating with overeat cancel guard |
| | 40 | `PetitAutoDialogue` | Auto-advances dialogue bubbles and pauses on branching choices |
| **8. Developer** (`developer`, 8) | 41 | `PetitInspectUI` | Offline UI diagnostic snapshot saved locally to `debug/inspect/` |
| | 42–48 | `PetitExt*` (7 Extended Dailies) | Experimental single dailies: Star Anchor daily limit, Yunguo commission, Crop Market high-price sell, Photo 78 corner browse, Rebel Stone collect, NPC daily gift, Luca Tree interaction |

---

## Auto-Fishing Deep Dive

1. **Choosing Among 5 Cast Strategies**:
   - **`v040_adaptive` (4.0 All-Day Adaptive)**: Best all-weather choice for changing lighting and ponds;
   - **`v037_fast_precise` (0.3.7 Fast Precise)**: Fast lock and release for high catches/hour;
   - **`v034_classic`**: Pre-cast body alignment, anti-windup clamp, early red-knob abort;
   - **`mobile_refined` / `center_recheck` (`flick_cast`)**: Tuned alternatives for specific screens.
   - If casts fall short or overshoot after changing resolution/models, tap **Reset Cast Distance Gain Cache** under **Settings → Experimental**.
2. **Default-On Knock-Audio Bite Detection (Music-Safe)**:
   - `use_knock_audio` is enabled by default for much faster bite reaction;
   - Uses dynamic target-game UID filtering via Android 10+ non-exclusive `AudioPolicy` loopback-and-render (Shizuku/Root) or `AudioPlaybackCapture` (Accessibility)—**playing music or videos on the same phone will not interfere or mute the game**. Unsupported ROMs fall back silently to pure visual + fast yellow-hook icon detection.
3. **Star Order Checks, Loomi Footprints & Stamina Recovery**:
   - Coastal/pond patrol intervals can automatically check **Star Orders** (with minimum base reward filters and up to 4 DND windows);
   - Automatically eats or deploys portable cookware to cook stamina food when stamina runs out;
   - Supports scheduled Loomi Footprints claiming (`05:50` / hourly / half-hourly) and auto-saves UID-masked radiant/miracle catch screenshots to your system gallery.

---

## Gathering, Woodcutting, Flower Picking, Cooking & Rhythm

- **White-Line Woodcutting (`PetitAutoWoodcutting`)**: No map init needed—follows road white lines using the 5-class `chop_viewgen_seg` model with auto-equip axe, rail-sweep recovery, low-angle drop-occlusion guards, orchard map tree selection, and a 100-step empty-tree auto-stop.
- **White-Line Flower Picking (`PetitAutoFlowerPicking`)**: Automated `3×3` / `3×2` picking along white lines.
- **Auto-Cooking (`PetitAutoCooking`)**: Multi-dish planner, inventory/recipe scan, free-cooking mixed dishes, batch recipe exploration, juicer fish/meat exclusion, up to 10,000 or unlimited rounds, and a hard guard that **never consumes radiant ingredients**.
- **Auto Rhythm (`PetitAutoRhythm` / `PetitRhythmChallenge`)**: Audio beat recognition across 24 calibrated charts plus Galactic Bazaar loop mode.

---

## Offline Workbenches & Unified Harvest Ledger

- **Flower Hybrid Workbench**: Multi-goal flower solver, daily yield forecasting, simulated-annealing layout optimizer, merged garden board with held counts & Glenn infinite seeds, and automated flower placement.
- **Recipe Workbench & Album Handbook**: Offline recipe lookup and 6-category album tracker synced by `PetitAlbumSync`.
- **Unified Harvest Ledger (Stats Tab)**:
  - Partitions runs by the **`06:00` game day** with per-session history and multi-account isolation (custom avatars);
  - Integrates `loomix.fun` prices to compare **Direct Sell vs. Time-Fish Soup** profits;
  - Tracks canonical cast strategies (`4.0 Adaptive`, `0.3.7 Fast Precise`, etc.), habitat/rarity breakdowns, and picked-item OCR stats.

---

## Virtual Display, Live Preview & Device Protection

- **4 UI Themes & OLED Screensaver**: `DEFAULT`, `ARC`, `WARM_PAPER`, and `CUSTOM` theme editor, plus a pure-black OLED anti-touch screensaver.
- **Interactive Preview**: Tap/drag directly inside preview, fullscreen zoom, draggable edge-snapping **floating keyboard**, one-tap **lossless migration back to primary screen**, and **PiP (Picture-in-Picture)** when returning home.
- **Protection & Experimental Controls (Settings → Performance & Experimental)**:
  - **Smart Thermal Guard (On by default)**: Throttles at `42°C` and pauses at `45°C`;
  - **CPU Core Cap**: Caps recognition threads at `<= 50%` of real physical cores;
  - **Fish-Det Night LUT Preprocess**: Enable only in very dark night scenes; keep off in daytime;
  - **Preview 60/120 FPS Optical Flow Interpolation**: Experimental GPU feature, off by default, auto-downgrades at `<90Hz` or `>=42°C`;
  - **Vision Engine**: MaaFramework `v6.0.0`, zero-TCP in-process Agent, 90s idle ORT session reaper, NNAPI hardware acceleration, **9 dual-precision ONNX model pairs (18 files)**, and **PP-OCRv6 small**.

---

## Ed25519 Hotfixes, Resource Packs & Full Backup

- **3-Layer Resource Resolution**: User overrides (`<piRoot>/overrides/`, preserved across upgrades) > Hotfix / SAF-imported pack > APK bundled pack (100 dual-res 720P/1080P lossless templates).
- **Ed25519 Dual-Layer Hotfixes**: Apply signed config/pipeline hotfixes (`petitmeow-hotfix-v*.zip`) and single/batch ONNX model hotfixes (`petitmeow-models-manifest-v*.json`) in-app without reinstalling the APK. (MirrorChyan hotfix channels were removed in `v0.3.11`; APK updates still support MirrorChyan CDK and GitHub Releases.)
- **FP32 Extension Pack Note**: Extract `PetitMeow-models-fp32-v*.zip` manually into `pi/overrides/model/`—**do not import it via the in-app resource picker**.
- **Full User-Data Backup (`.zip`)**: One-tap export/restore of all task configs, custom sequences, calibration slots, ROI images, and blueprints.

---

## Privacy, Self-Hosted Telemetry & Diagnostics

- **Pure Vision & Touch**: Never reads, injects, or modifies game memory or network packets.
- **Default-Off Self-Hosted Telemetry**: Startup update checks, master telemetry, and secondary screenshot uploads are all strictly **off by default**. Migrated from Sentry Cloud to self-hosted **`telemetry.petitmeow.cn`** since `v0.3.7-beta.4`; master telemetry sends zero screenshots, and opt-in screenshot upload caps at 1 UID-masked JPEG (`<= 250 KiB`).
- **S0.5 Redacted Diagnostic Bundle**: One-tap export even before starting a task, ready for [GitHub Issues](https://github.com/huanxin886/PetitMeow/issues) or Official QQ Groups (`152598498` community / `1139544355` developer).

---

## Troubleshooting (FAQ)

1. **Taps are misaligned or buttons aren't recognized?**
   - First verify in-game **UI Indent (`UI缩进`) = `0`** and standard `1280×720` or `1920×1080` resolution. For unusual aspect ratios, run 1-frame 4-corner calibration in **Live Calibration Mode** (51 slots stored in `overrides/`).
2. **Background virtual display lags at 15 FPS?**
   - Enable **Virtual Display Focus Boost** in Settings (fixes ColorOS/HyperOS throttling) and set battery optimization to **Unrestricted**.
3. **Does playing music on the same phone trigger false fish bites?**
   - No. `v0.3.11` isolates audio by the game's dynamic UID. You can also turn off `use_knock_audio` in task options for pure visual detection.
4. **How do I maximize fishing speed?**
   - Disable **Sprint** and **Use Map Navigation** in fishing task options, and try `v040_adaptive` or `v037_fast_precise`.
5. **Android 10 cloud phone displays video but ignores taps?**
   - Switch to the **Root** backend and enable **Root Privileged Touch (`uid=0`)**.
6. **Accessibility shows "Restricted settings" or screen capture drops?**
   - On Android 13+, unlock **App info → (⋮) → Allow restricted settings**. On Android 14–16, always select **Entire screen** (not Single app) in the MediaProjection dialog.
