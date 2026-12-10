param(
    [int]$Minutes = 12,
    [int]$ShotSeconds = 45
)
$ErrorActionPreference = 'Continue'
$adb = 'C:\Users\mcxia\AppData\Local\Android\Sdk\platform-tools\adb.exe'
$root = 'D:\Work\PetitMeow\logs'
$shots = Join-Path $root 'screens'
New-Item -ItemType Directory -Force -Path $shots | Out-Null
$base = 'http://127.0.0.1:18421/mcp'
$hdr = @{ Authorization = 'Bearer e77a0e9dbd581c30ec57925008ea19026a050810bc61b46546405371b989341b'; 'Content-Type' = 'application/json' }

$Vid = $null
$sf = & $adb shell 'dumpsys SurfaceFlinger --display-id' 2>&1
$line = $sf | Select-String 'Virtual' | Select-Object -First 1
if ($line -match 'Display\s+(\d+)') { $Vid = $Matches[1] }
if (-not $Vid) { throw '未找到虚拟屏' }
Write-Host "[test] 虚拟屏 $Vid"

function MC([string]$name, [string]$argsJson = '{}') {
    $body = '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"' + $name + '","arguments":' + $argsJson + '}}'
    try {
        $r = Invoke-WebRequest -Uri $base -Method Post -Headers $hdr -Body $body -TimeoutSec 120
        $c = $r.Content
        if ($c -match '(?s)data:\s*(\{.*\})') { $c = $Matches[1] }
        return $c
    } catch { return "ERR: $($_.Exception.Message)" }
}

# 每轮日志快照追加到一份时间线文件，崩溃时也能看到最后一刻的状态。
$timeline = Join-Path $root 'timeline.log'
Remove-Item $timeline -ErrorAction SilentlyContinue
function Note([string]$s) {
    $t = Get-Date -Format 'HH:mm:ss'
    "[$t] $s" | Tee-Object -FilePath $timeline -Append
}

Note "启动海钓"
$start = MC 'start_task' '{"task":"PetitCoastalFishing","timeout_seconds":1800}'
Note "start_task -> $($start.Substring(0, [Math]::Min(120, $start.Length)))"

$deadline = (Get-Date).AddMinutes($Minutes)
$shotNo = 0
$lastFrames = -1
while ((Get-Date) -lt $deadline) {
    Start-Sleep -Seconds $ShotSeconds
    $shotNo++
    $name = 'shot{0:D3}.png' -f $shotNo
    $remote = "/sdcard/$name"
    & $adb shell "screencap -d $Vid $remote" 2>&1 | Out-Null
    & $adb pull $remote (Join-Path $shots $name) 2>&1 | Out-Null
    & $adb shell "rm -f $remote" 2>&1 | Out-Null
    $kb = if (Test-Path (Join-Path $shots $name)) { [math]::Round((Get-Item (Join-Path $shots $name)).Length / 1KB) } else { 0 }

    $raw = MC 'get_task_status' '{"log_limit":30}'
    $phase = 'unknown'; $logs = @()
    if ($raw -notmatch '^ERR') {
        try {
            $j = ($raw | ConvertFrom-Json).result.content[0].text | ConvertFrom-Json
            $phase = $j.phase
            $logs = $j.recent_logs
        } catch { $phase = 'parse-fail' }
    }
    $interesting = $logs | Where-Object { $_ -match '上鱼|抛竿|鱼影|掉头|沙滩守护|离海岸|改朝海侧|崩溃|异常|失败' } | Select-Object -Last 4
    Note "$name ($kb KB) phase=$phase"
    foreach ($l in $interesting) { Note "    $l" }
    if ($phase -eq 'idle' -and $shotNo -gt 2) { Note '任务已停止，提前结束'; break }
}

Note "测试结束，停止任务"
MC 'stop_task' | Out-Null
