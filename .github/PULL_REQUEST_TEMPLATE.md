## 描述 / Description

<!-- 简述本次改动做了什么、为什么这样改，以及你在本地跑过的测试命令与结果。 -->
<!-- Briefly explain what changed, why, and the local test commands and results you ran. -->

## 关联 Issue / Related Issues

<!-- 例如：Closes #123，如无可留空 / e.g. Closes #123, or leave blank -->

## 检查列表 / Check List

<!-- 请根据实际情况勾选；CI 仅负责构包与发布，默认不跑单元测试，请先在本地跑完对应测试再提交。 -->
<!-- Check items that apply. CI only handles builds and releases (unit tests are skipped by default), so run relevant tests locally first. -->

- [ ] **（必须）** 已在本地完整跑通本次改动对应的测试与基础校验（如 `check_i18n_strings.py`、`build-resource-pack.ps1 -VerifyOnly`、C++ `ctest` / Gradle 单测），确认未破坏现有功能（CI 仅负责构包与发布，默认不跑单测）。
  **(Required)** Ran all relevant local tests and checks for this change and confirmed existing functionality is not broken (CI defaults to build-only).
- [ ] 坚守纯视觉与外部模拟触控边界，未包含密钥、令牌或未脱敏 UID；新增与修改的文本文件均为 UTF-8 无 BOM（UI 文案已同步中英双语）。
  Follows pure-vision + external-touch boundaries; no secrets, tokens, or unmasked UIDs; all modified text files are UTF-8 without BOM (with bilingual UI strings).
- [ ] 已整理清理无意义的零散提交，确认代码清晰易维护。
  Cleaned up noisy intermediate commits and kept the diff focused and maintainable.
- [ ] 提交已附 GPG/SSH 签名（推荐，合入 `main` 分支前需附有效签名）。
  Commits are signed with GPG/SSH (recommended; required before merging into `main`).
