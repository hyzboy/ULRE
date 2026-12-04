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
    prerequisites = @(@{ id = "rh0-reaudit"; status = "done"; evidence = "commit $commit"; commit = $commit })
    acceptance    = @(@{ item = "拒绝不完整证据"; status = "met"; evidence = "C2/C3/C4 用例" })
    sources       = @("doc/resource-handle-reaudit.md")
    build         = @{ config = "build"; command = "cmake --build build --target all"; exit_code = 0; verified_at = $verifiedNow }
    tests         = @(@{ name = "gate-self-test"; command = "pwsh scripts/ci/test-resource-task-evidence.ps1"; exit_code = 0; passed = $true; skipped = $false })
}
Expect "C5 合法实现任务" (Invoke-Gate "c5" $c5) 0 @("RESULT: PASS")

# ── C6：遗漏权威任务图中的前置 ─────────────────────────────────────────────
$c6 = @{
    task          = "rh2-borrow"
    kind          = "implementation"
    commit        = $commit
    prerequisites = @(@{ id = "rh1-domain-close"; status = "done"; evidence = "x"; commit = $commit })
    acceptance    = @(@{ item = "借用"; status = "met"; evidence = "x" })
    sources       = @("doc/resource-handle-reaudit.md")
    build         = @{ config = "build"; command = "cmake --build build --target X"; exit_code = 0; verified_at = $verifiedNow }
    tests         = @(@{ name = "T"; command = "ctest -R T"; exit_code = 0; passed = $true })
}
Expect "C6 不得遗漏任务图前置" (Invoke-Gate "c6" $c6) 1 @("缺少权威前置 rh1-authority-access")

# ── C7：前置证据链失效 ────────────────────────────────────────────────────
$c7 = @{
    task          = "rh0-evidence-gate"
    kind          = "implementation"
    commit        = $commit
    prerequisites = @(@{ id = "rh0-reaudit"; status = "done"; evidence = "不存在的证据.json" })
    acceptance    = @(@{ item = "x"; status = "met"; evidence = "x" })
    sources       = @("doc/resource-handle-reaudit.md")
    build         = @{ config = "build"; command = "cmake --build build --target X"; exit_code = 0; verified_at = $verifiedNow }
    tests         = @(@{ name = "T"; command = "ctest -R T"; exit_code = 0; passed = $true })
}
Expect "C7 前置证据链必须可验证" (Invoke-Gate "c7" $c7) 1 @("证据文件不存在")

# ── C8：未知任务 / 管道掩盖退出码 ─────────────────────────────────────────
$c8 = @{
    task          = "rh9-not-in-graph"
    kind          = "implementation"
    commit        = $commit
    prerequisites = @()
    acceptance    = @(@{ item = "x"; status = "met"; evidence = "x" })
    sources       = @("doc/resource-handle-reaudit.md")
    build         = @{ config = "build"; command = "cmake --build build --target X | Out-Null"; exit_code = 0; verified_at = $verifiedNow }
    tests         = @(@{ name = "T"; command = "ctest -R T | Select-String x"; exit_code = 0; passed = $true })
}
Expect "C8 未知任务与管道证据被拒" (Invoke-Gate "c8" $c8) 1 @(
    "不在权威任务图中",
    "含管道"
)

Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue

# ── G1：权威任务图自身完整性（节点/边/无环/推送依赖全量）─────────────────
$graphPath = Join-Path $repoRoot "doc\resource-handle-task-graph.json"
if (-not (Test-Path -LiteralPath $graphPath)) {
    $failures.Add("权威任务图不存在：doc/resource-handle-task-graph.json")
}
else {
    $graph = Get-Content -LiteralPath $graphPath -Raw | ConvertFrom-Json
    $ids   = @{}
    $deps  = @{}
    foreach ($t in @($graph.tasks)) {
        $tid = [string]$t.id
        $ids[$tid] = $true
        $deps[$tid] = @(@($t.prerequisites) | ForEach-Object { [string]$_ } | Where-Object { $_ -ne "" })
    }

    $graphOk = $true
    if ($ids.Count -ne 114) { $failures.Add("任务图节点数 $($ids.Count)，期望 114"); $graphOk = $false }
    $edgeCount = 0
    foreach ($k in $deps.Keys) { $edgeCount += @($deps[$k]).Count }
    if ($edgeCount -ne 439) { $failures.Add("任务图边数 $edgeCount，期望 439"); $graphOk = $false }

    foreach ($k in $deps.Keys) {
        foreach ($d in @($deps[$k])) {
            if (-not $ids.ContainsKey($d)) {
                $failures.Add("任务 $k 依赖不存在的 $d"); $graphOk = $false
            }
        }
    }

    # Kahn 拓扑排序：剩余节点 ⇒ 存在环
    $remaining = @{}
    foreach ($k in $deps.Keys) { $remaining[$k] = [System.Collections.Generic.HashSet[string]]::new([string[]]@($deps[$k])) }
    $done = [System.Collections.Generic.HashSet[string]]::new()
    $progress = $true
    while ($progress) {
        $progress = $false
        foreach ($k in @($remaining.Keys)) {
            if ($done.Contains($k)) { continue }
            $ready = $true
            foreach ($d in $remaining[$k]) { if (-not $done.Contains($d)) { $ready = $false; break } }
            if ($ready) { [void]$done.Add($k); $progress = $true }
        }
    }
    if ($done.Count -ne $ids.Count) {
        $failures.Add("任务图存在环：仅 $($done.Count)/$($ids.Count) 可拓扑排序"); $graphOk = $false
    }

    $pushDeps = @($deps["rh11-push-remotes"])
    if ($pushDeps.Count -ne 113) {
        $failures.Add("rh11-push-remotes 依赖 $($pushDeps.Count) 项，期望 113"); $graphOk = $false
    }
    foreach ($k in $ids.Keys) {
        if ($k -eq "rh11-push-remotes") { continue }
        if ($pushDeps -notcontains $k) {
            $failures.Add("rh11-push-remotes 未依赖 $k"); $graphOk = $false
        }
    }

    if ($graphOk) {
        Write-Host "  PASS  G1 任务图 114 节点 / 439 边 / 无环 / 推送全量依赖" -ForegroundColor Green
        $passed++
    }
    else { Write-Host "  FAIL  G1 任务图完整性" -ForegroundColor Red }
}

Write-Host ""
if ($failures.Count -eq 0) {
    Write-Host "=== 门禁自测：$passed/9 通过 ===" -ForegroundColor Green
    exit 0
}

foreach ($f in $failures) { Write-Host "  - $f" -ForegroundColor Red }
Write-Host "=== 门禁自测失败（$($failures.Count) 项）===" -ForegroundColor Red
exit 1
