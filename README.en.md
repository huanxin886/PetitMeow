<div align="center">

<img src="resource/resource/icon.png" alt="PetitMeow" width="160" height="160" />

<h1>PetitMeow</h1>

[简体中文](README.md) · **English**

An open-source Android automation assistant for *Petit Planet* (《星布谷地》)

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

PetitMeow is an independent, open-source Android assistant built on [MaaFramework](https://github.com/MaaXYZ/MaaFramework) and [MaaFwApp](https://github.com/Aliothmoon/MaaFwApp) for *Petit Planet* (《星布谷地》). It covers daily claims, multi-scenario auto-fishing, timed coastal pickup, white-line woodcutting and island mapping, neighbor chat, resident exploration assist, live calibration, and local AI / MCP tooling.

- **Application ID**: `io.github.huanxin886.petitmeow`
- **Requirements**: Android 9+ (background virtual display requires Android 10+ with Shizuku or Root)
- **Game Clients**: Official CN (`com.miHoYo.Planet`, default), with global switching for Bilibili (`com.miHoYo.Planet.bilibili`), Global (`com.HoYoverse.Planet`), or custom package names
- **Recommended Baseline**: `1280×720` (240 DPI) or `1920×1080` (280 DPI), in-game `UI缩进 = 0`, Simplified Chinese UI
- **Hardware Configuration Tiers**: Built-in live inspection across four tiers (Best Performance / Recommended / May Have Issues / Unusable) in **Settings -> Check Device Config**, with pre-start risk warnings (including resettable "Never prompt again"); see [Hardware Configuration Tiers](docs/en/user/manual.md#hardware-configuration-tiers--device-check)

### Hardware Configuration Tiers

Calibrated against *Petit Planet*'s official Android specifications (**Official Minimum**: Snapdragon 855 / Dimensity 1000 / Kirin 990+, 6 GB RAM, Android 9+, ≥ 12 GB storage, emulators officially unsupported; **Official Recommended**: Snapdragon 8 Gen 1 / Dimensity 9000 / Kirin 9010+, 8 GB+ RAM, Android 16+, ≥ 12 GB storage) plus PetitMeow's background virtual display and local vision overhead. Storage checks measure remaining free space after game installation, OS tiers follow real virtual-display readiness (without penalizing Android 12–15 flagships), and OS-restricted CPU clock reads never trigger startup warnings (capping the rating at **Recommended**):

| Tier | OS & ABI | CPU Clock & RAM | Remaining Storage & Runtime | Expected Experience & Startup |
| :--- | :--- | :--- | :--- | :--- |
| **Best Performance** | Android 12+ (API ≥ 31), `arm64-v8a` / `x86_64` | ≥ 8 cores @ ≥ 2.8 GHz (or ≥ 12 threads @ ≥ 2.3 GHz high-IPC flagships), 12 GB+ nominal RAM (≥ 9.0 GiB kernel, ≥ 2.5 GiB free) | ≥ 6.0 GiB remaining storage (game requires ≥ 12 GB separately); Shizuku / Root virtual display ready & full vision assets | Full virtual-display and multi-thread concurrency for smooth long runs; starts silently |
| **Recommended** | Android 10+ (API ≥ 29; calibrated with official Android 16 guidance & virtual-display readiness), 64-bit ABI | ≥ 4 cores @ ≥ 2.2 GHz (max tier when CPU clock is OS-restricted), 8 GB nominal RAM (≥ 6.5 GiB kernel, ≥ 1.0 GiB free) | ≥ 2.0 GiB remaining storage (game requires ≥ 12 GB separately); Shizuku / Root available & full vision assets | Meets official recommended RAM baseline with background virtual display and full recognition; starts silently |
| **May Have Issues** | Android 9 (API 28, foreground-only) or degraded runtime | 2–3 cores (serial-only), 1.6–2.2 GHz low CPU clock, 6 GB nominal RAM (4.5–6.5 GiB kernel, game minimum only with eviction risk), or < 1.0 GiB free RAM | 0.5–2.0 GiB remaining storage, Accessibility foreground-only mode, missing privileged backend, or incomplete vision assets | Runnable, but prone to lag, foreground-only limits, or background eviction; prompts before start |
| **Unusable** | Below Android 9, 32-bit-only ABI, or emulator missing 64-bit native libs | Single-core CPU, CPU clock < 1.6 GHz, or < 4.5 GiB kernel total RAM (≤ 4 GB class, below game's 6 GB minimum) | < 512 MiB remaining storage, or corrupted resource pack initialization | Native load failures or frequent out-of-memory crashes expected; strong warning before start |

## Download & Installation

| Channel | Link | Builds Included | Notes |
| :--- | :--- | :--- | :--- |
| **GitHub Releases (Free)** | [Download Free on GitHub Releases](https://github.com/huanxin886/PetitMeow/releases) | Stable / Beta / Daily & CI Previews | Permanently free direct download; default in-app update source with `.sha256` and `SHA256SUMS.txt` |
| **MirrorChyan (Accelerated)** | [Fast Download on MirrorChyan](https://mirrorchyan.com/en/projects?rid=PetitMeow) | Stable / Beta Tag Releases (auto-synced) | Accelerated regional mirror (RID: `PetitMeow`); CDK one-tap updates supported in **Settings → Update Check** |

- Prebuilt packages default to `arm64-v8a` (`PetitMeow-<version>-arm64-v8a.apk`), with `x86_64` and `universal` build support.
- Optional standalone resource packs can be hot-imported offline via Android SAF in Settings without clearing your `overrides/` calibration data (available in full and smaller lite variants).
- For first-time setup, see [Quick Start](docs/en/user/manual.md#quick-start) and the [Backend Setup Guide](docs/en/user/setup-backends.md).

<details>
<summary>APK Signing & In-Place Upgrade Notes</summary>

`huanxin886/PetitMeow` uses a persistent Release Keystore (public certificate SHA-256: `38:87:D9:63:02:D8:7B:F1:8D:48:71:39:CD:4B:4B:33:7B:51:86:01:41:D1:31:B1:65:AB:8F:AD:14:5D:46:67`). Official previews and releases built after `v0.2.3-preview.20261207.562` labeled with official Release signing share the same certificate and **support direct in-place upgrades**. When migrating once from earlier ephemeral previews, local debug builds, or unconfigured forks, export your calibration `.zip` and island map `.zip` backups first, uninstall the old APK, and install the Release-signed APK.

</details>

## Features

- **Multi-Server Launch & Entry State Machine**: Globally switch between Official, Bilibili, Global, and custom game packages; automatically launches the game, taps start prompts, handles hot-update relaunches, guards splash screens and policy dialogs, and verifies the main-world HUD before running queued tasks.
- **Daily Claims & Neighbor Chat (7 Tasks)**: Covers Mailbox, Event Center check-ins and rewards (strictly skipping purchase/top-up/gacha/redirect actions), Loomi Footprints, Encyclopedia, Galactic Bazaar daily rewards, built-in and custom batch gift codes, and Neighbor NPC chat (8 round tiers from `1` to `150` or `infinite` until manual stop).
- **Five-Scenario Auto-Fishing**: Covers fixed spot, coastal patrol, river patrol, dedicated inland pond route, and Bazaar bridge fishing. Includes 4 unified cast strategies (classic default, with pre-cast body alignment, anti-windup clamping, early red-knob abort, and keeping the rod equipped after casts without repeatedly opening the toolbar), constant-speed camera turns with DPI adaptation, static-background-subtracted red-line control, 3-tier coastal sprint (`smart` / `always` / `off`), radiant catch auto-screenshots (bottom-right UID masked by default), incoming-call auto-hangup, zero-hunger auto-eat, and a local fishing statistics ledger.
- **Timed Dual-Lane Coastal Pickup**: Patrols beaches along two anti-wade lanes, collects shells and coral branches by default, blocks snowballs, chains clamming tongs, and supports cached-map calibration plus two-tier unstuck recovery.
- **White-Line Woodcutting, Paving & Island Mapping**: Follows road white lines directly for fruit shaking and woodcutting without forcing map opens, classifies 7 day/dusk/night road surface materials for pond and route tasks, and provides island panorama stitching, incremental updates, an in-app interactive minimap editor (whitelist/blacklist zones, node edits, 30-step undo, `.zip` export/import), a virtual-display floating minimap, and 3D beacon navigation.
- **Resident Exploration Assist (11-Level Priority Scheduler)**: Companion mode for manual play or standalone subtasks covering auto-pickup, auto-cooking, bug catching, clamming tongs, rhythm challenge, manual-cast auto-reel, zero-hunger auto-eat, and auto-dialogue.
- **Planet Blueprint Planning & Dry-Run Preview (Experimental / Read-Only)**: Ships blueprint pack management, 3-way diffing, protected KEEP zone validation, and zero-touch `dry_run` topological batch previews; automated live placement is currently blocked by the calibration gate and does not inject build touches.
- **Multi-Backend Control, Preview & Live Calibration**: Supports Shizuku (recommended), Root, and Accessibility + MediaProjection; privileged modes unlock 720P / 1080P background virtual displays with dynamic foreground migration, built-in preview, and an overhauled vertical-scroll live calibration panel (51 point/ROI slots, per-slot reset, icon/overlay size preview, 1-frame 4-corner auto-calibration, and `.zip` backup import/export).
- **Local MCP Server & Independent BYOK AI Assistant**: Both are disabled by default with zero mutual coupling. Local MCP exposes 62 tools and 6 read-only resources across three hot-toggleable permission tiers via a loopback `adb forward` stdio proxy and 256-bit Bearer token; the BYOK AI assistant uses your own OpenAI-compatible API key for approval-gated chat, scrubbed log diagnosis, and gift-code extraction.
- **Safety Guards, Resource Quotas & Redacted Diagnostics**: RAII touch release on stop/error/exit, 300ms dual volume-key emergency stop, active default-on thermal throttling/cooldown and risk-popup circuit breaking, in-app 4-tier device configuration check with resettable pre-start risk warnings, real CPU core quota caps (≤ 50%) and collapsible columnar recognition precision switches in Settings, S0.5 unified 6-file redacted diagnostic bundle export (works even before any task starts), and dual default-off telemetry with a unified 6-category UID-masked diagnostic capture pack.

<details>
<summary>View all 30 tasks & 8 presets</summary>

### One-Click Presets (8)

| Preset ID | Label | Default Queue |
| :--- | :--- | :--- |
| `DailyClaims` | Daily Claims Suite | Mailbox + Event Center + Loomi Footprints + Encyclopedia + Galactic Bazaar daily (with optional launch / redeem codes / stop app) |
| `FixedFishing` | Fixed Auto-Fishing | `PetitFixedFishing` default 20 casts with auto-aim, `v034_classic` cast, auto-eat, catch recognition, and gentle red-line pulse |
| `CoastalFishing` | Coastal Patrol Fishing | Normal coastal fishing (`PatrolOnly = off`), default round-trip patrol, `smart` sprint, `v034_classic` cast, map locator, and cached nav |
| `CoastalPatrolAcceptance` | Pure Coastal Patrol Acceptance | Dedicated no-map/no-fishing patrol preset (`PatrolOnly = on`, map/cache disabled) for standalone patrol & pier-bypass validation |
| `CoastalPickup` | Timed Coastal Pickup | `PetitCoastalPickup` default 5 minutes; collects shells & coral branches only, blocks snowballs, and chains tongs |
| `ExplorationFull` | Full Exploration Assist | `PetitExplorationAssist` enabling all 9 companion helpers (rhythm, dialogue, eat, reel, pickup, jump, tongs, bug catch, cooking) |
| `AutoWoodcutting` | White-Line Woodcutting | `PetitAutoWoodcutting` default `shake_then_chop` along road white lines (optional launch / stop app) |
| `InlandLakeFishing` | Inland Lake Fishing | `PetitInlandLakeFishing` default `white_line` road material and `v034_classic` cast strategy along pond paths |

### Task Catalog (30 Tasks · 6 Groups · 184 Options)

| Group | # | Task Name | Description |
| :--- | ---: | :--- | :--- |
| **Game Control** (`game_control`) | 1 | `PetitStartApp` | Launches the globally selected `Game_ClientServer` package (Official / Bilibili / Global / Custom) and chains launch verification |
| | 2 | `PetitStopApp` | Force-stops the allowlisted target game package (synced with `Game_ClientServer`) |
| **Routine** (`routine`) | 3 | `PetitClaimMail` | Claims daily and system mail sequentially with optional read-mail deletion |
| | 4 | `PetitClaimEvents` | Traverses red-dot event tabs and 7-day tea check-in; strictly skips purchase / top-up / redirect / unlock / exchange / gacha |
| | 5 | `PetitClaimFootprints` | Automatically locates and claims permanent & daily Loomi Footprints rewards |
| | 6 | `PetitClaimEncyclopedia` | Scans gift badges and claims completed Encyclopedia rewards |
| | 7 | `PetitClaimBazaarDaily` | Claims Galactic Bazaar daily panel rewards |
| | 8 | `PetitRedeemCodes` | Redeems 11 built-in open-beta codes plus custom codes with summary report |
| | 9 | `PetitNpcChat` | 17 resident presets, 8 round tiers (`1`–`150` or `infinite` manual stop), and reacquire wait |
| **Fishing & Pickup** (`periodic`) | 10 | `PetitFixedFishing` | Spot auto-fishing with 4 cast strategies, quality filter, background-subtracted reeling, radiant screenshot, and auto-eat |
| | 11 | `PetitCoastalFishing` | Multi-illuminant coastal patrol fishing with 4 cast strategies, 3-tier sprint, two-tier unstuck, and rod-kept-equipped cast flow |
| | 12 | `PetitRiverFishing` | Inland river patrol fishing with 4 cast strategies and radiant screenshots |
| | 13 | `PetitInlandLakeFishing` | Dedicated inland pond route fishing with 7 road material classifiers, bobber-splash confirmation, bounded return-to-road, and 4 cast strategies |
| | 14 | `PetitBazaarBridgeFishing` | H-shaped 4-corner arch bridge patrol with 4 cast strategies and optional player avoidance |
| | 15 | `PetitCoastalPickup` | Dual-lane anti-wade beach pickup for shells & coral, snowball block, tongs chaining, cached-map calibration, and two-tier unstuck |
| **Mapping & Gathering** (`mapping`) | 16 | `PetitIslandMapInit` | Max-zoom flat tile stitching and terrain fusion (auto 2-finger pinch on Shizuku/Root; manual pinch prompt on Accessibility) |
| | 17 | `PetitIslandMapUpdate` | Rigid alignment resampled into previous panorama frame while 100% preserving `user_overrides.json` |
| | 18 | `PetitPlanetBlueprintBuild` | **Experimental / Read-Only Planning Preview**: pack management, 3-way diff, KEEP zone checks, and zero-touch `dry_run` preview (live builds blocked by calibration gate) |
| **Exploration Assist** (`assist`) | 19 | `PetitExplorationAssist` | 11-level priority concurrent scheduler with mutual exclusion and cooldown guards |
| | 20 | `PetitAutoCooking` | Keycap-free cooking animation skip, blue-slot allow, and reward dismissal |
| | 21 | `PetitAutoPickup` | Interact capsule detection + local text gating, snowball block, and allow/block lists |
| | 22 | `PetitAutoBugCatch` | Detects bug prompt and performs 0.42s hold-and-release capture |
| | 23 | `PetitAutoTongs` | Detects clamming tongs prompt and performs 0.42s hold-and-release capture |
| | 24 | `PetitAutoRhythm` | 30 FPS tuned rhythm challenge listener and 3-key replay |
| | 25 | `PetitAutoReel` | Monitors bite after manual cast and runs pulse reel control |
| | 26 | `PetitAutoEat` | Dual-track zero-stamina & low-stamina detection with overeat cancel guard |
| | 27 | `PetitAutoDialogue` | Advances dialogue bubbles and pauses by default on branching choices |
| | 28 | `PetitAutoNavigate` | 3D bullseye beacon tracking, adaptive pitch polarity, auto-navigate-to-coast, and stall flank bypass |
| | 29 | `PetitAutoWoodcutting` | White-line road woodcutting (5 species modes), also compatible with island panorama cache & zone overrides |
| **Developer** (`developer`) | 30 | `PetitInspectUI` | Offline diagnostic snapshot and text recognition dump saved locally to `debug/inspect/` |

</details>

<details>
<summary>Compare the 3 execution backends</summary>

See the [Backend Setup Guide](docs/en/user/setup-backends.md) for step-by-step instructions and Android 14–16 permissions.

| Backend | Root / PC Required | Background Virtual Display & Migration | Multi-Touch Patrol | Fishing Red-Line Pulse | Recommendation |
| :--- | :--- | :---: | :--- | :--- | :--- |
| **Shizuku (Recommended)** | Wireless Debugging only (PC-free on Android 11+) | Yes (`720P` / `1080P` + primary migration) | Concurrent multi-touch (stick + camera + action) | Precise `45ms` hold / `115ms` release | Best overall; supports screen-off / background runs |
| **Root** | Root authorization | Yes (`720P` / `1080P` + primary migration) | Concurrent multi-touch (stick + camera + action) | Precise `45ms` hold / `115ms` release | No wireless debugging pairing on rooted devices |
| **Accessibility + MediaProjection** | Neither Root nor Shizuku | Foreground only | Fallback segmented single-touch movement | Conservative `85ms` / `195ms` fallback | Zero-privilege quick try; prevents gesture queue buildup |

</details>

<details>
<summary>Resource Packs, Local MCP & BYOK AI Summary</summary>

- **3-Layer Resource Resolution**: User override layer (`<piRoot>/overrides/`, preserved across APK upgrades and hot-imports) > hot-imported resource pack via Android SAF (with path traversal validation) > APK bundled pack (including 720P and 1080P dual-resolution layers). See [Architecture & Module Overview](docs/en/dev/architecture.md) for full directory layout and engineering internals, and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for third-party asset manifests and checksums.
- **Local MCP Server (Off by Default, 62 Tools + 6 Resources)**: Pure local Streamable HTTP bridge listening on `127.0.0.1:18421` by default (optional LAN opt-in), rejecting `Origin` headers, enforcing a `Host` allowlist, and authenticating with a 256-bit Bearer token. Tiers: `READ_ONLY` (19 tools, default on), `CONFIG_WRITE` (19 tools, default off), and `VIRTUAL_DISPLAY_CONTROL` (24 tools, default off, forbids unattended touches on primary display). Exposes `petitmeow://status`, `tasks`, `anchors`, `templates`, `manual`, and `blueprints/active` alongside the stdlib Python stdio proxy [scripts/mcp/petitmeow_mcp_proxy.py](scripts/mcp/petitmeow_mcp_proxy.py). See [MCP Server Guide](docs/en/user/mcp-guide.md).
- **Independent BYOK AI Assistant (Off by Default)**: Uses your own OpenAI-compatible endpoint and API key (encrypted via AndroidKeyStore and excluded from cloud backup/device transfer), pauses sensitive mutating/control tools for manual approval, scrubs logs, masks the bottom-right UID on images, and hard-blocks CAPTCHA, payment, and logout actions.

</details>

## Disclaimer & Safety

- **Independent Open-Source Project**: PetitMeow is independently maintained, forked from [Aliothmoon/MaaFwApp](https://github.com/Aliothmoon/MaaFwApp), and references public algorithms and templates from [architect9331/MaaPetit](https://github.com/architect9331/MaaPetit) and [mywen35-beep/XXB](https://github.com/mywen35-beep/XXB), with no affiliation or partnership with those authors or the game publisher.
- **Pure Vision & Touch Only**: Operates strictly via Android screen-capture and simulated touch interfaces—never reads, injects, or modifies game process memory or network packets.
- **Default-Off Telemetry & Privacy**: Automatic update checks on startup are disabled by default. Both the master telemetry toggle and the secondary screenshot toggle are strictly off by default with separate consent dialogs; the master toggle uploads zero screenshots, and the secondary toggle manages a local 6-category UID-masked diagnostic capture pack with transparent counts, export, and clear controls. MCP tokens and BYOK API keys are excluded from cloud backup and device transfers.
- **Free & Anti-Resale**: PetitMeow is permanently free and open source with no paid groups or software license keys. Official free builds are distributed via [GitHub Releases](https://github.com/huanxin886/PetitMeow/releases) (with an optional [MirrorChyan](https://mirrorchyan.com/en/projects?rid=PetitMeow) mirror). If you paid a third party for this app, request a refund and report the listing.
- **Use at Your Own Risk**: Intended for learning and personal convenience; please evaluate account and device risks responsibly. *Petit Planet* trademarks and game assets belong to their respective owners.

## Documentation

- User Guides: [Complete User Manual](docs/en/user/manual.md) · [Backend Setup Guide](docs/en/user/setup-backends.md) · [Live Calibration Guide](docs/en/user/calibration-guide.md) · [Local MCP Server Guide](docs/en/user/mcp-guide.md)
- Developer Reference: [Build Guide](BUILDING.en.md) · [Architecture & Module Overview](docs/en/dev/architecture.md) · [CI / CD Workflows](docs/en/dev/ci-workflows.md) · [Mobile Asset & Navigation Index](docs/en/dev/mobile-asset-and-nav-index.md) · [Documentation Index](docs/README.md)

## Community & Contributing

- **Official Community QQ Group**: `152598498` (general discussion, Q&A, and tips; free and open)
- **Official Developer QQ Group**: `1139544355` (contributors, PRs, and device samples; GitHub verification required to join)
- **Issues & PRs**: Open a [GitHub Issue](https://github.com/huanxin886/PetitMeow/issues) (please mask your bottom-right UID and redact sensitive account info before uploading screenshots). See [BUILDING.en.md](BUILDING.en.md) for local build and test instructions.

---

## Acknowledgements

- [Aliothmoon/MaaFwApp](https://github.com/Aliothmoon/MaaFwApp) (`AGPL-3.0-only`): Android host client foundation.
- [architect9331/MaaPetit](https://github.com/architect9331/MaaPetit) (`AGPL-3.0-only`): Core vision algorithm references, keyless templates, and open-beta gift code list.
- [mywen35-beep/XXB](https://github.com/mywen35-beep/XXB) (`GPL-3.0-only`): Fishing bite icon (`bite_icon.png`) and red-line tension anti-snap detection ideas.
- [MaaXYZ/MaaFramework](https://github.com/MaaXYZ/MaaFramework) (`LGPL-3.0-only`): Cross-platform image recognition and automation runtime.
- [MaaXYZ/MaaCommonAssets](https://github.com/MaaXYZ/MaaCommonAssets) (`MIT`) / [PaddlePaddle/PaddleOCR](https://github.com/PaddlePaddle/PaddleOCR) (`Apache-2.0`): Offline text recognition assets and dictionary.
- [RikkaApps/Shizuku](https://github.com/RikkaApps/Shizuku): Rootless ADB privilege runtime.
- [getsentry/sentry-java](https://github.com/getsentry/sentry-java) (`sentry-android-core`, `MIT`): Default-off opt-in anonymous crash and scrubbed failure diagnostics SDK.

### Contributors (PetitMeow & Upstream)

<!-- CONTRIBUTORS:START -->
> Auto-synced from both repositories by [`scripts/sync_contributors.py`](scripts/sync_contributors.py) (bots excluded). See [CONTRIBUTORS.md](CONTRIBUTORS.md) for the full breakdown tables.
>
> **74** contributors total (**2** PetitMeow · **74** Upstream · **2** Both) · Updated: `2026-12-23T12:49:16Z`

<table>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/huanxin886" title="huanxin886 (1126 commits)"><img src="https://avatars.githubusercontent.com/u/318361438?v=4&amp;s=128" width="64" height="64" alt="huanxin886" style="border-radius: 50%;" /><br /><sub><b>huanxin886</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/MirrorChyanDesu" title="MirrorChyanDesu (2 commits)"><img src="https://avatars.githubusercontent.com/u/277286474?v=4&amp;s=128" width="64" height="64" alt="MirrorChyanDesu" style="border-radius: 50%;" /><br /><sub><b>MirrorChyanDesu</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/architect9331" title="architect9331 (404 commits)"><img src="https://avatars.githubusercontent.com/u/139700833?v=4&amp;s=128" width="64" height="64" alt="architect9331" style="border-radius: 50%;" /><br /><sub><b>architect9331</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/XiYue-FireFly" title="XiYue-FireFly (107 commits)"><img src="https://avatars.githubusercontent.com/u/190439337?v=4&amp;s=128" width="64" height="64" alt="XiYue-FireFly" style="border-radius: 50%;" /><br /><sub><b>XiYue-FireFly</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/CsuCook1e" title="CsuCook1e (103 commits)"><img src="https://avatars.githubusercontent.com/u/54241665?v=4&amp;s=128" width="64" height="64" alt="CsuCook1e" style="border-radius: 50%;" /><br /><sub><b>CsuCook1e</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/CoffeeRong" title="CoffeeRong (102 commits)"><img src="https://avatars.githubusercontent.com/u/45674719?v=4&amp;s=128" width="64" height="64" alt="CoffeeRong" style="border-radius: 50%;" /><br /><sub><b>CoffeeRong</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Kimor4h" title="Kimor4h (89 commits)"><img src="https://avatars.githubusercontent.com/u/151509587?v=4&amp;s=128" width="64" height="64" alt="Kimor4h" style="border-radius: 50%;" /><br /><sub><b>Kimor4h</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/ShengFelixL" title="ShengFelixL (58 commits)"><img src="https://avatars.githubusercontent.com/u/127023283?v=4&amp;s=128" width="64" height="64" alt="ShengFelixL" style="border-radius: 50%;" /><br /><sub><b>ShengFelixL</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/asd285924" title="asd285924 (55 commits)"><img src="https://avatars.githubusercontent.com/u/74653946?v=4&amp;s=128" width="64" height="64" alt="asd285924" style="border-radius: 50%;" /><br /><sub><b>asd285924</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/yayoinoyume" title="yayoinoyume (29 commits)"><img src="https://avatars.githubusercontent.com/u/111715843?v=4&amp;s=128" width="64" height="64" alt="yayoinoyume" style="border-radius: 50%;" /><br /><sub><b>yayoinoyume</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/sssxks" title="sssxks (26 commits)"><img src="https://avatars.githubusercontent.com/u/30371455?v=4&amp;s=128" width="64" height="64" alt="sssxks" style="border-radius: 50%;" /><br /><sub><b>sssxks</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/fisHarly0" title="fisHarly0 (19 commits)"><img src="https://avatars.githubusercontent.com/u/188205924?v=4&amp;s=128" width="64" height="64" alt="fisHarly0" style="border-radius: 50%;" /><br /><sub><b>fisHarly0</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/6078HITHEDAY" title="6078HITHEDAY (13 commits)"><img src="https://avatars.githubusercontent.com/u/87463573?v=4&amp;s=128" width="64" height="64" alt="6078HITHEDAY" style="border-radius: 50%;" /><br /><sub><b>6078HITHEDAY</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/SPSn-lgtm" title="SPSn-lgtm (13 commits)"><img src="https://avatars.githubusercontent.com/u/204900167?v=4&amp;s=128" width="64" height="64" alt="SPSn-lgtm" style="border-radius: 50%;" /><br /><sub><b>SPSn-lgtm</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/kyl126" title="kyl126 (12 commits)"><img src="https://avatars.githubusercontent.com/u/183383893?v=4&amp;s=128" width="64" height="64" alt="kyl126" style="border-radius: 50%;" /><br /><sub><b>kyl126</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Tastror" title="Tastror (12 commits)"><img src="https://avatars.githubusercontent.com/u/74226084?v=4&amp;s=128" width="64" height="64" alt="Tastror" style="border-radius: 50%;" /><br /><sub><b>Tastror</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Yue-huo" title="Yue-huo (12 commits)"><img src="https://avatars.githubusercontent.com/u/283314968?v=4&amp;s=128" width="64" height="64" alt="Yue-huo" style="border-radius: 50%;" /><br /><sub><b>Yue-huo</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/elcamxrazor" title="elcamxrazor (11 commits)"><img src="https://avatars.githubusercontent.com/u/123707939?v=4&amp;s=128" width="64" height="64" alt="elcamxrazor" style="border-radius: 50%;" /><br /><sub><b>elcamxrazor</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/orikami048" title="orikami048 (11 commits)"><img src="https://avatars.githubusercontent.com/u/334114640?v=4&amp;s=128" width="64" height="64" alt="orikami048" style="border-radius: 50%;" /><br /><sub><b>orikami048</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/R-umia" title="R-umia (10 commits)"><img src="https://avatars.githubusercontent.com/u/13710148?v=4&amp;s=128" width="64" height="64" alt="R-umia" style="border-radius: 50%;" /><br /><sub><b>R-umia</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/rickytheoldtree" title="rickytheoldtree (9 commits)"><img src="https://avatars.githubusercontent.com/u/94957102?v=4&amp;s=128" width="64" height="64" alt="rickytheoldtree" style="border-radius: 50%;" /><br /><sub><b>rickytheoldtree</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/Daydreamer114" title="Daydreamer114 (8 commits)"><img src="https://avatars.githubusercontent.com/u/74444214?v=4&amp;s=128" width="64" height="64" alt="Daydreamer114" style="border-radius: 50%;" /><br /><sub><b>Daydreamer114</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/LoTwT" title="LoTwT (8 commits)"><img src="https://avatars.githubusercontent.com/u/50254496?v=4&amp;s=128" width="64" height="64" alt="LoTwT" style="border-radius: 50%;" /><br /><sub><b>LoTwT</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/sdpd2333" title="sdpd2333 (8 commits)"><img src="https://avatars.githubusercontent.com/u/83894472?v=4&amp;s=128" width="64" height="64" alt="sdpd2333" style="border-radius: 50%;" /><br /><sub><b>sdpd2333</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/zoumkfl" title="zoumkfl (8 commits)"><img src="https://avatars.githubusercontent.com/u/199773866?v=4&amp;s=128" width="64" height="64" alt="zoumkfl" style="border-radius: 50%;" /><br /><sub><b>zoumkfl</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Fire1nRain" title="Fire1nRain (7 commits)"><img src="https://avatars.githubusercontent.com/u/10319645?v=4&amp;s=128" width="64" height="64" alt="Fire1nRain" style="border-radius: 50%;" /><br /><sub><b>Fire1nRain</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/MuLin4396" title="MuLin4396 (7 commits)"><img src="https://avatars.githubusercontent.com/u/137163268?v=4&amp;s=128" width="64" height="64" alt="MuLin4396" style="border-radius: 50%;" /><br /><sub><b>MuLin4396</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Dmao233" title="Dmao233 (6 commits)"><img src="https://avatars.githubusercontent.com/u/164994318?v=4&amp;s=128" width="64" height="64" alt="Dmao233" style="border-radius: 50%;" /><br /><sub><b>Dmao233</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/doanbactam" title="doanbactam (5 commits)"><img src="https://avatars.githubusercontent.com/u/24356000?v=4&amp;s=128" width="64" height="64" alt="doanbactam" style="border-radius: 50%;" /><br /><sub><b>doanbactam</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Fisnetia" title="Fisnetia (5 commits)"><img src="https://avatars.githubusercontent.com/u/52440333?v=4&amp;s=128" width="64" height="64" alt="Fisnetia" style="border-radius: 50%;" /><br /><sub><b>Fisnetia</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Fortypercents" title="Fortypercents (5 commits)"><img src="https://avatars.githubusercontent.com/u/108000315?v=4&amp;s=128" width="64" height="64" alt="Fortypercents" style="border-radius: 50%;" /><br /><sub><b>Fortypercents</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/warabin55" title="warabin55 (5 commits)"><img src="https://avatars.githubusercontent.com/u/20001255?v=4&amp;s=128" width="64" height="64" alt="warabin55" style="border-radius: 50%;" /><br /><sub><b>warabin55</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/yiboTvT" title="yiboTvT (5 commits)"><img src="https://avatars.githubusercontent.com/u/149085063?v=4&amp;s=128" width="64" height="64" alt="yiboTvT" style="border-radius: 50%;" /><br /><sub><b>yiboTvT</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/citiao1" title="citiao1 (4 commits)"><img src="https://avatars.githubusercontent.com/u/76021171?v=4&amp;s=128" width="64" height="64" alt="citiao1" style="border-radius: 50%;" /><br /><sub><b>citiao1</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/thxnhhxy" title="thxnhhxy (4 commits)"><img src="https://avatars.githubusercontent.com/u/191706580?v=4&amp;s=128" width="64" height="64" alt="thxnhhxy" style="border-radius: 50%;" /><br /><sub><b>thxnhhxy</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/Xyend4y" title="Xyend4y (4 commits)"><img src="https://avatars.githubusercontent.com/u/119501625?v=4&amp;s=128" width="64" height="64" alt="Xyend4y" style="border-radius: 50%;" /><br /><sub><b>Xyend4y</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/cb8010d6" title="cb8010d6 (3 commits)"><img src="https://avatars.githubusercontent.com/u/53855466?v=4&amp;s=128" width="64" height="64" alt="cb8010d6" style="border-radius: 50%;" /><br /><sub><b>cb8010d6</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/KojikaBB" title="KojikaBB (3 commits)"><img src="https://avatars.githubusercontent.com/u/98436829?v=4&amp;s=128" width="64" height="64" alt="KojikaBB" style="border-radius: 50%;" /><br /><sub><b>KojikaBB</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Tortes" title="Tortes (3 commits)"><img src="https://avatars.githubusercontent.com/u/23111595?v=4&amp;s=128" width="64" height="64" alt="Tortes" style="border-radius: 50%;" /><br /><sub><b>Tortes</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/TrixieMaaBot" title="TrixieMaaBot (3 commits)"><img src="https://avatars.githubusercontent.com/u/371541252?v=4&amp;s=128" width="64" height="64" alt="TrixieMaaBot" style="border-radius: 50%;" /><br /><sub><b>TrixieMaaBot</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Yuncan050115" title="Yuncan050115 (3 commits)"><img src="https://avatars.githubusercontent.com/u/64594860?v=4&amp;s=128" width="64" height="64" alt="Yuncan050115" style="border-radius: 50%;" /><br /><sub><b>Yuncan050115</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/ByteColtX" title="ByteColtX (2 commits)"><img src="https://avatars.githubusercontent.com/u/24908800?v=4&amp;s=128" width="64" height="64" alt="ByteColtX" style="border-radius: 50%;" /><br /><sub><b>ByteColtX</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/drnarika" title="drnarika (2 commits)"><img src="https://avatars.githubusercontent.com/u/38784494?v=4&amp;s=128" width="64" height="64" alt="drnarika" style="border-radius: 50%;" /><br /><sub><b>drnarika</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/FH0328" title="FH0328 (2 commits)"><img src="https://avatars.githubusercontent.com/u/194080845?v=4&amp;s=128" width="64" height="64" alt="FH0328" style="border-radius: 50%;" /><br /><sub><b>FH0328</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/gujiaming0813" title="gujiaming0813 (2 commits)"><img src="https://avatars.githubusercontent.com/u/48669030?v=4&amp;s=128" width="64" height="64" alt="gujiaming0813" style="border-radius: 50%;" /><br /><sub><b>gujiaming0813</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Rhenus-Re" title="Rhenus-Re (2 commits)"><img src="https://avatars.githubusercontent.com/u/63099121?v=4&amp;s=128" width="64" height="64" alt="Rhenus-Re" style="border-radius: 50%;" /><br /><sub><b>Rhenus-Re</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/sah0716" title="sah0716 (2 commits)"><img src="https://avatars.githubusercontent.com/u/50413451?v=4&amp;s=128" width="64" height="64" alt="sah0716" style="border-radius: 50%;" /><br /><sub><b>sah0716</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/temple-dian" title="temple-dian (2 commits)"><img src="https://avatars.githubusercontent.com/u/189944420?v=4&amp;s=128" width="64" height="64" alt="temple-dian" style="border-radius: 50%;" /><br /><sub><b>temple-dian</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/xuejiehsuej" title="xuejiehsuej (2 commits)"><img src="https://avatars.githubusercontent.com/u/143425743?v=4&amp;s=128" width="64" height="64" alt="xuejiehsuej" style="border-radius: 50%;" /><br /><sub><b>xuejiehsuej</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/Yumek077" title="Yumek077 (2 commits)"><img src="https://avatars.githubusercontent.com/u/160375776?v=4&amp;s=128" width="64" height="64" alt="Yumek077" style="border-radius: 50%;" /><br /><sub><b>Yumek077</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/213LD" title="213LD (1 commit)"><img src="https://avatars.githubusercontent.com/u/59762281?v=4&amp;s=128" width="64" height="64" alt="213LD" style="border-radius: 50%;" /><br /><sub><b>213LD</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/azureghost" title="azureghost (1 commit)"><img src="https://avatars.githubusercontent.com/u/30318484?v=4&amp;s=128" width="64" height="64" alt="azureghost" style="border-radius: 50%;" /><br /><sub><b>azureghost</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/baiyunc30" title="baiyunc30 (1 commit)"><img src="https://avatars.githubusercontent.com/u/145310922?v=4&amp;s=128" width="64" height="64" alt="baiyunc30" style="border-radius: 50%;" /><br /><sub><b>baiyunc30</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/CuteLeaf" title="CuteLeaf (1 commit)"><img src="https://avatars.githubusercontent.com/u/43440669?v=4&amp;s=128" width="64" height="64" alt="CuteLeaf" style="border-radius: 50%;" /><br /><sub><b>CuteLeaf</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/GuMaoDDA" title="GuMaoDDA (1 commit)"><img src="https://avatars.githubusercontent.com/u/194652405?v=4&amp;s=128" width="64" height="64" alt="GuMaoDDA" style="border-radius: 50%;" /><br /><sub><b>GuMaoDDA</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/IzonIcy" title="IzonIcy (1 commit)"><img src="https://avatars.githubusercontent.com/u/182447816?v=4&amp;s=128" width="64" height="64" alt="IzonIcy" style="border-radius: 50%;" /><br /><sub><b>IzonIcy</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/KatoMashiro" title="KatoMashiro (1 commit)"><img src="https://avatars.githubusercontent.com/u/181577653?v=4&amp;s=128" width="64" height="64" alt="KatoMashiro" style="border-radius: 50%;" /><br /><sub><b>KatoMashiro</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/kongxia114" title="kongxia114 (1 commit)"><img src="https://avatars.githubusercontent.com/u/102587532?v=4&amp;s=128" width="64" height="64" alt="kongxia114" style="border-radius: 50%;" /><br /><sub><b>kongxia114</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/ksksmsn" title="ksksmsn (1 commit)"><img src="https://avatars.githubusercontent.com/u/89383045?v=4&amp;s=128" width="64" height="64" alt="ksksmsn" style="border-radius: 50%;" /><br /><sub><b>ksksmsn</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/KwoskySu" title="KwoskySu (1 commit)"><img src="https://avatars.githubusercontent.com/u/159249069?v=4&amp;s=128" width="64" height="64" alt="KwoskySu" style="border-radius: 50%;" /><br /><sub><b>KwoskySu</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/KyotoBai" title="KyotoBai (1 commit)"><img src="https://avatars.githubusercontent.com/u/56709124?v=4&amp;s=128" width="64" height="64" alt="KyotoBai" style="border-radius: 50%;" /><br /><sub><b>KyotoBai</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/liangchara" title="liangchara (1 commit)"><img src="https://avatars.githubusercontent.com/u/369040925?v=4&amp;s=128" width="64" height="64" alt="liangchara" style="border-radius: 50%;" /><br /><sub><b>liangchara</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Messenger001" title="Messenger001 (1 commit)"><img src="https://avatars.githubusercontent.com/u/103085969?v=4&amp;s=128" width="64" height="64" alt="Messenger001" style="border-radius: 50%;" /><br /><sub><b>Messenger001</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/ninhua" title="ninhua (1 commit)"><img src="https://avatars.githubusercontent.com/u/87905129?v=4&amp;s=128" width="64" height="64" alt="ninhua" style="border-radius: 50%;" /><br /><sub><b>ninhua</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/scarletkc" title="scarletkc (1 commit)"><img src="https://avatars.githubusercontent.com/u/50803289?v=4&amp;s=128" width="64" height="64" alt="scarletkc" style="border-radius: 50%;" /><br /><sub><b>scarletkc</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Sonder9999" title="Sonder9999 (1 commit)"><img src="https://avatars.githubusercontent.com/u/134832350?v=4&amp;s=128" width="64" height="64" alt="Sonder9999" style="border-radius: 50%;" /><br /><sub><b>Sonder9999</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/SunGang-pine" title="SunGang-pine (1 commit)"><img src="https://avatars.githubusercontent.com/u/71001425?v=4&amp;s=128" width="64" height="64" alt="SunGang-pine" style="border-radius: 50%;" /><br /><sub><b>SunGang-pine</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/XUANCAIYajiji" title="XUANCAIYajiji (1 commit)"><img src="https://avatars.githubusercontent.com/u/275796239?v=4&amp;s=128" width="64" height="64" alt="XUANCAIYajiji" style="border-radius: 50%;" /><br /><sub><b>XUANCAIYajiji</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/YbwElysia" title="YbwElysia (1 commit)"><img src="https://avatars.githubusercontent.com/u/162689705?v=4&amp;s=128" width="64" height="64" alt="YbwElysia" style="border-radius: 50%;" /><br /><sub><b>YbwElysia</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/yuyi2003" title="yuyi2003 (1 commit)"><img src="https://avatars.githubusercontent.com/u/111360938?v=4&amp;s=128" width="64" height="64" alt="yuyi2003" style="border-radius: 50%;" /><br /><sub><b>yuyi2003</b></sub></a></td>
  </tr>
  <tr>
    <td align="center" valign="top" width="110"><a href="https://github.com/yypsybs" title="yypsybs (1 commit)"><img src="https://avatars.githubusercontent.com/u/16793175?v=4&amp;s=128" width="64" height="64" alt="yypsybs" style="border-radius: 50%;" /><br /><sub><b>yypsybs</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/Zero-AIRI" title="Zero-AIRI (1 commit)"><img src="https://avatars.githubusercontent.com/u/186377311?v=4&amp;s=128" width="64" height="64" alt="Zero-AIRI" style="border-radius: 50%;" /><br /><sub><b>Zero-AIRI</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/zongziren" title="zongziren (1 commit)"><img src="https://avatars.githubusercontent.com/u/60023310?v=4&amp;s=128" width="64" height="64" alt="zongziren" style="border-radius: 50%;" /><br /><sub><b>zongziren</b></sub></a></td>
    <td align="center" valign="top" width="110"><a href="https://github.com/zwc1783355231" title="zwc1783355231 (1 commit)"><img src="https://avatars.githubusercontent.com/u/76057282?v=4&amp;s=128" width="64" height="64" alt="zwc1783355231" style="border-radius: 50%;" /><br /><sub><b>zwc1783355231</b></sub></a></td>
  </tr>
</table>

- **PetitMeow ([`huanxin886/PetitMeow`](https://github.com/huanxin886/PetitMeow))**: [huanxin886](https://github.com/huanxin886) (`1106+20`) · [MirrorChyanDesu](https://github.com/MirrorChyanDesu) (`1+1`)
- **Upstream ([`architect9331/MaaPetit`](https://github.com/architect9331/MaaPetit))**: [architect9331](https://github.com/architect9331) (`404`) · [XiYue-FireFly](https://github.com/XiYue-FireFly) (`107`) · [CsuCook1e](https://github.com/CsuCook1e) (`103`) · [CoffeeRong](https://github.com/CoffeeRong) (`102`) · [Kimor4h](https://github.com/Kimor4h) (`89`) · [ShengFelixL](https://github.com/ShengFelixL) (`58`) · [asd285924](https://github.com/asd285924) (`55`) · [yayoinoyume](https://github.com/yayoinoyume) (`29`) · [sssxks](https://github.com/sssxks) (`26`) · [fisHarly0](https://github.com/fisHarly0) (`19`) · [6078HITHEDAY](https://github.com/6078HITHEDAY) (`13`) · [SPSn-lgtm](https://github.com/SPSn-lgtm) (`13`) · [kyl126](https://github.com/kyl126) (`12`) · [Tastror](https://github.com/Tastror) (`12`) · [Yue-huo](https://github.com/Yue-huo) (`12`) · [elcamxrazor](https://github.com/elcamxrazor) (`11`) · [orikami048](https://github.com/orikami048) (`11`) · [R-umia](https://github.com/R-umia) (`10`) · [rickytheoldtree](https://github.com/rickytheoldtree) (`9`) · [Daydreamer114](https://github.com/Daydreamer114) (`8`) · [LoTwT](https://github.com/LoTwT) (`8`) · [sdpd2333](https://github.com/sdpd2333) (`8`) · [zoumkfl](https://github.com/zoumkfl) (`8`) · [Fire1nRain](https://github.com/Fire1nRain) (`7`) · [MuLin4396](https://github.com/MuLin4396) (`7`) · [Dmao233](https://github.com/Dmao233) (`6`) · [doanbactam](https://github.com/doanbactam) (`5`) · [Fisnetia](https://github.com/Fisnetia) (`5`) · [Fortypercents](https://github.com/Fortypercents) (`5`) · [warabin55](https://github.com/warabin55) (`5`) · [yiboTvT](https://github.com/yiboTvT) (`5`) · [citiao1](https://github.com/citiao1) (`4`) · [thxnhhxy](https://github.com/thxnhhxy) (`4`) · [Xyend4y](https://github.com/Xyend4y) (`4`) · [cb8010d6](https://github.com/cb8010d6) (`3`) · [KojikaBB](https://github.com/KojikaBB) (`3`) · [Tortes](https://github.com/Tortes) (`3`) · [TrixieMaaBot](https://github.com/TrixieMaaBot) (`3`) · [Yuncan050115](https://github.com/Yuncan050115) (`3`) · [ByteColtX](https://github.com/ByteColtX) (`2`) · [drnarika](https://github.com/drnarika) (`2`) · [FH0328](https://github.com/FH0328) (`2`) · [gujiaming0813](https://github.com/gujiaming0813) (`2`) · [Rhenus-Re](https://github.com/Rhenus-Re) (`2`) · [sah0716](https://github.com/sah0716) (`2`) · [temple-dian](https://github.com/temple-dian) (`2`) · [xuejiehsuej](https://github.com/xuejiehsuej) (`2`) · [Yumek077](https://github.com/Yumek077) (`2`) · [213LD](https://github.com/213LD) (`1`) · [azureghost](https://github.com/azureghost) (`1`) · [baiyunc30](https://github.com/baiyunc30) (`1`) · [CuteLeaf](https://github.com/CuteLeaf) (`1`) · [GuMaoDDA](https://github.com/GuMaoDDA) (`1`) · [IzonIcy](https://github.com/IzonIcy) (`1`) · [KatoMashiro](https://github.com/KatoMashiro) (`1`) · [kongxia114](https://github.com/kongxia114) (`1`) · [ksksmsn](https://github.com/ksksmsn) (`1`) · [KwoskySu](https://github.com/KwoskySu) (`1`) · [KyotoBai](https://github.com/KyotoBai) (`1`) · [liangchara](https://github.com/liangchara) (`1`) · [Messenger001](https://github.com/Messenger001) (`1`) · [ninhua](https://github.com/ninhua) (`1`) · [scarletkc](https://github.com/scarletkc) (`1`) · [Sonder9999](https://github.com/Sonder9999) (`1`) · [SunGang-pine](https://github.com/SunGang-pine) (`1`) · [XUANCAIYajiji](https://github.com/XUANCAIYajiji) (`1`) · [YbwElysia](https://github.com/YbwElysia) (`1`) · [yuyi2003](https://github.com/yuyi2003) (`1`) · [yypsybs](https://github.com/yypsybs) (`1`) · [Zero-AIRI](https://github.com/Zero-AIRI) (`1`) · [zongziren](https://github.com/zongziren) (`1`) · [zwc1783355231](https://github.com/zwc1783355231) (`1`)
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
