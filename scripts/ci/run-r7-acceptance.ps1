# R7 全链路验收入口（有界、可复跑）。
#
# 覆盖四个验收面与已知独立债务：
#   core      新 R7 规模/原子性/退休反例与既有核心回归（CPU）
#   perf      R7 性能证据（CPU 分位 / 锁等待代理 / 分配峰值 / 逻辑清零）与独立 GPU 计时
#   visual    有界视觉场景（真实设备像素读回）
#   recovery  有界恢复场景（真实提交/完成证明/退休收敛）
#   debt      已知独立债务测试：如实记录结果，失败不计为绿，也不被脚本掩盖
#
# 用法：
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts/ci/run-r7-acceptance.ps1
#   powershell -NoProfile -ExecutionPolicy Bypass -File scripts/ci/run-r7-acceptance.ps1 -SkipBuild
#
# 输出：build/r7-evidence/summary.json + 各组日志（构建目录内，不写临时目录）。
# 退出码：0 = 全部必测组通过（debt 单独记录）；1 = 必测组存在失败/跳过；2 = 用法或构建失败。

[CmdletBinding()]
param(
    [string]$BuildDir = "build",
    [string]$Config = "Release",
    [string]$EvidenceDir = "build/r7-evidence",
    [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
Set-Location $repoRoot

if (-not (Test-Path (Join-Path $repoRoot "$BuildDir\CMakeCache.txt"))) {
    Write-Host "$BuildDir 尚未配置（缺 CMakeCache.txt）"
    exit 2
}

New-Item -ItemType Directory -Force -Path $EvidenceDir | Out-Null
$evidencePath = (Resolve-Path $EvidenceDir).Path

$requiredTargets = @(
    "TestFrameSubmission",
    "TestProductionTokenContract",
    "TestResourceLifecycleCoreDynamic",
    "TestResourceUseEvidence",
    "TestBufferC03Evidence",
    "TestBufferLifecycleAdmission",
    "TestUseEvidenceCore",
    "TestResourceVersionGroup",
    "TestCrossResourceFaultInjection",
    "TestResourceAcceptanceR7",
    "TestResourceAcceptancePerf",
    "TestResourceAcceptanceGpuR7",
    "TestMultiframeOffscreenGPU",
    "TestMultiviewIsolationGPU",
    "TestOffscreenColorOnlyGPU",
    "TestOffscreenUsesGPU",
    "TestBufferRetireGPU",
    "TestSubmissionEvidenceGPU",
    "TestBufferRangePoolGPU",
    "TestDynamicMeshGPU"
)

if (-not $SkipBuild) {
    foreach ($target in $requiredTargets) {
        Write-Host "== build $target =="
        & cmake --build $BuildDir --config $Config --target $target -- /m:4 /nr:false /v:minimal
        if ($LASTEXITCODE -ne 0) {
            Write-Host "构建失败：$target (exit=$LASTEXITCODE)"
            exit 2
        }
    }
}

function Invoke-CTestGroup {
    param(
        [string]$Name,
        [string]$Regex,
        [string[]]$Expected,
        [int]$TimeoutSeconds = 180,
        [bool]$Required = $true
    )

    $logPath = Join-Path $evidencePath "$Name.ctest.log"
    $commandLine = "ctest --test-dir $BuildDir -C $Config -R `"$Regex`" --timeout $TimeoutSeconds --no-tests=error --output-on-failure -V"

    $start = Get-Date
    $previousErrorAction = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    & ctest --test-dir $BuildDir -C $Config -R $Regex --timeout $TimeoutSeconds --no-tests=error --output-on-failure -V *> $logPath
    $exitCode = $LASTEXITCODE
    $ErrorActionPreference = $previousErrorAction
    $seconds = [math]::Round(((Get-Date) - $start).TotalSeconds, 2)

    $results = New-Object System.Collections.Generic.List[object]
    if (Test-Path $logPath) {
        foreach ($line in Get-Content $logPath) {
            $m = [regex]::Match($line, 'Test\s+#\d+:\s+(\S+)\s+[\.\*]+\s*(Passed|Failed|SEGFAULT|Exception:[^\s]*|SKIP|Skipped)\b(?:\s+([0-9.]+)\s+sec)?')
            if ($m.Success) {
                $status = $m.Groups[2].Value
                $results.Add([ordered]@{
                    name = $m.Groups[1].Value
                    status = $status
                    passed = ($status -eq "Passed")
                    seconds = if ($m.Groups[3].Success) { [double]$m.Groups[3].Value } else { $null }
                })
            }
        }
    }

    $found = @{}
    foreach ($r in $results) { $found[$r.name] = $r }
    $missing = @($Expected | Where-Object { -not $found.ContainsKey($_) })
    $notPassed = @($results | Where-Object { -not $_.passed })
    $passed = ($exitCode -eq 0) -and ($missing.Count -eq 0) -and
              ($notPassed.Count -eq 0) -and ($results.Count -eq $Expected.Count)
    if ($Required -and -not $passed) { $script:required_failed = $true }

    return [ordered]@{
        name = $Name
        required = $Required
        command = $commandLine
        exit_code = $exitCode
        passed = $passed
        seconds = $seconds
        log = $logPath
        expected = $Expected
        missing = $missing
        tests = $results
    }
}

$script:required_failed = $false
$groups = New-Object System.Collections.Generic.List[object]

$groups.Add((Invoke-CTestGroup -Name "core" `
    -Regex "^(TestFrameSubmission|TestProductionTokenContract|TestResourceLifecycleCoreDynamic|TestResourceUseEvidence|TestBufferC03Evidence|TestBufferLifecycleAdmission|TestUseEvidenceCore|TestResourceVersionGroup|TestCrossResourceFaultInjection|TestResourceAcceptanceR7)$" `
    -Expected @("TestFrameSubmission","TestProductionTokenContract","TestResourceLifecycleCoreDynamic","TestResourceUseEvidence","TestBufferC03Evidence","TestBufferLifecycleAdmission","TestUseEvidenceCore","TestResourceVersionGroup","TestCrossResourceFaultInjection","TestResourceAcceptanceR7") `
    -TimeoutSeconds 180 -Required $true))

$groups.Add((Invoke-CTestGroup -Name "cpu_perf" `
    -Regex "^(TestResourceAcceptancePerf)$" `
    -Expected @("TestResourceAcceptancePerf") `
    -TimeoutSeconds 180 -Required $true))

$groups.Add((Invoke-CTestGroup -Name "gpu_timing" `
    -Regex "^(TestResourceAcceptanceGpuR7)$" `
    -Expected @("TestResourceAcceptanceGpuR7") `
    -TimeoutSeconds 180 -Required $true))

$groups.Add((Invoke-CTestGroup -Name "visual" `
    -Regex "^(TestMultiframeOffscreenGPU|TestMultiviewIsolationGPU|TestOffscreenColorOnlyGPU)$" `
    -Expected @("TestMultiframeOffscreenGPU","TestMultiviewIsolationGPU","TestOffscreenColorOnlyGPU") `
    -TimeoutSeconds 180 -Required $true))

$groups.Add((Invoke-CTestGroup -Name "recovery" `
    -Regex "^(TestOffscreenUsesGPU|TestBufferRetireGPU|TestSubmissionEvidenceGPU)$" `
    -Expected @("TestOffscreenUsesGPU","TestBufferRetireGPU","TestSubmissionEvidenceGPU") `
    -TimeoutSeconds 180 -Required $true))

$groups.Add((Invoke-CTestGroup -Name "dynamic_mesh" `
    -Regex "^(TestBufferRangePoolGPU|TestDynamicMeshGPU)$" `
    -Expected @("TestBufferRangePoolGPU","TestDynamicMeshGPU") `
    -TimeoutSeconds 180 -Required $true))

$groups.Add((Invoke-CTestGroup -Name "known_debt" `
    -Regex "^(TestRetirementCredentialClock|TestSubmissionEvidenceChain|TestTextureUseCoverageAudit|TestRenderPassOwnership)$" `
    -Expected @("TestRetirementCredentialClock","TestSubmissionEvidenceChain","TestTextureUseCoverageAudit","TestRenderPassOwnership") `
    -TimeoutSeconds 120 -Required $false))

$summary = [ordered]@{
    schema = "ulre.r7-acceptance/1"
    generated_at = (Get-Date).ToString("yyyy-MM-ddTHH:mm:ss")
    build_dir = $BuildDir
    config = $Config
    evidence_dir = $evidencePath
    required_passed = (-not $script:required_failed)
    known_debt_note = "known_debt 组为既有独立债务：其失败/未运行不计入必测通过，也不放宽断言。"
    groups = $groups
}

$summaryPath = Join-Path $evidencePath "summary.json"
$summary | ConvertTo-Json -Depth 12 | Set-Content -Path $summaryPath -Encoding utf8

Write-Host ""
Write-Host "summary: $summaryPath"
foreach ($g in $groups) {
    $mark = if ($g.passed) { "PASS" } else { if ($g.required) { "FAIL" } else { "KNOWN-FAIL" } }
    Write-Host ("  {0,-8} {1,-12} exit={2} tests={3}" -f $g.name, $mark, $g.exit_code, $g.tests.Count)
}

if ($script:required_failed) { exit 1 }
exit 0
