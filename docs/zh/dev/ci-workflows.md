# GitHub Actions CI / CD 工作流与签名规范

**简体中文** · [English](../../en/dev/ci-workflows.md) | [返回首页](../../../README.md) · [用户手册](../user/manual.md) · [更新日志](../../../CHANGELOG.md) · [构建指南](../../../BUILDING.md)

仓库 `.github/workflows/` 下共定义 **9 个工作流**（旧版每晚自动拼接 `-preview.*` 的 `nightly-preview.yml` 已永久移除）。日常代码或文档推送至 `main` 不会盲目触发整包编译，所有正式版、预发布版与热更新包均由显式版本号或签名 Tag 驱动。

## 1. 工作流触发与复用拓扑

```mermaid
flowchart LR
    PR["pull_request -> main"] --> Gate["pr-check.yml (pr-approval 人工审批, 零 Secrets)"]
    Gate --> Check["_build-and-check.yml (preflight + ASan/UBSan + 单测 + 试构包)"]

    VerPush["main 改动 manifest.json 或 interface.json"] --> CI["ci.yml (ci_preview_version.py SemVer 2.0.0 校验)"]
    TagPush["推送 v* Tag 或手动触发"] --> Rel["release.yml (Tag 发版 + 自动分类更新说明)"]

    CI --> Check
    Rel --> Check
    Check --> Agent["_build-agent.yml (NDK 29 + Maa v6.0.0 + ccache + 16KB 对齐)"]

    CI -->|"创建 GitHub Release v<version>"| MC["mirrorchyan_release.yml + mirrorchyan_release_note.yml"]
    Rel -->|"创建 GitHub Release v<version>"| MC

    HF["手动 workflow_dispatch"] --> Hotfix["hotfix-release.yml (Ed25519 配置与分组模型热更包)"]
    Cron["每日 03:30 UTC+8 / push(main)"] --> Sync["sync-contributors.yml ([skip ci] 同步 4 份贡献者文件)"]
```

## 2. 全部 9 个工作流职责清单

