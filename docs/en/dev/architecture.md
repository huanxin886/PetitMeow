# PetitMeow Architecture & Repository Guide

[简体中文](../../zh/dev/architecture.md) · **English** | [Home](../../../README.en.md) · [User Manual](../user/manual.md) · [Build Guide](../../../BUILDING.en.md)

This document summarizes PetitMeow's layered architecture, Gradle submodules, decoupled MCP / BYOK AI boundaries, self-contained C++20 Native Agent (7-model dual-precision direct ORT inference with `<=50%` CPU thread hard cap), P0/P1 preview pacing, S0.5 redacted diagnostics, and Project Interface V2 resource layout.

---

## 1. High-Level Architecture

```mermaid
flowchart LR
    UI["Jetpack Compose UI (:app)"] --> Cap["capability/ Protocol-Agnostic Kernel"]
    UI --> Core[":core Config/Logs/ThermalGuardPolicy/RiskPopupCircuitBreaker"]

    subgraph ExtMCP["External MCP Bridge (Default Off)"]
        Proxy["scripts/mcp/petitmeow_mcp_proxy.py (stdio)"] -->|"adb forward / opt-in LAN"| MCP["mcp/ Local Streamable HTTP (62 tools + 6 resources)"]
    end

    subgraph OnDeviceAI["On-Device BYOK AI Assistant (Default Off)"]
        AI["ai/ OpenAI-Compatible Client + Keystore AES-GCM + Approval Gate + VLM Fallback"]
    end

    MCP --> Cap
    AI --> Cap

    Cap --> Runner["MaaFramework v5.16.1 Runner"]
    Runner --> Priv["Shizuku / Root (MaaAndroidNativeController + 720P/1080P VD & Primary Migration)"]
    Runner --> A11y["Accessibility + MediaProjection (MaaCustomController JNI)"]
    Runner -->|"IPC"| Agent["agent/ libpetit_agent.so (C++20, 30 actions, 7-model direct ORT <=50% cores)"]
    Cap -->|"--probe 8 ops"| Agent

    subgraph PIV2["3-Layer PI V2 Resource Resolution"]
        Res1["1. overrides/ (Calibration/Templates/Model Variants)"] --> Res2["2. Hot-Imported resource.zip"] --> Res3["3. Built-In assets/pi.zip (720P + 1080P)"]
    end

    Agent --> PIV2
```

### Core Design Principles

1. **Protocol-Agnostic `capability/` Kernel with Zero-Coupling Adapters**
   - `com.aliothmoon.maafw.capability` implements all shared operations: atomic task config mutations, scrubbed log reads, S0.5 6-file diagnostic bundle export (`export_diagnostic_bundle`), resource management (`inspect_resources` / `manage_resources`), read-only & pack-management `BlueprintTools`, offline OCR, UID masking, `AgentProbeBridge`, virtual display lifecycle, and guarded touch input.
   - `mcp/` and `ai/` have **zero mutual dependency**, are **both off by default**, persist settings in separate `SharedPreferences` files (`petit_mcp_settings` and `petit_ai_settings`), are excluded from portable config exports, and are blocked from Android cloud backup and device transfer.
2. **Unified Dual Control Backends, Display Migration & Preview Pacing**
   - **Shizuku / Root**: Bridges privileged processes to `MaaAndroidNativeController`, enabling Android 10+ background virtual displays (`MaaFwVirtualDisplay`, `720P` `1280×720 @ 240dpi` / `1080P` `1920×1080 @ 280dpi`), dynamic foreground/primary-display migration, and up to 5 concurrent touch contacts. Passes physical short-side `PETIT_DISPLAY_SHORT_SIDE` alongside `PETIT_DISPLAY_DPI` so 1080P devices keep accurate DPI yaw/cast scaling even when frames capture at 720P. Global target package selection is centralized in `GameServerPackageResolver` (`official` / `bilibili` / `global` / `custom`).
   - **Accessibility + MediaProjection**: Registers `MaaCustomController` JNI callbacks via `app/src/main/native/custom_controller.cpp`, dispatching strokes through `AccessibilityService.dispatchGesture()` with API 26+ `willContinue` continuation and isolated Accessibility run state. The agent automatically degrades to foreground single-touch moves and conservative red-line pulses (`85ms / 195ms`).
   - **Preview P0/P1 Telemetry & Pacing (`preview_contract.h`, `preview_pacer.h`, `bridge_preview.cpp`)**: Defaults strictly to **`PreviewMode::kPassthroughOff`** (zero extra frame queue overhead). When debug-gated via `setPreviewPacingDebugEnabled`, enables P0 per-frame telemetry and pure C++17 P1 `RealFramePacer` (touch preemption cancel, frame dedup, epoch isolation, lazy BGR24 conversion), validated offline by `scripts/preview_quality_validator.py`.
