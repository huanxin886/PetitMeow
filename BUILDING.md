# Android（arm64-v8a / x86_64）源码构建指南

**简体中文** · [English](BUILDING.en.md)

[返回首页](README.md) · [用户手册](docs/zh/user/manual.md) · [更新日志](CHANGELOG.md) · [架构文档](docs/zh/dev/architecture.md)

星布喵（PetitMeow）支持在 Windows、Linux 与 macOS 上交叉编译 Android `arm64-v8a`（真机）与 `x86_64`（模拟器）安装包。除非另有注明，下方命令均在仓库根目录执行。

## 1. 环境前置与版本基线

| 工具 | 版本要求 | 用途与硬约束 |
| :--- | :--- | :--- |
| 操作系统 | Windows 10/11 x64、Linux x64、macOS | GitHub Actions 运行于 `ubuntu-latest` |
| JDK | **JDK 17**（推荐 Eclipse Temurin 17） | Gradle Wrapper 固定为 **Gradle 9.4.1**，配 **AGP 9.2.1** 与 **Kotlin 2.3.21** |
| Android SDK | `platforms;android-37.0`、`build-tools;36.1.0`、`cmake;3.22.1` | `compileSdk = 37`、`targetSdk = 36`、`minSdk = 28`（Android 9+，仅支持 64 位） |
| Android NDK | **`29.0.13599879`**（NDK 29，LLVM 20） | **严禁使用 NDK 27**（详见下方警告） |
| PowerShell | **PowerShell 7+（`pwsh`）** | 运行 `scripts/*.ps1`；**Windows 下严禁调用 `powershell.exe` 5.1** |
| Python | **Python 3.12+** | 拉取 MaaFramework 预编译库、编译 `interface.json`、运行静态门禁与单测 |
| CMake + Ninja | **CMake 3.22+** + **Ninja**（可选装 `ccache` 自动提速） | 交叉编译 C++20 Agent；跑宿主机 `ctest` 另需本地 C++20 编译器与 `zlib`（Linux：`g++` + `zlib1g-dev`；Windows：WinLibs MinGW64） |

> [!CAUTION]
> **必须使用 Android NDK 29（禁止 NDK 27）**：NDK 27（LLVM 18）自带的 `llvm-strip` 会破坏 `libopencv_world4.so` 的 ELF `PT_LOAD` 16KB（`0x4000`）页对齐，导致 Android 15/16+ 16KB 页设备加载失败并触发 `build-agent.ps1` 校验报错。请在环境变量设置 `BUILD_NDK_VERSION=29.0.13599879`，或在 `local.properties` 写入 `build.ndkVersion=29.0.13599879`。

> [!WARNING]
> **Windows 下严禁使用 PowerShell 5.1（`powershell.exe`）**：PowerShell 5.1 按系统 ANSI 代码页解析无 BOM UTF-8 脚本，会造成中文乱码与解析报错。仓库脚本头部均声明 `#Requires -Version 7.0`，请一律执行 `pwsh -NoProfile -File ...`。

使用 `sdkmanager` 一次性装齐 Android SDK 与 NDK 组件：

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

## 2. 从零构建可安装 APK（四步）

### 第一步：拉取并展开 MaaFramework `v6.0.0` 预编译库

```powershell
# 默认同时拉取并展开 arm64-v8a 与 x86_64 两套预编译库
python scripts/setup_maa_framework.py --tag v6.0.0

# 仅真机单架构快速开发时，可只拉取 arm64-v8a；离线重铺可加 --skip-download
python scripts/setup_maa_framework.py --tag v6.0.0 --abi arm64-v8a
```

该脚本会从 `MaaXYZ/MaaFramework` 下载 `MAA-android-<arch>-v6.0.0.zip` 缓存至 `.maa-cache/`，校验长度、Release SHA-256 摘要与 ZIP CRC32，剔除 `libc++_shared.so` 及 6 个移动端不用的外围库（保留 `libMaaFramework.so`、`libMaaUtils.so`、`libMaaControlUnit.so`、`libncnn.so`、`libMaaAndroidNativeControlUnit.so` 等必需库），原子切换至 `app/src/main/jniLibs/<abi>/` 并写入 `.maafwversion`。

