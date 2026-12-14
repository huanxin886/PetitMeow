# GitHub Actions CI / CD 工作流说明

**简体中文** · [English](../../en/dev/ci-workflows.md) | [返回首页](../../../README.md) · [用户手册](../user/manual.md) · [更新日志](../../../CHANGELOG.md) · [构建指南](../../../BUILDING.md)

## 1. 工作流总览

| 文件 | 触发条件 | 核心职责 | 权限 / 密钥 |
| :--- | :--- | :--- | :--- |
| [`_build-and-check.yml`](../../../.github/workflows/_build-and-check.yml) | 复用工作流 (`workflow_call`) | 统一执行 i18n/BOM/workflow-shell/资源包校验、按需 Python/C++20 `ctest` 与 `:app:testDebugUnitTest` 单测、NDK 29 多 ABI（`arm64-v8a` / `x86_64` / `universal`）`libpetit_agent.so`（强制 16KB `0x4000` 对齐校验）、`:app:assembleRelease` + `:app:verifyReleaseR8Keeps`、独立资源包与产物 SHA-256 | `contents: read`；密钥按调用方显式透传 |
| [`ci.yml`](../../../.github/workflows/ci.yml) | `push` 到 `main`（仅限改动 `resource/manifest.json` 或 `resource/interface.json`）/ 手动触发 | **版本驱动发版**：普通代码/文档/模型提交推送到 `main` 不触发本工作流；仅当主动更新版本号时调用 [`scripts/ci_preview_version.py`](../../../scripts/ci_preview_version.py) 强校验 `manifest.json` 与 `interface.json` 的 `version` 一致、符合严格 SemVer 2.0.0 且不含禁用 `preview` 命名。若仅改模型哈希未改版本号、目标 `v<version>` 已发布或 `HEAD` 已打 Tag，则 5 秒内干净跳过；确认为全新未发布版本时，自动构建全量三架构 APK（`arm64-v8a` / `x86_64` / `universal`）+ 双资源包 + `SHA256SUMS.txt` 并直接以 `v<version>` 发布 GitHub Release（含 `-<prerelease>` 后缀自动标为 Pre-release，无后缀自动标为 Latest 正式版；官方仓正式签名发版后自动同步至 Mirror酱） | 检查与构建 `contents: read`；仅发布作业 `contents: write`、`actions: write`；继承可选签名 Secrets |
| [`pr-check.yml`](../../../.github/workflows/pr-check.yml) | 指向 `main` 的 `pull_request` | 先停在 **`approval-gate`（`environment: pr-approval`）等待仓库所有者批准**（当前仓库已启用），批准后才执行发布前轻量校验与试构建（保留 7 天） | 严格 `contents: read`，**绝不传入任何 Secrets**，禁用 `pull_request_target` |
| [`release.yml`](../../../.github/workflows/release.yml) | 推送 `v*` Tag（严格 SemVer 2.0.0，排除 `preview` 标签）/ 手动触发 | 手动推 Tag 渠道的正式版 / `alpha` / `beta` / `rc` 发版（与 `ci.yml` 零冲突：若 `v<version>` Release 已由 `ci.yml` 发布则自动跳过，手动 `workflow_dispatch` 支持幂等覆盖）；自动按提交信息生成分类更新说明并置于下载区下方；**正式版默认强制要求配置 `ANDROID_KEYSTORE_*` Secrets**；发版后自动触发 `mirrorchyan_release.yml` 与 `mirrorchyan_release_note.yml` 同步至 Mirror酱 | 发布作业 `contents: write`、`actions: write` |
| [`sync-contributors.yml`](../../../.github/workflows/sync-contributors.yml) | 每日 **UTC 19:30（北京时间 03:30）** / `push(main)`（`paths-ignore` + 非 bot 守卫） / 手动触发 | 运行 `scripts/test_sync_contributors.py` 与 `scripts/sync_contributors.py`，合并本仓与上游源版贡献者（过滤机器人、0-diff 幂等、UTF-8 无 BOM 校验），有实质变化时以 `[skip ci]` 自动提交全部 4 份产物：`app/src/main/assets/contributors.json`、`CONTRIBUTORS.md`、`README.md` 与 `README.en.md`（通过 `paths-ignore` + `github.actor != 'github-actions[bot]'` + `[skip ci]` 三重护栏杜绝自触发死循环） | `contents: write`（使用默认 `GITHUB_TOKEN`） |
| [`mirrorchyan_release.yml`](../../../.github/workflows/mirrorchyan_release.yml) / [`mirrorchyan_release_note.yml`](../../../.github/workflows/mirrorchyan_release_note.yml) | 由 `ci.yml` / `release.yml` 发版后自动 `workflow_dispatch`（说明同步亦监听 `release: [edited]`） | 仅在官方仓库（`huanxin886/PetitMeow`）执行：将发布版本的 `arm64-v8a` APK、`x86_64` APK、完整资源包及 Release Notes 自动同步至 [Mirror酱](https://mirrorchyan.com/zh/projects?rid=PetitMeow)（RID：`PetitMeow`） | `MirrorChyanUploadToken` Secret |

> **版本驱动发版说明**：原每晚自动生成 `-preview.<YYYYMMDD>.<count>` 快照的 `nightly-preview.yml` 定时任务及 `preview` 自动拼接命名已彻底停用移除。日常开发提交到 `main` 不再触发 APK 编译；需要发布新的预发布版（如 `0.3.6-alpha.1` / `0.3.6-beta.1` / `0.3.6-rc.1`）或正式版（如 `0.3.6`）时，同步更新 `resource/manifest.json` 与 `resource/interface.json` 中的 `"version"` 字段并推送至 `main`（或推送对应 `v<version>` Tag），CI 将直接以该版本号产出全部资产：
> - Tag 与 Release 标题：`v<version>` / `PetitMeow v<version>`
> - APK：`PetitMeow-<version>-arm64-v8a.apk`、`PetitMeow-<version>-x86_64.apk`、`PetitMeow-<version>-universal.apk`
> - 资源包：`petitmeow-resource-v<version>.zip`、`petitmeow-resource-v<version>-lite.zip`
> - Artifact 名称：`petitmeow-release-<version>-<abi>`

> **提示**：公开仓库连续 60 天无任何提交活动时，GitHub 会自动暂停 `schedule` 定时工作流（如 `sync-contributors.yml`），在 Actions 页面点击「Enable workflow」即可恢复。

## 2. PR 人工审批门禁（已启用 / 自建配置参考）

> **当前状态**：`huanxin886/PetitMeow` 仓库已启用 **`pr-approval` 审批门禁**；以下两层保护步骤保留供维护核查或 Fork 自建仓库时首次配置（公开仓库免费支持）。

为确保 **所有 PR（包括外部 Fork 与同仓/老贡献者 PR）都必须经维护者批准才能运行检查**，需同时开启以下两层保护：

1. **创建受保护 Environment `pr-approval` 并指定 Required Reviewer（`huanxin886`）**
   - 网页路径：`Settings → Environments → New environment` 命名为 `pr-approval` → 勾选 **Required reviewers** → 添加 `huanxin886` → 保存。
   - 或使用 `gh` CLI 一键配置：
     ```bash
     USER_ID=$(gh api user --jq .id)
     gh api -X PUT repos/huanxin886/PetitMeow/environments/pr-approval \
       --input - <<EOF
     {
       "reviewers": [{"type": "User", "id": ${USER_ID}}]
     }
     EOF
     ```
2. **收紧外部 Fork PR 审批策略（防止恶意 Fork 修改 `.github/workflows/pr-check.yml` 绕过 `environment`）**
   - 网页路径：`Settings → Actions → General → Fork pull request workflows from outside collaborators` → 选择 **Require approval for all outside collaborators**。
   - 或使用 `gh` CLI 一键配置：
     ```bash
     gh api -X PUT repos/huanxin886/PetitMeow/actions/permissions/fork-pr-contributor-approval \
       -f approval_policy=all_external_contributors
     ```

## 3. Release 签名 Secrets（已启用 / 自建配置参考）

> **当前状态**：`huanxin886/PetitMeow` **已配置**以下 4 项持久化 Repository Secrets；自 `v0.2.3-preview.20261207.562` 之后，`ci.yml` 与 `release.yml` 均默认以 `signing_mode=release` 产出同一签名的 APK（`pr-check.yml` 有意不继承 Secrets，始终使用临时签名）。

### 官方签名公钥证书信息（可用于核验 APK 真实性）

| 项目 | 值 |
| :--- | :--- |
| 证书主体 (DN) | `CN=PetitMeow, OU=Release, O=PetitMeow Open Source, C=CN` |
| 密钥算法 / 有效期 | `RSA-4096`（`SHA256withRSA`），`2026-12-07` 至 `2054-04-24`（UTC，10,000 天） |
| 证书 SHA-256 | `38:87:D9:63:02:D8:7B:F1:8D:48:71:39:CD:4B:4B:33:7B:51:86:01:41:D1:31:B1:65:AB:8F:AD:14:5D:46:67` |
| 证书 SHA-256（紧凑） | `3887d96302d87bf18d487139cd4b4b337b51860141d131b165ab8fad145d4667` |
| 证书 SHA-1 | `32:9B:2A:B7:29:CF:5E:DD:EC:A7:41:E2:A7:D9:5C:8A:CA:AF:D7:03` |

可使用 Android SDK `apksigner verify --print-certs PetitMeow-<version>-arm64-v8a.apk` 核对 `Signer #1 certificate SHA-256 digest` 与上表紧凑值一致。私钥 `.jks` 与密码仅在维护者离线备份及 GitHub 加密 Secrets 中保存，**严禁提交至仓库**。

### Fork 自建配置步骤

在 `Settings → Secrets and variables → Actions`（或通过 `gh secret set` 从 stdin 写入）新增以下 4 个 Repository Secrets：

| Secret 名称 | 说明 |
| :--- | :--- |
| `ANDROID_KEYSTORE_BASE64` | 签名 `.jks`（推荐 `PKCS12`）文件的 Base64 编码（单行无换行） |
| `ANDROID_KEYSTORE_PASSWORD` | Keystore 密码（`PKCS12` 下与 Key 密码保持一致） |
| `ANDROID_KEY_ALIAS` | Key 别名（官方示例：`petitmeow-release`） |
| `ANDROID_KEY_PASSWORD` | Key 密码 |

- **已配置时**：`ci.yml` 与 `release.yml` 自动使用持久化证书签名（`signing_mode=release`），预发布版与正式版可直接覆盖升级；从历史早期临时签名包（`≤ v0.2.3-preview.20261207.562`）迁移时需先备份校准 `.zip` 与地图 `.zip`，一次性卸载重装。
- **未配置 / PR 试构建时**：`pr-check.yml` 故意不传入任何 Secrets，始终使用 `keytool` 临时测试签名；未配置 Secrets 的 Fork 仓库在 `ci.yml` 发布预发布版或仅构建校验时会自动回退为**临时测试签名**并在 Release Notes 显著提示，而正式版（无预发布后缀）在 `ci.yml` 与 `release.yml` 下默认均会**主动报错拦截**。
- **应用内更新兼容**：所有发布版本号严格遵循 SemVer 2.0.0（正式版 `vX.Y.Z`、预发布版 `vX.Y.Z-alpha.N` / `vX.Y.Z-beta.N` / `vX.Y.Z-rc.N`），APK 命名为 `PetitMeow-<version>-<abi>.apk`，与 `GitHubUpdate.kt` / `UpdateVersion.kt` 自动按通道与已装包 ABI 匹配（且 `<!-- downloads:start --> ... <!-- downloads:end -->` 下载表会在 App 更新弹窗内自动剥离）。

## 4. Mirror酱自动同步与高速下载入口

- **自动同步范围**：`ci.yml`（正式签名发布）与 `release.yml` 在创建 GitHub Release 后，均会自动触发 [`mirrorchyan_release.yml`](../../../.github/workflows/mirrorchyan_release.yml) 与 [`mirrorchyan_release_note.yml`](../../../.github/workflows/mirrorchyan_release_note.yml)（限定 `github.repository_owner == 'huanxin886'`），将 `PetitMeow-*-arm64-v8a.apk`、`PetitMeow-*-x86_64.apk`、完整资源包 `petitmeow-resource-v!(*-lite).zip` 与发版说明同步至 [**Mirror酱（项目 ID：`PetitMeow`）**](https://mirrorchyan.com/zh/projects?rid=PetitMeow)。
- **Release Notes 下载说明与边界**：
  - `ci.yml` 与 `release.yml` 均保留 `<!-- downloads:start -->`、`<!-- downloads:end -->` 与 `<!-- petitmeow-commit: <sha> -->` 标记，并在产物表及底部补充 `[已有 Mirror酱 CDK？前往 Mirror酱 高速下载](https://mirrorchyan.com/zh/projects?rid=PetitMeow)` 引导链接。
  - GitHub Releases 始终永久免费直下；官方发布的正式版与预发布版支持在 [Mirror酱项目页](https://mirrorchyan.com/zh/projects?rid=PetitMeow) 或应用内「设置 → 更新检查」配置 CDK 一键高速更新。
