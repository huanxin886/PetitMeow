# PetitMeow System Architecture & Codebase Guide

[简体中文](../../zh/dev/architecture.md) · **English** | [Home](../../../README.en.md) · [User Manual](../user/manual.md) · [Changelog](../../../CHANGELOG.en.md) · [Build Guide](../../../BUILDING.en.md)

PetitMeow combines a Kotlin + Jetpack Compose Android shell, the MaaFramework `v6.0.0` runner, an in-process zero-TCP 4-layer C++20 Native Agent, and a modular PI V2 resource bundle. Optional external bridges (local MCP, on-device BYOK AI, and self-hosted telemetry) all ship off by default with zero coupling to core task execution.

## 1. End-to-End Data Flow & Module Topology

```mermaid
flowchart TD
    subgraph SSOT["Compile-Time Modular PI V2 Source"]
        ISrc["config/interface_src/ (meta + presets + 9 tasks + 16 options)"] -->|"scripts/build_interface_json.py"| IJson["resource/interface.json (63 tasks / 8 groups / 8 presets / 436 options)"]
        PJson["resource/resource/pipeline/*.json (15 v6 pipelines)"] --> PiZip["3-Layer PI V2 Root (overrides > Ed25519 hotfix/SAF pack > assets/pi.zip)"]
        IJson --> PiZip
    end

    subgraph Adapters["Upper Adapters & Entry Points (Zero Mutual Coupling)"]
        UI["Jetpack Compose UI + 14-Channel Notifications + 5-Platform BotBridge (:app)"]
        Proxy["scripts/mcp/petitmeow_mcp_proxy.py (PC stdio)"] -->|"adb forward / explicit LAN"| MCP["mcp/ Local Streamable HTTP (68 tools + 6 resources, default off)"]
        AI["ai/ On-Device BYOK AI (Keystore AES-GCM + Approval Gate + VLM, default off)"]
    end

    UI --> Cap["capability/ Protocol-Agnostic Kernel (20 read_only + 24 config_write + 24 virtual_display_control)"]
    MCP --> Cap
    AI --> Cap

    UI --> Core[":core Config Merge / SQLite v2 Events / 87 Error Codes / 42-45C Thermal / Risk Breaker"]
    Cap --> Core
    Core -.->|"Dual default-off opt-in"| Tele["telemetry/ Self-Hosted telemetry.petitmeow.cn"]

    Cap --> Runner["runner/ MaaFramework v6.0.0 Runner"]
    Runner --> Priv["privileged/ Shizuku or Root (MaaAndroidNativeController + 1280x720 VD/VDM)"]
    Runner --> A11y["accessibility/ Accessibility + MediaProjection (MaaCustomController JNI single-touch)"]
    Runner -->|"Zero-TCP In-Process C API (12 symbols)"| Inproc["libpetit_agent_inproc.so / libpetit_agent.so (--probe 8 offline ops)"]

    subgraph CppAgent["agent/ 4-Layer Zero-Upward-Ref C++20 Architecture"]
        L3["L3 petit_tasks + petit_blueprint_b0 (9 domains / 60 CustomActions / 3 CustomRecognitions)"] --> L2["L2 petit_services (OverlayGuard / PhoneMenu / Eat / Tool / Dialogue)"]
        L2 --> L1["L1 petit_perception (8 ONNX pairs + Embedded Reticle/HUD INT8 + 4072-class Backpack + NCNN)"]
        L1 --> L0["L0 petit_common (CoordMapper / 25 Cross-End ErrorCodes / 18-Cat OpTracer / TouchGuard / NEON SAT)"]
    end

    Inproc --> L3
    L0 --> PiZip
```

### Key Architectural Boundaries