### 第二步：编译 C++20 Native Agent（`libpetit_agent_inproc.so` + `libpetit_agent.so`）

```powershell
# 推荐：仅交叉编译 Android 双架构 Release Agent（跳过宿主机单测，首次构包最快）
pwsh -NoProfile -File scripts/build-agent.ps1 -AndroidOnly

# 仅编译真机 arm64-v8a（搭配 -Pbuild.debugAbi=arm64-v8a 本地快速装机）
pwsh -NoProfile -File scripts/build-agent.ps1 -AndroidOnly -Abi arm64-v8a

# 同时执行宿主机 C++20 单测（ctest）与 Android 双架构交叉编译
pwsh -NoProfile -File scripts/build-agent.ps1

# 清理重编并显式指定 NDK 29 路径
pwsh -NoProfile -File scripts/build-agent.ps1 -AndroidOnly -Clean -NdkDir "$env:ANDROID_HOME/ndk/29.0.13599879"
```

关键行为与参数：

- **双产物输出**：每个目标 ABI 都会在 `agent-dist/<abi>/jniLibs/` 生成进程内零 TCP 动态库 `libpetit_agent_inproc.so`（导出 12 个 C 接口，强制校验零 `libMaaFramework.so` / `libMaaAgentServer.so` 静态 `NEEDED` 依赖）与独立子进程/探针可执行库 `libpetit_agent.so`。
- **16KB 页对齐与变体隔离**：脚本会调用 NDK `llvm-readelf` 校验全部 `LOAD` 段满足 `0x4000` 对齐，并在 `agent-dist/.variant-manifest.json` 记录当前活动槽位（`release` 或 `debug`）与 SHA-256，防止 Debug（`-DebugPackage` / `-BuildType Debug`）与 Release 原生库混包。
- **ABI 对齐要求**：`-Abi` 默认值为 `all`（同时产出 `arm64-v8a` 与 `x86_64`）。若打 `universal` 包或 `x86_64` 模拟器包，`agent-dist` 必须包含对应 ABI，否则运行时 `prepare()` 会直接报错退出。

### 第三步：写入 `local.properties` 并用 Gradle 打包 APK

在仓库根目录创建或确认 `local.properties`（未填 `pi.profile` 时，`build-logic` 默认读取根目录 [petitmeow.pi-profile.yaml](petitmeow.pi-profile.yaml)）：

```properties
sdk.dir=C:\\Android\\Sdk
pi.profile=petitmeow.pi-profile.yaml
build.debugAbi=arm64-v8a
build.releaseAbi=arm64-v8a
build.ndkVersion=29.0.13599879
```

**编译 Debug APK（日常真机/模拟器调试）**：

```powershell
# Windows (pwsh): 真机 arm64-v8a
$env:BUILD_NDK_VERSION = '29.0.13599879'
.\gradlew.bat :app:assembleDebug -Pbuild.debugAbi=arm64-v8a

# PC 64 位模拟器（MuMu / 雷电 / BlueStacks 等 x86_64 实例）
.\gradlew.bat :app:assembleDebug -Pbuild.debugAbi=x86_64

# 不内嵌 ONNX 模型的轻量 Debug APK（后续可通过 SAF 热导入完整资源包）
.\gradlew.bat :app:assembleDebug -Pbuild.debugAbi=arm64-v8a -PbundleModels=false
```

```bash
# Linux / macOS
export BUILD_NDK_VERSION='29.0.13599879'
./gradlew :app:assembleDebug -Pbuild.debugAbi=arm64-v8a
```

**编译 Release APK 与 R8 保留类校验**：

未配置签名密钥时本地会生成未签名 Release APK，不会中断构建；若同时配置环境变量与 `local.properties`，签名凭据以环境变量优先：

