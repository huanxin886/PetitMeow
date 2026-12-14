# GitHub Actions CI / CD Workflows

[简体中文](../../zh/dev/ci-workflows.md) · **English** | [Home](../../../README.en.md) · [User Manual](../user/manual.md) · [Changelog](../../../CHANGELOG.en.md) · [Build Guide](../../../BUILDING.en.md)

## 1. Workflow Overview

| File | Trigger | Core Responsibilities | Permissions / Secrets |
| :--- | :--- | :--- | :--- |
| [`_build-and-check.yml`](../../../.github/workflows/_build-and-check.yml) | Reusable workflow (`workflow_call`) | Runs i18n/BOM/workflow-shell/resource-pack validation, optional Python/C++20 `ctest` and `:app:testDebugUnitTest` suites, NDK 29 multi-ABI (`arm64-v8a` / `x86_64` / `universal`) `libpetit_agent.so` (enforces 16KB `0x4000` alignment), `:app:assembleRelease` + `:app:verifyReleaseR8Keeps`, standalone resource packs, and per-asset SHA-256 | `contents: read`; secrets passed explicitly by callers |
| [`ci.yml`](../../../.github/workflows/ci.yml) | `push` to `main` (only when `resource/manifest.json` or `resource/interface.json` changes) / manual dispatch | **Version-driven release**: ordinary code/docs/model pushes to `main` do not even start CI; when manifest/interface files are touched, [`scripts/ci_preview_version.py`](../../../scripts/ci_preview_version.py) enforces matching strict SemVer 2.0.0 versions across both files (rejecting any `preview` naming). Skips cleanly within 5s when `"version"` did not change (e.g. model hash updates), when `v<version>` is already published, or when `HEAD` already carries a release tag; for a brand-new unpublished version, builds all 3 ABIs (`arm64-v8a`, `x86_64`, `universal`) + both resource packs + `SHA256SUMS.txt` and publishes GitHub Release `v<version>` directly (`-<prerelease>` -> Pre-release, plain `X.Y.Z` -> Latest Release; official signed releases auto-sync to MirrorChyan) | Check/build: `contents: read`; publish job only: `contents: write`, `actions: write`; inherits optional signing secrets |
| [`pr-check.yml`](../../../.github/workflows/pr-check.yml) | `pull_request` targeting `main` | Pauses at **`approval-gate` (`environment: pr-approval`) awaiting maintainer approval** (active on this repository); after approval, runs preflight static checks and trial APK build (7-day retention) | Strictly `contents: read`, **never receives any secrets**, `pull_request_target` forbidden |
| [`release.yml`](../../../.github/workflows/release.yml) | Push of `v*` tag (strict SemVer 2.0.0, excluding `preview` tags) / manual dispatch | Tag-driven stable / `alpha` / `beta` / `rc` releases (conflict-free with `ci.yml`: skips cleanly on push if `ci.yml` already published `v<version>`, supports idempotent overwrite on `workflow_dispatch`); auto-generates commit-categorized release notes below the download table; **stable releases require `ANDROID_KEYSTORE_*` secrets by default**; dispatches `mirrorchyan_release.yml` & `mirrorchyan_release_note.yml` after publishing | Publish job: `contents: write`, `actions: write` |
| [`sync-contributors.yml`](../../../.github/workflows/sync-contributors.yml) | Daily **19:30 UTC (03:30 CST / UTC+8)** / `push(main)` (`paths-ignore` + non-bot guard) / manual dispatch | Runs `scripts/test_sync_contributors.py` and `scripts/sync_contributors.py` to merge PetitMeow & upstream contributors (bot-filtered, 0-diff idempotent, BOM-checked) and commits all 4 outputs (`app/src/main/assets/contributors.json`, `CONTRIBUTORS.md`, `README.md`, `README.en.md`) with `[skip ci]` when changed (`paths-ignore` + `github.actor != 'github-actions[bot]'` + `[skip ci]` triple loop guard) | `contents: write` (default `GITHUB_TOKEN`) |
| [`mirrorchyan_release.yml`](../../../.github/workflows/mirrorchyan_release.yml) / [`mirrorchyan_release_note.yml`](../../../.github/workflows/mirrorchyan_release_note.yml) | Triggered via `workflow_dispatch` by `ci.yml` / `release.yml` (`release_note` also listens on `release: [edited]`) | Runs only on the official repo (`huanxin886/PetitMeow`): syncs `arm64-v8a` APK, `x86_64` APK, full resource pack, and Release Notes to [MirrorChyan](https://mirrorchyan.com/en/projects?rid=PetitMeow) (RID: `PetitMeow`) | `MirrorChyanUploadToken` secret |

> **Version-Driven Release Policy**: The legacy nightly cron workflow (`nightly-preview.yml`) and auto-synthesized `-preview.<YYYYMMDD>.<count>` naming have been completely retired. Routine commits pushed to `main` never trigger APK builds. To publish a new pre-release (e.g. `0.3.6-alpha.1`, `0.3.6-beta.1`, `0.3.6-rc.1`) or stable release (e.g. `0.3.6`), bump `"version"` identically in both `resource/manifest.json` and `resource/interface.json` and push to `main` (or push the matching `v<version>` tag). All outputs directly use `<version>`:
> - Tag & Release title: `v<version>` / `PetitMeow v<version>`
> - APKs: `PetitMeow-<version>-arm64-v8a.apk`, `PetitMeow-<version>-x86_64.apk`, `PetitMeow-<version>-universal.apk`
> - Resource packs: `petitmeow-resource-v<version>.zip`, `petitmeow-resource-v<version>-lite.zip`
> - Artifact names: `petitmeow-release-<version>-<abi>`

> **Tip**: GitHub automatically suspends `schedule` workflows (such as `sync-contributors.yml`) on public repositories after 60 consecutive days without commits. Click **Enable workflow** on the Actions tab to re-enable it.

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

> **Current status**: The 4 persistent repository secrets below are **already configured** on `huanxin886/PetitMeow`. After `v0.2.3-preview.20261207.562`, both `ci.yml` and `release.yml` default to `signing_mode=release` with the same certificate (`pr-check.yml` intentionally omits secrets and always stays ephemerally signed).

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

- **When configured**: Both `ci.yml` and `release.yml` sign automatically with the persistent certificate (`signing_mode=release`), enabling direct in-place upgrades across pre-releases and stable releases. Migrating from historical early ephemeral builds (`≤ v0.2.3-preview.20261207.562`) requires a one-time backup (calibration `.zip` + map `.zip`), uninstall, and reinstall.
- **When unconfigured / PR trial builds**: `pr-check.yml` intentionally receives zero secrets and always uses an ephemeral `keytool` certificate. Unconfigured forks fall back to an **ephemeral test keystore** on `ci.yml` pre-releases and non-publishing manual builds (highlighted in the Release Notes), whereas stable builds (no prerelease suffix) in both `ci.yml` and `release.yml` **fail fast and block release** by default.
- **In-app updater compatibility**: All release versions strictly follow SemVer 2.0.0 (`vX.Y.Z` for stable, `vX.Y.Z-alpha.N` / `vX.Y.Z-beta.N` / `vX.Y.Z-rc.N` for pre-releases), and APKs are named `PetitMeow-<version>-<abi>.apk` to match `GitHubUpdate.kt` / `UpdateVersion.kt` automatically by channel and installed ABI (the `<!-- downloads:start --> ... <!-- downloads:end -->` download table is stripped cleanly inside the in-app update dialog).

## 4. MirrorChyan Auto-Sync & Accelerated Download Links

- **Auto-sync scope**: After `ci.yml` (with official release signing) or `release.yml` creates a GitHub Release, it automatically dispatches [`mirrorchyan_release.yml`](../../../.github/workflows/mirrorchyan_release.yml) and [`mirrorchyan_release_note.yml`](../../../.github/workflows/mirrorchyan_release_note.yml) (guarded by `github.repository_owner == 'huanxin886'`) to sync `PetitMeow-*-arm64-v8a.apk`, `PetitMeow-*-x86_64.apk`, the full resource pack `petitmeow-resource-v!(*-lite).zip`, and the Release Notes to [**MirrorChyan (RID: `PetitMeow`)**](https://mirrorchyan.com/en/projects?rid=PetitMeow).
- **Release Notes download notice & boundary**:
  - Both `ci.yml` and `release.yml` preserve the `<!-- downloads:start -->`, `<!-- downloads:end -->`, and `<!-- petitmeow-commit: <sha> -->` markers while adding a MirrorChyan download notice and footer link (`https://mirrorchyan.com/zh/projects?rid=PetitMeow` / [`en`](https://mirrorchyan.com/en/projects?rid=PetitMeow)).
  - GitHub Releases remain permanently free for direct downloads; official stable and pre-release versions are synced to MirrorChyan for both browser downloads and in-app CDK updates (**Settings → Update Check**).