1. **Modular PI V2 Config Pipeline & 3-Layer Resource Resolution**
   - **Compile-time single source of truth**: Every task, group, preset, and option template is authored under `config/interface_src/` and compiled deterministically by `scripts/build_interface_json.py` into `resource/interface.json` (**63 tasks, 8 groups, 8 one-tap presets, 436 options**), paired with **15** MaaFramework v6 declarative pipeline JSON files under `resource/resource/pipeline/`. CI runs `build_interface_json.py --check` and `check_pipeline_graph.py` to block manual edits, dangling nodes, and unregistered callbacks.
   - **Runtime 3-layer overlay (`ResourceResolver`)**: `overrides/` (user-calibrated `profiles/*.json`, cropped `images/*.png`, and optional precision `.onnx` variants; preserved across APK upgrades and pack imports) **>** Ed25519-verified hotfix overlays (`pi/hotfix/` for configs and `pi/model-hotfix/` for ONNX models) and SAF-imported packs **>** APK built-in `assets/pi.zip` (bundling `resource/` `1280×720` baseline 90 PNG templates plus `resource_1080p/` 52-file designated foreground/HD override layer).
2. **Protocol-Agnostic `capability/` Kernel Decoupled from `mcp/` and `ai/`**
   - `com.aliothmoon.maafw.capability` implements every shared operation independent of transport protocol: atomic task config updates, redacted log queries, S0.5 6-file diagnostic bundle export (`export_diagnostic_bundle`), resource inspection and hot-import management, blueprint validation and planning (`BlueprintTools`, 14 tools), island map overrides, offline OCR, UID masking, `AgentProbeBridge`, and guarded virtual-display touch actions.
   - All **68 tools** enforce a 3-tier permission model: **20 `READ_ONLY`**, **24 `CONFIG_WRITE`**, and **24 `VIRTUAL_DISPLAY_CONTROL`**, alongside **6 read-only resources** (recorded authoritatively in `resource/manifest.json` under `mcp` and verified 1:1 against the live `CapabilityRegistry` in `CapabilityRegistryAndToolsTest`).
   - `mcp/` (zero-dependency local Streamable HTTP server paired with stdlib-only PC proxy `scripts/mcp/petitmeow_mcp_proxy.py`) and `ai/` (on-device OpenAI-compatible BYOK assistant) have zero mutual dependency, are **both off by default**, store preferences in separate `SharedPreferences` files (`petit_mcp_settings` and `petit_ai_settings`) excluded from cloud backup and device transfer, and never leak into portable user backups.
3. **Dual Control Backends, Resolution Baseline & On-Demand Preview Pacing**
   - **Shizuku / Root privileged backend**: Bridges to `MaaAndroidNativeController`, enabling Android 10+ background virtual displays (`MaaFwVirtualDisplay` and Android 14+ VDM, standardized on **`1280×720 @ 240dpi`**; `hd_1080p` `1920×1080 @ 280dpi` is used only for designated foreground/HD scenarios), live migration between virtual and primary displays, and up to 5 concurrent touch contacts. Passes physical short-side `PETIT_DISPLAY_SHORT_SIDE` and `PETIT_DISPLAY_DPI` so high-DPI screens retain exact camera-yaw angular velocity and cast distances when capturing at 720P. Target game packages are resolved centrally by `GameServerPackageResolver` (`official` / `bilibili` / `global` / `custom`).
   - **Accessibility + MediaProjection foreground backend**: Registers `MaaCustomController` JNI callbacks in `app/src/main/native/custom_controller.cpp`, dispatching strokes via `AccessibilityService.dispatchGesture()` with API 26+ stroke continuation. The C++ Agent automatically switches to foreground single-finger gestures and conservative red-line reel pulses (`85ms / 195ms`).
   - **Preview pacing (`bridge_preview.cpp` / `preview_pacer.h`)**: Defaults to `PreviewMode::kPassthroughOff` with zero extra queue overhead. Enabling the preview debug toggle activates P0 per-frame latency telemetry and C++17 P1 `RealFramePacer` (immediate touch preemption cancel, duplicate-frame drop, and lazy BGR24 conversion).

## 2. 4-Layer C++20 Native Agent & Vision Runtime