```powershell
$env:BUILD_NDK_VERSION = '29.0.13599879'
$env:KEYSTORE_PATH = '<path-to-release.jks>'
$env:KEYSTORE_PASSWORD = '<keystore-password>'
$env:KEY_ALIAS = '<key-alias>'
$env:KEY_PASSWORD = '<key-password>'

# 单架构 Release 包（传 -Pbuild.releaseAbi=all 可编双架构 universal 包）
.\gradlew.bat :app:assembleRelease :app:verifyReleaseR8Keeps -Pbuild.releaseAbi=arm64-v8a
```

Gradle 构建说明：

- `gradle.properties` 已默认开启 `org.gradle.parallel=true`、`org.gradle.caching=true` 与 **`org.gradle.configuration-cache=true`**（`BuildProfile`、`BuildSettings` 与 CMake 输入均已接入 Gradle `Provider` API），并分配 `-Xmx4096m -XX:MaxMetaspaceSize=1g -Dfile.encoding=UTF-8`。Windows 多工作树并发编译时建议追加 `--max-workers=2` 控制内存峰值。
- 仓库严禁使用 AGP `splits.abi`（会破坏 `BuildConfig.MAFW_PACKAGE_ABI`，由 `scripts/check_arch_gates.py` 拦截），统一通过 `-Pbuild.debugAbi` / `-Pbuild.releaseAbi`（`arm64-v8a`、`x86_64` 或 `all`）控制进包 ABI。
- 采集 Compose Perfetto 性能追踪时，可按需追加 `-PenableComposeTracing=true`。

### 第四步（按需）：编译模块化 `interface.json` 与独立离线资源包

**修改任务、分组、预设或选项时**：严禁直接手改 `resource/interface.json`。所有 PI V2 配置源均拆分在 `config/interface_src/`（`meta.json`、`presets.json`、`tasks/*.json`、`options/*.json`），修改后执行：

```powershell
# 由 config/interface_src/ 确定性生成 resource/interface.json（63 任务 / 8 组 / 8 预设 / 436 选项）
python scripts/build_interface_json.py

# 校验磁盘 resource/interface.json 与源码零漂移（CI 强门禁）
python scripts/build_interface_json.py --check
```

**打包独立离线资源包或热更新包**（输出至 `dist/`，版本号自动取自 `resource/manifest.json`）：

```powershell
# 标准主力包（含 PP-OCRv6 small 与 8 份主力静态 INT8 视觉模型）
pwsh -NoProfile -File scripts/build-resource-pack.ps1

# 精简无模型包（排除 *.onnx，保留 keys.txt、Pipeline 与全部模板锚点 -> *-lite.zip）
pwsh -NoProfile -File scripts/build-resource-pack.ps1 -NoModels

# 可选高精度 FP32/FP16 视觉扩展包（内部为 overrides/model/... 结构，需手动解压合并至应用数据目录 pi/ 下）
pwsh -NoProfile -File scripts/build-resource-pack.ps1 -ModelsFp32

# 单进程一次性打包全套发布资源包（标准包 / 精简包 / 配置热更包 / 4 分组+全量模型热更包 / FP32 扩展包）
pwsh -NoProfile -File scripts/build-resource-pack.ps1 -AllReleasePacks -OutDir dist
```

`dist/`、`agent-dist/`、`agent/build-*/` 与 `.maa-cache/` 均已写入 `.gitignore`，切勿提交至 Git。

## 3. 提交前全套本地门禁（对齐 `_build-and-check.yml`）

提交 PR 或更新版本号前，按顺序跑通以下门禁即可在本地 1:1 复现 CI 检查：

