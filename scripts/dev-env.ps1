#Requires -Version 7.0
<#
.SYNOPSIS
    本地开发与真机调试脚本共享的环境探测辅助函数（仅限按需 dot-source）。
.DESCRIPTION
    提供仓库根目录推导、local.properties 解析、MCP 调试 Bearer Token 安全读取，
    以及 adb / ffmpeg / gradle 等工具路径自动探测，避免在仓库脚本中硬编码凭据或个人绝对路径。
#>

function Resolve-PetitRepoRoot {
    param(
        [string]$ScriptDir = $PSScriptRoot
    )
    if ([string]::IsNullOrWhiteSpace($ScriptDir)) {
        throw "无法推导仓库根目录：ScriptDir 为空。"
    }
    return (Resolve-Path (Join-Path $ScriptDir '..')).Path
}

function ConvertFrom-JavaPropertiesValue {
    param([string]$Raw)
    if ($null -eq $Raw) { return '' }
    $sb = [System.Text.StringBuilder]::new($Raw.Length)
    $i = 0
    while ($i -lt $Raw.Length) {
        $ch = $Raw[$i]
        if ($ch -eq '\' -and ($i + 1) -lt $Raw.Length) {
            $next = $Raw[$i + 1]
            switch ($next) {
                'n' { [void]$sb.Append("`n") }
                'r' { [void]$sb.Append("`r") }
                't' { [void]$sb.Append("`t") }
                default { [void]$sb.Append($next) }
            }
            $i += 2
            continue
        }
        [void]$sb.Append($ch)
        $i++
    }
    return $sb.ToString()
}

function Read-PetitLocalProperties {
    param(
        [Parameter(Mandatory)][string]$RepoRoot
    )
    $map = @{}
    $propsPath = Join-Path $RepoRoot 'local.properties'
    if (-not (Test-Path -LiteralPath $propsPath -PathType Leaf)) {
        return $map
    }

    foreach ($line in Get-Content -LiteralPath $propsPath -Encoding UTF8) {
        $trimmed = $line.Trim()
        if ([string]::IsNullOrEmpty($trimmed) -or $trimmed.StartsWith('#') -or $trimmed.StartsWith('!')) {
            continue
        }
        # Java .properties 以首个未转义的 '=' 或 ':' 分隔键值
        $sepIdx = -1
        $escaped = $false
        for ($i = 0; $i -lt $trimmed.Length; $i++) {
            $ch = $trimmed[$i]
            if ($escaped) {
                $escaped = $false
                continue
            }
            if ($ch -eq '\') {
                $escaped = $true
                continue
            }
            if ($ch -eq '=' -or $ch -eq ':') {
                $sepIdx = $i
                break
            }
        }
        if ($sepIdx -le 0) {
            continue
        }
        $key = (ConvertFrom-JavaPropertiesValue -Raw $trimmed.Substring(0, $sepIdx)).Trim()
        $val = (ConvertFrom-JavaPropertiesValue -Raw $trimmed.Substring($sepIdx + 1).TrimStart())
        if (-not [string]::IsNullOrEmpty($key)) {
            $map[$key] = $val
        }
    }
    return $map
}

function Resolve-PetitMcpToken {
    <#
    .SYNOPSIS
        按固定优先级安全读取 MCP 调试 Bearer Token，缺密或格式非法时立即报错（绝不回显原值）。
    .DESCRIPTION
        读取顺序：
        1. $env:PETITMEOW_MCP_TOKEN
        2. $env:PETIT_MCP_DEBUG_TOKEN
        3. <RepoRoot>/local.properties 中的 petit.mcp.debug.token
    #>
    param(
        [Parameter(Mandatory)][string]$RepoRoot
    )

    $candidate = ''
    $source = ''

    if (-not [string]::IsNullOrWhiteSpace($env:PETITMEOW_MCP_TOKEN)) {
        $candidate = $env:PETITMEOW_MCP_TOKEN.Trim()
        $source = 'env:PETITMEOW_MCP_TOKEN'
    } elseif (-not [string]::IsNullOrWhiteSpace($env:PETIT_MCP_DEBUG_TOKEN)) {
        $candidate = $env:PETIT_MCP_DEBUG_TOKEN.Trim()
        $source = 'env:PETIT_MCP_DEBUG_TOKEN'
    } else {
        $props = Read-PetitLocalProperties -RepoRoot $RepoRoot
        if ($props.ContainsKey('petit.mcp.debug.token') -and -not [string]::IsNullOrWhiteSpace($props['petit.mcp.debug.token'])) {
            $candidate = $props['petit.mcp.debug.token'].Trim()
            $source = 'local.properties(petit.mcp.debug.token)'
        }
    }

    if ([string]::IsNullOrEmpty($candidate)) {
        throw '未找到 MCP Bearer Token：请设置环境变量 PETITMEOW_MCP_TOKEN 或 PETIT_MCP_DEBUG_TOKEN，或在仓库根目录 local.properties 中配置 petit.mcp.debug.token。'
    }
    # 与 app/build.gradle.kts 及 scripts/mcp/petitmeow_mcp_proxy.py 保持一致，异常消息绝不回显 Token 明文
    if ($candidate -notmatch '^[0-9a-f]{64}$') {
        throw "MCP Bearer Token 格式非法（来源=$source, 长度=$($candidate.Length)）：要求 64 位小写十六进制字符。"
    }
    return $candidate
}

