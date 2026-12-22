#Requires -Version 7.0
<#
按 ABI 分包打包脚本：在严格保留每个 APK 精确 BuildConfig.MAFW_PACKAGE_ABI（供应用内更新器精准匹配架构）的前提下，
产出单 ABI 瘦身包（arm64-v8a / x86_64）及可选 universal 通用包，并逐包校验变体一致与 APK 内 lib/<abi>/ 隔离性。

用法：
  pwsh -NoProfile -File scripts/build-slim-apk.ps1 -Abi arm64-v8a
  pwsh -NoProfile -File scripts/build-slim-apk.ps1 -Abi all -SkipAgentBuild
  pwsh -NoProfile -File scripts/build-slim-apk.ps1 -Abi arm64-v8a -Variant release -SkipAgentBuild
#>
param(
    [ValidateSet("arm64-v8a", "x86_64", "universal", "all")]
    [string]$Abi = "arm64-v8a",

    [ValidateSet("debug", "release")]
    [string]$Variant = "debug",

    [switch]$SkipAgentBuild,

    [ValidateRange(1, 8)]
    [int]$MaxWorkers = 2
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "dev-env.ps1")
$RepoRoot = Resolve-PetitRepoRoot -ScriptDir $PSScriptRoot
$GradleBin = if ($IsWindows) { Join-Path $RepoRoot "gradlew.bat" } else { Join-Path $RepoRoot "gradlew" }
$AgentScript = Join-Path $PSScriptRoot "build-agent.ps1"

if (-not (Test-Path -LiteralPath $GradleBin -PathType Leaf)) {
    throw "未找到 Gradle Wrapper：$GradleBin"
}

$targets = switch ($Abi) {
    "all"       { @("arm64-v8a", "x86_64", "universal") }
    "universal" { @("universal") }
    default     { @($Abi) }
}

$agentAbi = if ($Abi -eq "arm64-v8a" -or $Abi -eq "x86_64") { $Abi } else { "all" }
if (-not $SkipAgentBuild) {
    Write-Host "[slim-apk] 同步构建 Android Agent ($Variant / $agentAbi) ..." -ForegroundColor Cyan
    $agentBuildArgs = @("-NoProfile", "-File", $AgentScript, "-AndroidOnly", "-Abi", $agentAbi)
    if ($Variant -eq "debug") {
        $agentBuildArgs += "-DebugPackage"
    }
    & pwsh @agentBuildArgs
    if ($LASTEXITCODE -ne 0) {
        throw "Android Agent 构建失败 (exit=$LASTEXITCODE)"
    }
}

# 无论是否跳过 Agent 编译，打包前一律核验 agent-dist/.variant-manifest.json 防止 debug/release 混包
Write-Host "[slim-apk] 校验 agent-dist 变体槽位一致性 (expected=$Variant, abi=$agentAbi) ..." -ForegroundColor Cyan
& pwsh -NoProfile -File $AgentScript -VerifyVariantOnly -ExpectedVariant $Variant -Abi $agentAbi
if ($LASTEXITCODE -ne 0) {
    throw "agent-dist 变体校验失败：期望 $Variant ($agentAbi)，请重新构建匹配变体后再打包"
}

$splitOutDir = [System.IO.Path]::Combine($RepoRoot, "app", "build", "outputs", "apk", "splits", $Variant)
New-Item -ItemType Directory -Force -Path $splitOutDir | Out-Null

$assembleTask = if ($Variant -eq "release") { ":app:assembleRelease" } else { ":app:assembleDebug" }
$abiPropKey = if ($Variant -eq "release") { "build.releaseAbi" } else { "build.debugAbi" }
$apkDir = [System.IO.Path]::Combine($RepoRoot, "app", "build", "outputs", "apk", $Variant)

$results = [System.Collections.Generic.List[object]]::new()

Add-Type -AssemblyName System.IO.Compression.FileSystem

Push-Location $RepoRoot
try {
    foreach ($t in $targets) {
        $abiPropVal = if ($t -eq "universal") { "arm64-v8a,x86_64" } else { $t }
        Write-Host "[slim-apk] 构建 $Variant / $t (-P$abiPropKey=$abiPropVal) ..." -ForegroundColor Cyan

        & $GradleBin "--max-workers=$MaxWorkers" $assembleTask "-P$abiPropKey=$abiPropVal" "--console=plain"
        if ($LASTEXITCODE -ne 0) {
            throw "Gradle 打包失败：$Variant / $t (exit=$LASTEXITCODE)"
        }

        $metaPath = Join-Path $apkDir "output-metadata.json"
        $srcApk = $null
        if (Test-Path -LiteralPath $metaPath -PathType Leaf) {
            $meta = Get-Content -LiteralPath $metaPath -Raw -Encoding UTF8 | ConvertFrom-Json
            if ($null -ne $meta -and $null -ne $meta.PSObject.Properties["elements"]) {
                $elements = @($meta.elements)
                if ($elements.Count -gt 0 -and $null -ne $elements[0] -and $null -ne $elements[0].PSObject.Properties["outputFile"]) {
                    $outFile = [string]$elements[0].outputFile
                    if (-not [string]::IsNullOrWhiteSpace($outFile)) {
                        $cand = Join-Path $apkDir $outFile
                        if (Test-Path -LiteralPath $cand -PathType Leaf) {
                            $srcApk = $cand
                        }
                    }
                }
            }
        }
        if (-not $srcApk) {
            $fallback = Get-ChildItem -LiteralPath $apkDir -Filter "*.apk" | Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1
            if (-not $fallback) {
                throw "未在 $apkDir 中找到产出的 APK"
            }
            $srcApk = $fallback.FullName
        }

        $dstName = "PetitMeow-$Variant-$t.apk"
        $dstApk = Join-Path $splitOutDir $dstName
        Copy-Item -LiteralPath $srcApk -Destination $dstApk -Force

        # 校验 APK 内 lib/<abi>/ 目录严格符合目标 ABI，防止漏过滤或混入非目标 ABI
        $expectedAbis = if ($t -eq "universal") { @("arm64-v8a", "x86_64") } else { @($t) }
        $foundAbiSet = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
        $zip = [System.IO.Compression.ZipFile]::OpenRead($dstApk)
        try {
            foreach ($entry in $zip.Entries) {
                if ($entry.FullName -match '^lib/([^/]+)/[^/]+\.so$') {
                    [void]$foundAbiSet.Add($Matches[1])
                }
            }
        } finally {
            $zip.Dispose()
        }
        $foundAbis = @($foundAbiSet | Sort-Object)
        $expectedSorted = @($expectedAbis | Sort-Object)
        if (($foundAbis -join ",") -ne ($expectedSorted -join ",")) {
            throw "APK ABI 校验失败 ($dstName)：期望 [$($expectedSorted -join ',')]，实测 [$($foundAbis -join ',')]"
        }

        $sizeBytes = (Get-Item -LiteralPath $dstApk).Length
        $results.Add([PSCustomObject]@{
            Variant = $Variant
            Abi     = $t
            SizeMiB = [Math]::Round($sizeBytes / 1MB, 2)
            Bytes   = $sizeBytes
            Path    = $dstApk
        })
    }
} finally {
    Pop-Location
}

Write-Host ""
Write-Host "=== PetitMeow 分 ABI 打包结果 ($Variant) ===" -ForegroundColor Green
$results | Format-Table -AutoSize
