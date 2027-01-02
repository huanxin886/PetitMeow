# Building for Android (arm64-v8a / x86_64)

[简体中文](BUILDING.md) · **English**

[Home](README.en.md) · [User Manual](docs/en/user/manual.md) · [Changelog](CHANGELOG.en.md) · [Architecture](docs/en/dev/architecture.md)

PetitMeow builds 64-bit Android `arm64-v8a` (physical devices) and `x86_64` (PC emulators) APKs on Windows, Linux, and macOS. Run every command below from the repository root unless noted otherwise.

## 1. Prerequisites & Toolchain Baseline

| Tool | Required Version | Purpose & Hard Constraints |
| :--- | :--- | :--- |
| OS | Windows 10/11 x64, Linux x64, macOS | GitHub Actions runs on `ubuntu-latest` |
| JDK | **JDK 17** (Eclipse Temurin 17 recommended) | Gradle Wrapper pins **Gradle 9.4.1** with **AGP 9.2.1** and **Kotlin 2.3.21** |
| Android SDK | `platforms;android-37.0`, `build-tools;36.1.0`, `cmake;3.22.1` | `compileSdk = 37`, `targetSdk = 36`, `minSdk = 28` (Android 9+, 64-bit only) |
| Android NDK | **`29.0.13599879`** (NDK 29, LLVM 20) | **Do NOT use NDK 27** (see caution below) |
| PowerShell | **PowerShell 7+ (`pwsh`)** | Executes `scripts/*.ps1`; **never run Windows PowerShell 5.1 (`powershell.exe`)** |
| Python | **Python 3.12+** | Fetches MaaFramework SDK, compiles `interface.json`, runs static gates and unit tests |
| CMake + Ninja | **CMake 3.22+** + **Ninja** (`ccache` auto-used if installed) | Cross-compiles the C++20 Agent; host `ctest` also requires a C++20 compiler and `zlib` (Linux: `g++` + `zlib1g-dev`; Windows: WinLibs MinGW64) |

> [!CAUTION]
> **Android NDK 29 is required (do NOT use NDK 27)**: The `llvm-strip` shipped in NDK 27 (LLVM 18) breaks the 16KB (`0x4000`) ELF `PT_LOAD` page alignment of `libopencv_world4.so`, causing linker failures on Android 15/16+ 16KB-page devices and failing `build-agent.ps1` verification. Set `BUILD_NDK_VERSION=29.0.13599879` in your environment or `build.ndkVersion=29.0.13599879` in `local.properties`.

> [!WARNING]
> **Never invoke `powershell.exe` (Windows PowerShell 5.1)**: PowerShell 5.1 reads BOM-less UTF-8 scripts using the legacy ANSI code page, corrupting non-ASCII literals. Every build script enforces `#Requires -Version 7.0`. Always run `pwsh -NoProfile -File ...`.

Install all required Android SDK and NDK packages with `sdkmanager`:

```powershell
# Windows (pwsh)
& "$env:ANDROID_HOME\cmdline-tools\latest\bin\sdkmanager.bat" --sdk_root="$env:ANDROID_HOME" --install `
  "platforms;android-37.0" `
  "build-tools;36.1.0" `
  "cmake;3.22.1" `
  "ndk;29.0.13599879"
```

```bash
# Linux / macOS
sdkmanager --sdk_root="${ANDROID_HOME}" --install \
  "platforms;android-37.0" \
  "build-tools;36.1.0" \
  "cmake;3.22.1" \
  "ndk;29.0.13599879"
```

## 2. Clean Build in 4 Steps

### Step 1: Fetch and Stage MaaFramework `v6.0.0`

```powershell
# Default: download, verify, and stage both arm64-v8a and x86_64 prebuilts
python scripts/setup_maa_framework.py --tag v6.0.0

# Single-ABI phone iteration (add --skip-download when working offline from .maa-cache/)
python scripts/setup_maa_framework.py --tag v6.0.0 --abi arm64-v8a
```