function Resolve-PetitAdbPath {
    <#
    .SYNOPSIS
        自动探测 adb 可执行文件路径。
    .DESCRIPTION
        探测顺序：显式参数 -> Get-Command adb -> ANDROID_HOME / ANDROID_SDK_ROOT ->
        local.properties(sdk.dir) -> 平台默认 Android SDK 路径。
    #>
    param(
        [Parameter(Mandatory)][string]$RepoRoot,
        [string]$ExplicitAdb = ''
    )

    if (-not [string]::IsNullOrWhiteSpace($ExplicitAdb)) {
        $trimmed = $ExplicitAdb.Trim()
        if (Test-Path -LiteralPath $trimmed -PathType Leaf) {
            return (Resolve-Path -LiteralPath $trimmed).Path
        }
        $explicitCmd = Get-Command -Name $trimmed -ErrorAction SilentlyContinue
        if ($explicitCmd) {
            return $explicitCmd.Source
        }
        throw "显式指定的 adb 不存在或不可执行：$trimmed"
    }

    $fromPath = Get-Command -Name 'adb' -ErrorAction SilentlyContinue
    if ($fromPath -and -not [string]::IsNullOrWhiteSpace($fromPath.Source)) {
        return $fromPath.Source
    }

    $adbExeName = if ($IsWindows) { 'adb.exe' } else { 'adb' }
    $sdkCandidates = New-Object System.Collections.Generic.List[string]
    if (-not [string]::IsNullOrWhiteSpace($env:ANDROID_HOME)) {
        $sdkCandidates.Add($env:ANDROID_HOME.Trim())
    }
    if (-not [string]::IsNullOrWhiteSpace($env:ANDROID_SDK_ROOT)) {
        $sdkCandidates.Add($env:ANDROID_SDK_ROOT.Trim())
    }
    $props = Read-PetitLocalProperties -RepoRoot $RepoRoot
    if ($props.ContainsKey('sdk.dir') -and -not [string]::IsNullOrWhiteSpace($props['sdk.dir'])) {
        $sdkCandidates.Add($props['sdk.dir'].Trim())
    }
    if ($IsWindows -and -not [string]::IsNullOrWhiteSpace($env:LOCALAPPDATA)) {
        $sdkCandidates.Add((Join-Path $env:LOCALAPPDATA 'Android' 'Sdk'))
    } elseif (-not [string]::IsNullOrWhiteSpace($HOME)) {
        $sdkCandidates.Add((Join-Path $HOME 'Android' 'Sdk'))
    }

    foreach ($sdkDir in $sdkCandidates) {
        $cand = Join-Path $sdkDir 'platform-tools' $adbExeName
        if (Test-Path -LiteralPath $cand -PathType Leaf) {
            return (Resolve-Path -LiteralPath $cand).Path
        }
    }

    throw '未找到 adb 可执行文件：请将 platform-tools 加入 PATH、设置 ANDROID_HOME/ANDROID_SDK_ROOT，或在 local.properties 中配置 sdk.dir。'
}

function Resolve-PetitExecutable {
    param(
        [Parameter(Mandatory)][string]$Name,
        [string]$ExplicitPath = ''
    )

    if (-not [string]::IsNullOrWhiteSpace($ExplicitPath)) {
        $trimmed = $ExplicitPath.Trim()
        if (Test-Path -LiteralPath $trimmed -PathType Leaf) {
            return (Resolve-Path -LiteralPath $trimmed).Path
        }
        $cmd = Get-Command -Name $trimmed -ErrorAction SilentlyContinue
        if ($cmd) {
            return $cmd.Source
        }
        throw "显式指定的 $Name 不存在或不可执行：$trimmed"
    }

    $found = Get-Command -Name $Name -ErrorAction SilentlyContinue
    if ($found -and -not [string]::IsNullOrWhiteSpace($found.Source)) {
        return $found.Source
    }
    throw "未在 PATH 中找到 $Name，请先安装或通过参数显式指定路径。"
}
