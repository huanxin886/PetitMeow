#Requires -Version 7.0
<#
快速迭代通道：编译 agent .so（默认 arm64-v8a 单 ABI，可选 x86_64 / all）+ debug APK，跳过全部测试，一条命令出可装机产物。

用途：改一个常量/阈值就想装机看效果时用它，几十秒到一分钟级。
推送前必须跑一次完整验证（scripts/build-agent.ps1 不带 -SkipTests 的 ctest + gradle test）。

用法：
  pwsh -NoProfile -File scripts\fast-build.ps1                   # 默认单 ABI（arm64-v8a）极速编 .so + Debug APK
  pwsh -NoProfile -File scripts\fast-build.ps1 -Abi x86_64       # 模拟器单 ABI 快速迭代
  pwsh -NoProfile -File scripts\fast-build.ps1 -Abi all          # 双 ABI 通用 Debug 包
  pwsh -NoProfile -File scripts\fast-build.ps1 -Install          # 编完直接静默装到设备
  pwsh -NoProfile -File scripts\fast-build.ps1 -HostOnly         # 只验宿主机能编过，不碰 NDK

不做的事：不跑 ctest、不跑 gradle test、不打 release、不推 tag。
#>
param(
    [switch]$Install,
    [switch]$HostOnly,
    [switch]$VerifyConfigOnly,
    [ValidateSet("arm64-v8a", "x86_64", "all")]
    [string]$Abi = "arm64-v8a",
    [string]$ApplicationId = "",
    [int]$McpPort = 18421,
    [string]$GradleBin = "",
    [string]$Adb = ""
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "dev-env.ps1")

$RepoRoot = Resolve-PetitRepoRoot -ScriptDir $PSScriptRoot
$agentBuild = Join-Path $PSScriptRoot "build-agent.ps1"

function Resolve-PetitGradleBin {
    param(
        [Parameter(Mandatory)][string]$Root,
        [string]$ExplicitGradle = ""
    )
    if (-not [string]::IsNullOrWhiteSpace($ExplicitGradle)) {
        $trimmed = $ExplicitGradle.Trim()
        if (Test-Path -LiteralPath $trimmed -PathType Leaf) {
            return (Resolve-Path -LiteralPath $trimmed).Path
        }
        $cmd = Get-Command -Name $trimmed -ErrorAction SilentlyContinue
        if ($cmd) { return $cmd.Source }
        throw "显式指定的 Gradle 不存在或不可执行：$trimmed"
    }
    $wrapperName = if ($IsWindows) { "gradlew.bat" } else { "gradlew" }
    $wrapperPath = Join-Path $Root $wrapperName
    if (Test-Path -LiteralPath $wrapperPath -PathType Leaf) {
        return (Resolve-Path -LiteralPath $wrapperPath).Path
    }
    $fromPath = Get-Command -Name "gradle" -ErrorAction SilentlyContinue
    if ($fromPath) { return $fromPath.Source }
    throw "未找到 $wrapperName 或 PATH 中的 gradle。"
}