`agent/CMakeLists.txt` organizes native code into four strict zero-upward-reference static layers, linking two 16KB (`0x4000`) page-aligned Android shared libraries (`arm64-v8a` and `x86_64`) plus host test and probe binaries:

| Layer / Target | CMake Target | Source Path | Responsibilities & Constraints |
| :--- | :--- | :--- | :--- |
| **L0 Common Runtime** | `petit_json_lite`, `petit_common` | `agent/src/common/{input,io,json,math,runtime,text,vision}/` | Safe-area `CoordMapper` (`coord_mapper.cpp`), 3-layer `ResourceResolver`, 25 cross-end `ErrorCode`s (`error.hpp`), zero-alloc 18-category `OperationTracer`, RAII anti-stuck `TouchGuard` (`touch_guard.cpp`), exact integer SAT + ARMv8 NEON template matching (`image_match.cpp`), fixed-point HSV LUT, `FrameBufferPool`, and tri-state `motion_observability.cpp` |
| **L1 Perception & Inference** | `petit_perception` | `agent/src/perception/` (incl. `onnx/`, `flower/`, `lexicon/`, `rhythm/`) | Single-frame shared cache `ScopedFramePerception`, `FrameMotionGate` static-scene segmentation reuse, cross-frame ROI pixel-fingerprint OCR short-circuit cache, 8 dual-precision ONNX vision pairs via `dlopen("libonnxruntime.so")` + ABI/ISA graph cache (`ort_cache.cpp`), optional dynamic `libncnn.so` C-API (`ncnn_session.cpp`), embedded C++ static INT8 classifiers (4-class cast reticle `ReticleTinyClassifier` & 25-class `HudIconTinyClassifier`), unified `4,072`-class `BackpackItemRecognizer`, and 24-chart audio/beat tracking |
| **L2 Shared Services** | `petit_services` | `agent/src/services/` | `OverlayGuard` (zero-tap payment/exit risk blocking, daily monthly/season card auto-claim, incoming-call hangup, network reconnect), `PhoneMenuService`, `DialogueService`, `EatService` (including portable food-bag auto-refill and Miracle Feast confirm protection), `ToolService`, and `GuardArbiter` |
| **L3 Task Domains** | `petit_blueprint_b0`, `petit_tasks` (alias `petit_core`) | `agent/src/tasks/{blueprint,craft_shop,explore,fishing,flower,lifecycle,nav,routine,woodcutting}/` | 9 task domains registering **60 `CustomAction`s** (`maa_agent_actions.cpp`) and **3 thin `CustomRecognition`s** (`PetitSafeClaimButtonReco`, `PetitGiftBadgeReco`, `PetitMeteorItemReco` in `maa_agent_recognitions.cpp`) |
| **Zero-TCP In-Process Agent** | `libpetit_agent_inproc.so` | `agent/src/maa_agent_runtime.cpp` | Exports **12 C API symbols** (`inproc_agent_api.h`) invoked directly inside the runner process with zero TCP IPC serialization overhead; `build-agent.ps1` enforces zero static `NEEDED` dependency on `libMaaFramework.so` / `libMaaAgentServer.so` |
| **CLI Fallback & Probe** | `libpetit_agent.so` / host `petit_probe` | `agent/src/maa_agent_cli_stub.cpp`, `tasks/lifecycle/probe_runner.cpp` | Out-of-process TCP fallback binary and `--probe` CLI exposing **8 offline vision operations**: `inspect_water_vision`, `inspect_coastal_ai`, `match_template_region`, `sample_region_colors`, `detect_incoming_call`, `detect_game_state`, `test_template`, and `nav_detect` |

### Vision Model Suite & `<=50%` Real CPU Core Hard Cap

