<#
.SYNOPSIS
    打包 PetitMeow 标准 MAA Project Interface V2 独立资源包（.zip 与 .sha256）。
.DESCRIPTION
    从仓库 resource/（PI 根）组装与 App 内置 assets/pi.zip 完全同构的离线资源包，
    并随包附带 LICENSE、THIRD_PARTY_NOTICES.md 与 licenses/ 下的第三方许可文件。
    所有 zip 条目强制使用正斜杠 '/'，严格排除 .git / overrides / __pycache__，
    并在打包前阻止 4 张 PC 键帽图与 1B 占位 empty.png 混入，同时校验模型 SHA-256。
.PARAMETER OutDir
    输出目录（默认 dist，相对仓库根目录；支持绝对路径）。
.PARAMETER IncludeModels
    是否包含 ONNX 模型文件（默认 $true）。
.PARAMETER NoModels
    生成精简版资源包（排除 resource/model/**/*.onnx，输出 *-lite.zip），优先级高于 -IncludeModels。
.PARAMETER ModelsFp32
    仅打包可选高精度 FP32/FP16 视觉模型扩展包（输出 PetitMeow-models-fp32-v<ver>.zip，内部按 overrides/model/... 组织；需手动解压合并至应用数据目录 pi/ 下，勿通过应用内“导入资源包”选择）。
.PARAMETER VerifyOnly
    仅校验资产完整性、排除项与模型 SHA-256，不写出 zip 文件。
.EXAMPLE
    pwsh -NoProfile -File scripts/build-resource-pack.ps1
    pwsh -NoProfile -File scripts/build-resource-pack.ps1 -NoModels
    pwsh -NoProfile -File scripts/build-resource-pack.ps1 -ModelsFp32
    pwsh -NoProfile -File scripts/build-resource-pack.ps1 -OutDir dist -IncludeModels:$false
