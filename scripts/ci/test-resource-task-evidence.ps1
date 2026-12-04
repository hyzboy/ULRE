<#
.SYNOPSIS
    check-resource-task-evidence.ps1 的行为测试。

.DESCRIPTION
    门禁脚本本身也必须被测试：它既要拒绝不完整证据，也不能因过度严格而拒绝
    合法证据。本测试在临时目录构造 5 份证据，逐份运行门禁并断言退出码与关键
    拒绝原因。任何断言不符即退出码 1。

    用例：
      C1 合法调查任务                              → 0
      C2 前置 pending + 空证据 + 假提交 + 陈旧构建  → 1，且命中各自原因
      C3 测试被 SKIP                                → 1，且点名 SKIP
      C4 推送 ref 未到达期望 SHA                    → 1
      C5 合法实现任务（真实提交 + 新鲜构建 + 测试）  → 0

.EXAMPLE
    pwsh scripts/ci/test-resource-task-evidence.ps1
#>

$ErrorActionPreference = "Stop"

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$repoRoot  = (Resolve-Path (Join-Path $scriptDir "..\..")).Path
$gate      = Join-Path $scriptDir "check-resource-task-evidence.ps1"
$tmp       = Join-Path ([IO.Path]::GetTempPath()) ("rh-gate-selftest-" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Force -Path $tmp | Out-Null

$failures = New-Object System.Collections.Generic.List[string]
$passed   = 0

function Invoke-Gate([string]$name, [object]$doc) {
    $path = Join-Path $tmp "$name.json"
    $doc | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $path -Encoding utf8

    $out = & pwsh -NoProfile -File $gate -Evidence $path 2>&1
    return [pscustomobject]@{ Code = $LASTEXITCODE; Out = ($out -join "`n") }
}

function Expect([string]$case, $result, [int]$exitCode, [string[]]$needles) {
    $ok = $true

    if ($result.Code -ne $exitCode) {
        $failures.Add("$case 退出码 $($result.Code)，期望 $exitCode")
        $ok = $false
    }
    foreach ($n in $needles) {
        if ($result.Out -notlike "*$n*") {
            $failures.Add("$case 输出缺少原因：$n")
            $ok = $false
        }
    }

    if ($ok) {
        Write-Host "  PASS  $case" -ForegroundColor Green
        $script:passed++
    }
    else {
        Write-Host "  FAIL  $case" -ForegroundColor Red
    }
}

$head = (& git -C $repoRoot rev-parse HEAD).Trim()

# 需要一个真实提交：取最近一次改动 doc/resource-handle-reaudit.md 的提交。
$commit = (& git -C $repoRoot log -1 --format=%H -- doc/resource-handle-reaudit.md).Trim()
if ($commit -eq "") {
    Write-Host "FAIL: 找不到可用于测试的真实提交" -ForegroundColor Red
    exit 1
}

$verifiedNow = (Get-Date).ToString("yyyy-MM-ddTHH:mm:ss")

Write-Host "== 门禁自测（临时目录 $tmp）=="

# ── C1：合法调查任务 ───────────────────────────────────────────────────────
$c1 = @{
    task          = "rh0-reaudit"
    kind          = "investigation"
    commit        = $commit
    prerequisites = @()
    acceptance    = @(@{ item = "逐项结论"; status = "met"; evidence = "doc/x 表1" })
    deliverables  = @("doc/resource-handle-reaudit.md")
}
Expect "C1 合法调查任务" (Invoke-Gate "c1" $c1) 0 @("RESULT: PASS")

# ── C2：前置 pending + 空证据 + 假提交 + 陈旧构建 ──────────────────────────
$c2 = @{
    task          = "rh2-borrow"
    kind          = "implementation"
    commit        = "0000000000000000000000000000000000000000"
    prerequisites = @(@{ id = "rh2-domain-close-leases"; status = "pending"; evidence = "" })
    acceptance    = @(@{ item = "借用租约"; status = "partial"; evidence = "" })
    sources       = @("inc/hgl/core/ResourceBorrow.h")
    build         = @{ config = "debug"; command = "ctest -R x"; exit_code = 1; verified_at = "2020-01-01T00:00:00" }
    tests         = @(@{ name = "TestResourceBorrow"; command = "ctest"; exit_code = 0; passed = $true })
}
Expect "C2 前置/证据/提交/构建均不合格" (Invoke-Gate "c2" $c2) 1 @(
    "前置 rh2-domain-close-leases 尚未 done",
    "状态不是 met",
    "不存在于本仓库",
    "不是 cmake --build 调用",
    "属旧构建"
)

# ── C3：测试 SKIP ─────────────────────────────────────────────────────────
$c3 = @{
    task          = "rh2-borrow"
    kind          = "implementation"
    commit        = $commit
    prerequisites = @()
    acceptance    = @(@{ item = "借用"; status = "met"; evidence = "x" })
    sources       = @("doc/resource-handle-reaudit.md")
    build         = @{ config = "build"; command = "cmake --build build --target X"; exit_code = 0; verified_at = $verifiedNow }
    tests         = @(@{ name = "TestResourceBorrow"; command = "ctest"; exit_code = 0; passed = $true; skipped = $true })
}
Expect "C3 SKIP 不能作为通过证据" (Invoke-Gate "c3" $c3) 1 @("被 SKIP")

# ── C4：推送 ref 未到达 ───────────────────────────────────────────────────
$c4 = @{
    task          = "rh11-push-remotes"
    kind          = "push"
    prerequisites = @()
    acceptance    = @(@{ item = "远端"; status = "met"; evidence = "x" })
    remotes       = @(@{ remote = "github"; ref = "refs/heads/x"; expected_sha = $head; actual_sha = "1" * 40; exit_code = 0 })
}
Expect "C4 远端未到达期望 SHA" (Invoke-Gate "c4" $c4) 1 @("未到达期望提交")

# ── C5：合法实现任务 ─────────────────────────────────────────────────────
$c5 = @{
    task          = "rh0-evidence-gate"
    kind          = "implementation"
    commit        = $commit
    prerequisites = @(@{ id = "rh0-reaudit"; status = "done"; evidence = "commit fe4f3a67" })
    acceptance    = @(@{ item = "拒绝不完整证据"; status = "met"; evidence = "C2/C3/C4 用例" })
    sources       = @("doc/resource-handle-reaudit.md")
    build         = @{ config = "build"; command = "cmake --build build --target all"; exit_code = 0; verified_at = $verifiedNow }
    tests         = @(@{ name = "gate-self-test"; command = "pwsh scripts/ci/test-resource-task-evidence.ps1"; exit_code = 0; passed = $true; skipped = $false })
}
Expect "C5 合法实现任务" (Invoke-Gate "c5" $c5) 0 @("RESULT: PASS")

Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue

Write-Host ""
if ($failures.Count -eq 0) {
    Write-Host "=== 门禁自测：$passed/5 通过 ===" -ForegroundColor Green
    exit 0
}

foreach ($f in $failures) { Write-Host "  - $f" -ForegroundColor Red }
Write-Host "=== 门禁自测失败（$($failures.Count) 项）===" -ForegroundColor Red
exit 1