function Resolve-PetitBuildMetadata {
    param(
        [Parameter(Mandatory)][string]$Root,
        [string]$OverrideApplicationId = ""
    )

    $debugDir = Join-Path $Root "app\build\outputs\apk\debug"
    $metadataPath = Join-Path $debugDir "output-metadata.json"
    $apkFileName = "app-debug.apk"
    $resolvedAppId = ""
    $source = ""

    if (-not [string]::IsNullOrWhiteSpace($OverrideApplicationId)) {
        $resolvedAppId = $OverrideApplicationId.Trim()
        $source = "param:-ApplicationId"
    }

    if (Test-Path $metadataPath) {
        $meta = Get-Content -Path $metadataPath -Raw -Encoding UTF8 | ConvertFrom-Json
        if ([string]::IsNullOrWhiteSpace($resolvedAppId) -and $meta.PSObject.Properties["applicationId"] -and -not [string]::IsNullOrWhiteSpace([string]$meta.applicationId)) {
            $resolvedAppId = ([string]$meta.applicationId).Trim()
            $source = "output-metadata.json"
        }
        if ($meta.PSObject.Properties["elements"] -and $meta.elements.Count -gt 0 -and $meta.elements[0].PSObject.Properties["outputFile"] -and -not [string]::IsNullOrWhiteSpace([string]$meta.elements[0].outputFile)) {
            $apkFileName = ([string]$meta.elements[0].outputFile).Trim()
        }
    }

    # 构建元数据缺失时从 PI 打包配方读取 applicationId，绝不回退到硬编码旧正式版包名
    if ([string]::IsNullOrWhiteSpace($resolvedAppId)) {
        $profilePath = Join-Path $Root "petitmeow.pi-profile.yaml"
        if (Test-Path $profilePath) {
            $inAppSection = $false
            foreach ($line in Get-Content -Path $profilePath -Encoding UTF8) {
                if ($line -match '^\s*app\s*:\s*$') {
                    $inAppSection = $true
                    continue
                }
                if ($inAppSection -and $line -match '^\S') {
                    $inAppSection = $false
                }
                if ($inAppSection -and $line -match '^\s+applicationId\s*:\s*([^\s#]+)') {
                    $resolvedAppId = $Matches[1].Trim().Trim('"').Trim("'")
                    $source = "petitmeow.pi-profile.yaml"
                    break
                }
            }
        }
    }

    if ([string]::IsNullOrWhiteSpace($resolvedAppId)) {
        throw "无法从构建元数据（$metadataPath）或 petitmeow.pi-profile.yaml 解析 applicationId，拒绝使用硬编码包名。"
    }

    return [PSCustomObject]@{
        ApplicationId = $resolvedAppId
        ApkPath       = (Join-Path $debugDir $apkFileName)
        MetadataPath  = $metadataPath
        Source        = $source
    }
}

function Parse-DevicePortListenerPids {
    param([string[]]$Lines, [int]$Port)

    $pids = New-Object System.Collections.Generic.List[int]
    $portToken = ":$Port"
    foreach ($line in $Lines) {
        if ([string]::IsNullOrWhiteSpace($line) -or -not $line.Contains($portToken)) {
            continue
        }
        foreach ($m in [regex]::Matches($line, 'pid=(\d+)')) {
            $pidVal = [int]$m.Groups[1].Value
            if (-not $pids.Contains($pidVal)) { $pids.Add($pidVal) }
        }
        if ($line -match '\s(\d+)/\S+\s*$') {
            $pidVal = [int]$Matches[1]
            if (-not $pids.Contains($pidVal)) { $pids.Add($pidVal) }
        }
    }
    return $pids.ToArray()
}

function Assert-McpPortOwnership {
    param(
        [Parameter(Mandatory)][string]$AdbExe,
        [Parameter(Mandatory)][string]$ExpectedAppId,
        [Parameter(Mandatory)][int]$Port
    )

    # 仅在端口已被其他包占用时硬拒绝，防止正式版与 Next 同机并存时转发到错误实例串测
    $probeCmd = "su -c 'ss -ltnp 2>/dev/null | grep :$Port || netstat -ltnp 2>/dev/null | grep :$Port || true'"
    $probeLines = @(& $AdbExe shell $probeCmd 2>$null)
    $listenerPids = @(Parse-DevicePortListenerPids -Lines $probeLines -Port $Port)
    if ($listenerPids.Count -eq 0) {
        return [PSCustomObject]@{ Verified = $false; OwnerPackage = ""; ListenerPids = @() }
    }

    $owners = New-Object System.Collections.Generic.List[string]
    foreach ($listenerPid in $listenerPids) {
        $cmdLine = (& $AdbExe shell "su -c 'cat /proc/$listenerPid/cmdline 2>/dev/null | tr \000 \040'" 2>$null | Out-String).Trim()
        if ([string]::IsNullOrWhiteSpace($cmdLine)) {
            $cmdLine = (& $AdbExe shell "su -c 'ps -o ARGS= -p $listenerPid 2>/dev/null'" 2>$null | Out-String).Trim()
        }
        $ownerPkg = ($cmdLine -split '[\s\0]+')[0]
        if (-not [string]::IsNullOrWhiteSpace($ownerPkg)) {
            if (-not $owners.Contains($ownerPkg)) { $owners.Add($ownerPkg) }
            if ($ownerPkg -ne $ExpectedAppId) {
                throw "端口 $Port 当前由其他应用占用（owner=$ownerPkg, pid=$listenerPid），期望目标=$ExpectedAppId；已拒绝 adb forward 以防串测，请先停止占用应用的 MCP 服务。"
            }
        }
    }

    return [PSCustomObject]@{
        Verified     = ($owners.Contains($ExpectedAppId))
        OwnerPackage = ($owners -join ",")
        ListenerPids = $listenerPids
    }
}