```powershell
# 1. 静态门禁：三文件 i18n + plurals 1:1 对齐、架构/隐私红线、Pipeline 图谱、interface 零漂移、Workflow bash 语法
python scripts/check_i18n_strings.py
python scripts/check_arch_gates.py
python scripts/check_pipeline_graph.py
python scripts/build_interface_json.py --check
python scripts/check_workflow_shell.py

# 2. Python 工具链与代理单元测试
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

# 3. 资源包完整性、模型 SHA-256、interface.json 外链白名单、禁入 PC 键帽图与三副本许可一致性校验
pwsh -NoProfile -File scripts/build-resource-pack.ps1 -AllReleasePacks -VerifyOnly

# 4. 宿主机 C++20 单元测试（首次运行需 pip install "onnxruntime>=1.17,<2" 并执行 setup_host_ort_env.py）
python scripts/setup_host_ort_env.py
pwsh -NoProfile -File scripts/build-agent.ps1 -HostOnly

# 5. Linux / WSL 专属：宿主机 C++20 ASan + UBSan 内存安全与未定义行为门禁（PR 必跑）
# pwsh -NoProfile -File scripts/build-agent.ps1 -HostOnly -Sanitizers

# 6. Gradle 约定插件单测及 :core / :app JVM 单元测试
.\gradlew.bat -p build-logic :convention:test --max-workers=2
.\gradlew.bat :core:testDebugUnitTest :app:testDebugUnitTest -Pbuild.debugAbi=arm64-v8a --max-workers=2
```

离线视觉与预览调试工具：

- **离线视觉探针**：宿主机编译产物 `petit_probe`（或 Android 端 `libpetit_agent.so --probe`）内置 8 项离线诊断操作（`inspect_water_vision`、`inspect_coastal_ai`、`match_template_region`、`sample_region_colors`、`detect_incoming_call`、`detect_game_state`、`test_template`、`nav_detect`），无需启动游戏即可批量回归测试。
- **视觉基准与模型量化**：搭配 `scripts/vision_benchmark.py`（0 误报门禁）、`scripts/preview_quality_validator.py`（虚拟屏预览稳帧校验）与 `scripts/quantize_onnx_models.py`（静态 QDQ INT8 量化）在本地验证模型改动。

## 4. 常见构建踩坑与排错速查

| 报错或现象 | 根因 | 解决命令 / 处置方式 |
| :--- | :--- | :--- |
| `ELF 16KB 页对齐校验失败（期望末尾 0x4000）` | 误用了 NDK 27，`llvm-strip` 破坏了 `0x4000` 段对齐 | 安装 `ndk;29.0.13599879`，设置 `$env:BUILD_NDK_VERSION='29.0.13599879'` 后加 `-Clean` 重跑 `build-agent.ps1` |
| Gradle 报错 `agent-dist` 变体不匹配或缺少某 ABI 的 `.so` | `agent-dist/.variant-manifest.json` 拦截了 Debug/Release 原生库混用，或只编了单 ABI 却打 `all`/`x86_64` 包 | Release 包跑 `pwsh -NoProfile -File scripts/build-agent.ps1 -AndroidOnly -Abi all`；开启 `-DebugPackage` 调试宏时仅配 `:app:assembleDebug` |
| `build_interface_json.py --check` 退出码为 `1` | 直接修改了 `resource/interface.json`，或改完 `config/interface_src/` 未重新生成 | 将改动迁入 `config/interface_src/` 对应模块，运行 `python scripts/build_interface_json.py` |
| `THIRD_PARTY_NOTICES.md SHA-256 mismatch` 或 `manifest.json` 数据文件哈希不符 | 只改了单份许可文件，或 Windows Git 将 LF 转成了 CRLF | 保持根目录、`resource/`、`app/src/main/assets/legal/` 下 `LICENSE` 与 `THIRD_PARTY_NOTICES.md` 三副本逐字节一致；执行 `git add --renormalize .` 恢复 `.gitattributes` 锁定的 LF |
| 模拟器安装报 `INSTALL_FAILED_NO_MATCHING_ABIS` | 把 `arm64-v8a` APK 装到了 PC `x86_64` 模拟器，或模拟器实例是 32 位 | 确认模拟器为 64 位 Android 9+ 实例（不支持 32 位 `armeabi-v7a` / `x86`），改用 `-Pbuild.debugAbi=x86_64` 或 `all` 构建 |
| 宿主机 `-HostOnly` 找不到 `g++`、`ninja` 或跳过/报错 ORT 加载 | 未配本地 C++20 工具链，或未注入 Python `onnxruntime` 动态库路径 | Windows 装 WinLibs MinGW64 + Ninja（Linux 装 `g++ ninja-build zlib1g-dev`），执行 `pip install "onnxruntime>=1.17,<2"` 与 `python scripts/setup_host_ort_env.py` |
| CI / 本地 BOM 门禁拦截：`检测到 UTF-8 BOM 文件` | 编辑器用「带 BOM 的 UTF-8」保存了源码或脚本 | 将全部已追踪文本文件改为 **UTF-8 无 BOM + LF** 保存 |

