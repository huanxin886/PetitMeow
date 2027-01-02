# Changelog

[简体中文](CHANGELOG.md) · **English**

[Home](README.en.md) · [User Manual](docs/en/user/manual.md) · [Build Guide](BUILDING.en.md)

> **Versioning Note**: Built on `MaaFwApp` with full `AGPL-3.0-only` license and upstream attributions preserved, this repository uses a clean single-commit baseline with `VERSION_CODE_OFFSET = 560` so `versionCode` stays strictly monotonic. All active stable and pre-release builds follow strict SemVer 2.0.0 (`>= v0.2.3`). The `0.1.0` and `0.2.0` sections at the bottom record early resource-pack milestones after the fork.

## [0.4.13] - 2027-01-01

### Added

- **Backpack Scan, Craft Queue, Value Cooking & Woodcut Pickup**: Registered 4 new automated tasks: 6-tab backpack scanning with per-account inventory storage (`PetitBackpackScan`), 104-material dual-frame crafting queue with profit calculation (`PetitCraftQueue`), value-rounding cooking with starless ingredient slot filling (`PetitValueCook`), and standalone woodcutting drop pickup (`PetitWoodcutPickup`).
- **Daily Checklist, Compost Planner, Starsea Wishlist & Bazaar OCR**: Added a 4-category daily checklist with automatic completion sync, an N-P-K fertilizer deadline planner with a 3-step wizard, Starsea chest cards grouped by acquisition path with one-tap wishlist import into the craft queue, local Starlight Bazaar share-image OCR import, and an automated planet-gift helper in Exploration Assist (geometry check + 5s cooldown).
- **Neighbor, Flower & Cooking Workbench Upgrades**: Added an empirical gift planner supporting furniture and wardrobe clothing gifts with extended scroll limits; added a `250`-round preset and custom `1-999` rounds to NPC Chat; upgraded the Flower Workbench solver to the `M3/M1` breeding model with daily quality caps and 3 verified petunia recipes; added quality-based daily proficiency batch estimates, 38 staple tags, and bidirectional Miracle Feast detail links to the Recipe Workbench.
- **All-Weather Six-Pond Overhaul**: Rebuilt 6-pond chain fishing around all-weather mask vision and SDF fishing (retiring the legacy calibration task and seeds), adding an all-weather relative sprint-ring detector, north-bank stop, pivot planner, and dedicated `SIX_POND` stats bucket.
- **ONNX Benchmark & Launch Checks**: Added a built-in ONNX CPU/XNNPACK inference benchmark and rhythm free-press detector; game launch now distinguishes missing target packages and warns when the selected server mismatches the installed package.

### Fixed

- **Privacy Redaction & Remote Security**: Masked in-game phone header UIDs and removed plaintext UIDs from local paths; switched notification backup exports to a positive-field redaction allowlist; hardened webhook SSRF checks with explicit CGNAT opt-in and bounded DNS; required user confirmation before enabling Xiaomi USB security settings via Root; numbered bot stop buttons per profile with pre-stop auth rechecks, and persisted WeChat cursors with duplicate/stale filtering.
- **Fishing, Woodcutting & Stamina Stability**: Guarded the reel loop against network-disconnect modals and post-overlay accidental recasts; added corner overshoot recovery and glide-compensated taps to pond fishing; eliminated a 1s horizon-return livelock in coastal patrol; added post-chop recentering, focus recovery, route-end catch-up, and failed side-turn rollback to woodcutting; treated a hidden quick-food slot without low-stamina cues as sufficient with a post-eat grace window, and ignored generic friend-island return fish toasts in harvest stats.
- **Encyclopedia, Scheduler & Updater Fixes**: Replaced blind encyclopedia overwrites with a 5-gate stale cleanup proposal bound to account hashes; preserved collection marks when editing or scanning flower stock, collapsed the raised bottom items bar during placement/scans, and added bright-grass preview fallback with level-10 confirmation; fast-failed indoor map open errors on the first NPC Chat attempt; refreshed exact-alarm status after privileged permission grants, revoked old `PendingIntent`s before arming the next alarm, and rechecked cancellation/deadlines before shutdown IPC; enforced `TRANSPORT_WIFI` on Wi-Fi-only auto-downloads, cached GitHub Release ETags per page, and kept the screen awake during foreground or PiP runs.

### Optimized

- Early-stopped flower inventory scans once required stock is met; wired green-grid phase locking, jump rules v2, and turn consensus into map navigation; shrank TCP Agent RPC timeouts immediately on child exit; preferred Google Maven mirrors in CI Gradle builds, removed `tracing-perfetto-binary` to avoid Debug native library collisions, and added the `XXB` GPL-3.0 license notice.

## [0.4.12] - 2026-12-30

### Added

- **White-Line Pond KPI Telemetry**: Added structured debug KPI metrics for white-line pond fishing to measure cast hit rates and route pacing.

### Fixed

- Guarded against collinear visual-odometry stall false positives, isolated cast-gain priors per pond, and auto-switched to the fishing rod when unequipped.

### Optimized

- Tuned universal pond cast gain, 24Hz aim pacing, and recovery thresholds.

## [0.4.11] - 2026-12-30

### Added

- **Six-Pond Turbo Cast & Tri-State Motion Engine**: Added an opt-in Six-Pond Turbo Cast toggle with scoped aim overrides; introduced the tri-state motion observability engine with full-viewport perimeter rings and sparse landmark tracking, unifying stall detection across coastal patrol, beachcombing, map navigation, and blueprint construction.
- **Optional GitHub Token for Updates**: Supported an optional GitHub API token in update checks to avoid public-IP rate limits.

### Fixed

- Fixed visual-odometry snow masking on bright snowfields that previously misclassified motion.

### Optimized

- Tuned six-pond moving-turn transitions, turbo aim bounds, and eat cooldowns; added `2×2` sparse downsampling and anchor luma caching to reduce coastal vision CPU load.

## [0.4.10] - 2026-12-29

### Added

- **Strict Launch Handshake & World-Ready Fast Path**: Added L4 launch handshakes, staged startup timeouts, and relaunch guards, fast-pathing immediately when the overworld HUD is already active.
- **Per-Account Excluded Cooking Ingredients**: Added an excluded-ingredient picker that skips protected items during both plan generation and live stove slot selection.
- **Display & Input Anomaly Ring Export**: Exported a bounded display and input anomaly ring buffer inside diagnostic `.zip` bundles.

### Fixed

- Blocked low-noise false retracts in audio bite detection and logged cast audio diagnostics; debounced visual low-stamina aborts and split hidden-food-slot stops; detected cold-start pond splashes for immediate retract and retry.

## [0.4.9] - 2026-12-28

### Added

- **Planet Blueprint Live Construction & Region Extraction (L0–L3)**: Added a 29-tile color matcher, one-tap material replacer, wide-landscape canvas editor, UBLK live-cache parser and `1:1` region extractor (`blueprint_extract_region`), island-map location picker and automated flat-site planner (`blueprint_set_position` / `blueprint_auto_plan_site`), `3×3` road and white-line stamp compilers, 4-phase terrain/water runner with 3D parallax, and M-map location + camera-fly landmark locking.
- **Portable Food-Bag Auto-Refill**: Added automatic quick-food slot refilling from the portable food bag with the `AutoRefillFoodBag` toggle.

### Fixed

- **Radiant Ingredient Protection in Cooking**: Classified cooking confirmation modals fail-closed via OCR and badges, automatically cancelling radiant and unknown confirmation dialogs (dropping the brittle color-only slot heuristic).
- **Blueprint Geometry & SLAM Calibration**: Fixed `3×3` perspective homography fitting, dual vertex-cell grid offsets, NE-vertex (`+1,+1`) terrain/water brush anchoring, odd-width NVDB landmark `+1` offsets, sunny-grass green-preview false positives, zero-motion camera-pan retries, and right-side layer capsule OCR ROIs; aligned high-duty red-line release pacing.

### Optimized

- Interleaved coastal vision inference with chain fishing and deduplicated patrol steps; accelerated reel red-line detection and phase correlation.

## [0.4.8] - 2026-12-27

### Fixed

- Auto-retracted active fishing lines before pond patrol movement and stall recovery; returned typed retract outcomes with stricter cancel guards.
- Hardened active cast-waiting HUD checks and tool-wheel allowlists; ignored narrow white lines when checking dimmed reward cues.

## [0.4.7] - 2026-12-27

### Added

- **Embedded 25-Class Unified HUD & Tool Classifier**: Compiled the resident C++ static INT8 `hud_icon_tiny` classifier directly into the Agent binary, accelerating multi-slot startup HUD gating, white-line pond fishing, axe checks, jump prompts, and light-background close `X` detection.
- **Catch Card Settlement & Daily Pass Auto-Claim**: Added catch-card OCR settlement with backpack-model fallback; automatically claimed daily monthly/season pass popups across all tasks whenever the tool HUD disappears (scoped strictly to pass modals with post-clear latch reset).

### Fixed

- Resolved `v0.4.6` pond half-lit HUD deadlocks, dark red-knob false retracts, audio bite latency, idle interlocks, and non-fish catch OCR noise; calibrated reel-icon mode and red-only tension holds.
- Calibrated `1280×720` cooking `3×3` card/detail ROIs and 4-tab accordion active colors, fixing back-navigation false successes and dynamic sea-wave eat false diffs.
- Unified deep-sea safety masks and serpentine shoal sweeps in beachcombing with a stuck watchdog and OCR cooldown; fixed background permission failure step decoding, build/runtime inference log splitting, uncompressed framework log tail bounds, and OpenMP runtime pinning.

### Optimized

- Added one-shot subpixel calibration, locked-camera 360° decoupled kinematics, 4-ary heap A\*, dual-layer EDT obstacle clearance, and linear-light stitch shading to map navigation; switched beachcombing paths to octile A\* and early-exit Dijkstra while cutting blind OCR interrupts; added zero-copy reel background views and fast strict-red prescans while speeding up coastal turnarounds, fish alignment, and snow sprints.

## [0.4.6] - 2026-12-27

### Added

- **3-Mode Beachcombing Overhaul & Dedicated Beach Stats**: Added 3 beachcombing sweep modes with hybrid routing, boustrophedon (serpentine) sweeps and grass return-to-shore planning, the `terrain_zones.bin` cross-island true-shoal classifier, 15-class marine multi-frame predictive capture, forward reef sliding, and an auto-sprint toggle; isolated beachcombing sessions from fishing stats with a dedicated beachcombing statistics screen (creature icons and shell/coral yield estimates).
- **Multi-User Map Cache Discovery & UX Guards**: Resolved game map cache paths dynamically across Android multi-user spaces via Shizuku/Root; added a resolution warning dialog when disabling background virtual display; moved the "Disable Live Preview" toggle into Tasks auto-settings.

### Fixed

- Fixed warm-reuse failures, expired MediaProjection tokens, foreground-service timeouts, and in-process handle races during repeated privileged/Accessibility starts and stops; added virtual-display fallback hints and stepped phone-button presses on Huawei Android 11–12L devices.
- Fixed unconditional double taps during auto-eat and overeat modal stalls; added vertical camera straightening, curve steering, low-texture snow odometry, and long-press pickup to white-line navigation; required 2-frame confirmation on relaxed audio bite thresholds and added fallback retract on non-idle red-knob cancels; fixed Footprints tap offsets, phone-menu idle loops, and false gift-code timeouts.

## [0.4.5] - 2026-12-26

### Added

- **4,072-Class Unified Backpack Recognizer & NCNN Runtime**: Shipped the always-on `BackpackItemRecognizer` (v3.2 `4,072` backpack classes + `186` flower prototypes) powering neighbor gifting, Glenn fish selling, portable cookware, meteor opening, and flower build-bar recognition (with radiant-item anti-gift guards); added dynamic `libncnn.so` C-API inference, the 5-class `coastal_unified_seg` mobile fast pipeline, ARM64 `FP16 -> FP32` auto-fallback, and mid-core affinity controls; retired on-disk `reticle_cls.onnx` in favor of embedded C++ weights; added model precision cards, an Auto virtual-display drawer, and an experimental disable-live-preview toggle.
- **Bidirectional Recipe Workbench Sync & Telemetry/Log Quotas**: Linked the Recipe Workbench and Auto-Cooking planner bidirectionally with dual recipe/quality checks; upgraded self-hosted telemetry with Android 11+ WebP uploads, VPN-safe gating, 7-key C++/Kotlin lockstep UID redaction, and an 11-category capture allowlist; added SQLite log snapshot pruning and directory quotas; restored lock-free in-process `.so` hot-swap in Debug builds; added `zh-rTW` to `localeFilters` so Traditional Chinese resources package properly.

### Fixed

- **Coastal Patrol & Pier Escape Fixes**: Stopped dusk/daylight shallow water from being zeroed by star-grass fusion, vetoed bright winter snow false-ocean detections, eliminated convex-peninsula P/PD oscillation, fixed giant-pier blind-cliff aborts and wide-pier grass-edge deadlocks, capped 315° dock-departure overspins, and self-healed stuck rod-in-water stalls.
- **Pond, Reeling & Shell Stability**: Fixed multi-fish misses, narrow-dike dry-cancel overshoots and reverse direction, daylight dragged red-knob detection, transient `touchDown` flickers, pull-line dead-hold watchdogs, missing-line 0% release deadlocks, and post-fight celebration recasts; fixed capturer mutexes, Accessibility barriers, dual-corrupt write guards, SSRF checks, and MCP log deduplication.

### Optimized

- **Fishing & OCR Throughput**: Added `AsyncCatchSettler`, `only_rec` fast-path OCR with dual-cache anti-hallucination gating, bit-exact fixed-point HSV LUTs, zero-copy `FrameBufferPool`, and row-major red-line morphology, syncing verified high-throughput `v040` pond defaults.
- **Build & CI Speedups**: Fixed Gradle Configuration Cache compatibility and enabled it by default, switched `pi.zip` to single-pass packing, deduplicated multi-leg NDK builds in CI, and merged resource-pack checks into one process.

## [0.4.4] - 2026-12-25

### Added

- **Six-Pond Fishing, Whitelisted Pond Visits & YellowPreempt Reeling**: Ported clockwise 6-pond fishing (`PetitSixPondFishing`), whitelisted pond visit approval, and terrace auto-jumping; added inter-frame hue hysteresis, red-line debounce latching, and round-2+ `YellowPreempt` tension relief to reeling; wired knock audio detection into manual and Exploration Assist auto-reeling.
- **Compost Timer, Bazaar Helper & Radiant Gallery**: Added multi-slot compost countdowns, Starlight Bazaar rotation/buyout helper, and a local Radiant & Miracle Feast gallery (splitting radiant vs normal catches in stats); upgraded Flower Workbench breeding roadmaps, encyclopedia merge, and recipe filters; unified `Cooking_Plan` JSON across account backpack stock, multi-fish reserves, and dish yields.
- **Android 14+ VDM Virtual Display, OEM Guides & Scheduler**: Added an Android 14+ VDM background virtual-display backend, unified ROM detection with 9-tier battery guides (HyperOS anti-dim, MagicOS proximity guard, ColorOS probe), `RecoveryJournal` crash recovery, cold-start alarm patrol, cross-midnight end windows, abortable countdown auto-shutdown, run-single-task, temporary config overrides, and GitHub Release ETag/304 auto-download policies.
- **Navigation Tour Planner & Large-Pier Escape**: Added `SpotTour` weighted set-cover waypoint selection with directed `2-opt/Or-opt` tour optimization, large-pier centerline Dijkstra escape with 4-cell safety aprons, two-hit dynamic obstacle persistence, and `3×3` stair/bridge narrow-neck exemptions.

### Fixed