if ($VerifyConfigOnly) {
    $meta = Resolve-PetitBuildMetadata -Root $RepoRoot -OverrideApplicationId $ApplicationId
    $debugAbiProp = if ($Abi -eq "all") { "arm64-v8a,x86_64" } else { $Abi }
    Write-Host ("[fast] 配置校验通过: appId={0} source={1} abi={2} debugAbiProp={3} apk={4} mcpPort={5}" -f $meta.ApplicationId, $meta.Source, $Abi, $debugAbiProp, $meta.ApkPath, $McpPort)
    exit 0
}

$sw = [Diagnostics.Stopwatch]::StartNew()

if ($HostOnly) {
    Write-Host "[fast] 宿主机编译（DebugPackage 启用详细诊断日志，不跑 ctest）..."
    & pwsh -NoProfile -File $agentBuild -HostOnly -SkipTests -DebugPackage
    if ($LASTEXITCODE -ne 0) { throw "宿主机编译失败。" }
} else {
    $debugAbiProp = if ($Abi -eq "all") { "arm64-v8a,x86_64" } else { $Abi }
    Write-Host "[fast] 交叉编译 debug agent .so（abi=$Abi，启用 PETIT_DEBUG_LOG，不跑 ctest）..."
    & pwsh -NoProfile -File $agentBuild -AndroidOnly -SkipTests -DebugPackage -Abi $Abi
    if ($LASTEXITCODE -ne 0) { throw "agent 交叉编译失败。" }

    # 打包前强制复核活动槽位变体标记，阻断 debug/release 跨变体残留混包
    & pwsh -NoProfile -File $agentBuild -VerifyVariantOnly -ExpectedVariant debug -Abi $Abi
    if ($LASTEXITCODE -ne 0) { throw "agent-dist 变体一致性校验失败。" }

    Write-Host "[fast] 打包 debug APK（build.debugAbi=$debugAbiProp）..."
    $resolvedGradle = Resolve-PetitGradleBin -Root $RepoRoot -ExplicitGradle $GradleBin
    Push-Location $RepoRoot
    try {
        $gradleArgs = @("--console=plain")
        $mirrorInit = Join-Path $RepoRoot "pm-mirror.init.gradle"
        if (Test-Path $mirrorInit) {
            $gradleArgs += @("--init-script", $mirrorInit)
        }
        $gradleArgs += @(":app:assembleDebug", "-Pbuild.debugAbi=$debugAbiProp")
        & $resolvedGradle @gradleArgs
        if ($LASTEXITCODE -ne 0) { throw "Gradle 打包失败。" }
    } finally {
        Pop-Location
    }
}

$sw.Stop()
Write-Host ("[fast] 完成，用时 {0:N0}s" -f $sw.Elapsed.TotalSeconds)

