# GitHub Actions CI / CD Workflows & Signing Reference

[简体中文](../../zh/dev/ci-workflows.md) · **English** | [Home](../../../README.en.md) · [User Manual](../user/manual.md) · [Changelog](../../../CHANGELOG.en.md) · [Build Guide](../../../BUILDING.en.md)

PetitMeow defines **9 workflows** under `.github/workflows/` (the legacy `nightly-preview.yml` cron workflow and `-preview.*` auto-synthesized version strings have been permanently removed). Routine code and documentation pushes to `main` do not trigger APK builds; every stable release, pre-release, and hotfix archive is driven by an explicit SemVer 2.0.0 version bump or tag.

## 1. Workflow Trigger & Reuse Graph

```mermaid
flowchart LR
    PR["pull_request -> main"] --> Gate["pr-check.yml (pr-approval manual gate, zero secrets)"]
    Gate --> Check["_build-and-check.yml (preflight + ASan/UBSan + unit tests + trial APK)"]

    VerPush["main modifies manifest.json or interface.json"] --> CI["ci.yml (ci_preview_version.py SemVer 2.0.0 check)"]
    TagPush["v* tag push or manual dispatch"] --> Rel["release.yml (tag release + categorized release notes)"]

    CI --> Check
    Rel --> Check
    Check --> Agent["_build-agent.yml (NDK 29 + Maa v6.0.0 + ccache + 16KB check)"]

    CI -->|"Publishes GitHub Release v<version>"| MC["mirrorchyan_release.yml + mirrorchyan_release_note.yml"]
    Rel -->|"Publishes GitHub Release v<version>"| MC

    HF["Manual workflow_dispatch"] --> Hotfix["hotfix-release.yml (Ed25519 config & grouped ONNX hotfix packs)"]
    Cron["Daily 19:30 UTC / push(main)"] --> Sync["sync-contributors.yml ([skip ci] updates 4 contributor files)"]
```

## 2. All 9 Workflows