## 5. 资源清单、三副本许可与编码红线

- **模型与数据单一事实源（[`resource/manifest.json`](resource/manifest.json)）**：清单共登记 **19 项模型/OCR 资产**（3 项必需 PP-OCRv6 small + 8 对双精度视觉模型共 16 份 `.onnx`；抛竿准星 4 分类与 25 类 HUD 图标分类已转为纯 C++ 内嵌静态 INT8 权重，无磁盘 `.onnx`）、**6 项业务数据表**（`redeem_codes.json`、`harvest_catalog.json`、`cuisine_recipes.json`、`cuisine_unlocks.json`、`diagnostic_images.json`、`ingredient_tiers.json`）、`icon.png` 以及 **`mcp` 能力计数**（`68` 工具 = `20` 只读 + `24` 配置写 + `24` 虚拟屏控制，外加 `6` 项资源）。每次更新模型或数据表，必须同步更新 `resource/manifest.json` 字节数与小写 SHA-256，并在 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) 登记来源与许可。
- **LF 换行符锁定与三副本同步**：`.gitattributes` 已将 `resource/resource/model/ocr/keys.txt`、`resource/resource/data/*.json`、三份 `THIRD_PARTY_NOTICES.md`、`gradlew` 与 `*.sh` 强制锁定为 **LF**。修改 `LICENSE` 或 `THIRD_PARTY_NOTICES.md` 时，根目录、`resource/` 与 `app/src/main/assets/legal/` 三处副本必须逐字节一致（由 `check_arch_gates.py` 与 `build-resource-pack.ps1 -VerifyOnly` 双重校验）。
- **核心运行期依赖**（锁定于 [`gradle/libs.versions.toml`](gradle/libs.versions.toml)）：MaaFramework Android SDK `v6.0.0`、Compose BOM `2026.05.01`、Koin `4.2.1`、OkHttp `5.1.0`、JNA `5.18.1`、Shizuku `13.1.5`、`libsu` `6.0.0`，以及接入自建端点 `telemetry.petitmeow.cn` 的 `sentry-android-core` `8.58.0`（`telemetryEnabled` 与 `telemetryAttachScreenshots` 双开关默认关闭，`AndroidManifest.xml` 强制 `io.sentry.auto-init="false"`）。

## 6. CI/CD 发布与模块导航

- **9 个 GitHub Actions 工作流**：仓库采用版本驱动发版（同步修改 `resource/manifest.json` 与 `resource/interface.json` 的 SemVer 2.0.0 `"version"` 推送至 `main`，或推送 `v*` Tag 触发），自动产出 `arm64-v8a`、`x86_64`、`universal` 三架构持久化签名 APK 与全套资源包，并自动同步至 GitHub Releases 与 Mirror酱（RID：`PetitMeow`）；配置与模型增量补丁通过 `hotfix-release.yml` 以 Ed25519 签名发布。完整触发链路、PR `pr-approval` 审批配置与 RSA-4096 公钥指纹见 [CI / CD 工作流说明](docs/zh/dev/ci-workflows.md)。
- **源码架构与更多参考**：
  - Gradle 模块边界、C++20 四层 Agent、87 项跨端错误码与目录结构：[系统架构导览](docs/zh/dev/architecture.md)
  - 90 张 720P 视觉模板调用点、游戏手机菜单坐标与地图寻路：[移动端资产与寻路索引](docs/zh/dev/mobile-asset-and-nav-index.md)
  - 本地 MCP Server（68 工具 + 6 资源）与实机 51 槽位校准：[MCP 服务指南](docs/zh/user/mcp-guide.md) · [实机校准指南](docs/zh/user/calibration-guide.md)

本项目源码采用 **[AGPL-3.0-only](LICENSE)** 开源许可；第三方依赖、模型与模板素材保留各自许可，详见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) 与 [licenses/](licenses/)。
