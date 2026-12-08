# 资源读侧六工具的实机端到端载体（rh10-tool-e2e）。
#
# 与 run-tool-tests.ps1 的分工：后者只跑 python 用例并把 skip 当正常；本脚本负责
# 「先把活引擎准备好，再要求用例真的跑过」——任何 skip、零用例、缺 GPU 设备名都判失败，
# 因为 skip 不能充当通过证据（门禁 tests[].skipped 必须为 false）。
#
# 输出 schema：ulre.resource-e2e/1
# 退出码：0 全部通过 / 1 有失败 / 2 用法或环境错误

[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Out,
    [Parameter(Mandatory = $true)][string]$LogDir,
    [string]$BuildDir = "build-bridge",
    [string]$Config = "Debug",
    [string]$Python = "python"
)

$ErrorActionPreference = "Stop"
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
Set-Location $repoRoot

$failures = New-Object System.Collections.Generic.List[string]
$checks = New-Object System.Collections.Generic.List[object]

function Add-Fail([string]$message) {
    $failures.Add($message)
    Write-Host "  FAIL $message"
}

function Add-Check([string]$name, [bool]$ok, [string]$detail) {
    $checks.Add([ordered]@{ name = $name; passed = $ok; detail = $detail })
    Write-Host ("  {0,-6} {1,-28} {2}" -f $(if ($ok) { "PASS" } else { "FAIL" }), $name, $detail)
}

if ($BuildDir -notin @("build", "build-bridge")) {
    Write-Host "BuildDir 只能是 build 或 build-bridge"
    exit 2
}
if (-not (Test-Path (Join-Path $repoRoot "$BuildDir\CMakeCache.txt"))) {
    Write-Host "$BuildDir 尚未配置（缺 CMakeCache.txt）"
    exit 2
}

New-Item -ItemType Directory -Force -Path $LogDir | Out-Null
$LogDir = (Resolve-Path $LogDir).Path
$outPath = $Out
if (-not [IO.Path]::IsPathRooted($outPath)) { $outPath = Join-Path $repoRoot $outPath }
$outPath = [System.IO.Path]::GetFullPath($outPath)
$outDir = Split-Path $outPath -Parent
if ($outDir) { New-Item -ItemType Directory -Force -Path $outDir | Out-Null }

$env:MSBUILDDISABLENODEREUSE = "1"

# ── 1. 构建 fixture（BRIDGE + DEBUG_VIEW 同时 ON 才有这个目标）────────────────
$target = "RenderDiagnosticsFixture"
$buildCmd = "cmake --build $BuildDir --config $Config --target $target -- /nologo /v:m /m:1 /p:BuildInParallel=false"
$buildLog = Join-Path $LogDir "build-fixture.txt"
$buildStart = Get-Date
& cmd.exe /c "$buildCmd > `"$buildLog`" 2>&1"
$buildExit = $LASTEXITCODE
$buildSeconds = [math]::Round(((Get-Date) - $buildStart).TotalSeconds, 1)
$buildVerifiedAt = (Get-Date).ToString("yyyy-MM-ddTHH:mm:ss")
Add-Check "build_fixture" ($buildExit -eq 0) "exit=$buildExit ${buildSeconds}s log=$buildLog"
if ($buildExit -ne 0) { Add-Fail "fixture 构建失败（exit=$buildExit），见 $buildLog" }

$exe = Join-Path $repoRoot "$BuildDir\out\Windows_64_$Config\$target.exe"
$exeExists = Test-Path $exe
Add-Check "fixture_exe" $exeExists $exe
if (-not $exeExists) { Add-Fail "找不到 fixture 可执行文件：$exe" }

# ── 2. 跑实机用例（env 门控由本脚本设置，缺省整类 skip）──────────────────────
$toolOut = Join-Path $LogDir "tool-tests.json"
$toolLogDir = Join-Path $LogDir "tool-tests"
$toolSummary = $null
$toolExit = -1
if ($exeExists) {
    $env:ULRE_RESOURCE_E2E_EXE = $exe
    $env:ULRE_RESOURCE_E2E_ARTIFACT_DIR = $LogDir
    $toolStart = Get-Date
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repoRoot "scripts\ci\run-tool-tests.ps1") `
        -Out $toolOut -LogDir $toolLogDir -Pattern "test_resource_e2e.py" -Python $Python
    $toolExit = $LASTEXITCODE
    $toolSeconds = [math]::Round(((Get-Date) - $toolStart).TotalSeconds, 1)
    Add-Check "tool_tests_exit" ($toolExit -eq 0) "exit=$toolExit ${toolSeconds}s"
    if ($toolExit -ne 0) { Add-Fail "实机用例载体未通过（exit=$toolExit），见 $toolLogDir" }
    if (Test-Path $toolOut) {
        $toolJson = Get-Content $toolOut -Raw | ConvertFrom-Json
        $toolSummary = $toolJson.summary
        $noSkip = ($toolSummary.skipped -eq 0)
        Add-Check "no_skip" $noSkip "skipped=$($toolSummary.skipped)"
        if (-not $noSkip) { Add-Fail "实机用例被 skip，不能作为通过证据" }
        $ranTests = ($toolSummary.test_count -gt 0)
        Add-Check "tests_ran" $ranTests "test_count=$($toolSummary.test_count)"
        if (-not $ranTests) { Add-Fail "实机用例一条都没跑（test_count=0）" }
        $noFail = ($toolSummary.check_failed -eq 0) -and ($toolSummary.failure_count -eq 0)
        Add-Check "no_failure" $noFail "check_failed=$($toolSummary.check_failed) failure_count=$($toolSummary.failure_count)"
        if (-not $noFail) { Add-Fail "实机用例载体报告失败" }
    }
    else {
        Add-Fail "载体没有写出 $toolOut"
    }
    Remove-Item Env:\ULRE_RESOURCE_E2E_EXE -ErrorAction SilentlyContinue
    Remove-Item Env:\ULRE_RESOURCE_E2E_ARTIFACT_DIR -ErrorAction SilentlyContinue
}