- **Model inventory**: `resource/manifest.json` tracks **19 on-disk model entries**: **3 required PP-OCRv6 small files** (`det.onnx`, `rec.onnx`, `keys.txt`, managed by MaaFramework `InferenceEp`) and **8 dual-precision non-OCR vision model pairs (16 `.onnx` files)**: `fish_det` (6-class fish & golden-fish detector), `coastal_seg` (coastal water & wooden pier), `beach_seg` (4-class beach & shoal segmentation isolating wadeable shoals out of deep-ocean navigation masks), `inland_seg_v7` (4-class inland water / white-line / dirt road), `chop_tile_seg` (3-class woodcutting chop-tile), `chop_viewgen_seg` (low-angle 5-class woodcutting), `beachcombing_det` (15-class full-frame beachcombing), and `beachcombing_det_crop` (`512×512` crop verifier). Standard builds bundle the 8 static QDQ INT8 models, while base FP32/FP16 models ship separately in `PetitMeow-models-fp32-v<ver>.zip` for `overrides/model/`. Missing optional models fall back cleanly to classical vision.
- **CPU thread & memory bounds**: `CpuTopologyProbe.kt` reads `/sys/devices/system/cpu/{possible,present,cpu[0-9]+}` to measure true physical core count unaffected by big.LITTLE core parking, and together with C++ `compute_ort_hard_cap` enforces `maxAllowedThreads = max(1, (realCores * 50) / 100)` (disabling dual-model concurrency when capped at 1 core). Combined with ARM64 mid-core affinity (`cpu_affinity.cpp`) and **90-second idle ORT session reclamation**, long unattended sessions keep thermal and RAM footprint bounded.

## 3. Cross-End Observability & 87 Stable Error Codes

Kotlin `:core` and the C++20 Agent share one structured observability contract (`OBSERVABILITY_SCHEMA_VERSION = 2`):

- **87-code unified error catalog (`ObservabilityErrorCode.catalog`)**: Declared in `core/src/main/kotlin/io/github/huanxin886/petitmeow/core/logging/ObservabilitySchema.kt`, each code specifies `stage`, `module`, `requiredEvidenceKeys`, `retryPolicy` (`NO_RETRY`, `LIMITED_RETRY`, `USER_ACTION_REQUIRED`, `DEGRADE_AND_CONTINUE`), and localization keys across four sub-catalogs:
  1. **Shell auth, virtual display, startup & log codes (38 codes)**: Defined directly in `ObservabilitySchema.kt` (`AUTH_*`, `SERVICE_BIND_*`, `PI_*`, `DISPLAY_*`, `CAPTURE_STALE`, `APP_START_*`, `WORLD_HUD_TIMEOUT`, `PATROL_*`, `OCR_*`, etc.).
  2. **Cross-end native error codes (24 `CrossEndErrorCodes.kt` entries + `STORAGE_DUAL_CORRUPTION`)**: Aligned 1:1 with all **25 non-`None` `petit::ErrorCode` enum values** in C++ `agent/include/petit/common/runtime/error.hpp`, spanning `ENV_*` (2), `MODEL_*` (7), `PERCEPTION_*` (3), `GUARD_*` (6), `STORAGE_*` (2), and `TASK_*` (5).
  3. **Storage & chained migration codes (10 `StorageErrorCode` entries)**: Covers primary/mirror atomic writes, corrupt-primary auto-recovery, migration snapshots, and path safety checks.
  4. **Config preflight & runtime ACK rejection codes (15 `PiConfigErrorCode` entries)**: Covers JSON/enum/range validation, semantic hash mismatches, out-of-order/timed-out ACKs, and ORT spin violations.
- **Locked timing categories**: The 18 timing literals returned by C++ `op_category_name()` (`op_span.hpp`) are verified 1:1 against Kotlin `OP_TIMING_ALLOWED_CATEGORIES` (`OpTimingModels.kt`) by `scripts/check_arch_gates.py`, with `trace_id` and `span_id` propagated end-to-end across SQLite log events.

## 4. Gradle Modules & Repository Tree

### Gradle Modules