#>
[CmdletBinding()]
param(
    [string]$OutDir = "dist",
    [bool]$IncludeModels = $true,
    [switch]$NoModels,
    [switch]$Hotfix,
    [string]$HotfixVersion = "",
    [switch]$ModelHotfix,
    [ValidateSet("all", "fishing", "woodcutting", "explore", "ocr")]
    [string]$ModelGroup = "all",
    [string[]]$ModelIds = @(),
    [switch]$IncludeFp32Models,
    [switch]$ModelsFp32,
    [ValidateSet("all", "720p", "1080p")]
    [string]$Baseline = "all",
    [string]$Ed25519PrivateKeyPath = "",
    [string]$Ed25519KeyId = "",
    [switch]$VerifyOnly
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

# 禁止在 Windows PowerShell 5.1 下运行，避免无 BOM UTF-8 中文编码异常
if ($PSVersionTable.PSVersion.Major -lt 7) {
    throw "请使用 PowerShell 7+ (pwsh) 运行本脚本，当前版本为 $($PSVersionTable.PSVersion)。"
}

$exclusiveModes = @(@($NoModels.IsPresent, $Hotfix.IsPresent, $ModelHotfix.IsPresent, $ModelsFp32.IsPresent) | Where-Object { $_ })
if ($exclusiveModes.Count -gt 1) {
    throw "参数冲突：-NoModels、-Hotfix、-ModelHotfix、-ModelsFp32 不能同时指定。"
}

# 与 petitmeow.pi-profile.yaml exclude 保持严格一致：标准主力包仅内置 9 份现役 INT8 视觉（内陆分割已收口为 v7 + 砍树点分割 + 低视角五类分割）+ 2 份 FP16-B OCR，
# 下列 9 份可选高精度 FP32/FP16 视觉模型移至独立扩展包 PetitMeow-models-fp32-v<ver>.zip（手动解压合并至 pi/ 下生成 overrides/model/，勿经应用内「导入资源包」选择）
$fp32VisualModels = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
foreach ($m in @(
    "resource/model/coastal/coastal_seg.onnx",
    "resource/model/coastal/beach_seg.onnx",
    "resource/model/coastal/reticle_cls.onnx",
    "resource/model/inland/inland_seg_v7.onnx",
    "resource/model/tree/chop_tile_seg.onnx",
    "resource/model/tree/chop_viewgen_seg.onnx",
    "resource/model/detect/fishing/fish_det.onnx",
    "resource/model/detect/beachcombing/beachcombing_det.onnx",
    "resource/model/detect/beachcombing/beachcombing_det_crop.onnx"
)) {
    [void]$fp32VisualModels.Add($m)
}

$withModels = $IncludeModels -and (-not $NoModels.IsPresent) -and (-not $Hotfix.IsPresent) -and (-not $ModelHotfix.IsPresent) -and (-not $ModelsFp32.IsPresent)
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$piRoot = Join-Path $repoRoot "resource"
$manifestPath = Join-Path $piRoot "manifest.json"
$interfacePath = Join-Path $piRoot "interface.json"

if (-not (Test-Path -LiteralPath $interfacePath -PathType Leaf)) {
    throw "缺少 interface.json：$interfacePath"
}
if (-not (Test-Path -LiteralPath $manifestPath -PathType Leaf)) {
    throw "缺少 manifest.json：$manifestPath"
}

$manifest = Get-Content -LiteralPath $manifestPath -Raw -Encoding utf8 | ConvertFrom-Json
$version = [string]$manifest.version
if ([string]::IsNullOrWhiteSpace($version)) {
    throw "manifest.json 缺少有效的 version 字段。"
}

function Invoke-SignHotfixManifest {
    param([Parameter(Mandatory = $true)][ValidateSet("hotfix", "model")][string]$Kind, [Parameter(Mandatory = $true)][string]$ManifestPath)
    $useKeyFile = -not [string]::IsNullOrWhiteSpace($Ed25519PrivateKeyPath)
    $useKeyEnv = (-not $useKeyFile) -and (-not [string]::IsNullOrWhiteSpace($env:PETIT_HOTFIX_ED25519_PRIVATE_KEY))
    if (-not $useKeyFile -and -not $useKeyEnv) { return }
    $resolvedKeyId = if (-not [string]::IsNullOrWhiteSpace($Ed25519KeyId)) { $Ed25519KeyId.Trim() } elseif (-not [string]::IsNullOrWhiteSpace($env:PETIT_HOTFIX_ED25519_KEY_ID)) { $env:PETIT_HOTFIX_ED25519_KEY_ID.Trim() } else { "v1" }
    $signScript = Join-Path $PSScriptRoot "sign_manifest.py"
    if (-not (Test-Path -LiteralPath $signScript -PathType Leaf)) { throw "缺少清单签名脚本：$signScript" }
    $pyCmd = if ($IsWindows) { Get-Command python -ErrorAction SilentlyContinue } else { Get-Command python3 -ErrorAction SilentlyContinue }
    if ($null -eq $pyCmd) { $pyCmd = if ($IsWindows) { Get-Command python3 -ErrorAction SilentlyContinue } else { Get-Command python -ErrorAction SilentlyContinue } }
    if ($null -eq $pyCmd) { throw "需要 Python 3 运行 $signScript 以签名热更新清单。" }
    $signArgs = @($signScript, "--kind", $Kind, "--manifest", $ManifestPath, "--key-id", $resolvedKeyId)
    if ($useKeyFile) {
        if (-not (Test-Path -LiteralPath $Ed25519PrivateKeyPath -PathType Leaf)) { throw "Ed25519 私钥文件不存在：$Ed25519PrivateKeyPath" }
        $signArgs += @("--private-key-file", $Ed25519PrivateKeyPath)
    } else {
        $signArgs += @("--private-key-env", "PETIT_HOTFIX_ED25519_PRIVATE_KEY")
    }
    & $pyCmd.Source @signArgs
    if ($LASTEXITCODE -ne 0) { throw "Ed25519 签名失败（kind=$Kind, exit=$LASTEXITCODE）。" }
}

# 独立模型热更打包模式（-ModelHotfix）：支持单模型（-ModelIds）与按组分批（-ModelGroup）生成
# petitmeow-models-manifest-v<ver>.json 与 petitmeow-model-pack-<scope>-v<ver>.zip + .sha256
if ($ModelHotfix.IsPresent) {
    $cmakeListsPath = Join-Path $repoRoot "agent" "CMakeLists.txt"
    $cmakeText = Get-Content -LiteralPath $cmakeListsPath -Raw -Encoding utf8
    $abiMatches = [regex]::Matches($cmakeText, 'PETIT_ABI_LAYOUT_REV=(\d+)')
    $abiSet = [System.Collections.Generic.HashSet[string]]::new()
    foreach ($m in $abiMatches) { [void]$abiSet.Add($m.Groups[1].Value) }
    if ($abiSet.Count -ne 1) {
        throw "无法从 agent/CMakeLists.txt 解析唯一的 PETIT_ABI_LAYOUT_REV"
    }
    $minAbiRev = [long](@($abiSet)[0])
    $resolvedModelVer = if ([string]::IsNullOrWhiteSpace($HotfixVersion)) { $version } else { $HotfixVersion.Trim() }

    $requestedIds = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($rawId in $ModelIds) {
        foreach ($part in ($rawId -split ',')) {
            $trimmed = $part.Trim()
            if (-not [string]::IsNullOrWhiteSpace($trimmed)) { [void]$requestedIds.Add($trimmed) }
        }
    }

    $catalogEntries = [System.Collections.Generic.List[object]]::new()
    foreach ($m in $manifest.models) {
        $relPath = ([string]$m.path).Replace('\', '/')
        if (-not $relPath.StartsWith("resource/model/", [StringComparison]::OrdinalIgnoreCase)) {
            continue
        }
        $isFp32Opt = $fp32VisualModels.Contains($relPath)
        if ($isFp32Opt -and (-not $IncludeFp32Models.IsPresent) -and $requestedIds.Count -eq 0) {
            continue
        }
        $modelRel = $relPath.Substring("resource/model/".Length)
        $modelId = [IO.Path]::GetFileNameWithoutExtension($modelRel)
        if ($modelRel.StartsWith("ocr/", [StringComparison]::OrdinalIgnoreCase)) {
            $modelId = "ocr_" + $modelId
            $group = "ocr"
        } elseif ($modelRel.StartsWith("tree/", [StringComparison]::OrdinalIgnoreCase)) {
            $group = "woodcutting"
        } elseif ($modelRel.StartsWith("detect/beachcombing/", [StringComparison]::OrdinalIgnoreCase)) {
            $group = "explore"
        } else {
            $group = "fishing"
        }
        $precision = if ($modelRel.EndsWith("_int8.onnx", [StringComparison]::OrdinalIgnoreCase)) {
            "int8"
        } elseif ($modelRel.EndsWith(".txt", [StringComparison]::OrdinalIgnoreCase)) {
            "dict"
        } elseif ($group -eq "ocr") {
            "fp16"
        } else {
            "fp32"
        }

        if ($requestedIds.Count -gt 0 -and (-not $requestedIds.Contains($modelId)) -and (-not $requestedIds.Contains([string]$m.role))) {
            continue
        }
        if ($requestedIds.Count -eq 0 -and $ModelGroup -ne "all" -and $group -ne $ModelGroup) {
            continue
        }

        $diskPath = Join-Path $piRoot ($relPath -replace '/', [IO.Path]::DirectorySeparatorChar)
        if (-not (Test-Path -LiteralPath $diskPath -PathType Leaf)) {
            throw "缺少模型文件：$relPath ($diskPath)"
        }
        $actualSha = (Get-FileHash -LiteralPath $diskPath -Algorithm SHA256).Hash.ToLowerInvariant()
        $expectedSha = ([string]$m.sha256).ToLowerInvariant()
        if ($actualSha -ne $expectedSha) {
            throw "模型 SHA-256 与 manifest.json 不一致 [$relPath]：期望 $expectedSha，实测 $actualSha"
        }
        $fi = Get-Item -LiteralPath $diskPath
        $catalogEntries.Add([ordered]@{
            id                = $modelId
            role              = [string]$m.role
            group             = $group
            path              = "model/$modelRel"
            precision         = $precision
            version           = $resolvedModelVer
            size              = $fi.Length
            sha256            = $actualSha
            min_agent_abi_rev = $minAbiRev
            asset_name        = "petitmeow-model-$modelId-v$resolvedModelVer" + [IO.Path]::GetExtension($modelRel)
            _diskPath         = $diskPath
        })
    }

    if ($catalogEntries.Count -eq 0) {
        throw "未匹配到任何可打包的模型条目（ModelGroup=$ModelGroup, ModelIds=$($ModelIds -join ',')）。"
    }

    $scopeTag = if ($requestedIds.Count -eq 1) {
        "single-" + (@($catalogEntries)[0].id)
    } elseif ($requestedIds.Count -gt 1) {
        "batch-$($catalogEntries.Count)"
    } else {
        $ModelGroup
    }

    if ($VerifyOnly.IsPresent) {
        Write-Host "[OK] 校验通过（模式：模型热更包[$scopeTag]，共 $($catalogEntries.Count) 个模型条目）。"
        exit 0
    }

    $resolvedOutDir = if ([IO.Path]::IsPathRooted($OutDir)) { $OutDir } else { Join-Path $repoRoot $OutDir }
    New-Item -ItemType Directory -Path $resolvedOutDir -Force | Out-Null
    $utf8NoBom = [System.Text.UTF8Encoding]::new($false)
    $verTag = $resolvedModelVer -replace '[^0-9A-Za-z._+-]', '-'

    $publicModels = @($catalogEntries | ForEach-Object {
        [ordered]@{
            id                = $_.id
            role              = $_.role
            group             = $_.group
            path              = $_.path
            precision         = $_.precision
            version           = $_.version
            size              = $_.size
            sha256            = $_.sha256
            min_agent_abi_rev = $_.min_agent_abi_rev
            asset_name        = $_.asset_name
        }
    })
    $manifestObj = [ordered]@{
        schema_version    = 1
        version           = $resolvedModelVer
        min_agent_abi_rev = $minAbiRev
        scope             = $scopeTag
        models            = $publicModels
    }
    $manifestJson = (($manifestObj | ConvertTo-Json -Depth 8) -replace "`r`n", "`n") + "`n"
    $manifestOutPath = Join-Path $resolvedOutDir "petitmeow-models-manifest-v$verTag.json"
    [IO.File]::WriteAllText($manifestOutPath, $manifestJson, $utf8NoBom)
    Invoke-SignHotfixManifest -Kind "model" -ManifestPath $manifestOutPath
    $signedModelManifestBytes = [IO.File]::ReadAllBytes($manifestOutPath)

    Add-Type -AssemblyName System.IO.Compression
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $packZipName = "petitmeow-model-pack-$scopeTag-v$verTag.zip"
    $packZipPath = Join-Path $resolvedOutDir $packZipName
    if (Test-Path -LiteralPath $packZipPath) { Remove-Item -LiteralPath $packZipPath -Force }
    $zipArchive = [System.IO.Compression.ZipFile]::Open($packZipPath, [System.IO.Compression.ZipArchiveMode]::Create)
    try {
        $metaEntry = $zipArchive.CreateEntry("model-pack.json", [System.IO.Compression.CompressionLevel]::Optimal)
        $ms = $metaEntry.Open()
        try { $ms.Write($signedModelManifestBytes, 0, $signedModelManifestBytes.Length) } finally { $ms.Dispose() }

        foreach ($entry in $catalogEntries) {
            [void][System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                $zipArchive,
                [string]$entry._diskPath,
                [string]$entry.path,
                [System.IO.Compression.CompressionLevel]::Optimal
            )
        }
    } finally {
        $zipArchive.Dispose()
    }
    $packSha = (Get-FileHash -LiteralPath $packZipPath -Algorithm SHA256).Hash.ToLowerInvariant()
    $packShaPath = "$packZipPath.sha256"
    [IO.File]::WriteAllText($packShaPath, "$packSha  $packZipName`n", $utf8NoBom)
    $packMiB = [Math]::Round((Get-Item -LiteralPath $packZipPath).Length / 1MB, 2)
    Write-Host "[OK] 已生成模型热更清单：$manifestOutPath（$($catalogEntries.Count) 项）"
    Write-Host "[OK] 已生成模型热更包：$packZipPath ($packMiB MiB) SHA-256=$packSha"
    exit 0
}

# 1. 双重防线：禁止 PC 键帽图与无效 1B empty.png 混入资源包（同时校验 720P 与 1080P 资源层）
$forbiddenImages = @(
    "resource/image/fishing/tool_tab.png",
    "resource/image/exploration/food_z_key.png",
    "resource/image/exploration/interact_f.png",
    "resource/image/exploration/cook_skip_esc.png",
    "resource/image/empty.png",
    "resource_1080p/image/fishing/tool_tab.png",
    "resource_1080p/image/exploration/food_z_key.png",
    "resource_1080p/image/exploration/interact_f.png",
    "resource_1080p/image/exploration/cook_skip_esc.png",
    "resource_1080p/image/empty.png"
)
foreach ($rel in $forbiddenImages) {
    $full = Join-Path $piRoot ($rel -replace '/', [IO.Path]::DirectorySeparatorChar)
    if (Test-Path -LiteralPath $full) {
        throw "检测到禁止打包的 PC 键帽或无效占位图：$rel"
    }
}

# 1b. 校验 1080P 叠加层（resource_1080p）全量模板数量与 1920x1080 锚点预设完整性
$hdDir = Join-Path $piRoot "resource_1080p"
if (-not (Test-Path -LiteralPath $hdDir -PathType Container)) {
    throw "缺少 1080P 资源目录：$hdDir"
}
$hdAnchorPath = Join-Path $hdDir "presets" "default_anchors.json"
if (-not (Test-Path -LiteralPath $hdAnchorPath -PathType Leaf)) {
    throw "缺少 1080P 锚点预设文件：$hdAnchorPath"
}
$hdAnchorObj = Get-Content -LiteralPath $hdAnchorPath -Raw -Encoding utf8 | ConvertFrom-Json
if ([double]$hdAnchorObj.ref_height -ne 1080.0 -or [int]$hdAnchorObj.ref_width -ne 1920) {
    throw "resource_1080p/presets/default_anchors.json 的基准分辨率必须为 1920x1080。"
}
$hdPngCount = @(Get-ChildItem -LiteralPath (Join-Path $hdDir "image") -Recurse -Filter "*.png" -File).Count
$expectedTplCount = [int]$manifest.templates.count
if ($hdPngCount -ne $expectedTplCount) {
    throw "resource_1080p/image PNG 模板数不匹配：期望 $expectedTplCount，实测 $hdPngCount"
}

# 2. 校验 interface.json 合法性及外链白名单红线（仅放行顶层 github 仓库地址与 telemetry.sentry.dsn，并强制零截图采样率）
$interfaceRaw = Get-Content -LiteralPath $interfacePath -Raw -Encoding utf8
$interfaceObj = $interfaceRaw | ConvertFrom-Json
if ([int]$interfaceObj.interface_version -ne 2) {
    throw "interface.json 的 interface_version 必须为 2。"
}
$githubUrlPattern = '^https://github\.com/[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$'
# 兼容自建遥测（pmk_<32位小写hex>）及标准 16..64 位 hex HTTPS DSN，严禁任意字符前缀与明文 HTTP
$sentryDsnPattern = '^https://(pmk_[0-9a-f]{32}|[0-9a-fA-F]{16,64})@([A-Za-z0-9._-]+)(?::(\d+))?/(\d+)$'

function Assert-ValidTelemetryBlock {
    param(
        [System.Text.Json.JsonElement]$Element
    )
    if ($Element.ValueKind -ne [System.Text.Json.JsonValueKind]::Object) {
        throw "interface.json 顶层 telemetry 字段必须为 JSON 对象。"
    }
    foreach ($prop in $Element.EnumerateObject()) {
        if ($prop.Name -match 'https?://') {
            throw "interface.json 键名禁止包含 http(s):// 外链 URL（字段：telemetry.$($prop.Name)）。"
        }
        if ($prop.Name -ne "sentry") {
            throw "interface.json 顶层 telemetry 仅允许包含 sentry 子对象（发现未知字段：telemetry.$($prop.Name)）。"
        }
        if ($prop.Value.ValueKind -ne [System.Text.Json.JsonValueKind]::Object) {
            throw "interface.json 字段 telemetry.sentry 必须为 JSON 对象。"
        }
        foreach ($sProp in $prop.Value.EnumerateObject()) {
            $childPath = "telemetry.sentry.$($sProp.Name)"
            if ($sProp.Name -match 'https?://') {
                throw "interface.json 键名禁止包含 http(s):// 外链 URL（字段：$childPath）。"
            }
            if ($sProp.Name -eq "dsn") {
                if ($sProp.Value.ValueKind -ne [System.Text.Json.JsonValueKind]::String) {
                    throw "interface.json 字段 telemetry.sentry.dsn 必须为字符串。"
                }
                $dsnVal = $sProp.Value.GetString()
                if (-not [string]::IsNullOrEmpty($dsnVal)) {
                    if ($dsnVal -notmatch $sentryDsnPattern) {
                        throw "interface.json 字段 telemetry.sentry.dsn 仅允许标准 HTTPS 采集密钥（pmk_<32-hex> 或 16..64 hex）DSN 格式。"
                    }
                    $dsnHost = $Matches[2].ToLowerInvariant()
                    $dsnPort = $Matches[3]
                    if ($dsnHost -eq "localhost" -or $dsnHost.EndsWith(".localhost") -or
                        $dsnHost.StartsWith("0.") -or $dsnHost.StartsWith("127.") -or
                        $dsnHost.StartsWith("169.254.") -or $dsnHost.StartsWith("10.") -or
                        $dsnHost.StartsWith("192.168.") -or
                        $dsnHost -match '^172\.(1[6-9]|2\d|3[01])\.' -or
                        $dsnHost -match '^100\.(6[4-9]|[7-9]\d|1[01]\d|12[0-7])\.' -or
                        $dsnHost.StartsWith(".") -or $dsnHost.EndsWith(".") -or $dsnHost.Contains("..")) {
                        throw "interface.json 字段 telemetry.sentry.dsn 禁止指向回环、内网或非法主机名。"
                    }
                    if (-not [string]::IsNullOrEmpty($dsnPort)) {
                        $portNum = [int]$dsnPort
                        if ($portNum -lt 1 -or $portNum -gt 65535) {
                            throw "interface.json 字段 telemetry.sentry.dsn 端口越界：$portNum"
                        }
                    }
                }
                continue
            }
            if ($sProp.Name -eq "failure_attachments_sample_rate") {
                $rateText = switch ($sProp.Value.ValueKind) {
                    ([System.Text.Json.JsonValueKind]::String) { $sProp.Value.GetString() }
                    ([System.Text.Json.JsonValueKind]::Number) { $sProp.Value.GetRawText() }
                    default { throw "interface.json 字段 telemetry.sentry.failure_attachments_sample_rate 必须为 `"0.0`"。" }
                }
                [double]$parsedRate = 0.0
                if (-not [double]::TryParse($rateText, [System.Globalization.NumberStyles]::Float, [System.Globalization.CultureInfo]::InvariantCulture, [ref]$parsedRate) -or $parsedRate -ne 0.0) {
                    throw "interface.json 强制零截图策略：telemetry.sentry.failure_attachments_sample_rate 必须为 0.0（实测：$rateText）。"
                }
                continue
            }
            Assert-NoDisallowedUrl -Element $sProp.Value -Path $childPath
        }
    }
}

function Assert-NoDisallowedUrl {
    param(
        [System.Text.Json.JsonElement]$Element,
        [string]$Path,
        [bool]$IsRoot = $false
    )
    switch ($Element.ValueKind) {
        ([System.Text.Json.JsonValueKind]::Object) {
            foreach ($prop in $Element.EnumerateObject()) {
                $childPath = if ($Path) { "$Path.$($prop.Name)" } else { $prop.Name }
                if ($prop.Name -match 'https?://') {
                    throw "interface.json 键名禁止包含 http(s):// 外链 URL（字段：$childPath）。"
                }
                if ($IsRoot -and $prop.Name -eq "github") {
                    if ($prop.Value.ValueKind -ne [System.Text.Json.JsonValueKind]::String -or
                        $prop.Value.GetString() -notmatch $githubUrlPattern) {
                        throw "interface.json 顶层 github 字段仅允许 https://github.com/<owner>/<repo> 格式。"
                    }
                    continue
                }
                if ($IsRoot -and $prop.Name -eq "telemetry") {
                    Assert-ValidTelemetryBlock -Element $prop.Value
                    continue
                }
                Assert-NoDisallowedUrl -Element $prop.Value -Path $childPath
            }
        }
        ([System.Text.Json.JsonValueKind]::Array) {
            $idx = 0
            foreach ($item in $Element.EnumerateArray()) {
                Assert-NoDisallowedUrl -Element $item -Path "${Path}[$idx]"
                $idx++
            }
        }
        ([System.Text.Json.JsonValueKind]::String) {
            if ($Element.GetString() -match 'https?://') {
                throw "interface.json 除顶层 github 仓库地址与 telemetry.sentry.dsn 外禁止包含 http(s):// 外链 URL（字段：$Path）。"
            }
        }
    }
}
$interfaceDoc = [System.Text.Json.JsonDocument]::Parse($interfaceRaw)
try {
    Assert-NoDisallowedUrl -Element $interfaceDoc.RootElement -Path "" -IsRoot $true
} finally {
    $interfaceDoc.Dispose()
}

# 3. 校验 manifest.json 中记录的模型 SHA-256，并记录当前变体实际包含与排除的 ONNX 清单
$includedManifestModels = [System.Collections.Generic.List[object]]::new()
$excludedOnnxModels = [System.Collections.Generic.List[string]]::new()
foreach ($model in $manifest.models) {
    $rel = [string]$model.path
    $isOnnx = $rel.EndsWith(".onnx", [StringComparison]::OrdinalIgnoreCase)
    if ((-not $withModels) -and (-not $ModelsFp32.IsPresent) -and $isOnnx) {
        $excludedOnnxModels.Add($rel)
        continue
    }
    if ($withModels -and (-not $ModelsFp32.IsPresent) -and $fp32VisualModels.Contains($rel)) {
        $excludedOnnxModels.Add($rel)
        continue
    }
    if ($ModelsFp32.IsPresent -and (-not $fp32VisualModels.Contains($rel))) {
        if ($isOnnx) {
            $excludedOnnxModels.Add($rel)
        }
        continue
    }
    $full = Join-Path $piRoot ($rel -replace '/', [IO.Path]::DirectorySeparatorChar)
    if (-not (Test-Path -LiteralPath $full -PathType Leaf)) {
        throw "缺少模型或字典文件：$full"
    }
    $actualHash = (Get-FileHash -LiteralPath $full -Algorithm SHA256).Hash.ToLowerInvariant()
    $expectedHash = ([string]$model.sha256).ToLowerInvariant()
    if ($actualHash -ne $expectedHash) {
        throw "模型 SHA-256 校验失败 [$rel]：期望 $expectedHash，实测 $actualHash"
    }
    $includedManifestModels.Add($model)
}

# 4. 收集待写入 zip 的 (条目名, 源文件路径) 列表，统一使用正斜杠 '/' 并排序保证可复现
$excludedSegments = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
foreach ($seg in @(".git", "overrides", "__pycache__", ".gradle", "node_modules", ".venv")) {
    [void]$excludedSegments.Add($seg)
}
$excludedNames = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
foreach ($name in @(".DS_Store", "Thumbs.db")) {
    [void]$excludedNames.Add($name)
}

$entries = [System.Collections.Generic.List[pscustomobject]]::new()

if ($ModelsFp32.IsPresent) {
    # 可选高精度 FP32 视觉扩展包：映射至 overrides/model/<subpath>，手动解压合并至应用数据目录 pi/ 即生效且不覆盖内置包
    foreach ($relModel in ($fp32VisualModels | Sort-Object)) {
        $srcPath = Join-Path $piRoot ($relModel -replace '/', [IO.Path]::DirectorySeparatorChar)
        if (-not (Test-Path -LiteralPath $srcPath -PathType Leaf)) {
            throw "缺少 FP32 扩展包视觉模型文件：$srcPath"
        }
        $overrideEntry = "overrides/" + $relModel.Substring("resource/".Length)
        $entries.Add([pscustomobject]@{
            EntryName  = $overrideEntry
            SourcePath = $srcPath
        })
    }
} else {
    $piFiles = Get-ChildItem -LiteralPath $piRoot -Recurse -File
    foreach ($file in $piFiles) {
        $relPath = [IO.Path]::GetRelativePath($piRoot, $file.FullName).Replace('\', '/')
        $segments = $relPath.Split('/')

        $skip = $false
        foreach ($seg in $segments) {
            if ($excludedSegments.Contains($seg)) {
                $skip = $true
                break
            }
        }
        if ($skip -or $excludedNames.Contains($file.Name)) {
            continue
        }

        # 按 -Baseline 过滤可选单基准包（默认 all 同时包含 720P 与 1080P 双基准资源层）
        if ($Baseline -eq "720p" -and $relPath.StartsWith("resource_1080p/", [StringComparison]::OrdinalIgnoreCase)) {
            continue
        }

        # 标准主力包排除重复的 9 份 FP32/FP16 视觉大模型（与 petitmeow.pi-profile.yaml 保持同构）
        if ($withModels -and $fp32VisualModels.Contains($relPath)) {
            continue
        }

        # 精简版排除 resource/model/**/*.onnx，但保留 keys.txt 与全部模板/Pipeline/锚点
        if ((-not $withModels) -and ($relPath -like "resource/model/*.onnx" -or $relPath -like "resource/model/*/*.onnx" -or ($relPath.StartsWith("resource/model/") -and $relPath.EndsWith(".onnx", [StringComparison]::OrdinalIgnoreCase)))) {
            continue
        }

        $entries.Add([pscustomobject]@{
            EntryName  = $relPath
            SourcePath = $file.FullName
        })
    }
}

# 随独立资源包附带完整开源许可与第三方声明（满足 AGPL/LGPL/Apache-2.0/MIT 独立分发要求），
# 并校验 resource/ 与 app/src/main/assets/legal/ 副本与仓库根文件逐字节一致，防止删减或漂移
$seenEntries = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
foreach ($existing in $entries) {
    [void]$seenEntries.Add($existing.EntryName)
}

$assetsLegalDir = Join-Path $repoRoot "app" "src" "main" "assets" "legal"
foreach ($rootDoc in @("LICENSE", "THIRD_PARTY_NOTICES.md")) {
    $docPath = Join-Path $repoRoot $rootDoc
    if (-not (Test-Path -LiteralPath $docPath -PathType Leaf)) {
        throw "缺少根目录许可文件：$docPath"
    }
    $rootHash = (Get-FileHash -LiteralPath $docPath -Algorithm SHA256).Hash.ToLowerInvariant()

    $piDocPath = Join-Path $piRoot $rootDoc
    if (-not (Test-Path -LiteralPath $piDocPath -PathType Leaf)) {
        throw "缺少 PI 目录许可副本（用于打包 pi.zip）：$piDocPath"
    }
    $piHash = (Get-FileHash -LiteralPath $piDocPath -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($piHash -ne $rootHash) {
        throw "许可副本与根目录不一致 [$rootDoc]：期望 $rootHash，实测 $piHash ($piDocPath)"
    }

    $assetDocPath = Join-Path $assetsLegalDir $rootDoc
    if (Test-Path -LiteralPath $assetsLegalDir -PathType Container) {
        if (-not (Test-Path -LiteralPath $assetDocPath -PathType Leaf)) {
            throw "缺少 APK 兜底许可副本：$assetDocPath"
        }
        $assetHash = (Get-FileHash -LiteralPath $assetDocPath -Algorithm SHA256).Hash.ToLowerInvariant()
        if ($assetHash -ne $rootHash) {
            throw "APK 兜底许可副本与根目录不一致 [$rootDoc]：期望 $rootHash，实测 $assetHash ($assetDocPath)"
        }
    }

    if ($seenEntries.Add($rootDoc)) {
        $entries.Add([pscustomobject]@{
            EntryName  = $rootDoc
            SourcePath = $docPath
        })
    }
}

$licensesDir = Join-Path $repoRoot "licenses"
if (Test-Path -LiteralPath $licensesDir -PathType Container) {
    foreach ($licFile in (Get-ChildItem -LiteralPath $licensesDir -Recurse -File)) {
        $relLic = "licenses/" + [IO.Path]::GetRelativePath($licensesDir, $licFile.FullName).Replace('\', '/')
        if ($seenEntries.Add($relLic)) {
            $entries.Add([pscustomobject]@{
                EntryName  = $relLic
                SourcePath = $licFile.FullName
            })
        }
    }
}

$sortedEntries = @($entries | Sort-Object -Property EntryName)
if ($sortedEntries.Count -eq 0) {
    throw "未收集到任何可打包的文件。"
}

# 校验打包条目与变体排除清单严格对齐，并按变体生成精确反映实际内容与排除 ONNX 的 pack manifest.json
$packManifestBytes = $null
if (-not $ModelsFp32.IsPresent) {
    $excludedOnnxSet = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($ex in $excludedOnnxModels) {
        [void]$excludedOnnxSet.Add($ex)
    }
    foreach ($item in $sortedEntries) {
        if ($excludedOnnxSet.Contains($item.EntryName)) {
            throw "变体排除的 ONNX 模型意外混入打包条目：$($item.EntryName)"
        }
    }
    $filteredModels = @($includedManifestModels | Where-Object { $seenEntries.Contains([string]$_.path) })
    foreach ($fm in $filteredModels) {
        if (-not $seenEntries.Contains([string]$fm.path)) {
            throw "pack manifest 声明的模型缺失于打包条目：$($fm.path)"
        }
    }

    $packVariant = if ($Hotfix.IsPresent) {
        if ($Baseline -eq "all") { "hotfix" } else { "$Baseline-hotfix" }
    } elseif ($Baseline -eq "all") {
        if ($withModels) { "standard" } else { "lite" }
    } else {
        if ($withModels) { $Baseline } else { "$Baseline-lite" }
    }

    # 深拷贝原始 manifest.json 节点并仅更新变体相关字段，绝不篡改 version
    $packManifestObj = Get-Content -LiteralPath $manifestPath -Raw -Encoding utf8 | ConvertFrom-Json -AsHashtable
    $packManifestObj["pack_variant"] = $packVariant
    $packManifestObj["models"] = $filteredModels
    $packManifestObj["excluded_models"] = @($excludedOnnxModels | Sort-Object)
    if ($Baseline -eq "720p" -and $packManifestObj.ContainsKey("pi_root_layout") -and $packManifestObj["pi_root_layout"] -is [System.Collections.IDictionary]) {
        $packManifestObj["pi_root_layout"].Remove("bundle_1080p")
    }
    $packManifestJson = (($packManifestObj | ConvertTo-Json -Depth 12) -replace "`r`n", "`n") + "`n"
    $packManifestBytes = [System.Text.UTF8Encoding]::new($false).GetBytes($packManifestJson)
}

$hotfixMetaBytes = $null
if ($Hotfix.IsPresent) {
    $cmakeListsPath = Join-Path $repoRoot "agent" "CMakeLists.txt"
    $cmakeText = Get-Content -LiteralPath $cmakeListsPath -Raw -Encoding utf8
    $abiMatches = [regex]::Matches($cmakeText, 'PETIT_ABI_LAYOUT_REV=(\d+)')
    $abiSet = [System.Collections.Generic.HashSet[string]]::new()
    foreach ($m in $abiMatches) { [void]$abiSet.Add($m.Groups[1].Value) }
    if ($abiSet.Count -ne 1) {
        throw "无法从 agent/CMakeLists.txt 解析唯一的 PETIT_ABI_LAYOUT_REV（匹配数：$($abiSet.Count)）"
    }
    $minAbiRev = [long](@($abiSet)[0])
    $resolvedHotfixVer = if ([string]::IsNullOrWhiteSpace($HotfixVersion)) { $version } else { $HotfixVersion.Trim() }

    $forbiddenHotfixExts = @(".onnx", ".so", ".dex", ".jar", ".apk", ".exe", ".sh", ".bat", ".cmd", ".ps1")
    $hotfixFiles = [System.Collections.Generic.List[object]]::new()
    foreach ($item in $sortedEntries) {
        $entryName = $item.EntryName.Replace('\', '/')
        $entryExt = [IO.Path]::GetExtension($entryName).ToLowerInvariant()
        if ($forbiddenHotfixExts -contains $entryExt) {
            throw "热更补丁包严禁携带模型或可执行文件：$entryName"
        }
        if ($null -ne $packManifestBytes -and $entryName -eq "manifest.json") {
            $shaObj = [System.Security.Cryptography.SHA256]::Create()
            try {
                $hHex = ([BitConverter]::ToString($shaObj.ComputeHash($packManifestBytes)) -replace '-', '').ToLowerInvariant()
            } finally {
                $shaObj.Dispose()
            }
            $hotfixFiles.Add([ordered]@{
                path   = $entryName
                size   = $packManifestBytes.Length
                sha256 = $hHex
            })
        } else {
            $fi = Get-Item -LiteralPath $item.SourcePath
            $hHex = (Get-FileHash -LiteralPath $item.SourcePath -Algorithm SHA256).Hash.ToLowerInvariant()
            $hotfixFiles.Add([ordered]@{
                path   = $entryName
                size   = $fi.Length
                sha256 = $hHex
            })
        }
    }

    $hotfixMetaObj = [ordered]@{
        schema_version               = 1
        hotfix_version               = $resolvedHotfixVer
        min_agent_abi_rev            = $minAbiRev
        required_custom_actions      = @()
        required_custom_recognitions = @()
        files                        = @($hotfixFiles)
    }
    $hotfixJson = (($hotfixMetaObj | ConvertTo-Json -Depth 8) -replace "`r`n", "`n") + "`n"
    $hotfixMetaBytes = [System.Text.UTF8Encoding]::new($false).GetBytes($hotfixJson)
}

$modeLabel = if ($ModelsFp32.IsPresent) { 'FP32高精度扩展包' } elseif ($Hotfix.IsPresent) { '轻量热更补丁包(无ONNX+hotfix.json)' } elseif ($withModels) { '标准主力版(INT8视觉+FP16-B OCR)' } else { '精简无模型版' }
if ($VerifyOnly.IsPresent) {
    Write-Host "[OK] 校验通过（模式：$modeLabel，共 $($sortedEntries.Count) 个条目，排除 ONNX：$($excludedOnnxModels.Count) 个）。"
    exit 0
}

$resolvedOutDir = if ([IO.Path]::IsPathRooted($OutDir)) { $OutDir } else { Join-Path $repoRoot $OutDir }
New-Item -ItemType Directory -Path $resolvedOutDir -Force | Out-Null

if ($null -ne $hotfixMetaBytes) {
    $tmpHotfixPath = Join-Path $resolvedOutDir (".hotfix-sign-" + [Guid]::NewGuid().ToString("N") + ".json")
    try {
        [IO.File]::WriteAllBytes($tmpHotfixPath, $hotfixMetaBytes)
        Invoke-SignHotfixManifest -Kind "hotfix" -ManifestPath $tmpHotfixPath
        $hotfixMetaBytes = [IO.File]::ReadAllBytes($tmpHotfixPath)
    } finally {
        if (Test-Path -LiteralPath $tmpHotfixPath) { Remove-Item -LiteralPath $tmpHotfixPath -Force }
    }
}

$zipName = if ($ModelsFp32.IsPresent) {
    "PetitMeow-models-fp32-v$version.zip"
} elseif ($Hotfix.IsPresent) {
    $baseTag = if ($Baseline -eq "all") { "" } else { "-$Baseline" }
    $verTag = if ([string]::IsNullOrWhiteSpace($HotfixVersion)) { $version } else { ($HotfixVersion.Trim() -replace '[^0-9A-Za-z._+-]', '-') }
    "petitmeow-hotfix-v$verTag$baseTag.zip"
} else {
    $baseTag = if ($Baseline -eq "all") { "" } else { "-$Baseline" }
    $suffix = "$baseTag$(if ($withModels) { '' } else { '-lite' })"
    "petitmeow-resource-v$version$suffix.zip"
}
$zipPath = Join-Path $resolvedOutDir $zipName
$shaPath = "$zipPath.sha256"

if (Test-Path -LiteralPath $zipPath) {
    Remove-Item -LiteralPath $zipPath -Force
}

Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

# 使用 ZipArchive 显式写入正斜杠条目名，避免 Windows Compress-Archive 反斜杠兼容性问题
$zipArchive = [System.IO.Compression.ZipFile]::Open($zipPath, [System.IO.Compression.ZipArchiveMode]::Create)
try {
    foreach ($item in $sortedEntries) {
        $entryName = $item.EntryName.Replace('\', '/')
        if ($entryName.StartsWith("/") -or $entryName.Contains("..")) {
            throw "非法 zip 条目路径：$entryName"
        }
        $compression = if ($entryName.EndsWith(".png", [StringComparison]::OrdinalIgnoreCase)) {
            [System.IO.Compression.CompressionLevel]::NoCompression
        } else {
            [System.IO.Compression.CompressionLevel]::Optimal
        }
        if ($null -ne $packManifestBytes -and $entryName -eq "manifest.json") {
            # 按当前打包变体写出对齐后的 manifest.json，准确反映包含与排除的 ONNX 清单
            $manifestEntry = $zipArchive.CreateEntry($entryName, $compression)
            $entryStream = $manifestEntry.Open()
            try {
                $entryStream.Write($packManifestBytes, 0, $packManifestBytes.Length)
            } finally {
                $entryStream.Dispose()
            }
        } else {
            [void][System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                $zipArchive,
                $item.SourcePath,
                $entryName,
                $compression
            )
        }
    }
    if ($null -ne $hotfixMetaBytes) {
        $hfEntry = $zipArchive.CreateEntry("hotfix.json", [System.IO.Compression.CompressionLevel]::Optimal)
        $hfStream = $hfEntry.Open()
        try {
            $hfStream.Write($hotfixMetaBytes, 0, $hotfixMetaBytes.Length)
        } finally {
            $hfStream.Dispose()
        }
    }
}
finally {
    $zipArchive.Dispose()
}

$zipInfo = Get-Item -LiteralPath $zipPath
$zipSha = (Get-FileHash -LiteralPath $zipPath -Algorithm SHA256).Hash.ToLowerInvariant()
$utf8NoBom = [System.Text.UTF8Encoding]::new($false)
[IO.File]::WriteAllText($shaPath, "$zipSha  $zipName`n", $utf8NoBom)

$sizeMiB = [Math]::Round($zipInfo.Length / 1MB, 2)
Write-Host "[OK] 已生成：$zipPath ($sizeMiB MiB, $($sortedEntries.Count) 个条目)"
Write-Host "[OK] SHA-256：$zipSha -> $shaPath"
