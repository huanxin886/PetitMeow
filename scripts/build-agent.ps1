#Requires -Version 7.0
<#
.SYNOPSIS
    构建 PetitMeow 自包含 C++20 Native Agent（宿主机单测 + Android 多 ABI 交叉编译）。
.DESCRIPTION
    1) 宿主机（WinLibs MinGW64 + Ninja）编译 petit_core 与 petit_agent_tests 并执行 ctest。
    2) Android NDK（ANDROID_STL=c++_shared, 16KB 页对齐）交叉编译产出
       agent-dist/<abi>/jniLibs/libpetit_agent.so，默认 arm64-v8a 与 x86_64 各一份。
    3) 按 debug / release 构建变体隔离 CMake 构建目录与独立归档副本，并在
       agent-dist/.variant-manifest.json 记录活动槽位变体与 SHA-256，阻断 Debug/Release 混包。
    若 .maa-cache/v6.0.0-sdk 未解压但缓存里有 MAA-android-<arch>-v6.0.0.zip，
    会自动解压头文件以支持干净复现；MaaFramework 同时发布 aarch64 与 x86_64 两套产物。
.PARAMETER Abi
    目标 ABI：arm64-v8a（真机）、x86_64（模拟器）或 all（两者，默认）。
    单 ABI 只够自己验一件事；进包的 agent 必须与 APK 里的 ABI 集合对齐，否则模拟器上
    缺 libpetit_agent.so，prepare() 直接失败。
.PARAMETER VerifyVariantOnly
    仅校验 agent-dist 当前活动槽位与期望变体（debug / release）及 SHA-256 清单一致，不执行编译。