| Module / Build | Path | Core Responsibility |
| :--- | :--- | :--- |
| `:app` | `app/` | Main Android client (Kotlin + Jetpack Compose + Material 3 + Koin + JNI `app/src/main/native/`): UI workbenches, online multi-server plaza, blueprint manager, 51-slot calibration, 3 control backends, local MCP, BYOK AI, 5-platform BotBridge, 14 notification channels, Ed25519 hotfixes, and self-hosted telemetry |
| `:core` | `core/` | PI config merge/mirror, SQLite v2 structured log store, 87 `ObservabilityErrorCode` entries, `ThermalGuardPolicy` (42°C throttle / 45°C cooldown pause), `RiskPopupCircuitBreaker` (`@@PETIT:RISK@@` immediate stop), and safe storage primitives |
| `:hidden-api` | `modules/hidden-api/` | `compileOnly` Android hidden-API stubs for privileged virtual display and input injection (mockable in JVM tests) |
| `:annotation-api` | `modules/annotation-api/` | Preferences DataStore schema annotations (`@PrefSchema` / `@PrefKey`) |
| `:ksp-processor` | `modules/ksp-processor/` | Compile-time KSP generator producing type-safe DataStore accessors |
| `:semi-icons` | `modules/semi-icons/` | Semi Design vector drawables and `SemiIconRes` bindings |
| `:macrobenchmark` | `modules/macrobenchmark/` | On-device startup/frame benchmarks and Baseline Profile generator |
| `:testapp` | `modules/testapp/` | Minimal landscape text-input app used for end-to-end `InputText` and touch verification |
| `build-logic` | `build-logic/` | Included build hosting convention plugins (`maafw.android.*`, `maafw.pi.assets`, `maafw.agent.runtime`, `PiAssetsValidator`, `VerifyR8KeepsTask`, `GitVersion`) |

### Core Directory Layout

```text
PetitMeow/
├── app/src/main/
│   ├── java/com/aliothmoon/maafw/
│   │   ├── accessibility/        # Accessibility gesture controller & MediaProjection capture session
│   │   ├── ai/                   # On-device BYOK AI assistant (default off; Keystore AES-GCM / approvals / VLM)
│   │   ├── blueprint/            # Planet blueprint pack store, 3-way diff & site planner (BlueprintPackStore / BlueprintDiffService)
│   │   ├── bridge/               # Privileged input/frame bridge & P0/P1 preview contract
│   │   ├── calibration/          # 51-slot live calibration panel, AutoCornerCalibrator & SAF zip I/O
│   │   ├── capability/           # Protocol-agnostic business kernel (68 tools + 6 resources registry SSOT)
│   │   ├── config/               # Multi-server package resolver (GameServerPackageResolver) & semantic config hash
│   │   ├── cooking/ creature/ crop/  # Cooking scan/explore bridge, creature/crop handbooks & workbench stores
│   │   ├── dataset/              # 12-category runtime masked diagnostic capture stream (in-memory UID mask & resize)
│   │   ├── map/                  # Island panorama repository, interactive canvas & zone/start-point editor
│   │   ├── mcp/                  # Zero-dependency local Streamable HTTP MCP Server (default off)
│   │   ├── overlay/              # Floating ball, virtual-display transparent minimap & pure-black OLED screensaver
│   │   ├── privileged/ & root/   # Shizuku / Root gateways, UserService watchdog & Android 14+ VDM virtual display
│   │   ├── project/              # PI V2 loader, 3-layer resource resolver, Ed25519 dual-layer hotfixes & model scan
│   │   ├── runner/               # MaaFramework runner, CpuTopologyProbe, 4-tier hardware check & live metrics
│   │   ├── schedule/             # Exact-alarm scheduler, cross-midnight windows & cold-start survival patrol
│   │   ├── telemetry/            # Dual-default-off self-hosted telemetry (telemetry.petitmeow.cn) & S0.5 6-file bundle
│   │   ├── ui/                   # Compose screens (Home, Tasks, Blueprints, Calibration, Logs, Stats, Recipes, Flowers, Compost, Checklist, Plaza, Settings)
│   │   └── update/               # GitHub Releases (optional Token + per-page ETag cache) & MirrorChyan CDK updater
│   └── native/                   # JNI bridges (custom_controller.cpp, bridge_preview.cpp, preview_pacer.h, etc.)
├── core/                         # Shared JVM/Android core (ObservabilitySchema, CrossEndErrorCodes, thermal & risk breakers)
├── config/interface_src/         # Modular PI V2 sources (meta.json, presets.json, tasks/*.json, options/*.json)
├── agent/                        # Self-contained 4-layer C++20 Native Agent (CMake + Ninja + CTest)
│   ├── include/petit/            # Layered public headers (common/, perception/, services/, blueprint/, coastal/, explore/, nav/)
│   ├── src/
│   │   ├── common/               # L0 CoordMapper, 25 ErrorCodes, 18-cat OpTracer, TouchGuard, NEON SAT & tri-state motion
│   │   ├── perception/           # L1 frame cache, 8-pair direct ORT, NCNN, embedded reticle/HUD INT8, backpack & rhythm audio
│   │   ├── services/             # L2 OverlayGuard, PhoneMenu, Dialogue, Eat & Tool services
│   │   ├── tasks/                # L3 9 task domains (blueprint / craft_shop / explore / fishing / flower / lifecycle / nav / routine / woodcutting)
│   │   ├── maa_agent_actions.cpp       # 60 CustomAction registration table
│   │   └── maa_agent_recognitions.cpp  # 3 declarative-pipeline thin CustomRecognitions
│   └── tests/                    # Host unit tests & probe_main.cpp
├── resource/                     # PI V2 resource root (63 tasks / 8 groups / 8 presets / 436 options / 15 pipelines / 90 720P PNGs + 52-file 1080P layer)
├── scripts/                      # Build, static gates, modular interface compiler, packager, quantizer, benchmark & MCP proxy
├── build-logic/                  # Gradle convention plugins, PI asset validator & R8 keep verification task
├── modules/                      # 6 internal helper modules (annotation-api / hidden-api / ksp-processor / macrobenchmark / semi-icons / testapp)
└── .github/workflows/            # 9 CI/CD, Ed25519 hotfix, contributor sync & MirrorChyan release workflows
```

