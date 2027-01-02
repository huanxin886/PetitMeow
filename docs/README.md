# PetitMeow 文档导航 / Documentation Index

[简体中文首页](../README.md) · [English Home](../README.en.md) · [构建指南](../BUILDING.md) / [Build Guide](../BUILDING.en.md) · [更新日志](../CHANGELOG.md) / [Changelog](../CHANGELOG.en.md) · [贡献者名单](../CONTRIBUTORS.md) · [第三方许可](../THIRD_PARTY_NOTICES.md)

仓库文档按语言拆分为简体中文（`docs/zh/`）与英文（`docs/en/`）两套镜像目录，每套目录下分设玩家手册（`user/`）与开发参考（`dev/`）。

Repository documentation is split into mirrored Simplified Chinese (`docs/zh/`) and English (`docs/en/`) trees, each divided into player guides (`user/`) and engineering references (`dev/`).

## 玩家手册 / User Guides

| 文档 / Guide | 简体中文 | English | 适用场景 / Scope |
| :--- | :--- | :--- | :--- |
| 用户手册 / User Manual | [zh/user/manual.md](zh/user/manual.md) | [en/user/manual.md](en/user/manual.md) | 首次安装、8 套一键预设、8 大分组 63 项任务参数、工作台与日常排障 / First run, 8 presets, 63 tasks across 8 groups, workbenches, and troubleshooting |
| 后端与虚拟屏配置 / Control Backends | [zh/user/setup-backends.md](zh/user/setup-backends.md) | [en/user/setup-backends.md](en/user/setup-backends.md) | Shizuku 无线调试、Root、无障碍 + MediaProjection 权限配置与后台保活 / Shizuku wireless debugging, Root, Accessibility fallback, and OEM background keep-alive |
| 实机校准指南 / Live Calibration | [zh/user/calibration-guide.md](zh/user/calibration-guide.md) | [en/user/calibration-guide.md](en/user/calibration-guide.md) | 51 个校准槽位（18 点位 + 33 ROI）、单帧四角自动校准与 `overrides/` 升级保留 / 51 calibration slots (18 points + 33 ROIs), 1-frame 4-corner auto-calibration, and `overrides/` persistence |
| 本地 MCP 与 AI 助手 / Local MCP & BYOK AI | [zh/user/mcp-guide.md](zh/user/mcp-guide.md) | [en/user/mcp-guide.md](en/user/mcp-guide.md) | 本地 Streamable HTTP MCP（68 工具 + 6 资源）、PC `stdio` 代理与内置 BYOK AI / Local Streamable HTTP MCP (68 tools + 6 resources), PC `stdio` proxy, and on-device BYOK AI |
| 远程机器人与通知 / Bots & Notifications | [zh/user/qqbot-guide.md](zh/user/qqbot-guide.md) | [en/user/qqbot-guide.md](en/user/qqbot-guide.md) | QQ Bot v2、Telegram、Discord、KOOK、微信 ClawBot 双向指令与 14 类推送通知 / Two-way control across 5 bots and 14 notification channels |

## 开发参考与发版记录 / Developer Reference & Releases

| 文档 / Document | 简体中文 | English | 核心内容 / Scope |
| :--- | :--- | :--- | :--- |
| 源码构建指南 / Build Guide | [../BUILDING.md](../BUILDING.md) | [../BUILDING.en.md](../BUILDING.en.md) | 环境安装、MaaFramework `v6.0.0` 拉取、C++20 Agent 交叉编译、APK 打包、CI 门禁复现与构建排错 / Toolchain setup, MaaFramework `v6.0.0`, C++20 Agent cross-build, APK packaging, local gates, and troubleshooting |
| 系统架构导览 / System Architecture | [zh/dev/architecture.md](zh/dev/architecture.md) | [en/dev/architecture.md](en/dev/architecture.md) | Kotlin 外壳、进程内零 TCP C++20 四层 Agent、PI V2 模块化配置源、87 项跨端错误码、MCP/AI 与自建遥测边界 / Kotlin shell, 4-layer in-process C++20 Agent, modular PI V2 config, 87 error codes, MCP/AI, and self-hosted telemetry |
| CI/CD 与签名规范 / CI/CD & Signing | [zh/dev/ci-workflows.md](zh/dev/ci-workflows.md) | [en/dev/ci-workflows.md](en/dev/ci-workflows.md) | 9 个 GitHub Actions 工作流触发链路、PR 审批门禁、Release RSA-4096 签名与 Ed25519 热更新发布 / All 9 GitHub Actions workflows, PR approval gate, RSA-4096 APK signing, and Ed25519 hotfix releases |
| 移动端资产与寻路索引 / Mobile Assets & Navigation | [zh/dev/mobile-asset-and-nav-index.md](zh/dev/mobile-asset-and-nav-index.md) | [en/dev/mobile-asset-and-nav-index.md](en/dev/mobile-asset-and-nav-index.md) | 90 张 720P 模板与 52 文件 1080P 覆写层、`agent/src/` 真实调用点、游戏手机 18-App + 5-Dock 坐标与地图寻路对比 / 90 720P templates, 52-file 1080P layer, C++ call sites, in-game phone coordinates, and navigation architecture |
| 版本更新日志 / Changelog | [../CHANGELOG.md](../CHANGELOG.md) | [../CHANGELOG.en.md](../CHANGELOG.en.md) | 按 Git Tag 记录的历次正式版与预览版变更明细 / Per-tag release history across stable and preview versions |

## 工程事实源速查 / Source-of-Truth Files

排查参数、模型校验值或错误码时，直接核对以下仓内代码真源：

- **任务、预设与选项声明**：[`config/interface_src/`](../config/interface_src/)（经 `python scripts/build_interface_json.py` 编译生成 [`resource/interface.json`](../resource/interface.json)）
- **版本、19 项模型/OCR 哈希、6 项数据表与 MCP 计数**：[`resource/manifest.json`](../resource/manifest.json) 与三副本同步的 [`THIRD_PARTY_NOTICES.md`](../THIRD_PARTY_NOTICES.md)
- **87 项统一错误码与 C++ 25 项跨端枚举**：[`core/src/main/kotlin/io/github/huanxin886/petitmeow/core/logging/ObservabilitySchema.kt`](../core/src/main/kotlin/io/github/huanxin886/petitmeow/core/logging/ObservabilitySchema.kt)、[`CrossEndErrorCodes.kt`](../core/src/main/kotlin/io/github/huanxin886/petitmeow/core/logging/CrossEndErrorCodes.kt) 与 [`agent/include/petit/common/runtime/error.hpp`](../agent/include/petit/common/runtime/error.hpp)
- **51 个默认校准锚点与 ROI**：[`agent/src/common/runtime/coord_mapper.cpp`](../agent/src/common/runtime/coord_mapper.cpp) 与 [`resource/resource/presets/default_anchors.json`](../resource/resource/presets/default_anchors.json)

## 目录结构 / Directory Layout

```text
docs/
├── README.md                              # 双语文档总导航 / Bilingual index
├── zh/
│   ├── user/                              # 简体中文玩家手册（5 篇）
│   └── dev/                               # 简体中文开发参考（3 篇）
├── en/
│   ├── user/                              # English user guides (5 files)
│   └── dev/                               # English developer references (3 files)
└── arch/                                  # 历史基准、模型训练手册与内部审计归档（不对外发布至官网）
```
