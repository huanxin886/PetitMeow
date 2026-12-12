<#
快速迭代通道：编译 agent .so（arm64-v8a + x86_64）+ debug APK，跳过全部测试，一条命令出可装机产物。

用途：改一个常量/阈值就想装机看效果时用它，几十秒到一分钟级。
推送前必须跑一次完整验证（scripts/build-agent.ps1 不带 -SkipTests 的 ctest + gradle test）。

用法：
  pwsh -NoProfile -File scripts\fast-build.ps1             # 只编 .so + APK（两个 ABI 都编，否则包不完整）
  pwsh -NoProfile -File scripts\fast-build.ps1 -Install    # 编完直接静默装到设备
  pwsh -NoProfile -File scripts\fast-build.ps1 -HostOnly   # 只验宿主机能编过，不碰 NDK

不做的事：不跑 ctest、不跑 gradle test、不打 release、不推 tag。
#>
param(
    [switch]$Install,
    [switch]$HostOnly,
    [string]$GradleBin = "C:\Users\mcxia\.gradle\wrapper\dists\gradle-9.7.1-bin\1w1c7tv4s851m17nbqdsro2tv\gradle-9.7.1\bin\gradle.bat",
    [string]$Adb = "C:\Users\mcxia\AppData\Local\Android\Sdk\platform-tools\adb.exe"
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$agentBuild = Join-Path $PSScriptRoot "build-agent.ps1"

$sw = [Diagnostics.Stopwatch]::StartNew()

if ($HostOnly) {
    Write-Host "[fast] 宿主机编译（DebugPackage 启用详细诊断日志，不跑 ctest）..."
    & pwsh -NoProfile -File $agentBuild -HostOnly -SkipTests -DebugPackage
    if ($LASTEXITCODE -ne 0) { throw "宿主机编译失败。" }
} else {
    Write-Host "[fast] 交叉编译 debug agent .so（arm64-v8a + x86_64，启用 PETIT_DEBUG_LOG，不跑 ctest）..."
    # 两 ABI 都要有：profile 的 agent.abi 两个都列，缺一个打包阶段就会失败；fast-build 仅用于 assembleDebug，开启 -DebugPackage
    & pwsh -NoProfile -File $agentBuild -AndroidOnly -SkipTests -DebugPackage -Abi all
    if ($LASTEXITCODE -ne 0) { throw "agent 交叉编译失败。" }

    Write-Host "[fast] 打包 debug APK..."
    Push-Location $RepoRoot
    try {
        & $GradleBin --console=plain --init-script (Join-Path $RepoRoot "pm-mirror.init.gradle") :app:assembleDebug
        if ($LASTEXITCODE -ne 0) { throw "Gradle 打包失败。" }
    } finally {
        Pop-Location
    }
}

$sw.Stop()
Write-Host ("[fast] 完成，用时 {0:N0}s" -f $sw.Elapsed.TotalSeconds)

if ($Install) {
    $apk = Join-Path $RepoRoot "app\build\outputs\apk\debug\app-debug.apk"
    if (-not (Test-Path $apk)) { throw "找不到 APK：$apk" }
    Write-Host "[fast] 安装到设备（只拉前台服务，不抢前台）..."
    & $Adb install -r -g $apk | Select-Object -Last 1
    Start-Sleep -Seconds 2
    & $Adb shell "su -c 'am start-foreground-service -n io.github.huanxin886.petitmeow/com.aliothmoon.maafw.mcp.McpControlBridgeService'" | Out-Null
    & $Adb forward tcp:18421 tcp:18421 | Out-Null
    Write-Host "[fast] 已安装并拉起 MCP 服务"
}