### Island Map Cache On-Disk Schema (`<piRoot>/cache/islands/<island_id>/`)

C++ `agent/src/tasks/nav/island_cache.cpp` and Kotlin `IslandMapRepository` read and write the same atomic directory (`pano_rect.png` decode capped at `<= 2048px` for OOM safety):

| File | Purpose |
| :--- | :--- |
| `pano_rect.png` | Orthographic full-island panorama rectified via `H_rect` |
| `pano_meta.json` | Dimensions, dHash fingerprint, and timestamp (MCP summary strips `self_player_name`, exposing only `has_self_player_name`) |
| `grid.bin` | Traversability and cost grid (binary magic `"PMGD"`, version `1`) |
| `terrain_zones.bin` | Read-only cross-island true-shoal and terrain-zone sidecar used by serpentine beachcombing and deep-ocean isolation |
| `objects.json` | Trees, fruit trees, and static obstacles detected by the voxel object detector |
| `user_overrides.json` / `.backup.json` | User include/exclude zones, task start point, blocked cells, and monotonic `revision` (writes atomic `.backup.json` first; hot-reloaded by the Agent without restart) |
| `calibration.json` | Per-island running speed and camera safe-ray calibration constants |
| `daily_progress.json` | Daily woodcutting and fruit-shaking ledger (resets at `06:00` UTC+8) |
| `minimap_state.json` | Live pose, target, and planned route snapshot rendered by `LiveMinimapCard` and `FloatingMinimapController` |

## 5. Safety, Anti-Misclick & Privacy Guardrails