| 工作流文件 | 触发条件 | 执行链路与产出 | 权限与密钥边界 |
| :--- | :--- | :--- | :--- |
| [`_build-agent.yml`](../../../.github/workflows/_build-agent.yml) | `workflow_call` 内部复用 | 在 `ubuntu-latest` 配置 Python 3.12、MaaFramework `v6.0.0`、NDK `29.0.13599879` 与 `ccache`，调用 `scripts/build-agent.ps1 -AndroidOnly` 编译 `arm64-v8a` / `x86_64` 的 `libpetit_agent_inproc.so` 与 `libpetit_agent.so`，校验 16KB `0x4000` 页对齐与 `.variant-manifest.json` 后上传共享 `agent-dist` 产物 | `contents: read`；零 Secrets |
| [`_build-and-check.yml`](../../../.github/workflows/_build-and-check.yml) | `workflow_call` 内部复用 | 含 3 个作业：`preflight`（`check_i18n_strings.py`、`check_workflow_shell.py`、UTF-8 无 BOM 扫描、`check_arch_gates.py`、`check_pipeline_graph.py`、`build_interface_json.py --check` + 单测、`build-resource-pack.ps1 -AllReleasePacks -VerifyOnly`，按需加跑 Python 单测与宿主机 C++20 `ctest`）、`host-sanitizers`（Linux Host C++20 ASan + UBSan 门禁）与 `android-build-and-test`（复用 `_build-agent.yml`、按需跑 `:core`/`:app` JVM 单测、构建 Release APK + `:app:verifyReleaseR8Keeps`、打包全套资源包与 `SHA256SUMS.txt`） | `contents: read`；签名密钥仅由发版调用方显式传入 |
| [`ci.yml`](../../../.github/workflows/ci.yml) | `push` 到 `main`（仅限改动 `resource/manifest.json` 或 `resource/interface.json`）/ `workflow_dispatch` | **版本驱动发版主通道**：先由 [`scripts/ci_preview_version.py`](../../../scripts/ci_preview_version.py) 强校验两份 JSON 的 `"version"` 完全相等、符合严格 SemVer 2.0.0 且不含 `preview` 字样；若仅更新了模型哈希未改版本号、或目标 `v<version>` Release 已存在，5 秒内直接跳过。确认为全新版本时，构建 `arm64-v8a`、`x86_64`、`universal` 三架构 APK + 全套资源包 + `SHA256SUMS.txt` 并发布 `v<version>`（带 `-alpha`/`-beta`/`-rc` 标为 Pre-release，纯 `X.Y.Z` 标为 Latest） | 构建作业 `contents: read`；仅发布作业 `contents: write`、`actions: write`；接入 `ANDROID_KEYSTORE_*` |
| [`pr-check.yml`](../../../.github/workflows/pr-check.yml) | 指向 `main` 的 `pull_request` | 第一步停在受保护环境 **`pr-approval` 等待维护者人工批准**；批准后调用 `_build-and-check.yml`（全开 `run_preflight`、`run_unit_tests`、`run_sanitizers`、`build_apk`，产物保留 7 天） | 严格 `contents: read`；**零 Secrets**（`allow_ephemeral_signing: true`），禁用 `pull_request_target` |
| [`release.yml`](../../../.github/workflows/release.yml) | 推送 `v*` Tag（排除 `*preview*`）/ `workflow_dispatch` | **Tag 驱动发版通道**：推送 Tag 时若 `ci.yml` 已发布同名 `v<version>` 则自动跳过（零冲突；手动 `workflow_dispatch` 支持幂等覆盖）；自动按提交记录生成分类更新说明置于下载表下方；**正式版缺少持久化签名密钥时直接报错拦截** | 发布作业 `contents: write`、`actions: write`；接入 `ANDROID_KEYSTORE_*` |
| [`hotfix-release.yml`](../../../.github/workflows/hotfix-release.yml) | 手动 `workflow_dispatch` | 校验输入 Tag 符合 SemVer 2.0.0，依次跑通 `build_interface_json.py --check`、`check_arch_gates.py`、`check_pipeline_graph.py`、`check_i18n_strings.py`；使用 Ed25519 私钥签名打包配置热更包（`petitmeow-hotfix-*.zip`）及可选按组/全量 ONNX 模型热更包（`fishing` / `woodcutting` / `explore` / `ocr` / `all`，生成 `petitmeow-models-manifest-*.json` 与 `petitmeow-model-pack-*.zip`），发布或覆盖更新 GitHub Release `PetitMeow Hotfix <tag>` | `contents: write`；读取 `vars.PETIT_HOTFIX_ED25519_PUBLIC_KEYS` / `KEY_ID` 与 `secrets.PETIT_HOTFIX_ED25519_PRIVATE_KEY` |
| [`sync-contributors.yml`](../../../.github/workflows/sync-contributors.yml) | 每日 UTC 19:30（北京时间 03:30）/ `push(main)`（含 `paths-ignore`）/ `workflow_dispatch` | 执行 `test_sync_contributors.py` 与 `sync_contributors.py`，合并本仓与上游源版贡献者（过滤机器人、0-diff 幂等、无 BOM 校验），发生变更时以 `[skip ci]` 提交 `app/src/main/assets/contributors.json`、`CONTRIBUTORS.md`、`README.md` 与 `README.en.md`（靠 `paths-ignore` + 非 bot 触发判断 + `[skip ci]` 三重防死循环） | `contents: write`（默认 `GITHUB_TOKEN`） |
| [`mirrorchyan_release.yml`](../../../.github/workflows/mirrorchyan_release.yml) | 由 `ci.yml` / `release.yml` 发版后自动派发 | 仅限官方仓（`github.repository_owner == 'huanxin886'`）执行：按 4 路矩阵将 `PetitMeow-*-arm64-v8a.apk`（`android/arm64`）、`PetitMeow-*-x86_64.apk`（`android/amd64`）、`PetitMeow-*-universal.apk`（`android/''`）及完整资源包 `petitmeow-resource-v!(*-lite).zip` 投递至 [Mirror酱](https://mirrorchyan.com/zh/projects?rid=PetitMeow)（RID：`PetitMeow`） | `MirrorChyanUploadToken` Secret |
| [`mirrorchyan_release_note.yml`](../../../.github/workflows/mirrorchyan_release_note.yml) | 由发版工作流派发，或监听 `release: [edited]` | 仅限官方仓执行：将对应版本的 GitHub Release Notes 同步至 Mirror酱（RID：`PetitMeow`） | `MirrorChyanUploadToken` Secret |

### 发版操作与产物命名规范

需要发布新正式版（如 `0.4.14`）或预发布版（如 `0.4.14-beta.1`、`0.4.14-rc.1`）时，同步修改 `resource/manifest.json` 与 `resource/interface.json` 顶层的 `"version"` 字段并合并至 `main`（先在本地跑过 `python scripts/check_arch_gates.py` 确认双文件版本一致），`ci.yml` 会自动生成以下标准资产：

- **Git Tag 与标题**：`v<version>` / `PetitMeow v<version>`（`versionCode = 560 + commitCount`，基线偏移 `VERSION_CODE_OFFSET = 560` 在 `GitVersion.kt`、`ci_preview_version.py` 与 `_build-and-check.yml` 三处保持一致）
- **三架构 APK**：`PetitMeow-<version>-arm64-v8a.apk`、`PetitMeow-<version>-x86_64.apk`、`PetitMeow-<version>-universal.apk`（无前导 `v`，与应用内 `GitHubUpdate.kt` / `UpdateVersion.kt` 按通道与已装 ABI 自动匹配）
- **离线资源与模型扩展包**：`petitmeow-resource-v<version>.zip`（标准 INT8 版）、`petitmeow-resource-v<version>-lite.zip`（无模型轻量版）、`PetitMeow-models-fp32-v<version>.zip`（高精度视觉模型扩展包）
- **校验清单**：单文件 `.sha256` 与汇总 `SHA256SUMS.txt`

公开仓库若连续 60 天无提交，GitHub 会自动暂停 `sync-contributors.yml` 的定时 `schedule` 触发，在仓库 Actions 页点击 **Enable workflow** 即可恢复。

## 3. PR 人工审批门禁（两层防绕过配置）

官方仓 `huanxin886/PetitMeow` 已开启两层 PR 保护，确保包括外部 Fork 与历史贡献者在内的所有 PR 均须经维护者审查批准后才分配 Runner。Fork 自建仓库时可按以下 `gh` CLI 命令复现（公开仓库免费可用）：

1. **创建受保护环境 `pr-approval` 并绑定审批人**（网页路径：`Settings → Environments → New environment: pr-approval → Required reviewers`）：

```bash
USER_ID=$(gh api user --jq .id)
gh api -X PUT repos/<owner>/<repo>/environments/pr-approval --input - <<EOF
{
  "reviewers": [{"type": "User", "id": ${USER_ID}}]
}
EOF
```

2. **收紧外部协作者 Fork PR 审批策略**，防止恶意 PR 在分支内删掉 `pr-check.yml` 的 `environment: pr-approval` 字段绕过环境锁（网页路径：`Settings → Actions → General → Fork pull request workflows from outside collaborators → Require approval for all outside collaborators`）：

```bash
gh api -X PUT repos/<owner>/<repo>/actions/permissions/fork-pr-contributor-approval \
  -f approval_policy=all_external_contributors
```

## 4. APK 持久化签名与 Ed25519 热更密钥

### 官方 APK 签名公钥指纹（供真伪核验）

官方仓 `ci.yml` 与 `release.yml` 共用同一张持久化 RSA-4096 签名证书，预发布版与正式版可直接覆盖升级：

| 字段 | 值 |
| :--- | :--- |
| 证书主体（DN） | `CN=PetitMeow, OU=Release, O=PetitMeow Open Source, C=CN` |
| 算法与有效期 | `RSA-4096`（`SHA256withRSA`），`2026-12-07` 至 `2054-04-24`（UTC，10,000 天） |
| 证书 SHA-256 | `38:87:D9:63:02:D8:7B:F1:8D:48:71:39:CD:4B:4B:33:7B:51:86:01:41:D1:31:B1:65:AB:8F:AD:14:5D:46:67` |
| 证书 SHA-256（紧凑） | `3887d96302d87bf18d487139cd4b4b337b51860141d131b165ab8fad145d4667` |
| 证书 SHA-1 | `32:9B:2A:B7:29:CF:5E:DD:EC:A7:41:E2:A7:D9:5C:8A:CA:AF:D7:03` |

下载任意官方 APK 后，可执行 Android SDK 自带的 `apksigner` 核验签名摘要：

```bash
apksigner verify --print-certs PetitMeow-<version>-arm64-v8a.apk
```

确认输出中的 `Signer #1 certificate SHA-256 digest` 等于 `3887d96302d87bf18d487139cd4b4b337b51860141d131b165ab8fad145d4667`。

### 自建仓库 Actions Secrets 与 Variables 清单

切勿将 `.jks` 私钥或 Ed25519 私钥提交至 Git。Fork 自建发版流水线时，在 `Settings → Secrets and variables → Actions` 按需配置：

| 类型 | 名称 | 用途与缺省行为 |
| :--- | :--- | :--- |
| Secret | `ANDROID_KEYSTORE_BASE64` | 签名 `.jks`（推荐 `PKCS12`）的单行无换行 Base64 文本；未配置时 `ci.yml` 预发布/试构建回退为 `keytool` 临时测试证书，**正式版直接报错阻断** |
| Secret | `ANDROID_KEYSTORE_PASSWORD` | Keystore 密码 |
| Secret | `ANDROID_KEY_ALIAS` | 密钥别名（例如 `petitmeow-release`） |
| Secret | `ANDROID_KEY_PASSWORD` | 密钥密码 |
| Secret | `PETIT_HOTFIX_ED25519_PRIVATE_KEY` | `hotfix-release.yml` 签发配置与模型热更清单所用的 Ed25519 私钥；若已设公钥变量但缺私钥，工作流拒绝发包 |
| Variable | `PETIT_HOTFIX_ED25519_PUBLIC_KEYS` / `PETIT_HOTFIX_ED25519_KEY_ID` | 客户端验签公钥列表与当前密钥 ID（默认 `v1`） |
| Secret | `MirrorChyanUploadToken` | 官方仓专用（`repository_owner == 'huanxin886'`），Fork 仓库自动跳过 `mirrorchyan_*` 工作流 |

## 5. Mirror酱自动同步边界

- **同步范围**：GitHub Releases 始终提供永久免费直下；官方仓每次发布新版本后，自动将 `arm64-v8a`、`x86_64`、`universal` 三套 APK、完整资源包及更新说明同步至 [Mirror酱（RID：`PetitMeow`）](https://mirrorchyan.com/zh/projects?rid=PetitMeow)，供国内网络环境在网页端或应用内「设置 → 更新检查」填入 CDK 高速拉取 APK 本体更新。
- **更新弹窗解析契约**：`ci.yml` 与 `release.yml` 生成的 Release Notes 均包含 `<!-- downloads:start --> ... <!-- downloads:end -->` 与 `<!-- petitmeow-commit: <sha> -->` 标记，客户端应用内更新弹窗会自动剥离下载表格区域，仅渲染干净的版本改动正文。
