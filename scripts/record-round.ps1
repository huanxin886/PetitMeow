#Requires -Version 7.0
# 录制 PetitMeow 海钓一轮（虚拟屏 screencap 轮询 + ffmpeg 分段合成）
#
# 为什么不用 screenrecord：它只接受物理屏 ID，对 MaaFwVirtualDisplay 报
# "Invalid physical display ID"。screencap -d <SurfaceFlingerID> 是唯一能
# 抓到虚拟屏画面的路，代价是上限约 1.6fps——足够看行为，不够看流畅度。

param(
    [string]$Vid = '',
    [string]$OutDir = '',
    [int]$IntervalMs = 600,
    [int]$SegmentSeconds = 300,
    [int]$TotalSeconds = 1200,
    [switch]$SkipTask,
    [string]$Ffmpeg = '',
    [string]$Adb = '',
    [string]$McpUrl = 'http://127.0.0.1:18421/mcp'
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'dev-env.ps1')

$repoRoot = Resolve-PetitRepoRoot -ScriptDir $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $repoRoot 'rec'
}
$adb = Resolve-PetitAdbPath -RepoRoot $repoRoot -ExplicitAdb $Adb
$ffmpegBin = Resolve-PetitExecutable -Name 'ffmpeg' -ExplicitPath $Ffmpeg
$mcpToken = Resolve-PetitMcpToken -RepoRoot $repoRoot

# 虚拟屏 ID 每次重建/重装都会变（它由 SurfaceFlinger 按创建顺序分配），
# 写死一个值只能用一次。每次都现查。
if (-not $Vid) {
    $sf = & $adb shell 'dumpsys SurfaceFlinger --display-id' 2>&1
    $line = $sf | Select-String 'Virtual|MaaFwVirtualDisplay' | Select-Object -First 1
    if ($line -match 'Display\s+(\d+)') { $Vid = $Matches[1] }
    if (-not $Vid) { throw '未找到 MaaFwVirtualDisplay，先确认虚拟屏已创建' }
}
Write-Host "[rec] 虚拟屏 ID: $Vid"
$tmp = Join-Path $OutDir 'frames'
New-Item -ItemType Directory -Force -Path $OutDir, $tmp | Out-Null
Get-ChildItem $tmp -Filter *.png -ErrorAction SilentlyContinue | Remove-Item -Force

$base = $McpUrl
$hdr = @{
    Authorization  = "Bearer $mcpToken"
    'Content-Type' = 'application/json'
}
function MC([string]$name, [string]$argsJson = '{}') {
    $body = '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"' + $name + '","arguments":' + $argsJson + '}}'
    try {
        $r = Invoke-WebRequest -Uri $base -Method Post -Headers $hdr -Body $body -TimeoutSec 120
        $c = $r.Content
        if ($c -match '(?s)data:\s*(\{.*\})') { $c = $Matches[1] }
        $j = $c | ConvertFrom-Json
        # result.content 可能是数组也可能是单项，取第一项的 text。
        $cont = $j.result.content
        if ($cont -is [array]) { return [string]$cont[0].text }
        if ($cont) { return [string]$cont.text }
        return $c
    } catch { return "ERR: $($_.Exception.Message)" }
}

if (-not $SkipTask) {
    Write-Host '[rec] 确认游戏在主世界…'
    $st = MC 'get_task_status' '{"log_limit":6}'
    if ($st -notmatch '进服完成|主世界') {
        Write-Host '[rec] 启动进游'
        (MC 'start_task' '{"task":"PetitStartApp","timeout_seconds":600}') | Out-Null
        for ($i = 0; $i -lt 15; $i++) {
            Start-Sleep -Seconds 10
            $s = MC 'get_task_status' '{"log_limit":6}'
            if ($s -match '启动进游成功|进服完成') { Write-Host '[rec] 进游成功'; break }
        }
    }
    Write-Host '[rec] 开始海岸巡海钓鱼'
    (MC 'start_task' '{"task":"PetitCoastalFishing","timeout_seconds":3600}') | Out-Null
    Start-Sleep -Seconds 5
}

$segIdx = 0
$started = Get-Date
$segmentStart = $started
$frameIdx = 0
$segFrames = @()

Write-Host "[rec] 开始录制：每 ${IntervalMs}ms 一帧，每段 $SegmentSeconds s，总时长 $TotalSeconds s"
Write-Host "[rec] 输出目录 $OutDir"

function Compose-Segment($frames, $index) {
    if ($frames.Count -lt 10) { Write-Host "  [段 $index] 帧数不足，跳过"; return }
    $listFile = Join-Path $OutDir "list_$index.txt"
    $lines = $frames | ForEach-Object { "file '$_'" }
    [System.IO.File]::WriteAllLines($listFile, $lines, (New-Object System.Text.UTF8Encoding $false))
    $outFile = Join-Path $OutDir ("seg{0:D2}.mp4" -f $index)
    $fps = [math]::Round(1000.0 / $IntervalMs, 2)
    & $ffmpegBin -y -loglevel error -f concat -safe 0 -i $listFile `
        -vf "scale=960:540:flags=fast_bilinear" -r $fps `
        -c:v libx264 -preset veryfast -crf 26 -pix_fmt yuv420p `
        "$outFile" 2>&1 | Out-Null
    Remove-Item $listFile -Force -ErrorAction SilentlyContinue
    if (Test-Path $outFile) {
        $mb = [math]::Round((Get-Item $outFile).Length / 1MB, 1)
        Write-Host ("  [段 {0}] {1} 帧 -> seg{0:D2}.mp4  {2} MB" -f $index, $frames.Count, $mb)
        return $outFile
    }
}

while (((Get-Date) - $started).TotalSeconds -lt $TotalSeconds) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $remote = "/sdcard/rec_$frameIdx.png"
    $local = Join-Path $tmp ("f{0:D5}.png" -f $frameIdx)
    # exec-out 比写盘再 pull 还慢（字节流传输开销），所以走落盘 + pull。
    # 不在循环里 rm：每次多一次 shell 往返约 100ms，叠到 20 分钟就是 140 秒浪费。
    # 改为每段结束时在手机上一次清完。
    & $adb shell "screencap -d $Vid $remote" 2>&1 | Out-Null
    & $adb pull $remote $local 2>&1 | Out-Null
    if (Test-Path $local) { $segFrames += $local }
    $frameIdx++

    if (((Get-Date) - $segmentStart).TotalSeconds -ge $SegmentSeconds) {
        Compose-Segment $segFrames $segIdx
        & $adb shell "rm -f /sdcard/rec_*.png" 2>&1 | Out-Null
        $segIdx++
        $segFrames = @()
        $segmentStart = Get-Date
    }

    $elapsed = $sw.ElapsedMilliseconds
    if ($elapsed -lt $IntervalMs) { Start-Sleep -Milliseconds ($IntervalMs - $elapsed) }
}

if ($segFrames.Count -gt 0) {
    Compose-Segment $segFrames $segIdx
    $segIdx++
}

Write-Host ''
Write-Host "[rec] 完成，共 $segIdx 段，$frameIdx 帧"
Get-ChildItem $OutDir -Filter seg*.mp4 | ForEach-Object {
    "  {0}  {1} MB" -f $_.Name, [math]::Round($_.Length / 1MB, 1)
}