| Workflow File | Trigger | Execution Pipeline & Outputs | Permissions & Secret Scope |
| :--- | :--- | :--- | :--- |
| [`_build-agent.yml`](../../../.github/workflows/_build-agent.yml) | `workflow_call` (reusable) | Sets up Python 3.12, MaaFramework `v6.0.0`, NDK `29.0.13599879`, and `ccache` on `ubuntu-latest`; runs `scripts/build-agent.ps1 -AndroidOnly` to cross-compile `arm64-v8a` / `x86_64` `libpetit_agent_inproc.so` and `libpetit_agent.so`, verifies 16KB `0x4000` `PT_LOAD` alignment and `.variant-manifest.json`, and uploads shared `agent-dist` artifacts | `contents: read`; zero secrets |
| [`_build-and-check.yml`](../../../.github/workflows/_build-and-check.yml) | `workflow_call` (reusable) | Runs 3 jobs: `preflight` (`check_i18n_strings.py`, `check_workflow_shell.py`, UTF-8 BOM scan, `check_arch_gates.py`, `check_pipeline_graph.py`, `build_interface_json.py --check` + unit tests, `build-resource-pack.ps1 -AllReleasePacks -VerifyOnly`, plus optional Python tests and Host C++20 `ctest`), `host-sanitizers` (Linux Host C++20 ASan + UBSan gate), and `android-build-and-test` (consumes `_build-agent.yml`, optional `:core`/`:app` JVM tests, `:app:assembleRelease` + `:app:verifyReleaseR8Keeps`, release resource packs, and `SHA256SUMS.txt`) | `contents: read`; signing secrets passed explicitly only by release callers |
| [`ci.yml`](../../../.github/workflows/ci.yml) | `push` to `main` (only when `resource/manifest.json` or `resource/interface.json` changes) / `workflow_dispatch` | **Primary version-driven release pipeline**: [`scripts/ci_preview_version.py`](../../../scripts/ci_preview_version.py) enforces identical strict SemVer 2.0.0 `"version"` values across both files (rejecting `preview` tags). Exits cleanly within ~5s if `"version"` did not change (e.g., hash-only updates) or `v<version>` already exists. For a new version, builds `arm64-v8a`, `x86_64`, and `universal` APKs + all release resource packs + `SHA256SUMS.txt` and publishes GitHub Release `v<version>` (`-alpha`/`-beta`/`-rc` -> Pre-release; plain `X.Y.Z` -> Latest) | Check/build: `contents: read`; publish job: `contents: write`, `actions: write`; receives `ANDROID_KEYSTORE_*` |
| [`pr-check.yml`](../../../.github/workflows/pr-check.yml) | `pull_request` targeting `main` | Pauses at protected environment **`pr-approval` awaiting maintainer review**; once approved, invokes `_build-and-check.yml` with `run_preflight`, `run_unit_tests`, `run_sanitizers`, and `build_apk` enabled (7-day artifact retention) | Strictly `contents: read`; **zero secrets** (`allow_ephemeral_signing: true`), `pull_request_target` forbidden |
| [`release.yml`](../../../.github/workflows/release.yml) | Push of `v*` tag (excluding `*preview*`) / `workflow_dispatch` | **Tag-driven release pipeline**: skips cleanly on tag push if `ci.yml` already published `v<version>` (zero race/conflict; `workflow_dispatch` supports idempotent overwrite); generates categorized commit release notes below the download table; **blocks stable releases if persistent signing secrets are missing** | Publish job: `contents: write`, `actions: write`; receives `ANDROID_KEYSTORE_*` |
| [`hotfix-release.yml`](../../../.github/workflows/hotfix-release.yml) | Manual `workflow_dispatch` | Validates SemVer 2.0.0 tag format and runs `build_interface_json.py --check`, `check_arch_gates.py`, `check_pipeline_graph.py`, and `check_i18n_strings.py`; signs and packs Ed25519 config hotfix overlays (`petitmeow-hotfix-*.zip`) plus optional grouped/full ONNX model hotfix packs (`fishing` / `woodcutting` / `explore` / `ocr` / `all` -> `petitmeow-models-manifest-*.json` and `petitmeow-model-pack-*.zip`), publishing to GitHub Release `PetitMeow Hotfix <tag>` | `contents: write`; reads `vars.PETIT_HOTFIX_ED25519_PUBLIC_KEYS` / `KEY_ID` and `secrets.PETIT_HOTFIX_ED25519_PRIVATE_KEY` |
| [`sync-contributors.yml`](../../../.github/workflows/sync-contributors.yml) | Daily 19:30 UTC (03:30 UTC+8) / `push(main)` (`paths-ignore`) / `workflow_dispatch` | Runs `test_sync_contributors.py` and `sync_contributors.py` to merge PetitMeow and upstream contributors (bot-filtered, 0-diff idempotent, BOM-checked), committing `app/src/main/assets/contributors.json`, `CONTRIBUTORS.md`, `README.md`, and `README.en.md` with `[skip ci]` (`paths-ignore` + non-bot actor guard + `[skip ci]` prevent self-trigger loops) | `contents: write` (default `GITHUB_TOKEN`) |
| [`mirrorchyan_release.yml`](../../../.github/workflows/mirrorchyan_release.yml) | Dispatched by `ci.yml` / `release.yml` after release creation | Runs only on the official repository (`github.repository_owner == 'huanxin886'`): uploads all 4 matrix assets (`PetitMeow-*-arm64-v8a.apk` as `android/arm64`, `PetitMeow-*-x86_64.apk` as `android/amd64`, `PetitMeow-*-universal.apk` as `android/''`, and `petitmeow-resource-v!(*-lite).zip`) to [MirrorChyan](https://mirrorchyan.com/en/projects?rid=PetitMeow) (RID: `PetitMeow`) | `MirrorChyanUploadToken` secret |
| [`mirrorchyan_release_note.yml`](../../../.github/workflows/mirrorchyan_release_note.yml) | Dispatched by release workflows, or `release: [edited]` | Runs only on the official repository: syncs the GitHub Release Notes for that version to MirrorChyan (RID: `PetitMeow`) | `MirrorChyanUploadToken` secret |

### Cutting a Release & Artifact Naming

To publish a stable release (such as `0.4.14`) or pre-release (such as `0.4.14-beta.1` or `0.4.14-rc.1`), update `"version"` identically in both `resource/manifest.json` and `resource/interface.json` (verify locally with `python scripts/check_arch_gates.py`) and merge to `main`. `ci.yml` automatically produces:

- **Git tag & release title**: `v<version>` / `PetitMeow v<version>` (`versionCode = 560 + commitCount`, with `VERSION_CODE_OFFSET = 560` kept in lockstep across `GitVersion.kt`, `ci_preview_version.py`, and `_build-and-check.yml`)
- **Three ABI APKs**: `PetitMeow-<version>-arm64-v8a.apk`, `PetitMeow-<version>-x86_64.apk`, and `PetitMeow-<version>-universal.apk` (no leading `v`, matched automatically by channel and installed ABI in `GitHubUpdate.kt` / `UpdateVersion.kt`)
- **Resource & precision extension packs**: `petitmeow-resource-v<version>.zip` (standard INT8 pack), `petitmeow-resource-v<version>-lite.zip` (model-free lite pack), and `PetitMeow-models-fp32-v<version>.zip` (FP32/FP16 precision extension pack)
- **Checksums**: Individual `.sha256` files plus consolidated `SHA256SUMS.txt`

GitHub automatically pauses `schedule` triggers (such as `sync-contributors.yml`) on public repositories after 60 days without commits; click **Enable workflow** under the Actions tab to resume.

## 3. Manual PR Approval Gate (Two-Layer Setup)

`huanxin886/PetitMeow` enforces a two-layer gate so every PR (including external forks and returning contributors) must be reviewed by a maintainer before any workflow job runs. Self-hosted forks can apply the same free protection on public repositories using `gh` CLI:

1. **Create protected environment `pr-approval` with required reviewers** (`Settings → Environments → New environment: pr-approval → Required reviewers`):

```bash
USER_ID=$(gh api user --jq .id)
gh api -X PUT repos/<owner>/<repo>/environments/pr-approval --input - <<EOF
{
  "reviewers": [{"type": "User", "id": ${USER_ID}}]
}
EOF
```

2. **Require approval for all outside fork collaborators**, preventing a fork PR from editing `.github/workflows/pr-check.yml` to strip `environment: pr-approval` (`Settings → Actions → General → Fork pull request workflows from outside collaborators → Require approval for all outside collaborators`):

```bash
gh api -X PUT repos/<owner>/<repo>/actions/permissions/fork-pr-contributor-approval \
  -f approval_policy=all_external_contributors
```

## 4. Persistent APK Signing & Ed25519 Hotfix Keys

### Official Public Signing Certificate (APK Verification)

Official `ci.yml` and `release.yml` builds share one persistent RSA-4096 certificate, allowing direct in-place upgrades across pre-releases and stable releases:

| Field | Value |
| :--- | :--- |
| Subject DN | `CN=PetitMeow, OU=Release, O=PetitMeow Open Source, C=CN` |
| Algorithm & Validity | `RSA-4096` (`SHA256withRSA`), `2026-12-07` to `2054-04-24` (UTC, 10,000 days) |
| Certificate SHA-256 | `38:87:D9:63:02:D8:7B:F1:8D:48:71:39:CD:4B:4B:33:7B:51:86:01:41:D1:31:B1:65:AB:8F:AD:14:5D:46:67` |
| Certificate SHA-256 (compact) | `3887d96302d87bf18d487139cd4b4b337b51860141d131b165ab8fad145d4667` |
| Certificate SHA-1 | `32:9B:2A:B7:29:CF:5E:DD:EC:A7:41:E2:A7:D9:5C:8A:CA:AF:D7:03` |

Verify any downloaded APK with Android SDK `apksigner`:

```bash
apksigner verify --print-certs PetitMeow-<version>-arm64-v8a.apk
```

Confirm that `Signer #1 certificate SHA-256 digest` matches `3887d96302d87bf18d487139cd4b4b337b51860141d131b165ab8fad145d4667`.

### Repository Secrets & Variables for Self-Hosted Forks

Never commit `.jks` keystores or Ed25519 private keys to Git. Configure secrets and variables under `Settings → Secrets and variables → Actions`:

| Kind | Name | Purpose & Fallback Behavior |
| :--- | :--- | :--- |
| Secret | `ANDROID_KEYSTORE_BASE64` | Single-line Base64-encoded `.jks` (`PKCS12` recommended); when unset, `ci.yml` pre-releases and trial builds fall back to an ephemeral `keytool` certificate, while **stable releases abort immediately** |
| Secret | `ANDROID_KEYSTORE_PASSWORD` | Keystore password |
| Secret | `ANDROID_KEY_ALIAS` | Key alias (e.g., `petitmeow-release`) |
| Secret | `ANDROID_KEY_PASSWORD` | Key password |
| Secret | `PETIT_HOTFIX_ED25519_PRIVATE_KEY` | Ed25519 private key used by `hotfix-release.yml` to sign config and ONNX hotfix manifests; aborts if public keys are configured without the private key |
| Variable | `PETIT_HOTFIX_ED25519_PUBLIC_KEYS` / `PETIT_HOTFIX_ED25519_KEY_ID` | Client verification public-key set and active key ID (defaults to `v1`) |
| Secret | `MirrorChyanUploadToken` | Official repo only (`repository_owner == 'huanxin886'`); forks skip `mirrorchyan_*` workflows automatically |

## 5. MirrorChyan Sync & In-App Updater Contract

- **Distribution scope**: GitHub Releases remain permanently free for direct downloads. After each official release, `mirrorchyan_release.yml` and `mirrorchyan_release_note.yml` automatically push the `arm64-v8a`, `x86_64`, and `universal` APKs, full resource pack, and Release Notes to [MirrorChyan (RID: `PetitMeow`)](https://mirrorchyan.com/en/projects?rid=PetitMeow) for optional CDN-accelerated browser downloads and in-app CDK updates (**Settings → Update Check**).
- **Release Notes markers**: Both `ci.yml` and `release.yml` emit `<!-- downloads:start --> ... <!-- downloads:end -->` and `<!-- petitmeow-commit: <sha> -->` markers so the in-app update dialog strips the download table and displays clean release notes.
