<div align="center">

<img src="resource/resource/icon.png" alt="PetitMeow" width="160" height="160" />

<h1>PetitMeow</h1>

[简体中文](README.md) · **English**

An open-source Android automation & planning assistant for *Petit Planet* (《星布谷地》)

[![Release](https://img.shields.io/github/v/release/huanxin886/PetitMeow?include_prereleases&label=release&color=2f7d57)](https://github.com/huanxin886/PetitMeow/releases)
[![MirrorChyan](https://img.shields.io/badge/MirrorChyan-Fast%20Download-3b82f6)](https://mirrorchyan.com/en/projects?rid=PetitMeow)
[![CI](https://img.shields.io/github/actions/workflow/status/huanxin886/PetitMeow/ci.yml?branch=main&label=CI)](https://github.com/huanxin886/PetitMeow/actions/workflows/ci.yml)
[![Stars](https://img.shields.io/github/stars/huanxin886/PetitMeow?color=d6a24a)](https://github.com/huanxin886/PetitMeow/stargazers)
[![Downloads](https://img.shields.io/github/downloads/huanxin886/PetitMeow/total?color=4a9f76)](https://github.com/huanxin886/PetitMeow/releases)
[![Platform](https://img.shields.io/badge/platform-Android%209%2B%20arm64--v8a%20%7C%20x86__64-237483)](https://github.com/huanxin886/PetitMeow/releases)
[![License](https://img.shields.io/badge/license-AGPL--3.0--only-54665e)](LICENSE)

[Official Website](https://petitmeow.cn) · [GitHub Releases](https://github.com/huanxin886/PetitMeow/releases) · [MirrorChyan Fast Download](https://mirrorchyan.com/en/projects?rid=PetitMeow) · [User Manual](docs/en/user/manual.md) · [Changelog](CHANGELOG.en.md) · [Build Guide](BUILDING.en.md) · [Contributors](CONTRIBUTORS.md)

</div>

---

PetitMeow (`io.github.huanxin886.petitmeow`) is a free, open-source Android assistant built on [MaaFramework](https://github.com/MaaXYZ/MaaFramework) (`v6.0.0`) and [MaaFwApp](https://github.com/Aliothmoon/MaaFwApp) for *Petit Planet* (《星布谷地》). It runs 100% via Android screen capture and simulated touch input (never reading or modifying game memory or network packets), pairing background virtual-display automation with 15+ built-in planning workbenches, multi-server market tools, remote bot controls, and a local MCP server.

- **Platform & ABIs**: Android 9+ (`arm64-v8a`, `x86_64`, and `universal` 64-bit APKs; background virtual display requires Android 10+ via Shizuku or Root).
- **Multi-Server Clients (`Game_ClientServer`)**: Official CN (`com.miHoYo.Planet`, default), Bilibili (`com.miHoYo.Planet.bilibili`), Global (`com.HoYoverse.Planet`), or custom package names.
- **Unified Resolution Baseline**: **`1280×720` (720P, 240 DPI)** is the standard baseline resolution for the background virtual display and all full-automation vision tasks, paired with in-game **UI Indent (`UI缩进`) = `0`** and 30 FPS across Simplified Chinese, Traditional Chinese, and English lexicons. The bundled `hd_1080p` (`1920×1080`) resource layer applies only to designated foreground/high-DPI adaptation scenarios (such as foreground companion exploration assist).
- **Current Scale (`v0.4.13`)**: **63 tasks** across **8 groups** · **8 one-click presets** · **436 options** · **51 calibration slots** (18 points + 33 ROIs) · **8 dual-precision ONNX vision model pairs** (16 `.onnx` files) + embedded C++ INT8 reticle classifier + **PP-OCRv6 small** (3 OCR assets) · **5 interactive remote bots** + **14 notification channels** · **68 local MCP tools + 6 resources**.
- **Device Readiness Check**: Live four-tier hardware inspection (**Best Performance** / **Recommended** / **May Have Issues** / **Unusable**) under **Settings -> Check Device Config**; see [Hardware Configuration Tiers](docs/en/user/manual.md#hardware-configuration-tiers--device-check).

## Download & First Run

| Channel | Link | Included Packages | Notes |
| :--- | :--- | :--- | :--- |
| **GitHub Releases (Free)** | [Download on GitHub Releases](https://github.com/huanxin886/PetitMeow/releases) | Stable, Beta & CI Previews (`arm64-v8a`, `x86_64`, `universal`, `pi.zip`, `pi-nomodels.zip`) | Permanently free direct source; ships `SHA256SUMS.txt` and default in-app update checks. |
| **MirrorChyan (CDN Mirror)** | [Fast Download on MirrorChyan](https://mirrorchyan.com/en/projects?rid=PetitMeow) | Stable & Beta Tag APKs (auto-synced) | Optional regional CDN accelerator (`rid=PetitMeow`); supports CDK APK updates under **Settings -> Update Check**. |

1. **Pick the right 64-bit APK**: Install `arm64-v8a` on Android phones, `x86_64` on PC emulators (MuMu / LDPlayer), or `universal` if unsure. Every APK bundles the complete `v0.4.13` vision and template pack out of the box.
2. **Connect a backend**: Authorize **Shizuku** (PC-free wireless debugging on Android 11+, or one-time PC `adb` bootstrap on Android 10), **Root**, or foreground **Accessibility + MediaProjection**. Step-by-step per-OS and OEM keep-alive setup: [Backend Setup Guide](docs/en/user/setup-backends.md).
3. **Set `UI缩进 = 0` & start a preset**: Set in-game **UI Indent (`UI缩进`) = `0`** at 30 FPS, open **Tasks**, pick one of the 8 built-in presets, and tap **Start** (press **Volume Down** or **dual-volume `300ms`** anytime for hardware emergency stop). Full walkthrough: [Quick Start](docs/en/user/manual.md#quick-start).

<details>
<summary>APK Signing Certificate & In-Place Upgrade Rules</summary>

Official releases and Release-signed builds published after `v0.2.3-preview.20261207.562` share a persistent Release Keystore (certificate SHA-256: `38:87:D9:63:02:D8:7B:F1:8D:48:71:39:CD:4B:4B:33:7B:51:86:01:41:D1:31:B1:65:AB:8F:AD:14:5D:46:67`) and upgrade directly in place while keeping `<piRoot>/overrides/` and all profiles intact. If you are migrating once from an older ephemeral debug/PR artifact, export your full user-data `.zip` backup (or calibration `.zip` + island map `.zip`) in Settings first, uninstall the old package, and install the official Release-signed APK.

</details>

## What PetitMeow Covers

- **In-Process C++20 Vision Engine (`MaaFramework v6.0.0`)**: Zero-TCP in-process native agent with a 90s idle ORT session reaper, `Auto` (NCNN / ORT INT8) / `NCNN` / `CPU` (`ORT INT8`) inference switching, on-device **ONNX Model Benchmark**, **8 dual-precision ONNX model pairs**, embedded C++ 4-class INT8 `ReticleTinyClassifier` & 25-class `HudIconTinyClassifier`, **PP-OCRv6 small**, **Ed25519 signed dual-layer hotfixes**, and transactional full `.zip` user backups.
- **Multi-Server Launch, Dailies, Scans & Glenn Shop (22 Tasks)**: Covers app launch/stop across CN / Bilibili / Global / Custom packages, Mailbox, Event check-ins (hard-locked to skip purchases/gacha), Loomi Footprints (with unified `05:50` / hourly / half-hourly scheduling), Omnidex claims & 6-category `PetitAlbumSync`, Galactic Bazaar daily, Star Code visits, 11 built-in + custom gift codes, Meteor opening, Friend emoji chat (OCR allow/block lists), 12-neighbor preference-aware gifting + 10-neighbor read-only profile scan, 6-tab NCNN backpack scan, 8-swatch furniture dyeing, 17-neighbor multi-round chat, Glenn Shop 4-tab bulk buy & read-only shelf scan, daily fish/dish pre-selection (**permanently hard-locked never to tap Sell**), and portable-cookware stamina resupply.
- **6-Scenario Auto-Fishing & Music-Safe Audio Hook**: Fixed spot, Coastal 2D contour patrol (`r115–r142` with 180-deg pier exit & Star Order checks), River patrol, Inland Pond line patrol (`inland_seg_v7` hot-spring/night water + white line & paved roads), Galactic Bazaar H-bridge patrol (with player avoidance), and zero-calibration **Dual-Row Six-Pond Clockwise Turbo Fishing** (`PetitSixPondFishing`, `a1 -> a2 -> b1 -> b2`). Ships `v040_adaptive` and `v037_fast_precise` cast strategies, dynamic game-UID knock-audio bite isolation (unaffected by music apps), `45ms/115ms` gentle red-line tension pulses, and UID-masked radiant catch snapshots.
- **Beachcombing 3+1 Modes, White-Line Timber, Flowers, Value-Cook & Rhythm**: Serpentine shoal beachcombing (`hybrid_pd_map` + 3 alternate nav modes, snowball block & tongs chaining), 5-class `chop_viewgen_seg` white-line/orchard woodcutting + standalone `PetitWoodcutPickup` drop collector, AI white-line `3×3` flower picking & `15×15` auto flower placement, planned `PetitAutoCooking` + decile-rounding **`PetitValueCook`** + stove pantry/recipe scans + zero-cost/guarded `PetitRecipeExplore` (never consumes radiant ingredients), `99`-item `PetitCraftQueue` furniture production, and 24-chart audio `PetitAutoRhythm` + Bazaar loop challenges.
- **15+ Workbenches, Multi-Server Aggregator Plaza & Planet Blueprints**: Offline Pinyin-searchable **Aggregator Plaza** (CN + Gameta Asia/US/EU/CHT feeds across 5 channels, **Shopping List** `offersToday` seller match, **Price Alerts**, and non-silent shop-scan draft bridge), **Hybrid Flower & Hair Dye Workbench**, **Recipe & Dish Disposal Workbench**, **6-Bin Compost Timers & N-P-K Deadline Reverse Planner**, **Living & Crafting Workbench**, **Starsea Handbook** (islets, 32 Idea Cards, Star Anchor ranker, Dreamcrown), **Neighbors Handbook**, **4-Timezone Daily Checklist**, **Unified Harvest Ledger** (`06:00` day + `loomix.fun` direct vs soup profit), **Island Map Editor + FloatingX Minimap**, and **`world-cell-v1` Planet Blueprint Packs** (JSON/CSV/CIELAB ΔE2000 image matcher across 29 road tiles & 15 stamps, `KEEP` zones, and 8-state `dry_run` diffing).
- **3 Control Backends, 5 Remote Bots, 14 Push Channels & Local MCP**: `1280×720` background virtual display with lossless primary-screen migration, PiP, floating keyboard, Pure-Black OLED Screensaver, Focus Boost, and 4 UI themes; opt-in two-way control via **QQ Official Bot v2 / WeChat ClawBot / Telegram / Discord / KOOK** + **14 notification channels** (R1–R5 anti-crosstalk); opt-in local **MCP Server (`68 tools + 6 resources`)** and decoupled **BYOK AI Assistant**.

<details>
<summary>Hardware Configuration Tiers (Calibrated Against Official Petit Planet Specs)</summary>

Storage thresholds measure remaining free space **after** installing *Petit Planet* (`>= 12 GB` required separately by the game). When Android SELinux restricts CPU clock reads, PetitMeow caps the badge at **Recommended** without triggering false startup warnings:

| Tier | OS & 64-Bit ABI | CPU & Memory | Post-Install Free Storage & Runtime | Startup Behavior |
| :--- | :--- | :--- | :--- | :--- |
| **Best Performance** | Android 12+ (API `>= 31`), `arm64-v8a` / `x86_64` | `>= 8` cores @ `>= 2.8 GHz` (or `>= 12` threads @ `>= 2.3 GHz`), 12 GB+ nominal RAM (`>= 2.5 GiB` free) | `>= 6.0 GiB` free storage; Shizuku/Root virtual display & full ONNX assets ready | Full multi-thread concurrency; starts silently |
| **Recommended** | Android 10+ (API `>= 29`), 64-bit ABI | `>= 4` cores @ `>= 2.2 GHz` (cap when clock is OS-hidden), 8 GB nominal RAM (`>= 1.0 GiB` free) | `>= 2.0 GiB` free storage; Shizuku/Root available & full ONNX assets | Smooth `1280×720` virtual display; starts silently |
| **May Have Issues** | Android 9 (foreground-only) or degraded runtime | 2–3 cores, `1.6–2.2 GHz` clock, 6 GB RAM (`4.5–6.5 GiB` kernel) or `< 1.0 GiB` free RAM | `0.5–2.0 GiB` free storage, Accessibility-only mode, or partial vision assets | Pre-start risk prompt (resettable "Never prompt again") |
| **Unusable** | Below Android 9, 32-bit-only, or missing `x86_64` libs | Single-core, `< 1.6 GHz`, or `< 4.5 GiB` kernel RAM (`<= 4 GB` class) | `< 512 MiB` free storage or broken resource pack initialization | High OOM / native-load failure risk; strong blocking warning |

</details>

<details>
<summary>View All 8 Presets & 63 Tasks Across 8 Groups (436 Options)</summary>

### 8 Built-In Presets

| Preset ID | Label | Queued Workflow |
| :--- | :--- | :--- |
| `DailyClaims` | Daily Claims Suite | Mailbox + Events + Loomi Footprints + Omnidex + Galactic Bazaar daily (`PetitStartApp`, `PetitRedeemCodes`, `PetitStopApp` optional) |
| `FixedFishing` | Fixed Auto-Fishing | Spot fishing (`20` casts default, `v040_adaptive`, ONNX fish shadow + knock-audio hook + auto-eat + gentle red-line pulse) |
| `CoastalFishing` | Coastal Patrol Fishing | Auto-reach coast + 2D contour P/PD shoreline patrol, pier exits, knock-audio hook & optional Star Order / Footprints checks |
| `CoastalPatrolAcceptance` | Pure Coastal Patrol Acceptance | Patrol-only shoreline acceptance preset (no casting, no map-nav, no auto-eat) to verify obstacle turns |
| `CoastalPickup` | Timed Coastal Pickup | `5 min` `hybrid_pd_map` shoal sweep picking shells & coral, blocking snowballs, and chaining clamming tongs |
| `ExplorationFull` | Full Exploration Assist | Manual-play companion enabling 9 helpers (rhythm, dialogue, eat, reel, pickup, jump, tongs, bug net, cooking skip) |
| `AutoWoodcutting` | Auto Woodcutting | White-line road fruit shaking & 5-class AI woodcutting (`3.5s` hold, auto-equip axe, auto-pickup, no map init needed) |
| `InlandLakeFishing` | Inland Lake Fishing | White-line or paved pond patrol using `v040_adaptive` and `inland_seg_v7` hot-spring/night water segmentation |

### 8 Task Groups & 63 Tasks

1. **Game Control** (`game_control`, 2): `PetitStartApp`, `PetitStopApp`
2. **Routine** (`routine`, 20): `PetitClaimMail`, `PetitClaimEvents`, `PetitClaimFootprints`, `PetitClaimEncyclopedia`, `PetitAlbumSync`, `PetitClaimBazaarDaily`, `PetitVisitStarCode`, `PetitRedeemCodes`, `PetitOpenMeteors`, `PetitDailyFriendChat`, `PetitDailyNeighbor`, `PetitNeighborPreferenceScan`, `PetitBackpackScan`, `PetitFurnitureDyeing`, `PetitNpcChat`, `PetitShopBulkBuy`, `PetitShopItemScan`, `PetitGlenSellDailyFish`, `PetitGlenSellDishes`, `PetitStaminaResupply`
3. **Auto-Fishing** (`periodic`, 6): `PetitFixedFishing`, `PetitCoastalFishing`, `PetitRiverFishing`, `PetitInlandLakeFishing`, `PetitBazaarBridgeFishing`, `PetitSixPondFishing`
4. **Gathering** (`gathering`, 8): `PetitCoastalPickup`, `PetitAutoTongs`, `PetitAutoBugCatch`, `PetitAutoPickup`, `PetitAutoWoodcutting`, `PetitWoodcutPickup`, `PetitAutoFlowerPicking`, `PetitFlowerPlacement`
5. **Crafting & Rhythm** (`crafting`, 9): `PetitAutoCooking`, `PetitValueCook`, `PetitCookingInventoryScan`, `PetitCookingRecipeScan`, `PetitRecipeExplore`, `PetitAssistCrafting`, `PetitCraftQueue`, `PetitAutoRhythm`, `PetitRhythmChallenge`
6. **Mapping & Utilities** (`mapping`, 6): `PetitIslandMapInit`, `PetitIslandMapUpdate`, `PetitPlanetBlueprintBuild`, `PetitAutoNavigate`, `PetitAutoRecovery`, `PetitCustomSequence`
7. **Exploration Assist** (`assist`, 4): `PetitExplorationAssist`, `PetitAutoReel`, `PetitAutoEat`, `PetitAutoDialogue`
8. **Developer & Extended Dailies** (`developer`, 8): `PetitInspectUI`, `PetitExtStarAnchor`, `PetitExtYunguoCommission`, `PetitExtCropMarket`, `PetitExtPhoto78`, `PetitExtRebelStone`, `PetitExtNpcGift`, `PetitExtLucaTree`

See the [Complete User Manual](docs/en/user/manual.md) for per-task prerequisites, hard-locks, workbench guides, and troubleshooting.

</details>

<details>
<summary>Compare Shizuku, Root & Accessibility Execution Backends</summary>

| Backend | Setup Requirement | Background Virtual Display (`1280×720`) | Multi-Touch Patrol & Pinch | Red-Line Tension Pulse | Best For |
| :--- | :--- | :---: | :--- | :--- | :--- |
| **Shizuku (Recommended)** | Android 11+ Wireless Debugging (Android 10: one-time PC `adb` per reboot) | Yes (+ lossless primary migration & PiP) | 5-contact concurrent | `45ms` hold / `115ms` release | Unrooted Android 10+ phones running screen-off or in background |
| **Root** | Magisk / KernelSU / APatch | Yes (+ lossless primary migration & PiP) | 5-contact concurrent (optional `uid=0` cloud touch) | `45ms` hold / `115ms` release | Rooted phones, PC emulators & Android 10 cloud phones |
| **Accessibility + MediaProjection** | Standard Android permissions (no PC / Root) | Foreground physical screen only | Degrades to `260ms` single-touch steps | `85ms` hold / `195ms` release | Android 9 devices or quick zero-privilege foreground trials |

See the [Backend Setup Guide](docs/en/user/setup-backends.md) for Xiaomi `USB debugging (Security settings)`, HarmonyOS `Smart resolution`, Android 13+ `Allow restricted settings`, Android 14–16 `Entire screen` capture, and OEM keep-alive tables.

</details>

## Safety, Privacy & Anti-Resale

- **Independent Open-Source Project**: PetitMeow is independently maintained, forked from [Aliothmoon/MaaFwApp](https://github.com/Aliothmoon/MaaFwApp), and references public algorithms and templates from [architect9331/MaaPetit](https://github.com/architect9331/MaaPetit) and [mywen35-beep/XXB](https://github.com/mywen35-beep/XXB). It has no affiliation with those authors or the game publisher.
- **Pure Vision & Touch**: Uses only standard Android display capture and touch injection; never reads, injects, or patches game memory, APKs, or network traffic.
- **Dual Default-Off Self-Hosted Telemetry (`telemetry.petitmeow.cn`)**: Automatic startup update checks, the master telemetry toggle, and the secondary diagnostic screenshot toggle are all **off by default** with separate consent prompts. Enabling only the master toggle uploads zero images; enabling the secondary toggle permits 12 runtime categories of in-memory UID-masked resized frames plus at most 1 UID-masked JPEG (`<= 250 KiB`) per failure (toggling off immediately stops capture and clears queued uploads). MCP tokens, bot secrets, and BYOK API keys are excluded from Android cloud backup and device transfer.
- **Permanently Free**: Licensed under `AGPL-3.0-only` with zero paid tiers or paid groups. Official free downloads live on [GitHub Releases](https://github.com/huanxin886/PetitMeow/releases) and the optional [MirrorChyan](https://mirrorchyan.com/en/projects?rid=PetitMeow) mirror.
- **Account Responsibility**: Provided as-is for personal convenience and study; evaluate automation risks responsibly. *Petit Planet* trademarks and assets belong to their respective owners.

## Documentation

- **Player Guides**: [Complete User Manual](docs/en/user/manual.md) · [Backend Setup Guide](docs/en/user/setup-backends.md) · [Live Calibration Guide](docs/en/user/calibration-guide.md) · [Remote Control & Notifications](docs/en/user/qqbot-guide.md) · [Local MCP & BYOK AI Guide](docs/en/user/mcp-guide.md)
- **Developer Reference**: [Build Guide](BUILDING.en.md) · [System Architecture](docs/en/dev/architecture.md) · [CI / CD Workflows](docs/en/dev/ci-workflows.md) · [Mobile Asset & Navigation Index](docs/en/dev/mobile-asset-and-nav-index.md) · [Documentation Index](docs/README.md) · [Changelog](CHANGELOG.en.md)

## Community & Contributing

- **Official Community QQ Group**: `152598498` (free and open for Q&A, tips, and bug reports)
- **Official Developer QQ Group**: `1139544355` (for code/model contributors; GitHub verification required)
- **Bug Reports & PRs**: Export `petit_diag_*.zip` from **Tasks -> Logs -> Export** and open a [GitHub Issue](https://github.com/huanxin886/PetitMeow/issues) (mask your bottom-right UID on any manual screenshots). Local build and test commands are documented in [BUILDING.en.md](BUILDING.en.md).

---

## Acknowledgements

- [Aliothmoon/MaaFwApp](https://github.com/Aliothmoon/MaaFwApp) (`AGPL-3.0-only`): Android host client foundation.
- [architect9331/MaaPetit](https://github.com/architect9331/MaaPetit) (`AGPL-3.0-only`): Core vision algorithm references, keyless templates, and open-beta gift code catalog.
- [mywen35-beep/XXB](https://github.com/mywen35-beep/XXB) (`GPL-3.0-only`): Fishing bite icon (`bite_icon.png`) and red-line tension pulse concepts.
- [MaaXYZ/MaaFramework](https://github.com/MaaXYZ/MaaFramework) (`LGPL-3.0-only`): Cross-platform vision and automation runtime (`v6.0.0`).
- [MaaXYZ/MaaCommonAssets](https://github.com/MaaXYZ/MaaCommonAssets) (`MIT`) & [PaddlePaddle/PaddleOCR](https://github.com/PaddlePaddle/PaddleOCR) (`Apache-2.0`): Offline PP-OCRv6 small weights and lexicon.
- [RikkaApps/Shizuku](https://github.com/RikkaApps/Shizuku): Rootless ADB privilege service on Android.
- Self-hosted `telemetry.petitmeow.cn`: Default-off opt-in crash and scrubbed failure diagnostics (replaced Sentry Cloud in `v0.3.7-beta.4`).

### Contributors (PetitMeow & Upstream)

<!-- CONTRIBUTORS:START -->
> Auto-synced from both repositories by [`scripts/sync_contributors.py`](scripts/sync_contributors.py) (bots excluded). See [CONTRIBUTORS.md](CONTRIBUTORS.md) for the full breakdown tables.
>
> **80** contributors total (**2** PetitMeow · **80** Upstream · **2** Both) · Updated: `2027-01-02T10:24:50Z`

<table>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/huanxin886" title="huanxin886 (1687 commits)"><img src="https://avatars.githubusercontent.com/u/318361438?v=4&amp;s=128" width="64" height="64" alt="huanxin886" style="border-radius: 50%;" /><br /><sub><b>huanxin886</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/MirrorChyanDesu" title="MirrorChyanDesu (2 commits)"><img src="https://avatars.githubusercontent.com/u/277286474?v=4&amp;s=128" width="64" height="64" alt="MirrorChyanDesu" style="border-radius: 50%;" /><br /><sub><b>MirrorChyanDesu</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/architect9331" title="architect9331 (406 commits)"><img src="https://avatars.githubusercontent.com/u/139700833?v=4&amp;s=128" width="64" height="64" alt="architect9331" style="border-radius: 50%;" /><br /><sub><b>architect9331</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/ShengFelixL" title="ShengFelixL (170 commits)"><img src="https://avatars.githubusercontent.com/u/127023283?v=4&amp;s=128" width="64" height="64" alt="ShengFelixL" style="border-radius: 50%;" /><br /><sub><b>ShengFelixL</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/XiYue-FireFly" title="XiYue-FireFly (130 commits)"><img src="https://avatars.githubusercontent.com/u/190439337?v=4&amp;s=128" width="64" height="64" alt="XiYue-FireFly" style="border-radius: 50%;" /><br /><sub><b>XiYue-FireFly</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/CoffeeRong" title="CoffeeRong (122 commits)"><img src="https://avatars.githubusercontent.com/u/45674719?v=4&amp;s=128" width="64" height="64" alt="CoffeeRong" style="border-radius: 50%;" /><br /><sub><b>CoffeeRong</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/CsuCook1e" title="CsuCook1e (120 commits)"><img src="https://avatars.githubusercontent.com/u/54241665?v=4&amp;s=128" width="64" height="64" alt="CsuCook1e" style="border-radius: 50%;" /><br /><sub><b>CsuCook1e</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/Kimor4h" title="Kimor4h (89 commits)"><img src="https://avatars.githubusercontent.com/u/151509587?v=4&amp;s=128" width="64" height="64" alt="Kimor4h" style="border-radius: 50%;" /><br /><sub><b>Kimor4h</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/asd285924" title="asd285924 (55 commits)"><img src="https://avatars.githubusercontent.com/u/74653946?v=4&amp;s=128" width="64" height="64" alt="asd285924" style="border-radius: 50%;" /><br /><sub><b>asd285924</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/yayoinoyume" title="yayoinoyume (40 commits)"><img src="https://avatars.githubusercontent.com/u/111715843?v=4&amp;s=128" width="64" height="64" alt="yayoinoyume" style="border-radius: 50%;" /><br /><sub><b>yayoinoyume</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/sssxks" title="sssxks (27 commits)"><img src="https://avatars.githubusercontent.com/u/30371455?v=4&amp;s=128" width="64" height="64" alt="sssxks" style="border-radius: 50%;" /><br /><sub><b>sssxks</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/fisHarly0" title="fisHarly0 (19 commits)"><img src="https://avatars.githubusercontent.com/u/188205924?v=4&amp;s=128" width="64" height="64" alt="fisHarly0" style="border-radius: 50%;" /><br /><sub><b>fisHarly0</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/6078HITHEDAY" title="6078HITHEDAY (16 commits)"><img src="https://avatars.githubusercontent.com/u/87463573?v=4&amp;s=128" width="64" height="64" alt="6078HITHEDAY" style="border-radius: 50%;" /><br /><sub><b>6078HITHEDAY</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Daydreamer114" title="Daydreamer114 (14 commits)"><img src="https://avatars.githubusercontent.com/u/74444214?v=4&amp;s=128" width="64" height="64" alt="Daydreamer114" style="border-radius: 50%;" /><br /><sub><b>Daydreamer114</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/Tastror" title="Tastror (14 commits)"><img src="https://avatars.githubusercontent.com/u/74226084?v=4&amp;s=128" width="64" height="64" alt="Tastror" style="border-radius: 50%;" /><br /><sub><b>Tastror</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/SPSn-lgtm" title="SPSn-lgtm (13 commits)"><img src="https://avatars.githubusercontent.com/u/204900167?v=4&amp;s=128" width="64" height="64" alt="SPSn-lgtm" style="border-radius: 50%;" /><br /><sub><b>SPSn-lgtm</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/kyl126" title="kyl126 (12 commits)"><img src="https://avatars.githubusercontent.com/u/183383893?v=4&amp;s=128" width="64" height="64" alt="kyl126" style="border-radius: 50%;" /><br /><sub><b>kyl126</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Yue-huo" title="Yue-huo (12 commits)"><img src="https://avatars.githubusercontent.com/u/283314968?v=4&amp;s=128" width="64" height="64" alt="Yue-huo" style="border-radius: 50%;" /><br /><sub><b>Yue-huo</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/elcamxrazor" title="elcamxrazor (11 commits)"><img src="https://avatars.githubusercontent.com/u/123707939?v=4&amp;s=128" width="64" height="64" alt="elcamxrazor" style="border-radius: 50%;" /><br /><sub><b>elcamxrazor</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/orikami048" title="orikami048 (11 commits)"><img src="https://avatars.githubusercontent.com/u/334114640?v=4&amp;s=128" width="64" height="64" alt="orikami048" style="border-radius: 50%;" /><br /><sub><b>orikami048</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/R-umia" title="R-umia (10 commits)"><img src="https://avatars.githubusercontent.com/u/13710148?v=4&amp;s=128" width="64" height="64" alt="R-umia" style="border-radius: 50%;" /><br /><sub><b>R-umia</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/temple-dian" title="temple-dian (10 commits)"><img src="https://avatars.githubusercontent.com/u/189944420?v=4&amp;s=128" width="64" height="64" alt="temple-dian" style="border-radius: 50%;" /><br /><sub><b>temple-dian</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Fire1nRain" title="Fire1nRain (9 commits)"><img src="https://avatars.githubusercontent.com/u/10319645?v=4&amp;s=128" width="64" height="64" alt="Fire1nRain" style="border-radius: 50%;" /><br /><sub><b>Fire1nRain</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/MuLin4396" title="MuLin4396 (9 commits)"><img src="https://avatars.githubusercontent.com/u/137163268?v=4&amp;s=128" width="64" height="64" alt="MuLin4396" style="border-radius: 50%;" /><br /><sub><b>MuLin4396</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/rickytheoldtree" title="rickytheoldtree (9 commits)"><img src="https://avatars.githubusercontent.com/u/94957102?v=4&amp;s=128" width="64" height="64" alt="rickytheoldtree" style="border-radius: 50%;" /><br /><sub><b>rickytheoldtree</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/LoTwT" title="LoTwT (8 commits)"><img src="https://avatars.githubusercontent.com/u/50254496?v=4&amp;s=128" width="64" height="64" alt="LoTwT" style="border-radius: 50%;" /><br /><sub><b>LoTwT</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/sdpd2333" title="sdpd2333 (8 commits)"><img src="https://avatars.githubusercontent.com/u/83894472?v=4&amp;s=128" width="64" height="64" alt="sdpd2333" style="border-radius: 50%;" /><br /><sub><b>sdpd2333</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/zoumkfl" title="zoumkfl (8 commits)"><img src="https://avatars.githubusercontent.com/u/199773866?v=4&amp;s=128" width="64" height="64" alt="zoumkfl" style="border-radius: 50%;" /><br /><sub><b>zoumkfl</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/thxnhhxy" title="thxnhhxy (7 commits)"><img src="https://avatars.githubusercontent.com/u/191706580?v=4&amp;s=128" width="64" height="64" alt="thxnhhxy" style="border-radius: 50%;" /><br /><sub><b>thxnhhxy</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Dmao233" title="Dmao233 (6 commits)"><img src="https://avatars.githubusercontent.com/u/164994318?v=4&amp;s=128" width="64" height="64" alt="Dmao233" style="border-radius: 50%;" /><br /><sub><b>Dmao233</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/doanbactam" title="doanbactam (6 commits)"><img src="https://avatars.githubusercontent.com/u/24356000?v=4&amp;s=128" width="64" height="64" alt="doanbactam" style="border-radius: 50%;" /><br /><sub><b>doanbactam</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/zwc1783355231" title="zwc1783355231 (6 commits)"><img src="https://avatars.githubusercontent.com/u/76057282?v=4&amp;s=128" width="64" height="64" alt="zwc1783355231" style="border-radius: 50%;" /><br /><sub><b>zwc1783355231</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Fisnetia" title="Fisnetia (5 commits)"><img src="https://avatars.githubusercontent.com/u/52440333?v=4&amp;s=128" width="64" height="64" alt="Fisnetia" style="border-radius: 50%;" /><br /><sub><b>Fisnetia</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Fortypercents" title="Fortypercents (5 commits)"><img src="https://avatars.githubusercontent.com/u/108000315?v=4&amp;s=128" width="64" height="64" alt="Fortypercents" style="border-radius: 50%;" /><br /><sub><b>Fortypercents</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/warabin55" title="warabin55 (5 commits)"><img src="https://avatars.githubusercontent.com/u/20001255?v=4&amp;s=128" width="64" height="64" alt="warabin55" style="border-radius: 50%;" /><br /><sub><b>warabin55</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/yiboTvT" title="yiboTvT (5 commits)"><img src="https://avatars.githubusercontent.com/u/149085063?v=4&amp;s=128" width="64" height="64" alt="yiboTvT" style="border-radius: 50%;" /><br /><sub><b>yiboTvT</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/chestnutf1" title="chestnutf1 (4 commits)"><img src="https://avatars.githubusercontent.com/u/59132326?v=4&amp;s=128" width="64" height="64" alt="chestnutf1" style="border-radius: 50%;" /><br /><sub><b>chestnutf1</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/citiao1" title="citiao1 (4 commits)"><img src="https://avatars.githubusercontent.com/u/76021171?v=4&amp;s=128" width="64" height="64" alt="citiao1" style="border-radius: 50%;" /><br /><sub><b>citiao1</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Xyend4y" title="Xyend4y (4 commits)"><img src="https://avatars.githubusercontent.com/u/119501625?v=4&amp;s=128" width="64" height="64" alt="Xyend4y" style="border-radius: 50%;" /><br /><sub><b>Xyend4y</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/cb8010d6" title="cb8010d6 (3 commits)"><img src="https://avatars.githubusercontent.com/u/53855466?v=4&amp;s=128" width="64" height="64" alt="cb8010d6" style="border-radius: 50%;" /><br /><sub><b>cb8010d6</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/CuteLeaf" title="CuteLeaf (3 commits)"><img src="https://avatars.githubusercontent.com/u/43440669?v=4&amp;s=128" width="64" height="64" alt="CuteLeaf" style="border-radius: 50%;" /><br /><sub><b>CuteLeaf</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/KojikaBB" title="KojikaBB (3 commits)"><img src="https://avatars.githubusercontent.com/u/98436829?v=4&amp;s=128" width="64" height="64" alt="KojikaBB" style="border-radius: 50%;" /><br /><sub><b>KojikaBB</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/RedContritio" title="RedContritio (3 commits)"><img src="https://avatars.githubusercontent.com/u/25874478?v=4&amp;s=128" width="64" height="64" alt="RedContritio" style="border-radius: 50%;" /><br /><sub><b>RedContritio</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Tortes" title="Tortes (3 commits)"><img src="https://avatars.githubusercontent.com/u/23111595?v=4&amp;s=128" width="64" height="64" alt="Tortes" style="border-radius: 50%;" /><br /><sub><b>Tortes</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/TrixieMaaBot" title="TrixieMaaBot (3 commits)"><img src="https://avatars.githubusercontent.com/u/371541252?v=4&amp;s=128" width="64" height="64" alt="TrixieMaaBot" style="border-radius: 50%;" /><br /><sub><b>TrixieMaaBot</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Yuncan050115" title="Yuncan050115 (3 commits)"><img src="https://avatars.githubusercontent.com/u/64594860?v=4&amp;s=128" width="64" height="64" alt="Yuncan050115" style="border-radius: 50%;" /><br /><sub><b>Yuncan050115</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/ByteColtX" title="ByteColtX (2 commits)"><img src="https://avatars.githubusercontent.com/u/24908800?v=4&amp;s=128" width="64" height="64" alt="ByteColtX" style="border-radius: 50%;" /><br /><sub><b>ByteColtX</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/drnarika" title="drnarika (2 commits)"><img src="https://avatars.githubusercontent.com/u/38784494?v=4&amp;s=128" width="64" height="64" alt="drnarika" style="border-radius: 50%;" /><br /><sub><b>drnarika</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/FH0328" title="FH0328 (2 commits)"><img src="https://avatars.githubusercontent.com/u/194080845?v=4&amp;s=128" width="64" height="64" alt="FH0328" style="border-radius: 50%;" /><br /><sub><b>FH0328</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/gujiaming0813" title="gujiaming0813 (2 commits)"><img src="https://avatars.githubusercontent.com/u/48669030?v=4&amp;s=128" width="64" height="64" alt="gujiaming0813" style="border-radius: 50%;" /><br /><sub><b>gujiaming0813</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/ksksmsn" title="ksksmsn (2 commits)"><img src="https://avatars.githubusercontent.com/u/89383045?v=4&amp;s=128" width="64" height="64" alt="ksksmsn" style="border-radius: 50%;" /><br /><sub><b>ksksmsn</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Rhenus-Re" title="Rhenus-Re (2 commits)"><img src="https://avatars.githubusercontent.com/u/63099121?v=4&amp;s=128" width="64" height="64" alt="Rhenus-Re" style="border-radius: 50%;" /><br /><sub><b>Rhenus-Re</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/sah0716" title="sah0716 (2 commits)"><img src="https://avatars.githubusercontent.com/u/50413451?v=4&amp;s=128" width="64" height="64" alt="sah0716" style="border-radius: 50%;" /><br /><sub><b>sah0716</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/xuejiehsuej" title="xuejiehsuej (2 commits)"><img src="https://avatars.githubusercontent.com/u/143425743?v=4&amp;s=128" width="64" height="64" alt="xuejiehsuej" style="border-radius: 50%;" /><br /><sub><b>xuejiehsuej</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Yumek077" title="Yumek077 (2 commits)"><img src="https://avatars.githubusercontent.com/u/160375776?v=4&amp;s=128" width="64" height="64" alt="Yumek077" style="border-radius: 50%;" /><br /><sub><b>Yumek077</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/213LD" title="213LD (1 commit)"><img src="https://avatars.githubusercontent.com/u/59762281?v=4&amp;s=128" width="64" height="64" alt="213LD" style="border-radius: 50%;" /><br /><sub><b>213LD</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/azureghost" title="azureghost (1 commit)"><img src="https://avatars.githubusercontent.com/u/30318484?v=4&amp;s=128" width="64" height="64" alt="azureghost" style="border-radius: 50%;" /><br /><sub><b>azureghost</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/baiyunc30" title="baiyunc30 (1 commit)"><img src="https://avatars.githubusercontent.com/u/145310922?v=4&amp;s=128" width="64" height="64" alt="baiyunc30" style="border-radius: 50%;" /><br /><sub><b>baiyunc30</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/GuMaoDDA" title="GuMaoDDA (1 commit)"><img src="https://avatars.githubusercontent.com/u/194652405?v=4&amp;s=128" width="64" height="64" alt="GuMaoDDA" style="border-radius: 50%;" /><br /><sub><b>GuMaoDDA</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/IzonIcy" title="IzonIcy (1 commit)"><img src="https://avatars.githubusercontent.com/u/182447816?v=4&amp;s=128" width="64" height="64" alt="IzonIcy" style="border-radius: 50%;" /><br /><sub><b>IzonIcy</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/KartikSgh" title="KartikSgh (1 commit)"><img src="https://avatars.githubusercontent.com/u/56961805?v=4&amp;s=128" width="64" height="64" alt="KartikSgh" style="border-radius: 50%;" /><br /><sub><b>KartikSgh</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/KatoMashiro" title="KatoMashiro (1 commit)"><img src="https://avatars.githubusercontent.com/u/181577653?v=4&amp;s=128" width="64" height="64" alt="KatoMashiro" style="border-radius: 50%;" /><br /><sub><b>KatoMashiro</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/kongxia114" title="kongxia114 (1 commit)"><img src="https://avatars.githubusercontent.com/u/102587532?v=4&amp;s=128" width="64" height="64" alt="kongxia114" style="border-radius: 50%;" /><br /><sub><b>kongxia114</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/KwoskySu" title="KwoskySu (1 commit)"><img src="https://avatars.githubusercontent.com/u/159249069?v=4&amp;s=128" width="64" height="64" alt="KwoskySu" style="border-radius: 50%;" /><br /><sub><b>KwoskySu</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/KyotoBai" title="KyotoBai (1 commit)"><img src="https://avatars.githubusercontent.com/u/56709124?v=4&amp;s=128" width="64" height="64" alt="KyotoBai" style="border-radius: 50%;" /><br /><sub><b>KyotoBai</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/liangchara" title="liangchara (1 commit)"><img src="https://avatars.githubusercontent.com/u/369040925?v=4&amp;s=128" width="64" height="64" alt="liangchara" style="border-radius: 50%;" /><br /><sub><b>liangchara</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Messenger001" title="Messenger001 (1 commit)"><img src="https://avatars.githubusercontent.com/u/103085969?v=4&amp;s=128" width="64" height="64" alt="Messenger001" style="border-radius: 50%;" /><br /><sub><b>Messenger001</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/mx6436" title="mx6436 (1 commit)"><img src="https://avatars.githubusercontent.com/u/96968598?v=4&amp;s=128" width="64" height="64" alt="mx6436" style="border-radius: 50%;" /><br /><sub><b>mx6436</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/ninhua" title="ninhua (1 commit)"><img src="https://avatars.githubusercontent.com/u/87905129?v=4&amp;s=128" width="64" height="64" alt="ninhua" style="border-radius: 50%;" /><br /><sub><b>ninhua</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/scarletkc" title="scarletkc (1 commit)"><img src="https://avatars.githubusercontent.com/u/50803289?v=4&amp;s=128" width="64" height="64" alt="scarletkc" style="border-radius: 50%;" /><br /><sub><b>scarletkc</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/Sonder9999" title="Sonder9999 (1 commit)"><img src="https://avatars.githubusercontent.com/u/134832350?v=4&amp;s=128" width="64" height="64" alt="Sonder9999" style="border-radius: 50%;" /><br /><sub><b>Sonder9999</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/SproutNan" title="SproutNan (1 commit)"><img src="https://avatars.githubusercontent.com/u/74034860?v=4&amp;s=128" width="64" height="64" alt="SproutNan" style="border-radius: 50%;" /><br /><sub><b>SproutNan</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/SunGang-pine" title="SunGang-pine (1 commit)"><img src="https://avatars.githubusercontent.com/u/71001425?v=4&amp;s=128" width="64" height="64" alt="SunGang-pine" style="border-radius: 50%;" /><br /><sub><b>SunGang-pine</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/XUANCAIYajiji" title="XUANCAIYajiji (1 commit)"><img src="https://avatars.githubusercontent.com/u/275796239?v=4&amp;s=128" width="64" height="64" alt="XUANCAIYajiji" style="border-radius: 50%;" /><br /><sub><b>XUANCAIYajiji</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/YbwElysia" title="YbwElysia (1 commit)"><img src="https://avatars.githubusercontent.com/u/162689705?v=4&amp;s=128" width="64" height="64" alt="YbwElysia" style="border-radius: 50%;" /><br /><sub><b>YbwElysia</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Ycituss" title="Ycituss (1 commit)"><img src="https://avatars.githubusercontent.com/u/34626499?v=4&amp;s=128" width="64" height="64" alt="Ycituss" style="border-radius: 50%;" /><br /><sub><b>Ycituss</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/yuyi2003" title="yuyi2003 (1 commit)"><img src="https://avatars.githubusercontent.com/u/111360938?v=4&amp;s=128" width="64" height="64" alt="yuyi2003" style="border-radius: 50%;" /><br /><sub><b>yuyi2003</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/yypsybs" title="yypsybs (1 commit)"><img src="https://avatars.githubusercontent.com/u/16793175?v=4&amp;s=128" width="64" height="64" alt="yypsybs" style="border-radius: 50%;" /><br /><sub><b>yypsybs</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Zero-AIRI" title="Zero-AIRI (1 commit)"><img src="https://avatars.githubusercontent.com/u/186377311?v=4&amp;s=128" width="64" height="64" alt="Zero-AIRI" style="border-radius: 50%;" /><br /><sub><b>Zero-AIRI</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/zongziren" title="zongziren (1 commit)"><img src="https://avatars.githubusercontent.com/u/60023310?v=4&amp;s=128" width="64" height="64" alt="zongziren" style="border-radius: 50%;" /><br /><sub><b>zongziren</b></sub></a></td>
  </tr>
</table>

- **PetitMeow ([`huanxin886/PetitMeow`](https://github.com/huanxin886/PetitMeow))**: [huanxin886](https://github.com/huanxin886) (`1666+21`) · [MirrorChyanDesu](https://github.com/MirrorChyanDesu) (`1+1`)
- **Upstream ([`architect9331/MaaPetit`](https://github.com/architect9331/MaaPetit))**: [architect9331](https://github.com/architect9331) (`406`) · [ShengFelixL](https://github.com/ShengFelixL) (`170`) · [XiYue-FireFly](https://github.com/XiYue-FireFly) (`130`) · [CoffeeRong](https://github.com/CoffeeRong) (`122`) · [CsuCook1e](https://github.com/CsuCook1e) (`120`) · [Kimor4h](https://github.com/Kimor4h) (`89`) · [asd285924](https://github.com/asd285924) (`55`) · [yayoinoyume](https://github.com/yayoinoyume) (`40`) · [sssxks](https://github.com/sssxks) (`27`) · [fisHarly0](https://github.com/fisHarly0) (`19`) · [6078HITHEDAY](https://github.com/6078HITHEDAY) (`16`) · [Daydreamer114](https://github.com/Daydreamer114) (`14`) · [Tastror](https://github.com/Tastror) (`14`) · [SPSn-lgtm](https://github.com/SPSn-lgtm) (`13`) · [kyl126](https://github.com/kyl126) (`12`) · [Yue-huo](https://github.com/Yue-huo) (`12`) · [elcamxrazor](https://github.com/elcamxrazor) (`11`) · [orikami048](https://github.com/orikami048) (`11`) · [R-umia](https://github.com/R-umia) (`10`) · [temple-dian](https://github.com/temple-dian) (`10`) · [Fire1nRain](https://github.com/Fire1nRain) (`9`) · [MuLin4396](https://github.com/MuLin4396) (`9`) · [rickytheoldtree](https://github.com/rickytheoldtree) (`9`) · [LoTwT](https://github.com/LoTwT) (`8`) · [sdpd2333](https://github.com/sdpd2333) (`8`) · [zoumkfl](https://github.com/zoumkfl) (`8`) · [thxnhhxy](https://github.com/thxnhhxy) (`7`) · [Dmao233](https://github.com/Dmao233) (`6`) · [doanbactam](https://github.com/doanbactam) (`6`) · [zwc1783355231](https://github.com/zwc1783355231) (`6`) · [Fisnetia](https://github.com/Fisnetia) (`5`) · [Fortypercents](https://github.com/Fortypercents) (`5`) · [warabin55](https://github.com/warabin55) (`5`) · [yiboTvT](https://github.com/yiboTvT) (`5`) · [chestnutf1](https://github.com/chestnutf1) (`4`) · [citiao1](https://github.com/citiao1) (`4`) · [Xyend4y](https://github.com/Xyend4y) (`4`) · [cb8010d6](https://github.com/cb8010d6) (`3`) · [CuteLeaf](https://github.com/CuteLeaf) (`3`) · [KojikaBB](https://github.com/KojikaBB) (`3`) · [RedContritio](https://github.com/RedContritio) (`3`) · [Tortes](https://github.com/Tortes) (`3`) · [TrixieMaaBot](https://github.com/TrixieMaaBot) (`3`) · [Yuncan050115](https://github.com/Yuncan050115) (`3`) · [ByteColtX](https://github.com/ByteColtX) (`2`) · [drnarika](https://github.com/drnarika) (`2`) · [FH0328](https://github.com/FH0328) (`2`) · [gujiaming0813](https://github.com/gujiaming0813) (`2`) · [ksksmsn](https://github.com/ksksmsn) (`2`) · [Rhenus-Re](https://github.com/Rhenus-Re) (`2`) · [sah0716](https://github.com/sah0716) (`2`) · [xuejiehsuej](https://github.com/xuejiehsuej) (`2`) · [Yumek077](https://github.com/Yumek077) (`2`) · [213LD](https://github.com/213LD) (`1`) · [azureghost](https://github.com/azureghost) (`1`) · [baiyunc30](https://github.com/baiyunc30) (`1`) · [GuMaoDDA](https://github.com/GuMaoDDA) (`1`) · [IzonIcy](https://github.com/IzonIcy) (`1`) · [KartikSgh](https://github.com/KartikSgh) (`1`) · [KatoMashiro](https://github.com/KatoMashiro) (`1`) · [kongxia114](https://github.com/kongxia114) (`1`) · [KwoskySu](https://github.com/KwoskySu) (`1`) · [KyotoBai](https://github.com/KyotoBai) (`1`) · [liangchara](https://github.com/liangchara) (`1`) · [Messenger001](https://github.com/Messenger001) (`1`) · [mx6436](https://github.com/mx6436) (`1`) · [ninhua](https://github.com/ninhua) (`1`) · [scarletkc](https://github.com/scarletkc) (`1`) · [Sonder9999](https://github.com/Sonder9999) (`1`) · [SproutNan](https://github.com/SproutNan) (`1`) · [SunGang-pine](https://github.com/SunGang-pine) (`1`) · [XUANCAIYajiji](https://github.com/XUANCAIYajiji) (`1`) · [YbwElysia](https://github.com/YbwElysia) (`1`) · [Ycituss](https://github.com/Ycituss) (`1`) · [yuyi2003](https://github.com/yuyi2003) (`1`) · [yypsybs](https://github.com/yypsybs) (`1`) · [Zero-AIRI](https://github.com/Zero-AIRI) (`1`) · [zongziren](https://github.com/zongziren) (`1`)
<!-- CONTRIBUTORS:END -->

## Star History

<a href="https://www.star-history.com/#huanxin886/PetitMeow&Date">
 <picture>
   <source media="(prefers-color-scheme: dark)" srcset="https://api.star-history.com/svg?repos=huanxin886/PetitMeow&type=Date&theme=dark" />
   <source media="(prefers-color-scheme: light)" srcset="https://api.star-history.com/svg?repos=huanxin886/PetitMeow&type=Date" />
   <img alt="Star History Chart" src="https://api.star-history.com/svg?repos=huanxin886/PetitMeow&type=Date" />
 </picture>
</a>

## License

This project's source code is licensed under **[AGPL-3.0-only](LICENSE)**. Third-party component licenses, templates, and asset attributions are documented in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and [licenses/](licenses/).
