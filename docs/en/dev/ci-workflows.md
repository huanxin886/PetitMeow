# GitHub Actions CI / CD Workflows

[简体中文](../../zh/dev/ci-workflows.md) · **English** | [Home](../../../README.en.md) · [User Manual](../user/manual.md) · [Changelog](../../../CHANGELOG.en.md) · [Build Guide](../../../BUILDING.en.md)

## 1. Workflow Overview

| File | Trigger | Core Responsibilities | Permissions / Secrets |
| :--- | :--- | :--- | :--- |
| [`_build-and-check.yml`](../../../.github/workflows/_build-and-check.yml) | Reusable workflow (`workflow_call`) | Runs i18n/BOM/workflow-shell/resource-pack validation, all Python unit tests, C++20 `ctest`, NDK 29 multi-ABI (`arm64-v8a` / `x86_64` via `release_abi`) `libpetit_agent.so` (enforces 16KB `0x4000` alignment), `:app:testDebugUnitTest`, `:app:assembleRelease` + `:app:verifyReleaseR8Keeps`, standalone resource packs, and `SHA256SUMS.txt` | `contents: read`; secrets passed explicitly by callers |
| [`ci.yml`](../../../.github/workflows/ci.yml) | `push` to `main` / manual dispatch | Runs checks, builds the `arm64-v8a` Release APK and resource packs, uploads artifacts (14-day retention); when `HEAD` has build-relevant changes (including `core/`) since the last release, **publishes a GitHub Pre-release with zero rebuild** as `v<base>-preview.<YYYYMMDD>.<commitCount>` (`<!-- petitmeow-commit: <sha> -->`); cleanly skips duplicate builds on commits tagged for `release.yml`, runs static + C++20 checks only for CI/docs-only pushes, and sets `cancel-in-progress: false` to prevent cancelled red `×` check marks on `main` | Check/build: `contents: read`; publish job only: `contents: write`; inherits optional signing secrets |
| [`pr-check.yml`](../../../.github/workflows/pr-check.yml) | `pull_request` targeting `main` | Pauses at **`approval-gate` (`environment: pr-approval`) awaiting maintainer approval** (active on this repository); after approval, runs static checks, C++/JVM unit tests, and trial APK build (7-day retention) | Strictly `contents: read`, **never receives any secrets**, `pull_request_target` forbidden |
| [`nightly-preview.yml`](../../../.github/workflows/nightly-preview.yml) | Daily **19:00 UTC (03:00 CST / UTC+8)** / manual dispatch (`force` / `dry_run`) | Calls [`scripts/ci_preview_version.py`](../../../scripts/ci_preview_version.py) to compare `main` `HEAD` against the `<!-- petitmeow-commit: <sha> -->` marker of the last non-draft release (stable or preview); **skips within 5 seconds if `ci.yml` already published or there are no new commits**, otherwise builds and publishes a fallback SemVer 2.0.0 Pre-release | Check/build: `contents: read`; publish job only: `contents: write` |
| [`release.yml`](../../../.github/workflows/release.yml) | Push of `v*` tag (excluding preview tags) / manual dispatch | Publishes stable, `alpha`, `beta`, or `rc` releases (auto-generates commit-categorized release notes below the download table); **stable releases require `ANDROID_KEYSTORE_*` secrets by default**; appends [MirrorChyan Fast Download](https://mirrorchyan.com/en/projects?rid=PetitMeow) links and triggers `mirrorchyan_release.yml` & `mirrorchyan_release_note.yml` to sync assets and release notes to MirrorChyan | Publish job: `contents: write`, `actions: write` |
| [`sync-contributors.yml`](../../../.github/workflows/sync-contributors.yml) | Daily **19:30 UTC (03:30 CST / UTC+8)** / `push(main)` (`paths-ignore` + non-bot guard) / manual dispatch | Runs `scripts/test_sync_contributors.py` and `scripts/sync_contributors.py` to merge PetitMeow & upstream contributors (bot-filtered, 0-diff idempotent, BOM-checked) and commits all 4 outputs (`app/src/main/assets/contributors.json`, `CONTRIBUTORS.md`, `README.md`, `README.en.md`) with `[skip ci]` when changed (`paths-ignore` + `github.actor != 'github-actions[bot]'` + `[skip ci]` triple loop guard) | `contents: write` (default `GITHUB_TOKEN`) |
| [`mirrorchyan_release.yml`](../../../.github/workflows/mirrorchyan_release.yml) / [`mirrorchyan_release_note.yml`](../../../.github/workflows/mirrorchyan_release_note.yml) | Triggered via `workflow_dispatch` by `release.yml` (`release_note` also listens on `release: [edited]`) | Runs only on the official repo (`huanxin886/PetitMeow`): syncs Tag Release `arm64-v8a` APK, full resource pack, and Release Notes to [MirrorChyan](https://mirrorchyan.com/en/projects?rid=PetitMeow) (RID: `PetitMeow`) | `MirrorChyanUploadToken` secret |

> **Tip**: GitHub automatically suspends `schedule` workflows on public repositories after 60 consecutive days without commits. Click **Enable workflow** on the Actions tab to re-enable it.

## 2. PR Manual Approval Gate (Active / Self-Host Setup Reference)

> **Current status**: The **`pr-approval` environment gate is already active** on `huanxin886/PetitMeow`. The two-layer setup below is kept for maintenance audits or initial setup when deploying on a fork (free on public repositories).

To ensure **every PR (including external forks and repeat contributors) requires maintainer approval before running checks**, enable both layers:

1. **Create protected Environment `pr-approval` with Required Reviewer (`huanxin886`)**
   - Web UI: `Settings → Environments → New environment`, name it `pr-approval` → check **Required reviewers** → add `huanxin886` → save.
   - Or configure via `gh` CLI:
     ```bash
     USER_ID=$(gh api user --jq .id)
     gh api -X PUT repos/huanxin886/PetitMeow/environments/pr-approval \
       --input - <<EOF
     {
       "reviewers": [{"type": "User", "id": ${USER_ID}}]
     }
     EOF
     ```
2. **Tighten external fork PR approval policy (prevents a malicious fork from editing `.github/workflows/pr-check.yml` to strip `environment`)**
   - Web UI: `Settings → Actions → General → Fork pull request workflows from outside collaborators` → select **Require approval for all outside collaborators**.
   - Or configure via `gh` CLI:
     ```bash
     gh api -X PUT repos/huanxin886/PetitMeow/actions/permissions/fork-pr-contributor-approval \
       -f approval_policy=all_external_contributors
     ```

## 3. Release Signing Secrets (Active / Self-Host Setup Reference)

> **Current status**: The 4 persistent repository secrets below are **already configured** on `huanxin886/PetitMeow`. After `v0.2.3-preview.20261207.562`, `ci.yml`, `nightly-preview.yml`, and `release.yml` default to `signing_mode=release` with the same certificate (`pr-check.yml` intentionally omits secrets and always stays ephemerally signed).

### Official Public Signing Certificate (For APK Verification)

| Field | Value |
| :--- | :--- |
| Subject DN | `CN=PetitMeow, OU=Release, O=PetitMeow Open Source, C=CN` |
| Algorithm / Validity | `RSA-4096` (`SHA256withRSA`), `2026-12-07` through `2054-04-24` (UTC, 10,000 days) |
| Cert SHA-256 | `38:87:D9:63:02:D8:7B:F1:8D:48:71:39:CD:4B:4B:33:7B:51:86:01:41:D1:31:B1:65:AB:8F:AD:14:5D:46:67` |
| Cert SHA-256 (compact) | `3887d96302d87bf18d487139cd4b4b337b51860141d131b165ab8fad145d4667` |
| Cert SHA-1 | `32:9B:2A:B7:29:CF:5E:DD:EC:A7:41:E2:A7:D9:5C:8A:CA:AF:D7:03` |

Verify any downloaded APK with Android SDK `apksigner verify --print-certs PetitMeow-<version>-arm64-v8a.apk` and confirm `Signer #1 certificate SHA-256 digest` matches the compact digest above. The private `.jks` and passwords live strictly in the maintainer's offline backup and encrypted GitHub Actions secrets — **never commit them to Git**.

### Self-Host Setup for Forks

Add the following 4 repository secrets under `Settings → Secrets and variables → Actions` (or pipe via `gh secret set` stdin):

| Secret Name | Description |
| :--- | :--- |
| `ANDROID_KEYSTORE_BASE64` | Single-line Base64-encoded `.jks` (`PKCS12` recommended) file (no line breaks) |
| `ANDROID_KEYSTORE_PASSWORD` | Keystore password (same as key password for `PKCS12`) |
| `ANDROID_KEY_ALIAS` | Key alias (official repo example: `petitmeow-release`) |
| `ANDROID_KEY_PASSWORD` | Key password |

- **When configured**: `ci.yml`, `nightly-preview.yml`, and `release.yml` sign automatically with the persistent certificate (`signing_mode=release`), enabling direct in-place upgrades across previews and formal releases. Migrating from earlier ephemeral previews (`≤ v0.2.3-preview.20261207.562`) requires a one-time backup (calibration `.zip` + map `.zip`), uninstall, and reinstall.
- **When unconfigured / PR trial builds**: `pr-check.yml` intentionally receives zero secrets and always uses an ephemeral `keytool` certificate. Unconfigured forks also fall back to an **ephemeral test keystore** on `ci.yml` and `nightly-preview.yml` (highlighted in the Release Notes), while stable builds in `release.yml` **fail fast and block release**.
- **In-app updater compatibility**: Preview version strings (`v0.2.3-preview.<YYYYMMDD>.<commitCount>`) strictly follow SemVer 2.0.0, and APKs are named `PetitMeow-<version>-arm64-v8a.apk` to match `GitHubUpdate.kt` / `UpdateVersion.kt` automatically (the `<!-- downloads:start --> ... <!-- downloads:end -->` download table is stripped cleanly inside the in-app update dialog). The first stable tag must be `>= v0.2.3`.

## 4. MirrorChyan Auto-Sync & Accelerated Download Links

- **Auto-sync scope**: After `release.yml` creates a GitHub Release for a stable or Beta tag, it automatically dispatches [`mirrorchyan_release.yml`](../../../.github/workflows/mirrorchyan_release.yml) and [`mirrorchyan_release_note.yml`](../../../.github/workflows/mirrorchyan_release_note.yml) (guarded by `github.repository_owner == 'huanxin886'`) to sync `PetitMeow-*-arm64-v8a.apk`, the full resource pack `petitmeow-resource-v!(*-lite).zip`, and the Release Notes to [**MirrorChyan (RID: `PetitMeow`)**](https://mirrorchyan.com/en/projects?rid=PetitMeow).
- **Release Notes download notice & boundary**:
  - `release.yml`, `ci.yml`, and `nightly-preview.yml` preserve the `<!-- downloads:start -->`, `<!-- downloads:end -->`, and `<!-- petitmeow-commit: <sha> -->` markers while adding a MirrorChyan download notice and footer link (`https://mirrorchyan.com/zh/projects?rid=PetitMeow` / [`en`](https://mirrorchyan.com/en/projects?rid=PetitMeow)).
  - Daily and CI preview builds from `ci.yml` and `nightly-preview.yml` are published **exclusively on GitHub Releases** (permanently free); stable and Beta tag releases are synced to MirrorChyan for both browser downloads and in-app CDK updates (**Settings → Update Check**).
