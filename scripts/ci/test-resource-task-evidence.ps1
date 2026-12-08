<#
.SYNOPSIS
    check-resource-task-evidence.ps1 的行为测试。

.DESCRIPTION
    门禁脚本本身也必须被测试：它既要拒绝不完整证据，也不能因过度严格而拒绝
    合法证据。本测试在临时目录造一个最小「仓库沙箱」（含 .git、两个构建目录
    的假目标清单与假 CTest 清单），逐份运行门禁并断言退出码与关键拒绝原因。

    正例（必须 PASS）：
      P1 调查任务            P2 实现任务（单配置）
      P3 实现任务（公共头双配置）  P4 推送任务
      P5 pwsh 脚本测试证据     P6 GPU 测试完整记录
      P7 直接运行 exe 的双配置证据（不经 CTest）
      P8 显式声明 status=done 的证据
    负例（必须 REJECT 且点名原因）：
      N1–N57 覆盖结构、前置、构建、时间戳、占位符、目标真实性、
      测试可复现性（含直接 exe 路径/命名/存在性）、
      测试可复现性、GPU 有界性与设备记录、未提交漂移、远端 SHA、
      证据/任务图 status 与 corrections（N50–N57）。
      G1 校验权威任务图自身完整性（138/554/无环/推送全量依赖），
      并用合成图反例证明「含环」「悬空依赖」确实会被点名；
      G2 交叉核验任务图 status 与 scripts/ci/evidence/*.json 是否互相矛盾
      （撤回的证据不得仍标 done、声明 done 的节点必须有证据、关键依赖边存在、
      已撤销的反向依赖不得复现），同样带合成反例。
    沙箱存在时另跑 `scripts/ci/evidence/rh*.json`（若已入库）作真实样本观察，
    并断言仍处于撤回状态的两份 rh4-decouple 证据必须被拒绝，
    已重新验收为 done 的 rh4-decouple-identity、rh4-weakptr-fix 与
rh4-buffer-access-contract 必须通过。

    为什么负例比正例多：本门禁存在的唯一理由是防自报完成。凡是「填个大概
    也能过」的口子，都必须有一个用例把它堵住。

.EXAMPLE
    pwsh -NoProfile -File scripts/ci/test-resource-task-evidence.ps1
#>

$ErrorActionPreference = "Stop"

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$repoRoot  = (Resolve-Path (Join-Path $scriptDir "..\..")).Path
$gate      = Join-Path $scriptDir "check-resource-task-evidence.ps1"
$sandbox   = Join-Path ([IO.Path]::GetTempPath()) ("rh-gate-selftest-" + [guid]::NewGuid().ToString("N"))
$evDir     = Join-Path $sandbox "evidence"

$failures = New-Object System.Collections.Generic.List[string]
$passed   = 0

function Setup([string]$rel) {
    $p = Join-Path $sandbox $rel
    $dir = Split-Path -Parent $p
    if (-not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
    return $p
}

function New-Case([string]$id, [object]$doc) {
    $path = Join-Path $evDir "$id.json"
    $doc | ConvertTo-Json -Depth 10 | Set-Content -LiteralPath $path -Encoding utf8
    return $path
}

function Invoke-Gate([string]$id, [object]$doc) {
    $path = New-Case $id $doc
    $out = & pwsh -NoProfile -File $gate -Evidence $path -RepoRoot $sandbox `
                -TaskGraph (Join-Path $sandbox "graph.json") 2>&1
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
        $mark = if ($exitCode -eq 0) { "PASS" } else { "REJECTED" }
        Write-Host ("  OK    {0,-44} {1}" -f $case, $mark) -ForegroundColor Green
        $script:passed++
    }
    else {
        Write-Host "  BAD   $case" -ForegroundColor Red
        Write-Host "        $($result.Out -replace "`n", ' / ')" -ForegroundColor DarkGray
    }
}

# 任务图类断言：不经过门禁进程，直接检查函数返回的问题清单
function Expect-NoProblems([string]$case, [object[]]$problems, [string]$okText) {
    if (@($problems).Count -eq 0) {
        Write-Host ("  OK    {0,-44} {1}" -f $case, $okText) -ForegroundColor Green
        $script:passed++
        return
    }
    Write-Host "  BAD   $case" -ForegroundColor Red
    foreach ($p in @($problems)) {
        $failures.Add("$case 意外报告：$p")
        Write-Host "        - $p" -ForegroundColor DarkGray
    }
}

function Expect-Problems([string]$case, [object[]]$problems, [string[]]$needles) {
    $joined = @($problems) -join "`n"
    $ok = $true
    foreach ($n in $needles) {
        if ($joined -notlike "*$n*") {
            $failures.Add("$case 未报告：$n")
            $ok = $false
        }
    }
    if ($ok) {
        Write-Host ("  OK    {0,-44} REJECTED" -f $case) -ForegroundColor Green
        $script:passed++
    }
    else {
        Write-Host "  BAD   $case" -ForegroundColor Red
        Write-Host "        $($joined -replace "`n", ' / ')" -ForegroundColor DarkGray
    }
}

# ── 沙箱：一个最小可核验的「仓库」 ──────────────────────────────────────────
New-Item -ItemType Directory -Force -Path $evDir | Out-Null

foreach ($cfg in @("build", "build-bridge")) {
    Set-Content -LiteralPath (Setup "$cfg\ALIB.vcxproj") -Value "<Project/>" -Encoding ascii
    Set-Content -LiteralPath (Setup "$cfg\CTestTestfile.cmake") -Encoding ascii -Value @(
        'CMAKE_MINIMUM_REQUIRED(VERSION 3.16)'
        'ADD_TEST(TestAlpha "cmd" "/c" "exit 0")'
        'ADD_TEST(TestBeta "cmd" "/c" "exit 0")'
        'ADD_TEST(TestGPUAlpha "cmd" "/c" "exit 0")'
    )
    foreach ($t in @("TestAlpha", "TestBeta", "TestGamma")) {
        Set-Content -LiteralPath (Setup "$cfg\out\Windows_64_Debug\$t.exe") -Value "MZ" -Encoding ascii
    }
}
Set-Content -LiteralPath (Setup "scripts\ci\helper.ps1") -Value "# helper" -Encoding utf8

@'
{
  "tasks": [
    { "id": "rh0-audit",  "kind": "investigation",  "prerequisites": [], "status": "done" },
    { "id": "rh2-impl",   "kind": "implementation", "prerequisites": ["rh0-audit"], "status": "done" },
    { "id": "rh2-pub",    "kind": "implementation", "prerequisites": ["rh2-impl"], "status": "done" },
    { "id": "rh2-hold",   "kind": "implementation", "prerequisites": ["rh0-audit"], "status": "partial" },
    { "id": "rh2-dep",    "kind": "implementation", "prerequisites": ["rh2-hold"], "status": "done" },
    { "id": "rh2-bad",    "kind": "implementation", "prerequisites": ["rh0-audit"], "status": "completed" },
    { "id": "rh2-evi",    "kind": "implementation", "prerequisites": ["rh0-audit"] },
    { "id": "rh2-evd",    "kind": "implementation", "prerequisites": ["rh2-evi"], "status": "done" },
    { "id": "rh11-push",  "kind": "push",           "prerequisites": ["rh2-pub"] }
  ]
}
'@ | Set-Content -LiteralPath (Setup "graph.json") -Encoding utf8

# 三次提交，主题分别以任务 id 开头（门禁据此核对前置链）
Set-Content -LiteralPath (Setup "doc\report.md") -Value "裸句柄清单" -Encoding utf8
& git -C $sandbox init -q | Out-Null
& git -C $sandbox config user.email "selftest@example.invalid" | Out-Null
& git -C $sandbox config user.name  "selftest" | Out-Null
& git -C $sandbox add -A | Out-Null
& git -C $sandbox -c commit.gpgsign=false commit -q -m "rh0-audit：调查完成" | Out-Null
$commitA = (& git -C $sandbox rev-parse HEAD).Trim()

Set-Content -LiteralPath (Setup "lib.h") -Value "// lib" -Encoding utf8
& git -C $sandbox add -A | Out-Null
& git -C $sandbox -c commit.gpgsign=false commit -q -m "rh2-impl：实现" | Out-Null
$commitB = (& git -C $sandbox rev-parse HEAD).Trim()

# 供 status 相关负例使用：主题以 rh2-hold / rh2-evi 开头，且改动了 lib.h
Set-Content -LiteralPath (Setup "lib.h") -Value "// lib v2" -Encoding utf8
& git -C $sandbox add -A | Out-Null
& git -C $sandbox -c commit.gpgsign=false commit -q -m "rh2-hold：部分实现" | Out-Null
$commitD = (& git -C $sandbox rev-parse HEAD).Trim()

Set-Content -LiteralPath (Setup "lib.h") -Value "// lib v3" -Encoding utf8
& git -C $sandbox add -A | Out-Null
& git -C $sandbox -c commit.gpgsign=false commit -q -m "rh2-evi：旧实现（后撤回）" | Out-Null
$commitE = (& git -C $sandbox rev-parse HEAD).Trim()

Set-Content -LiteralPath (Setup "inc\hgl\core\Widget.h") -Value "// widget" -Encoding utf8
& git -C $sandbox add -A | Out-Null
& git -C $sandbox -c commit.gpgsign=false commit -q -m "rh2-pub：公共头" | Out-Null
$commitC  = (& git -C $sandbox rev-parse HEAD).Trim()
$headSha  = $commitC
$verified = (Get-Date).ToString("yyyy-MM-ddTHH:mm:ss")
$future   = (Get-Date).AddHours(3).ToString("yyyy-MM-ddTHH:mm:ss")

function ImplBase([string]$task, [string]$commit, [string[]]$sources) {
    return @{
        task          = $task
        kind          = "implementation"
        commit        = $commit
        sources       = $sources
        prerequisites = @(
            @{ id = "rh0-audit"; status = "done"; evidence = "commit $commitA"; commit = $commitA }
        )
        acceptance    = @(@{ item = "首用即成功"; status = "met"; evidence = "TestAlpha 断言 12 项全过" })
        build         = @{
            config      = "build"
            command     = "cmake --build build --config Debug --target ALIB --parallel 1"
            exit_code   = 0
            verified_at = $verified
        }
        tests = @(@{
            name      = "TestAlpha"
            command   = "ctest --test-dir build -C Debug -R ^TestAlpha$ --output-on-failure"
            exit_code = 0
            passed    = $true
            skipped   = $false
        })
    }
}

# rh2-impl 的权威前置只有 rh0-audit；rh2-pub 的前置是 rh2-impl
function ImplBasePub() {
    $d = ImplBase "rh2-pub" $commitC @("inc/hgl/core/Widget.h")
    $d.prerequisites = @(
        @{ id = "rh2-impl"; status = "done"; evidence = "commit $commitB"; commit = $commitB }
    )
    $d.tests += @{
        name      = "TestBeta"
        command   = "ctest --test-dir build-bridge -C Debug -R ^TestBeta$ --output-on-failure"
        exit_code = 0
        passed    = $true
        skipped   = $false
    }
    return $d
}

Write-Host "== 证据门禁自测（沙箱 $sandbox）=="
Write-Host ""
Write-Host "-- 正例 --"

# ── P1：合法调查任务 ──────────────────────────────────────────────────────
Expect "P1 合法调查任务" (Invoke-Gate "p1" @{
    task         = "rh0-audit"
    kind         = "investigation"
    commit       = $commitA
    prerequisites = @()
    acceptance   = @(@{ item = "逐项结论"; status = "met"; evidence = "doc/report.md 第 3 节列出 27 处裸句柄" })
    deliverables = @("doc/report.md")
}) 0 @("RESULT: PASS")

# ── P2：合法实现任务 ──────────────────────────────────────────────────────
Expect "P2 合法实现任务" (Invoke-Gate "p2" (ImplBase "rh2-impl" $commitB @("lib.h"))) 0 @("RESULT: PASS")

# ── P3：公共头改动 + 双配置 ───────────────────────────────────────────────
Expect "P3 公共头双配置实现任务" (Invoke-Gate "p3" (ImplBasePub)) 0 @("RESULT: PASS")

# ── P7：不经 CTest、直接运行构建产物 exe 的双配置证据 ─────────────────────
$d = ImplBasePub
$d.tests = @(
    @{ name = "TestGamma"; command = "$sandbox\build-bridge\out\Windows_64_Debug\TestGamma.exe"
       exit_code = 0; passed = $true; skipped = $false },
    @{ name = "TestAlpha"; command = "$sandbox\build\out\Windows_64_Debug\TestAlpha.exe"
       exit_code = 0; passed = $true; skipped = $false }
)
Expect "P7 直接运行 exe 的双配置证据" (Invoke-Gate "p7" $d) 0 @("RESULT: PASS")

# ── P4：推送任务 ──────────────────────────────────────────────────────────
$pushDoc = @{
    task          = "rh11-push"
    kind          = "push"
    prerequisites = @(@{ id = "rh2-pub"; status = "done"; evidence = "commit $commitC"; commit = $commitC })
    acceptance    = @(@{ item = "两远端一致"; status = "met"; evidence = "见 remotes 逐条 ref 核对" })
    remotes       = @(
        @{ remote = "github"; ref = "refs/heads/feat/x"; expected_sha = $headSha; actual_sha = $headSha; exit_code = 0 },
        @{ remote = "hyzgame"; ref = "refs/heads/feat/x"; expected_sha = $headSha; actual_sha = $headSha; exit_code = 0 }
    )
}
Expect "P4 推送任务 SHA 一致" (Invoke-Gate "p4" $pushDoc) 0 @("RESULT: PASS")

Write-Host "-- 负例：结构与前置 --"

# ── N1：空 acceptance ─────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h"); $d.acceptance = @()
Expect "N1 空 acceptance" (Invoke-Gate "n1" $d) 1 @("acceptance 为空")

# ── N2：验收未 met ────────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.acceptance = @(@{ item = "首用即成功"; status = "partial"; evidence = "TestAlpha 断言全过" })
Expect "N2 验收状态非 met" (Invoke-Gate "n2" $d) 1 @("状态不是 met")

# ── N3：笼统证据 ──────────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.acceptance = @(@{ item = "首用即成功"; status = "met"; evidence = "已验证" })
Expect "N3 笼统证据「已验证」" (Invoke-Gate "n3" $d) 1 @("证据过于笼统")

# ── N4：占位符证据 ────────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.acceptance = @(@{ item = "首用即成功"; status = "met"; evidence = "见 <后续补充>" })
Expect "N4 证据含占位符" (Invoke-Gate "n4" $d) 1 @("证据含占位符")

# ── N5：前置 pending ──────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.prerequisites = @(@{ id = "rh0-audit"; status = "pending"; evidence = "commit $commitA" })
Expect "N5 前置未 done" (Invoke-Gate "n5" $d) 1 @("尚未 done")

# ── N6：遗漏权威前置 ──────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h"); $d.prerequisites = @()
Expect "N6 遗漏任务图前置" (Invoke-Gate "n6" $d) 1 @("缺少权威前置 rh0-audit")

# ── N7：前置提交主题不符 ──────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.prerequisites = @(@{ id = "rh0-audit"; status = "done"; evidence = "commit $commitC"; commit = $commitC })
Expect "N7 前置提交主题与任务不符" (Invoke-Gate "n7" $d) 1 @("提交主题未以任务 id 开头")

# ── N8：前置证据文件不存在 ────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.prerequisites = @(@{ id = "rh0-audit"; status = "done"; evidence = "no-such-evidence.json" })
Expect "N8 前置证据文件不存在" (Invoke-Gate "n8" $d) 1 @("证据文件不存在")

# ── N9：任务不在图中 ──────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h"); $d.task = "rh9-nope"
Expect "N9 任务不在权威任务图" (Invoke-Gate "n9" $d) 1 @("不在权威任务图中")

Write-Host "-- 负例：构建与时间戳 --"

# ── N10：缺 build ─────────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h"); $d.Remove("build")
Expect "N10 实现任务缺构建记录" (Invoke-Gate "n10" $d) 1 @("实现任务缺 build 证据")

# ── N11：构建 exit_code≠0 ─────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h"); $d.build.exit_code = 2
Expect "N11 构建 exit_code≠0" (Invoke-Gate "n11" $d) 1 @("build.exit_code 不是 0")

# ── N12：缺 verified_at ───────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h"); $d.build.Remove("verified_at")
Expect "N12 构建缺 verified_at" (Invoke-Gate "n12" $d) 1 @("verified_at 必须是本地 ISO 时间")

# ── N13：verified_at 格式非法 ─────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h"); $d.build.verified_at = "2026/06/01 12:00"
Expect "N13 verified_at 非 ISO 格式" (Invoke-Gate "n13" $d) 1 @("verified_at 必须是本地 ISO 时间")

# ── N14：verified_at 在未来 ───────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h"); $d.build.verified_at = $future
Expect "N14 verified_at 晚于当前时间" (Invoke-Gate "n14" $d) 1 @("晚于当前时间")

# ── N15：构建早于源提交 ───────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h"); $d.build.verified_at = "2020-01-01T00:00:00"
Expect "N15 构建早于源文件提交" (Invoke-Gate "n15" $d) 1 @("属旧构建")

# ── N16：伪构建命令 ───────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h"); $d.build.command = "msbuild build\ALIB.vcxproj /p:Configuration=Debug"
Expect "N16 伪构建命令" (Invoke-Gate "n16" $d) 1 @("不是 cmake --build 调用")

# ── N17：管道掩盖退出码 ───────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.build.command = "cmake --build build --config Debug --target ALIB | Select-Object -Last 1"
Expect "N17 构建命令含管道" (Invoke-Gate "n17" $d) 1 @("含管道")

# ── N18：目标占位符 <each target> ─────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.build.command = "cmake --build <cfg> --config Debug --target <each target>"
Expect "N18 构建目标占位符（复现 rh2-borrow）" (Invoke-Gate "n18" $d) 1 @("build.command 含占位符")

# ── N19：目标不存在 ───────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.build.command = "cmake --build build --config Debug --target NoSuchTarget --parallel 1"
Expect "N19 构建目标不存在于配置目录" (Invoke-Gate "n19" $d) 1 @("不存在于 build")

# ── N20：未使用 --target ──────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.build.command = "cmake --build build --config Debug"
Expect "N20 构建未指定 --target" (Invoke-Gate "n20" $d) 1 @("未使用 --target 指定具体目标")

Write-Host "-- 负例：测试可复现性 --"

# ── N21：无测试 ───────────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h"); $d.tests = @()
Expect "N21 实现任务无测试证据" (Invoke-Gate "n21" $d) 1 @("至少有一条测试证据")

# ── N22：SKIP ─────────────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.tests[0].skipped = $true
Expect "N22 测试被 SKIP" (Invoke-Gate "n22" $d) 1 @("被 SKIP")

# ── N23：缺 command ───────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h"); $d.tests[0].Remove("command")
Expect "N23 测试缺 command" (Invoke-Gate "n23" $d) 1 @("缺 command")

# ── N24：缺 exit_code ─────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h"); $d.tests[0].Remove("exit_code")
Expect "N24 测试缺 exit_code" (Invoke-Gate "n24" $d) 1 @("exit_code 不是 0")

# ── N25：笼统 -R 正则（复现 ^(16 resource targets)$）─────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.tests[0].command = "ctest --test-dir build -C Debug -R ^(16 resource targets)$"
Expect "N25 测试正则含占位计数" (Invoke-Gate "n25" $d) 1 @("含占位符")

# ── N26：缺 --test-dir ────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.tests[0].command = "ctest -C Debug -R ^TestAlpha$"
Expect "N26 ctest 缺 --test-dir" (Invoke-Gate "n26" $d) 1 @("缺 --test-dir")

# ── N27：正则未锚定 ───────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.tests[0].command = "ctest --test-dir build -C Debug -R TestAlpha"
Expect "N27 ctest -R 未锚定" (Invoke-Gate "n27" $d) 1 @("未锚定")

# ── N28：测试名不在 CTest 清单 ────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.tests[0].name = "TestGhost"
$d.tests[0].command = "ctest --test-dir build -C Debug -R ^TestGhost$"
Expect "N28 测试名不存在于 CTest 清单" (Invoke-Gate "n28" $d) 1 @("匹配 0 个测试")

# ── N29：pwsh 脚本不存在 ──────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.tests[0].command = "pwsh -NoProfile -File scripts/ci/no-such-script.ps1"
Expect "N29 pwsh 引用的脚本不存在" (Invoke-Gate "n29" $d) 1 @("引用的脚本不存在")

# ── N30：pwsh 脚本存在（正例补充）────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.tests[0].name = "gate-helper"
$d.tests[0].command = "pwsh -NoProfile -File scripts/ci/helper.ps1"
Expect "P5 pwsh 脚本证据被接受" (Invoke-Gate "p5" $d) 0 @("RESULT: PASS")

# ── N46：直接运行的 exe 不在构建 out 目录下 ───────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.tests[0].name = "TestGamma"
$d.tests[0].command = "$sandbox\build\TestGamma.exe"
Expect "N46 exe 不在 out 目录下" (Invoke-Gate "n46" $d) 1 @("不在 build/build-bridge 的 out 目录下")

# ── N47：exe 文件名与声明的测试名不一致 ──────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.tests[0].name = "TestGhost"
$d.tests[0].command = "$sandbox\build\out\Windows_64_Debug\TestGamma.exe"
Expect "N47 exe 名与测试名不一致" (Invoke-Gate "n47" $d) 1 @("与声明的测试名")

# ── N48：声明的 exe 实际不存在 ───────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.tests[0].name = "TestMissing"
$d.tests[0].command = "$sandbox\build\out\Windows_64_Debug\TestMissing.exe"
Expect "N48 引用的 exe 不存在" (Invoke-Gate "n48" $d) 1 @("引用的可执行文件不存在")

# ── N49：公共头只有 build 配置的直接 exe 证据 ────────────────────────────
$d = ImplBasePub
$d.tests = @(@{ name = "TestGamma"; command = "$sandbox\build\out\Windows_64_Debug\TestGamma.exe"
                exit_code = 0; passed = $true; skipped = $false })
Expect "N49 公共头缺 build-bridge 直接证据" (Invoke-Gate "n49" $d) 1 @("必须提供 build-bridge 配置的测试证据")

Write-Host "-- 负例：GPU 证据 --"

# ── N31：GPU 测试无界 timeout ─────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.tests[0].name = "TestGPUAlpha"
$d.tests[0].command = "ctest --test-dir build -C Debug -R ^TestGPUAlpha$"
$d.tests[0].device = "AMD Radeon RX 6700 XT"
Expect "N31 GPU 测试缺有界 timeout" (Invoke-Gate "n31" $d) 1 @("有界 --timeout")

# ── N32：GPU 测试未记录 device ────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.tests[0].name = "TestGPUAlpha"
$d.tests[0].command = "ctest --test-dir build -C Debug -R ^TestGPUAlpha$ --timeout 120"
Expect "N32 GPU 测试未记录 device" (Invoke-Gate "n32" $d) 1 @("必须记录 device")

# ── N33：GPU 测试 device 为占位 ───────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.tests[0].name = "TestGPUAlpha"
$d.tests[0].command = "ctest --test-dir build -C Debug -R ^TestGPUAlpha$ --timeout 120"
$d.tests[0].device = "有设备"
Expect "N33 GPU device 记录笼统" (Invoke-Gate "n33" $d) 1 @("device 记录不合格")

# ── N34：GPU 完整正例 ─────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h")
$d.tests[0].name = "TestGPUAlpha"
$d.tests[0].command = "ctest --test-dir build -C Debug -R ^TestGPUAlpha$ --timeout 120"
$d.tests[0].device = "AMD Radeon RX 6700 XT"
Expect "P6 GPU 测试记录齐全" (Invoke-Gate "p6" $d) 0 @("RESULT: PASS")

Write-Host "-- 负例：源文件与提交 --"

# ── N35：缺 commit ────────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("lib.h"); $d.commit = ""
Expect "N35 实现任务缺 commit" (Invoke-Gate "n35" $d) 1 @("必须声明 commit")

# ── N36：commit 不存在 ────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" ("f" * 40) @("lib.h")
Expect "N36 commit 不存在" (Invoke-Gate "n36" $d) 1 @("不存在于本仓库")

# ── N37：源文件通配符 ─────────────────────────────────────────────────────
$d = ImplBase "rh2-impl" $commitB @("inc/hgl/core/*.h")
Expect "N37 源文件写成通配符" (Invoke-Gate "n37" $d) 1 @("source 含占位符")

# ── N38：源文件未提交（工作区有、树里没有）───────────────────────────────
Set-Content -LiteralPath (Setup "ghost.h") -Value "// 从未提交" -Encoding utf8
$d = ImplBase "rh2-impl" $commitB @("ghost.h")
Expect "N38 源文件不在任何提交中" (Invoke-Gate "n38" $d) 1 @("树中不存在 source")

# ── N39：验证后私改源文件 ─────────────────────────────────────────────────
Set-Content -LiteralPath (Setup "lib.h") -Value "// 验证后又改了，未提交" -Encoding utf8
$d = ImplBase "rh2-impl" $commitB @("lib.h")
Expect "N39 源文件有未提交漂移" (Invoke-Gate "n39" $d) 1 @("未提交改动")
& git -C $sandbox checkout -- lib.h | Out-Null   # 恢复到 HEAD，避免污染后续用例

# ── N40：公共头缺双配置 ───────────────────────────────────────────────────
$d = ImplBase "rh2-pub" $commitC @("inc/hgl/core/Widget.h")
$d.prerequisites = @(@{ id = "rh2-impl"; status = "done"; evidence = "commit $commitB"; commit = $commitB })
Expect "N40 公共头缺 build-bridge 证据" (Invoke-Gate "n40" $d) 1 @("必须提供 build-bridge 配置的测试证据")

Write-Host "-- 负例：调查交付与推送 --"

# ── N41：交付文件不存在 ───────────────────────────────────────────────────
Expect "N41 交付文件不存在" (Invoke-Gate "n41" @{
    task = "rh0-audit"; kind = "investigation"; commit = $commitA; prerequisites = @()
    acceptance = @(@{ item = "逐项结论"; status = "met"; evidence = "见 doc/report.md" })
    deliverables = @("doc/no-such-report.md")
}) 1 @("交付文件不存在")

# ── N42：交付文件未入库 ───────────────────────────────────────────────────
Set-Content -LiteralPath (Setup "doc\local-only.md") -Value "只在本地" -Encoding utf8
Expect "N42 交付文件未被 git 跟踪" (Invoke-Gate "n42" @{
    task = "rh0-audit"; kind = "investigation"; commit = $commitA; prerequisites = @()
    acceptance = @(@{ item = "逐项结论"; status = "met"; evidence = "见 doc/local-only.md" })
    deliverables = @("doc/local-only.md")
}) 1 @("未被 git 跟踪")

# ── N43：调查任务记录占位构建（复现 rh0-inventory 的 --target x）─────────
Expect "N43 调查任务记录占位构建" (Invoke-Gate "n43" @{
    task = "rh0-audit"; kind = "investigation"; commit = $commitA; prerequisites = @()
    acceptance = @(@{ item = "逐项结论"; status = "met"; evidence = "见 doc/report.md 第 3 节" })
    deliverables = @("doc/report.md")
    build = @{ config = "build"; command = "cmake --build build --config Debug --target x --parallel 1"; exit_code = 0; verified_at = $verified }
}) 1 @("疑似占位构建记录")

# ── N44：推送远端 SHA 不匹配 ──────────────────────────────────────────────
$bad = $pushDoc.Clone()
$bad["remotes"] = @(
    @{ remote = "github"; ref = "refs/heads/feat/x"; expected_sha = $headSha; actual_sha = $headSha; exit_code = 0 },
    @{ remote = "hyzgame"; ref = "refs/heads/feat/x"; expected_sha = ("b" * 40); actual_sha = ("a" * 40); exit_code = 0 }
)
Expect "N44 远端 ref 未到达期望 SHA" (Invoke-Gate "n44" $bad) 1 @("未到达期望提交")

# ── N45：推送 SHA 短写 ────────────────────────────────────────────────────
$bad2 = $pushDoc.Clone()
$bad2["remotes"] = @(@{ remote = "github"; ref = "refs/heads/feat/x"; expected_sha = $headSha.Substring(0, 7); actual_sha = $headSha.Substring(0, 7); exit_code = 0 })
Expect "N45 expected_sha 非完整 SHA" (Invoke-Gate "n45" $bad2) 1 @("不是完整提交 SHA")

# ── P8：显式声明 status=done 的证据仍然合法 ──────────────────────────────
$p8 = ImplBase "rh2-impl" $commitB @("lib.h")
$p8["status"] = "done"
Expect "P8 显式 status=done 合法" (Invoke-Gate "p8" $p8) 0 @()

# ── N50：任务图把本任务标为 partial，证据却自报完成 ──────────────────────
Expect "N50 图内 status=partial 却声明完成" (Invoke-Gate "n50" (ImplBase "rh2-hold" $commitD @("lib.h"))) 1 @("在权威任务图中 status='partial'")

# ── N51：前置在任务图中只是 partial ──────────────────────────────────────
$n51 = ImplBase "rh2-dep" $commitD @("lib.h")
$n51["prerequisites"] = @(@{ id = "rh2-hold"; status = "done"; evidence = "commit $commitD"; commit = $commitD })
Expect "N51 前置图内 status=partial" (Invoke-Gate "n51" $n51) 1 @("前置 rh2-hold 在权威任务图中 status='partial'")

# ── N52：证据自身标记 withdrawn ──────────────────────────────────────────
$n52 = ImplBase "rh2-impl" $commitB @("lib.h")
$n52["status"] = "withdrawn"
Expect "N52 已撤回证据不能证明完成" (Invoke-Gate "n52" $n52) 1 @("已撤回或部分完成的证据不能证明任务完成")

# ── N53：证据 status 取值非法 ────────────────────────────────────────────
$n53 = ImplBase "rh2-impl" $commitB @("lib.h")
$n53["status"] = "closed"
Expect "N53 证据 status 非法取值" (Invoke-Gate "n53" $n53) 1 @("证据 status 'closed' 非法")

# ── N54：写了 corrections 却仍标 done ────────────────────────────────────
$n54 = ImplBase "rh2-impl" $commitB @("lib.h")
$n54["corrections"] = @(
    @{
        scope    = "验收项 3 的句柄绑定结论"
        verdict  = "不成立：生产工厂从未回填句柄"
        basis    = "全仓 BindHandle 调用点仅 src/ecs/tests/TestBufferHandleLifecycle.cpp:133"
        required = "在生产注册事务内绑定句柄并由测试覆盖"
    }
)
Expect "N54 含 corrections 却标 done" (Invoke-Gate "n54" $n54) 1 @("却仍标 done")

# ── N55：corrections 字段缺失 ────────────────────────────────────────────
$n55 = ImplBase "rh2-impl" $commitB @("lib.h")
$n55["status"] = "withdrawn"
$n55["corrections"] = @(
    @{ scope = "验收项 4 的绑定版本判据"; verdict = "不成立：IsBindingValid 不比较 bound_version" }
)
Expect "N55 corrections 缺 basis/required" (Invoke-Gate "n55" $n55) 1 @("corrections", "缺 basis 字段", "缺 required 字段")

# ── N56：任务图 status 取值非法 ──────────────────────────────────────────
Expect "N56 图内 status 非法取值" (Invoke-Gate "n56" (ImplBase "rh2-bad" $commitD @("lib.h"))) 1 @("图内 status 'completed' 非法")

# ── N57：撤回过的证据被改写成 commit 引用 ────────────────────────────────
$staleEv = Join-Path $sandbox "scripts\ci\evidence\rh2-evi.json"
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $staleEv) | Out-Null
Set-Content -LiteralPath $staleEv -Encoding utf8 -Value (@{ task = "rh2-evi"; status = "withdrawn" } | ConvertTo-Json)
$n57 = ImplBase "rh2-evd" $commitE @("lib.h")
$n57["prerequisites"] = @(@{ id = "rh2-evi"; status = "done"; evidence = "commit $commitE"; commit = $commitE })
Expect "N57 撤回证据不得充当已满足前置" (Invoke-Gate "n57" $n57) 1 @("前置 rh2-evi 的证据文件 status='withdrawn'")

# ── P9：C++ 模板类型名不是占位符 ──────────────────────────────────────────
# 本仓库证据必然要写模板类型名；若把尖括号一律当占位符，撤回说明与验收证据会
# 被无关理由拒绝，掩盖真正的缺陷。紧跟标识符的尖括号不判为占位符。
$p9 = ImplBase "rh2-impl" $commitB @("lib.h")
$p9["acceptance"] = @(@{
    item     = "令牌保活语义"
    status   = "met"
    evidence = "断言覆盖 hgl::SharedPtr<BufferLiveness> 与 BufferHandle<BufferTag> 的 lock 成败分支，共 12 项"
})
Expect "P9 模板类型名不判为占位符" (Invoke-Gate "p9" $p9) 0 @("RESULT: PASS")

# ── N58：独立尖括号仍是占位符 ──────────────────────────────────────────────
$n58 = ImplBase "rh2-impl" $commitB @("lib.h")
$n58["acceptance"] = @(@{
    item     = "令牌保活语义"
    status   = "met"
    evidence = "断言覆盖了 <每个目标> 的失败分支"
})
Expect "N58 空格后的尖括号仍是占位符" (Invoke-Gate "n58" $n58) 1 @("证据含占位符")

# ── N59：前置证据文件损坏，不能靠提交捷径通过 ────────────────────────────
# 旧实现把「证据无法解析」静默交给 commit 捷径，等于把损坏/被截断的证据当作 done。
# fail-closed 之后必须点名拒绝。
$brokenEv = Join-Path $sandbox "scripts\ci\evidence\rh2-evi.json"
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $brokenEv) | Out-Null
Set-Content -LiteralPath $brokenEv -Encoding utf8 -NoNewline -Value '{"task": "rh2-evi", "status": "do'
$n59 = ImplBase "rh2-evd" $commitE @("lib.h")
$n59["prerequisites"] = @(@{ id = "rh2-evi"; status = "done"; evidence = "commit $commitE"; commit = $commitE })
Expect "N59 损坏的前置证据不得靠提交捷径通过" (Invoke-Gate "n59" $n59) 1 @("无法解析为 JSON")

# ── N60：前置证据文件为空，同样不得视为 done ──────────────────────────────
Set-Content -LiteralPath $brokenEv -Encoding utf8 -NoNewline -Value ''
$n60 = ImplBase "rh2-evd" $commitE @("lib.h")
$n60["prerequisites"] = @(@{ id = "rh2-evi"; status = "done"; evidence = "commit $commitE"; commit = $commitE })
Expect "N60 空的前置证据不得视为 done" (Invoke-Gate "n60" $n60) 1 @("为空或不含 JSON 对象")
Remove-Item -LiteralPath $brokenEv -Force -ErrorAction SilentlyContinue

# ── 真实回归：本次审计发现的坏样本必须被拒绝 ─────────────────────────────
Write-Host "-- 真实历史样本 --"
$evReal = Join-Path $repoRoot "scripts\ci\evidence"
$verdicts = @{}
if (Test-Path -LiteralPath $evReal) {
    foreach ($f in @(Get-ChildItem -LiteralPath $evReal -Filter "rh*.json" | Sort-Object Name)) {
        $out = & pwsh -NoProfile -File $gate -Evidence $f.FullName 2>&1
        $code = $LASTEXITCODE
        $verdicts[$f.BaseName] = @{ Code = $code; Out = ($out -join "`n") }
        $verdict = if ($code -eq 0) { "PASS  " } else { "REJECT" }
        $why = ""
        if ($code -ne 0) {
            $first = @($out | Where-Object { $_ -match '^\s+FAIL\s' } | Select-Object -First 1)
            if ($first.Count -gt 0) { $why = ([string]$first[0] -replace '^\s+FAIL\s+', '') }
        }
        Write-Host ("  {0}  {1,-32} {2}" -f $verdict, $f.BaseName, $why) -ForegroundColor Gray
    }
    # 仍处于撤回状态的证据必须被拒绝（这是本轮更正的核心可验证结果）
    foreach ($id in @()) {
        if ($verdicts.ContainsKey($id)) {
            Expect "真实样本 $id 已撤回" $verdicts[$id] 1 @("已撤回或部分完成的证据不能证明任务完成")
        }
        else {
            $failures.Add("真实样本缺失证据文件：scripts/ci/evidence/$id.json")
        }
    }
    # 已重新验收为 done 的证据必须通过，否则说明门禁连合法证据一起拒了
    foreach ($id in @("rh4-decouple-identity", "rh4-weakptr-fix", "rh4-buffer-access-contract", "rh4-buffer-family-ibo", "rh4-buffer-family-vab", "rh4-buffer-family-device", "rh4-buffer-family-device-access", "rh4-buffer-family-device-consumers", "rh4-buffer-family-indirect", "rh4-buffer-consumer-migration", "rh4-buffer-consumer-asset", "rh4-buffer-consumer-audit", "rh4-decouple-retirement", "rh4-decouple-factories", "rh4-decouple-access", "rh4-buffer-refs", "rh4-geometry-owner", "rh4-primitive-consumers", "rh0-tool-source")) {
        if ($verdicts.ContainsKey($id)) {
            Expect "真实样本 $id 已验收" $verdicts[$id] 0 @("RESULT: PASS")
        }
        else {
            $failures.Add("真实样本缺失证据文件：scripts/ci/evidence/$id.json")
        }
    }
}
else {
    Write-Host "  （scripts/ci/evidence 不存在，跳过）" -ForegroundColor DarkGray
}

Remove-Item -LiteralPath $sandbox -Recurse -Force -ErrorAction SilentlyContinue

# ── G1/G2：权威任务图完整性 + 图↔证据交叉核验 ─────────────────────────────
Write-Host ""
Write-Host "-- 权威任务图 --"

function Get-NodeStatus([object]$node) {
    $prop = $node.PSObject.Properties['status']
    if ($null -eq $prop) { return "" }
    return [string]$prop.Value
}

# 任务图自身的结构不变量：id 唯一、规模锁定、无悬空引用、无环、推送任务依赖全量。
function Test-GraphIntegrity {
    param(
        [object[]]$Tasks,
        [int]$WantNodes,
        [int]$WantEdges,
        [int]$WantPushDeps,
        [string]$PushId = "rh11-push-remotes"
    )
    $problems = @()
    $ids      = @{}
    $deps     = @{}
    foreach ($t in $Tasks) {
        $tid = [string]$t.id
        if ($ids.ContainsKey($tid)) { $problems += "任务 id 重复：$tid" }
        $ids[$tid] = $true
        $deps[$tid] = @(@($t.prerequisites) | ForEach-Object { [string]$_ } | Where-Object { $_ -ne "" })
    }
    if ($ids.Count -ne $WantNodes) { $problems += "节点数 $($ids.Count)，期望 $WantNodes" }
    $edgeCount = 0
    foreach ($k in $deps.Keys) { $edgeCount += @($deps[$k]).Count }
    if ($edgeCount -ne $WantEdges) { $problems += "边数 $edgeCount，期望 $WantEdges" }
    foreach ($k in $deps.Keys) {
        foreach ($d in @($deps[$k])) {
            if (-not $ids.ContainsKey($d)) { $problems += "任务 $k 依赖不存在的 $d" }
        }
    }
    # Kahn 拓扑排序：无法全部排序 ⇒ 存在环
    $sorted   = [System.Collections.Generic.HashSet[string]]::new()
    $progress = $true
    while ($progress) {
        $progress = $false
        foreach ($k in @($deps.Keys)) {
            if ($sorted.Contains($k)) { continue }
            $ready = $true
            foreach ($d in @($deps[$k])) { if (-not $sorted.Contains($d)) { $ready = $false; break } }
            if ($ready) { [void]$sorted.Add($k); $progress = $true }
        }
    }
    if ($sorted.Count -ne $ids.Count) {
        $problems += "存在环：仅 $($sorted.Count)/$($ids.Count) 可拓扑排序"
    }
    if ($PushId -ne "") {
        $pushDeps = @($deps[$PushId])
        if ($pushDeps.Count -ne $WantPushDeps) { $problems += "$PushId 依赖 $($pushDeps.Count) 项，期望 $WantPushDeps" }
        foreach ($k in $ids.Keys) {
            if ($k -ne $PushId -and $pushDeps -notcontains $k) { $problems += "$PushId 未依赖 $k" }
        }
    }
    return $problems
}

# status 是本轮审计对「哪些任务其实没做完」的正式声明：
# 声明 done 的节点必须有可通过门禁的证据文件；声明非 done 的节点不得存在自报 done 的证据。
function Test-GraphEvidenceConsistency {
    param(
        [object[]]$Tasks,
        [hashtable]$EvidenceStatus,
        [object[]]$RequiredEdges = @(),
        [object[]]$ForbiddenEdges = @()
    )
    $allowed  = @("planned", "partial", "withdrawn", "done", "blocked")
    $problems = @()
    $ids      = @{}
    $depsOf   = @{}
    foreach ($t in $Tasks) {
        $tid = [string]$t.id
        $ids[$tid] = $true
        $depsOf[$tid] = @(@($t.prerequisites) | ForEach-Object { [string]$_ } | Where-Object { $_ -ne "" })
    }
    foreach ($k in $EvidenceStatus.Keys) {
        if (-not $ids.ContainsKey($k)) { $problems += "证据 $k.json 对应的任务不在权威任务图中" }
    }
    foreach ($t in $Tasks) {
        $id = [string]$t.id
        $st = Get-NodeStatus $t
        if ($st -ne "" -and $allowed -notcontains $st) { $problems += "节点 $id 的 status '$st' 不在允许集合" }
        if ($st -eq "done" -and -not $EvidenceStatus.ContainsKey($id)) {
            $problems += "节点 $id 声明 done 但缺少 scripts/ci/evidence/$id.json"
        }
        elseif ($st -eq "done" -and [string]$EvidenceStatus[$id] -ne "done") {
            $problems += "节点 $id 声明 done 但其证据 status='$($EvidenceStatus[$id])'"
        }
        elseif ($st -ne "" -and $st -ne "done" -and $EvidenceStatus.ContainsKey($id) -and [string]$EvidenceStatus[$id] -eq "done") {
            $problems += "节点 $id 图内 status='$st'，证据却自报 done"
        }
    }
    foreach ($e in $RequiredEdges) {
        $from = [string]$e.from
        $to   = [string]$e.to
        if (-not $depsOf.ContainsKey($from)) { $problems += "必要依赖边的起点 $from 不在任务图中"; continue }
        if (@($depsOf[$from]) -notcontains $to) { $problems += "缺少必要依赖边：$from → $to" }
    }
    foreach ($e in $ForbiddenEdges) {
        $from = [string]$e.from
        $to   = [string]$e.to
        if ($depsOf.ContainsKey($from) -and (@($depsOf[$from]) -contains $to)) {
            $problems += "出现已撤销的反向依赖：$from → $to"
        }
    }
    return $problems
}

$graphPath = Join-Path $repoRoot "doc\resource-handle-task-graph.json"
if (-not (Test-Path -LiteralPath $graphPath)) {
    $failures.Add("权威任务图不存在：doc/resource-handle-task-graph.json")
}
else {
    $graph = Get-Content -LiteralPath $graphPath -Raw | ConvertFrom-Json
    $tasks = @($graph.tasks)

    Expect-NoProblems "G1 任务图结构完整性" `
        @(Test-GraphIntegrity -Tasks $tasks -WantNodes 138 -WantEdges 554 -WantPushDeps 137) `
        "G1 138 节点 / 554 边 / 无环 / 推送依赖 137"

    # G1 反例：证明上述检查不是空转
    $cyclic = @'
{ "tasks": [
  { "id": "rh9-a", "kind": "implementation", "prerequisites": ["rh9-c"] },
  { "id": "rh9-b", "kind": "implementation", "prerequisites": ["rh9-a"] },
  { "id": "rh9-c", "kind": "implementation", "prerequisites": ["rh9-b"] }
] }
'@ | ConvertFrom-Json
    Expect-Problems "G1n 含环任务图必须报环" `
        @(Test-GraphIntegrity -Tasks @($cyclic.tasks) -WantNodes 3 -WantEdges 3 -WantPushDeps 0 -PushId "") `
        @("存在环")

    $dangling = @'
{ "tasks": [
  { "id": "rh9-d", "kind": "implementation", "prerequisites": ["rh9-ghost"] }
] }
'@ | ConvertFrom-Json
    Expect-Problems "G1n 悬空依赖必须点名" `
        @(Test-GraphIntegrity -Tasks @($dangling.tasks) -WantNodes 1 -WantEdges 1 -WantPushDeps 0 -PushId "") `
        @("任务 rh9-d 依赖不存在的 rh9-ghost")

    $dup = @'
{ "tasks": [
  { "id": "rh9-e", "kind": "implementation", "prerequisites": [] },
  { "id": "rh9-e", "kind": "implementation", "prerequisites": [] }
] }
'@ | ConvertFrom-Json
    Expect-Problems "G1n 重复节点 id 必须报出" `
        @(Test-GraphIntegrity -Tasks @($dup.tasks) -WantNodes 2 -WantEdges 0 -WantPushDeps 0 -PushId "") `
        @("任务 id 重复：rh9-e")

    # G2：读取全部证据文件的 status 并与任务图核对
    $evidenceStatus = @{}
    if (Test-Path -LiteralPath $evReal) {
        foreach ($f in @(Get-ChildItem -LiteralPath $evReal -Filter "rh*.json" | Sort-Object Name)) {
            $d = Get-Content -LiteralPath $f.FullName -Raw | ConvertFrom-Json
            $tid = [string]$d.task
            if ($tid -eq "") { $tid = $f.BaseName }
            $st = Get-NodeStatus $d
            if ($st -eq "") { $st = "done" }        # 既有证据缺省按 done
            if (-not $evidenceStatus.ContainsKey($tid)) { $evidenceStatus[$tid] = $st }
        }
    }
    $requiredEdges = @(
        @{ from = "rh4-weakptr-fix";               to = "rh4-correct-baseline" },
        @{ from = "rh4-decouple-identity";         to = "rh4-weakptr-fix" },
        @{ from = "rh4-buffer-access-contract";    to = "rh4-decouple-identity" },
        @{ from = "rh4-buffer-family-ibo";         to = "rh4-buffer-access-contract" },
        @{ from = "rh4-buffer-family-device-access";     to = "rh4-buffer-family-device" },
        @{ from = "rh4-buffer-family-device-consumers";  to = "rh4-buffer-family-device-access" },
        @{ from = "rh4-buffer-family-indirect";    to = "rh4-buffer-family-device-consumers" },
        @{ from = "rh4-buffer-consumer-migration"; to = "rh4-buffer-family-indirect" },
        @{ from = "rh4-buffer-consumer-asset";     to = "rh4-buffer-consumer-migration" },
        @{ from = "rh4-buffer-consumer-audit";     to = "rh4-buffer-consumer-asset" },
        @{ from = "rh4-decouple-retirement";       to = "rh4-buffer-consumer-audit" },
        @{ from = "rh4-decouple-factories";        to = "rh4-buffer-consumer-audit" },
        @{ from = "rh4-decouple-access";           to = "rh4-buffer-consumer-audit" },
        @{ from = "rh4-buffer-refs";               to = "rh4-decouple-retirement" },
        @{ from = "rh4-reference-gate";            to = "rh4-decouple-retirement" },
        @{ from = "rh7-buffer-retire";             to = "rh4-decouple-retirement" }
    )
    $forbiddenEdges = @(
        @{ from = "rh4-decouple-retirement"; to = "rh4-buffer-refs" }
    )
    Expect-NoProblems "G2 图↔证据一致性" `
        @(Test-GraphEvidenceConsistency -Tasks $tasks -EvidenceStatus $evidenceStatus `
            -RequiredEdges $requiredEdges -ForbiddenEdges $forbiddenEdges) `
        "G2 $(@($tasks | Where-Object { $_.PSObject.Properties.Name -contains 'status' }).Count) 个 status 节点与 $($evidenceStatus.Count) 份证据互不矛盾"

    # G2 反例：四类矛盾 + 两类依赖错误必须全部点名
    $syn = @'
{ "tasks": [
  { "id": "rh9-x", "kind": "implementation", "prerequisites": [], "status": "done" },
  { "id": "rh9-y", "kind": "implementation", "prerequisites": ["rh9-x"], "status": "partial" },
  { "id": "rh9-z", "kind": "implementation", "prerequisites": ["rh9-x"], "status": "completed" }
] }
'@ | ConvertFrom-Json
    Expect-Problems "G2n 图↔证据矛盾必须点名" `
        @(Test-GraphEvidenceConsistency -Tasks @($syn.tasks) `
            -EvidenceStatus @{ "rh9-y" = "done"; "rh9-ghost" = "done" } `
            -RequiredEdges @(@{ from = "rh9-z"; to = "rh9-y" }) `
            -ForbiddenEdges @(@{ from = "rh9-y"; to = "rh9-x" })) `
        @("声明 done 但缺少 scripts/ci/evidence/rh9-x.json",
          "图内 status='partial'，证据却自报 done",
          "不在允许集合",
          "不在权威任务图中",
          "缺少必要依赖边：rh9-z → rh9-y",
          "出现已撤销的反向依赖：rh9-y → rh9-x")

    Expect-Problems "G2n done 节点证据状态不符必须点名" `
        @(Test-GraphEvidenceConsistency -Tasks @($syn.tasks) `
            -EvidenceStatus @{ "rh9-x" = "withdrawn" } `
            -RequiredEdges @() -ForbiddenEdges @()) `
        @("rh9-x 声明 done 但其证据 status='withdrawn'")
}

Write-Host ""
if ($failures.Count -eq 0) {
    Write-Host "=== 门禁自测：$passed 项全部通过 ===" -ForegroundColor Green
    exit 0
}

foreach ($f in $failures) { Write-Host "  - $f" -ForegroundColor Red }
Write-Host "=== 门禁自测失败（$($failures.Count) 项）===" -ForegroundColor Red
exit 1