| Guardrail | Source Location | Enforcement Mechanism |
| :--- | :--- | :--- |
| Anti-stuck touch release | `agent/src/common/input/touch_guard.cpp` + `privileged/` | RAII `TouchGuard` releases all contacts on exit, exception, timeout, or emergency stop, paired with per-`displayId` slot isolation and Android 14+ stuck-pointer self-healing |
| Thermal & risk circuit breakers | `core/.../ops/AutoOpsPolicy.kt` (`ThermalGuardPolicy` + `RiskPopupCircuitBreaker`) | Enabled by default: battery temperature at `42°C` triggers `3×` frame throttling and `45°C` pauses for cooldown (`41.5°C` / `40.5°C` hysteresis); `@@PETIT:RISK@@` (remote-login kick / CAPTCHA / account risk) or spend prompts trigger an immediate zero-tap halt |
| Inference thread hard cap | `app/.../runner/CpuTopologyProbe.kt` + `agent/src/perception/onnx/coastal_ai.cpp` | Reads true total cores from `/sys/devices/system/cpu/` and locks ORT threads to `<= max(1, floor(realCores * 50%))`, disabling dual-model concurrency when capped at 1 core |
| Planet blueprint safety gate | `app/.../capability/BlueprintTools.kt` + `agent/src/tasks/blueprint/` | Defaults to read-only `dry_run` planning (zero touch); `verified_batch` live construction is fail-closed blocked by the B1/B3 calibration gate unless B1/B3 passes or the caller explicitly sets `verify_island_match=false` with `conflict_policy="skip_unknown_safe_only"` to hand off live visual calibration to the L3 runner |
| Primary display isolation | `app/.../capability/VirtualDisplayTools.kt` + `overlay/FloatingMinimapController.kt` | `VIRTUAL_DISPLAY_CONTROL` requires `displayId > 0`, forbidding unattended touch on primary `Display #0`; the transparent floating minimap attaches only when `(shizuku \| root) && activeVirtualDisplayId > 0` and stays disabled at process level under Accessibility |
| End-to-end UID masking & redaction | `app/.../capability/UidMasker.kt` + `agent/src/common/runtime/telemetry_redact.cpp` + `tasks/craft_shop/radiant_screenshot.cpp` | 7-key lockstep C++/Kotlin redaction with zero plaintext UIDs in local file paths; MCP captures default to `mask_uid=true`; BYOK VLM, radiant catch screenshots, in-game phone header UIDs, diagnostic views, and telemetry frames mask UIDs in memory before storage or upload |
| Keystore encryption & backup isolation | `app/.../ai/AiSecretCipher.kt` + `res/xml/*backup*` + notification allowlist | AI API keys and Bot tokens are encrypted with `AndroidKeyStore` `AES/GCM/NoPadding`; MCP/AI preferences are excluded from cloud backup and portable exports; notification backups apply a strict positive-field redaction allowlist; webhooks enforce SSRF guards with bounded DNS |
| Self-hosted telemetry & S0.5 bundle | `app/.../telemetry/TelemetryController.kt` + `dataset/DatasetCaptureStore.kt` + `scripts/check_arch_gates.py` | Targets self-hosted `telemetry.petitmeow.cn` with both `telemetryEnabled` and `telemetryAttachScreenshots` **off by default** (enforced statically by `check_arch_gates.py` and `io.sentry.auto-init="false"`); enabling the master toggle sends scrubbed metrics only (zero screenshots), while the secondary consent toggle streams 12 runtime categories of in-memory UID-masked resized frames; S0.5 6-file diagnostic bundles export offline even before starting a run |
| System proxy respect & CI isolation | `scripts/check_arch_gates.py` + `.github/workflows/pr-check.yml` | `Proxy.NO_PROXY` is banned across production sources; all PRs pause at the `pr-approval` manual environment gate and run with `contents: read` and zero secrets |

---

**Further Reading**: [Build Guide](../../../BUILDING.en.md) · [CI / CD Workflows](ci-workflows.md) · [Mobile Asset & Navigation Index](mobile-asset-and-nav-index.md) · [MCP Server Guide](../user/mcp-guide.md) · [Calibration Guide](../user/calibration-guide.md)
