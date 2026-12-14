<div align="center">

<img src="resource/resource/icon.png" alt="PetitMeow" width="180" height="180" />

# PetitMeow

[简体中文](README.md) · **English**

✨ An independent open-source Android automation assistant for *Petit Planet* (《星布谷地》) ✨

[![Release](https://img.shields.io/github/v/release/huanxin886/PetitMeow?include_prereleases&label=release&color=2f7d57)](https://github.com/huanxin886/PetitMeow/releases)
[![MirrorChyan](https://img.shields.io/badge/MirrorChyan-Fast%20Download-3b82f6)](https://mirrorchyan.com/en/projects?rid=PetitMeow)
[![CI](https://img.shields.io/github/actions/workflow/status/huanxin886/PetitMeow/ci.yml?branch=main&label=CI)](https://github.com/huanxin886/PetitMeow/actions/workflows/ci.yml)
[![Stars](https://img.shields.io/github/stars/huanxin886/PetitMeow?color=d6a24a)](https://github.com/huanxin886/PetitMeow/stargazers)
[![Downloads](https://img.shields.io/github/downloads/huanxin886/PetitMeow/total?color=4a9f76)](https://github.com/huanxin886/PetitMeow/releases)
[![Platform](https://img.shields.io/badge/platform-Android%209%2B%20arm64--v8a-237483)](https://github.com/huanxin886/PetitMeow/releases)
[![License](https://img.shields.io/badge/license-AGPL--3.0--only-54665e)](LICENSE)

Built on **MaaFramework v5.16.1** (Project Interface V2) and a self-contained **C++20 Native Agent**, covering *Petit Planet* CN (`com.miHoYo.Planet`) launch-to-world entry, daily claims, multi-scenario auto-fishing, timed dual-lane coastal pickup, **island panorama mapping & auto woodcutting/fruit shake**, 3D beacon navigation, resident exploration assist, dual-mode live minimap, 1-frame 4-corner auto-calibration, run diagnostics, a local MCP server, and an independent BYOK AI assistant.

Powered by [MaaFramework](https://github.com/MaaXYZ/MaaFramework) & [MaaFwApp](https://github.com/Aliothmoon/MaaFwApp)

[Official Website](https://petitmeow.cn) · [GitHub Releases (Free)](https://github.com/huanxin886/PetitMeow/releases) · [**MirrorChyan Fast Download**](https://mirrorchyan.com/en/projects?rid=PetitMeow) · [User Manual](docs/en/user/manual.md) · [Changelog](CHANGELOG.en.md) · [Build Guide](BUILDING.en.md)

</div>

> **Application ID**: `io.github.huanxin886.petitmeow` · **Target Game**: `com.miHoYo.Planet` (Simplified Chinese UI) · **License**: [AGPL-3.0-only](LICENSE)

## Independent Open-Source Disclaimer & Safety Red Lines

- **Independent Project**: PetitMeow (星布喵) is a free, independently maintained open-source project forked from [Aliothmoon/MaaFwApp](https://github.com/Aliothmoon/MaaFwApp) with algorithm, keyless template, and gift-code references from [architect9331/MaaPetit](https://github.com/architect9331/MaaPetit) and [mywen35-beep/XXB](https://github.com/mywen35-beep/XXB). It has **no affiliation, endorsement, or partnership with Aliothmoon, architect9331, mywen35-beep, or the official game publisher**.
- **Pure Vision & Touch Only**: Operates strictly through Android screen-capture and touch-injection APIs. It **never reads, injects, or modifies game process memory or network packets**.
- **Dual Default-Off Telemetry (Zero Screenshots by Default; Optional Secondary Masked Snapshot)**: Includes optional anonymous crash and scrubbed failure diagnostics (`sentry-android-core` `8.58.0`, `MIT` license, compatible with self-hosted GlitchTip). Both the master `telemetryEnabled` toggle and the secondary `telemetryAttachScreenshots` toggle are **strictly default-off (`false`)** with **separate informed-consent dialogs**, and auto-init is disabled in `AndroidManifest.xml` (`isSendDefaultPii=false`, `isAttachViewHierarchy=false`). Enabling only the master switch enriches failure reports with locally scrubbed `run_metrics` (**zero screenshots by default**); **only when the separate secondary screenshot toggle is explicitly enabled** does a failure attach at most 1 JPEG (`≤ 250 KiB`, `masked_error_snapshot.jpg`) masked via `UidMasker.maskBottomRightUid`.
- **Zero Silent Network Calls & URL Allowlist**: Automatic update checks on startup are disabled by default. `interface.json` validation permits **only** the top-level `github` repository URL and `telemetry.sentry.dsn`; every other `http(s)://` URL is rejected during build/pack checks. All screenshots, OCR, ONNX inference, and calibration data stay local.
- **Use at Your Own Risk**: Please use responsibly and assume all account and device risks. *Petit Planet* trademarks and in-game assets belong to their respective rights holders.

## Download & Installation

Choose either official download channel below to get the **Android `arm64-v8a` APK** (`PetitMeow-<version>-arm64-v8a.apk`, e.g., `v0.3.4` stable release or pre-release); matching `.sha256` and `SHA256SUMS.txt` checksums are attached to every release:

| Channel | Link | Builds Included | Notes |
| :--- | :--- | :--- | :--- |
| **GitHub Releases (Free)** | [Download Free on GitHub Releases](https://github.com/huanxin886/PetitMeow/releases) | Stable / Beta / Daily & CI Previews | Permanently free direct download; default in-app update source |
| **MirrorChyan (Accelerated)** | [Already have a MirrorChyan CDK? Fast Download on MirrorChyan](https://mirrorchyan.com/en/projects?rid=PetitMeow) | Stable / Beta Tag Releases (auto-synced) | Accelerated regional mirror (RID: `PetitMeow`); also supports CDK one-tap updates in **Settings → Update Check** |

- **Optional Offline Resource Packs** (for SAF hot-import in Settings without clearing your `overrides/`):
  - Full pack: `petitmeow-resource-v0.3.4.zip` (includes `PP-OCRv6 small` and coastal/fish/reticle ONNX models)
  - Lite pack: `petitmeow-resource-v0.3.4-lite.zip` (excludes `.onnx` models; keeps OCR dictionary, templates, and anchors)

> [!NOTE]
> **APK Signing & In-Place Upgrades**: `huanxin886/PetitMeow` uses a persistent Release Keystore (public cert SHA-256: `38:87:D9:63:02:D8:7B:F1:8D:48:71:39:CD:4B:4B:33:7B:51:86:01:41:D1:31:B1:65:AB:8F:AD:14:5D:46:67`). Official previews and releases built after `v0.2.3-preview.20261207.562` by `ci.yml`, `nightly-preview.yml`, and `release.yml` marked with official Release signing share the same certificate and **support direct in-place upgrades**. When migrating once from earlier ephemeral previews (`≤ v0.2.3-preview.20261207.562`), local `debug.keystore` builds, PR trial APKs (zero secrets), or unconfigured forks, export your calibration `.zip` and island map `.zip` backups first, uninstall the old APK, and install the Release-signed APK.

**Recommended Baseline**: **720P (`1280×720`, 16:9)** virtual display or screen, in-game **`UI缩进 = 0` (UI Indent = 0)**, and Simplified Chinese game UI (`com.miHoYo.Planet`). See [Quick Start](docs/en/user/manual.md#quick-start) for backend authorization and initial preset checks.

## Features at a Glance

- 🚀 **Full Launch-to-World State Machine (`PetitStartApp` → `PetitStartGame`)**: Launches `com.miHoYo.Planet` via standard `StartApp` for background virtual-display compatibility, then taps start/enter prompts, handles hot-updates and auto-relaunch, blocks white-splash false HUD matches, pauses safely on login/SMS verification dialogs, and succeeds **only after 2 consecutive main-world HUD frames**.
- 📅 **Daily Claims & Rewards (7 Tasks)**: Covers Mailbox, Event Center check-ins & rewards (strictly skipping purchase/top-up/redirect/unlock/exchange/gacha/wish buttons), Loomi Footprints, Encyclopedia, Galactic Bazaar daily rewards, batch gift codes (11 built-in open-beta codes + custom codes), and Neighbor NPC chat.
- 🎣 **Multi-Scenario Auto-Fishing (NEON Hot-Path + v0.3.1 Fishing Upgrade)**: Supports **Fixed Spot**, **Coastal Patrol**, **River Patrol**, and **Bazaar Bridge Patrol** fishing. Integrates **ONNX coastal segmentation / fish-shadow / cast-reticle detection** (with HUD joystick/button pre-mask & `InferenceEp` `auto/cpu/ncnn`, graceful vision-only fallback when absent), **closed-loop camera rotation to center fish shadows**, **initial-velocity lead interception**, and **14 FPS golden-ring instant hook-set**; powered by exact integer SAT + zero-drift variance + ARMv8-A NEON + `2×` pyramid acceleration (`WaitBite=18 FPS` with `<2,000 px` gatekeeper at `0.0039 ms/frame` host, `Reel=26 FPS` with `±96×±64` dynamic tracking window), single-finger bobber aiming, red-line pulse control, zero-hunger auto-eat, and 1.5s-throttled incoming-call auto-hangup.
- 🐚 **Timed Dual-Lane Coastal Pickup**: `PetitCoastalPickup` patrols beaches along two anti-wade lanes, collects shells and coral branches by default, blocks snowballs, chains tongs clamming, and supports inter-lap waits (`detect_beach_collectibles` verified at `0 FP` in offline benchmarks).
- 🪵 **Island Panorama Mapping & Auto Woodcutting**: `PetitIslandMapInit` captures minimum-zoom `3×3`–`4×4` serpentine sweeps with `H_rect` trapezoid rectification, panorama stitching, island fingerprinting, and safe ray auto-calibration; `PetitIslandMapUpdate` performs rigid alignment into the previous panorama frame with shaken fruit-tree `<=0.45`-tile anti-degradation while 100% preserving `user_overrides.json`; `PetitAutoWoodcutting` runs connected-component 2-opt TSP + weighted A* with `PoseEstimator2D` and `06:00` UTC+8 daily reset, supporting whitelist `include_zones` ("chop only selected zones") and live `revision` hot-reload.
- 🗺️ **Dual-Mode Live Minimap, Box-Select Editor & 3D Beacon Navigation**: In-app Compose interactive map editor (`IslandMapEditorScreen` + compact `LiveMinimapCard` on `TasksScreen`) supports tap exclude/restore/force-include, long-press type override, drag whitelist `include_zones` / blacklist `exclude_zones`, add node, block-cell brush, 30-step undo, reset FPs, SAF `.zip` export/import, and atomic `revision++` hot-reload. Virtual-display mode unlocks a transparent **FloatingX** floating minimap on `Display #0` (hard-guarded by `(shizuku|root) && activeVirtualDisplayId > 0`, process-level auto-dismiss on `accessibility`, click-through run ↔ quick edit). Also includes `PetitAutoNavigate` for 3D bullseye beacon tracking.
- 🧭 **Resident Exploration Assist (11-Level Priority Scheduler)**: Runs `PetitExplorationAssist` concurrently alongside 8 standalone subtasks — charcoal-brown capsule + OCR auto-pickup (harvest/shake tree/dig + allow/block lists), auto-cooking, 0.42s hold-release bug catching & tongs clamming, 30 FPS-tuned rhythm challenge, manual-cast auto-reel, dual-track zero-hunger auto-eat, and cream-bubble auto-dialogue.
- 📊 **Task Filtering, Live Telemetry Strip & Debug Screenshot Inspector**: Category `FilterChip` bar, search, and collapsible groups (drag reorder disabled while filtered), rich task detail badges, and a map editor shortcut. Bottom-docked `@@PETIT:...@@` live progress logs pair with the `@@PETIT:METRIC@@` telemetry strip (FPS `cur/P50/P95`, steps, targets, match score). Stores the last 30 `debug/runs/<run_id>/report.json` runs locally (included in export ZIP) with `RunDiagnosticsSheet` showing metrics, contextual hints, redacted copy, and a pinch-zoom UID-masked screenshot gallery.
- 📱 **Mobile 30 FPS Tuning & Native Touch Templates**: Mutes `<30 FPS` warnings while keeping live FPS display, lowers tap-hold padding thresholds, and enables single-frame pose confirm for rhythm play. Ships 37 keyless templates (**17/37** already replaced with native `1280×720` virtual-display mobile crops).
- 🔌 **Three Backends & Multi-Touch Virtual Joystick**: Supports **Shizuku (Recommended)**, **Root**, and **Accessibility + MediaProjection**. Privileged backends unlock background virtual displays and concurrent 3-contact input (`contact 0/1/2`, including auto 2-finger pinch for map init); Accessibility automatically falls back to segmented single-touch movement, conservative red-line pulses, and a manual pinch prompt for mapping.
- 🎯 **3-Layer Resource Packs & Live Calibration (with 4-Corner Auto-Cal)**: User `overrides/` persist across APK upgrades and `resource.zip` hot-imports. Built-in freeze-frame calibrator supports instant / 3s countdown / 5-frame burst capture, 10 category chips, pinch-zoom, drag-editing for all **18 points + 33 ROIs**, **1-frame 4-corner auto-calibration (`AutoCornerCalibrator`)**, PNG template cropping, and offline `.zip` export/import.
- 🛡️ **Safety & Device Protection**: RAII `TouchGuard` releases every active contact on stop/error/exit; **dual volume-key emergency stop** (press Volume Up + Down together within 300ms to abort immediately and release all touches).
- 🤖 **Local MCP Server & Independent BYOK AI Assistant**: Both are **disabled by default with zero mutual coupling**, sharing the protocol-agnostic `capability/` kernel. MCP exposes **51 tools + 5 read-only resources** for external AI clients; the BYOK AI assistant uses your own OpenAI-compatible API key for approval-gated chat, scrubbed log diagnosis, announcement code extraction, and opt-in UID-masked VLM fallback.

<details>
<summary>📋 View all 28 tasks & 6 presets</summary>

### One-Click Presets (6)

| Preset ID | Label | Default Queue |
| :--- | :--- | :--- |
| `DailyClaims` | Daily Claims Suite | Mailbox + Event Center + Loomi Footprints + Encyclopedia + Galactic Bazaar daily (with optional launch / redeem codes / stop app) |
| `FixedFishing` | Fixed Auto-Fishing | `PetitFixedFishing` default 20 casts with auto-aim, ONNX fusion, auto-eat, OCR, and gentle red-line pulse |
| `CoastalFishing` | Coastal Patrol Fishing | `PetitCoastalFishing` default 20 fish / 15-minute round-trip shoreline patrol |
| `CoastalPickup` | Timed Coastal Pickup | `PetitCoastalPickup` default 5 minutes; collects shells & coral branches only, blocks snowballs, and chains tongs |
| `ExplorationFull` | Full Exploration Assist | `PetitExplorationAssist` enabling all 9 companion helpers (rhythm, dialogue, eat, reel, pickup, jump, tongs, bug catch, cooking) |
| `AutoWoodcutting` | Auto Woodcutting & Fruit Shake | `PetitAutoWoodcutting` default `shake_then_chop`, auto-init when cache missing, auto-eat, reprobe every 7 trees / 1.6 tiles (optional `PetitIslandMapInit` / stop app) |

### Task Catalog (28 Tasks · 6 Groups · 120 Options · 27 C++ Custom Actions)

| Group | # | Task Name | Description |
| :--- | ---: | :--- | :--- |
| **Game Control** (`game_control`) | 1 | `PetitStartApp` | Launches `com.miHoYo.Planet` via `StartApp`, then chains `PetitStartGame` for title taps, hot-update relaunch, and 2-frame HUD verification |
| | 2 | `PetitStopApp` | Force-stops the target game package (default `com.miHoYo.Planet`) |
| **Routine** (`routine`) | 3 | `PetitClaimMail` | Claims daily and system mail sequentially with optional read-mail deletion |
| | 4 | `PetitClaimEvents` | Traverses red-dot event tabs and 7-day tea check-in; strictly blocks spend/top-up/redirect/unlock/exchange/gacha keywords |
| | 5 | `PetitClaimFootprints` | Loops through permanent tab, orange jump arrows, and sidebar gift badges, verifying button dismissal |
| | 6 | `PetitClaimEncyclopedia` | Scans gift badges with tab-signature loop guards |
| | 7 | `PetitClaimBazaarDaily` | Claims Galactic Bazaar daily panel rewards |
| | 8 | `PetitRedeemCodes` | Redeems built-in `redeem_codes.json` (11 open-beta codes) plus custom codes with summary report |
| | 9 | `PetitNpcChat` | Runs multi-turn chats with the current or specified Neighbor (optional golden-choice priority) |
| **Fishing & Pickup** (`periodic`) | 10 | `PetitFixedFishing` | Spot auto-fishing with fish-shadow auto-aim, quality filter, ONNX fusion, auto-eat, OCR, and red-line pulse |
| | 11 | `PetitCoastalFishing` | Multi-illuminant coastal round-trip/one-way patrol fishing (Shizuku / Root recommended) |
| | 12 | `PetitRiverFishing` | Inland river water-segmentation patrol fishing (Shizuku / Root recommended) |
| | 13 | `PetitBazaarBridgeFishing` | H-shaped 4-corner arch bridge patrol with optional player avoidance (Shizuku / Root recommended) |
| | 14 | `PetitCoastalPickup` | Dual-lane anti-wade beach pickup for shells & coral, snowball block, tongs chaining, and lap waits (Shizuku / Root recommended) |
| **Mapping & Gathering** (`mapping`) | 15 | `PetitIslandMapInit` | Minimum-zoom `3×3`–`4×4` serpentine swipe, `H_rect` trapezoid rectification, panorama stitch, island fingerprint & safe ray auto-calibration (Shizuku/Root auto 2-finger pinch; Accessibility manual pinch prompt) |
| | 16 | `PetitIslandMapUpdate` | Rigid alignment resampled into previous panorama frame, shaken fruit-tree `<=0.45`-tile anti-degradation, 100% preserves `user_overrides.json` |
| | 17 | `PetitAutoWoodcutting` | Reads `IslandPanoramaCache` + `user_overrides.json` (incl. whitelist `include_zones` "chop only selected zones" & live `revision` hot-reload), connected-component 2-opt TSP + weighted A*, `PoseEstimator2D`, `06:00` UTC+8 reset |
| **Exploration Assist** (`assist`) | 18 | `PetitExplorationAssist` | 11-level priority concurrent scheduler with mutual exclusion and cooldown guards |
| | 19 | `PetitAutoCooking` | Keycap-free cooking animation skip and reward dismissal |
| | 20 | `PetitAutoPickup` | Charcoal-brown capsule detector + OCR gating (incl. harvest/shake/dig), snowball block, and allow/block lists |
| | 21 | `PetitAutoBugCatch` | Half-res yellow pre-filter + 5-scale alpha mask matching `bug_catch_icon.png` + 0.42s hold-release |
| | 22 | `PetitAutoTongs` | Half-res yellow pre-filter + 5-scale alpha mask matching `tongs_catch_icon.png` + 0.42s hold-release |
| | 23 | `PetitAutoRhythm` | Listens and records 9 host action states & pulses (30 FPS tuned), then replays A/W/D taps |
| | 24 | `PetitAutoReel` | Monitors bite (with gold-ring fallback) after manual cast and pulses reel control |
| | 25 | `PetitAutoEat` | Dual-track hollow `0` hunger & low-stamina toast detection with full-stomach cancel breaker |
| | 26 | `PetitAutoDialogue` | Cream bubble & quote detection; automatically pauses on three-dot ellipsis and branching choices |
| | 27 | `PetitAutoNavigate` | Bullseye beacon tracking, adaptive pitch polarity, auto-sprint, and stuck flank bypass (Shizuku / Root recommended) |
| **Developer** (`developer`) | 28 | `PetitInspectUI` | Offline diagnostic snapshot and OCR JSON dump saved to `debug/inspect/` |

</details>

<details>
<summary>🔌 Compare the 3 execution backends</summary>

See the [Backend Setup Guide](docs/en/user/setup-backends.md) for step-by-step instructions and Android 14–16 permissions.

| Backend | Root / PC Required | Background Virtual Display | Multi-Touch Patrol | Fishing Red-Line Pulse | Recommendation |
| :--- | :--- | :---: | :--- | :--- | :--- |
| **Shizuku (Recommended)** | Wireless Debugging only (PC-free on Android 11+) | Yes (`720P` / `1080P`) | Concurrent multi-touch (stick + camera + action) | Precise `45ms` hold / `115ms` release | Best overall; supports screen-off / background runs |
| **Root** | Root authorization | Yes (`720P` / `1080P`) | Concurrent multi-touch (stick + camera + action) | Precise `45ms` hold / `115ms` release | No wireless debugging pairing on rooted devices |
| **Accessibility + MediaProjection** | Neither Root nor Shizuku | Foreground only | Fallback segmented single-touch movement | Conservative `85ms` / `195ms` fallback | Zero-privilege quick try; prevents `dispatchGesture` queue buildup |

</details>

<details>
<summary>📦 Inspect the 3-layer resource pack & directory layout</summary>

Both the Android app and C++ Agent resolve assets strictly from highest to lowest priority:

1. **User Override Layer (`<piRoot>/overrides/`)**: Stored in app-private external storage; **preserved across APK in-place upgrades, re-extractions, and `resource.zip` hot-imports** (`profiles/<w>x<h>.json`, `images/<rel>`, `model/<rel>`).
2. **Hot-Imported Resource Pack (Optional)**: Offline SAF import of `petitmeow-resource-v0.3.4.zip` in Settings (zip-slip traversal protection + staged atomic swap), with one-tap reset to the bundled pack.
3. **APK Bundled Pack (`assets/pi.zip`)**: Synced from `resource/` at build time per [petitmeow.pi-profile.yaml](petitmeow.pi-profile.yaml).

```text
resource/                                  # PI root directory (matches petitmeow.pi-profile.yaml)
├── interface.json                         # MAA PI V2 declaration (28 tasks, 6 groups, 6 presets, 120 options)
├── manifest.json                          # Version, task/anchor counts, gift-code & model SHA-256 manifest
├── LICENSE                                # AGPL-3.0-only copy (verified byte-identical to root)
├── THIRD_PARTY_NOTICES.md                 # Attribution copy (verified byte-identical to root)
└── resource/                              # Extracted as <piRoot>/resource (passed to MaaResourcePostBundle)
    ├── icon.png                           # Default app & resource pack icon
    ├── data/
    │   └── redeem_codes.json              # 11 built-in open-beta gift codes (updated 2026-12-04)
    ├── image/                             # 37 keyless templates (17 replaced with native mobile crops)
    ├── model/
    │   ├── ocr/                           # PP-OCRv6 small (det.onnx, rec.onnx, keys.txt)
    │   └── detect/
    │       └── fishing/
    │           └── fish_n_640.onnx        # Optional YOLO fish-shadow detector (graceful fallback if absent)
    ├── pipeline/                          # 9 JSONs: assist / common / dialogue / fishing / food / nav_map / ocr / pickup_nav / routine.json
    └── presets/
        └── default_anchors.json           # 18 points + 33 ROIs MatchHeight 9-slice default anchors
```

See the [Calibration Guide](docs/en/user/calibration-guide.md) for all 51 anchor slots.

</details>

<details>
<summary>🤖 Explore local MCP Server (51 tools + 5 resources) & BYOK AI highlights</summary>

- **Local MCP Server (`mcp/`, default-off)**: Pure-JDK `ServerSocket` Streamable HTTP (JSON-RPC 2.0) bridge with zero third-party HTTP dependencies and zero silent network calls. Listens on `127.0.0.1:18421` by default (optional LAN opt-in), rejects any `Origin` header, enforces a `Host` allowlist, blocks HTTP 3xx redirects, and authenticates via a 256-bit constant-time Bearer token (excluded from cloud backup and device transfer).
  - **3 Hot-Toggleable Permission Tiers**: `READ_ONLY` (14 tools, on by default when MCP starts; adds `list_cached_islands` & `get_island_map_summary`) / `CONFIG_WRITE` (14 tools, off by default; 20-slot backup rotation, atomic batch edits & `set_map_overrides`) / `VIRTUAL_DISPLAY_CONTROL` (23 tools, off by default; locked to `MaaFwVirtualDisplay`, forbids unattended touches on `Display #0`, masks bottom-right UID by default, includes **7** C++ `--probe` offline vision ops incl. `nav_detect`).
  - **5 Read-Only Resources**: `petitmeow://status`, `petitmeow://tasks`, `petitmeow://anchors`, `petitmeow://templates`, `petitmeow://manual`.
  - **PC stdio Proxy**: Zero-dependency Python 3 stdlib proxy at [scripts/mcp/petitmeow_mcp_proxy.py](scripts/mcp/petitmeow_mcp_proxy.py) for Claude Code, Codex, Cursor, and other MCP clients. See the [MCP Guide](docs/en/user/mcp-guide.md).
- **Independent BYOK AI Assistant (`ai/`, default-off, zero coupling with MCP)**: Connects only to the user-supplied OpenAI-compatible endpoint with your own API key (encrypted via AndroidKeyStore `AES/GCM/NoPadding`, excluded from cloud backup/transfer) after an explicit `MaaFloatingNoticeDialog` consent gate. Offers chat assistance (`PendingToolApproval` human confirmation for mutating/control tools), one-tap scrubbed log diagnosis, announcement gift-code extraction (checkbox-confirmed import), and a default-off VLM slow-path fallback (forces bottom-right UID blackout; hard-blocks CAPTCHA, payment, and logout actions).

</details>

## Documentation

Complete installation steps, task manuals, and troubleshooting live in the [User Manual](docs/en/user/manual.md):

[Quick Start](docs/en/user/manual.md#quick-start) · [Main Interface & Task Queue](docs/en/user/manual.md#main-interface--task-queue) · [Backends & Virtual Display](docs/en/user/manual.md#backends--virtual-display) · [Daily Claims & Rewards](docs/en/user/manual.md#daily-claims--rewards) · [Auto-Fishing & Coastal Pickup](docs/en/user/manual.md#auto-fishing--coastal-pickup) · [3D Beacon Navigation](docs/en/user/manual.md#3d-beacon-navigation) · [Resident Exploration Assist](docs/en/user/manual.md#resident-exploration-assist) · [Resource Packs & Live Calibration](docs/en/user/manual.md#resource-packs--live-calibration) · [Local MCP Server & BYOK AI Assistant](docs/en/user/manual.md#local-mcp-server--byok-ai-assistant) · [Safety Guards & Privacy Settings](docs/en/user/manual.md#safety-guards--privacy-settings) · [Updates, Logs & Diagnostics](docs/en/user/manual.md#updates-logs--diagnostics) · [FAQ](docs/en/user/manual.md#faq)

Topic guides:

- [Backend Setup Guide (Shizuku / Root / Accessibility)](docs/en/user/setup-backends.md)
- [Live Calibration & 51-Slot Reference](docs/en/user/calibration-guide.md)
- [Local MCP Server Guide](docs/en/user/mcp-guide.md)
- [GitHub Actions CI / CD Workflows](docs/en/dev/ci-workflows.md)
- [Mobile Asset & Navigation Index](docs/en/dev/mobile-asset-and-nav-index.md)
- [Architecture & Module Overview](docs/en/dev/architecture.md)

## Roadmap

- **v0.1 (Done)**: Three Android backends (Shizuku / Root / Accessibility + MediaProjection), zero-telemetry overhaul, self-contained C++20 Agent (`libpetit_agent.so`, 16KB aligned), fixed auto-fishing, zero-hunger auto-eat, auto-dialogue, 3-layer resource pack hot-import, freeze-frame live calibration, and dual volume-key emergency stop.
- **v0.2 (Done)**: Expanded to **25 tasks + 5 presets + 97 options + 51 anchor slots**; added `PetitStartApp` → `PetitStartGame` launch state machine, 7 daily claim/gift-code tasks, coastal/river/bazaar-bridge patrol fishing, timed dual-lane coastal pickup, beacon navigation, 11-priority resident exploration assist, 30 FPS lock tuning, 17/37 native mobile templates, `@@PETIT:...@@` structured live logs, local MCP server (48 tools + 5 resources), independent BYOK AI assistant, and automated CI pre-releases.
- **v0.3 (Core Landed; M4–M5 Next)**:
  - **Implemented (M1–M3 + v0.3.1 Fishing Upgrade / Task UI / Debug / Privacy)**: NEON / integer SAT / `2×` pyramid vision hot path, `WaitBite=18 / Reel=26 FPS` & `scripts/vision_benchmark.py` (`0 FP` hard gate); v0.3.1 fishing upgrade (ONNX coastal segmentation / fish-shadow / cast-reticle detection, closed-loop camera alignment to fish shadows, initial-velocity lead interception, and 14 FPS golden-ring instant hook-set); `H_rect`-rectified island panorama mapping, incremental updates, `PoseEstimator2D` + 2-opt TSP + weighted A* & `AutoWoodcutting` (28 tasks / 6 groups / 6 presets / 120 options / 27 C++ actions); interactive Compose minimap & whitelist box-select editor, `Display #0` FloatingX virtual-display overlay, 1-frame 4-corner auto-calibration; Task page category `FilterChip`s, `@@PETIT:METRIC@@` live telemetry strip, `RunDiagnosticsSheet` UID-masked screenshot gallery, dual-opt-in telemetry, and MCP 51 tools / 7 `--probe` ops.
  - **Next Up**: **M4** (migrating fishing / pickup / bug / NPC onto `IslandPanoramaCache` + `PoseEstimator2D`) and **M5** (multi-class ONNX fine-tuning & slimming + remaining 20/37 gated mobile templates).

## Contributing

Pull requests, clean `1280×720` mobile templates, and bug reports are always welcome. See [BUILDING.en.md](BUILDING.en.md) for the NDK 29 build & test pipeline, and [docs/en/dev/architecture.md](docs/en/dev/architecture.md) for module layout and design notes.

## Community & Feedback

- 💬 **Official Community QQ Group**: `152598498` (general usage discussion, Q&A, and tips; free & open).
- 🛠️ **Official Developer QQ Group**: `1139544355` (contributors, PRs, real-device samples, and technical discussion; **GitHub verification required to join**).
- 🐛 **Bug Reports & Suggestions**: Open a [GitHub Issue](https://github.com/huanxin886/PetitMeow/issues) (please mask your bottom-right UID and redact any account details before uploading screenshots).
- 🚫 **Free Open-Source Anti-Resale Notice**: PetitMeow itself is **100% free and open source**, with only the two free official QQ groups listed above and no paid groups or software license keys; official free builds are distributed via [huanxin886/PetitMeow](https://github.com/huanxin886/PetitMeow) (an optional third-party [MirrorChyan Fast Download](https://mirrorchyan.com/en/projects?rid=PetitMeow) mirror is also available; use GitHub Releases for free updates). If you paid any third-party store or reseller for this app, request a refund immediately and report the listing.

If PetitMeow saves you time, please consider giving it a [⭐ Star](https://github.com/huanxin886/PetitMeow)!

## Acknowledgements

- [Aliothmoon/MaaFwApp](https://github.com/Aliothmoon/MaaFwApp) (`AGPL-3.0-only`): Android host client foundation.
- [architect9331/MaaPetit](https://github.com/architect9331/MaaPetit) (`AGPL-3.0-only`): Core vision algorithm references, keyless templates, and open-beta gift code list.
- [mywen35-beep/XXB](https://github.com/mywen35-beep/XXB) (`GPL-3.0-only`): Fishing bite icon, red-line tension detection ideas, and optional `fish_n_640.onnx` fish-shadow model.
- [MaaXYZ/MaaFramework](https://github.com/MaaXYZ/MaaFramework) (`LGPL-3.0-only`): Cross-platform image recognition and automation runtime.
- [MaaXYZ/MaaCommonAssets](https://github.com/MaaXYZ/MaaCommonAssets) (`MIT`) / [PaddlePaddle/PaddleOCR](https://github.com/PaddlePaddle/PaddleOCR) (`Apache-2.0`): `PP-OCRv6 small` offline OCR models and dictionary.
- [RikkaApps/Shizuku](https://github.com/RikkaApps/Shizuku): Rootless ADB privilege runtime.
- [getsentry/sentry-java](https://github.com/getsentry/sentry-java) (`sentry-android-core`, `MIT`): Default-off opt-in anonymous crash and scrubbed failure diagnostics SDK.

### Contributors (PetitMeow & Upstream)

<!-- CONTRIBUTORS:START -->
> Auto-synced from both repositories by [`scripts/sync_contributors.py`](scripts/sync_contributors.py) (bots excluded). See [CONTRIBUTORS.md](CONTRIBUTORS.md) for the full breakdown tables.
>
> **33** contributors total (**2** PetitMeow · **33** Upstream · **2** Both) · Updated: `2026-12-14T10:45:48Z`

<table>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/huanxin886" title="huanxin886 (132 commits)"><img src="https://avatars.githubusercontent.com/u/318361438?v=4&amp;s=128" width="64" height="64" alt="huanxin886" style="border-radius: 50%;" /><br /><sub><b>huanxin886</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/MirrorChyanDesu" title="MirrorChyanDesu (2 commits)"><img src="https://avatars.githubusercontent.com/u/277286474?v=4&amp;s=128" width="64" height="64" alt="MirrorChyanDesu" style="border-radius: 50%;" /><br /><sub><b>MirrorChyanDesu</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/architect9331" title="architect9331 (353 commits)"><img src="https://avatars.githubusercontent.com/u/139700833?v=4&amp;s=128" width="64" height="64" alt="architect9331" style="border-radius: 50%;" /><br /><sub><b>architect9331</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/CsuCook1e" title="CsuCook1e (38 commits)"><img src="https://avatars.githubusercontent.com/u/54241665?v=4&amp;s=128" width="64" height="64" alt="CsuCook1e" style="border-radius: 50%;" /><br /><sub><b>CsuCook1e</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Kimor4h" title="Kimor4h (28 commits)"><img src="https://avatars.githubusercontent.com/u/151509587?v=4&amp;s=128" width="64" height="64" alt="Kimor4h" style="border-radius: 50%;" /><br /><sub><b>Kimor4h</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/fisHarly0" title="fisHarly0 (19 commits)"><img src="https://avatars.githubusercontent.com/u/188205924?v=4&amp;s=128" width="64" height="64" alt="fisHarly0" style="border-radius: 50%;" /><br /><sub><b>fisHarly0</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/XiYue-FireFly" title="XiYue-FireFly (19 commits)"><img src="https://avatars.githubusercontent.com/u/190439337?v=4&amp;s=128" width="64" height="64" alt="XiYue-FireFly" style="border-radius: 50%;" /><br /><sub><b>XiYue-FireFly</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/CoffeeRong" title="CoffeeRong (17 commits)"><img src="https://avatars.githubusercontent.com/u/45674719?v=4&amp;s=128" width="64" height="64" alt="CoffeeRong" style="border-radius: 50%;" /><br /><sub><b>CoffeeRong</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/SPSn-lgtm" title="SPSn-lgtm (13 commits)"><img src="https://avatars.githubusercontent.com/u/204900167?v=4&amp;s=128" width="64" height="64" alt="SPSn-lgtm" style="border-radius: 50%;" /><br /><sub><b>SPSn-lgtm</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/sssxks" title="sssxks (11 commits)"><img src="https://avatars.githubusercontent.com/u/30371455?v=4&amp;s=128" width="64" height="64" alt="sssxks" style="border-radius: 50%;" /><br /><sub><b>sssxks</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/orikami048" title="orikami048 (10 commits)"><img src="https://avatars.githubusercontent.com/u/334114640?v=4&amp;s=128" width="64" height="64" alt="orikami048" style="border-radius: 50%;" /><br /><sub><b>orikami048</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/6078HITHEDAY" title="6078HITHEDAY (9 commits)"><img src="https://avatars.githubusercontent.com/u/87463573?v=4&amp;s=128" width="64" height="64" alt="6078HITHEDAY" style="border-radius: 50%;" /><br /><sub><b>6078HITHEDAY</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/yayoinoyume" title="yayoinoyume (9 commits)"><img src="https://avatars.githubusercontent.com/u/111715843?v=4&amp;s=128" width="64" height="64" alt="yayoinoyume" style="border-radius: 50%;" /><br /><sub><b>yayoinoyume</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/zoumkfl" title="zoumkfl (8 commits)"><img src="https://avatars.githubusercontent.com/u/199773866?v=4&amp;s=128" width="64" height="64" alt="zoumkfl" style="border-radius: 50%;" /><br /><sub><b>zoumkfl</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/rickytheoldtree" title="rickytheoldtree (7 commits)"><img src="https://avatars.githubusercontent.com/u/94957102?v=4&amp;s=128" width="64" height="64" alt="rickytheoldtree" style="border-radius: 50%;" /><br /><sub><b>rickytheoldtree</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/LoTwT" title="LoTwT (6 commits)"><img src="https://avatars.githubusercontent.com/u/50254496?v=4&amp;s=128" width="64" height="64" alt="LoTwT" style="border-radius: 50%;" /><br /><sub><b>LoTwT</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/yiboTvT" title="yiboTvT (5 commits)"><img src="https://avatars.githubusercontent.com/u/149085063?v=4&amp;s=128" width="64" height="64" alt="yiboTvT" style="border-radius: 50%;" /><br /><sub><b>yiboTvT</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Dmao233" title="Dmao233 (4 commits)"><img src="https://avatars.githubusercontent.com/u/164994318?v=4&amp;s=128" width="64" height="64" alt="Dmao233" style="border-radius: 50%;" /><br /><sub><b>Dmao233</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Fire1nRain" title="Fire1nRain (4 commits)"><img src="https://avatars.githubusercontent.com/u/10319645?v=4&amp;s=128" width="64" height="64" alt="Fire1nRain" style="border-radius: 50%;" /><br /><sub><b>Fire1nRain</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Fisnetia" title="Fisnetia (4 commits)"><img src="https://avatars.githubusercontent.com/u/52440333?v=4&amp;s=128" width="64" height="64" alt="Fisnetia" style="border-radius: 50%;" /><br /><sub><b>Fisnetia</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/kyl126" title="kyl126 (4 commits)"><img src="https://avatars.githubusercontent.com/u/183383893?v=4&amp;s=128" width="64" height="64" alt="kyl126" style="border-radius: 50%;" /><br /><sub><b>kyl126</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/citiao1" title="citiao1 (2 commits)"><img src="https://avatars.githubusercontent.com/u/76021171?v=4&amp;s=128" width="64" height="64" alt="citiao1" style="border-radius: 50%;" /><br /><sub><b>citiao1</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Daydreamer114" title="Daydreamer114 (2 commits)"><img src="https://avatars.githubusercontent.com/u/74444214?v=4&amp;s=128" width="64" height="64" alt="Daydreamer114" style="border-radius: 50%;" /><br /><sub><b>Daydreamer114</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/FH0328" title="FH0328 (2 commits)"><img src="https://avatars.githubusercontent.com/u/194080845?v=4&amp;s=128" width="64" height="64" alt="FH0328" style="border-radius: 50%;" /><br /><sub><b>FH0328</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/xuejiehsuej" title="xuejiehsuej (2 commits)"><img src="https://avatars.githubusercontent.com/u/143425743?v=4&amp;s=128" width="64" height="64" alt="xuejiehsuej" style="border-radius: 50%;" /><br /><sub><b>xuejiehsuej</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Yue-huo" title="Yue-huo (2 commits)"><img src="https://avatars.githubusercontent.com/u/283314968?v=4&amp;s=128" width="64" height="64" alt="Yue-huo" style="border-radius: 50%;" /><br /><sub><b>Yue-huo</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/azureghost" title="azureghost (1 commit)"><img src="https://avatars.githubusercontent.com/u/30318484?v=4&amp;s=128" width="64" height="64" alt="azureghost" style="border-radius: 50%;" /><br /><sub><b>azureghost</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/baiyunc30" title="baiyunc30 (1 commit)"><img src="https://avatars.githubusercontent.com/u/145310922?v=4&amp;s=128" width="64" height="64" alt="baiyunc30" style="border-radius: 50%;" /><br /><sub><b>baiyunc30</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/Rhenus-Re" title="Rhenus-Re (1 commit)"><img src="https://avatars.githubusercontent.com/u/63099121?v=4&amp;s=128" width="64" height="64" alt="Rhenus-Re" style="border-radius: 50%;" /><br /><sub><b>Rhenus-Re</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/sah0716" title="sah0716 (1 commit)"><img src="https://avatars.githubusercontent.com/u/50413451?v=4&amp;s=128" width="64" height="64" alt="sah0716" style="border-radius: 50%;" /><br /><sub><b>sah0716</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/scarletkc" title="scarletkc (1 commit)"><img src="https://avatars.githubusercontent.com/u/50803289?v=4&amp;s=128" width="64" height="64" alt="scarletkc" style="border-radius: 50%;" /><br /><sub><b>scarletkc</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Yuncan050115" title="Yuncan050115 (1 commit)"><img src="https://avatars.githubusercontent.com/u/64594860?v=4&amp;s=128" width="64" height="64" alt="Yuncan050115" style="border-radius: 50%;" /><br /><sub><b>Yuncan050115</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/yypsybs" title="yypsybs (1 commit)"><img src="https://avatars.githubusercontent.com/u/16793175?v=4&amp;s=128" width="64" height="64" alt="yypsybs" style="border-radius: 50%;" /><br /><sub><b>yypsybs</b></sub></a></td>
  </tr>
</table>

- **PetitMeow ([`huanxin886/PetitMeow`](https://github.com/huanxin886/PetitMeow))**: [huanxin886](https://github.com/huanxin886) (`126+6`) · [MirrorChyanDesu](https://github.com/MirrorChyanDesu) (`1+1`)
- **Upstream ([`architect9331/MaaPetit`](https://github.com/architect9331/MaaPetit))**: [architect9331](https://github.com/architect9331) (`353`) · [CsuCook1e](https://github.com/CsuCook1e) (`38`) · [Kimor4h](https://github.com/Kimor4h) (`28`) · [fisHarly0](https://github.com/fisHarly0) (`19`) · [XiYue-FireFly](https://github.com/XiYue-FireFly) (`19`) · [CoffeeRong](https://github.com/CoffeeRong) (`17`) · [SPSn-lgtm](https://github.com/SPSn-lgtm) (`13`) · [sssxks](https://github.com/sssxks) (`11`) · [orikami048](https://github.com/orikami048) (`10`) · [6078HITHEDAY](https://github.com/6078HITHEDAY) (`9`) · [yayoinoyume](https://github.com/yayoinoyume) (`9`) · [zoumkfl](https://github.com/zoumkfl) (`8`) · [rickytheoldtree](https://github.com/rickytheoldtree) (`7`) · [LoTwT](https://github.com/LoTwT) (`6`) · [yiboTvT](https://github.com/yiboTvT) (`5`) · [Dmao233](https://github.com/Dmao233) (`4`) · [Fire1nRain](https://github.com/Fire1nRain) (`4`) · [Fisnetia](https://github.com/Fisnetia) (`4`) · [kyl126](https://github.com/kyl126) (`4`) · [citiao1](https://github.com/citiao1) (`2`) · [Daydreamer114](https://github.com/Daydreamer114) (`2`) · [FH0328](https://github.com/FH0328) (`2`) · [xuejiehsuej](https://github.com/xuejiehsuej) (`2`) · [Yue-huo](https://github.com/Yue-huo) (`2`) · [azureghost](https://github.com/azureghost) (`1`) · [baiyunc30](https://github.com/baiyunc30) (`1`) · [Rhenus-Re](https://github.com/Rhenus-Re) (`1`) · [sah0716](https://github.com/sah0716) (`1`) · [scarletkc](https://github.com/scarletkc) (`1`) · [Yuncan050115](https://github.com/Yuncan050115) (`1`) · [yypsybs](https://github.com/yypsybs) (`1`)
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

This project's source code is licensed under **[AGPL-3.0-only](LICENSE)**. Third-party component licenses, templates, and model attributions are documented in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and [licenses/](licenses/).
