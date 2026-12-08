param(
    # 机器可读结果（必填）
    [Parameter(Mandatory = $true)][string]$Out,
    # 逐条日志目录（必填）
    [Parameter(Mandatory = $true)][string]$LogDir,
    # unittest 发现模式
    [string]$Pattern = "test_*.py",
    # Python 解释器
    [string]$Python = "python",
    # 只跑资源遥测相关测试（默认跑全部离线测试）
    [switch]$ResourceOnly
)

# ─────────────────────────────────────────────────────────────────────────────
# MCP 工具侧离线验证执行器（rh10-tool-metrics 载体）
#
# 为什么需要它：证据门禁的 Assert-TestCommand 只接受 ctest / cmake / pwsh -File /
# build 目录下的 exe 四种命令形态，裸 `python -m unittest` 无法作为 tests 证据入库。
# 本脚本把 doc/resource-handle-tool-source.md §3 的两条离线验证入口固化成
# `pwsh -File` 通道，并产出机器可读结果，避免把「跑过了」写成不可复核的口头结论。
#
# 两条入口：
#   · python -B -m unittest discover -s tools/ulre-mcp-server -p "test_*.py"
#   · python -B tools/ulre-mcp-server/selftest.py
#
# 判定口径：
#   · unittest 以退出码为准，同时记录 Ran N tests 与 skipped 数（夹具缺失的
#     GPU 覆盖测试默认 skip，属既有基线，不算失败）；
#   · selftest 以退出码 + 末行完成标记为准，并记录 [PASS] 项数；
#   · 任一条失败即整体失败，不做「部分通过」放行。
#
# 退出码：0 = 两条入口全部通过；1 = 存在失败；2 = 参数阻断。
# ─────────────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Continue"

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
Set-Location $repoRoot

$outPath = $Out
if (-not [IO.Path]::IsPathRooted($outPath)) { $outPath = Join-Path $repoRoot $outPath }
$logRoot = $LogDir
if (-not [IO.Path]::IsPathRooted($logRoot)) { $logRoot = Join-Path $repoRoot $logRoot }
New-Item -ItemType Directory -Force -Path $logRoot | Out-Null
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $outPath) | Out-Null

$toolDir = Join-Path $repoRoot "tools\ulre-mcp-server"
if (-not (Test-Path $toolDir)) { Write-Host "FAIL: 缺少 tools/ulre-mcp-server"; exit 2 }
if ($ResourceOnly) { $Pattern = "test_resource_telemetry.py" }

$pythonVersion = (& $Python --version 2>&1) -join " "
if ($LASTEXITCODE -ne 0) { Write-Host "FAIL: 无法运行 $Python"; exit 2 }

$entries = @()
$failures = @()

function Invoke-ToolCheck([string]$name, [string[]]$argv, [string]$log) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    & $Python @argv > $log 2>&1
    $code = $LASTEXITCODE
    $sw.Stop()
    $lines = @(Get-Content -Path $log -ErrorAction SilentlyContinue)
    return [ordered]@{
        name      = $name
        command   = ("$Python " + ($argv -join " "))
        exit_code = $code
        seconds   = [math]::Round($sw.Elapsed.TotalSeconds, 1)
        log       = $log
        lines     = $lines
    }
}

# ── 入口 1：unittest 发现 ────────────────────────────────────────────────────
$unitLog = Join-Path $logRoot "unittest.txt"
$unit = Invoke-ToolCheck "unittest" @("-B", "-m", "unittest", "discover", "-s", "tools/ulre-mcp-server", "-p", $Pattern) $unitLog
$ranLine = @($unit.lines | Where-Object { $_ -match '^Ran \d+ tests?' })
$testCount = 0
if ($ranLine.Count -gt 0 -and $ranLine[0] -match '^Ran (\d+) tests?') { $testCount = [int]$Matches[1] }
$skipped = 0
$okLine = @($unit.lines | Where-Object { $_ -match '^OK' })
if ($okLine.Count -gt 0 -and $okLine[0] -match 'skipped=(\d+)') { $skipped = [int]$Matches[1] }
$failedLine = @($unit.lines | Where-Object { $_ -match '^FAILED' })
$unitPassed = ($unit.exit_code -eq 0) -and ($okLine.Count -gt 0) -and ($failedLine.Count -eq 0) -and ($testCount -gt 0)
$entries += [ordered]@{
    name        = $unit.name
    command     = $unit.command
    exit_code   = $unit.exit_code
    passed      = $unitPassed
    seconds     = $unit.seconds
    log         = $unit.log
    test_count  = $testCount
    skipped     = $skipped
    verdict     = if ($okLine.Count -gt 0) { $okLine[0] } elseif ($failedLine.Count -gt 0) { $failedLine[0] } else { "" }
}
Write-Host ("UNIT  exit={0} tests={1} skipped={2} passed={3} {4:N1}s" -f $unit.exit_code, $testCount, $skipped, $unitPassed, $unit.seconds)
if (-not $unitPassed) { $failures += "unittest" }

# ── 入口 2：selftest ─────────────────────────────────────────────────────────
$selfLog = Join-Path $logRoot "selftest.txt"
$self = Invoke-ToolCheck "selftest" @("-B", "tools/ulre-mcp-server/selftest.py") $selfLog
$passCount = @($self.lines | Where-Object { $_ -match '^\[PASS\]' }).Count
$failCount = @($self.lines | Where-Object { $_ -match '^\[FAIL' }).Count
$complete = @($self.lines | Where-Object { $_ -match 'ULRE MCP selftest complete' }).Count
$selfPassed = ($self.exit_code -eq 0) -and ($failCount -eq 0) -and ($complete -gt 0) -and ($passCount -gt 0)
$entries += [ordered]@{
    name        = $self.name
    command     = $self.command
    exit_code   = $self.exit_code
    passed      = $selfPassed
    seconds     = $self.seconds
    log         = $self.log
    pass_count  = $passCount
    fail_count  = $failCount
    verdict     = if ($complete -gt 0) { "complete" } else { "incomplete" }
}
Write-Host ("SELF  exit={0} pass={1} fail={2} passed={3} {4:N1}s" -f $self.exit_code, $passCount, $failCount, $selfPassed, $self.seconds)
if (-not $selfPassed) { $failures += "selftest" }

$passed = @($entries | Where-Object { $_.passed }).Count
$result = [ordered]@{
    schema       = "ulre.tool-tests/1"
    generated_at = (Get-Date).ToString("yyyy-MM-ddTHH:mm:ss")
    verified_at  = (Get-Date).ToString("yyyy-MM-ddTHH:mm:ss")
    repo_root    = $repoRoot
    python       = $pythonVersion
    pattern      = $Pattern
    tool_dir     = "tools/ulre-mcp-server"
    checks       = $entries
    summary      = [ordered]@{
        check_total   = $entries.Count
        check_passed  = $passed
        check_failed  = $entries.Count - $passed
        test_count    = $testCount
        skipped       = $skipped
        selftest_pass = $passCount
        failure_count = $failures.Count
    }
    failures     = $failures
}
$result | ConvertTo-Json -Depth 8 | Set-Content -Path $outPath -Encoding UTF8
Write-Host ("SUMMARY checks={0}/{1} tests={2} skipped={3} selftest_pass={4} failures={5}" -f `
        $passed, $entries.Count, $testCount, $skipped, $passCount, $failures.Count)
foreach ($f in $failures) { Write-Host "  FAIL $f" }
Write-Host "OUT=$outPath"
if ($failures.Count -gt 0) { exit 1 }
exit 0