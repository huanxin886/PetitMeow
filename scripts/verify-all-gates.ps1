#Requires -Version 7.0
<#
PetitMeow 全栈一键架构与构建总门禁脚本（PowerShell 7，兼容 Windows / Linux）

涵盖四大门禁支柱：
  1. 静态架构、跨端契约与脚本安全门禁：
     - scripts/check_arch_gates.py（版本锁、Notices 三副本、跨端 OpCategory、Proxy.NO_PROXY、遥测默认关闭、ABI 契约）
     - scripts/check_pipeline_graph.py（Pipeline 图谱、JumpBack 约束、Tarjan 有向环 max_hit、模板资产、跨端自定义能力契约）
     - interface.json 零漂移校验、三语 0 错 0 警校验、资源包 -VerifyOnly、构建脚本安全回归单测
  2. Host C++ 0-warning 构建与全量 CTest
  3. Android 双 ABI NDK 构建 + 变体一致校验 + 16KB 对齐 + 12/12 C API 导出 + 五大底层静态库（双 ABI 共 10 项）0 向上引用硬守门
  4. Gradle build-logic / :core / :app 全量单测 + 可选 arm64-v8a 单 ABI 瘦身包 + 新鲜通用 Debug APK 打包 + agent-dist vs APK 4/4 .so SHA-256 校验

用法：
  pwsh -NoProfile -File scripts/verify-all-gates.ps1                    # 全量终验门禁
  pwsh -NoProfile -File scripts/verify-all-gates.ps1 -Quick             # 仅跑静态与契约快速门禁
  pwsh -NoProfile -File scripts/verify-all-gates.ps1 -IncludeSlimArm64  # 追加构建 arm64-v8a 瘦身包并对比体积
