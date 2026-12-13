# 贡献指南

欢迎参与 PetitMeow 的开发与维护。

## 写在前面

PetitMeow 是面向《星布谷地》Android 端的开源自动化工具，坚持 **纯视觉识别 + 外部模拟触控**、**默认零静默联网**、**零内存/封包修改** 的底线。

我们提倡轻快、务实的开源协作方式：优先解决你自己或玩家真正遇到的痛点，不必为了追求功能数量而堆叠难以维护的代码。开源本应轻松自在，把精力放在真正有用且验证充分的改动上，胜过追求表面指标。

## 快速起步

- **环境要求**：JDK 17、Android SDK（`compileSdk 37`）、Android NDK 29+（满足 Android 15+ 16KB 页对齐要求）、Python 3.12+；Windows 下执行 `.ps1` 脚本请统一使用 **PowerShell 7（`pwsh -NoProfile`）**，勿使用旧版 Windows PowerShell 5.1。
- **源码构建**：完整环境配置与 NDK 交叉编译步骤见根目录 [BUILDING.md](../BUILDING.md)；模块分层与数据流见 [架构说明](../docs/zh/dev/architecture.md)。
- **资源与校准**：视觉模板、任务清单与锚点均位于 `resource/`，修改后请务必用校验脚本核对清单与模型 SHA-256。

## Pull Request 规范

1. **目标分支**：所有 PR 均面向 `main` 分支，提交前请先同步最新 `main` 以减少合并冲突。
2. **本地完整测试（强制要求）**：
   - 本仓库的 GitHub Actions CI 默认**只负责发布前轻量防坏包校验、构建与发布产物**，**默认不运行单元测试**。
   - **PR 合入前，你必须在本地完整跑通本次改动对应的全部测试与基础校验**，并在 PR 描述中如实写明跑过的命令与结果；如因环境限制跳过某项，请说明原因，严禁省略或伪造结果。
3. **CI 审批门禁**：为保护仓库安全，所有 PR 触发的 `pr-check.yml` 均需维护者在 `pr-approval` 环境人工批准后才会运行试构建，且 PR 工作流不接触任何正式签名密钥。
4. **最小改动原则**：一次 PR 聚焦一个清晰目标，不顺手格式化或重构无关文件；合入前请整理并清理无意义的零散提交。

## 常用本地测试与校验命令

| 检查项 | 本地命令 | 适用改动范围 |
| :--- | :--- | :--- |
| 双语文案与中文白名单 | `python scripts/check_i18n_strings.py` | 修改 `app/` UI 或字符串资源 |
| Workflow Bash 语法 | `python scripts/check_workflow_shell.py` | 修改 `.github/workflows/*.yml` |
| 资源包与模型完整性 | `pwsh -NoProfile -File scripts/build-resource-pack.ps1 -VerifyOnly` | 修改 `resource/` 或许可文件 |
| 精简资源包校验 | `pwsh -NoProfile -File scripts/build-resource-pack.ps1 -NoModels -VerifyOnly` | 修改 `resource/` 或许可文件 |
| Python 辅助脚本单测 | `python -m unittest scripts/test_ci_preview_version.py scripts/mcp/test_petitmeow_mcp_proxy.py scripts/test_vision_benchmark.py scripts/test_m5_ml_scripts.py` | 修改 `scripts/` |
| C++20 Agent 宿主机单测 | `pwsh -NoProfile -File scripts/build-agent.ps1 -HostOnly` | 修改 `agent/` 或视觉核心逻辑 |
| Android JVM 单元测试 | `./gradlew :app:testDebugUnitTest` | 修改 `app/` / `core/` / `capability/` 等模块 |
| Release 试构建与 R8 校验 | `./gradlew :app:assembleRelease :app:verifyReleaseR8Keeps` | 涉及打包、混淆或依赖变更 |

> 提示：仅修改某一项测试时，可在本地先跑针对性用例提速，最终提交 PR 前请补跑上表对应范围的完整检查。

## 提交规范

1. **格式**：采用 **Conventional Commits 单行简短英文**，格式为 `<type>(<scope>): <summary>`，尽量控制在 50 字符以内，不要在提交标题里使用中文。
   - 常用类型：`feat`、`fix`、`perf`、`refactor`、`docs`、`test`、`ci`、`chore`。
   - 示例：
     - `fix(fishing): handle bite timeout on low fps`
     - `ci(workflows): default to build-only fast release`
     - `docs(manual): clarify virtual display setup`
2. **原子性**：一次提交只做一件事，便于代码审查与定位回归。
3. **提交签名**：推荐为每次提交附加有效的 GPG 或 SSH 签名（`git commit -S`）；`main` 分支要求合入提交带有有效签名。配置方法见 [GitHub 提交签名验证文档](https://docs.github.com/zh/authentication/managing-commit-signature-verification)。
4. **独立定位**：提交说明、代码注释与文档请保持 PetitMeow 独立开源定位，不提及无关外部客户端名称。

## 编码风格与安全底线

- **编码与换行**：全仓文本文件统一使用 **UTF-8 无 BOM**，遵循根目录 `.editorconfig` 与 `.gitattributes` 约定（推荐 LF 换行，Kotlin/Java/C++ 4 空格缩进，YAML/JSON/Markdown 2 空格缩进）。
- **代码整洁**：标识符禁止使用中文或拼音；弃用代码请直接删除而不是大段注释保留（历史记录可在 `git log` 查阅）。
- **双语同步**：`app/` 新增面向用户的界面文案需同步维护 `values/` 与 `values-en/`，不留未登记硬编码中文；面向用户的文档改动尽量同步中英版本。
- **隐私与密钥**：严禁提交任何密钥、令牌、API Key、个人绝对路径或未遮黑右下角 UID 的游戏截图。
- **许可与声明**：本项目采用 `AGPL-3.0-only` 许可；如新增或更换模型及第三方依赖，请同步更新 `resource/manifest.json` 校验和与三副本 `THIRD_PARTY_NOTICES.md`。

## 反馈与交流

- 遇到使用问题或有功能想法，请前往仓库 [Issues](https://github.com/huanxin886/PetitMeow/issues) 选择对应模板提交。
- 如提交异形屏校准样本、文档勘误或讨论开发方案，请使用 **「开发与机型适配交流 / Dev & Calibration」** 模板。