if ($Install) {
    $resolvedAdb = Resolve-PetitAdbPath -RepoRoot $RepoRoot -ExplicitAdb $Adb
    $meta = Resolve-PetitBuildMetadata -Root $RepoRoot -OverrideApplicationId $ApplicationId
    $appId = $meta.ApplicationId
    $apk = $meta.ApkPath
    if (-not (Test-Path $apk)) { throw "找不到 APK：$apk" }

    # 安装与拉起前先核对端口归属，避免另一变体占着 18421 导致后续串测
    [void](Assert-McpPortOwnership -AdbExe $resolvedAdb -ExpectedAppId $appId -Port $McpPort)

    Write-Host "[fast] 通过 su 静默推送安装到设备（appId=$appId，来源=$($meta.Source)，零弹窗、只拉前台服务、不抢前台）..."
    $remoteTmpApk = "/data/local/tmp/petit_silent_install.apk"
    & $resolvedAdb push $apk $remoteTmpApk | Select-Object -Last 1
    if ($LASTEXITCODE -ne 0) { throw "adb push 失败（exit=$LASTEXITCODE）。" }
    $pmOut = (& $resolvedAdb shell "su -c 'pm install -r -g $remoteTmpApk; rc=`$?; rm -f $remoteTmpApk; exit `$rc'" 2>&1 | Out-String).Trim()
    $pmExit = $LASTEXITCODE
    if (-not [string]::IsNullOrWhiteSpace($pmOut)) { Write-Host $pmOut }
    if ($pmOut -match 'INSTALL_FAILED_UPDATE_INCOMPATIBLE') {
        throw "su pm install 遇到签名冲突（INSTALL_FAILED_UPDATE_INCOMPATIBLE），已中止安装且未执行卸载：$pmOut"
    }
    if ($pmExit -ne 0 -or $pmOut -notmatch '(?m)^Success\s*$') {
        throw "su pm install 失败（exit=$pmExit, out=$pmOut）。"
    }
    Start-Sleep -Seconds 2
    # 缓解 ColorOS 等系统 cgroup v2 freezer 冻结纯后台 FGS；非致命保活，失败仅告警不阻断拉起
    $prevEap = $ErrorActionPreference
    try {
        $ErrorActionPreference = "Continue"
        $whitelistOut = (& $resolvedAdb shell "su -c 'dumpsys deviceidle whitelist +$appId'" 2>&1 | Out-String).Trim()
        if ($LASTEXITCODE -ne 0) {
            Write-Warning "[fast] 加入 Doze 电池白名单失败（非致命，appId=$appId, exit=$LASTEXITCODE, out=$whitelistOut）"
        }
    } catch {
        Write-Warning "[fast] 加入 Doze 电池白名单异常（非致命，appId=$appId）：$($_.Exception.Message)"
    } finally {
        $ErrorActionPreference = $prevEap
    }
    & $resolvedAdb shell "su -c 'am start-foreground-service -n $appId/com.aliothmoon.maafw.mcp.McpControlBridgeService'" | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "拉起 MCP 前台服务失败（appId=$appId, exit=$LASTEXITCODE）。" }

    # 拉起后复核端口归属，确认 18421 监听确属本应用或未被他包抢占
    $ownership = $null
    for ($attempt = 0; $attempt -lt 5; $attempt++) {
        $ownership = Assert-McpPortOwnership -AdbExe $resolvedAdb -ExpectedAppId $appId -Port $McpPort
        if ($ownership.Verified) { break }
        Start-Sleep -Milliseconds 400
    }
    if (-not $ownership.Verified) {
        Write-Warning "[fast] 未能从设备端口表确认 $appId 已监听 :$McpPort（可能 MCP 开关未启用或无 ss/netstat）；已排除已知他包占用，继续建立转发。"
    } else {
        Write-Host "[fast] 已核验端口 :$McpPort 归属 $appId（pid=$($ownership.ListenerPids -join ',')）"
    }

    & $resolvedAdb forward "tcp:$McpPort" "tcp:$McpPort" | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "adb forward tcp:$McpPort 失败（exit=$LASTEXITCODE）。" }
    Write-Host "[fast] 已安装并拉起 MCP 服务（appId=$appId, port=$McpPort）"
}