- Isolated touch slots per `displayId` with Android 14+ stuck-pointer self-healing; fixed foreground rotation refresh, foldable right-inset cooking offsets, stalled virtual-display rebuilds, and detach-before-force-stop ordering; switched Accessibility text input to UTF-8 byte bridging with in-flight call barriers.
- Enforced real user-ID allowlists fail-closed on KOOK channels and Telegram groups; blocked privileged services from copying private game XMLs or relaxing `chmod`; unified per-account storage directories with fail-closed corruption handling; hardened shop anti-spend circuit breakers, return-home confirmation gates, river cast-timeout re-aiming, and snowy pond shadow-oscillation recovery; fixed 64-bit frame-stamp truncation, model-unload UAF, and `zlib` out-of-bounds reads.

### Optimized

- Added zero-ORT two-stage C++ reticle classification, ARM64 mid-core affinity binding, ABI/ISA-keyed ORT graph caches, `FrameMotionGate` segmentation reuse, cross-frame ROI pixel-fingerprint OCR short-circuit caching, lazy frame materialization, on-demand zero-alloc float32 FFT audio capture, and event-driven log flushing (eliminating 1Hz `pidof` forks); upgraded `beach_seg_int8` and 5 CPU `U8S8` quantized models.

## [0.4.3] - 2026-12-25

### Added

- **Daily Friend Chat & Daily Neighbor Tasks**: Added two social routine tasks with compact visual config cards and `128×128` offline avatars for all 12 Stellar Bay neighbors.
- **Map Navigation Options & Start-Point Pin**: Exposed dual navigation modes, checkpoint density, and navigation timeout in PI V2, plus task start-point pinning and initial waypoint reset in the Map Editor; improved flat-map stitching, 4-tier elevation modeling, and illumination-invariant pathfinding.
- **6-Class `fish_det` & NNAPI Retirement**: Upgraded to 6-class dynamic `fish_det` (fusing bobber and aim-ring fallbacks), all 8 static INT8 vision models, and dual-verified jump-icon template matching; removed the crash-prone legacy NNAPI provider, probe, and settings in favor of CPU inference.

### Fixed

- Rewrote photo-mode multi-feature fingerprint detection with corrected exit coordinates and debouncing; fixed transitional false "no slot" errors and false-success states in Auto-Cooking; tightened single-run `on_error` screenshot time windows to prevent cross-run leakage.
- Fixed false red-line tension counts after the reel wheel disappears, radiant dialogue OCR timing, stale segmentation caches after player shifts, per-class YOLO beach thresholds and strict crop sorting, false ORT spin violations on zero-model tasks, privileged background thread crash isolation, Release R8 `ProcessHandle` reflection, and MCP virtual-display `move_camera` `540px/s` gesture scaling.

### Optimized

- Added `8:3` NEON area resize and thread-local zero-alloc letterboxing, fixed-fishing EMA motion gating and 30Hz ZNCC aim tracking, parallel coastal seg+fish inference and pond pre-seg box reuse, native `480×288` low-angle woodcutting mask geometry, tight-ROI beach pickup with Top-2 crop throttling, and pre-clamped OCR cropping with center-toast pill gating.

## [0.4.2] - 2026-12-24

> `v0.4.2` focuses on **out-of-the-box stability and default fishing speed**: switches default ONNX inference to CPU with an **NNAPI crash-loop sentinel** and death-forensics export; defaults all fishing tasks to **`v040_adaptive`** with coastal map navigation disabled by default; and fixes a reeling deadlock caused by false catch-toast pop-ins.

### ✨ Features & Default Optimizations

- **CPU Inference Default, NNAPI Crash-Loop Sentinel & Death Forensics**: Defaults vision inference to CPU to eliminate driver-level NNAPI crashes on affected devices, adds an automatic **NNAPI crash-loop sentinel**, and exports process death forensics in diagnostic bundles.
- **Faster Out-of-the-Box Fishing Defaults**: Switches all 5 fishing scenarios to **`v040_adaptive` (4.0 All-Day Adaptive)** by default and disables coastal map navigation by default for higher catches/hour.

### 🐛 Fixes

- **Prevent Pull-Fish Reeling Deadlock**: Guards against false catch-toast pop-ins during reeling so active fish pulls never deadlock.

## [0.4.1] - 2026-12-24

> `v0.4.1` resolves **ORT spinning false-rejects, ONNX probe/cache edge cases, and pre-bite yellow-ring leftovers**, adds **rich-text formatting & rainbow effects to online announcements**, and aligns telemetry metadata.

### ✨ Features & Improvements

- **Rich-Text Online Announcements**: Supports safe color codes, underline, highlight, and speed-tuned rainbow text in the Announcement Center.

### 🐛 Fixes

- **ORT & Bite Detection Cleanup**: Resolves ORT spinning false-reject, ONNX probe/cache inconsistencies, and pre-bite yellow-ring leftovers.
- **Telemetry Metadata Alignment**: Aligns client preset, `inference_ep`, version metadata, and fishing task guard fields in opt-in telemetry.

## [0.4.0] - 2026-12-23

> `v0.4.0` introduces the **Two-Stage Online Announcement Center**, fixes **Android 14 NNAPI compatibility crashes** and edge-case fishing guards, and delivers a complete bilingual user documentation overhaul.

### ✨ Features & Core Upgrades

- **Two-Stage Online Announcement Center**: Adds an online announcement center with single-popup anti-spam guards and an "About" entry for revisiting notices anytime.
- **Crash Backtrace Capture**: Captures native crash backtraces inside `SystemLogDump` to aid device troubleshooting.
- **Complete Bilingual Documentation Overhaul**: Rewrote the ZH/EN User Manual, Backend Setup Guide, Remote Control Guide, and README to align with `v0.3.11+`.

### 🐛 Fixes

- **Android 14 NNAPI Compatibility Fix**: Defers NNAPI probing and removes unsafe `dlclose` calls that triggered startup crashes on Android 14 devices.
- **Fishing Solid-Line & Dry-Shore Hardening**: Adds dynamic solid-line downward-bias gating, local fish-tracker sync guards, anti-bridge-crossing dry-shore cancel, and 7-frame rebound confirmation.

## [0.3.11] - 2026-12-23

> **`v0.3.11` Stable Release** delivers the **V2 Clean Architecture overhaul (M0–M5 / Waves D1–D3 / Phases U1–U8 / Phases H1–H4)** on **MaaFramework `v6.0.0`** and the zero-TCP in-process Agent. Reorganizes the PI V2 resource pack into **48 tasks · 8 groups · 8 presets · 314+ options**, shipping **Ed25519 dual-layer hotfixes**, **30Hz fast yellow-hook icon bite detection**, **mobile UI redesign + pure-black OLED screensaver**, **Recipe/Flower Workbench real Wiki icons & custom account avatars**, **full user-data `.zip` backup**, and **unified 14-channel notifications & 5-platform BotBridge**.

### ✨ Features & Core Upgrades

- **48 Tasks Reorganized Across 8 Groups**: Splits `PetitExtendedDaily` into 7 standalone developer/extended daily tasks, reorganizing all 48 tasks across 8 domains with tri-lingual labels and maturity badges (Stable / New / Experimental).
- **Ed25519 Dual-Layer Hotfix Overlays (Phases H1–H2)**: Physically isolates config hotfixes (`pi/hotfix/`) and ONNX model hotfixes (`pi/model-hotfix/`) with Ed25519 manifest signature verification, 5-layer security gates, one-tap rollback, and automatic retirement on APK upgrades; externalizes `task_profiles/{l2_guards,routine,craft_shop,fishing,flower}.json`; removes MirrorChyan config/ONNX hotfix channels while keeping MirrorChyan APK acceleration.
- **Auto-Fishing Overhaul (30Hz Yellow Hook Icon + Full-Screen Cast + Dry-Shore Cancel)**:
  - Replaces legacy cast-button yellow-wave logic with a 3-stage zero-resize **30Hz fast yellow-hook icon detector** that rejects neutral-gray quest beacons and HUD corners;
  - Unlocks full-screen cast drag (`max_stick_radius_720=420`) and wider pond reach, adds physics-grounded dry-shore cancel (eliminating 3s north-water splash retracts), water-curb stepping, 8-ray dry cancel, multi-fish occluded solid-hit capture, `PondFish_NnWhiteLineFastPath`, and removes the 114px anti-windup hard clamp to eliminate out-of-bounds empty casts and orbiting.