# ── 3. 从 fixture 日志取真实 GPU 设备名（与 run-evidence-matrix.ps1 同一正则）──
$fixtureJsonPath = Join-Path $LogDir "resource-e2e-fixture.json"
$fixture = $null
$device = ""
if (Test-Path $fixtureJsonPath) {
    $fixture = Get-Content $fixtureJsonPath -Raw | ConvertFrom-Json
    $device = [string]$fixture.device
}
$deviceOk = ($device -ne "") -and ($device -notmatch '^(unknown|generic|placeholder|TBD)$')
Add-Check "gpu_device" $deviceOk "device=$device"
if (-not $deviceOk) { Add-Fail "取不到真实 GPU 设备名，GPU 证据不成立（见 $fixtureJsonPath）" }

$summary = [ordered]@{
    check_total   = $checks.Count
    check_passed  = @($checks | Where-Object { $_.passed }).Count
    check_failed  = $failures.Count
    test_count    = if ($toolSummary) { $toolSummary.test_count } else { 0 }
    skipped       = if ($toolSummary) { $toolSummary.skipped } else { 0 }
    device        = $device
    failure_count = $failures.Count
}

$document = [ordered]@{
    schema         = "ulre.resource-e2e/1"
    generated_at   = (Get-Date).ToString("yyyy-MM-ddTHH:mm:ss")
    verified_at    = $buildVerifiedAt
    repo_root      = $repoRoot
    build_dir      = $BuildDir
    config         = $Config
    python         = $Python
    exe            = $exe
    build          = [ordered]@{
        command     = $buildCmd
        exit_code   = $buildExit
        seconds     = $buildSeconds
        verified_at = $buildVerifiedAt
        log         = $buildLog
    }
    fixture        = $fixture
    tool_tests     = [ordered]@{
        command   = "powershell -NoProfile -ExecutionPolicy Bypass -File scripts\ci\run-tool-tests.ps1 -Out $toolOut -LogDir $toolLogDir -Pattern test_resource_e2e.py"
        exit_code = $toolExit
        summary   = $toolSummary
        log_dir   = $toolLogDir
    }
    checks         = $checks
    summary        = $summary
    failures       = $failures
}

$document | ConvertTo-Json -Depth 12 | Set-Content -Path $outPath -Encoding utf8
Write-Host ""
Write-Host ("checks {0}/{1} passed, tests={2}, skipped={3}, device={4}" -f `
    $summary.check_passed, $summary.check_total, $summary.test_count, $summary.skipped, $device)
Write-Host "wrote $outPath"
if ($failures.Count -gt 0) { exit 1 }
exit 0