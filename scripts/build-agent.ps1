#Requires -Version 7.0
<#
.SYNOPSIS
    构建 PetitMeow 自包含 C++20 Native Agent（宿主机单测 + Android 多 ABI 交叉编译）。
.DESCRIPTION
    1) 宿主机（WinLibs MinGW64 + Ninja）编译 petit_core 与 petit_agent_tests 并执行 ctest。
    2) Android NDK（ANDROID_STL=c++_shared, 16KB 页对齐）交叉编译产出
       agent-dist/<abi>/jniLibs/libpetit_agent.so，默认 arm64-v8a 与 x86_64 各一份。
    若 .maa-cache/v5.16.1-sdk 未解压但缓存里有 MAA-android-<arch>-v5.16.1.zip，
    会自动解压头文件以支持干净复现；MaaFramework 同时发布 aarch64 与 x86_64 两套产物。
.PARAMETER Abi
    目标 ABI：arm64-v8a（真机）、x86_64（模拟器）或 all（两者，默认）。
    单 ABI 只够自己验一件事；进包的 agent 必须与 APK 里的 ABI 集合对齐，否则模拟器上
    缺 libpetit_agent.so，prepare() 直接失败。
#>
[CmdletBinding()]
param(
    [switch]$HostOnly,
    [switch]$AndroidOnly,
    [switch]$Clean,
    # 跳过 ctest：用于改一个常量就想装机验证的快速迭代，推送前必须带测试跑一遍
    [switch]$SkipTests,
    # 仅在打 Debug 包时开启详细调试诊断日志宏 PETIT_DEBUG_LOG（Release 打包默认关闭，零体积/零开销）
    [switch]$DebugPackage,
    [ValidateSet("Release", "RelWithDebInfo", "Debug")]
    [string]$BuildType = "Release",
    [string]$NdkDir = "",
    [int]$ApiLevel = 28,
    [string]$MaaVersion = "v5.16.1",
    # 默认 both：agent-dist 必须覆盖 APK 会打包的每个 ABI，profile 的 agent.abi 也按这两个写
    [ValidateSet("arm64-v8a", "x86_64", "all")]
    [string]$Abi = "all"
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

if ($HostOnly -and $AndroidOnly) {
    throw "参数冲突：不能同时指定 -HostOnly 与 -AndroidOnly。"
}

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$AgentSrc = Join-Path $RepoRoot "agent"
$HostBuildDir = Join-Path $AgentSrc "build-host"

$TargetAbis = if ($Abi -eq "all") { @("arm64-v8a", "x86_64") } else { @($Abi) }

# MaaFramework release 产物名里的 arch 关键字，与 scripts/setup_maa_framework.py 的 ABI_MAP 一致
$MaaArchOf = @{
    "arm64-v8a" = "aarch64"
    "x86_64"    = "x86_64"
}

# 沿用 build-android-arm64 这个目录名，本机既有增量缓存不必重编一遍
$BuildDirOf = @{
    "arm64-v8a" = "build-android-arm64"
    "x86_64"    = "build-android-x86_64"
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
$debugPkgFlag = if ($DebugPackage -or $BuildType -eq "Debug") { "ON" } else { "OFF" }

if (-not $AndroidOnly) {
    $null = Assert-Tool "g++"
    if ($Clean -and (Test-Path $HostBuildDir)) {
        Remove-Item -Recurse -Force $HostBuildDir
    }
    Write-Host "[petit-agent] 配置宿主机 C++20 构建 ($HostBuildDir, PETIT_DEBUG_PACKAGE=$debugPkgFlag) ..."
    & $cmake -S $AgentSrc -B $HostBuildDir -G Ninja `
        "-DCMAKE_MAKE_PROGRAM=$ninja" `
        "-DCMAKE_BUILD_TYPE=$BuildType" `
        "-DPETIT_DEBUG_PACKAGE=$debugPkgFlag" `
        "-DPETIT_BUILD_AGENT_BIN=OFF" `
        "-DPETIT_BUILD_TESTS=ON"
    if ($LASTEXITCODE -ne 0) { throw "宿主机 CMake 配置失败。" }

    Write-Host "[petit-agent] 编译宿主机核心库与离线单元测试 ..."
    & $cmake --build $HostBuildDir --parallel
    if ($LASTEXITCODE -ne 0) { throw "宿主机编译失败。" }

    if ($SkipTests) {
        Write-Host "[petit-agent] 已指定 -SkipTests，跳过 ctest（推送前必须补跑一次）"
    } else {
        Write-Host "[petit-agent] 运行 ctest 离线单元测试 ..."
        & ctest --test-dir $HostBuildDir --output-on-failure
        if ($LASTEXITCODE -ne 0) { throw "离线单元测试未全部通过。" }
    }
}

if (-not $HostOnly) {
    $resolvedNdk = Resolve-NdkPath $NdkDir
    $toolchain = Join-Path $resolvedNdk "build" "cmake" "android.toolchain.cmake"

    # 校验 ELF 动态依赖与 16KB (0x4000) LOAD 页对齐（兼容 Windows / Linux / macOS NDK）。
    $readelfCandidates = @(
        (Join-Path $resolvedNdk "toolchains" "llvm" "prebuilt" "windows-x86_64" "bin" "llvm-readelf.exe"),
        (Join-Path $resolvedNdk "toolchains" "llvm" "prebuilt" "linux-x86_64" "bin" "llvm-readelf"),
        (Join-Path $resolvedNdk "toolchains" "llvm" "prebuilt" "darwin-x86_64" "bin" "llvm-readelf")
    )
    $readelf = $readelfCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1

    foreach ($targetAbi in $TargetAbis) {
        $maa = Ensure-MaaSdk $RepoRoot $MaaVersion $targetAbi
        $androidBuildDir = Join-Path $AgentSrc $BuildDirOf[$targetAbi]
        $distSoPath = Join-Path $RepoRoot "agent-dist" $targetAbi "jniLibs" "libpetit_agent.so"

        if ($Clean -and (Test-Path $androidBuildDir)) {
            Remove-Item -Recurse -Force $androidBuildDir
        }

        Write-Host "[petit-agent] 配置 Android $targetAbi 交叉编译 (NDK=$resolvedNdk, API=$ApiLevel, PETIT_DEBUG_PACKAGE=$debugPkgFlag) ..."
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
            "-DMAA_SDK_LIB_DIR=$($maa.LibDir)"
        if ($LASTEXITCODE -ne 0) { throw "Android CMake 配置失败（$targetAbi）。" }

        Write-Host "[petit-agent] 编译 libpetit_agent.so ($targetAbi) ..."
        & $cmake --build $androidBuildDir --target petit_agent --parallel
        if ($LASTEXITCODE -ne 0) { throw "Android 交叉编译失败（$targetAbi）。" }

        $builtSo = Join-Path $androidBuildDir "libpetit_agent.so"
        if (-not (Test-Path $builtSo)) {
            throw "未找到构建产物：$builtSo"
        }
        New-Item -ItemType Directory -Force -Path (Split-Path $distSoPath) | Out-Null
        Copy-Item -Force $builtSo $distSoPath

        $item = Get-Item $distSoPath
        $hash = (Get-FileHash -Algorithm SHA256 $distSoPath).Hash.ToLowerInvariant()
        Write-Host "[petit-agent] 已输出：$distSoPath ($($item.Length) bytes, SHA-256=$hash)"

        if ($readelf) {
            Write-Host "[petit-agent] 检查 $targetAbi ELF NEEDED 与 16KB LOAD 页对齐："
            & $readelf -d $distSoPath | Select-String "NEEDED|RUNPATH|RPATH" | ForEach-Object { Write-Host "  $_" }
            $loadLines = @(& $readelf -lW $distSoPath | Select-String "^\s*LOAD\s+")
            if ($loadLines.Count -eq 0) {
                throw "ELF 校验失败：未检测到任何 LOAD 段 ($distSoPath)"
            }
            foreach ($line in $loadLines) {
                Write-Host "  $line"
                if ($line.Line -notmatch '0x4000\s*$') {
                    throw "ELF 16KB 页对齐校验失败（期望末尾 0x4000）：$($line.Line)"
                }
            }
        }
    }
}

Write-Host "[petit-agent] 全部步骤完成。"
