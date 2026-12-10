param(
    [int]$Minutes = 20
)
$ErrorActionPreference = 'Continue'
$adb = 'C:\Users\mcxia\AppData\Local\Android\Sdk\platform-tools\adb.exe'
$root = 'D:\Work\PetitMeow\logs'
New-Item -ItemType Directory -Force -Path $root | Out-Null
$base = 'http://127.0.0.1:18421/mcp'
$hdr = @{ Authorization = 'Bearer e77a0e9dbd581c30ec57925008ea19026a050810bc61b46546405371b989341b'; 'Content-Type' = 'application/json' }

function MC([string]$name, [string]$argsJson = '{}') {
    $body = '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"' + $name + '","arguments":' + $argsJson + '}}'
    try {
        $r = Invoke-WebRequest -Uri $base -Method Post -Headers $hdr -Body $body -TimeoutSec 120
        $c = $r.Content
        if ($c -match '(?s)data:\s*(\{.*\})') { $c = $Matches[1] }
        return $c
    } catch { return "ERR: $($_.Exception.Message)" }
}

$tl = Join-Path $root 'speed-run.log'
Remove-Item $tl -ErrorAction SilentlyContinue

# 每行一条，最后用正则汇总：上鱼 / 抛竿 / 鱼影 / 掉头 / 沙滩守护
function Note([string]$s) {
    "[$(Get-Date -Format 'HH:mm:ss')] $s" | Out-File $tl -Append -Encoding utf8
}

Note '断言: 直接取当前游戏画面，确认没有崩溃残留'
$shot = & $adb shell 'dumpsys SurfaceFlinger --display-id' 2>&1 | Select-String 'Virtual'
Note "虚拟屏: $($shot.Line.Trim())"

Note 'start PetitCoastalFishing'
MC 'start_task' '{"task":"PetitCoastalFishing","timeout_seconds":1800}' | Out-Null

$maxTicks = $Minutes * 2
for ($i = 1; $i -le $maxTicks; $i++) {
    Start-Sleep -Seconds 30
    $raw = MC 'get_task_status' '{"log_limit":50}'
    if ($raw -match '^ERR') { Note "t$i MCP离线: $raw"; continue }
    try {
        $j = ($raw | ConvertFrom-Json).result.content[0].text | ConvertFrom-Json
    } catch { Note "t$i 解析失败"; continue }
    $phase = $j.phase
    $prog = $j.recent_logs | Where-Object { $_ -match '巡海推进中' } | Select-Object -Last 1
    $guard = ($j.recent_logs | Where-Object { $_ -match '沙滩守护|改朝海侧|向海侧横移|离海岸' }).Count
    Note "t$i phase=$phase guard=$guard | $prog"
    if ($phase -eq 'idle' -and $i -gt 2) { Note '任务自行结束或崩溃，停止轮询'; break }
}
MC 'stop_task' | Out-Null
Note 'dumped'

# 把最终统计单独抓一份，避免日志被后续轮次冲掉
$final = MC 'get_task_status' '{"log_limit":400}'
$final | Out-File (Join-Path $root 'speed-final-raw.json') -Encoding utf8
Note 'DONE'