#>
[CmdletBinding()]
param(
    [switch]$HostOnly,
    [switch]$AndroidOnly,
    [switch]$Clean,
    # 跳过 ctest：用于改一个常量就想装机验证的快速迭代，推送前必须带测试跑一遍
    [switch]$SkipTests,
    # 显式禁用 ccache 编译缓存（默认自动检测并在存在时启用，未安装时自动静默跳过）
    [switch]$NoCcache,
    # 仅在打 Debug 包时开启详细调试诊断日志宏 PETIT_DEBUG_LOG（Release 打包默认关闭，零体积/零开销）
    [switch]$DebugPackage,
    # 仅在 Linux/macOS 宿主机单测启用 ASan + UBSan（自动隔离 build-host-asan 与 RelWithDebInfo，需配合 -HostOnly）
    [switch]$Sanitizers,
    [ValidateSet("Release", "RelWithDebInfo", "Debug")]
    [string]$BuildType = "Release",
    [string]$NdkDir = "",
    [int]$ApiLevel = 28,
    [string]$MaaVersion = "v6.0.0",
    # 默认 both：agent-dist 必须覆盖 APK 会打包的每个 ABI，profile 的 agent.abi 也按这两个写
    [ValidateSet("arm64-v8a", "x86_64", "all")]
    [string]$Abi = "all",
    [switch]$VerifyVariantOnly,
    [ValidateSet("", "debug", "release")]
    [string]$ExpectedVariant = "",
    # 供离线单测覆盖仓库根路径；常规调用留空使用脚本推导路径
    [string]$RepoRootOverride = ""
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

if ($HostOnly -and $AndroidOnly) {
    throw "参数冲突：不能同时指定 -HostOnly 与 -AndroidOnly。"
}
if ($Sanitizers) {
    if ($AndroidOnly) {
        throw "参数冲突：-Sanitizers 仅用于宿主机单测构建，不能与 -AndroidOnly 同时指定。"
    }
    if (-not $HostOnly) {
        throw "参数要求：-Sanitizers 仅用于宿主机单测构建，请同时指定 -HostOnly。"
    }
    if ($IsWindows) {
        throw "平台不支持：Windows MinGW-W64 未携带 libasan/libubsan 运行时，请在 Linux/WSL 或 GitHub Actions ubuntu-latest 运行 -HostOnly -Sanitizers。"
    }
}

$RepoRoot = if ([string]::IsNullOrWhiteSpace($RepoRootOverride)) {
    (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
} else {
    (Resolve-Path -LiteralPath $RepoRootOverride).Path
}
$AgentSrc = Join-Path $RepoRoot "agent"
$AgentDistDir = Join-Path $RepoRoot "agent-dist"
$VariantManifestPath = Join-Path $AgentDistDir ".variant-manifest.json"
# 独立变体归档落在 agent/build-agent-dist/<variant>/（已由 .gitignore /agent/build-*/ 忽略且不进入 APK）
$VariantArchiveRoot = Join-Path $AgentSrc "build-agent-dist"

$AllKnownAbis = @("arm64-v8a", "x86_64")
$TargetAbis = if ($Abi -eq "all") { $AllKnownAbis } else { @($Abi) }

$isDebugVariant = $DebugPackage -or ($BuildType -eq "Debug")
$debugPkgFlag = if ($isDebugVariant) { "ON" } else { "OFF" }
$AgentVariant = if ($isDebugVariant) { "debug" } else { "release" }
$ResolvedExpectedVariant = if (-not [string]::IsNullOrWhiteSpace($ExpectedVariant)) {
    $ExpectedVariant
} else {
    $AgentVariant
}

$HostBuildType = if ($Sanitizers -and -not $PSBoundParameters.ContainsKey("BuildType")) {
    "RelWithDebInfo"
} else {
    $BuildType
}
$sanitizersFlag = if ($Sanitizers) { "ON" } else { "OFF" }

# 按构建变体隔离 CMake 构建目录：Sanitizers 使用独立目录防串用，Release 沿用既有目录保留增量缓存
$HostBuildDir = if ($Sanitizers) {
    Join-Path $AgentSrc "build-host-asan"
} elseif ($AgentVariant -eq "debug") {
    Join-Path $AgentSrc "build-host-debug"
} else {
    Join-Path $AgentSrc "build-host"
}

$BuildDirOf = if ($AgentVariant -eq "debug") {
    @{
        "arm64-v8a" = "build-android-arm64-debug"
        "x86_64"    = "build-android-x86_64-debug"
    }
} else {
    @{
        "arm64-v8a" = "build-android-arm64"
        "x86_64"    = "build-android-x86_64"
    }
}

# MaaFramework release 产物名里的 arch 关键字，与 scripts/setup_maa_framework.py 的 ABI_MAP 一致
$MaaArchOf = @{
    "arm64-v8a" = "aarch64"
    "x86_64"    = "x86_64"
}

function Read-AgentVariantManifest {
    param([Parameter(Mandatory)][string]$Path)
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        return $null
    }
    try {
        return (Get-Content -LiteralPath $Path -Raw -Encoding UTF8 | ConvertFrom-Json -AsHashtable)
    } catch {
        throw "无法解析 agent-dist 变体清单（$Path）：$($_.Exception.Message)"
    }
}

function Write-AgentVariantManifest {
    param(
        [Parameter(Mandatory)][string]$Path,
        [Parameter(Mandatory)][hashtable]$Manifest
    )
    $parent = Split-Path -Parent $Path
    New-Item -ItemType Directory -Force -Path $parent | Out-Null
    $tmp = "$Path.$PID.tmp"
    $json = ($Manifest | ConvertTo-Json -Depth 6) + "`n"
    [System.IO.File]::WriteAllText($tmp, $json, (New-Object System.Text.UTF8Encoding $false))
    Move-Item -Force -LiteralPath $tmp -Destination $Path
}

function Get-AgentDistSoPath {
    param([Parameter(Mandatory)][string]$TargetAbi)
    return Join-Path $AgentDistDir $TargetAbi "jniLibs" "libpetit_agent.so"
}

function Get-AgentDistInProcSoPath {
    param([Parameter(Mandatory)][string]$TargetAbi)
    return Join-Path $AgentDistDir $TargetAbi "jniLibs" "libpetit_agent_inproc.so"
}

function Assert-AgentDistVariantMatches {
    param(
        [Parameter(Mandatory)][string]$Expected,
        [Parameter(Mandatory)][string[]]$RequiredAbis
    )
    $manifest = Read-AgentVariantManifest -Path $VariantManifestPath
    if ($null -eq $manifest) {
        throw "缺少 agent-dist 变体标记清单（$VariantManifestPath）；拒绝在变体来源不明时继续打包，请先重新运行 scripts/build-agent.ps1。"
    }
    $active = [string]$manifest["active_variant"]
    if ($active -ne $Expected) {
        throw "agent-dist 当前活动变体为 '$active'，与期望变体 '$Expected' 不一致，已阻断 Debug/Release 混包。"
    }
    $abisTable = $manifest["abis"]
    if ($null -eq $abisTable -or -not ($abisTable -is [System.Collections.IDictionary])) {
        throw "agent-dist 变体清单格式非法：缺少 abis 映射（$VariantManifestPath）。"
    }

    # 检查所有必需 ABI，以及磁盘上所有已存在活动 .so 的 ABI（防止残留另一变体 ABI 混进包）
    $abisToCheck = New-Object System.Collections.Generic.List[string]
    foreach ($a in $RequiredAbis) {
        if (-not $abisToCheck.Contains($a)) { $abisToCheck.Add($a) }
    }
    foreach ($a in $AllKnownAbis) {
        $hasCli = Test-Path -LiteralPath (Get-AgentDistSoPath -TargetAbi $a) -PathType Leaf
        $hasInProc = Test-Path -LiteralPath (Get-AgentDistInProcSoPath -TargetAbi $a) -PathType Leaf
        if (($hasCli -or $hasInProc) -and -not $abisToCheck.Contains($a)) {
            $abisToCheck.Add($a)
        }
    }

    foreach ($checkAbi in $abisToCheck) {
        $soPath = Get-AgentDistSoPath -TargetAbi $checkAbi
        $inprocSoPath = Get-AgentDistInProcSoPath -TargetAbi $checkAbi
        if (-not (Test-Path -LiteralPath $soPath -PathType Leaf)) {
            throw "agent-dist 缺少期望 ABI '$checkAbi' 的产物：$soPath"
        }
        if (-not (Test-Path -LiteralPath $inprocSoPath -PathType Leaf)) {
            throw "agent-dist 缺少期望 ABI '$checkAbi' 的进程内产物：$inprocSoPath"
        }
        if (-not $abisTable.Contains($checkAbi)) {
            throw "agent-dist/$checkAbi/jniLibs/libpetit_agent*.so 未在变体清单中登记（可能为遗留或手工替换产物），已阻断混包。"
        }
        $entry = $abisTable[$checkAbi]
        $entryVariant = [string]$entry["variant"]
        if ($entryVariant -ne $Expected) {
            throw "agent-dist/$checkAbi 变体为 '$entryVariant'，与期望 '$Expected' 冲突，已阻断跨 ABI 混包。"
        }
        $expectedSha = ([string]$entry["sha256"]).ToLowerInvariant()
        $actualSha = (Get-FileHash -Algorithm SHA256 -LiteralPath $soPath).Hash.ToLowerInvariant()
        if ([string]::IsNullOrWhiteSpace($expectedSha) -or $actualSha -ne $expectedSha) {
            throw "agent-dist/$checkAbi/jniLibs/libpetit_agent.so SHA-256 与变体清单不一致（actual=$actualSha, expected=$expectedSha），产物可能已被跨变体覆盖。"
        }
        $expectedInProcSha = ([string]$entry["inproc_sha256"]).ToLowerInvariant()
        $actualInProcSha = (Get-FileHash -Algorithm SHA256 -LiteralPath $inprocSoPath).Hash.ToLowerInvariant()
        if ([string]::IsNullOrWhiteSpace($expectedInProcSha) -or $actualInProcSha -ne $expectedInProcSha) {
            throw "agent-dist/$checkAbi/jniLibs/libpetit_agent_inproc.so SHA-256 与变体清单不一致（actual=$actualInProcSha, expected=$expectedInProcSha），产物可能已被跨变体覆盖。"
        }
    }
}

function Assert-NoCrossVariantMixBeforeBuild {
    param(
        [Parameter(Mandatory)][string]$TargetVariant,
        [Parameter(Mandatory)][string[]]$BuildAbis
    )
    # 全量重编所有已知 ABI 时会整体覆盖槽位，无需拦截旧槽位
    $untouchedAbis = @($AllKnownAbis | Where-Object { $_ -notin $BuildAbis })
    if ($untouchedAbis.Count -eq 0) {
        return
    }
    $existingManifest = Read-AgentVariantManifest -Path $VariantManifestPath
    foreach ($otherAbi in $untouchedAbis) {
        $otherSo = Get-AgentDistSoPath -TargetAbi $otherAbi
        $otherInProcSo = Get-AgentDistInProcSoPath -TargetAbi $otherAbi
        $hasOtherCli = Test-Path -LiteralPath $otherSo -PathType Leaf
        $hasOtherInProc = Test-Path -LiteralPath $otherInProcSo -PathType Leaf
        if (-not $hasOtherCli -and -not $hasOtherInProc) {
            continue
        }
        if (-not $hasOtherCli -or -not $hasOtherInProc) {
            throw "检测到 agent-dist/$otherAbi 产物不完整（libpetit_agent.so 与 libpetit_agent_inproc.so 未成对存在），禁止与本次 '$TargetVariant' 单 ABI 构建混放；请使用 -Abi all 统一重建。"
        }
        if ($null -eq $existingManifest -or -not ($existingManifest["abis"] -is [System.Collections.IDictionary]) -or -not $existingManifest["abis"].Contains($otherAbi)) {
            throw "检测到 agent-dist/$otherAbi 存在未登记变体的旧产物，禁止与本次 '$TargetVariant' 单 ABI 构建混放；请使用 -Abi all 统一切换变体。"
        }
        $otherEntry = $existingManifest["abis"][$otherAbi]
        $otherVariant = [string]$otherEntry["variant"]
        if ($otherVariant -ne $TargetVariant) {
            throw "检测到 agent-dist/$otherAbi 当前为 '$otherVariant' 变体产物，禁止与本次 '$TargetVariant' 单 ABI 构建混放；请使用 -Abi all 统一切换变体。"
        }
        $actualSha = (Get-FileHash -Algorithm SHA256 -LiteralPath $otherSo).Hash.ToLowerInvariant()
        if ($actualSha -ne ([string]$otherEntry["sha256"]).ToLowerInvariant()) {
            throw "检测到 agent-dist/$otherAbi libpetit_agent.so SHA-256 已漂移，禁止与本次 '$TargetVariant' 单 ABI 构建混放；请使用 -Abi all 统一重建。"
        }
        $actualInProcSha = (Get-FileHash -Algorithm SHA256 -LiteralPath $otherInProcSo).Hash.ToLowerInvariant()
        $expectedInProcSha = ([string]$otherEntry["inproc_sha256"]).ToLowerInvariant()
        if ([string]::IsNullOrWhiteSpace($expectedInProcSha) -or $actualInProcSha -ne $expectedInProcSha) {
            throw "检测到 agent-dist/$otherAbi libpetit_agent_inproc.so SHA-256 已漂移，禁止与本次 '$TargetVariant' 单 ABI 构建混放；请使用 -Abi all 统一重建。"
        }
    }
}

if ($VerifyVariantOnly) {
    Assert-AgentDistVariantMatches -Expected $ResolvedExpectedVariant -RequiredAbis $TargetAbis
    Write-Host "[petit-agent] 变体校验通过：active_variant=$ResolvedExpectedVariant, abis=$($TargetAbis -join ',')"
    exit 0
}

function Assert-Tool([string]$Name) {
    $cmd = Get-Command $Name -ErrorAction SilentlyContinue
    if (-not $cmd) {
        throw "未在 PATH 中找到所需工具：$Name"
    }
    return $cmd.Source
}

function Resolve-NdkPath([string]$Explicit) {
    if ($Explicit -and (Test-Path (Join-Path $Explicit "build" "cmake" "android.toolchain.cmake"))) {
        return (Resolve-Path $Explicit).Path
    }
    $sdkRoot = if ($env:ANDROID_HOME) { $env:ANDROID_HOME }
               elseif ($env:ANDROID_SDK_ROOT) { $env:ANDROID_SDK_ROOT }
               elseif ($IsWindows) { Join-Path $env:LOCALAPPDATA "Android" "Sdk" }
               else { Join-Path $HOME "Android" "Sdk" }
    # 优先使用 NDK 29+ (LLVM 20)：NDK 27 (LLVM 18) 的 llvm-strip 会破坏 patchelf 过的 libopencv_world4.so PT_LOAD 对齐
    $preferred = @(
        (Join-Path $sdkRoot "ndk" "29.0.13599879"),
        (Join-Path $sdkRoot "ndk" "29.0.13113456"),
        (Join-Path $sdkRoot "ndk" "27.0.12077973")
    )
    foreach ($p in $preferred) {
        if (Test-Path (Join-Path $p "build" "cmake" "android.toolchain.cmake")) {
            return $p
        }
    }
    $ndkParent = Join-Path $sdkRoot "ndk"
    if (Test-Path $ndkParent) {
        $found = Get-ChildItem $ndkParent -Directory | Sort-Object Name -Descending | Where-Object {
            Test-Path (Join-Path $_.FullName "build" "cmake" "android.toolchain.cmake")
        } | Select-Object -First 1
        if ($found) {
            return $found.FullName
        }
    }
    throw "未找到 Android NDK（请设置 ANDROID_HOME 或传入 -NdkDir）。"
}

function Ensure-MaaSdk([string]$Root, [string]$Version, [string]$TargetAbi) {
    $cacheDir = Join-Path $Root ".maa-cache"
    $sdkDir = Join-Path $cacheDir "$Version-sdk"
    $incDir = Join-Path $sdkDir "include"
    $headerCheck = Join-Path $incDir "MaaAgentServer" "MaaAgentServerAPI.h"
    $zipPath = Join-Path $cacheDir "MAA-android-$($MaaArchOf[$TargetAbi])-$Version.zip"
    if (-not (Test-Path $zipPath)) {
        # 头文件与 ABI 无关，另一个 ABI 的 zip 同样能解出 include/
        $zipPath = Join-Path $cacheDir "MAA-android-aarch64-$Version.zip"
    }

    if (-not (Test-Path $headerCheck)) {
        if (-not (Test-Path $zipPath)) {
            throw "未找到 MaaFramework SDK 头文件（$headerCheck）或缓存 zip（$zipPath）。"
        }
        Write-Host "[petit-agent] 正在解压 $zipPath -> $sdkDir ..."
        New-Item -ItemType Directory -Force -Path $sdkDir | Out-Null
        if (Get-Command "unzip" -ErrorAction SilentlyContinue) {
            & unzip -oq $zipPath -d $sdkDir
        } else {
            & tar -xf $zipPath -C $sdkDir
        }
        if ($LASTEXITCODE -ne 0 -or -not (Test-Path $headerCheck)) {
            throw "解压 MaaFramework SDK 失败：$zipPath"
        }
    }

    # 链接用的 libMaaAgentServer.so 必须与目标 ABI 同架构，所以先看该 ABI 的 jniLibs
    $libCandidates = @(
        (Join-Path $Root "app" "src" "main" "jniLibs" $TargetAbi),
        (Join-Path $cacheDir "deploy-$TargetAbi"),
        (Join-Path $sdkDir "bin"),
        (Join-Path $sdkDir "lib")
    )
    $libDir = $null
    foreach ($c in $libCandidates) {
        if (Test-Path (Join-Path $c "libMaaAgentServer.so")) {
            $libDir = $c
            break
        }
    }
    if (-not $libDir) {
        throw "未找到 libMaaAgentServer.so（已搜索：$($libCandidates -join ', ')）。"
    }
    return @{
        IncludeDir = $incDir
        LibDir     = $libDir
    }
}

$cmake = Assert-Tool "cmake"
$ninja = Assert-Tool "ninja"

$ccache = $null
$ccacheCmakeArgs = @()
if ($NoCcache) {
    # 显式清空已有 CMakeCache 中的 compiler launcher，确保不带 -Clean 重配时立刻停用 ccache。
    $ccacheCmakeArgs += @(
        "-DPETIT_USE_CCACHE=OFF",
        "-DCMAKE_CXX_COMPILER_LAUNCHER=",
        "-DCMAKE_C_COMPILER_LAUNCHER="
    )
} else {
    $ccacheCmd = Get-Command "ccache" -ErrorAction SilentlyContinue
    if ($ccacheCmd) {
        $ccache = ($ccacheCmd.Source -replace '\\', '/')
        $ccacheCmakeArgs += @(
            "-DPETIT_USE_CCACHE=ON",
            "-DCMAKE_CXX_COMPILER_LAUNCHER=$ccache",
            "-DCMAKE_C_COMPILER_LAUNCHER=$ccache"
        )
        Write-Host "[petit-agent] 已检测到 ccache，启用编译缓存：$ccache"
    }
}

if (-not $AndroidOnly) {
    $null = Assert-Tool "g++"
    if ($Clean -and (Test-Path $HostBuildDir)) {
        Remove-Item -Recurse -Force $HostBuildDir
    }
    Write-Host "[petit-agent] 配置宿主机 C++20 构建 ($HostBuildDir, variant=$AgentVariant, buildType=$HostBuildType, PETIT_DEBUG_PACKAGE=$debugPkgFlag, PETIT_ENABLE_SANITIZERS=$sanitizersFlag) ..."
    & $cmake -S $AgentSrc -B $HostBuildDir -G Ninja `
        "-DCMAKE_MAKE_PROGRAM=$ninja" `
        "-DCMAKE_BUILD_TYPE=$HostBuildType" `
        "-DPETIT_DEBUG_PACKAGE=$debugPkgFlag" `
        "-DPETIT_ENABLE_SANITIZERS=$sanitizersFlag" `
        "-DPETIT_BUILD_AGENT_BIN=OFF" `
        "-DPETIT_BUILD_TESTS=ON" `
        @ccacheCmakeArgs
    if ($LASTEXITCODE -ne 0) { throw "宿主机 CMake 配置失败。" }

    Write-Host "[petit-agent] 编译宿主机核心库与离线单元测试 ..."
    & $cmake --build $HostBuildDir --parallel
    if ($LASTEXITCODE -ne 0) { throw "宿主机编译失败。" }

    if ($SkipTests) {
        Write-Host "[petit-agent] 已指定 -SkipTests，跳过 ctest（推送前必须补跑一次）"
    } else {
        $maxJobs = if ($Sanitizers) { 4 } else { 16 }
        $ctestJobs = [Math]::Min($maxJobs, [Math]::Max(1, [Environment]::ProcessorCount))
        $prevAsanOptions = $env:ASAN_OPTIONS
        $prevUbsanOptions = $env:UBSAN_OPTIONS
        try {
            if ($Sanitizers) {
                # ORT Python wheel 为未插桩预编译 .so 且 ort_session.cpp 会 dlclose，关闭 LSan 避免第三方误报，聚焦越界/UAF/UB 强阻断
                if ([string]::IsNullOrWhiteSpace($env:ASAN_OPTIONS)) {
                    $env:ASAN_OPTIONS = "detect_leaks=0:halt_on_error=1:abort_on_error=1:symbolize=1"
                }
                if ([string]::IsNullOrWhiteSpace($env:UBSAN_OPTIONS)) {
                    $env:UBSAN_OPTIONS = "print_stacktrace=1:halt_on_error=1"
                }
                Write-Host "[petit-agent] 启用 Sanitizer 门禁运行 ctest (jobs=$ctestJobs, ASAN_OPTIONS=$($env:ASAN_OPTIONS), UBSAN_OPTIONS=$($env:UBSAN_OPTIONS)) ..."
            } else {
                Write-Host "[petit-agent] 运行 ctest 离线单元测试 (jobs=$ctestJobs) ..."
            }
            & ctest --test-dir $HostBuildDir -j $ctestJobs --output-on-failure
            if ($LASTEXITCODE -ne 0) { throw "离线单元测试未全部通过。" }
        } finally {
            if ($Sanitizers) {
                if ($null -eq $prevAsanOptions) {
                    Remove-Item Env:ASAN_OPTIONS -ErrorAction SilentlyContinue
                } else {
                    $env:ASAN_OPTIONS = $prevAsanOptions
                }
                if ($null -eq $prevUbsanOptions) {
                    Remove-Item Env:UBSAN_OPTIONS -ErrorAction SilentlyContinue
                } else {
                    $env:UBSAN_OPTIONS = $prevUbsanOptions
                }
            }
        }
    }
}

if (-not $HostOnly) {
    Assert-NoCrossVariantMixBeforeBuild -TargetVariant $AgentVariant -BuildAbis $TargetAbis

    $resolvedNdk = Resolve-NdkPath $NdkDir
    $toolchain = Join-Path $resolvedNdk "build" "cmake" "android.toolchain.cmake"

    # 校验 ELF 动态依赖与 16KB (0x4000) LOAD 页对齐（兼容 Windows / Linux / macOS NDK）。
    $readelfCandidates = @(
        (Join-Path $resolvedNdk "toolchains" "llvm" "prebuilt" "windows-x86_64" "bin" "llvm-readelf.exe"),
        (Join-Path $resolvedNdk "toolchains" "llvm" "prebuilt" "linux-x86_64" "bin" "llvm-readelf"),
        (Join-Path $resolvedNdk "toolchains" "llvm" "prebuilt" "darwin-x86_64" "bin" "llvm-readelf")
    )
    $readelf = $readelfCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1

    # 先将全部目标 ABI 编译、ELF 校验并归档到独立变体目录，全部成功后才统一切换活动 agent-dist 槽位
    $stagedOutputs = @{}
    foreach ($targetAbi in $TargetAbis) {
        $maa = Ensure-MaaSdk $RepoRoot $MaaVersion $targetAbi
        $androidBuildDir = Join-Path $AgentSrc $BuildDirOf[$targetAbi]

        if ($Clean -and (Test-Path $androidBuildDir)) {
            Remove-Item -Recurse -Force $androidBuildDir
        }

        Write-Host "[petit-agent] 配置 Android $targetAbi 交叉编译 (NDK=$resolvedNdk, API=$ApiLevel, variant=$AgentVariant, PETIT_DEBUG_PACKAGE=$debugPkgFlag) ..."
        $androidCcacheArgs = @($ccacheCmakeArgs)
        if ($NoCcache) {
            $androidCcacheArgs += "-DANDROID_CCACHE="
        } elseif ($ccache) {
            $androidCcacheArgs += "-DANDROID_CCACHE=$ccache"
        }
        & $cmake -S $AgentSrc -B $androidBuildDir -G Ninja `
            "-DCMAKE_MAKE_PROGRAM=$ninja" `
            "-DCMAKE_TOOLCHAIN_FILE=$toolchain" `
            "-DANDROID_ABI=$targetAbi" `
            "-DANDROID_PLATFORM=android-$ApiLevel" `
            "-DANDROID_STL=c++_shared" `
            "-DCMAKE_BUILD_TYPE=$BuildType" `
            "-DPETIT_DEBUG_PACKAGE=$debugPkgFlag" `
            "-DPETIT_BUILD_AGENT_BIN=ON" `
            "-DPETIT_BUILD_TESTS=OFF" `
            "-DMAA_SDK_INCLUDE_DIR=$($maa.IncludeDir)" `
            "-DMAA_SDK_LIB_DIR=$($maa.LibDir)" `
            @androidCcacheArgs
        if ($LASTEXITCODE -ne 0) { throw "Android CMake 配置失败（$targetAbi）。" }

        Write-Host "[petit-agent] 编译 libpetit_agent_inproc.so 与 libpetit_agent.so ($targetAbi) ..."
        & $cmake --build $androidBuildDir --target petit_agent_inproc petit_agent --parallel
        if ($LASTEXITCODE -ne 0) { throw "Android 交叉编译失败（$targetAbi）。" }

        $builtInProcSo = Join-Path $androidBuildDir "libpetit_agent_inproc.so"
        $builtSo = Join-Path $androidBuildDir "libpetit_agent.so"
        if (-not (Test-Path $builtInProcSo)) {
            throw "未找到构建产物：$builtInProcSo"
        }
        if (-not (Test-Path $builtSo)) {
            throw "未找到构建产物：$builtSo"
        }

        $variantJniDir = Join-Path $VariantArchiveRoot $AgentVariant $targetAbi "jniLibs"
        $variantInProcPath = Join-Path $variantJniDir "libpetit_agent_inproc.so"
        $variantSoPath = Join-Path $variantJniDir "libpetit_agent.so"
        New-Item -ItemType Directory -Force -Path $variantJniDir | Out-Null
        Copy-Item -Force $builtInProcSo $variantInProcPath
        Copy-Item -Force $builtSo $variantSoPath

        if ($readelf) {
            foreach ($elfPath in @($variantInProcPath, $variantSoPath)) {
                $elfName = Split-Path -Leaf $elfPath
                Write-Host "[petit-agent] 检查 $targetAbi $elfName ELF NEEDED 与 16KB LOAD 页对齐："
                $neededLines = @(& $readelf -d $elfPath | Select-String "NEEDED|RUNPATH|RPATH")
                foreach ($nl in $neededLines) { Write-Host "  $nl" }
                if ($elfName -eq "libpetit_agent_inproc.so") {
                    foreach ($nl in $neededLines) {
                        if ($nl.Line -match 'libMaaFramework\.so|libMaaAgentServer\.so') {
                            throw "ELF 依赖红线失败：libpetit_agent_inproc.so 禁止静态 NEEDED 依赖 MaaFramework/MaaAgentServer：$($nl.Line)"
                        }
                    }
                }
                $loadLines = @(& $readelf -lW $elfPath | Select-String "^\s*LOAD\s+")
                if ($loadLines.Count -eq 0) {
                    throw "ELF 校验失败：未检测到任何 LOAD 段 ($elfPath)"
                }
                foreach ($line in $loadLines) {
                    Write-Host "  $line"
                    if ($line.Line -notmatch '0x4000\s*$') {
                        throw "ELF 16KB 页对齐校验失败（期望末尾 0x4000）：$($line.Line)"
                    }
                }
            }
        }

        $item = Get-Item $variantSoPath
        $hash = (Get-FileHash -Algorithm SHA256 $variantSoPath).Hash.ToLowerInvariant()
        $inprocItem = Get-Item $variantInProcPath
        $inprocHash = (Get-FileHash -Algorithm SHA256 $variantInProcPath).Hash.ToLowerInvariant()
        $stagedOutputs[$targetAbi] = @{
            SourcePath       = $variantSoPath
            Sha256           = $hash
            SizeBytes        = [int64]$item.Length
            InProcSourcePath = $variantInProcPath
            InProcSha256     = $inprocHash
            InProcSizeBytes  = [int64]$inprocItem.Length
        }
    }

    # 统一同步到 Gradle 消费的活动槽位 agent-dist/<abi>/jniLibs/ 并原子更新变体清单
    $existingManifest = Read-AgentVariantManifest -Path $VariantManifestPath
    $abisRecord = @{}
    if ($null -ne $existingManifest -and ($existingManifest["abis"] -is [System.Collections.IDictionary]) -and [string]$existingManifest["active_variant"] -eq $AgentVariant) {
        foreach ($k in $existingManifest["abis"].Keys) {
            $abisRecord[$k] = $existingManifest["abis"][$k]
        }
    }

    foreach ($targetAbi in $TargetAbis) {
        $info = $stagedOutputs[$targetAbi]
        $distSoPath = Get-AgentDistSoPath -TargetAbi $targetAbi
        $distJniDir = Split-Path $distSoPath
        $distInProcPath = Join-Path $distJniDir "libpetit_agent_inproc.so"
        New-Item -ItemType Directory -Force -Path $distJniDir | Out-Null
        Copy-Item -Force $info.SourcePath $distSoPath
        Copy-Item -Force $info.InProcSourcePath $distInProcPath
        $abisRecord[$targetAbi] = @{
            variant           = $AgentVariant
            sha256            = $info.Sha256
            size_bytes        = $info.SizeBytes
            inproc_sha256     = $info.InProcSha256
            inproc_size_bytes = $info.InProcSizeBytes
        }
        Write-Host "[petit-agent] 已输出：$distInProcPath ($($info.InProcSizeBytes) bytes) + $distSoPath ($($info.SizeBytes) bytes), variant=$AgentVariant"
    }

    $newManifest = @{
        schema_version      = 1
        active_variant      = $AgentVariant
        build_type          = $BuildType
        petit_debug_package = $isDebugVariant
        abis                = $abisRecord
        updated_at_utc      = [DateTime]::UtcNow.ToString("yyyy-MM-ddTHH:mm:ssZ")
    }
    Write-AgentVariantManifest -Path $VariantManifestPath -Manifest $newManifest
    Assert-AgentDistVariantMatches -Expected $AgentVariant -RequiredAbis $TargetAbis
}

Write-Host "[petit-agent] 全部步骤完成。"