3. **Self-Contained C++20 Native Agent (`agent/`) & Bounded 7-Model Direct ORT Runtime**
   - The static core library `petit_core` has zero OpenCV dependency and provides **30 C++ custom actions** (all 28 task actions beyond MAA's standard `StartApp`/`StopApp`, plus `PetitStartGame` and `PetitCoastalMicroStep`), exact integer SAT + zero-drift variance + ARMv8-A NEON + `2×` pyramid template matching (`image_match.cpp`), Issue `#10` constant-pixel-speed yaw & `PETIT_DISPLAY_SHORT_SIDE` physical short-side DPI compensation, Issue `#712` 196-point calibrated cast sector & 4 unified cast strategies (keeping the rod equipped after coastal casts without repeatedly opening the toolbar), Issue `#482` `ReelBackgroundModel` phase-aligned background subtraction, white-line woodcutting `#427` / calibrated paving `#470` / `inland_seg` white-line pond fishing `#473`, default-on `beach_seg` 4-step safety dual-model synergy (strictly isolating shoals out of navigable `ocean.mask_small`), 15-class `beachcombing_det*` tiered detection (`beach_vision.cpp`), `nav/` panorama mapping & navigation, `blueprint/` B0/B1 offline validation & `dry_run` topological preview, RAII `TouchGuard`, and phase-based frame-rate pacing.
   - **7-Model Dual-Precision ONNX Ecosystem & `<=50%` Real CPU Core Hard Cap**: `CoastalAiBundle` manages **7 direct ONNX Runtime vision models** (all 7 shipped with base FP32/FP16 + static QDQ U8S8 `*_int8.onnx` variants, totaling **14 non-OCR `.onnx` files**; legacy `fish_n_640.onnx` removed; missing models fall back cleanly to pure vision): `coastal_seg` (coast & wooden pier), `fish_det` (v8 fish & goldfish), `reticle_cls` (4-class cast reticle), `inland_seg` (3-class inland water & white-line segmentation), `beach_seg` (4-class beach & shoal segmentation, default-on 4-step safety synergy with `coastal_seg` while keeping navigable `ocean.mask_small` pure deep ocean), `beachcombing_det` (15-class full-frame beachcombing detector), and `beachcombing_det_crop` (512×512 distant clawed-lobster crop verifier with bounded `{6, 9}` warning pause guard & class-14 `reef_rock` 4px deep-ocean mask erasure). MaaFramework's `InferenceEp` (`auto/cpu/ncnn`) separately controls framework-managed inference such as OCR. `CpuTopologyProbe` (reading `/sys/devices/system/cpu/{possible,present,cpu[0-9]+}` to ignore big.LITTLE online-core jitter) and C++ `compute_ort_hard_cap` enforce `maxAllowedThreads = max(1, (realCores * 50) / 100)`, locking serial single-thread protection when capped at 1. Settings exposes a collapsible responsive columnar per-model precision drawer for all 7 models, paired with the 4-tier live device config check (`DeviceConfigEvaluator` / `AndroidDeviceHardwareProbe`), pre-start risk warning, and MAA-style left-sidebar announcement dialog.
   - The `libpetit_agent.so` binary (supporting both Android **`arm64-v8a` and `x86_64`** with enforced **16 KB `0x4000` ELF `PT_LOAD` alignment**) **dynamically links only `libMaaAgentServer.so`** (plus standard Android `log` / `z` / `dl`) and dynamically loads `libonnxruntime.so` via `dlopen` at runtime.
   - Exposes an offline **`--probe` protocol** (also built as host binary `petit_probe`) supporting **8 offline vision operations**:
     - `inspect_water_vision`: Coastal/river segmentation (with `beach_seg` synergy & shoal isolation), fish shadow, and beach pickup detection
     - `inspect_coastal_ai`: Offline inference diagnostics for all 7 vision ONNX models (14 variants: `coastal_seg` / `fish_det` / `reticle_cls` / `inland_seg` / `beach_seg` / `beachcombing_det` / `beachcombing_det_crop`)
     - `match_template_region`: Multi-scale template matching (`CCoeffNormed` + `1-SqDiffNormed`)
     - `sample_region_colors`: ROI BGR/HSV statistics, cream bubble, and dark-capsule ratios
     - `detect_incoming_call`: Top-right neighbor incoming-call red/green blob detection
     - `detect_game_state`: Single-frame whole-scene summary (dialogue, bubble, capsule, jump, bite, gold ring, bug/tongs, bobber, stamina, incoming call, fish shadows)
     - `test_template`: Crop a candidate template and score it across positive/negative frames
     - `nav_detect`: Offline map/navigation detector (`mode = objects | arrow | dhash | all` for voxel objects, player arrow, and island fingerprint)
4. **3-Layer PI V2 Resource Resolution & Dual-Resolution Layers**
   - `overrides/` (user-calibrated `profiles/*.json`, `images/*.png`, and optional custom model variants; preserved across APK upgrades and hot-imports) **>** hot-imported `resource.zip` **>** APK built-in `assets/pi.zip` (bundling both `resource/` 720P baseline and `resource_1080p/` 38-file 1080P override layer).

---

## 2. Gradle Modules

| Module / Build | Path | Responsibility |
| :--- | :--- | :--- |
| `:app` | `app/` | Main Android client (Kotlin + Jetpack Compose + Material 3 + Koin + JNI `src/main/native/`), housing `blueprint/`, `capability/`, `config/`, `dataset/`, `mcp/`, `ai/`, `map/`, `calibration/`, `accessibility/`, `overlay/`, `privileged/`, `root/`, `telemetry/`, `update/`, and `ui/` |
| `:core` | `core/` | PI config merge/mirror, SQLite log store, `ThermalGuardPolicy` (42°C/45°C thermal guard), `RiskPopupCircuitBreaker` (`@@PETIT:RISK@@` immediate risk stop), and shared buffer helpers |
| `:hidden-api` | `modules/hidden-api/` | Compile-only Android hidden API stubs (also mocked in JVM unit tests) for privileged virtual display and input APIs |
| `:annotation-api` | `modules/annotation-api/` | Preferences DataStore schema annotations (`@PrefSchema` / `@PrefKey`) |
| `:ksp-processor` | `modules/ksp-processor/` | KSP code generator producing type-safe DataStore accessors |
| `:semi-icons` | `modules/semi-icons/` | Semi Design vector drawables and `SemiIconRes` bindings |
| `:macrobenchmark` | `modules/macrobenchmark/` | On-device performance benchmarks and Baseline Profile producer (`mergeIntoMain = true`) |
| `:testapp` | `modules/testapp/` | Minimal landscape text-input target app used for on-device end-to-end control verification (e.g., `InputText`) |
| `build-logic` | `build-logic/` | Included build hosting convention plugins (`maafw.android.*`, `maafw.pi.assets`, `maafw.agent.runtime`, `PiAssetsValidator`, `VerifyR8KeepsTask`, `GitVersion`) |

> SDK and toolchain baselines are centralized in `build-logic`'s `AndroidCommon.kt`: `compileSdk = 37`, `targetSdk = 36`, `minSdk = 28`, Java / Kotlin JVM target `17`. MaaFramework is pinned in `.maafwversion` (`v5.16.1`).

---

## 3. Repository Layout

```text
PetitMeow/
├── app/                          # Main Android app (Compose UI / Koin / backends / MCP / AI)
│   └── src/main/
│       ├── java/com/aliothmoon/maafw/
│       │   ├── accessibility/    # Accessibility controller bridge & MediaProjection capture session
│       │   ├── ai/               # Independent BYOK AI assistant (default off; Keystore AES-GCM / approvals / VLM)
│       │   ├── blueprint/        # Blueprint pack store, 3-way diff & read-only preview (BlueprintPackStore / BlueprintDiffService)
│       │   ├── bridge/           # Privileged input/screen capture bridge & P0/P1 preview contract
│       │   ├── calibration/      # Overhauled 51-slot calibration panel (vertical scroll/reset/icon preview), AutoCornerCalibrator & SAF zip
│       │   ├── capability/       # Protocol-agnostic kernel (DiagnosticBundleTool/ResourceManagementTools/BlueprintTools/IslandMapTools)
│       │   ├── config/           # Global package resolver (GameServerPackageResolver) & cross-end semantic hash
│       │   ├── dataset/          # Unified 6-category masked runtime diagnostic capture store (.staging/ UID mask -> atomic move)
│       │   ├── map/              # Island map models/repo, interactive canvas, box-select editor & ViewModel
│       │   ├── mcp/              # Independent local Streamable HTTP MCP server (62 tools + 6 resources, default off)
│       │   ├── overlay/          # FloatingX ball, FloatingMinimapController, border, and screensaver
│       │   ├── privileged/       # Shizuku / Root lifecycle, permission gateway, watchdog
│       │   ├── project/          # PI V2 parsing, 3-layer loader, model variant scan, ETag description fetcher
│       │   ├── root/             # Root UserService bootstrap
│       │   ├── runner/           # MaaFramework runner, CpuTopologyProbe, DeviceConfigEvaluator, PetitAgentEnv & LiveRunMetrics
│       │   ├── schedule/         # Scheduled execution & health checks
│       │   ├── telemetry/        # Dual-opt-in Sentry, S0.5 6-file bundle export, TelemetryScrubber & RunDiagnosticsStore
│       │   ├── ui/               # Compose screens (home, tasks, blueprints, calibration, logs, schedules, MAA left-sidebar notices, 4-tier device check & folded 7-model precision)
│       │   └── update/           # GitHub Releases / MirrorChyan updater & SemVer 2.0.0 ABI asset matching
│       ├── native/               # JNI layer (custom_controller.cpp, bridge_*.cpp, bridge_preview.cpp, preview_pacer.h, agent_exec.c)
│       └── res/xml/              # backup_rules.xml, data_extraction_rules.xml, accessibility XML
├── core/                         # Shared core module (ThermalGuardPolicy, RiskPopupCircuitBreaker, PI merge & logs)
├── agent/                        # Self-contained C++20 Native Agent (CMake + Ninja + CTest)
│   ├── CMakeLists.txt            # petit_core / libpetit_agent.so / petit_agent_tests / petit_probe
│   ├── include/petit/            # Public headers (cast_strategy / beach_vision / reel_background / virtual_joystick / runtime_shot / nav/ / blueprint/)
│   ├── src/                      # 30 custom actions, vision kernels, CoastalAiBundle 7-model ORT, beach_vision / paving / task_pond & --probe (8 ops)
│   │   ├── nav/                  # Panorama stitch, island cache, pose estimator, A*/TSP, white-line woodcutting (task_woodcutting.cpp) & nav actions
│   │   └── blueprint/            # B0/B1 offline blueprint validation, topological batching & dry_run read-only preview
│   └── tests/                    # Host unit tests & probe_main.cpp
├── resource/                     # PI V2 resource root (packaged into assets/pi.zip & standalone zips)
│   ├── interface.json            # 30 tasks / 6 groups / 8 presets / 184 options schema (incl. global Game_ClientServer)
│   ├── manifest.json             # Version, template counts & 17-entry model/OCR SHA-256 manifest
│   ├── LICENSE & THIRD_PARTY_NOTICES.md
│   ├── resource_1080p/           # 1080P native high-res override layer (38 files)
│   └── resource/
│       ├── data/redeem_codes.json                             # 11 built-in CN beta redeem codes
│       ├── image/{dialogue,exploration,fishing,nav,rhythm,ui}/  # 37 touch visual templates
│       ├── model/ocr/{det.onnx,rec.onnx,keys.txt}             # PP-OCRv6 small (required)
│       ├── model/coastal/{coastal_seg,reticle_cls,beach_seg}[_int8].onnx  # Coast/reticle/beach dual precision
│       ├── model/inland/{inland_seg,inland_seg_int8}.onnx     # Inland water & white-line dual precision
│       ├── model/detect/fishing/{fish_det,fish_det_int8}.onnx # fish_det v8 FP16-B + static QDQ U8S8 INT8
│       ├── model/detect/beachcombing/beachcombing_det[_crop][_int8].onnx  # 15-class beachcombing full + crop dual precision
│       ├── pipeline/*.json                                    # 10 MaaFramework pipeline definitions (incl. nav_map.json, blueprint.json)
│       └── presets/default_anchors.json                       # 18 points + 33 ROIs default safe-area anchors
├── ai/skills/petitmeow-setup/    # Setup skill (SKILL.md) for external AI MCP clients
├── scripts/                      # Build, validation, contributors sync, quantization, preview pacing, benchmark & MCP proxy scripts
│   ├── build-agent.ps1           # Cross-compile arm64-v8a / x86_64 libpetit_agent.so (16KB check) & run host ctest
│   ├── build-resource-pack.ps1   # Build full / -lite zips, validate URL allowlist & SHA-256
│   ├── check_i18n_strings.py     # i18n literal check (with chinese_literal_allowlist.tsv)
│   ├── check_workflow_shell.py   # GitHub Actions workflow run-block bash syntax gate
│   ├── ci_preview_version.py     # SemVer 2.0.0 preview tag computation (with test_ci_preview_version.py)
│   ├── preview_quality_validator.py  # Offline P0/P1 preview pacing quality validator (with unit tests)
│   ├── quantize_onnx_models.py   # Unified ONNX static QDQ INT8 quantization CLI (with unit tests)
│   ├── setup_maa_framework.py    # Fetch & cache pinned MaaFramework prebuilts
│   ├── sync_contributors.py      # Merged dual-repo contributors sync (contributors.json/CONTRIBUTORS.md/both READMEs, with unit tests)
│   ├── vision_benchmark.py       # Offline vision benchmark (0 FP hard gate, schema & unit tests)
│   └── mcp/                      # Stdlib-only Python 3 MCP stdio proxy & tests
│       ├── petitmeow_mcp_proxy.py
│       └── test_petitmeow_mcp_proxy.py
├── build-logic/                  # Gradle convention plugins, R8 keep check & PI validator
├── gradle/                       # Gradle wrapper & libs.versions.toml
├── licenses/                     # Upstream & third-party license texts
├── modules/                      # Internal Gradle helper modules (same :project paths)
│   └── {annotation-api,hidden-api,ksp-processor,macrobenchmark,semi-icons,testapp}/
├── docs/                         # Categorized bilingual docs (README.md + zh/{user,dev} + en/{user,dev})
├── .github/                      # CI/CD workflows & bilingual ISSUE_TEMPLATE / PR template
├── petitmeow.pi-profile.yaml     # PI V2 packaging profile, virtual display presets & log rules
└── THIRD_PARTY_NOTICES.md        # Third-party attributions & checksums (3-copy LF synced)
```

### Runtime Island Cache Disk Schema (`<piRoot>/cache/islands/<island_id>/`)

C++ `island_cache` and Kotlin `IslandMapRepository` share one atomic on-disk directory (OOM-safe `pano_rect.png` decode capped at `<= 2048px`):

| File | Purpose |
| :--- | :--- |
| `pano_rect.png` | Rectified orthographic island panorama stitched via `H_rect` and serpentine sweep |
| `pano_meta.json` | Island metadata, dimensions, fingerprint, and update timestamp (MCP summary omits `self_player_name`, emits `has_self_player_name`) |
| `grid.bin` | Traversability / cost grid (binary magic `"PMGD"`, version `1`, optional compression) |
| `objects.json` | Trees, fruit trees, obstacles, and objects detected by `ClassicalVoxelObjectDetector` |
| `user_overrides.json` | User edits (`include_zones` whitelist, `exclude_zones` blacklist, `excluded_ids`, `force_included_ids`, type overrides, block cells, and monotonic `revision` for zero-restart agent hot-reload) |
| `user_overrides.backup.json` | Pre-write atomic backup written by `set_map_overrides` |
| `calibration.json` | Per-island speed / camera safe-ray auto-calibration constants |
| `daily_progress.json` | Daily woodcutting / fruit-shake progress (resets at `06:00` UTC+8) |
| `minimap_state.json` | Live pose, target, and planned route snapshot rendered by `LiveMinimapCard` and `FloatingMinimapController` |

---

## 4. Security & Privacy Boundaries

| Boundary | Location | Enforcement |
| :--- | :--- | :--- |
| Anti-stuck touch | `agent/src/touch_guard.cpp` | RAII `TouchGuard` releases all contacts on exit, error, timeout, or emergency stop |
| Thermal & risk breakers | `core/.../ThermalGuardPolicy.kt` + `RiskPopupCircuitBreaker.kt` | **Active default-on guards**: `42°C` triggers 3× frame throttling and `45°C` pauses for cooldown (`41.5°C` / `40.5°C` hysteresis); `@@PETIT:RISK@@` (remote-login kick / CAPTCHA / account risk) immediately halts execution |
| Inference thread hard cap | `runner/CpuTopologyProbe.kt` + `agent/src/coastal_ai.cpp` | Probes `/sys/devices/system/cpu/` for true total cores and caps ORT threads at `<= max(1, floor(realCores * 50%))`, disabling dual-model concurrency when capped at 1 |
| Blueprint read-only gate | `agent/src/blueprint/` + `capability/BlueprintTools.kt` | `PetitPlanetBlueprintBuild` and `blueprint_dispatch_build` allow only read-only planning and `dry_run` preview; `verified_batch` live builds fail-closed at the B1/B3 calibration gate (`zero_touch_guaranteed`) |
| Primary screen isolation | `capability/VirtualDisplayTools.kt` + `overlay/FloatingMinimapController.kt` | `VIRTUAL_DISPLAY_CONTROL` locks to `displayId > 0` (forbids unattended touch on `Display #0`); `FloatingMinimapController` requires `(shizuku\|root) && activeVirtualDisplayId > 0` and auto-dismisses at process level on `accessibility` |
| UID redaction | `capability/UidMasker.kt` + `agent/src/radiant_screenshot.cpp` | MCP captures default to `mask_uid=true`; BYOK VLM, radiant catch screenshots (default on), `RunDiagnosticsSheet`, 6-category diagnostic captures (`.staging/` masked before atomic move), and optional failure snapshots all mask the bottom-right UID |
| Secrets & tokens | `ai/AiSecretCipher.kt` + `res/xml/*backup*` | API keys scoped per endpoint and encrypted via `AndroidKeyStore` `AES/GCM/NoPadding`; MCP/AI prefs & `unlock/` excluded from cloud backup & device transfer |
| Telemetry & S0.5 diagnostics | `telemetry/TelemetryController.kt` + `dataset/DatasetCaptureStore.kt` + `LogExportService.kt` | **Dual opt-in (both default off)**: master `telemetryEnabled` attaches scrubbed `run_metrics` (**zero screenshots by default**); only after explicitly consenting to the separate `telemetryAttachScreenshots` toggle does PetitMeow persist the 6-category masked diagnostic capture pack and attach at most 1 masked JPEG (`<= 250 KiB`) per failure; S0.5 unified 6-file redacted diagnostic bundle (`manifest.json`, `summary.txt`, `events.jsonl`, `progress.json`, `display.json`, `config.redacted.json`) exports even before any task starts |
| Resource integrity | `scripts/build-resource-pack.ps1` + calibration import | Strict `interface.json` URL allowlist; model SHA-256 checks; zip-slip validation on calibration imports |
| CI PR gate | `.github/workflows/pr-check.yml` | Requires manual `pr-approval` review; `contents: read` only with zero secrets exposed |

---

## 5. `v0.3.5` Evolution Status

- **Landed (M1–M4 + `v0.3.5` Vision / Inference / Diagnostics / Multi-Server Upgrade)**:
  - **M1–M4 Vision Hot Path, Panorama Mapping & Unified Navigation**: Exact integer SAT + NEON + `2×` pyramid in `image_match.cpp` & `scripts/vision_benchmark.py` (`0 FP` gate); max-zoom `flat_grid` stitching + BPP 208×144 terrain fusion + unified `NavSession` migration; dual-mode interactive minimap, overhauled calibration panel, and 1-frame 4-corner auto-calibration.
  - **7-Model Vision Ecosystem, Fishing & Beachcombing Upgrade**: Removed legacy `fish_n_640.onnx` and bundled **all 7 vision models × base + static QDQ U8S8 INT8 variants (14 non-OCR `.onnx` files)** with collapsible columnar per-model precision UI & `<=50%` real CPU core hard cap; landed `inland_seg` white-line pond fishing `#473`, default-on `beach_seg` 4-step safety dual-model synergy (isolating shoals out of navigable `ocean.mask_small`), 15-class `beachcombing_det` + `beachcombing_det_crop` beachcombing detectors (with bounded `{6, 9}` pause guard & class-14 `reef_rock` 4px erasure), `PETIT_DISPLAY_SHORT_SIDE` 1080P physical short-side DPI fix, Issues `#10` constant-speed yaw, `#712` 196-point cast sector + 4 cast strategies (keeping rod equipped after coastal casts), `#482` phase-aligned background subtraction, radiant catch screenshots, 3-tier coastal sprint, white-line woodcutting `#427`, and calibrated paving `#470` (7 road materials).
  - **4-Tier Device Config Check, Observability, Multi-Server & Blueprint Read-Only Foundation**: Added the 4-tier live device config check (`DeviceConfigEvaluator` / `AndroidDeviceHardwareProbe`), pre-start risk warning (local-only suppression excluded from portable backups), and MAA-style left-sidebar announcement dialog; added `GameServerPackageResolver` (Official/Bilibili/Global/Custom), foreground/virtual-display migration, default-off P0/P1 preview pacing, S0.5 6-file redacted diagnostic bundle, 6-category masked diagnostic shot pack, active `ThermalGuardPolicy` + `RiskPopupCircuitBreaker`, B0/B1 read-only blueprint management & `dry_run` preview, plus **62 MCP tools + 6 read-only resources + 8 `--probe` ops**.
- **Next Steps**:
  - **Blueprint Real-Device Calibration Gate (B1/B3)**: Keep `verified_batch` fail-closed blocked until real-device placement coordinate & state-verification gates are calibrated and proven safe.
  - **M5 Gated Templates & Multi-Class Lightweight Models**: Capture the remaining 20/37 scene-gated native mobile templates and iterate on lightweight multi-class ONNX models (tracked in [Mobile Asset & Navigation Index](mobile-asset-and-nav-index.md)).

---

**Related Guides**: [User Manual](../user/manual.md) · [Setup Backends](../user/setup-backends.md) · [Calibration Guide](../user/calibration-guide.md) · [MCP Server Guide](../user/mcp-guide.md) · [CI / CD Workflows](ci-workflows.md) · [Mobile Asset & Navigation Index](mobile-asset-and-nav-index.md)