This script downloads `MAA-android-<arch>-v6.0.0.zip` from `MaaXYZ/MaaFramework` into `.maa-cache/`, verifies byte size, GitHub Release SHA-256 digest, and ZIP CRC32, strips `libc++_shared.so` plus 6 unused non-mobile libraries (keeping required `libMaaFramework.so`, `libMaaUtils.so`, `libMaaControlUnit.so`, `libncnn.so`, `libMaaAndroidNativeControlUnit.so`, etc.), atomically stages `app/src/main/jniLibs/<abi>/`, and writes `.maafwversion`.

### Step 2: Build the C++20 Native Agent (`libpetit_agent_inproc.so` + `libpetit_agent.so`)

```powershell
# Fastest first APK build: cross-compile both Android ABIs without running host ctest
pwsh -NoProfile -File scripts/build-agent.ps1 -AndroidOnly

# Phone-only iteration (pair with -Pbuild.debugAbi=arm64-v8a)
pwsh -NoProfile -File scripts/build-agent.ps1 -AndroidOnly -Abi arm64-v8a

# Full build: run host C++20 ctest + cross-compile both Android ABIs
pwsh -NoProfile -File scripts/build-agent.ps1

# Clean rebuild with an explicit NDK 29 path
pwsh -NoProfile -File scripts/build-agent.ps1 -AndroidOnly -Clean -NdkDir "$env:ANDROID_HOME/ndk/29.0.13599879"
```

Key behaviors and flags:

- **Dual native outputs**: For each ABI, the script outputs both `libpetit_agent_inproc.so` (zero-TCP in-process Agent exporting 12 C symbols, verified to have zero static `NEEDED` dependency on `libMaaFramework.so` or `libMaaAgentServer.so`) and `libpetit_agent.so` (child-process fallback and `--probe` CLI) under `agent-dist/<abi>/jniLibs/`.
- **16KB alignment & variant lock**: `llvm-readelf` verifies `0x4000` `PT_LOAD` alignment on both `.so` files, and `agent-dist/.variant-manifest.json` records the active variant (`release` vs `debug`) and SHA-256 digests so Debug (`-DebugPackage` / `-BuildType Debug`) and Release native libraries can never be mixed.
- **ABI parity**: `-Abi` defaults to `all` (`arm64-v8a` and `x86_64`). Every ABI packaged into your APK must exist in `agent-dist`, otherwise `prepare()` fails at runtime.

### Step 3: Configure `local.properties` and Build the APK with Gradle

Create or verify `local.properties` in the repository root (if `pi.profile` is omitted, `build-logic` automatically loads [petitmeow.pi-profile.yaml](petitmeow.pi-profile.yaml)):

```properties
sdk.dir=C:\\Android\\Sdk
pi.profile=petitmeow.pi-profile.yaml
build.debugAbi=arm64-v8a
build.releaseAbi=arm64-v8a
build.ndkVersion=29.0.13599879
```

**Debug APK (daily phone or emulator development)**:

```powershell
# Windows (pwsh) - physical arm64-v8a phone/tablet
$env:BUILD_NDK_VERSION = '29.0.13599879'
.\gradlew.bat :app:assembleDebug -Pbuild.debugAbi=arm64-v8a

# 64-bit PC Android emulator (MuMu, LDPlayer, BlueStacks x86_64 instance)
.\gradlew.bat :app:assembleDebug -Pbuild.debugAbi=x86_64

# Lightweight Debug APK without bundled .onnx models (can hot-import full pack later via SAF)
.\gradlew.bat :app:assembleDebug -Pbuild.debugAbi=arm64-v8a -PbundleModels=false
```

```bash
# Linux / macOS
export BUILD_NDK_VERSION='29.0.13599879'
./gradlew :app:assembleDebug -Pbuild.debugAbi=arm64-v8a
```

**Release APK and R8 keep verification**:

Omitting keystore credentials produces an unsigned Release APK locally without failing the build. When both environment variables and `local.properties` define signing credentials, environment variables take precedence:

```powershell
$env:BUILD_NDK_VERSION = '29.0.13599879'
$env:KEYSTORE_PATH = '<path-to-release.jks>'
$env:KEYSTORE_PASSWORD = '<keystore-password>'
$env:KEY_ALIAS = '<key-alias>'
$env:KEY_PASSWORD = '<key-password>'

# Single-ABI Release APK (pass -Pbuild.releaseAbi=all for a dual-ABI universal APK)
.\gradlew.bat :app:assembleRelease :app:verifyReleaseR8Keeps -Pbuild.releaseAbi=arm64-v8a
```

Gradle configuration notes:

- `gradle.properties` enables `org.gradle.parallel=true`, `org.gradle.caching=true`, and **`org.gradle.configuration-cache=true`** (`BuildProfile`, `BuildSettings`, and CMake inputs are wired through Gradle's `Provider` API), with `-Xmx4096m -XX:MaxMetaspaceSize=1g -Dfile.encoding=UTF-8`. On Windows machines running concurrent worktrees, pass `--max-workers=2` to cap peak memory.
- AGP `splits.abi` is forbidden (it corrupts `BuildConfig.MAFW_PACKAGE_ABI` and is blocked by `scripts/check_arch_gates.py`). Always select ABIs via `-Pbuild.debugAbi` and `-Pbuild.releaseAbi` (`arm64-v8a`, `x86_64`, or `all`).
- Pass `-PenableComposeTracing=true` only when recording Compose Perfetto traces.

### Step 4 (As Needed): Compile Modular `interface.json` and Standalone Resource Packs

**When editing tasks, groups, presets, or options**: Do not hand-edit `resource/interface.json`. Edit the modular sources under `config/interface_src/` (`meta.json`, `presets.json`, `tasks/*.json`, `options/*.json`) and run:

```powershell
# Deterministically compile config/interface_src/ -> resource/interface.json (63 tasks / 8 groups / 8 presets / 436 options)
python scripts/build_interface_json.py

# Verify zero byte drift against resource/interface.json (enforced in CI)
python scripts/build_interface_json.py --check
```

**Build standalone resource or hotfix archives** (written to `dist/`, version read from `resource/manifest.json`):

```powershell
# Standard primary pack (PP-OCRv6 small + 8 primary static INT8 vision models)
pwsh -NoProfile -File scripts/build-resource-pack.ps1

# Lite pack (excludes *.onnx; keeps keys.txt, pipelines, templates, and anchors -> *-lite.zip)
pwsh -NoProfile -File scripts/build-resource-pack.ps1 -NoModels

# Optional FP32/FP16 precision extension pack (packaged under overrides/model/...; extract manually into app pi/ dir)
pwsh -NoProfile -File scripts/build-resource-pack.ps1 -ModelsFp32

# Single-process batch build of all release packs (standard, lite, config hotfix, 4 grouped + full model hotfixes, FP32)
pwsh -NoProfile -File scripts/build-resource-pack.ps1 -AllReleasePacks -OutDir dist
```

`dist/`, `agent-dist/`, `agent/build-*/`, and `.maa-cache/` are git-ignored build artifacts and must never be committed.

## 3. Pre-PR Local Gate Suite (Matches `_build-and-check.yml`)

Run this sequence before opening a PR or bumping the release version to reproduce all CI checks locally:

```powershell
# 1. Static & contract gates: 3-file i18n + plurals parity, arch/privacy gates, pipeline graph, interface drift, workflow shell
python scripts/check_i18n_strings.py
python scripts/check_arch_gates.py
python scripts/check_pipeline_graph.py
python scripts/build_interface_json.py --check
python scripts/check_workflow_shell.py

# 2. Python toolchain & MCP proxy unit tests
python -m unittest `
  scripts/test_build_interface_json.py `
  scripts/test_build_scripts_guard.py `
  scripts/test_setup_maa_framework.py `
  scripts/test_sync_contributors.py `
  scripts/test_ci_preview_version.py `
  scripts/mcp/test_petitmeow_mcp_proxy.py `
  scripts/test_vision_benchmark.py `
  scripts/test_m5_ml_scripts.py `
  scripts/test_preview_quality_validator.py `
  scripts/test_quantize_fish_det.py `
  scripts/test_quantize_onnx_models.py

# 3. Resource manifest, model SHA-256, interface.json URL allowlist, forbidden PC keycap & 3-copy license check
pwsh -NoProfile -File scripts/build-resource-pack.ps1 -AllReleasePacks -VerifyOnly

# 4. Host C++20 unit tests (install "onnxruntime>=1.17,<2" once, then run setup_host_ort_env.py)
python scripts/setup_host_ort_env.py
pwsh -NoProfile -File scripts/build-agent.ps1 -HostOnly

# 5. Linux / WSL only: Host C++20 ASan + UBSan memory & undefined-behavior gate (enabled on every PR)
# pwsh -NoProfile -File scripts/build-agent.ps1 -HostOnly -Sanitizers

# 6. Gradle convention plugin tests and :core / :app JVM unit tests
.\gradlew.bat -p build-logic :convention:test --max-workers=2
.\gradlew.bat :core:testDebugUnitTest :app:testDebugUnitTest -Pbuild.debugAbi=arm64-v8a --max-workers=2
```

Offline vision and preview utilities:

- **Offline vision probe**: Host binary `petit_probe` (and Android `libpetit_agent.so --probe`) provides 8 offline operations (`inspect_water_vision`, `inspect_coastal_ai`, `match_template_region`, `sample_region_colors`, `detect_incoming_call`, `detect_game_state`, `test_template`, `nav_detect`) for regression testing without launching the game.
- **Benchmarking & quantization**: Pair `scripts/vision_benchmark.py` (0 false-positive gate), `scripts/preview_quality_validator.py` (virtual-display preview pacing validator), and `scripts/quantize_onnx_models.py` (static QDQ INT8 quantizer) when modifying vision operators or ONNX models.

## 4. Common Build Pitfalls & Troubleshooting

| Symptom / Error | Root Cause | Fix Command / Resolution |
| :--- | :--- | :--- |
| `ELF 16KB 页对齐校验失败（期望末尾 0x4000）` | Built with NDK 27, whose `llvm-strip` breaks `0x4000` `PT_LOAD` alignment | Install `ndk;29.0.13599879`, set `$env:BUILD_NDK_VERSION='29.0.13599879'`, and rerun `build-agent.ps1 -Clean` |
| Gradle fails on `agent-dist` variant mismatch or missing `.so` for an ABI | `agent-dist/.variant-manifest.json` blocked mixing Debug and Release native binaries, or `-Abi arm64-v8a` was used before an `all`/`x86_64` APK build | For Release builds, run `pwsh -NoProfile -File scripts/build-agent.ps1 -AndroidOnly -Abi all`; use `-DebugPackage` only with `:app:assembleDebug` |
| `build_interface_json.py --check` exits with `1` | `resource/interface.json` was edited directly or not regenerated after `config/interface_src/` changes | Apply edits under `config/interface_src/` and run `python scripts/build_interface_json.py` |
| `THIRD_PARTY_NOTICES.md SHA-256 mismatch` or `manifest.json` data hash mismatch | Only one copy of the legal file was updated, or Windows Git converted LF to CRLF | Keep `LICENSE` and `THIRD_PARTY_NOTICES.md` byte-identical across root, `resource/`, and `app/src/main/assets/legal/`; run `git add --renormalize .` to restore LF endings |
| `INSTALL_FAILED_NO_MATCHING_ABIS` on emulator install | Installed an `arm64-v8a` APK onto an `x86_64` PC emulator, or ran a 32-bit emulator instance | Use a 64-bit Android 9+ emulator instance (32-bit `armeabi-v7a` / `x86` is unsupported) and build with `-Pbuild.debugAbi=x86_64` or `all` |
| Host `-HostOnly` misses `g++`/`ninja` or fails to locate ONNX Runtime | Missing local C++20 compiler or unconfigured Python `onnxruntime` library path | Install WinLibs MinGW64 + Ninja on Windows (`g++ ninja-build zlib1g-dev` on Linux), then run `pip install "onnxruntime>=1.17,<2"` and `python scripts/setup_host_ort_env.py` |
| UTF-8 BOM check fails in preflight | Editor saved a source, config, or script file with a UTF-8 BOM | Re-save all tracked text files as **UTF-8 without BOM + LF** |

## 5. Asset Manifest, 3-Copy License Sync & Encoding Rules

- **Single source of truth for models & data ([`resource/manifest.json`](resource/manifest.json))**: Records **19 model/OCR assets** (3 required PP-OCRv6 small files + 8 dual-precision vision model pairs = 16 `.onnx` files; 4-class cast-reticle and 25-class HUD icon classifiers are compiled into C++ static INT8 weights with zero `.onnx` on disk), **6 data tables** (`redeem_codes.json`, `harvest_catalog.json`, `cuisine_recipes.json`, `cuisine_unlocks.json`, `diagnostic_images.json`, `ingredient_tiers.json`), `icon.png`, and the **`mcp` capability inventory** (`68` tools = `20` `read_only` + `24` `config_write` + `24` `virtual_display_control`, plus `6` resources). Whenever updating any model or data table, update both byte size and lowercase SHA-256 in `resource/manifest.json` and document provenance/license in [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).
- **LF line-ending lock & 3-copy legal sync**: `.gitattributes` locks `resource/resource/model/ocr/keys.txt`, `resource/resource/data/*.json`, all three `THIRD_PARTY_NOTICES.md` copies, `gradlew`, and `*.sh` to **LF**. Edits to `LICENSE` or `THIRD_PARTY_NOTICES.md` must stay byte-for-byte identical across root, `resource/`, and `app/src/main/assets/legal/` (enforced by both `check_arch_gates.py` and `build-resource-pack.ps1 -VerifyOnly`).
- **Pinned runtime dependencies** ([`gradle/libs.versions.toml`](gradle/libs.versions.toml)): MaaFramework Android SDK `v6.0.0`, Compose BOM `2026.05.01`, Koin `4.2.1`, OkHttp `5.1.0`, JNA `5.18.1`, Shizuku `13.1.5`, `libsu` `6.0.0`, and `sentry-android-core` `8.58.0` wired to self-hosted `telemetry.petitmeow.cn` (both `telemetryEnabled` and `telemetryAttachScreenshots` default to `false`, with `io.sentry.auto-init="false"` enforced in `AndroidManifest.xml`).

## 6. CI/CD Releases & Developer References

- **9 GitHub Actions workflows**: Releases are version-driven (bump `"version"` identically in `resource/manifest.json` and `resource/interface.json` on `main`, or push a `v*` SemVer 2.0.0 tag) to build signed `arm64-v8a`, `x86_64`, and `universal` APKs plus release resource packs, automatically syncing to GitHub Releases and MirrorChyan (RID: `PetitMeow`). Ed25519-signed config and grouped ONNX hotfix overlays ship via `hotfix-release.yml`. See [CI / CD Workflows](docs/en/dev/ci-workflows.md) for the full workflow graph, `pr-approval` setup, and RSA-4096 signing certificate digest.
- **Further reading**:
  - Gradle module boundaries, 4-layer C++20 Agent, 87 cross-end error codes, and directory layout: [System Architecture](docs/en/dev/architecture.md)
  - 90 720P templates, C++ call sites, in-game phone coordinates, and island navigation: [Mobile Asset & Navigation Index](docs/en/dev/mobile-asset-and-nav-index.md)
  - Local MCP server (68 tools + 6 resources) and 51-slot calibration: [MCP Server Guide](docs/en/user/mcp-guide.md) · [Calibration Guide](docs/en/user/calibration-guide.md)

PetitMeow's source code is licensed under **[AGPL-3.0-only](LICENSE)**. Third-party dependencies, models, and visual templates retain their respective licenses as documented in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and [licenses/](licenses/).
