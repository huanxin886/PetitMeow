# PetitMeow User Manual

[简体中文](../../zh/user/manual.md) · **English** | [Home](../../../README.en.md) · [Changelog](../../../CHANGELOG.en.md) · [Build Guide](../../../BUILDING.en.md)

Welcome to PetitMeow! This is an offline, open-source Android automation client and resource pack for *Petit Planet* (《星布谷地》), built on MaaFramework `v5.16.1` and Project Interface V2. It ships with **30 tasks** (**6 groups**), **8 one-tap presets**, and **184 configurable options**, supporting global Official / Bilibili / Global / Custom package selection plus Shizuku, Root, and Accessibility + MediaProjection backends.

> PetitMeow is an independent open-source project. It interacts strictly through screen capture and simulated touch input—it never reads or modifies game memory or alters game files. Third-party automation tools may still conflict with a game's terms of service; please evaluate any risks before use.

## Contents

- [Quick Start](#quick-start)
  - [Hardware Configuration Tiers & Device Check](#hardware-configuration-tiers--device-check)
- [Main Interface & Task Queue](#main-interface--task-queue)
- [Backends & Virtual Display](#backends--virtual-display)
- [Daily Claims & Rewards](#daily-claims--rewards)
- [Auto-Fishing & Coastal Pickup](#auto-fishing--coastal-pickup)
- [3D Beacon Navigation](#3d-beacon-navigation)
- [Resident Exploration Assist](#resident-exploration-assist)
- [Resource Packs & Live Calibration](#resource-packs--live-calibration)
- [Local MCP Server & BYOK AI Assistant](#local-mcp-server--byok-ai-assistant)
- [Safety Guards & Privacy Settings](#safety-guards--privacy-settings)
- [Updates, Logs & Diagnostics](#updates-logs--diagnostics)
- [FAQ](#faq)

---

## Quick Start

### System Requirements

- **OS**: Android 9 or higher (`minSdk 28`, `targetSdk 36`, application ID `io.github.huanxin886.petitmeow`). Background virtual display requires **Android 10+** with Shizuku or Root.
- **CPU Architecture**: Prebuilt CI packages default to `arm64-v8a` with `x86_64` support, bundling the 16 KB (`0x4000`) aligned native agent `libpetit_agent.so`.
- **Game Client**: Switch globally via **`Game_ClientServer`** among **Official (`com.miHoYo.Planet`, default) / Bilibili (`com.miHoYo.Planet.bilibili`) / Global (`com.HoYoverse.Planet`) / Custom (`Game_CustomPackage`)**, automatically synced across launch/stop, island map, and blueprint tasks (per-task override still supported; bundled OCR and templates target the Simplified Chinese UI).
- **Recommended Display Settings**:
  - Use the **`1280×720` (16:9 landscape, 240 DPI)** or **`1920×1080` (280 DPI) background virtual display** (ships dual 720P + 1080P resource layers), with dynamic migration between primary foreground display and virtual display.
  - Inside the game, open **Phone → Settings → Graphics (`画面`)** and set **`UI缩进` (UI Inset) to `0.0`**. Disable third-party color filters or heavy eye-care overlays that distort water/hue matching.

### Hardware Configuration Tiers & Device Check

PetitMeow includes a live 4-tier hardware and runtime evaluator following the strict precedence **`Unusable > May Have Issues > Best Performance > Recommended`**, combining ***Petit Planet*'s official Android specifications** with **PetitMeow's background virtual display + local multi-model vision workload (`≤50%` CPU thread cap)**:

- **Official *Petit Planet* Android Reference**:
  - **Official Minimum**: Snapdragon 855 / Dimensity 1000 / Kirin 990+ (octa-core ARM64), `6 GB` RAM, Android 9.0 (`API 28`)+, `≥ 12 GB` reserved storage; mobile emulators are officially unsupported.
  - **Official Recommended**: Snapdragon 8 Gen 1 / Dimensity 9000 / Kirin 9010+ (flagship multi-core, typically `≥ 3.0 GHz` big cores, or `12`-thread `2.30 GHz` high-IPC designs such as Kirin 9010), `8 GB+` RAM, Android 16+, `≥ 12 GB` reserved storage (HarmonyOS compatible).
- **Real-Device Calibration Principles**:
  - **Kernel RAM Carveout**: Android's `ActivityManager.MemoryInfo.totalMem` excludes modem/GPU carveout memory (`4 GB` nominal reports ~`3.5–3.9 GiB`, `6 GB` ~`5.2–5.85 GiB`, `8 GB` ~`7.2–7.8 GiB`, `12 GB+` ~`10.8+ GiB`), so every RAM threshold below is calibrated to kernel readings.
  - **CPU Clock Probing & SELinux Safety Guardrail**: Read-only probe across `cpu0..cpu(N-1)` (`cpufreq/cpuinfo_max_freq` with `scaling_max_freq` fallback). If SELinux restricts clock reads (`≤ 0`), the evaluator **never triggers `Unusable` or `May Have Issues` startup warnings**—it only caps the maximum tier at **Recommended** and honestly displays *"OS restricted (unable to read CPU clock)"* in the check dialog.
  - **OS Version & Remaining Storage**: While referencing official Android 9 minimum / Android 16 recommended specs, OS cutoffs follow PetitMeow's virtual-display engineering readiness (`API 29+` Recommended / `API 31+` Best) so Android 12–15 flagships are never penalized. Storage thresholds measure **remaining free space after installing the game** (the game itself officially requires `≥ 12 GB` reserved separately).

| Tier | Exact Qualification Criteria | Expected Runtime Behavior | Manual Start Behavior |
| :--- | :--- | :--- | :--- |
| **Best Performance** | Zero blocking and zero warning issues, plus all flagship criteria: Android 12+ (`API ≥ 31`), 64-bit ABI (`arm64-v8a` / `x86_64` with native libs intact), **`(≥ 8 cores @ ≥ 2.8 GHz)` or `(≥ 12 threads @ ≥ 2.3 GHz)`** (accommodating high-IPC flagships like Kirin 9010/9020), kernel total RAM `≥ 9.0 GiB` (`12 GB+` nominal) & free RAM `≥ 2.5 GiB`, remaining storage `≥ 6.0 GiB` (game requires `≥ 12 GB` separately), Shizuku/Root available, and all managed vision models installed | Background `720P`/`1080P` virtual display + 5-finger native multitouch + `≥ 4`-thread parallel dual-model inference for smooth long runs | Starts silently (zero interruption) |
| **Recommended** | Zero blocking and zero warning issues, below one or more flagship cutoffs (typical range: Android 10+ calibrated with official Android 16 guidance & virtual-display readiness, `≥ 4` cores @ `≥ 2.2 GHz` or capped here when CPU clock is OS-restricted, `8 GB` nominal RAM i.e. `6.5–9.0 GiB` kernel, `≥ 1.0 GiB` free RAM, `≥ 2.0 GiB` remaining storage, Shizuku/Root available, and all models installed) | Meets official recommended RAM and mainstream clock baseline with background virtual display, native multitouch, and complete local vision recognition | Starts silently (zero interruption) |
| **May Have Issues** | No blocking hits, plus any 1 of: Android 9 (`API 28`, no virtual display), `2–3` CPU cores (1-thread serial cap), `1.6–2.2 GHz` low CPU max clock (entry-level or throttled cores), `4.5–6.5 GiB` kernel total RAM (`6 GB` class—game minimum only, prone to background eviction under virtual display + vision), `< 1.0 GiB` free RAM or system low-memory state, `0.5–2.0 GiB` remaining storage, Accessibility foreground-only mode, unavailable Shizuku/Root backend, missing vision models, unpacking resource pack, or restricted OS RAM/storage metrics | Tasks can run, but expect stutter, slower vision, foreground-only restrictions, degraded touch, or background eviction | **Pre-start warning prompt** (optional "Never prompt again") |
| **Unusable** | Any 1 blocking hit: below Android 9 (`API < 28`), 32-bit-only ABI, `x86_64` emulator missing native bridge `.so` libraries, single-core CPU, CPU max clock `< 1.6 GHz`, `< 4.5 GiB` kernel total RAM (`≤ 4 GB` class, below the game's `6 GB` minimum), `< 512 MiB` remaining storage, or corrupted/failed resource pack | Native libraries cannot load, assets fail to unpack, or OOM crashes occur rapidly on launch | **Strong pre-start warning** (still allows explicit override or "Never prompt again") |

- **Live In-App Check**: Open **Settings → Performance & Thermal Guard → Check Device Config**. The row displays a live tier badge and core/clock summary; tapping it opens a detail dialog with 8 measured hardware/environment metrics (OS API, ABI, real CPU cores & `≤50%` thread cap, CPU max clock/clusters & optional SoC model, total/free RAM, remaining storage, control backend status, managed vision model count), the official *Petit Planet* Android baseline note, detected risk notes, the full 4-tier reference criteria, and a **Re-check** button.
- **Pre-Start Risk Warning & "Never Prompt Again"**:
  - Triggered only on manual UI starts (Main App uses a centered dialog; Floating Overlay uses an in-panel scrim card so system overlays never crash with `BadTokenException`) when the device evaluates to **May Have Issues** or **Unusable**. Unattended schedules and local MCP tool calls are naturally exempt.
  - Checking **Never prompt again** and tapping **Start Anyway** persists the suppression locally only (**strictly excluded from portable backup export/import**). You can re-enable it anytime in **Check Device Config → Re-enable Warning**. Tapping **Cancel** never persists the checkbox.
- **Collapsible Columnar "Per-Model Precision"**: **Settings → Performance & Thermal Guard → Per-Model Precision** starts collapsed with a live summary (`installed/total · switchable`, auto-expanding on Settings Search jumps). Expanding shows per-model cards with responsive columnar alignment, monospace model ID tags, and active precision badges across both narrow phones and wide screens.

### First-Time Launch Steps

1. Download and install the latest `PetitMeow-<version>-arm64-v8a.apk`: get it free directly from [GitHub Releases](https://github.com/huanxin886/PetitMeow/releases) (stable, Beta, and daily/CI preview builds), or use [**MirrorChyan Fast Download**](https://mirrorchyan.com/en/projects?rid=PetitMeow) for accelerated delivery of stable and Beta tag releases (MirrorChyan CDK is also supported in-app under **Settings → Update Check**).
2. Read and accept the welcome & privacy notice on first launch (telemetry is **off by default**).
3. Open **Settings → Backend** and choose your control mode (**Shizuku** recommended; choose **Accessibility + MediaProjection** if you prefer zero privilege elevation). Grant notifications (Android 13+), unrestricted battery usage, and overlay permission when prompted. See [Setup Backends](setup-backends.md) for step-by-step instructions.
4. Pick your display mode:
   - **Background Virtual Display (Recommended)**: Select `720P` (`1280×720`) and check **Launch & Enter Petit Planet (`PetitStartApp`)** at the top of your queue.
   - **Foreground Mode**: Open the game manually into the main playable world and use the floating overlay ball to start/stop tasks.
5. Choose a preset or check individual tasks, expand any options you want to tweak, and tap **Start Tasks**.

### APK Signature Notice for CI Previews

- Official releases (`release.yml`) and CI / nightly previews (`ci.yml`, `nightly-preview.yml`, builds after `v0.2.3-preview.20261207.562` labeled with official Release signing) all use `huanxin886/PetitMeow`'s persistent Release Keystore and **support direct in-place upgrades**. Official public certificate SHA-256: `38:87:D9:63:02:D8:7B:F1:8D:48:71:39:CD:4B:4B:33:7B:51:86:01:41:D1:31:B1:65:AB:8F:AD:14:5D:46:67` (compact: `3887d96302d87bf18d487139cd4b4b337b51860141d131b165ab8fad145d4667`).
- If you are currently on an older **ephemeral test-signed** preview (`≤ v0.2.3-preview.20261207.562`), a local `debug.keystore` build, a PR trial APK (`pr-check.yml` intentionally receives zero secrets), or a fork without `ANDROID_KEYSTORE_*` secrets, Android blocks cross-signature upgrades. Export your calibration `.zip` backup in **Calibration Mode** and island map overrides `.zip` in the **Island Map Editor**, uninstall the old APK, and install the new Release-signed APK once; subsequent updates install in place.

---

## Main Interface & Task Queue

### Single-Task & Queue Execution

- Tasks are organized into **6 groups** (`game_control`, `routine`, `periodic`, `mapping`, `assist`, and `developer` collapsed by default), totaling **30 tasks**.
- Check tasks and tap **Start Tasks** to run sequentially from top to bottom. You can also run a single task on demand, drag to reorder, or expand rows to customize their options (**184 options** total).
- **Streamlined Task Workspace & Shortcuts**: Redundant top bars have been removed for a cleaner task list with collapsible groups, status badges, and direct shortcuts to the **Island Map Editor** and **Planet Blueprint Pack Manager**.
- **Page Loop**: Configure loop enablement, repeat count, interval between cycles (`interval_secs`), and stop-on-error behavior per profile tab.
- **Game Lifecycle & Global Server Selector**:
  - Global `Game_ClientServer` manages Official / Bilibili / Global / Custom package names across `PetitStartApp`, `PetitStopApp`, island mapping, and blueprint tasks.
  - `PetitStartApp` (Launch & Enter *Petit Planet*): timeout `300s`, `StartApp_AutoRelaunch` enabled by default, chaining `PetitStartGame` with 2-frame HUD verification.
  - `PetitStopApp` (Close *Petit Planet*): place at the end of AFK queues; enforces target package allowlist validation before stopping.

### 8 Built-In One-Tap Presets

| Preset ID | Display Label | Included Tasks | Best For |
| :--- | :--- | :--- | :--- |
| `DailyClaims` | **Daily Claims** (`日常领奖一条龙`) | `PetitStartApp`, `PetitClaimMail`, `PetitClaimEvents`, `PetitClaimFootprints`, `PetitClaimEncyclopedia`, `PetitClaimBazaarDaily`, `PetitRedeemCodes`, `PetitStopApp` | Daily reward routine; launch, redeem codes, and close are unchecked by default so you can toggle them as needed |
| `FixedFishing` | **Fixed Spot Fishing** (`定点自动钓鱼`) | `PetitFixedFishing`, `PetitStopApp` | Stationary fishing facing water (default `20` casts, `v034_classic` cast, ONNX fusion, auto-eat, catch OCR, gentle red-line pulse) |
| `CoastalFishing` | **Coastal Patrol Fishing** (`海岸巡逻海钓`) | `PetitStartApp`, `PetitCoastalFishing`, `PetitStopApp` (off) | **Normal coastal patrol fishing (`PatrolOnly = off`)**: default `loop`, `smart` sprint, `contour_2d`, `v034_classic` cast, map locator & cached nav |
| `CoastalPatrolAcceptance` | **Pure Coastal Patrol Acceptance** | `PetitCoastalFishing` (`PatrolOnly = on`) | Dedicated no-map/no-fishing patrol preset for standalone validation of coastal patrol & pier bypass |
| `CoastalPickup` | **Scheduled Coastal Pickup** (`定时自动赶海`) | `PetitCoastalPickup`, `PetitStopApp` | 5-minute dual-lane beach patrol picking up shells & coral only, blocking snowballs, chained with clamming tongs (default `1` cycle) |
| `ExplorationFull` | **Full Exploration Assist** (`常驻探索全开`) | `PetitExplorationAssist` | Companion helper while playing manually; enables 9 assist modules by default (rhythm, dialogue, auto-eat, auto-reel, pickup, jump, tongs, bug catch, cooking) |
| `AutoWoodcutting` | **White-Line Woodcutting** (`白线砍树`) | `PetitAutoWoodcutting`, `PetitStopApp` | Default `Wood_SpeciesMode = shake_then_chop` following road white lines, also compatible with cached island panoramas |
| `InlandLakeFishing` | **Inland Lake Fishing** (`鱼塘沿线钓鱼`) | `PetitInlandLakeFishing`, `PetitStopApp` | Default `PondFish_RouteMaterial = white_line` & `PondFish_CastStrategy = v034_classic` along inland pond paths |

### Live Metrics Strip, Bottom Docked Log, Minimap Card & Overlay

- **Live Telemetry Strip (`@@PETIT:METRIC@@`)**: Displays real-time **FPS (`cur / P50 / P95`)**, steps, targets, and match score while a task runs.
- **Compact Live Minimap Card (`LiveMinimapCard`)**: Embedded on the Tasks screen to show live pose and planned route over the cached island panorama; tap to open the full interactive **Island Map Editor (`IslandMapEditorScreen`)**.
- **Bottom Docked Run Log**: Streams live execution phases, detection hits, catch/pickup counters, and warnings directly at the bottom of the home screen, with quick access to **`RunDiagnosticsSheet`** for run reports and redacted screenshots.
- **MAA-Style Left-Sidebar Announcement Dialog**: Displays multi-section version notes and usage notices on first launch or after resource pack updates using an MAA-style left vertical sidebar with rounded accent indicator; accessible again anytime from Settings/About.
- **Schedules & Foreground Warning**: Schedule tabs to start automatically at configured times. Built-in health checks verify battery optimization whitelist status and display a **foreground warning** when using a foreground-only backend (such as Accessibility), since unattended scheduled runs cannot operate behind a locked screen—use Shizuku / Root virtual display for unattended schedules.
- **Overlay Ball & Transparent Floating Minimap (`FloatingX`)**: Provides a draggable edge-snapping bubble for starting/stopping tasks and launching calibration. During **Shizuku / Root background virtual-display** runs (hard guard `(shizuku|root) && activeVirtualDisplayId > 0`), you can also show a transparent floating minimap on primary `Display #0` (click-through run mode ↔ quick edit mode; auto-dismissed at process level on Accessibility).

---

## Backends & Virtual Display

PetitMeow supports **three capture and touch backends**, switchable anytime under **Settings → Backend**. The host passes the active mode to the native agent via `PETIT_BACKEND_MODE`:

| Feature | Shizuku (Recommended) | Root | Accessibility + MediaProjection |
| :--- | :--- | :--- | :--- |
| Privilege Level | Wireless Debugging / ADB (`shell` UID 2000) | Magisk / KernelSU / APatch | Standard app + Accessibility + Screen Capture |
| `PETIT_BACKEND_MODE` | `shizuku` | `root` | `accessibility` |
| Foreground Mode | Supported | Supported | Supported |
| Virtual Display (Android 10+) | Supported (`720P` / `1080P`) | Supported (`720P` / `1080P`) | **Unsupported** (auto-fallback to foreground) |
| Touch Pipeline | `MaaAndroidNativeController` | `MaaAndroidNativeController` | `MaaCustomController` (JNI + `dispatchGesture`) |
| Multi-Touch | Up to 5 concurrent contacts (`0..4`) | Up to 5 concurrent contacts (`0..4`) | Degrades to segmented single-touch (no conflicting contacts) |
| Red-Line Reel Pulse | `45ms` hold / `115ms` release | `45ms` hold / `115ms` release | Auto-relaxed to **`85ms` hold / `195ms` release** |

### Virtual Display Presets & `PetitStartApp` Requirement

- Two virtual display presets are declared in `petitmeow.pi-profile.yaml`:
  - **`720P` (Recommended)**: `1280×720`, `240 DPI`, `PETIT_SAFE_INSETS = 0,0,0,0`
  - **`1080P`**: `1920×1080`, `280 DPI`
- A freshly created virtual display (`MaaFwVirtualDisplay`) starts blank. When running on a virtual display, **you must check `PetitStartApp` at the start of the queue**: it launches `com.miHoYo.Planet` and automatically chains `PetitStartGame`, waits through white/black splash screens, pauses on `manual_login_guard` if account login appears, taps Start/Enter, and requires **2 consecutive main-world top-right HUD frames** before continuing.

> For Shizuku pairing, Root setup, Accessibility manual map zoom, and Android 14–16 MediaProjection details, see [Setup Backends](setup-backends.md). Note: under Accessibility foreground mode, the **FloatingX transparent floating minimap is automatically disabled/dismissed**, and map init/update prompts for manual two-finger pinch-out to minimum zoom.

---

## Daily Claims & Rewards

In-game daily cycles reset at **`06:00` AM** (`DAILY_RESET_HOUR = 6`, with intraday ticks at `0 / 6 / 10 / 16 / 18 / 22`, not `04:00`). All **7 routine tasks** live in the `routine` group and can run independently or as a queue:

| Task ID | Label | What It Does | Key Options & Safety Guards |
| :--- | :--- | :--- | :--- |
| `PetitClaimMail` | **Claim Mailbox** | Opens Mailbox from the phone dock, switches mail tabs, and claims all attachments | `Mail_DeleteRead` (default `off` to keep read mail; enable to delete after claiming) |
| `PetitClaimEvents` | **Event Center Check-In & Rewards** | Opens Event Center, handles check-ins, and scans red-dot pages prioritizing "Claim All" buttons | `Events_MaxRounds`; **strict spend-keyword exclusions** block `购买` (Buy), `充值` (Top-up), `前往` (Go to), `去完成` (Complete), `解锁` (Unlock), `兑换` (Exchange), `抽取` (Draw), and `祈愿` (Wish) |
| `PetitClaimFootprints` | **Claim Loomi Footprints** | Opens Loomi Footprints and claims completed permanent & daily footprint rewards | `Footprints_MaxRounds`; auto-dismisses reward popups |
| `PetitClaimEncyclopedia` | **Claim Encyclopedia** | Detects categories, sub-tabs, and milestones with orange gift badges (`gift_badge`) and claims them | `Encyclopedia_MaxRounds`; completed entries only |
| `PetitClaimBazaarDaily` | **Claim Bazaar Daily** | Opens the Bazaar Guide inside Galactic Bazaar and collects all Daily Social rewards | `BazaarDaily_MaxRounds`; start in Galactic Bazaar or pair with navigation |
| `PetitRedeemCodes` | **Redeem Gift Codes** | Navigates to **Phone → Settings → Account → Redeem** and submits codes in batch | `Redeem_UseBuiltin` (default `on`, loads **11 built-in CN beta codes** from `resource/data/redeem_codes.json`, updated 2026-12-04) + `Redeem_CustomCodes` (deduplicated) |
| `PetitNpcChat` | **Neighbor NPC Chat** | Initiates and advances multiple rounds of dialogue with a neighbor NPC (17 presets, reacquire wait & hardened choice pill FSM) | `NpcChat_TargetName`, `NpcChat_Rounds` (**8 tiers**: `1 / 5 / 10 / 20 / 50 / 100 / 150 / infinite` until manual stop), `NpcChat_PreferGoldChoice` (default `on`); excludes risky menu options (`送礼`, `赠送`, `传送`, `商店`, `购买`, `委托`, `拍照`, `星海航行`, `出海`) |

---

## Auto-Fishing & Coastal Pickup

The `periodic` group includes **5 fishing tasks** and **1 scheduled coastal pickup task**. All 5 `fishing/` visual templates have been replaced with native mobile `1280×720` samples.

### 5 Fishing Tasks & 1 Coastal Pickup Task

| Task ID | Label | Scenario & Starting Position | Defaults & Highlights |
| :--- | :--- | :--- | :--- |
| `PetitFixedFishing` | **Fixed Spot Fishing** | Rivers, ponds, or fixed shore spots; stand facing water holding a rod | Default `20` casts, 4 cast strategies (default `v034_classic`), `fish_det` v8 FP16-B/INT8 fusion, background-subtracted reeling, radiant screenshot (UID-masked) & auto-eat |
| `PetitCoastalFishing` | **Coastal Patrol Fishing** | Home planet or island shore | Normal fishing by default (`PatrolOnly = off`); default-on `beach_seg` + `coastal_seg` 4-step safety dual-model synergy (isolating walkable shoals out of navigable deep-ocean mask); `loop` / `one_way`, **3-tier sprint** (`smart` default / `always` / `off`), 4 cast strategies, constant-speed yaw, two-tier unstuck, radiant screenshots & **keeps rod equipped after casts without repeatedly opening the toolbar** |
| `PetitRiverFishing` | **River Patrol Fishing** | Freshwater riverbanks | Default `20` catches / `15` min; `loop` or `one_way`, 4 cast strategies, radiant screenshots; filters out map overlay frames |
| `PetitInlandLakeFishing` | **Inland Lake Fishing** | Home-planet pond routes (Issue `#473`) | 13 options; integrates `inland_seg` (FP32/INT8) 3-class inland water & white-line segmentation alongside `PondFish_RouteMaterial` **7 road materials** (`white_line` / `urban_asphalt` / `retro_street` / `square_stone` / `fan_stone` / `multi_road` / `custom`), 4 cast strategies (default `v034_classic`), bobber-splash polling, bounded return-to-road & no-sprint safety |
| `PetitBazaarBridgeFishing` | **Bazaar Bridge Fishing** | Galactic Bazaar canal arch bridge | 4 cast strategies & `BazaarFish_AvoidCompetition` (default `on`, yields when another player fishes the same spot); uses conventional timed bridge patrol |
| `PetitCoastalPickup` | **Scheduled Coastal Pickup** | Timed beach gathering + clamming tongs | **Dual-lane anti-wade offset** paired with 15-class `beachcombing_det` + `beachcombing_det_crop` detection (512×512 distant clawed-lobster crop verification, bounded `{6, 9}` warning pause guard & class-14 `reef_rock` 4px deep-ocean mask erasure; smooth LAB fallback when absent); default `shell_coral` filter, **snowball block (`on`)**, **tongs integration (`on`)**, cached-map calibration & two-tier unstuck; default `5` min patrol, `30` min interval, `1` cycle |

### Mobile Touch, Vision & Inference Mechanics

- **Constant-Pixel-Speed Yaw & 1080P Physical Short-Side DPI Compensation (Issue `#10`)**: Caps discrete open-loop camera turns at `<= 650 px/s` (below the Fling Boost knee) with `720P`/`1080P` cruise budgets, DPI-compensated slope precedence (session online calibration > global calibration cache > DPI formula), and `PETIT_DISPLAY_SHORT_SIDE` pass-through so 1080P devices keep accurate DPI scaling even when frames capture at 720P.
- **196-Point Calibrated Cast Sector & 4 Unified Cast Strategies (Issue `#712`)**: All 5 fishing tasks support switching between 4 unified cast strategies:
  - **`v034_classic` (Default)**: Classic 0.3.4 gentle turn & smooth approach with immediate hold on bite;
  - **`mobile_refined`**: Strict fish-center distance guard, dual center-refine, and stall shoreline re-approach;
  - **`center_recheck`**: Zero lead + full-frame pre-release recheck & micro-nudge;
  - **`flick_cast`**: Direct flick ray to outer circle + steady observation & release.
  Includes pre-cast body alignment (`|Δθ| <= 45°`), Anti-Windup clamping, `>=260ms` stationary anti-turn hold, `t=0.30s` red-knob early abort, and **keeping the rod equipped after coastal casts without repeatedly opening the toolbar**.
- **Phase-Aligned Background Subtraction (Issue `#482`) & Red-Line Tension Control**: `ReelBackgroundModel` subtracts static red wooden piers, lamp posts, and pink sand; with `*_GentleRedline` enabled, Shizuku / Root runs `45ms / 115ms` pulses while Accessibility degrades safely to `85ms / 195ms`.
- **7-Model Dual-Precision ONNX, Settings Switch & `<=50%` CPU Core Cap**: Legacy `fish_n_640.onnx` has been completely removed in favor of **all 7 vision models × base + static QDQ U8S8 INT8 variants (14 non-OCR `.onnx` files)**: `coastal_seg`, `fish_det` v8, `reticle_cls`, `inland_seg`, `beach_seg`, `beachcombing_det`, and `beachcombing_det_crop` (smooth pure-vision fallback when absent). Switch per-model precision inside the collapsible columnar **Settings → Performance & Thermal Guard → Per-Model Precision** drawer, bounded by a hard `<= 50%` real CPU core thread cap (`min 1`).
- **Radiant Catch Auto-Screenshots, Call Hangup & Auto-Eat**: All 4 primary fishing tasks support `*_RadiantScreenshot` (with `*_RadiantScreenshotMaskUid` enabled by default to black out the bottom-right UID), 1.5s-throttled incoming-call hangup, monthly-card overlay guard, auto-eat, and the local fishing statistics ledger.

---

## 3D Beacon Navigation

`PetitAutoNavigate` (in the `assist` group) steers the character toward an active 3D tracking beacon on screen.

- **Key Options**: `Nav_TargetName`, `Nav_TimeoutS` (default `120s`), `Nav_AllowSprint`, `Nav_AllowJump`.
- **Beacon Detection**: Matches the native mobile template `nav/beacon_bullseye.png` (`0.5×` coarse search + `1.0×` elliptical mask, `CC ≥ 0.82`) within `beacon_search` `(20, 40, 1240, 610)`.
- **Pitch Polarity Auto-Adaptation**: Tracks `last_pitch_dy` against changes in the beacon's Y coordinate and automatically flips `pitch_sign` when consecutive vertical drags move the camera opposite to expectation.
- **Sprint & Stall Flanking**: Uses `sprint_button` `(962, 587)` and `jump_button` `(992, 411)` as configured; when forward progress stalls against obstacles, alternates right (`+1`) and left (`-1`) flanking maneuvers.
- **Backend Differences**:
  - **Shizuku / Root (Virtual Display or Foreground)**: Concurrent multi-touch combining the left virtual joystick `(266, 523)`, safe right-side camera drag `(660, 290)` (`|dx| ≤ 220, |dy| ≤ 130` per segment, `~5.0 px/deg`), jump, and sprint.
  - **Accessibility Foreground**: Automatically degrades to segmented single-touch short steps alternating with stop-and-turn camera drags—never sends conflicting simultaneous touches.

### Island Panorama Mapping, White-Line Woodcutting & Read-Only Blueprint Preview

The **`mapping`** and **`assist`** groups provide island mapping, white-line woodcutting, and experimental read-only blueprint planning:

| Task ID | Group | Label | Core Behavior |
| :--- | :--- | :--- | :--- |
| `PetitIslandMapInit` | `mapping` | **Initialize Island Map** | Max-zoom `flat_grid` tile stitching + BPP 208×144 terrain fusion & 1:1 rectangular framing (auto 2-finger pinch on Shizuku/Root; manual pinch prompt on Accessibility) |
| `PetitIslandMapUpdate` | `mapping` | **Incremental Map Update** | Rigidly aligns and resamples fresh captures into the previous panorama frame with shaken fruit-tree anti-degradation while **100% preserving `user_overrides.json`** |
| `PetitAutoWoodcutting` | `assist` | **White-Line Woodcutting** | Follows road white lines directly (Issue `#427`, no forced map opens, 5 `Wood_SpeciesMode` tiers: `all` / `shake_then_chop` / `shake_only` / `fruit_only` / `plain_only` + low-texture optical-flow fallback), while remaining compatible with `IslandPanoramaCache`, `user_overrides.json`, and `06:00` daily reset |
| `PetitPlanetBlueprintBuild` | `mapping` | **Planet Blueprint Auto-Build (Experimental)** | **Experimental / Read-Only Planning Preview**: pack management (`BlueprintPackManagerSheet`), offline 3-way diff, KEEP zone checks & zero-touch `dry_run` topological batch previews; **automated placement (`verified_batch`) is fail-closed blocked by the B1/B3 calibration gate and does not inject build touches** |

- **In-App Interactive Map Editor (`IslandMapEditorScreen`)**: Tap trees to exclude, restore, or force-include; long-press to override species/type; drag-select **whitelist `include_zones`** and **blacklist `exclude_zones`**; add nodes manually; paint blocked cells; undo up to 30 steps; reset false positives; and export/import via Android SAF `.zip`. Saving atomically increments `revision++` for live agent hot-reload.
- **Dual-Mode Minimap & Primary-Screen Guard**: Alongside the compact in-app `LiveMinimapCard`, Shizuku / Root background virtual-display runs can display a **FloatingX transparent floating minimap** on primary `Display #0` (hard-guarded by `(shizuku|root) && activeVirtualDisplayId > 0`; process-level auto-dismiss on `accessibility`), switching seamlessly between click-through run mode and quick edit mode.

> **Current Scope**: M1–M4 plus white-line woodcutting, calibrated paving, and inland pond fishing are live in `v0.3.5`. `PetitPlanetBlueprintBuild` currently provides only read-only pack management and zero-touch `dry_run` planning; live automated construction awaits future real-device calibration gates. See [Mobile Asset & Navigation Index](../dev/mobile-asset-and-nav-index.md).

---

## Resident Exploration Assist

### `PetitExplorationAssist` 11-Priority Scheduler

Run **`PetitExplorationAssist`** while playing manually to automate repetitive exploration prompts (`Explore_MaxMinutes = 0` runs continuously until stopped). Higher-priority hits preempt lower ones, backed by cooldowns and exit guard windows:

| Priority | Module | Toggle Option | Cooldown / Guard Window | `ExplorationFull` Default |
| ---: | :--- | :--- | :--- | :---: |
| **1** | Rhythm Challenge | `Explore_EnableRhythm` | Exclusive block until song ends; `2.0s` cooldown | On |
| **2** | Auto-Dialogue | `Explore_EnableDialogue` | Blocks priorities 3–11 while open; `0.55s` action / `0.60s` eat exit guard | On |
| **3** | Auto-Eat | `Explore_EnableAutoEat` | `4.2s` cooldown (`8.0s` after 2 no-gain tries); `2.4s` eat guard | On |
| **4** | Auto-Reel | `Explore_EnableAutoReel` | `0.80s` cooldown; suppressed during eat guard | On |
| **5** | Auto-Pickup / Gather | `Explore_EnablePickup` | `0.24s` cooldown; template + dark-capsule local OCR + rejection signature cache | On |
| **6** | Auto-Jump | `Explore_EnableAutoJump` | `0.55s` cooldown; respects dialogue exit guard | On |
| **7** | Clamming Tongs | `Explore_EnableTongs` | `0.75s` cooldown; shares `0.5×` yellow candidates with bug net (mutually exclusive) | On |
| **8** | Bug Catching | `Explore_EnableBugCatch` | `0.75s` cooldown; cross-checked against tongs icon | On |
| **9** | Auto-Cooking | `Explore_EnableCooking` | `15s` armed window; runs only when main-world rod HUD is hidden | On |
| **10** | Footprints Quick-Claim | `Explore_EnableFootprints` | `1.60s` cooldown when Footprints UI is open; `header_signature` stall guard | Off (opt-in) |
| **11** | Encyclopedia Quick-Claim | `Explore_EnableEncyclopedia` | `1.60s` cooldown (exclusive with Footprints); `header_signature` stall guard | Off (opt-in) |

### 8 Standalone Assist Tasks

Each helper can also run individually:

- **`PetitAutoCooking`**: Start inside the stove cooking UI (default `Cooking_MaxDishes = 20`); supports `Cooking_SkipAnimation` and `Cooking_AutoConfirm` to close obtained-item and proficiency overlays.
- **`PetitAutoPickup`**: Mobile replacement for PC `[F]` keycap detection—pairs native `pickup_text.png` with a **dark-capsule interact detector** and local capsule OCR. Blocks snowballs by default (`CoastalPickup_BlockSnowball`), supports custom `Pickup_Whitelist` / `Pickup_Blacklist`, and caches rejected prompt signatures (NPC chat, sit, store, etc.) to avoid repeated OCR or accidental taps.
- **`PetitAutoBugCatch`**: Triggers a **`0.42s` hold-and-release** on `cast_button` upon detecting the yellow butterfly icon, cross-checked against tongs. Options: `BugCatch_MaxCatches`, `BugCatch_AutoEat`, `BugCatch_MaxMinutes`.
- **`PetitAutoTongs`**: Triggers a **`0.42s` hold-and-release** on `cast_button` upon detecting the yellow clamming icon, cross-checked against bug catching. Options: `Tongs_MaxCatches`, `Tongs_AutoEat`, `Tongs_MaxMinutes`.
- **`PetitAutoRhythm`**: Tuned for the CN mobile client's **30 FPS lock** (`kLowFpsMedDtS = 0.034s`, `~33.3ms` per frame) with single-frame pose transitions and same-key repeat retrigger (`RETRIG`). Reads host poses visually and taps `rhythm_key_a` / `w` / `d` (`22ms` key hold, `95ms` capture lockout). Adjust device latency with `Rhythm_ReplayBiasMs` (default **`-15ms`**).
- **`PetitAutoReel`**: Cast manually and let PetitMeow monitor bites, reel with gentle red-line control, auto-eat at 0 stamina, and OCR catch names.
- **`PetitAutoEat`**: **Dual-track detection** checking both the bottom-right orange `0` stamina digit (`hunger_zero`) and the top low-stamina strip/toast (`low_stamina_strip` / `low_stamina_toast`), skipping empty slots. If an overeat confirmation dialog pops up, taps **Cancel** (`取消`) via OCR (or fallback `overeat_cancel`). Default `Food_MaxEatAttempts = 2`.
- **`PetitAutoDialogue`**: Combines cream bubble interior (`bubble_interior`), quote icon (`bubble_quote`), and breathing teardrop arrow (`continue_cream` / `continue_gold`). Waits automatically on unskippable three-dot waves `○ ○ ○` (`continue_dots`) and pauses on choice pills (`dialogue_choice`) when `Dialogue_PauseOnChoice` is enabled.

> **Template Note**: Event-gated templates (`rhythm/*.png`, `cook_*.png`, `food_*.png`, `gift_badge.png`, `continue_dots.png`) currently retain PC-derived crops until captured in-game on mobile; override any of them locally via **Live Calibration Mode**.

---

## Resource Packs & Live Calibration

### 3-Layer Resolution Order

Templates, anchor profiles, models, and pipelines resolve in strict priority order (first hit wins):

1. **`<piRoot>/overrides/` (Highest)**: User-calibrated `profiles/<width>x<height>.json`, `profiles/default.json`, and cropped template PNGs under `images/<rel>.png`. **Always preserved across APK upgrades and hot-imports.**
2. **Hot-Imported `resource.zip`**: Standalone resource pack imported in Settings—update templates, redeem codes, or pipelines without reinstalling the APK.
3. **Built-In `assets/pi.zip` (Fallback)**: Default offline bundle packaged inside the APK.

### Full vs. `-lite` Resource Packs

| Variant | Contents | How Built / Best For |
| :--- | :--- | :--- |
| **Full Pack (`.zip`)** | `interface.json`, `manifest.json`, 720P + 1080P dual resolution layers, 37 templates, 10 pipelines, redeem codes, **PP-OCRv6 small** (`det.onnx`, `rec.onnx`, `keys.txt`), and **all 7 dual-precision vision models (14 non-OCR `.onnx` files)** (`fish_det`, `coastal_seg`, `reticle_cls`, `inland_seg`, `beach_seg`, `beachcombing_det`, `beachcombing_det_crop` + matching `*_int8.onnx`) | Default build; complete offline installation or full update |
| **Lite Pack (`*-lite.zip`)** | Excludes `resource/model/**/*.onnx` while keeping scripts, templates, anchors, dictionary, and data | `scripts/build-resource-pack.ps1 -NoModels` or Gradle `-PbundleModels=false`; smaller download with automatic pure-vision fallback |

### Live Calibration Mode (Overhauled Vertical Panel + 3 Capture Modes + 51 Slots)

Open from the **Overlay Ball → Calibration Mode** or **Settings → Calibration**. Captures stay strictly local in `cacheDir/calibration/` and are never uploaded (advanced manual 51-slot overrides & PI re-extract live inside the collapsible Developer drawer in Settings):

- **3 Capture Modes**:
  1. **Immediate Capture**: Standard HUD elements (rod button, joystick, phone dock, dialogue bubble).
  2. **3-Second Countdown**: Time to switch back into the game to open popups, title screen, or hold a cast bobber.
  3. **5-Frame Burst (`300ms` interval)**: Transient cues such as golden `bite_icon`, red line tension, yellow tongs/bug icons, and rhythm banners.
- **Overhauled Calibration Panel & 51 Slots**: Rebuilt with a **vertical scroll panel, per-slot/full reset, and live icon/overlay size preview** covering all **`18` points + `33` ROIs** (`MatchHeight` 9-grid safe-area scaling, `refHeight = 720.0`; reads `DisplayCutout` and gesture bar insets automatically in foreground mode, `0,0,0,0` on virtual display), pinch-to-zoom, crosshair/corner drag, and one-tap PNG template cropping into `overrides/images/`.
- **1-Frame 4-Corner Auto-Calibration (`AutoCornerCalibrator`)**: On an idle overworld screenshot, tap **4-Corner Auto-Calibrate** to detect the top-left phone icon, top-right HUD cluster, right tool column, and bottom-left joystick offline, presenting a **preview confirmation dialog** before applying any offsets.
- **Offline Zip Export / Import**: Package `<piRoot>/overrides/` via Android SAF `.zip` for backup or sharing across identical device models. Imports run strict **zip-slip path traversal validation** before extracting.

> See the complete 51-slot reference table and recommended calibration order in [Calibration Guide](calibration-guide.md).

---

## Local MCP Server & BYOK AI Assistant

> **Strict Decoupling Statement**: The **Local MCP Server (`mcp/`)** and the **On-Device BYOK AI Assistant (`ai/`)** have **zero mutual dependency**. Both share only the protocol-agnostic `capability/` kernel, **both are off by default**, and each stores settings in its own `SharedPreferences` (`petit_mcp_settings` and `petit_ai_settings`), excluded from portable config exports. Disabling one never affects the other.

### Local MCP Server (`mcp/`, Off by Default)

Lets external desktop/local AI clients (Claude Code, Codex, Cursor, etc.) reuse PetitMeow's active backend and virtual display:

- **Pure Local, Zero Internet**: Built with zero third-party HTTP dependencies (Streamable HTTP) and never bundles or calls any LLM API.
- **62 Tools + 6 Read-Only Resources** (three independent permission tiers, hot-applied without restarting the listener):
  - `READ_ONLY` (**19 tools**, enabled once MCP turns on): setup status, task list, options, manual, backups, scrubbed logs, runtime health, anchor overrides, cached island inspection, plus **`export_diagnostic_bundle`** (S0.5 6-file redacted bundle), **`inspect_resources`**, and 3 read-only blueprint tools (`blueprint_list_packs`, `blueprint_inspect_pack`, `blueprint_diff_and_plan`).
  - `CONFIG_WRITE` (**19 tools**, off by default): add/remove/reorder/update tasks, atomic batch updates (auto-backup), anchor overrides, in-memory `pipeline_override`, custom redeem codes, island map overrides (`set_map_overrides`), **`manage_resources`**, and 4 blueprint pack management tools.
  - `VIRTUAL_DISPLAY_CONTROL` (**24 tools**, off by default): locked strictly to `MaaFwVirtualDisplay` (`displayId > 0`)—**unattended touch on primary `Display #0` is forbidden**; screenshots default to `mask_uid=true`; underlying `--probe` exposes **8** offline vision ops (incl. `nav_detect` & `inspect_coastal_ai`), plus B1/B3 calibration-gated `blueprint_dispatch_build`.
  - **6 Read-Only Resources**: `petitmeow://status`, `petitmeow://tasks`, `petitmeow://anchors`, `petitmeow://templates`, `petitmeow://manual`, and **`petitmeow://blueprints/active`**.
- **Connection Methods**:
  - **`adb forward` Loopback Tunnel (Strongly Recommended)**: Binds only `127.0.0.1:18421`, bridged via the zero-dependency Python 3 stdio proxy `scripts/mcp/petitmeow_mcp_proxy.py` with a 64-character lowercase hex Bearer token.
  - **Opt-In LAN Binding**: Requires explicit risk confirmation dialog; listens on `0.0.0.0:<port>` over plaintext HTTP. **Use only temporarily on trusted private LANs—never on public Wi-Fi.**

> Full 62-tool catalog and JSON snippets are documented in [MCP Server Guide](mcp-guide.md).

### BYOK AI Assistant (`ai/`, Off by Default)

For users who want in-app troubleshooting powered by their own OpenAI-compatible API key (Bring Your Own Key):

- **Encrypted Key Storage**: Accepts `https://` endpoints (or explicit local loopback HTTP). API keys are encrypted via **`AndroidKeyStore` `AES/GCM/NoPadding`** (256-bit key, alias `maafw.ai-byok-key`, Keystore-generated 12-byte random IV per encryption). Exceptions and logs never emit plaintext or ciphertext fragments.
- **Explicit Consent Dialog**: No outbound API call occurs until you confirm `AiConsentDialog`.
- **Tool Approval Gate (`PendingToolApproval`)**: Read-only tools may run automatically in chat, while **every sensitive write or virtual-display control call pauses as an Approve/Reject card** displaying the tool name and redacted arguments. Approving grants only that single call's tier.
- **Scrubbed Log Diagnosis**: Logs pass through `TelemetryScrubber` before leaving the device.
- **Announcement Redeem-Code Extraction**: Extracts gift codes from pasted announcement text, masking raw codes by default with an optional reveal toggle.
- **VLM Slow-Path Fallback (Off by Default)**: Strictly limited to stuck-screen / unknown-popup recovery (never used for real-time fishing or navigation) under five hard guards:
  1. Requires master switch + consent + `vlmFallbackEnabled` + non-empty `visionModel`.
  2. **`≥ 15s` cooldown** (mutex-serialized) plus daily call quota.
  3. Forced **bottom-right UID blackout** (`UidMasker`) prior to JPEG encoding.
  4. **CAPTCHA / Anti-Bot Hard Block**: Any CAPTCHA, slider, or human-verification signal returns `BlockedCaptcha` with zero coordinates.
  5. **Default `ADVISE_ONLY`** text guidance; even under `SAFE_DISMISS`, hits on **payment, logout, consumption**, or out-of-bounds `1280×720` coordinates fail closed.

---

## Safety Guards & Privacy Settings

- **RAII `TouchGuard`**: Every press, move, and hold contact in the native agent is owned by `TouchGuard`. Normal exit, errors, timeouts, or emergency stop automatically release all active touches so inputs never stick.
- **Dual Volume-Key Emergency Stop (`300ms`)**: With the accessibility helper enabled, pressing **Volume Up + Volume Down within `300ms`** while a task is running (`isBusy`) immediately calls `stop()`, releases all contacts, and shows a toast.
- **Active Thermal & Risk-Popup Protection (Default On)**: `:core` enforces **`ThermalGuardPolicy`** (configurable in Settings, enabled by default: 3× frame throttling at `42°C`, pause/cooldown at `45°C` with `41.5°C` / `40.5°C` hysteresis recovery) and **`RiskPopupCircuitBreaker`** (immediately halts execution on `@@PETIT:RISK@@` signals such as remote-login kicks, CAPTCHAs, or account warnings).
- **Hard `<=50%` CPU Core Cap, Collapsible Per-Model Precision & Device Check**: ORT threads are capped at `max(1, floor(realCores * 50%))` using physical CPU topology probing, paired with CPU clock probing calibrated to *Petit Planet*'s official baseline, a collapsible columnar per-model `FP32` / `INT8` list, and a live 4-tier **Check Device Config** inspector (8 measured metrics) with resettable pre-start risk warnings.
- **Dual-Opt-In Anonymous Telemetry & 6-Category Masked Diagnostic Capture Pack (Both Strictly Off by Default)**: Powered by `sentry-android-core` with auto-init disabled (`isSendDefaultPii = false`, `isAttachViewHierarchy = false`, `traces_sample_rate = 0.0`). Both the master `telemetryEnabled` toggle and the secondary `telemetryAttachScreenshots` toggle **default to `false`**, each gated by its own consent dialog:
  - **Master `telemetryEnabled` only**: Uploads anonymized crash stacks, `TelemetryScrubber`-sanitized failure summaries, and scrubbed `run_metrics` (**zero screenshots by default**).
  - **Secondary `telemetryAttachScreenshots` explicitly enabled**: Enables the unified **6-category UID-masked runtime diagnostic capture pack** (masked in `.staging/` before atomic save, with sample count/bytes, one-tap ZIP export & clear in Settings, and at most **1 masked JPEG `<= 250 KiB`** per failure report).
- **Cloud-Backup & Device-Transfer Exclusions**: Both `backup_rules.xml` (API ≤ 30) and `data_extraction_rules.xml` (API 31+) exclude `petit_mcp_settings.xml` (MCP Bearer token), `petit_ai_settings.xml` (encrypted BYOK AI key), and `unlock/` (recorded unlock gestures) from Android Auto Backup and device-to-device transfers.
- **`interface.json` URL Allowlist**: `scripts/build-resource-pack.ps1` and CI enforce a strict URL allowlist—only the top-level `github` repo URL and a standard HTTPS `telemetry.sentry.dsn` (with zero attachment sampling) are allowed; all other `http(s)://` URLs in keys or values fail validation.

---

## Updates, Logs & Diagnostics

### In-App Updates & ABI Matching

- Built-in GitHub Releases updater (`GitHubUpdate.kt` / `UpdateVersion.kt`) supports **SemVer 2.0.0 preview tags** (for example `v0.2.3-preview.<YYYYMMDD>.<commitCount>`) and strips download-table comment blocks from the release dialog.
- **MirrorChyan Fast Download & Accelerated Updates**: Stable and Beta tag releases are automatically synced to [**MirrorChyan (RID: `PetitMeow`)**](https://mirrorchyan.com/en/projects?rid=PetitMeow). For faster regional downloads, visit [MirrorChyan Fast Download](https://mirrorchyan.com/en/projects?rid=PetitMeow) or configure your MirrorChyan CDK in **Settings → Update Check** for one-tap accelerated updates. GitHub Releases remains permanently free (daily and CI preview builds are published exclusively on GitHub Releases).
- **Universal vs. `arm64-v8a` ABI Rule**:
  - Single-ABI installs (such as CI's `PetitMeow-<version>-arm64-v8a.apk`) pick matching ABI assets first (`arm64-v8a` → `arm64` → `aarch64`), falling back to `universal` if absent.
  - `universal` installs (APKs without ABI tags) **only match `universal` APKs** and never silently switch to a single-ABI split.
  - See [CI / CD Workflows](../dev/ci-workflows.md) for full release pipeline details.

### S0.5 Unified 6-File Redacted Diagnostic Bundle & Run Diagnostics Inspector (`RunDiagnosticsSheet`)

- **S0.5 Unified 6-File Redacted Diagnostic Bundle**: Even before any task starts (`executionId == null`, e.g. Shizuku or startup authorization issues), Settings or MCP `export_diagnostic_bundle` can export a redacted `.zip` containing **`manifest.json`, `summary.txt`, `events.jsonl`, `progress.json`, `display.json`, and `config.redacted.json`** (plus optional masked evidence frames and last-7-day logs, zero credentials/passwords).
- Every run writes a local diagnostic report to `<piRoot>/debug/runs/<run_id>/report.json` (**retaining the latest 30 runs**, bundled into the exported log ZIP).
- Open **`RunDiagnosticsSheet`** to inspect:
  - **Metrics**: live/summary FPS (`cur / P50 / P95`), steps, targets, and match score;
  - **Errors & hints**: contextual troubleshooting hints with one-tap **redacted copy**;
  - **UID-masked screenshot gallery**: pinch-to-zoom viewer for saved error/debug frames with the bottom-right UID blacked out.
- Export logs locally from Settings or the Logs screen. Per `petitmeow.pi-profile.yaml`, this bundles app logs, run reports, and agent **`debug/**/*.log` files from the last 7 days** into a user-chosen destination without uploading anything automatically.

### `PetitInspectUI` Offline Snapshot

- Expand the **`developer`** task group and run **`PetitInspectUI`** (optional label `Inspect_Tag`, default `manual`).
- Writes an offline **BMP diagnostic frame + OCR JSON report** under `<piRoot>/debug/inspect/` (`inspect_<tag>_<timestamp>.*`) for debugging coordinate offsets, OCR misses, or device adaptation issues.

---

## FAQ

### 1. Why must I avoid sending `keyevent 4` (Android Back)?

Sending `adb shell input keyevent 4` to the *Petit Planet* Android client **terminates the Unity process**. PetitMeow always exits overlays via the in-game `close_x` icon or fallback anchor; avoid sending `keyevent 4` in custom scripts or manual debugging.

### 2. Which MediaProjection option should I choose on Android 14–16?

When prompted during Accessibility backend startup, choose **Entire screen** instead of **A single app**, otherwise overlay transitions or system dialogs interrupt screen capture. Being re-prompted after restarting the service is a built-in Android 14–16 security restriction.

### 3. Android 13+ blocks the Accessibility service with "Restricted setting"?

Sideloaded APKs restrict Accessibility by default. Open Android **Settings → Apps → PetitMeow → `⋮` top-right menu → Allow restricted settings**, unlock with your PIN/biometrics, then return to **Accessibility → Downloaded apps** to enable the PetitMeow helper service.

### 4. Upgrading to a newer CI preview fails with a signature conflict?

`huanxin886/PetitMeow` now uses a persistent Release Keystore, so official previews and releases after `v0.2.3-preview.20261207.562` labeled with official Release signing install directly in place. A signature conflict means the installed APK came from an older ephemeral preview (`≤ v0.2.3-preview.20261207.562`), a local `debug.keystore` build, a PR trial build, or an unconfigured fork: export your calibration `.zip` and island map `.zip` backups first, uninstall the old APK, install the new build, and re-import your backups (future updates will upgrade in place).

### 5. Why is the CN mobile client locked at 30 FPS?

On the current CN Android client, **Settings → Graphics (`画面`)** exposes 13 items with no standalone FPS slider, locking rendering to 30 FPS. PetitMeow's bite detection, bobber aiming, and rhythm parser (`kLowFpsMedDtS = 0.034s`, default `replay_bias_ms = -15`) are tuned for 30 FPS; fine-tune `Rhythm_ReplayBiasMs` if beats land slightly early or late.

### 6. All taps appear shifted inward from HUD buttons?

Check **Phone → Settings → Graphics (`画面`) → `UI缩进` (UI Inset)** inside the game and set it to **`0.0`**. Non-zero inset pushes edge buttons inward away from default anchors. If you prefer keeping an inset for a punch-hole display, adjust slots in **Live Calibration Mode**.

### 7. `PetitStartApp` stays on the splash or login screen?

- Pure white/black loading screens are skipped patiently without false-positive HUD triggers.
- When a login, QR sign-in, agreement, or verification popup appears, the agent pauses safely in **`manual_login_guard`** so you can sign in manually. Increase `StartApp_TimeoutS` (default `300s`) if downloads take longer.

### 8. Android kills PetitMeow in the background during long AFK runs?

1. Set PetitMeow's battery usage to **Unrestricted** (also checked on the Schedule health banner).
2. Enable notifications on Android 13+ so the Foreground Service (FGS) stays visible.
3. On aggressive vendor ROMs (HyperOS / MIUI, ColorOS, OriginOS), lock PetitMeow in Recents and enable auto-start.

### 9. Where do fishing, inland & beachcombing ONNX models live, and does the `-lite` pack still work?

Legacy `fish_n_640.onnx` has been completely removed. All **7 optional vision models × base + static QDQ U8S8 INT8 variants (14 non-OCR `.onnx` files)** live relative to `<piRoot>/resource/`:

- `model/detect/fishing/fish_det.onnx` & `fish_det_int8.onnx` (v8 fish & goldfish detector)
- `model/coastal/coastal_seg.onnx` & `coastal_seg_int8.onnx` (coastal water & wooden-pier segmentation)
- `model/coastal/reticle_cls.onnx` & `reticle_cls_int8.onnx` (4-class cast reticle classifier)
- `model/coastal/beach_seg.onnx` & `beach_seg_int8.onnx` (4-class beach & shoal segmentation, default-on synergy with `coastal_seg`)
- `model/inland/inland_seg.onnx` & `inland_seg_int8.onnx` (3-class inland water & white-line segmentation)
- `model/detect/beachcombing/beachcombing_det.onnx` & `beachcombing_det_int8.onnx` (15-class full-frame beachcombing detector)
- `model/detect/beachcombing/beachcombing_det_crop.onnx` & `beachcombing_det_crop_int8.onnx` (512×512 distant clawed-lobster crop verifier)

All of these models are **optional**—if you import a `*-lite.zip` pack or omit any of them, fishing, patrol, and beachcombing tasks fall back smoothly to classical vision. To enable dual-precision model inference, import the full resource pack or place custom variants under `<piRoot>/overrides/model/`, and toggle per-model precision inside the collapsible **Per-Model Precision** drawer in Settings. Required offline OCR files live under `model/ocr/{det.onnx, rec.onnx, keys.txt}`.

### 10. Are there official QQ groups for discussion or development?

Yes — there are two free official QQ groups:

- **Official Community QQ Group**: `152598498` (general usage discussion, Q&A, and tips; free and open).
- **Official Developer QQ Group**: `1139544355` (for contributors, PRs, real-device samples, and development collaboration; **GitHub verification is required to join**).

PetitMeow itself is permanently free and open source (`AGPL-3.0-only`) with no paid groups or license keys. Official free builds are published via [GitHub Releases](https://github.com/huanxin886/PetitMeow/releases) (`huanxin886/PetitMeow`), alongside an optional third-party [MirrorChyan Fast Download](https://mirrorchyan.com/en/projects?rid=PetitMeow) mirror (`PetitMeow`).

---

**Further Reading**: [Setup Backends](setup-backends.md) · [Calibration Guide](calibration-guide.md) · [MCP Server Guide](mcp-guide.md) · [Architecture & Repo Guide](../dev/architecture.md) · [CI / CD Workflows](../dev/ci-workflows.md) · [Mobile Asset & Navigation Index](../dev/mobile-asset-and-nav-index.md)