- **Vision Models, Memory & Performance**: Upgrades `inland_seg` (#1377) and re-quantized `fish_det` (#1339 INT8), wires all **9 dual-precision ONNX model pairs** with true on-demand lazy loading, adds **90s idle ORT session reaping** + cross-process `onTrimMemory` trimming, and adds **NEON binary-mask template matching & white-ribbon prefiltering** for gift badges.
- **White-Line Woodcutting PR #777 Parity**: Ports chop memory, behind-reveal guards, yaw recovery, line-only fast path, and hot-tunable woodcutting/navigation configs.
- **Mobile UI Redesign, OLED Screensaver & Custom Avatars**:
  - Redesigned Home, Settings (**11 collapsible sections** + two-step Reset All Defaults + live volume-key emergency stop toggle), and Tasks (**3-tab layout** + collapsible 16:9 live preview + dedicated Redeem Codes screen);
  - Added built-in **pure-black OLED anti-touch screensaver**;
  - Added **Recipe Workbench**, fish detail dialog, **unified Wiki icon loader** (real icons across Album & Flower Workbench), and **custom account avatars** (gallery picker + preset icons).
- **Full User-Data `.zip` Backup & Restore**: One-tap export/restore covering blueprints, ROI images, Flower Workbench, Daily Todos, Neighbor Handbook, Pickup Stats, and custom sequences (strictly excluding secrets, with `.bak` atomic rollback).
- **Unified Notifications & 5-Platform BotBridge (Phases U3–U4)**: Unifies 14 notification channels under one policy engine (task/domain filters, cross-midnight quiet hours, rate limiting, 18-placeholder template engine) and converges all 5 interactive bots (QQ / WeChat ClawBot / Telegram / Discord / KOOK) onto `BotBridge` + Keystore `BotTokenVault` + multi-bot foreground host.

### 🏗️ Architecture & Engineering Quality

- **4-Layer Orthogonal C++20 Architecture & Monolith Splits (M0–M5 / Waves D1–D3 / Phases U5–U8)**: Enforces strict zero-upward-ref layering (`petit_common` / `petit_perception` / `petit_services` / 8 L3 domains), splits all mega-files (`water_vision`, `line_route`, `task_cook`, `task_recovery`, `coastal_ai`, `task_nav_actions`, `RemoteServiceImpl`, `FishingStatsScreen`, `SessionViewModel`, `TelemetryController`, etc.) to `<=800` lines, deploys `ScopedFramePerception` shared frame caching, adds slim per-ABI packaging (-23.4% APK size for `arm64-v8a`), and adds Host C++20 ASan/UBSan CI gates.
- **MaaFramework v6 Declarative Pipelines (Phases H3–H4)**: Migrates 7 daily-claim tasks and 4 non-ONNX routine/appliance tasks to declarative v6 pipelines with 3 thin `CustomRecognition`s and static graph checks.
- **Cross-End Redaction, Timing Tracer & Observability (Phases U1–U2 / U6–U7)**: Unifies `UnifiedRedactor` and `ScreenshotPipeline` (UID masking + compression budget), adds zero-alloc `OperationTracer` (18 categories + model lifecycle timing), offline profiling cards, and cross-end `trace_id`/`span_id` log propagation.

### 🐛 Fixes & Improvements

- **Routine & Album Hardening**: Properly exits album subpages, desk hub, and phone menu back to overworld HUD; blocks seasonal encyclopedia false positives and footprints sidebar interference; aborts honestly on `ReturnWorldHudFallback` failure; ignores overworld left quest-tracker payment false positives.
- **Fishing Edge-Case Fixes**: Blocks first-nudge downward empty casts, single-fish false school occlusion releases, false edge-clamp saturation, and yellow-hook race on zero-knock retract; widens red-knob scan to 170px; fixes friend-summary title ROI and near-center orbiting.
- **Runtime & CI Stability**: Verifies Android `libneuralnetworks` runtime and disables x86 NNAPI probes; localizes live progress phase badges; isolates CI release unit tests.

## [0.3.11-beta.6] - 2026-12-21

> The `v0.3.11-beta.6` preview lands **Flower Hybridization Workbench & Auto-Placement**, **Auto Rhythm Challenge (audio beat recognition, 24 built-in charts, and Starlight Bazaar loop)**, **multi-dish Auto-Cooking planning (inventory/recipe scan, free-cooking mixed dishes, batch exploration, and juicer fish/meat exclusion)**, **portable cookware auto-deploy/stow & fishing auto-cook stamina recovery**, **Glenn Shop indoor auto-entry & daily fish selling**, **sensitivity-adaptive/occlusion-guarded white-line woodcutting & orchard tree selection**, **`fish_det` / `inland_seg_v7` hot-spring water upgrades, Star Order patrol checks & fast pond fishing optimizations**, plus **Open Meteors daily, scheduled Romi Footprints claiming, unified harvest ledger, WeChat ClawBot notifications, Traditional Chinese / English support, and daily-routine fixes**. The PI V2 resource pack now provides **41 tasks · 6 groups · 8 presets · 314 options**.

### ✨ Features & Core Upgrades

- **Auto-Cooking Planning, Free-Cooking Mixed Dishes & Batch Exploration**: Upgraded the cooking planner with row-level inventory scan diagnostics, recipe-catalog completeness checks, per-star ingredient reserves, multi-dish chaining with consecutive quality-cap circuit breaking, free-cooking mixed-dish support with unlock-ingredient deduction, batch recipe auto-exploration, juicer exclusion of non-shellfish seafood and meat, and ultrawide scaling/desquash for quantity-plus detection.
- **Flower Hybridization Workbench & Auto-Placement**: Added the Flower Hybridization Workbench (multi-goal solver, daily yield forecasting, simulated-annealing layout optimizer, merged garden board with held-count display, and persistent inventory/board/log storage) alongside vision recognition and automated flower-placement actions.
- **Auto Rhythm Challenge (Audio Beat Recognition & 24-Chart Calibration)**: Added audio-based beat recognition and chart tracking aligned to all 24 built-in charts with calibrated swing-SFX timing, hardened first-round timing and re-trigger recovery, and added the Starlight Bazaar looping rhythm challenge mode.
- **Portable Cookware Deploy/Stow & Fishing Stamina Recovery**: Added automatic portable-cookware deployment from the backpack (with a safe Y-axis boundary guard against accidental drops) and auto-stow; fishing now supports auto-cooking to restore stamina before returning to fish, alongside cooking/fishing polish fixes.
- **Open Meteors Daily & Scheduled Romi Footprints**: Added the standalone `open_meteors` daily task (auto-opening backpack meteors) with updated task mapping, and added hourly / half-hourly scheduled batch claiming for Romi Footprints.
- **Glenn Shop Auto-Entry, Daily Fish Selling & Bulk Buy Hardening**: Added daily fish selling at Glenn's shop and automated indoor shop entry, plus grocery-tab underline detection and bulk-buy stability fixes.
- **White-Line Woodcutting Closed-Loop & Orchard Tree Selection**: Added strafe stepping, sensitivity-adaptive closed-loop steering, 100-step empty-tree auto-stop, and low-angle backward occlusion guards against fallen-drop false endpoints; upgraded orchard woodcutting with localized map tree selection, unselected-trunk avoidance, short-step landing verification, same-column fast movement, receipt verification, and a daily ledger.
- **Fishing `fish_det` / `inland_seg_v7`, Star Order Patrol & Fast Pond Upgrades**: Upgraded fish detection (`fish_det` v9 INT8) and `inland_seg_v7` hot-spring water segmentation with adaptive casting v2, calibrated reticles, and cast/calibration timeout guards; added Star Order checks during fishing patrol intervals (minimum base-reward filtering, up to 4 DND windows, zh-TW markers, 53s patrol cutoff, and placeholder account filtering); upgraded pond inland patrol with a 2-frame solid release gate, skipping redundant solid-lit nudges, 5.5s knock silence, 1.5s persistent clamp abort, fast-skip straight-bank red knob, continuous white-line walk & overlay recovery, friend-settlement popup recovery, and co-op zero-stamina auto-stop.
- **Notification Channels, Remote Control & Cross-Task Isolation**: Added hourly Star Order reminders and the WeChat ClawBot channel (with session sync), expanded no-catch/radiant and other alert types, enforced R1–R5 anti-crosstalk guards, and added full runtime status queries plus partial-field merge updates for remote control.
- **Unified Harvest Ledger, Stats, Encyclopedia & Multi-Language Support**: Upgraded the harvest ledger with monotonic revision commits, cross-game-day / multi-account partitioning, and stale-response guards for single-session snapshots; preserved canonical cast-strategy names (`4.0 Adaptive` / `0.3.7 Fast Precise`) in fishing stats alongside habitat/water-type rarity filters, picked-item OCR tracking, and neighbor-move-in / daily-todo linkage; added encyclopedia OCR normalization and unchanged-tab skipping; added Traditional Chinese UI/OCR support plus English client vocabulary and cooking UI adaptation.

### 🐛 Fixes & Improvements

- **Daily Routines, Harvest False-Positive Guard, Food Recovery, Map & Startup Fixes**: Prevented strawberries, pineapples, cacti, and other crops from being misclassified as coastal creatures in persistent harvest stats; fixed pond water-edge false positives, active-fishing idle-HUD misclassification, radiant-cream dialogue false triggers, and dark-scene zero-stamina verification; improved food-recovery failure diagnostics and Miracle Feast confirmation handling; handled merged pass popups, world-map friend paging and tab retries, persistent auto-jump latch, and extended daily interactions.
- **Stats, Resource Config & Co-op Edge-Case Fixes**: Fixed cross-day rollover reversion and `interface.json` diagnostic warnings, and filtered co-op friend toast popups so they no longer interrupt runs.

## [0.3.11-beta.5] - 2026-12-20

> The `v0.3.11-beta.5` preview lands **full album category & sub-tab sync**, **auto-equip axe & rail-sweep recovery for white-line woodcutting**, **hardened rod HUD & cast glyph probing**, and **pond fishing corner/chain tuning with far-fish filtering**. The PI V2 resource pack now provides **37 tasks · 6 groups · 8 presets · 293 options**.

### 🐛 Fixes & Improvements

- **Full Album Category & Sub-Tab Sync**: Expanded encyclopedia sync to cover all categories and sub-tabs, with matching upgrades in `AlbumProgressStore` and `AlbumHandbookPanel`.
- **Woodcutting Auto-Equip Axe & Rail Recovery**: Added automatic axe-equip handling and rail-sweep recovery for white-line woodcutting, while streamlining redundant route options.
- **Fishing Probe Hardening & Pond Tuning**: Hardened rod HUD and cast glyph probing; added far-fish filtering, stall-flip guards, and tuned corner turning and chain-fishing pacing for white-line pond fishing.

## [0.3.11-beta.4] - 2026-12-20

> The `v0.3.11-beta.4` preview lands **low-angle white-line woodcutting with 5-class `chop_viewgen_seg` (including INT8 quantization)**, **dynamic game-UID audio filtering**, **coastal patrol r115–r142 continuous P/PD edge-collision cruising & standard harbor dock exit**, and **white-line pond single-swipe cornering, 4.0 adaptive casting, and all-day button baseline diffing**. The PI V2 resource pack now provides **37 tasks · 6 groups · 8 presets · 299 options**.

### ✨ Features & Core Upgrades

- **Low-Angle White-Line Woodcutting & `chop_viewgen_seg` INT8**: Added low-angle backward rail-following woodcutting (`Wood_RouteStyle` / `Wood_LowAnglePitchU`), the 5-class 480×288 segmentation model (`white_line` / `inland_water` / `tilled_soil` / `chop_tile`), `BackwardChopMemory`, and its static INT8 QDQ variant (bundled in the standard pack, saving ~1.26 MB compressed; FP16-B moved to the `models-fp32` extension pack).
- **Dynamic Game-UID Audio Filtering**: Filtered both Root / Shizuku `AudioPolicy` and Accessibility `AudioPlaybackCaptureConfiguration` streams by the dynamically resolved target game UID so music or media playing on the same device no longer interferes with hook-knock detection.
- **Coastal Patrol r115–r142 Continuous P/PD & Dock Exit**: Replaced boolean guard overrides with a continuous P/PD edge-collision controller, tightened surf-rim hugging and tidal-flat 90° corner anti-deadlock with pier pre-steering, rewrote standard harbor dock 180° visual closed-loop exit, and added r115 fast release after the first high-confidence solid-hit nudge.
- **Pond Fishing Upgrades & 4.0 Adaptive Strategy**: Added the 4.0 adaptive casting strategy branch and all-day button baseline diffing; improved pond single-swipe cornering, forward-only patrol stick, wider fish reach, nighttime red-line detection, blue-lamp tile filtering, dry-hemisphere cancel-cast, and knock timeout guards.

## [0.3.11-beta.3] - 2026-12-20

> `v0.3.11-beta.3` hotfixes the muted game audio issue in `v0.3.11-beta.2` under Root / Shizuku mode by replacing exclusive `REMOTE_SUBMIX` capture with non-exclusive loopback-and-render audio mirroring.

### 🐛 Fixes

- **Fix Muted System/Game Audio Under Root / Shizuku**: Removed `MediaRecorder.AudioSource.REMOTE_SUBMIX` (which hijacked audio output away from the speaker) and switched privileged fishing knock-audio capture to Android 10+ `AudioPolicy` + `AudioMix` (`ROUTE_FLAG_LOOP_BACK | ROUTE_FLAG_RENDER`) with guaranteed `unregisterAudioPolicy` cleanup; accessibility mode retains `MediaProjection` + `AudioPlaybackCaptureConfiguration`, and unsupported ROMs fall back silently to pure visual bite detection without affecting system audio.

## [0.3.11-beta.2] - 2026-12-20

> The `v0.3.11-beta.2` preview lands **white-line pond water-side locking, active camera rotation, and default-on hook-knock audio**, along with **r112–r114 fast HUD probe, anti-pingpong, and safe release** for fishing. The PI V2 resource pack now provides **37 tasks · 6 groups · 8 presets · 297 options**.

### ✨ Features & Core Upgrades

- **White-Line Pond Water-Side Lock & Active Camera Turn**: Unified camera heading with the locked water side, adding bounded active camera rotation, patrol slew damping, corner flip / curb-jam prevention, live water-mask refreshes, and 6-way dry red-knob cancel-cast recovery.
- **Default-On Hook-Knock Audio Toggle**: Added the `use_knock_audio` option (enabled by default) with refractory protection across all 5 fishing tasks, paired with guarded solid-line clamped release.

### 🐛 Fixes

- **Fishing r112–r114 Stability & Catch Loop Guard**: Integrated fast HUD probing, anti-pingpong damping, and safe release guards; fixed post-catch yellow-ring tap loops so off-center refinement and catch recovery remain reliable.

## [0.3.11-beta.1] - 2026-12-19

> The `v0.3.11-beta.1` preview lands **r79–r111 all-weather coastal patrol & v037 aiming/bite tuning**, **UI redesign with spotlight onboarding tour & custom theme editor**, **universal Shizuku/Root hardware screen-off keep-alive**, **draggable edge-snapping virtual-display keyboard button**, and **experimental 3x256 LUT preprocessing for fish detection**. The PI V2 resource pack maintains **37 tasks · 6 groups · 8 presets · 292 options**.

### ✨ Features & Core Upgrades

- **All-Weather Coastal Patrol & v037 Aiming/Bite Tuning (r79–r111)**: Unified continuous all-weather pure-yaw steering with deep-sea corner slide escape, tidal-flat anti-flicker, post-large-dock sidestep, and seaward-retreat before rock-cliff 180° U-turns; integrated 14-round v037 fast-precise aiming parameters, anti-fling micro-nudges, strict real-fish-shadow lock in multi-fish scenes, strict golden-ring bite triggering, and memo auto-collapse.
- **UI Redesign, Spotlight Tour & Hardware Screen-Off Keep-Alive**: Added custom theme styles and editor, top status pills and anti-scam welcome notice, spotlight onboarding tour, animated harvest stats tabs and account picker; introduced universal Shizuku/Root hardware screen-off keep-alive with hide-race and timeout hardening.
- **Draggable Edge-Snap Keyboard & Fish-Det LUT Preprocessing**: Replaced legacy fallback IME policy toggles with a draggable, edge-snapping keyboard button in virtual-display preview; added runtime 3x256 LUT preprocessing with multi-environment presets and collapsible experimental settings UI for `fish_det`.

### 🐛 Fixes & Maintenance

- **Stall Network-Modal Guard & Stability Fixes**: Added throttled network/kickout fallback OCR at the start of coastal patrol stall handling so unknown dark disconnect modals terminate immediately; fixed harvest stats tab-bar intrinsic measurement crash, updated `fish_det` v8.1 / `chop_tile_seg` v2 manifest SHA-256 hashes, and removed the redundant `arm64-nomodel` CI build leg.

## [0.3.10] - 2026-12-18

> The `v0.3.10` stable release consolidates `beta.1`–`beta.2` (**zero-TCP in-process Agent**, **MaaFramework v6.0.0 & Release R8 shrinking**, **120 FPS optical-flow preview interpolation**, and **full S1–S7 feature parity**) and lands **white-line pond fishing optimization**, **coastal patrol smooth-yaw & large-dock escape**, **`fish_det` v8.1 & `chop_tile_seg` v2 INT8 models**, **Shizuku/Root touch & accessibility self-grant hardening**, **queue failure resilience**, **custom auto-cooking round counts (up to 10,000 or unlimited)**, and **system gallery sync for radiant & miracle feast screenshots**. The PI V2 resource pack now provides **37 tasks · 6 groups · 8 presets · 292 options**.

### ✨ Features & Core Upgrades

- **White-Line Pond Fishing Overhaul**: Baked field-verified `PondTuningConfig` defaults into C++, added `pond_cast_audit`, `pond_patrol_guard`, and pull-down cancel-cast to the dry red knob, improving sustained pond fishing throughput and line-tracking stability.
- **Coastal Patrol Smooth Yaw & Large-Dock Escape**: Upgraded `smooth_turn_servo` and introduced the visual closed-loop `large_dock_escape` module with unified 3-state pure-yaw coastal cruising and pier unstuck recovery.
- **Vision Model Upgrades (`fish_det` v8.1 & `chop_tile_seg` v2 INT8)**: Shipped `fish_det` v8.1 and `chop_tile_seg` v2 INT8 models (with unused opset imports stripped), adding hysteresis/split handling, behind-reveal re-chop loop guards, and leave-cooldown protection for white-line woodcutting.
- **Queue Resilience, Cooking Rounds & Gallery Sync**: Wired failure resilience and recovery into task queues; added custom round count input for Auto Cooking (`0` for unlimited, cap raised to `10000`); synced radiant fish and miracle feast screenshots to the system gallery; added a fallback IME toggle in manual virtual-display preview.

### 🐛 Stability & Low-Level Fixes

- **Shizuku / Root Touch & Accessibility Hardening**: Hardened Shizuku/Root touch synchronization, monotonic timestamps, and 30 FPS joystick dwell; enabled self-granting restricted accessibility via Shizuku/Root with capped background regrant retries.
- **Cooking, Auto-Eat & Sub-Page Escape Fixes**: Guarded reward overlays and dimmed buttons before cooking round exit with residual-reward self-healing; switched auto-eat to short-tap quick food slots with bag recovery; added global sub-page escape fallback and open overworld tool-drawer recognition in the world-ready probe.

## [0.3.10-beta.2] - 2026-12-17

> The `v0.3.10-beta.2` preview delivers the **zero-TCP in-process Agent architecture**, **MaaFramework v6.0.0 upgrade with Release R8 shrinking**, **120 FPS optical-flow preview interpolation**, **drawer-based Settings UI refactor**, **full S1–S7 feature parity (INT8 vision models, fishing stats charts, UID & album auto-sync, custom movement sequences, auto-sprint, Warm Paper theme)**, and **v037 fast-precise cast tuning & `touchUp(0,0)` fix**. The PI V2 resource pack now provides **37 tasks · 6 groups · 8 presets · 291 options**.

### ✨ Features & Architecture

- **In-Process Agent & MaaFramework v6.0.0**: Registered all 37 custom Actions directly in-process to eliminate `127.0.0.1` loopback TCP frame copies; upgraded to MaaFramework v6.0.0 (`arm64-v8a` / `x86_64`), added monotonic `FrameStamp` with display-generation resets, and enabled Release R8 shrinking/obfuscation.
- **120 FPS Preview Interpolation Tier**: Expanded preview smoothness to 4 tiers with `kOpticalFlow120` 3-subframe interpolation and `Surface.setFrameRate(120f)`, featuring automatic stepped fallback below 90 Hz or above 42°C.
- **Feature Parity & Vision Upgrades**: Shipped INT8 vision models (inland water segmentation v7, fish detection v8, chop tile segmentation) and pond water-edge 2D pathing; added fishing stats charts, 9-digit UID management & album auto-sync, custom movement sequences with in-place recovery editor, exploration auto-sprint, custom max-steps guard & auto-jump for white-line woodcutting, `WARM_PAPER` theme, and 5-channel notification enhancements; refactored Settings into a drawer layout with synced search sections.

### 🐛 Fixes

- **v037 Fast-Precise Cast & `touchUp(0,0)` Fix**: Added `V037SessionGainPrior`, 2D Euclidean deadbeat convergence, 3-step drag ramp, 6-step cancel ramp to `(1218,336)`, HUD cast-button arc mask, and tuned river approach distance; fixed `DriverClass` to preserve the last valid XY coordinates on `touchUp(0,0)` sentinel events.
- **v6 Offline OCR Fallback & Log Export Hardening**: Fixed offline OCR failing with a null debug controller when `libMaaDbgControlUnit.so` is absent in MaaFramework v6 by falling back to a built-in `MaaCustomController`; hardened log exports with `.tmp` filtering, `.log.gz` support, and `PostStop` race protection.

## [0.3.10-beta.1] - 2026-12-16

> The `v0.3.10-beta.1` preview lands **built-in preview frame pacing and optical-flow interpolation (an opt-in dangerous setting, off by default)** and fixes the game being launched onto or drifting to the physical main display on MuMu and some Android 15 devices, which was then misreported as a virtual display disconnect.

### ✨ Features

- **Built-in Preview Frame Pacing & 60 FPS Interpolation (Experimental, Off by Default)**: A new Dangerous Settings toggle in global settings, guarded by a confirmation dialog, paces preview frames to VSync and inserts intermediate frames with GLES 3.0 optical flow. It falls back to real frames immediately on high temperature, picture-in-picture, or manual touch, and the preview badge shows both the real frame rate and interpolation state. Devices without GLES 3.0 or with shader initialization failures fall back to frame pacing only.

### 🐛 Fixes

- **Pin the Game Back to the Virtual Display When It Drifts**: Task stack changes are monitored so the game is moved back within milliseconds after leaving the virtual display, with rate limiting to prevent loops. Monitoring stops immediately when switching back to the main display manually or stopping the task, so it never fights manual control. Android 14+ gains an additional compatible own-display-group tier.
- **No More False Disconnect Reports on Display Drift**: When the game briefly leaves the virtual display, recovery is attempted in place without touching the physical main display (up to 2 times at cold start, 1 time while running) before stopping. Diagnostics now show a dedicated "game left the virtual display" hint, clarifying that the virtual display and Shizuku are still connected, and guide Android 15 / MuMu users to enable the Root backend with Root Preserve-UID (uid=0) for stronger isolation.

## [0.3.9] - 2026-12-16

> The `v0.3.9` stable release delivers a P0 hotfix resolving `[CONFIG_INVALID_ENUM]` startup rejection when Coastal Fishing uses the `v037_fast_precise` cast strategy, and lands **QQ Official Bot interactive menu buttons, a unified remote task flow engine, and opt-in multi-channel remote command listeners for Telegram, Discord, and KOOK**.

### 🐛 Critical Fixes

- **Allow `v037_fast_precise` in Coastal Fishing S1 Config Pre-Check (P0)**: Added `"v037_fast_precise"` to `PiPipelineDeepMerger.VALID_CAST_STRATEGIES` to match `resource/interface.json` and C++ `cast_strategy.hpp`, and added end-to-end S1 validation tests across all 5 cast strategies on `PetitCoastalFishing`.

### ✨ Features & Enhancements

- **QQ Official Bot Interactive Menu & Remote Flow Controls**: Added interactive menu buttons, single-task execution (`onlyInstanceId`) & toggles, profile switching, live/daily fishing progress views, unified card formatting, and bilingual QQ Bot setup documentation.
- **Multi-Channel Remote Listeners (Telegram / Discord / KOOK)**: Added a shared `RemoteCommandEngine` and opt-in listeners for Telegram (`getUpdates` + inline keyboards), Discord (Gateway v10 + ActionRow buttons), and KOOK (WebSocket + CardMessage buttons), all strictly default-off with zero silent networking, constant-time owner authorization, and clean heartbeat/session cancellation on stop.

## [0.3.8] - 2026-12-16

> The `v0.3.8` stable release focuses on live-device stability and unattended fishing polish: it introduces **global unified Loomi Footprints claim scheduling**, **per-run ("Session") fishing statistics with single-session deletion**, and **coastal shoal/sand fish-shadow rejection**, while resolving dialogue-pill false clicks, mobile-map misrouting into Guide, bright-sea missed auto-eat & 4-stamina double-eat, pond `pond_water_ahead` false stops, task-switch black-screen/self-kill, silent virtual-display touch loss, preview touch lag, and fixed-fishing camera drift. The PI V2 resource pack now provides **32 tasks · 6 groups · 8 presets · 257 options**.

### ✨ Features & Core Upgrades

- **Global Unified Loomi Footprints Claim Schedule**: Added `Global_FootprintsUnifiedPolicy` (default scheduled daily at `05:50`, supporting interval/hybrid/realtime) alongside per-task "Use Unified Claim Time" toggles nested under `*_AutoClaimFootprints` across Fixed, Coastal, River, and Pond fishing (default on, completely hidden when the outer switch is off, while preserving full per-task schedules when turned off).
- **Per-Run Fishing Statistics View & Session Management**: Added `SESSION` scope to the Fishing Stats screen with embedded mode filter chips, `< Previous / Next >` session navigation, clickable session cards with per-run profit badges syncing full KPI/rarity/profit/species panels, and transactional single-session deletion with rollback protection.
- **Coastal Shoal & Beach Fish-Shadow Rejection**: Inverted the coastal fish-shadow ocean mask to keep pure deep ocean while subtracting tidal flats, shoals, and sand beaches, backed by a warm-sand fallback exclusion mask and strict water-gate rejection (no hollow rescue or 6px tolerance) without affecting inland river, pond, or bazaar fishing.

### 🐛 Key Bug Fixes

- **Dialogue Pill Isolation & Mobile Map Verification**: Narrowed `dialogue_choice` ROI and expanded top-right HUD detection away from action buttons and center toasts with zero-blind-click recovery guards; removed blind phone-map fallback coordinates, enforced phone-open verification, exact `"地图"` icon targeting excluding Guide/Memo/Codex, positive map-open validation, and automatic `×` exit on wrong fullscreen pages.
- **Auto-Eat Dual Fixes & Pond Line Fishing Polish**: Fixed bright-sea quick-food slot deferral on fishing loops, moved rod equipping ahead of stamina checks, tightened bright-sand cream false blocks, and added a single-bite guard against 4-stamina double-eat; removed the fatal `pond_water_ahead` 8s stop in favor of soil-protected tangent nudging, expanded cast reach, and guarded toolbar OCR & pitch locking.
- **Task-Switch Black Screen / Self-Kill & In-Place Virtual Display Touch Recovery**: Serialized display power control and unified queued-task `QueuedIdleHandoff` across power/collapse hooks, replacing production `finishAndRemoveTask()` with `moveAppTaskToBack()`; added L1–L3 in-place Shizuku/Root recovery for silent virtual-display touch loss (never recreating the display or touching physical Display `#0`, with 10s cooldown and circuit breaking), alongside preview touch-lag, sustained-press, and fixed-fishing post-catch water recentering fixes.

## [0.3.7] - 2026-12-16

> The `v0.3.7` stable release consolidates all `beta.1`–`beta.4` milestones and adds the optional **`v037_fast_precise`** fishing cast strategy, **smooth coastal patrol yaw control & deep dock unstuck**, **narrow asphalt pond steering fix (Issue `#19`) with `inland_seg` v4 INT8 lazy loading**, and **whiteline woodcutting hardening**, alongside virtual-display touch & API 30 stale-frame recovery, streamed masked telemetry privacy closure, and daily-task reliability fixes. The PI V2 resource pack now provides **32 tasks · 6 groups · 8 presets · 250 options**.

### ✨ Features & Core Upgrades

- **Optional `v037_fast_precise` Cast Strategy & Fishing Hardening**: Added the opt-in "0.3.7 Fast & Precise" cast algorithm (DPI-normalized damped opening jump, in-flight lag compensation, and reachability check while keeping `v034_classic` as default across all 5 fishing tasks); split `20s`/`60s` fishing timeouts with 3-ledger settlement, hardened solid/dashed reticle gating, and tuned stingray reel duty.
- **Smooth Coastal Patrol Yaw & Dock Unstuck**: Integrated `smooth_turn_servo` smooth cruise yaw controller with pitch guard, wide-pier bypass, visual closed-loop deep unstuck for large and small docks, and guarded seaward sidestep fallback for bridge post stalls with dedicated unit tests.
- **Pond Fishing Narrow Asphalt Fix (Issue `#19`) & `inland_seg` v4 INT8**: Resolved narrow 1-tile asphalt road steering drift in pond line fishing and switched to lazy-loaded `inland_seg` v4 INT8 segmentation.
- **Whiteline Woodcutting Hardening**: Improved whiteline lumber tracking, chopping transitions, and stall recovery for long unattended runs.

### 🐛 Stability, Privacy & Daily-Routine Fixes

- **Virtual Display Touch & Android Shell Hardening**: Strengthened per-slot touch lease isolation and preview fallback, API 30 trusted input tier and stale-frame recovery, `displayGroupId == 0` keepalive and permission handling, plus concurrency, diagnostic export, and navigation guards.
- **Telemetry Privacy Closure & Lazy AI Model Loading**: Refactored optimize-image uploads to streamed masked single-image compression closing `NET-01..04` privacy audit items; aligned calibration coordinates and lazy AI model loading.
- **Daily Task Fixes**: Enforced `5s` cooldown with modal reopen in Redeem Codes, skipped redundant world probe in Auto Cooking, and blocked blind modal clicks and fuzzy mis-purchases in Shop and general tasks.

## [0.3.7-beta.4] - 2026-12-15

> Builds on `v0.3.7-beta.3` with the new **ARC design system & visual Style Cards**, **QQ Official Bot two-way commands & notifications**, and **self-hosted three-channel telemetry** (replacing Sentry Cloud); resolves the `beta.3` P0 preview-touch regression, 5s cold-start white-screen false kill, and cloud-phone high-slot touch fallback; closes Issues `#16` (line-snap miscounted as "Unknown Catch"), `#17` (HyperOS 3 / Android 15 lockscreen diagnostics & low-FPS joystick dwell), and `#18` (cross-task kickout detection); adds **30 Hz button-ROI fast bite detection** and upgrades **Fixed Fishing** with fish-shadow gating, coastal casting strategy reuse, and post-catch water camera recentering. The PI V2 resource pack now provides **32 tasks · 6 groups · 8 presets · 242 options**.

### ✨ Features & UX Redesign

- **ARC Style System & Side-by-Side Style Cards**: Preserved the Default style while removing 4 legacy themes and the `:semi-icons` module; introduced the flagship **ARC** theme with Light / Dark / PureDark OLED (WCAG AA), tabular numerals, and restrained motion; replaced the style picker with live side-by-side Style Cards and refreshed `HomeScreen` (with `<440dp` responsive layout), Task Workspace, Fishing Stats, and Settings.
- **QQ Official Bot Channel (`/info` & `/status`)**: Added QQ Bot API v2 integration with Keystore-encrypted credentials, single-flight token refresh, automatic Markdown-to-plain-text fallback, and a generation-guarded WebSocket gateway supporting formatted push notifications, redacted `/info` OpenID helper, and owner-authenticated `/status` live progress queries.
- **Self-Hosted Three-Channel Telemetry & CI Secret Injection**: Migrated to self-hosted `telemetry.petitmeow.cn` with isolated crash/ANR envelopes, gzipped anonymous run & fishing summaries, and standalone optimize-image pack uploads; kept opt-in default-off zero silent networking with an in-memory bounded queue (20 items max, cleared immediately on toggle-off, zero disk persistence, system proxy preserved) and CI Secrets injection by release vs beta channel with zero plaintext keys in git.
- **30 Hz Button-ROI Fast Bite Detection**: Locked a compact `cast_stick_center` ROI using a pure-integer dual-ring LUT (`0.014 ms` mean/frame, covering dim inner gold rings and outer yellow waves; 100% recall / 0% FP on 187 live frames), dynamic baseline, 4-quadrant glare/sunset guards, 30 Hz deadline polling, on-demand idle HUD checks, and zero pre-wait blocking on Fixed/Pond casts.
- **Fixed Fishing Upgrade (Fish-Shadow Gating, Coastal Strategy & Water Recenter)**: Unified Ocean / BazaarCanal / Inland water & shadow detection (explicitly warning and using visual gating without blind casts when models are absent), added a dedicated zero-left-stick shadow wait loop (2-frame confirmation, gold priority, step-budget exempt), reused the `v034_classic` coastal aiming strategy with strict-hit cancellation, and added bounded right-side post-catch camera recentering back onto water (`Fishing_RequireFishShadow` & `Fishing_PostCatchRecenterWater`, default on).

### 🐛 Critical Bug Fixes (P0 & Issues #16 / #17 / #18)

- **P0 Preview Touch, Cold-Start White Screen & Cloud-Phone High-Slot Fix**: Refactored `InputLeaseManager` to true per-contact slot isolation (automation low slots vs preview `15..8`, per-contact `touchUp` cleanup without global `ACTION_CANCEL`) restoring manual preview control during `PetitAutoReel`; raised cold-start white-screen tolerance to `28s` with `stop_signal.json` failure attribution (stopping false "cancelled by user" logs); removed hardcoded `contact == 0` in `PreviewShellGestureTracker` for cloud-phone high-slot fallback.
- **Issue #16 (Line-Snap Miscounted as Unknown Catch)**: Captured `run_reel_loop` transition `center_toast` crops, red-tension state, and white-pixel XOR pop-in evidence; expanded 9 snap keywords, widened 16:10-safe snap ROI, and filtered left-memo noise; unified all fishing paths on Fail-Closed `detail::settle_reel_outcome` (eliminating false "Unknown Catch" records and attributing escapes to `hooked_lost`).
- **Issue #18 (Kickout Detection Across All Tasks)**: Hardened 16:10 multi-scale modal cues with an unconditional `8s` low-frequency OCR fallback and 31 hard-block keywords preventing false auto-relogin on "please log in again" prompts; decoupled coastal patrol `4s` checks from `raw_deep_ocean_ratio`; guarded accidental-dialogue recovery, shop purchase, and redeem polling against clicking "Exit Game" / "Confirm" inside throttle windows; extended kickout circuit-breaking & `network_fatal` propagation to woodcutting, cooking, crafting, shop, redeem, NPC chat, and assist tasks.
- **Issue #17 (HyperOS 3 / Android 15 Lockscreen Diagnostics & Low-FPS Joystick Dwell)**: Bundled bounded, redacted `debug/logcat/*` with duplicate-path disambiguation into diagnostic exports and persisted `displaySummary` on create/finish (isolated from foreground runs); surfaced `displayGroupId == 0` / missing `ALWAYS_UNLOCKED` lockscreen guidance recommending the built-in pure-black screen saver; refined API 34+ 5-tier virtual-display fallbacks; escalated `VirtualJoystick::reseat()` `DOWN -> MOVE` dwell (`75ms`/`90ms`) to prevent 15 FPS same-frame touch swallowing.

## [0.3.7-beta.3] - 2026-12-15

> Builds on `v0.3.7-beta.2` with a **51.9% APK size reduction** (standard offline `arm64-v8a` shrunk from `121.44 MiB` to `58.38 MiB`), a new ultra-compact **`arm64-nomodel` APK (`30.94 MiB`)** and optional `FP32` addon pack, complete cloud-phone API 29 touch fallback and virtual-display 15 FPS exit/wake fixes with 20+ new diagnostic telemetry fields, all four P1 stability hardening tracks, 11-round real-device daily-routine hotfixes, actionable world-probe failure guidance, and automatic obsolete-config pruning.

### ✨ Features & Release Packaging

- **51.9% APK Shrink, `arm64-nomodel` & Optional FP32 Pack**: Enabled Release resource/locale/DEX shrinking, dropped 6 unreferenced native libraries, compressed app icon to 8-bit indexed PNG, converted PaddleOCR `det`/`rec` weights to lossless `FP16-B` (11/11 exact text match), shipped INT8 primary vision models in standard APKs, and enabled Android Release ThinLTO (`arm64-v8a` `libpetit_agent.so` down to `5.23 MB` with 16KB page alignment); CI now publishes `PetitMeow-<ver>-arm64-nomodel.apk` and optional `PetitMeow-models-fp32-v<ver>.zip` with order-independent updater isolation so standard users are never downgraded to nomodel builds.
- **Cloud-Phone Touch Fallback, Preserve-Root Mode & 15 FPS Telemetry**: Added argv-only `ShellTouchFallback` strictly gated to `displayId > 0` (aborting cleanly under `StaleFrameGuard` blocks) to resolve total touch failure on API 29 cloud phones; added opt-in "Preserve Root" compatibility mode (default off, allowing only UID `0`/`2000`); fixed missing background wake on run start, added 3s detach debounce, 120s own-group grace, and opt-in virtual-display focus boost (guaranteeing immediate Display `#0` focus restoration on reject/detach); added 20+ honest `display.json` telemetry fields (`null` when unobserved), double-redacted `app_tail.log`, and strict `executionId`-scoped `report.json` bundling.
- **Actionable World-Probe Guidance & Auto-Pruning Configs**: Replaced cryptic `PetitStartGame` failure logs during implicit readiness probes with clear guidance ("switch to game world or enable Start Game") and forwarded `primaryErrorCode` into `ExecutionResult.Failed` (fixing `primaryFailure: null` in `progress.json`); removed obsolete business-layer config aliases in favor of automatic load-time pruning.

### 🚀 Stability, Navigation & Daily-Routine Fixes

- **Fishing & Coastal Patrol Hardening (P1-4)**: Added `#536` 2-overshoot downgrade, `#603` isolated `CastCalibrationStore` & `RouteRecast` (keeping `v034_classic` default across all 5 fishing tasks), `#382` `52px` pier clearance, `#468` `1.5s` backoff recovery, and 12 coastal/touch state-machine fixes.
- **Mapping Navigation & Pitch Control (P1-6)**: Preserved `elevation.bin` jump costs, atomic cache generation publish/reload protection, offline `b_only` island safety, pure C++20 `#414` optical-flow pitch stabilization, and `#385` post-home movement steps.
- **Android Shell, Real-Device Daily-Routine Hotfixes & Build Speedups (P1-7A/B)**: Added `InputLeaseManager` multi-touch isolation (0 AIDL changes), session-epoch stale-frame guard, and 20 shell/routine fixes; landed 11-round live daily-routine hotfixes (phone sub-app return to world, 2.5s encyclopedia desk wait, dark keyboard redeem fallback, broadcast-aware auto-dialogue with dual-channel payment forbid guard); added shared `ccache`, parallel Gradle test forks, 16-shard CTest, and `preBuild` asset decoupling.

## [0.3.7-beta.2] - 2026-12-15

> Builds on `v0.3.7-beta.1` with active 5x AutoCook, 5x Assist Crafting, 4-tab custom multi-item Shop Bulk Buy, cross-`06:00` session splitting & compliant profit estimation, 12-channel protocol-native formatted notifications, `0.8s` dynamic-polling Loomi Footprints with nested fishing schedules, full root-cause fixes for inland white-line fishing and 15 FPS virtual-display manual control, real-device 3/3 verified friend-visit dock-exit recovery (removing the in-menu unstuck button from coastal tasks), and 100 lossless mobile-native templates. The PI V2 resource pack now provides **32 tasks · 6 groups · 8 presets · 240 options · 50 pairs (100 lossless 720P/1080P) visual templates**.

### ✨ Features

- **Active 5x Auto-Cooking (`PetitAutoCooking`)**: Complete feature set (active auto-cook & assist-only modes, white/blue/purple/gold quality ceiling with hard rejection of radiant/unknown slots, optional 5x max-batch auto-scaling with 2-frame post-scale quality re-verification, max rounds, and UID-masked Miracle Feast auto-screenshots), adding 6 lossless mobile 720P/1080P templates, mobile-calibrated slot/HQ-modal ROIs, and 2-frame transition stability checks.
- **5x Assist Crafting (`PetitAssistCrafting`) & Exploration Synergy**: Added standalone crafting and mutually-exclusive `PetitExplorationAssist` integration (preventing dual-taps on shared skip icons and workbench cream-panel false pauses) with active/assist modes, optional 5x max-batch, max rounds, skip reuse, auto-continue/accept, and 3 lossless mobile templates.
- **4-Tab Custom Multi-Item Shop Bulk Buy (`PetitShopBulkBuy`)**: Added a grouped multi-item picker (`ShopBuyCatalog` / `ShopBuyListEditor`) organized by the 4 real shop tabs (`Memo Wishlist`, `Groceries`, `Gardening`, `Fashion & Home`) allowing preset toggles and arbitrary custom item names (UTF-8 `<=40` codepoints synced across Kotlin & C++); C++ uses mobile-verified 100% PP-OCR item-name targeting, fixed 4-tab underline scanning, warm-beige modal OCR + merged-total balance verification, 1-item-limit direct purchase, full-slider max-batch, and a 4-step NPC goodbye exit chain.
- **Cross-`06:00` Session Splitting & Compliant Fish Profit Estimator**: `FishingStatsStore` splits overnight sessions cleanly at local `06:00` (`schemaVersion=1`, `rolloverSplit=true`, zero ghost slices) with 4-layer `100.0%` catch-rate capping; added `FishProfitEstimator` + `ProfitEstimateCard` backed by numeric-only `fish_prices.json` (139/139 live fish, `loomix.fun` CC BY-NC-SA 4.0 non-commercial attribution) comparing direct sell vs. Fish Soup processing.
- **12-Channel Protocol-Native Notifications & Atomic Run Permit**: Rebuilt formatting across all 12 built-in channels (ServerChan Markdown, closed-tag Telegram HTML, Discord/Webhook semantic Embeds, DingTalk double-space Markdown, KOOK CardMessage with KMarkdown fallback, RFC-2046 HTML+CID SMTP, APNs 4KB Bark, clean Qmsg/V3 text cards, Gotify Markdown, single-pass JSON-escaped CustomWebhook), wired live profit estimates, manual-stop pushes, throttled progress updates, compact mode, per-channel auto-push pause, and start-frozen SHA-256 recipient permits (Astra `05-05`).
- **`0.8s` Dynamic-Polling Footprints & Nested Fishing Schedules**: Tightened separate top-tab badge ROIs to avoid selected yellow-pill bleed; replaced fixed waits with bounded `0.8s` polling requiring both ready state + gift badge + yellow claimable button before tapping, post-tap claim verification, and positive main-world HUD return confirmation; upgraded `*_AutoClaimFootprints` across all 4 fishing tasks to PI V2 nested options (completely hidden when off; exposing `interval`/`scheduled`/`hybrid`/`realtime` modes, idle-gap avoidance, and claim scope when enabled) plus `#563` fishing diagnostic funnel & `p50/p95` timing summaries.
- **Food-Bag 3x Misopen Circuit Breaker & Exploration Safeguards**: Added 4 lossless `food_bag_*` mobile templates, misopened food-bag cleanup, and a 3-consecutive-misopen circuit breaker (reset strictly after 2 genuine stamina restorations, immune to idle-tick bypass); handled mobile axe-swing quick-food slot hiding; aligned pickup `tap`/`hold`/`step_forward` modes, exact `"打开"` filtering, and `150ms` dialogue close-rebound protection with bounded `Typing`/dots deadlock recovery.

### 🚀 Improvements & Fixes

- **Inland White-Line Pond Fishing Root-Cause Fixes**: Decoupled sustained multi-touch cruising (`route_cruise`) from sprint taps (preserving single-touch fallback) to eliminate per-step release pauses; widened collinear/water-safe `body_bridge` for long outfits (`177px` occlusion); added tilled-soil-protected water masking against dark-canopy false water plus 6-tick canopy inertia; decoupled `kMaxGuideBackSteps` from corner reacquire, bounded 180° ping-pong bypasses, prevented 90° corner overshoot reversals, added guarded `reseat` + dry orthogonal bypass for `pond_movement_stalled`, and prioritized `inland_seg_int8` under low-core `auto` budgets.
- **Virtual-Display Manual Control 15 FPS Fixes**: Added API 34+ `VirtualDisplayConfig.Builder.setRequestedRefreshRate(60f)` with full fallback; added bounded 30s touch-renewed `CompatManualKeepAliveLease` for compat-tier manual preview (hard-blocking Display `#0` and releasing immediately on sleep/detach/stop); moved high-rate `touchMove` off `SessionViewModel`'s serial queue via 16ms per-contact coalescing with strict `DOWN`/`UP` barriers and 32ms overlay throttling; exposed honest `SF`/`CAP` FPS sources and a non-blocking main-screen switch hint.
- **3/3 Verified Friend-Visit Dock-Exit Unstuck & Removal of Coastal Menu Unstuck**: Upgraded `try_unstuck_recovery` using RMX3888 3/3 (100%) virtual-display calibration (Phone → Friends → Star Friends → Interact → Visit Planet → safe cutscene skip → top-bar wooden Home button + confirm → verified home dock arrival → top-down pitch lock → north dock exit → wide east buffer with stall-adaptive west fallback → `+180°` vision-guided walk/360° scan to coastline → `90°` parallel handoff away from pier); removed the in-menu "Unstuck" button logic and options (`CoastalFish_MenuUnstuck` / `CoastalPickup_MenuUnstuck`) from coastal tasks while silently ignoring legacy `enable_menu_unstuck` payloads.
- **Lossless Template Optimizer, Native Mobile Replacements & Stamina ROI Fixes**: Added `scripts/optimize_templates.py` aligned to `png_loader.cpp` (`memcmp==0` across all 100 templates) and replaced 7 high-frequency placeholders with native mobile assets; fixed mobile hollow-orange `0` pixel cap (`135 -> 190`) and 6 `low_stamina_*` ROIs shifted `25px` down; landed Astra Tier-A quick wins (straight-line smart sprint, 20:9 wide fish pre-filter, sorted schedule triggers, no silent main-screen calibration fallback, disconnect touch cleanup) and 5 Android `medium` hardening fixes.

### 🔧 CI & Build Security Hardening

- **Release Signing & Script Safety**: Blocked `ephemeral` signing from releases and MirrorChyan in `release.yml`, enforced `apksigner` checks and `:build-logic:convention:test` + `:core:testDebugUnitTest` in `_build-and-check.yml`, scrubbed hardcoded debug tokens/local paths via `scripts/dev-env.ps1`, added SHA-256 atomic MaaFramework swaps and `agent-dist/.variant-manifest.json` debug/release isolation, bumped `PETIT_ABI_LAYOUT_REV=2026121501`, and rebuilt dual-ABI `libpetit_agent.so`.

## [0.3.7-beta.1] - 2026-12-15

> Builds on `v0.3.5` with official-baseline + CPU-clock device evaluation, version-driven CI releases, in-game network disconnect auto-reconnect, coastal no-catch auto-stop & interruption attribution, 4-class `480×288` `inland_seg` v6 + INT8 upgrade, and opt-in online redeem-code sync. The PI V2 resource pack now provides **30 tasks · 6 groups · 8 presets · 187 options**.

### ✨ Features

- **Official-Aligned 4-Tier Device Config Check with CPU Clock Probing**: Extended `CpuTopologyProbe` with read-only per-core max clock, high-perf core count, and frequency cluster probing (plus optional API 31+ SoC display) and aligned `DeviceConfigEvaluator` to *Petit Planet* official 6 GB min / 8 GB recommended carveout RAM baselines and 4-tier clock thresholds (`<1.6 GHz` unusable, `1.6–2.2 GHz` warning, `>=2.2 GHz` recommended, `>=8 cores && >=2.8 GHz` or `>=12 threads && >=2.3 GHz` optimal; SELinux unreadable clock never triggers false warnings and caps at `RECOMMENDED`), expanding the Settings check dialog to 8 live metrics with an official reference card.
- **In-Game Network Disconnect Auto-Reconnect (`NetworkReconnectGuard`)**: Mounted modular, mobile-dynamic-ROI disconnect detection and recovery across routine, patrol, pond, fixed fishing, and beachcombing loops (3 retries per 10 min sliding window, 90s reentry timeout, title-screen reentry, and 2-frame main-world verification), with unconditional zero-tap hard blocking on manual login/CAPTCHA/remote-login, payment, and pure-exit modals (`@@PETIT:RISK@@` + preserved `network_fatal` attribution).
- **Coastal Patrol No-Catch Auto-Stop, `VisitUnstuck` Linkage & Interruption Attribution**: Added `CoastalFish_NoCatchStopMin` (default `5` min, options `0/3/5/8/10/15`) excluding pauses, loading frames, unstuck, and reconnect durations, resetting only on confirmed catches; startup coast search failure, lost coast, and no-catch timeout share one `VisitUnstuck` recovery quota before cleanly stopping and persisting `no_catch_timeout` / `coast_search_failed` / `network_fatal` in `FishingStatsStore` (backward-compatible with legacy ledgers).
- **4-Class `480×288` `inland_seg` v6 + Static INT8 & Pond/Woodcutting Upgrades**: Upgraded `inland_seg.onnx` to 4 classes (`480×288`, adding `tilled_soil` road guidance) with a matching 99.59% pixel-agreement static QDQ `inland_seg_int8.onnx` and synced all 3 copies of `THIRD_PARTY_NOTICES.md`; added bottom-first fish sorting, `DEAD_END=3` & off-track reacquire, 3-frame touch-only blurred pass-modal recovery, optional straight-segment sprint (`PondFish_EnableSprint`, default off, full left-stick push before secondary sprint tap), and optional AI line detection for woodcutting (`TreeChopping_LineDetector`, default `cv`).
- **Opt-In Online Redeem-Code Sync & Hashed-UID History**: Added on-demand online redeem-code sync (`RedeemCodeSyncRepository` + `RedeemCodesDialog`, strictly zero silent background networking, UTC+8 `expires_at` filtering, offline fallback) with truncated `SHA-256` account buckets (`acct_<16hex>`, zero plaintext UID persistence/logging, excluded from portable backups) plus phone-panel blank loading grace waits.
- **Unlocked `gold_priority` Target Quality**: Wired `gold_priority` end-to-end across C++ enum validation and `interface.json` (fixed, coastal, and pond fishing) while keeping `v034_classic` as the default cast strategy across all 5 fishing tasks.

### 🚀 Improvements & Fixes

- **Routine Claim, Overlay & Fish Catalog Fixes**: Moved `"金黄突额隆头鱼"` from `EXTRA_FISH_NAMES` to `OCR_FISH_ALIASES` so it maps into the golden fish catalog; fixed `PetitClaimEncyclopedia` static `header_roi` scroll stall and added new-record skip, dual-column, and gift-box scanning; fixed `PetitClaimBazaarDaily` to auto-travel to the Bazaar when invoked elsewhere; added Season Pass Daily Gift and unique-candidate blank-area overlay dismissal.

### 🔧 CI & Release Automation

- **Version-Driven CI Releases (No More `preview` Suffixes or Auto-Builds on Regular Commits)**: Reworked `.github/workflows/ci.yml` (`CI (Version Release)`) and `scripts/ci_preview_version.py` and removed `nightly-preview.yml`; regular commits pushed to `main` no longer trigger builds or releases, while updating `resource/manifest.json` and `resource/interface.json` to a new matching SemVer version automatically builds all 3 ABI APKs + resource packs and publishes directly as `v<version>` (pre-release or stable determined automatically by the version string).

## [0.3.5] - 2026-12-14

> Consolidates all fishing vision, dual-precision ONNX, route-based gathering/fishing, inference throttling, diagnostics, and multi-server upgrades since `v0.3.5-beta.1` / `v0.3.5-beta.2`. The PI V2 resource pack now provides **30 tasks · 6 groups · 8 presets · 184 options · 10 pipeline JSONs · 30 C++ custom actions · 8 offline `--probe` ops · 62 MCP tools + 6 read-only resources**.

### ✨ Features

- **Global Game Server Selector (Official / Bilibili / Global / Custom)**: Added global `Game_ClientServer` (`GameServerPackageResolver` single source of truth) supporting `official` (`com.miHoYo.Planet`), `bilibili` (`com.miHoYo.Planet.bilibili`), `global` (`com.HoYoverse.Planet`), and `custom` (`Game_CustomPackage`), automatically wired across launch/stop, island map, and blueprint tasks (per-task overrides remain supported).
- **All 7 Bundled Vision Models with Full Static INT8 QDQ Dual Precision (14 Non-OCR `.onnx` Files)**: Completely removed legacy `fish_n_640.onnx` and bundled `fish_det` (v6 FP32 `12,706,988 B`), `coastal_seg` (`@3754c25`), `reticle_cls` (`@a326d64`), `inland_seg`, `beach_seg`, `beachcombing_det`, and `beachcombing_det_crop` alongside all 7 static QDQ U8S8 INT8 variants (`*_int8.onnx`), backed by unified `scripts/quantize_onnx_models.py`, legacy directory fallback resolution, and 7-model `--probe inspect_coastal_ai` diagnostics.
- **Inland `inland_seg` White-Line Pond Fishing Integration**: Integrated `inland_seg` (FP32/INT8) 3-class inland water and white-line segmentation into `PetitInlandLakeFishing` (`task_pond.cpp`, `line_route.cpp`, `water_fish_vision.cpp`; no morph-open on white lines, 3×3 ellipse open on water only) alongside 7 road materials.
- **Default-On `beach_seg` 4-Step Safety Dual-Model Synergy & Shoal Nav Isolation**: Enabled `beach_seg` + `coastal_seg` 4-step safety synergy by default (Step 1 pier/HUD erasure, Step 2a true-green/night-star grass suppression, Step 3 sunset-glare dual-model confirmation, Step 2b/4 shoal topology filtering & sand healing) while strictly keeping walkable shoals out of the navigable deep-ocean mask `ocean.mask_small` (isolated into `beach_shoal_mask_small` and `tidal_mask_small`).
- **15-Class Beachcombing Dual Detectors (`beachcombing_det` + `beachcombing_det_crop`)**: Added `beach_vision.{hpp,cpp}` with tiered confidence gating across 15 classes, dry-sand decorative-shell suppression, `512×512` crop verification for distant clawed lobsters, bounded `{6, 9}` raised-claw warning pause guard (`4.5s` cap + `3.0s` bypass cooldown), and class-14 `reef_rock` `4px` deep-ocean mask erasure, falling back seamlessly to classical LAB salience when absent.
- **Collapsible 7-Model Precision Switch UI & `<=50%` Real CPU Core Hard Cap**: Added `CpuTopologyProbe` (reading `/sys/devices/system/cpu/{possible,present,cpu[0-9]+}` to avoid big.LITTLE online-core jitter) paired with C++ `compute_ort_hard_cap`, enforcing `max(1, (realCores * 50) / 100)` ORT threads (locking serial single-thread protection when capped at 1); upgraded Per-Model Precision into a collapsible, responsive columnar card list across all 7 managed models (excluded from portable backups).
- **4-Tier Live Device Config Check, Pre-Start Risk Warning & Left-Sidebar Announcements**: Added the pure-Kotlin `DeviceConfigEvaluator` (`UNUSABLE > MAY_HAVE_ISSUES > OPTIMAL > RECOMMENDED`) and `AndroidDeviceHardwareProbe`, wired **Check Device Config** into Settings → Performance & Thermal Guard (7 live hardware/runtime metrics, full 4-tier criteria, and one-tap warning restore), added pre-start warnings for risky/unusable devices on manual UI starts (Activity dialog + FloatingX-safe in-panel overlay card, local-only "Never prompt again" excluded from portable backups, schedules and MCP exempt), and updated `MaaAnnouncementDialog` to an MAA-style left vertical sidebar with rounded accent indicator.
- **4 Unified Cast Strategies & 196-Point Calibrated Cast Sector (Issue `#712`)**: All 5 fishing tasks now support `v034_classic` (default 0.3.4 algorithm), `mobile_refined`, `center_recheck`, and `flick_cast`. Calibrated from 196 real-device points: stick center `(1132, 526)@720P`, `R_max = 120 px`, Anti-Windup clamp `114 px`, `>=260ms` stationary hold to avoid Unity 250ms camera-turn misdetection, body-locked sector `[173, 510] px × [±55°]`, pre-cast body alignment gate `|Δθ| <= 45°`, `t=0.30s` red-knob early abort, and DPI inverse gain `K_inv`.
- **Constant-Pixel-Speed Camera Yaw & DPI Compensation (Issue `#10`)**: Capped discrete open-loop camera yaw at `<= 650 px/s` below the Fling Boost knee (`720P` cruise `540 px720/s`, `1080P` cruise `420 px720/s` / `630 physical px/s`) with unified precedence (session online calibration > global calibration cache > DPI formula: `0.215 deg/px720` at `720P@240dpi`, `0.264 deg/px720` at `1080P@280dpi`).
- **White-Line Woodcutting (`#427`), Calibrated Paving (`#470`) & Inland Pond Fishing (`#473`)**: Added task #30 `PetitInlandLakeFishing` (with preset `InlandLakeFishing`, 7 road materials `white_line` / `urban_asphalt` / `retro_street` / `square_stone` / `fan_stone` / `multi_road` / `custom`, bobber-splash polling, and bounded return-to-road); upgraded `PetitAutoWoodcutting` to white-line road woodcutting (`Wood_SpeciesMode` 5 tiers + low-texture optical-flow fallback while keeping panorama cache support); split dedicated preset `CoastalPatrolAcceptance` (`PatrolOnly = on`) while restoring `CoastalFishing` to normal fishing (`PatrolOnly = off`).
- **Phase-Aligned Static Redness Background Subtraction (`#482`) & Radiant Catch Screenshots**: Added `ReelBackgroundModel` (1/4-scale Hann phase correlation + `>=0.30s` min-redness subtraction across `R - max(G,B)` and `R - G` to reject static red piers/lamp posts/pink sand); added per-task radiant catch auto-screenshots across the 4 primary fishing tasks with safe directory validation and default-on bottom-right UID masking.
- **3-Tier Coastal Sprint & 8-Tier Neighbor NPC Chat (up to 150 / Infinite)**: Added `CoastalFish_ContinuousSprint` (`smart` default / `always` / `off`); expanded `NpcChat_Rounds` to 8 tiers (`1` / `5` / `10` / `20` / `50` / `100` / `150` / `infinite` until manual stop) with reacquire wait and hardened dialogue pill FSM.
- **Planet Blueprint Pack Manager & Offline Dry-Run Preview (`PetitPlanetBlueprintBuild`, Experimental Read-Only)**: Added `BlueprintPackManagerSheet`, `BlueprintDiffService`, 8 MCP blueprint tools, and `petitmeow://blueprints/active` for pack management, 3-way diffing, KEEP zone checks, and zero-touch `dry_run` topological batch previews; automated placement (`verified_batch`) remains fail-closed blocked by the B1/B3 calibration gate (`zero_touch_guaranteed`).
- **S0.5 Unified 6-File Redacted Diagnostic Bundle & 6-Category Masked Runtime Shot Pack**: Added `export_diagnostic_bundle` MCP tool and one-tap export even when `executionId == null` (`manifest.json`, `summary.txt`, `events.jsonl`, `progress.json`, `display.json`, `config.redacted.json`); unified the 6-category UID-masked runtime diagnostic capture ZIP pack under the secondary opt-in telemetry toggle with `.staging/` atomic masking, sample count/size display, export, and clear controls.
- **Foreground Mode Unlock, Virtual Display Migration & P0/P1 Preview Pacing**: Unlocked foreground/primary display execution and live migration between primary and `720P` / `1080P` virtual displays; added default-off (`PreviewMode::kPassthroughOff`) P0 per-frame telemetry, pure C++17 P1 `RealFramePacer` (touch preemption, frame dedup, epoch isolation, lazy BGR24), and offline `scripts/preview_quality_validator.py`.
- **Calibration Panel Overhaul & Dynamic Contributors List**: Rebuilt the live calibration UI with vertical scrolling, slot reset, and icon/overlay size preview; added a dynamic merged contributors avatar list in Settings → About (with offline bundled fallback).
- **Expanded MCP Server & Offline Probe Ops**: Grew MCP to **62 tools (19 `READ_ONLY` / 19 `CONFIG_WRITE` / 24 `VIRTUAL_DISPLAY_CONTROL`) + 6 read-only resources** (adding `export_diagnostic_bundle`, `inspect_resources`, `manage_resources`, and 8 blueprint tools) and `libpetit_agent.so --probe` to **8 ops** (`+inspect_coastal_ai`).

### 🚀 Improvements & Fixes

- **1080P Physical Short-Side `PETIT_DISPLAY_SHORT_SIDE` DPI Fix**: Passed real physical short-side pixels via `PETIT_DISPLAY_SHORT_SIDE` (`PetitAgentEnv` → C++ `VirtualJoystick` / `cast_strategy`), fixing DPI sensitivity and yaw/cast speed-cap miscalculation on 1080P devices when framework screenshots are captured at 720P.
- **Keep Rod Equipped After Coastal Cast**: Stopped all 4 cast strategies from repeatedly opening the toolbar to stow the fishing rod after each coastal fishing attempt (moving while holding the rod works directly) and passed the latest frame into reel fallback handling.
- **Active Thermal & Risk-Popup Safety Guards**: Documented and verified active `:core` `ThermalGuardPolicy` (`42°C` 3× frame throttling, `45°C` pause/cooldown with `41.5°C` / `40.5°C` hysteresis), `RiskPopupCircuitBreaker` (`@@PETIT:RISK@@` immediate stop on remote-login kick / CAPTCHA / account risk), and the default-on Thermal Guard toggle in Settings.
- **Coastal Patrol, Pier Bypass & Runtime Reliability**: Hardened pier envelope cooldowns and sprint braking, dawn/dusk sand & tidal-flat false-positive filtering, boulder deadlock recovery, monotonic-clock frame waits, `executionId`-bound stop acknowledgments, isolated Accessibility run state, bounded foreground-service shutdown, map switch rollback, config parse rollback, widescreen pillarbox exclusion, and startup policy modal guards; streamlined the Task workspace layout.
- **NDK 29 Dual-ABI 16KB Alignment & Build Hardening**: Supported `arm64-v8a` and `x86_64` ABIs with enforced 16KB (`0x4000`) ELF `PT_LOAD` alignment checks and fixed `:core` R8 serialization keep rules.

### 🔧 CI & Documentation

- **Automated Bilingual README Contributors Sync CI**: Upgraded `scripts/sync_contributors.py` and `.github/workflows/sync-contributors.yml` (daily `19:30 UTC` + non-bot `main` pushes + manual dispatch) to merge PetitMeow and upstream contributors (bot-filtered, 0-diff idempotent) across `contributors.json`, `CONTRIBUTORS.md`, `README.md`, and `README.en.md`.
- **Categorized Release Notes & Full Documentation Sync**: Added commit-categorized release notes in `release.yml` and updated bilingual `README`, `BUILDING`, `CHANGELOG`, architecture docs, user manuals, MCP guide, CI workflow docs, mobile asset/nav index, setup skill, and all 3 `THIRD_PARTY_NOTICES.md` copies.

## [0.3.5-beta.2] - 2026-12-13

- Added global game server selector (Official / Bilibili / Global / Custom) and unified cross-end config semantic hashing.
- Updated `fish_det` / `coastal_seg` models, overhauled the calibration panel & overlays, and streamlined the Task screen top bars.
- Added the Settings → About dynamic contributors avatar list, `sync-contributors.yml` workflow, symmetric pier bypass, and sprint joystick recovery.

## [0.3.5-beta.1] - 2026-12-13

- Landed S0.5 unified 6-file redacted diagnostic bundle and `export_diagnostic_bundle` MCP tool.
- Added continuous coastal sprint option & visual loop, MCP display ID / manual preset persistence and clean exit, privileged storage grant crash fix, and bootstrap UUID log redaction.

## [0.3.4] - 2026-12-11

### ✨ Features & Improvements

- **Flat Max-Zoom Mapping & Rectangular BPP Framing**: Added `flat_grid` max-zoom stitching with BPP 208x144 terrain fusion, ocean-aware margin flattening (eliminating left-edge sawtooth artifacts, 45-degree seams, and sand extrusion), 1:1 rectangular grid framing via `frame_pano_to_grid_box`, and simplified map init/update options.
- **Cached Game Terrain (`BTID`/`NVDB`) 4-Tier Fallback & M-Map Player Search**: Integrated the 4-tier `BTID`/`NVDB` cached game terrain fallback chain and added player-name-guided M-map search with wider off-screen tracking; fixed `flat_max_zoom` zoom handling in `NavSession::try_attach` so ready cached maps take priority for coast navigation and beachcombing calibration / A\* shore return; switched min-zoom to tapping the left zoom-out button and calibrated sprint speed to `1.82 tiles/s`.
- **Two-Tier Unstuck Recovery (Issue #7)**: Added Tier-1 menu unstuck (default ON) and Tier-2 visit-planet unstuck (default OFF) to Coastal Fishing and Coastal Pickup with a 90s cooldown and 2-attempt cap.
- **Dataset Capture & NEON/CI Upgrades**: Saved per-fish-shadow metadata snapshots in opt-in dataset capture; applied the NEON v3 optimization patch while keeping debug symbols for native crash analysis; split multi-ABI CI into 3 build legs and stripped UTF-8 BOMs from helper scripts.

### 🐛 Bug Fixes & Tuning

- **Reeling, Fishing & Coastal Patrol Fixes**: Fixed large-fish reel line snaps (higher hold duty cycle, no-red-line heartbeat, continuous-hold alignment, and post-cast rod stowing), snowfield deadlocks, periodic joystick stutter, frequent patrol turnarounds, high deep-ocean scan thresholds, and dock unstuck stalls (jumping while pushing out); verified turnarounds by side flip with physical backoff when under-rotated; degraded map-nav for the current session after consecutive false-shore detections instead of aborting the task; decoupled inland classification from `ocean_ratio`, set default fishing stop targets to `100 fish / 180 min`, and added score/geometry filtering plus Simplified/Traditional normalization to fish-name OCR.
- **Footprints & Panel Detection**: Switched Romi Footprints claiming to recognition-driven transitions waiting for the Daily tab (replacing blind sleeps); added pixel-first detection and geometric close-button localization for consumable/bag panels ahead of OCR.

## [0.3.3] - 2026-12-10

### ✨ Features

- **Training Dataset Pipeline & Telemetry Notice**: Added the opt-in training dataset capture pipeline (with English sample logs satisfying source i18n gates) and a one-time thank-you dialog after telemetry consent.
- **Coastal Preset Startup Wiring**: Included the game-launch task in the `CoastalFishing` one-click preset.

### 🐛 Bug Fixes & Performance

- **Stability, Concurrency & Privacy Hardening**: Fixed 4 P0 freezes, orphan poll loops, and broken alarm chains plus 2 high-severity privacy leaks; added a runtime watchdog to the Accessibility backend so a hung `MaaTaskerWait` never leaves the port permanently busy; restricted PI external links to public HTTPS, blocked WebView downgrades, and stripped bootstrap tokens from logs; converted confirm dialogs to state-driven UI, atomically cleared schedule signals, failed explicitly when FGS is not ready, and isolated Intent consumption errors with serialized trigger-log writes.
- **Option Overrides, Aiming & Patrol Recovery**: Fixed task `option` override loss; refined solid-line centering, full-boundary stick clamping, and approach step counts; added verifiable turnarounds with side-reset rechecks, static obstacle memory, entry overworld verification, and inland 180° backoff, raising the distance-fallback threshold from `420` to `600`.
- **Memory & Build Fixes**: Cropped reel frame caches to the catch-toast ROI only (cutting 9 full-frame clones from `~25 MB` down to `~2 MB`); removed a duplicate `floatingx-compose` dependency that broke CI manifest merging.

## [0.3.2] - 2026-12-09

### 🐛 Bug Fixes & Improvements

- (Shallow Tidal-Flat Stuck & Red-Reticle Loop Fix) Separated fishable deep ocean from un-fishable shallow tidal flats end-to-end across coastal fishing and coast navigation:
  - **Deep vs. Tidal Mask Isolation (ONNX + Classic)**: Preserved `raw_deep_mask_small` and `raw_deep_ocean_ratio` independently from Branch 7b tidal-flat fallback on both ONNX and classic paths, tightened ONNX fish water tolerance to `6px`, and blocked tidal-flat expansion during fish detection/reacquisition.
  - **Strict Deep-Ocean Verification for Eye-Level Scan & Coast Nav**: Added `require_deep_ocean_stop=true` during shallow-beach escape walks and gated `scan_360_in_place(raised=true)`, `SurfAwareOceanCheck::arrived_at_coast()`, and Tier-2 arrival checks on raw deep-ocean coverage (excluding sky-only frames) so shallow surf no longer false-locks and skips map-nav recovery.
  - **Fast Red-Reticle & Reject-Toast Abort**: Added `AimCastStatus::CastRejected` / `FishAttemptResult::CastRejected`, piggybacking `is_reject_cast_texts` onto existing throttled `center_toast` OCR plus fast cancellation on sustained `BobberState::Red` (`>=10` frames & `>=1.2s`); 2 consecutive coastal rejections trigger cooldown-free map recovery (or turnaround/stop in one-way mode), while fixed-spot fishing stops immediately with `RejectCastSpot`. Also moved the `14s` shallow-patrol escape timer ahead of fishing attempts, removed the `ocean_ratio < 0.25` cap on `wading_bias`, and added an inland step-back on water-ahead loss.
- (CI Release Gate Fix) Aligned English `fishing_stats_month_label` placeholders (`%1$d-%2$d`) with the Chinese source and exempted the pure in-game OCR species table `FishRarityCatalog.kt` in `scripts/check_i18n_strings.py`, unblocking the formal `Tag Release` workflow.

## [0.3.1] - 2026-12-09

### ✨ Features

- (Local Fishing Statistics Ledger & UI) Added persistent cross-process fishing telemetry (`ledger.json` with atomic `.bak` rollback guard and device-local `06:00` rollover attributed to each session's start day), a Home "Today's Catch" summary card, and a dedicated Settings → Fishing Statistics screen (overview, daily trends, species leaderboard, and per-day/clear management) fed live via C++ `@@PETIT:METRIC@@` events with Simplified & Traditional Chinese species parsing.
- (Full Upstream `MaaPetit v0.2.1`–`v0.2.2` Coastal AI & Fishing Parity) Integrated lightweight FP16 `coastal_seg.onnx`, `fish_det.onnx`, and `reticle_cls.onnx` models via pure C++20 `OrtSession`:
  - **Pure Vision+ONNX Coastal Patrol, 3D Boulder Turnaround & Map Coast Recovery**: Runs 2D distance-field iso-contour patrol with 4-DOF landmark odometry once on the coast; added `detect_close_3d_boulder_block` (7-gate protection against warm beach sand, bright snow, small reefs, and passable left/right corridors; triggers smooth S-curve turnaround after >=2.6s stall); falls back automatically to 3-tier map navigation (reserving 35% budget for live M-map 360° sea-bearing recovery) whenever no ocean is visible nearby.
  - **Fast Permanent + Daily「络米足迹」Auto-Claim & Custom Stop Guards**: Added 0-OCR `ClaimVision::find_footprints_yellow_cards` golden-card detection paired with bottom-right gift jump looping (jump → tap golden card → confirm badge cleared across both Permanent and Daily tabs with zero blind swiping); ported custom catch-count/duration stops, line-snap false-catch guards, and left-memo auto-untrack (142 interface options).
  - **MirrorChyan (`PetitMeow`) Accelerated Channel & Refreshed Icon**: Enabled `mirrorchyan_rid: PetitMeow` across `petitmeow.pi-profile.yaml`, `resource/interface.json`, READMEs, and the website, refreshed the hand-drawn crayon Quece icon, and added the collapsible UI theme-style drawer.

### 🚀 Improvements & Fixes

- (Center-Lock Aiming & Monotonic Fish Trajectory Tracking) Upgraded `aim_and_cast_reticle_guarded` to sync live fish position before `Hit` release, enforce 1.35× perspective-weighted elliptical centering instead of grazing-edge instant cast (with gentle refine pull and close-hit recovery), fixed `FishTrajectoryTracker` backward moonwalking during occlusion misses, capped solid-occlusion exemption age, and guaranteed clamped non-strict casts cancel cleanly instead of releasing blindly.
- (White-Rimmed Mobile Fish Recall & Steady Reeling) Ordered outer 8-point water-ring checks ahead of interior distance filtering in `water_fish_vision.cpp` to rescue mobile white/cyan-outlined fish shadows; added 2-frame static background red suppression and 155ms steady slack pulsing for reeling; unified all 5 fishing modes onto `<3ms` cast-button gold-ring short-circuiting (`{65,72,78,86}` breathing radii) restoring ~14 FPS wait-bite responsiveness.
- (Shallow-Beach Escape & Battery Thermal Removal) Added eye-level shallow-beach escape and closed-loop `center_camera_on_fish` camera centering; completely removed battery temperature monitoring, thermal throttling/pause policies, and related UI/telemetry fields; hardened `TouchGuard` release failure tracking and `release.yml` strict tag verification; expanded offline unit tests (140+ passing) alongside 101/101 (`0 FP`) golden vision benchmark.

## [0.3.1-beta.1] - 2026-12-09

- First preview integrating `MaaPetit v0.2.2` lightweight ONNX coastal patrol, fast cast-button gold-ring bite detection, and dynamic fish-shadow interception.
- Wired MirrorChyan (`PetitMeow`) build attribution, CI upload automation, and duplicate preview build skipping on release tags.

## [0.3.0] - 2026-12-08

### ✨ Features

- (Unified Navigation Architecture Overhaul, Auto-Navigate-to-Coast & Resident Chat Parity) Ported and mobile-adapted all 9 live-tuned iterations from `pr/woodcutting-minimap` plus upstream `MaaPetit v0.2.0` and PR `#33`, normalizing all 9 navigation-capable tasks onto canonical `petit::nav::NavSession` (`Woodcutting`, `CoastalFishing`, `RiverFishing`, `BazaarFishing`, `CoastalPickup`, `BugCatch`, `TongsCatch`, `NpcChat`, `AutoNavigate`, `NavigateToCoast`):
  - **Spherical Panorama Stitching & Terrain Grid**: 4-edge ocean adaptive sweep (up to `12×8`, dark-vignette sea & corner retries), analytical spherical+pinhole unprojection LUT, homomorphic highpass de-vignetting, 3-DOF multi-parent graph + Huber SE(2) IRLS loop closure, 6-DOF affine sea-reef refinement, tight-ROI Voronoi narrow-seam blending (eliminating ocean stripes), collapsed/degenerate/misaligned overwrite guards; upgraded unwarped fruit-tree recall, cyan-roof preservation, 4-direction cliff/deep-ocean/geodesic-waterfall grid, hazard soft detour buffers (`>=2.2`/`>=4.5`), and flat calibration corridor planning.
  - **Full-Screen Zero-Blindspot Locator, Multi-Speed Calibration, Night Chop & Auto-Navigate-to-Coast**: 3-tier full-screen locator + 4-way off-screen arrow ring (fixing `by=81` top & `x<54` bottom-left blindspots, exact minimum-enclosing-triangle + symmetric outlier-ratio heading rule for real rounded mobile arrows), unified viewport-to-panorama registration, VO spatial bucketing & snow anti-false-stall, non-forward `move_rel_deg` yaw guard, multi-speed flat calibration, unknown-heading probe, night 3D trunk detector & probe chop; added 3-tier `NavSession::navigate_to_coast` / `PetitAutoNavigate(target_type="coast")` (live sea → cached outer-ocean A* → uncached M-map 360° sea bearing fallback) and enabled `auto_nav_to_coast` by default for one-click Coastal Fishing & Pickup.
  - **Upstream `v0.2.0` Coastal Patrol & PR `#33` Resident Chat**: pure C++20 exact L2 EDT 2D distance-field iso-contour pure pursuit (`shore_mode="contour_2d"` default), peninsula opposite-side ocean ignore, feet-ahead concave bay gating, rotation-aware curved progress, horizon shore return, bypass-abort seaward recovery, `SmoothTurnServo` `0.48s` backoff, sunset `13×13` Top-Hat red reticle, `#52` idle pre-eat guard, `#53` mid-cast stamina retract-eat-reacquire, blue-slot cooking allow + `(590,660)` safe tap, and `【焕彩】` radiant catch parsing; completed `PetitNpcChat` 17-resident presets, 4 bidirectional OCR alias pairs, mobile M-map `start_mobile_map_tracking`, wrong-speaker 1-exit refusal, `2×` hard deadline + 3-strike modal cancel cap, non-input preference priority, and dark-pill OCR fallback.
  - **Android Minimap Pano Cache Invalidation & Config Sync**: added `PanoCacheTracker` + watermark-guarded `loadLatestActiveMinimapState` so `IslandMapViewModel` and `FloatingMinimapController` hot-reload updated/switched island panoramas without hijacking manual island selection or `.zip` imports; expanded `interface.json` to 136 options and aligned all 9 navigation zone task tags.
- (Island Mapping & Auto Woodcutting · M2) Expanded the MAA PI V2 resource pack to **28 tasks, 6 groups (`+mapping` Mapping & Gathering), 6 presets (`+AutoWoodcutting`), 120 options, 27 C++ custom actions, and 9 pipeline JSONs (`+nav_map.json`)**:
  - `PetitIslandMapInit`: Minimum-zoom `3×3`–`4×4` serpentine swipe, `H_rect` trapezoid rectification, panorama stitching, island fingerprint, and safe ray auto-calibration (Shizuku/Root auto 2-finger pinch; Accessibility manual pinch prompt).
  - `PetitIslandMapUpdate`: Rigid alignment resampled into the previous panorama frame with shaken fruit-tree `<=0.45`-tile anti-degradation while 100% preserving `user_overrides.json`.
  - `PetitAutoWoodcutting`: Reads `IslandPanoramaCache` + `user_overrides.json` (including whitelist `include_zones` "chop only selected zones" and live `revision` hot-reload), running connected-component 2-opt TSP + weighted A*, `PoseEstimator2D`, and `06:00` UTC+8 daily reset to shake/chop trees and sweep drops.
- (Dual-Mode Minimap & 4-Corner Auto-Cal · M3) Added the in-app interactive Compose map editor (`IslandMapEditorScreen` + compact `LiveMinimapCard` on `TasksScreen`: tap exclude/restore/force-include, long-press type override, drag whitelist `include_zones` & blacklist `exclude_zones`, add node, block-cell brush, 30-step undo, reset FPs, SAF `.zip` export/import, and atomic `revision++` hot-reload); added the transparent **FloatingX** floating minimap on `Display #0` for virtual displays (hard-guarded by `(shizuku|root) && activeVirtualDisplayId > 0`, process-level auto-dismiss on `accessibility`, click-through run ↔ quick edit); added 1-frame **4-corner auto-calibration** (`AutoCornerCalibrator`) in calibration mode.
- (Task UI & Debug Screenshot Inspector) Added category `FilterChip` bar, search, and collapsible groups (drag reorder disabled while filtered), rich task detail badges, and a map editor shortcut; added the `@@PETIT:METRIC@@` live telemetry strip (FPS `cur/P50/P95`, battery temp & thermal tier, steps, targets, match score); added local `debug/runs/<run_id>/report.json` (30-run retention, included in export ZIP) and `RunDiagnosticsSheet` (metrics, errors + contextual hints, redacted copy, and pinch-zoom UID-masked screenshot gallery).
- (Dual-Opt-In Telemetry Privacy) Upgraded optional diagnostics to dual default-off opt-in (`telemetryEnabled` and secondary `telemetryAttachScreenshots` are both `false` by default with separate consent dialogs): the master switch enriches failure reports with scrubbed `run_metrics` (zero screenshots by default); only when the secondary screenshot toggle is explicitly enabled does a failure attach at most 1 JPEG (`<= 250 KiB`, `masked_error_snapshot.jpg`) masked via `UidMasker.maskBottomRightUid` (`isSendDefaultPii=false`, `isAttachViewHierarchy=false`).
- (MCP & `--probe` Expansion) Expanded MCP to **51 tools + 5 read-only resources** (`READ_ONLY`: `14`, adding `list_cached_islands` & `get_island_map_summary`; `CONFIG_WRITE`: `14`, adding `set_map_overrides`; `VIRTUAL_DISPLAY_CONTROL`: `23`); expanded `libpetit_agent.so --probe` to **7 ops** (`+nav_detect`).

### 🚀 Improvements

- (Fish Detector Size Optimization) Adopted the `fp16-weights` quantized `fish_n_640.onnx` (`9.34 MiB -> 4.75 MiB`, saving `~3.88 MiB` in APK size with `mean_iou=0.9995`, `18/18` recall, `0` extra boxes, and `p50=28.7 ms` CPU latency on 20 real mobile frames, compatible with all ARMv8 devices), syncing checksums across `manifest.json`, all 3 copies of `THIRD_PARTY_NOTICES.md`, and bilingual build guides.
- (Flagship UI Style Selector & Debug Log Console) Expanded `ThemeStyle` into **5 instant-switch whole-app styles** (`DEFAULT` Classic, `SEMI_DESIGN` Semi Design, `APPLE_HIG` Cupertino Minimal, `MATERIAL_EXPRESSIVE` Material Expressive, `LINEAR_STUDIO` Precision Studio) with distinct color/radius/border/tonal/motion/tabular-figure (`tnum`) tokens, 4 bottom-bar styles, and a live miniature preview picker (`ThemeStylePicker`) across Light, Dark, PureDark OLED, and portrait/landscape; overhauled live and archived debug logs (`RunLogFilter` + `LogConsoleBar`: severity & 6-channel filtering, keyword + step-budgeted ReDoS-safe regex search, collapsed-group prev/next error jump, Comfort/Compact/Mono terminal density, Clock/`+Δms`/Elapsed timestamps, 2000-entry `debugMode` ring buffer, formatted `details_json` drawer, redacted text/JSONL copy preserving task attribution, and debug-only anonymous `diagnostics_index.json` in ZIP exports); also fixed `train_petit_detector.py` opset 18 `fp16` dynamic `Resize`, SSA-safe `fp16-weights` (`-3.88 MiB`, `mean_iou=0.9995`), and legacy 3-class `[7, 8400]` auto-transpose.
- (Multi-Class ONNX Foundation, Golden Gate & Debt Cleanup · M5 Offline) Extended `fish_onnx` / `ort_fish_engine` with canonical 9-class YOLO decoding (`[1, N, 6]`, `[1, 4+C, N]`, `[1, N, 4+C]`, backward-compatible with legacy 3-class `fish_n_640.onnx` `0..2`) and multi-class `MaaNeuralDetect` param/parsing; wired `PETIT_INFERENCE_EP` (`MaaResourceSetOption` `Auto/Cpu/Ncnn`) and `petit_multi_n.onnx → fish_n_640.onnx` fallback in `maa_agent_main.cpp`; switched `task_nav_actions.cpp` to `FallbackVoxelObjectDetector` (falls back to classical detector on missing model/error/empty output); added anonymous `nn_models` metadata to `inspect_water_vision`; added `scripts/{petit_detector_classes.json,build_mobile_golden.py,train_petit_detector.py,test_m5_ml_scripts.py}` (mandatory UID-blackout golden builder, RTX 4060 training/pseudo-label/FP16-INT8 quantization & parity CLI, `70 MiB` APK budget gate; added `/.venv-ml/` to `.gitignore`); cleared 3 residual Kotlin low-priority debt items (`TelemetryController` injected `ioDispatcher`, `IslandMapRepository.backupOverrides` locked atomic write, `ReadOnlyDiagnostics` bilingual path sync & dedup).
- (Unified Task Nav Migration · M4) Extracted shared `petit::nav::NavSession` (`nav_session.{hpp,cpp}`, deduplicating 305 lines from `task_nav_actions.cpp` and patrol helpers, with stop-window RAII map close and `0.25°/px` zero-calibration fallback) and migrated `PetitCoastalFishing`, `PetitCoastalPickup`, `PetitAutoBugCatch`, `PetitNpcChat`, and `run_auto_navigate_with_nav` onto `IslandPanoramaCache`, `PoseEstimator2D`, live `include_zones`/`exclude_zones` hot-reload, and `<=12 Hz` `minimap_state.json` (handles `BackendMode::Accessibility` 260ms single-finger steps, prevents same-tick steer+walk yaw double-counting, and silently falls back when uncached; redacts raw target names & free-input OCR text via in-memory FNV-1a anchor keys).
- (Vision Hot Path · M1) Upgraded `image_match.cpp` with exact integer SAT, zero-drift variance, ARMv8-A NEON, and `2×` pyramid; raised `ThermalPolicy` rates to `WaitBite=18 FPS` (throttled `9`) / `Reel=26 FPS` (throttled `13`); added `<2,000 px` `WaitBite` gatekeeper (`0.0039 ms/frame` host) + periodic safety refine; added `±96×±64` `Reel` dynamic tracking window; added HUD joystick/button pre-masking and `InferenceEp` (`auto/cpu/ncnn`) for `fish_n_640.onnx`.

### 🐛 Bug Fixes

- (Beach Collectible Detection · M1) Fixed missed detections in `detect_beach_collectibles` (`66a_coral_near` `0 -> 3`, `0 FP` across 128 non-beach negatives).

### 📚 Documentation

- (Persistent CI Signing) Enabled persistent Release Keystore signing (`ANDROID_KEYSTORE_*` secrets, RSA-4096) on `huanxin886/PetitMeow` so official previews and releases after `v0.2.3-preview.20261207.562` support direct in-place upgrades; published the public certificate SHA-256 fingerprint and one-time migration note in bilingual docs (`pr-check.yml` remains zero-secret).
- (v0.3 Bilingual Sync) Synced root `README`, `CHANGELOG`, `BUILDING`, categorized `docs/{zh,en}/{user,dev}/`, `.github` templates, and `ai/skills/petitmeow-setup/SKILL.md` for M1–M3, 28 tasks / 6 groups / 6 presets / 120 options, 51 MCP tools, dual-mode minimap, debug screenshot inspector, and dual-opt-in telemetry.
- (Bilingual Overhaul) Rewrote and completed full Chinese/English documentation modeled on `architect9331/MaaPetit`'s layout and style across root docs (`README`, `CHANGELOG`, `BUILDING`) and `docs/` topic guides.
- (Issue & PR Templates) Added standardized bilingual GitHub Issue Forms under `.github/ISSUE_TEMPLATE/` (`bug_report.yml`, `feature_request.yml`, `calibration_feedback.yml`, `documentation.yml`, `config.yml`) and `.github/PULL_REQUEST_TEMPLATE.md`.
- (Asset Reference Sync) Synced stale `bubble_quote` / `dialogue_text` anchor ROI values and corrected the optional fish-shadow model path in documentation to `resource/model/detect/fishing/fish_n_640.onnx`.

### 🔧 CI & Engineering

- (Offline Vision Benchmark · M1) Added `scripts/vision_benchmark.py` (`0 FP` hard gate), `scripts/vision_benchmark.schema.json`, and `scripts/test_vision_benchmark.py`, wired into CI Python unit tests.
- (Directory Layout) Grouped all 6 internal Gradle helper modules under `modules/` (keeping `:project` coordinates unchanged via `settings.gradle.kts`), moved the MCP stdio proxy under `scripts/mcp/`, organized `docs/` into mirrored `zh/{user,dev}` and `en/{user,dev}` trees with a bilingual `docs/README.md` index, and synced the `resource/model/detect/fishing/fish_n_640.onnx` path across all 3 `THIRD_PARTY_NOTICES.md` copies.
- (History Squash) Consolidated history into a clean GPG-signed initial commit (preserving full `AGPL-3.0-only` attributions), added `VERSION_CODE_OFFSET = 560` to prevent `versionCode` or preview downgrades, and wired MCP proxy unit tests into CI.
- (Repository Cleanup) Archived local `samples/`, build artifacts in `dist/`, and legacy upstream `MaaFwApp` template files.
- (Ignore Rules) Expanded `.gitignore` to cover local signing keys & credentials, Gradle/NDK/CMake outputs, capture caches, and scratch files.

## [0.2.3-preview.20261207.553] - 2026-12-07

### ✨ Features

- (Local MCP Server) Added a zero-dependency, default-off local Streamable HTTP (JSON-RPC 2.0) bridge under `mcp/` (listens on `127.0.0.1:18421` by default with opt-in LAN), rejecting any `Origin`, enforcing a `Host` allowlist, blocking HTTP 3xx redirects, using a 256-bit constant-time Bearer token, and running in a dedicated `specialUse` foreground service; shipped a pure-stdlib Python 3 PC stdio proxy (`scripts/mcp/petitmeow_mcp_proxy.py`) and agent skill under `ai/skills/`. (`e8b6a80`) @huanxin886
- (Capability Kernel) Added the protocol-agnostic `capability/` layer exposing **48 tools** (`READ_ONLY`: 12 / `CONFIG_WRITE`: 13 / `VIRTUAL_DISPLAY_CONTROL`: 23, hot-toggleable) and **5 read-only resources**, with AIDL `94..104` file-backed frame capture, `UidMasker`, 20-slot automatic config backup rotation, atomic batch edits, `OfflineOcrEngine` (MaaFramework PP-OCRv6), and `AgentProbeBridge`. (`e8b6a80`) @huanxin886
- (BYOK AI Assistant) Added a **fully decoupled, default-off** built-in BYOK AI assistant (`ai/`): encrypts user-supplied API keys with AndroidKeyStore `AES/GCM/NoPadding` (excluded from cloud backup/transfer), blocks redirects, requires explicit `MaaFloatingNoticeDialog` consent, and provides `PendingToolApproval`-gated chat, scrubbed log diagnosis, announcement gift-code extraction, and a default-off UID-masked VLM slow-path fallback (hard-blocking CAPTCHA, payment, and logout actions). (`e8b6a80`) @huanxin886
- (Offline Vision Probe) Added offline `libpetit_agent.so --probe` CLI support (6 vision ops, NDK 29 16KB page-aligned) for repeatable off-device template and segmentation checks. (`e8b6a80`) @huanxin886
- (Structured Live Logs) Added the stdout `@@PETIT:INFO|OK|WARN|ERR@@` structured log channel routed to the default progress tab, adding live Chinese progress updates, heartbeats, summaries, cancellation fixes, and counters across all 24 C++ custom actions. (`072219e`) @huanxin886
- (Mobile Auto-Pickup) Completed mobile auto-pickup/gather: opaque charcoal-brown capsule detector + OCR gating + expanded safe interaction labels (including harvest, shake tree, and dig). (`072219e`) @huanxin886
- (Opt-In Diagnostics) Added default-off opt-in crash and scrubbed failure diagnostics via `sentry-android-core` `8.58.0` (compatible with self-hosted GlitchTip), disabling auto-init in `AndroidManifest.xml`, enforcing zero screenshots/attachments (`failure_attachments_sample_rate = 0.0`), scrubbing PII locally, and requiring informed consent. (`072219e`) @huanxin886

### 🚀 Improvements

- (Native Mobile Templates) Captured safe UI screens on `MaaFwVirtualDisplay` (`1280×720`) and replaced **17/37** templates with native mobile crops: first 14 templates (completing all `fishing/` and `nav/` templates, `112/112 PASS` on C++ probe) plus 3 native dialogue templates (`0/194 FP`); synced verified anchors including `camera_drag_center (660, 290)`, `jump_button (992, 411)`, `bubble_quote`, and `dialogue_text`. (`072219e`, `e8b6a80`) @huanxin886
- (Fishing & Overlay Guards) Ported the flexible HSV connected-component incoming-call detector (`0/199 FP`) with 1.5s-throttled auto-hangup across fishing/patrol tasks; tightened monthly-card blocking overlay guards; improved single-finger bobber aim joystick & cancel swipe, tool-bar diff guard against accidental StarBay taps, cast-button gold-ring bite fallback (`0/149 FP`), 0.42s hold-release tongs/bug catch with rival-margin checks, segmented `drag_camera`, joystick mask, and coastal collectible steering. (`072219e`, `e8b6a80`) @huanxin886
- (Workspace UI) Docked `RunLogPanel` at the bottom of `TaskWorkspace` (full/split/collapsed toggles + bottom summary bar) and attached trailing inter-task `Info` lines to the following task card in `RunLogRows`; switched the welcome announcement from a bottom sheet to a centered floating `MaaAnnouncementDialog` (1085/1085 i18n keys). (`1591900`) @huanxin886
- (Updates & Compliance) Defaulted the in-app update source to GitHub Releases (disabling empty-RID channels); bundled verbatim `AGPL-3.0-only` `LICENSE` and `THIRD_PARTY_NOTICES.md` viewable via `MaaFloatingNoticeDialog`; removed PC keycap wording from `resource/interface.json` welcome messages and descriptions. (`072219e`, `3db9737`) @huanxin886

### 🐛 Bug Fixes

- (White-Splash False HUD Match) Fixed IEEE-754 float32 truncation and integral-image cancellation in `image_match.cpp` `CCoeffNormed` that scored solid white (`255`) splash screens as `+1.0`: added minimum-variance guards on all 3 paths and required patch std `>= 12` in `TemplateHudProbe::rod_match_score`. Hardened `PetitStartGame` against health notices, loading screens, privacy prompts, and post-entry popups, gating icon-only HUD fallback on non-blank screens (`center std >= 18` and entered or `>= 8s` elapsed; 34/34 C++ tests passing). (`1591900`) @huanxin886
- (Mobile Routine Layout) Adapted phone menu navigation, multi-scale UI template matching, and gift-code redemption flows to the mobile layout with regression tests in `test_v2_tasks.cpp` and `CoordMathTest.kt`. (`9e34a9c`) @huanxin886
- (Privileged Backend Race) Started the connection coroutine lazily after storing `activeLaunch` in `ProcessServiceConnectorBackend.kt`. (`7ed2cca`) @huanxin886
- (Capability & AI Fixes) Resolved a state-sync race in `RoutingRunnerPort.start()`, fixed `AiChatOrchestrator` `tool_calls` closure and `CancellationException` propagation, blocked C++ backslash path traversal, and tightened the monthly-card promo guard. (`e8b6a80`) @huanxin886

### 📚 Documentation

- (Guides & Asset Index) Added [docs/en/dev/mobile-asset-and-nav-index.md](docs/en/dev/mobile-asset-and-nav-index.md) (37-template asset index & navigation comparison), [docs/en/dev/ci-workflows.md](docs/en/dev/ci-workflows.md), and [docs/en/user/mcp-guide.md](docs/en/user/mcp-guide.md) (48 tools + 5 resources). (`072219e`, `3db9737`, `e8b6a80`) @huanxin886

### 🔧 CI & Engineering

- (CI/CD Workflows) Added `_build-and-check.yml` (reusable checks/build/packaging), `ci.yml` (push builds), `pr-check.yml` (`environment: pr-approval` manual gate, zero secrets), `nightly-preview.yml` (daily 03:00 UTC+8 conditional fallback pre-release), `release.yml` (signed tag releases), and `scripts/ci_preview_version.py` with unit tests. (`3db9737`) @huanxin886
- (Auto Pre-Release on Push) Extended `ci.yml` to publish GitHub Pre-releases directly on `main` push without rebuilding, using idempotent `<!-- petitmeow-commit: <sha> -->` markers so `nightly-preview.yml` skips already-published commits. (`959a092`) @huanxin886
- (Cross-Platform & LF Fixes) Fixed Windows backslash paths in `build-agent.ps1` and `build-resource-pack.ps1` for Linux `pwsh`, stripped UTF-8 BOM from `build-agent.ps1`, and enforced cross-platform 16KB (`0x4000`) ELF `PT_LOAD` alignment checks; added `.gitattributes` locking LF endings for `keys.txt`, `data/*.json`, all 3 copies of `THIRD_PARTY_NOTICES.md`, `gradlew`, and `*.sh`; honored `-Pbuild.releaseAbi` precedence in `BuildSettings.kt`; replaced hardcoded Windows paths in C++ unit tests with `PETIT_REPO_RESOURCE_DIR`; switched CI to preinstalled Android `cmdline-tools` (instead of `setup-android@v3`) and pinned `platforms;android-37.0` + `build-tools;36.1.0`. (`3db9737`, `614a5a8`, `a3c9507`, `355f250`, `15c28cc`) @huanxin886

## [0.2.0] - 2026-12-06

### ✨ Features

- (Task Matrix Expansion) Expanded the MAA PI V2 resource pack to **5 groups, 25 tasks, 5 one-click presets, 97 options**, and **51 calibration slots** (18 points + 33 ROIs across 10 category chips, 1081/1081 i18n keys). (`f01a3ca`) @huanxin886
- (Launch State Machine) Upgraded `PetitStartApp` → `PetitStartGame`: taps start/enter buttons, handles hot-updates/restarts with optional auto-relaunch, pauses safely on login/SMS prompts, dismisses post-entry popups, and requires 2 consecutive main-world HUD frames before succeeding. (`f01a3ca`) @huanxin886
- (C++20 Agent Expansion) Expanded to 24 custom actions (33/33 host unit tests passing, 16KB-aligned `arm64-v8a`):
  - Multi-touch `VirtualJoystick` (`contact 0` stick, `contact 1` camera drag, `contact 2` actions, RAII `TouchGuard`, Accessibility single-touch fallback).
  - Full routine claims (mailbox, event center with forbidden spend-keyword guard, footprints, encyclopedia, bazaar daily, 11 built-in open-beta gift codes, NPC chat).
  - Coastal, river, and bazaar-bridge patrol fishing; multi-illuminant water & fish-shadow fusion (dropping the hard `B-G >= 12` lock); `NeuralNetworkDetect` wiring for `model/detect/fishing/fish_n_640.onnx`.
  - Timed dual-lane anti-wade coastal pickup, 3D beacon navigation, 11-level priority exploration assist (cooking / pickup / bug catch / tongs / 30 FPS rhythm / auto-reel), and `PetitInspectUI` offline diagnostic snapshots. (`f01a3ca`) @huanxin886

### 🚀 Improvements

- (30 FPS Mobile Tuning) Muted `<30 FPS` low-framerate warnings in `GameFpsWatcher` (keeping the live FPS badge) and lowered `TapHoldPolicy` `PAD_BELOW_FPS` from `30f` to `18f`. (`f01a3ca`) @huanxin886
- (Tab-Switch Performance) Moved `ResourcePackManager.isCustomPackInstalled()` and `ThermalPreferences.load()` off the main thread onto `Dispatchers.IO` with `collectAsStateWithLifecycle()`; kept all 4 top-level `HorizontalPager` tabs alive 350ms after first frame; registered the `MediaProjection` launcher only on the `ACCESSIBILITY` backend; gated debug Compose tracing behind `-PenableComposeTracing=true`. (`bc1d4fd`) @huanxin886

### 🔧 CI & Engineering

- (NDK 29 & Verified Package Name) Preferred **Android NDK 29+ (LLVM 20)** in `scripts/build-agent.ps1` to prevent NDK 27 (LLVM 18) `llvm-strip` from corrupting `patchelf` 16KB `PT_LOAD` alignment on `libopencv_world4.so`; set default `PetitStartApp` / `PetitStopApp` target package to verified CN package `com.miHoYo.Planet`. (`bc1d4fd`) @huanxin886

## [0.1.0] - 2026-12-06

### ✨ Features

- (Initial Android MVP) Forked from `Aliothmoon/MaaFwApp` and branded as **PetitMeow** (`io.github.huanxin886.petitmeow`) under `AGPL-3.0-only`, complete with `THIRD_PARTY_NOTICES.md` and `licenses/`. (`65c671b`) @huanxin886
- (Zero-Telemetry Hardening) Stripped upstream default telemetry and disabled `autoCheckUpdate` by default for zero silent network traffic. (`65c671b`) @huanxin886
- (Three Backends) Added a third backend — **AccessibilityService + MediaProjection** via MaaFramework `CustomController` JNI (`libcustom_controller.so`) — alongside Shizuku and Root. (`65c671b`) @huanxin886
- (C++20 Native Agent) Introduced self-contained `agent/` → `libpetit_agent.so` (16KB page-aligned) with `MatchHeight` safe-area `CoordMapper`, 3-layer `ResourceResolver`, RAII `TouchGuard`, `BackendCapability` adaptive pacing, sunset-aware bite & red-line gentle-tap fishing, zero-hunger auto-eat, auto-dialogue, and reserved `FishOnnxDetector` interface. (`65c671b`) @huanxin886
- (Live Calibration UI) Added freeze-frame calibration UI (instant / 3s / 5-frame burst capture, pinch-zoom, drag-editing for points/ROIs, PNG template cropping, offline `.zip` import/export). (`65c671b`) @huanxin886
- (3-Layer Resource Pack & Safety Guards) Shipped decoupled MAA PI V2 resource pack (37 keyless templates, `PP-OCRv6 small`, `fish_n_640.onnx`), SAF hot-import preserving `overrides/`, and `-PbundleModels=false` flag; added `RunForegroundService` battery thermal guard (`≥44°C` throttle / `≥47°C` pause) and dual volume-key emergency stop. (`65c671b`) @huanxin886