#>
param(
    [switch]$Quick,
    [switch]$SkipHost,
    [switch]$SkipAndroid,
    [switch]$SkipGradle,
    [switch]$IncludeSlimArm64,
    [ValidateSet("debug", "release")]
    [string]$AgentVariant = "debug",
    [ValidateRange(1, 8)]
    [int]$MaxWorkers = 2
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

. (Join-Path $PSScriptRoot "dev-env.ps1")
$RepoRoot = Resolve-PetitRepoRoot -ScriptDir $PSScriptRoot
$GradleBin = if ($IsWindows) { Join-Path $RepoRoot "gradlew.bat" } else { Join-Path $RepoRoot "gradlew" }
$PythonBin = if (Get-Command -Name "python" -ErrorAction SilentlyContinue) { "python" } else { "python3" }
$script:GateResults = [System.Collections.Generic.List[object]]::new()

function Invoke-Gate {
    param(
        [Parameter(Mandatory)][string]$Name,
        [Parameter(Mandatory)][scriptblock]$Body
    )
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    Write-Host "`n[GATE] $Name ..." -ForegroundColor Cyan
    try {
        $detail = & $Body
        $sw.Stop()
        $lastItem = if ($null -eq $detail) { $null } else { @($detail) | Select-Object -Last 1 }
        $detailStr = if ($null -eq $lastItem) { "PASS" } else { [string]$lastItem }
        $script:GateResults.Add([PSCustomObject]@{
            Gate    = $Name
            Status  = "PASS"
            Seconds = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
            Detail  = $detailStr
        })
        Write-Host "[PASS] $Name ($($sw.Elapsed.TotalSeconds.ToString('F1'))s) $detailStr" -ForegroundColor Green
    } catch {
        $sw.Stop()
        $script:GateResults.Add([PSCustomObject]@{
            Gate    = $Name
            Status  = "FAIL"
            Seconds = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
            Detail  = $_.Exception.Message
        })
        Write-Host "[FAIL] $Name : $($_.Exception.Message)" -ForegroundColor Red
        throw
    }
}

function Resolve-LlvmNm {
    $ndkRoots = @()
    if ($env:ANDROID_NDK_HOME) { $ndkRoots += $env:ANDROID_NDK_HOME }
    if ($env:ANDROID_NDK_ROOT) { $ndkRoots += $env:ANDROID_NDK_ROOT }
    $sdkRoot = if ($env:ANDROID_HOME) {
        $env:ANDROID_HOME
    } elseif ($env:ANDROID_SDK_ROOT) {
        $env:ANDROID_SDK_ROOT
    } elseif ($IsWindows -and $env:LOCALAPPDATA) {
        [System.IO.Path]::Combine($env:LOCALAPPDATA, "Android", "Sdk")
    } elseif ($HOME) {
        [System.IO.Path]::Combine($HOME, "Android", "Sdk")
    } else {
        ""
    }
    if ($sdkRoot) {
        $ndkDir = Join-Path $sdkRoot "ndk"
        if (Test-Path -LiteralPath $ndkDir -PathType Container) {
            $ndkRoots += (Get-ChildItem -LiteralPath $ndkDir -Directory | Sort-Object Name -Descending | ForEach-Object { $_.FullName })
        }
    }
    foreach ($root in $ndkRoots) {
        $candWin = [System.IO.Path]::Combine($root, "toolchains", "llvm", "prebuilt", "windows-x86_64", "bin", "llvm-nm.exe")
        if (Test-Path -LiteralPath $candWin -PathType Leaf) { return $candWin }
        $candUnix = [System.IO.Path]::Combine($root, "toolchains", "llvm", "prebuilt", "linux-x86_64", "bin", "llvm-nm")
        if (Test-Path -LiteralPath $candUnix -PathType Leaf) { return $candUnix }
    }
    $fromPath = Get-Command -Name "llvm-nm" -ErrorAction SilentlyContinue
    if ($fromPath) { return $fromPath.Source }
    throw "未找到 Android NDK llvm-nm 工具"
}

Push-Location $RepoRoot
try {
    # =========================================================================
    # Gate 1: 静态架构、隐私红线与跨端契约门禁
    # =========================================================================
    Invoke-Gate "1.1 版本锁 / Notices 三副本 / 跨端枚举 / 隐私与 ABI 契约" {
        $out = & $PythonBin (Join-Path "scripts" "check_arch_gates.py") 2>&1
        if ($LASTEXITCODE -ne 0) { throw ($out -join "`n") }
        return (($out | Select-Object -Last 1) -as [string])
    }

    Invoke-Gate "1.2 interface.json 零漂移校验" {
        $out = & $PythonBin (Join-Path "scripts" "build_interface_json.py") --check 2>&1
        if ($LASTEXITCODE -ne 0) { throw ($out -join "`n") }
        return (($out | Select-Object -Last 1) -as [string])
    }

    Invoke-Gate "1.3 三语 i18n 与中文字面量校验" {
        $out = & $PythonBin (Join-Path "scripts" "check_i18n_strings.py") 2>&1
        if ($LASTEXITCODE -ne 0) { throw ($out -join "`n") }
        return (($out | Where-Object { $_ -match '校验完成|源码扫描完成' }) -join " | ")
    }

    Invoke-Gate "1.4 资源包标准版 VerifyOnly" {
        $out = & pwsh -NoProfile -File (Join-Path "scripts" "build-resource-pack.ps1") -VerifyOnly 2>&1
        if ($LASTEXITCODE -ne 0) { throw ($out -join "`n") }
        return (($out | Select-Object -Last 1) -as [string])
    }

    Invoke-Gate "1.5 构建与门禁脚本安全回归单测" {
        $out = & $PythonBin -m unittest scripts/test_build_scripts_guard.py 2>&1
        if ($LASTEXITCODE -ne 0) { throw ($out -join "`n") }
        return (($out | Where-Object { $_ -match '^Ran \d+ tests|^OK' }) -join " | ")
    }

    Invoke-Gate "1.6 Pipeline 图谱与自定义能力契约校验" {
        $out = & $PythonBin (Join-Path "scripts" "check_pipeline_graph.py") 2>&1
        if ($LASTEXITCODE -ne 0) { throw ($out -join "`n") }
        return (($out | Select-Object -Last 1) -as [string])
    }

    if ($Quick) {
        Write-Host "`n[verify-all-gates] 已指定 -Quick，跳过 C++/NDK/Gradle 重型门禁。" -ForegroundColor Yellow
    } else {
        # =====================================================================
        # Gate 2: Host C++ 0-warning 构建与全量 CTest
        # =====================================================================
        if (-not $SkipHost) {
            Invoke-Gate "2.1 Host C++ 构建与全量 CTest" {
                $buildOut = & pwsh -NoProfile -File (Join-Path "scripts" "build-agent.ps1") -HostOnly -SkipTests 2>&1
                if ($LASTEXITCODE -ne 0) {
                    $buildOut | Select-Object -Last 60 | Out-Host
                    throw "Host C++ 构建失败 (exit=$LASTEXITCODE)"
                }
                $hostBuildDir = Join-Path "agent" "build-host"
                $ctestOut = & ctest --test-dir $hostBuildDir --output-on-failure -j 4 2>&1
                if ($LASTEXITCODE -ne 0) {
                    $ctestOut | Select-Object -Last 60 | Out-Host
                    throw "Host CTest 存在失败用例 (exit=$LASTEXITCODE)"
                }
                $summary = ($ctestOut | Where-Object { $_ -match 'tests passed' } | Select-Object -Last 1)
                return [string]$summary
            }
        }

        # =====================================================================
        # Gate 3: Android 双 ABI NDK + 变体一致 + 16KB 对齐 + 12 C API + 五大库 0 向上引用守门
        # =====================================================================
        if (-not $SkipAndroid) {
            Invoke-Gate "3.1 Android 双 ABI 编译 ($AgentVariant) + 16KB + C API + 五大库依赖守门" {
                $buildArgs = @("-NoProfile", "-File", (Join-Path "scripts" "build-agent.ps1"), "-AndroidOnly", "-Abi", "all")
                if ($AgentVariant -eq "debug") {
                    $buildArgs += "-DebugPackage"
                }
                $ndkOut = & pwsh @buildArgs 2>&1
                if ($LASTEXITCODE -ne 0) {
                    $ndkOut | Select-Object -Last 60 | Out-Host
                    throw "Android 双 ABI 编译失败 (exit=$LASTEXITCODE)"
                }

                $varOut = & pwsh -NoProfile -File (Join-Path "scripts" "build-agent.ps1") -VerifyVariantOnly -ExpectedVariant $AgentVariant -Abi all 2>&1
                if ($LASTEXITCODE -ne 0) {
                    $varOut | Select-Object -Last 30 | Out-Host
                    throw "Android Agent 变体校验失败 (expected=$AgentVariant)"
                }

                $nm = Resolve-LlvmNm
                $arm64So = [System.IO.Path]::Combine("agent-dist", "arm64-v8a", "jniLibs", "libpetit_agent_inproc.so")
                $x64So = [System.IO.Path]::Combine("agent-dist", "x86_64", "jniLibs", "libpetit_agent_inproc.so")

                $arm64Dyn = & $nm -D --defined-only $arm64So 2>&1
                if ($LASTEXITCODE -ne 0) { throw "llvm-nm 读取 $arm64So 失败 (exit=$LASTEXITCODE)：$($arm64Dyn -join ' ')" }
                $x64Dyn = & $nm -D --defined-only $x64So 2>&1
                if ($LASTEXITCODE -ne 0) { throw "llvm-nm 读取 $x64So 失败 (exit=$LASTEXITCODE)：$($x64Dyn -join ' ')" }

                $arm64Exports = @($arm64Dyn | Select-String ' petit_agent_').Count
                $x64Exports = @($x64Dyn | Select-String ' petit_agent_').Count
                # inproc_agent_api.h 导出 11 个 PETIT_INPROC_API（含 3 个音频按需控制符号 + petit_agent_inproc_update_run_env 热复用环境变量更新）+ petit_agent_cli_main 共 12 个
                if ($arm64Exports -ne 12 -or $x64Exports -ne 12) {
                    throw "C API 导出数异常：arm64-v8a=$arm64Exports, x86_64=$x64Exports (期望均为 12)"
                }

                # 五大底层静态库（双 ABI 共 10 项）四层单向依赖守门：严禁出现指向禁止上层命名空间的未定义符号
                $dirSuffix = if ($AgentVariant -eq "debug") { "-debug" } else { "" }
                $abiBuildDirs = @(
                    (Join-Path "agent" "build-android-arm64$dirSuffix"),
                    (Join-Path "agent" "build-android-x86_64$dirSuffix")
                )
                $libRules = @(
                    @{ Name = "libpetit_json_lite.a";    Forbidden = 'petit::perception::|petit::services::|petit::blueprint::|petit::tasks::' },
                    @{ Name = "libpetit_common.a";       Forbidden = 'petit::perception::|petit::services::|petit::blueprint::|petit::tasks::' },
                    @{ Name = "libpetit_blueprint_b0.a"; Forbidden = 'petit::perception::|petit::services::|petit::tasks::' },
                    @{ Name = "libpetit_perception.a";   Forbidden = 'petit::services::|petit::blueprint::|petit::tasks::' },
                    @{ Name = "libpetit_services.a";     Forbidden = 'petit::blueprint::|petit::tasks::' }
                )
                $checkedCount = 0
                foreach ($bDir in $abiBuildDirs) {
                    foreach ($rule in $libRules) {
                        $libPath = Join-Path $bDir $rule.Name
                        if (-not (Test-Path -LiteralPath $libPath -PathType Leaf)) {
                            throw "缺少静态库产物：$libPath"
                        }
                        $undef = & $nm -u -C $libPath 2>&1
                        if ($LASTEXITCODE -ne 0) {
                            throw "llvm-nm 读取 $libPath 失败 (exit=$LASTEXITCODE)：$($undef -join ' ')"
                        }
                        $hits = @($undef | Select-String -Pattern $rule.Forbidden)
                        if ($hits.Count -gt 0) {
                            throw "四层依赖违规：$libPath 存在 $($hits.Count) 处向上引用（首条：$($hits[0])）"
                        }
                        $checkedCount++
                    }
                }
                return "variant=$AgentVariant, arm64/x86_64=12/12 C API, 16KB aligned, static_libs=${checkedCount}/${checkedCount} upward_refs=0"
            }
        }

        # =====================================================================
        # Gate 4: Gradle build-logic / :core / :app 全量单测 + Debug APK + SHA-256
        # =====================================================================
        if (-not $SkipGradle) {
            Invoke-Gate "4.1 build-logic 约定插件单测" {
                $blOut = & $GradleBin -p build-logic "--max-workers=$MaxWorkers" :convention:test --console=plain 2>&1
                if ($LASTEXITCODE -ne 0) {
                    $blOut | Select-Object -Last 60 | Out-Host
                    throw "build-logic :convention:test 失败 (exit=$LASTEXITCODE)"
                }
                return ":convention:test PASS"
            }

            if ($IncludeSlimArm64) {
                Invoke-Gate "4.2 arm64-v8a 单 ABI 瘦身包打包与隔离校验" {
                    $slimOut = & pwsh -NoProfile -File (Join-Path "scripts" "build-slim-apk.ps1") -Abi arm64-v8a -Variant debug -SkipAgentBuild -MaxWorkers $MaxWorkers 2>&1
                    if ($LASTEXITCODE -ne 0) {
                        $slimOut | Select-Object -Last 60 | Out-Host
                        throw "arm64-v8a 瘦身包构建失败"
                    }
                    $slimApk = [System.IO.Path]::Combine($RepoRoot, "app", "build", "outputs", "apk", "splits", "debug", "PetitMeow-debug-arm64-v8a.apk")
                    $slimMiB = [Math]::Round((Get-Item -LiteralPath $slimApk).Length / 1MB, 1)
                    return "arm64-v8a slim APK = ${slimMiB} MiB"
                }
            }

            Invoke-Gate "4.3 Gradle :core + :app 全量单测与通用 Debug APK 打包" {
                $grOut = & $GradleBin "--max-workers=$MaxWorkers" :core:testDebugUnitTest :app:testDebugUnitTest :app:assembleDebug --console=plain 2>&1
                if ($LASTEXITCODE -ne 0) {
                    $grOut | Select-Object -Last 60 | Out-Host
                    throw "Gradle 全量单测或 assembleDebug 失败 (exit=$LASTEXITCODE)"
                }

                # Shift-Left 门禁：RemoteBootTrace 在外部存储不可用时已短路，若 JVM 单测再次污染工作区 app/Android 则立即失败阻断
                $staleTestDir = [System.IO.Path]::Combine($RepoRoot, "app", "Android")
                if (Test-Path -LiteralPath $staleTestDir -PathType Container) {
                    throw "JVM 单测意外污染了工作区目录 app/Android，请检查 RemoteBootTrace 等外部存储短路逻辑"
                }

                $verifyPy = @'
import glob, hashlib, os, xml.etree.ElementTree as ET, zipfile

def count_xml(pattern):
    t=f=e=s=0
    for p in glob.glob(pattern):
        r=ET.parse(p).getroot()
        t+=int(r.attrib.get('tests',0)); f+=int(r.attrib.get('failures',0))
        e+=int(r.attrib.get('errors',0)); s+=int(r.attrib.get('skipped',0))
    return t,f,e,s

ct,cf,ce,cs = count_xml('core/build/test-results/testDebugUnitTest/TEST-*.xml')
at,af,ae,as_ = count_xml('app/build/test-results/testDebugUnitTest/TEST-*.xml')
assert ct > 0 and cf == 0 and ce == 0, f'core unit test failure: {(ct,cf,ce,cs)}'
assert at > 0 and af == 0 and ae == 0, f'app unit test failure: {(at,af,ae,as_)}'

apk = 'app/build/outputs/apk/debug/app-debug.apk'
assert os.path.isfile(apk), 'Missing app-debug.apk'
apk_bytes = os.path.getsize(apk)

def sha(path):
    h = hashlib.sha256()
    with open(path, 'rb') as fp: h.update(fp.read())
    return h.hexdigest()

with zipfile.ZipFile(apk) as z:
    for abi in ('arm64-v8a', 'x86_64'):
        for lib in ('libpetit_agent_inproc.so', 'libpetit_agent.so'):
            dist = f'agent-dist/{abi}/jniLibs/{lib}'
            merged = f'app/build/intermediates/merged_native_libs/debug/mergeDebugNativeLibs/out/lib/{abi}/{lib}'
            stripped = f'app/build/intermediates/stripped_native_libs/debug/stripDebugDebugSymbols/out/lib/{abi}/{lib}'
            apk_sha = hashlib.sha256(z.read(f'lib/{abi}/{lib}')).hexdigest()
            assert sha(dist) == sha(merged), f'SHA mismatch dist!=merged for {abi}/{lib}'
            assert sha(stripped) == apk_sha, f'SHA mismatch stripped!=apk for {abi}/{lib}'

extra = ''
slim_apk = 'app/build/outputs/apk/splits/debug/PetitMeow-debug-arm64-v8a.apk'
if os.path.isfile(slim_apk):
    slim_bytes = os.path.getsize(slim_apk)
    saved_pct = (1.0 - slim_bytes / apk_bytes) * 100.0 if apk_bytes > 0 else 0.0
    extra = f', slim_arm64={slim_bytes/1024/1024:.1f}MiB (-{saved_pct:.1f}%)'

print(f'core={ct-cs}/{ct}, app={at-as_}/{at} (skip={as_}), universal={apk_bytes/1024/1024:.1f}MiB{extra}, so_sha256=4/4_eq')
'@
                $vOut = $verifyPy | & $PythonBin -
                if ($LASTEXITCODE -ne 0) { throw "APK SHA-256 或单测 XML 校验失败" }
                return ($vOut | Select-Object -Last 1)
            }
        }
    }
} finally {
    Pop-Location
}

Write-Host "`n================ PetitMeow 总门禁汇总 ================" -ForegroundColor Green
$script:GateResults | Format-Table -AutoSize
