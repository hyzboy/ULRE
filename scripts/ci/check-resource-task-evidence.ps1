<#
.SYNOPSIS
    ResourceHandle 任务完成门禁：校验「某任务可以标记 done」的证据结构。

.DESCRIPTION
    计划要求每一步都有可追溯的构建、测试、提交与前置证据。本脚本只做**可以自动
    核对的部分**，不代替人工判断验收语义是否成立：

      · 前置任务逐项声明 done 且有证据
      · 验收条目非空、状态为 met、附具体证据
      · 实现任务：提交对象存在、是 HEAD 祖先、改动包含声明的源文件
      · 实现任务：声明的源文件工作区内容 == 该提交内容（防止验证后又改动）
      · 实现任务：构建命令为 cmake --build、exit_code 为 0、验证时间不早于源文件
      · 实现任务：至少一条测试，exit_code 0、passed、未 skip（GPU SKIP 不算通过）
      · 调查任务：交付文件真实存在
      · 推送任务：每个远端的实际 ref == 期望 SHA，且 ULRE 期望 SHA == HEAD

    任何一项不满足即 FAIL 且退出码 1；不提供 --force 之类的绕过开关。
    门禁通过只表示证据结构齐全，不表示验收结论正确。

.PARAMETER Evidence
    证据 JSON 文件路径。格式见 doc/resource-handle-evidence-gate.md。

.PARAMETER RepoRoot
    仓库根目录，缺省为本脚本上两级。

.EXAMPLE
    pwsh scripts/ci/check-resource-task-evidence.ps1 -Evidence $env:TEMP\rh2-gate.json
#>

param(
    [Parameter(Mandatory = $true)][string]$Evidence,
    [string]$RepoRoot = "",
    [string]$TaskGraph = ""
)

$ErrorActionPreference = "Stop"

if ($RepoRoot -eq "") {
    $scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
    $RepoRoot  = (Resolve-Path (Join-Path $scriptDir "..\..")).Path
}

if ($TaskGraph -eq "") {
    $TaskGraph = Join-Path $RepoRoot "doc\resource-handle-task-graph.json"
}

$failures = New-Object System.Collections.Generic.List[string]
$checks   = New-Object System.Collections.Generic.List[string]

function Fail([string]$reason) { $script:failures.Add($reason) }
function Pass([string]$what)   { $script:checks.Add($what) }

function Has([object]$obj, [string]$name) {
    if ($null -eq $obj) { return $false }
    return (@($obj.PSObject.Properties.Name) -contains $name)
}

function Text([object]$obj, [string]$name) {
    if (-not (Has $obj $name)) { return "" }
    $v = $obj.$name
    if ($null -eq $v) { return "" }
    return ([string]$v).Trim()
}

function NonEmptyArray([object]$obj, [string]$name) {
    if (-not (Has $obj $name)) { return @() }
    return @($obj.$name | Where-Object { $null -ne $_ })
}

function RunGit([string[]]$gitArgs) {
    $out = & git -C $RepoRoot @gitArgs 2>&1
    return [pscustomobject]@{ Code = $LASTEXITCODE; Out = ($out -join "`n") }
}

if (-not (Test-Path -LiteralPath $Evidence)) {
    Write-Host "FAIL: 证据文件不存在：$Evidence" -ForegroundColor Red
    exit 1
}

try {
    $doc = Get-Content -LiteralPath $Evidence -Raw | ConvertFrom-Json
}
catch {
    Write-Host "FAIL: 证据文件不是合法 JSON：$($_.Exception.Message)" -ForegroundColor Red
    exit 1
}

# ── 1. 身份与类型 ───────────────────────────────────────────────────────────
$task = Text $doc "task"
$kind = Text $doc "kind"

if ($task -notmatch '^rh[0-9a-z]+-[a-z0-9-]+$') {
    Fail "task 缺失或格式非法（应形如 rh2-borrow）：'$task'"
}
if (@("implementation", "investigation", "push") -notcontains $kind) {
    Fail "kind 必须是 implementation/investigation/push，实际 '$kind'"
}

# ── 2. 验收条目 ─────────────────────────────────────────────────────────────
$acceptance = NonEmptyArray $doc "acceptance"
if ($acceptance.Count -eq 0) {
    Fail "acceptance 为空：没有逐条验收就不能声明完成"
}
else {
    $index = 0
    foreach ($entry in $acceptance) {
        ++$index
        $item     = Text $entry "item"
        $evidence = Text $entry "evidence"
        $status   = Text $entry "status"

        if ($item -eq "")     { Fail "acceptance[$index] 缺 item" }
        if ($evidence -eq "") { Fail "acceptance[$index] 缺 evidence（'$item'）" }
        if ($status -ne "met") {
            Fail "acceptance[$index] 状态不是 met（'$item' → '$status'）"
        }
    }
    if ($failures.Count -eq 0) { Pass "验收条目 $($acceptance.Count) 项均为 met 且有证据" }
}

# ── 3. 权威任务图与前置 ─────────────────────────────────────────────────────
$graphTasks = $null
if (-not (Test-Path -LiteralPath $TaskGraph)) {
    Fail "权威任务图不存在：$TaskGraph（前置不得只由证据文件自报）"
}
else {
    try {
        $graph = Get-Content -LiteralPath $TaskGraph -Raw | ConvertFrom-Json
        $graphTasks = @{}
        foreach ($t in @($graph.tasks)) {
            $tid = Text $t "id"
            if ($tid -ne "") { $graphTasks[$tid] = $t }
        }
        if ($graphTasks.Count -eq 0) { Fail "权威任务图为空：$TaskGraph" }
    }
    catch {
        Fail "权威任务图不是合法 JSON：$($_.Exception.Message)"
    }
}

$prereqs = NonEmptyArray $doc "prerequisites"
$badPre  = 0

if ($null -ne $graphTasks) {
    if (-not $graphTasks.ContainsKey($task)) {
        Fail "任务 $task 不在权威任务图中：不能声明完成"
        ++$badPre
    }
    else {
        $graphTask = $graphTasks[$task]
        $graphKind = Text $graphTask "kind"
        if ($graphKind -ne "" -and $graphKind -ne $kind) {
            Fail "任务 $task 的种类应为 $graphKind，证据声明为 $kind"
            ++$badPre
        }

        $expected = @(NonEmptyArray $graphTask "prerequisites" |
                        ForEach-Object { ([string]$_).Trim() } |
                        Where-Object { $_ -ne "" })

        $declared = @{}
        foreach ($p in $prereqs) {
            $preId = Text $p "id"
            if ($preId -ne "") { $declared[$preId] = $p }
        }

        foreach ($id in $expected) {
            if (-not $declared.ContainsKey($id)) {
                Fail "缺少权威前置 $id（任务图要求，证据文件未声明）：依赖未满足不得声明完成"
                ++$badPre
            }
        }

        foreach ($preId in $declared.Keys) {
            if (@($expected) -notcontains $preId) {
                Fail "声明了任务图中不存在的前置 $preId：不得用额外条目替代真实前置"
                ++$badPre
            }
        }

        foreach ($p in $prereqs) {
            $id     = Text $p "id"
            $status = Text $p "status"
            $ev     = Text $p "evidence"

            if ($id -eq "") {
                Fail "prerequisites 存在缺 id 的条目"
                ++$badPre
                continue
            }
            if ($status -ne "done") {
                Fail "前置 $id 尚未 done（实际 '$status'）：依赖未满足不得声明本任务完成"
                ++$badPre
                continue
            }
            if ($ev -eq "") {
                Fail "前置 $id 标记 done 但没有证据引用"
                ++$badPre
                continue
            }

            # 证据链：优先按「该任务的证据 JSON 再次通过门禁」验证；
            # 否则要求直接给出该任务的提交，且提交主题以任务 id 开头。
            $pc      = Text $p "commit"
            $chainOk = $false

            if ($pc -ne "") {
                $exists = RunGit @("cat-file", "-e", "$pc^{commit}")
                if ($exists.Code -ne 0) {
                    Fail "前置 $id 的提交 $pc 不存在"
                }
                else {
                    $anc = RunGit @("merge-base", "--is-ancestor", $pc, "HEAD")
                    if ($anc.Code -ne 0) {
                        Fail "前置 $id 的提交 $pc 不是 HEAD 祖先"
                    }
                    else {
                        $subject = (RunGit @("log", "-1", "--format=%s", $pc)).Out.Trim()
                        if (-not $subject.StartsWith($id)) {
                            Fail "前置 $id 的提交主题未以任务 id 开头（实际：'$subject'）：不能证明该提交属于此任务"
                        }
                        else { $chainOk = $true }
                    }
                }
            }
            else {
                $path = $ev
                if (-not [IO.Path]::IsPathRooted($path)) {
                    $path = Join-Path $RepoRoot $path
                }

                if (-not (Test-Path -LiteralPath $path)) {
                    Fail "前置 $id 的证据文件不存在：$ev（需给出可通过门禁的证据 JSON 或 commit）"
                }
                else {
                    $depth = 0
                    if ($env:RH_GATE_DEPTH) { $depth = [int]$env:RH_GATE_DEPTH }
                    if ($depth -ge 6) {
                        Fail "前置 $id 的证据链过深（>6），疑似循环引用"
                    }
                    else {
                        $savedDepth = $env:RH_GATE_DEPTH
                        $env:RH_GATE_DEPTH = [string]($depth + 1)
                        try {
                            & pwsh -NoProfile -File $PSCommandPath -Evidence $path `
                                   -RepoRoot $RepoRoot -TaskGraph $TaskGraph *> $null
                            if ($LASTEXITCODE -ne 0) {
                                Fail "前置 $id 的证据文件未通过门禁：$ev"
                            }
                            else {
                                $prereqDoc = Get-Content -LiteralPath $path -Raw | ConvertFrom-Json
                                if ((Text $prereqDoc "task") -ne $id) {
                                    Fail "前置 $id 的证据文件属于任务 '$(Text $prereqDoc "task")'"
                                }
                                else { $chainOk = $true }
                            }
                        }
                        finally {
                            $env:RH_GATE_DEPTH = $savedDepth
                        }
                    }
                }
            }

            if (-not $chainOk) { ++$badPre }
        }

        if ($badPre -eq 0) {
            Pass "前置 $(@($expected).Count) 项与权威任务图一致，且证据链（提交/子证据）成立"
        }
    }
}
else {
    Fail "没有权威任务图：无法校验前置，任务不得标记 done"
    ++$badPre
}

# ── 4. 提交与源文件（实现任务）─────────────────────────────────────────────
$commit  = Text $doc "commit"
$headRes = RunGit @("rev-parse", "HEAD")
$head    = $headRes.Out.Trim()
$sources = @(NonEmptyArray $doc "sources" | ForEach-Object { ([string]$_).Trim() } | Where-Object { $_ -ne "" })

if ($kind -eq "implementation") {
    if ($commit -eq "") {
        Fail "实现任务必须声明 commit"
    }
    else {
        $exists = RunGit @("cat-file", "-e", "$commit^{commit}")
        if ($exists.Code -ne 0) {
            Fail "提交 $commit 不存在于本仓库"
        }
        else {
            $anc = RunGit @("merge-base", "--is-ancestor", $commit, "HEAD")
            if ($anc.Code -ne 0) {
                Fail "提交 $commit 不是 HEAD($head) 的祖先：未提交的工作不能算完成"
            }
            else {
                Pass "提交 $commit 存在且是 HEAD 祖先"
            }
        }
    }

    if ($sources.Count -eq 0) {
        Fail "实现任务必须声明 sources（本步实际修改并验证的源文件）"
    }
    else {
        $touched = @()
        if ($commit -ne "") {
            $tree = RunGit @("diff-tree", "--no-commit-id", "--name-only", "-r", $commit)
            if ($tree.Code -eq 0) {
                $touched = @($tree.Out -split "`n" | ForEach-Object { $_.Trim() } | Where-Object { $_ -ne "" })
            }
        }

        $dirty = 0
        $untouched = 0
        foreach ($src in $sources) {
            $full = Join-Path $RepoRoot $src
            if (-not (Test-Path -LiteralPath $full)) {
                Fail "source 不存在：$src"
                ++$dirty
                continue
            }

            if ($commit -ne "") {
                # 工作区必须与该提交一致；否则说明验证之后又改过，证据已过期。
                $diff = RunGit @("diff", "--quiet", $commit, "--", $src)
                if ($diff.Code -ne 0) {
                    Fail "source 在当前工作区与提交 $commit 不一致（验证后又被改动）：$src"
                    ++$dirty
                }
                if ($touched -notcontains $src) {
                    Fail "提交 $commit 未修改声明的 source：$src"
                    ++$untouched
                }
            }
        }
        if ($dirty -eq 0 -and $untouched -eq 0) { Pass "源文件 $($sources.Count) 项与提交内容一致且确被该提交修改" }

        # ── 5. 构建证据 ─────────────────────────────────────────────────────
        if (-not (Has $doc "build")) {
            Fail "实现任务缺 build 证据"
        }
        else {
            $build      = $doc.build
            $config     = Text $build "config"
            $command    = Text $build "command"
            $exitCode   = $build.exit_code
            $verifiedAt = Text $build "verified_at"

            if (@("build", "build-bridge") -notcontains $config) {
                Fail "build.config 必须是 build/build-bridge，实际 '$config'"
            }
            if ($command -notmatch 'cmake\s+--build') {
                Fail "build.command 不是 cmake --build 调用，无法证明重新构建：'$command'"
            }
            if ($command -match '\|') {
                Fail "build.command 含管道：记录的 exit_code 可能被执行链末端覆盖，不可作为构建证据"
            }
            if ($null -eq $exitCode -or [int]$exitCode -ne 0) {
                Fail "build.exit_code 不是 0（实际 '$exitCode'）"
            }

            $verified = $null
            try { $verified = [datetime]::Parse($verifiedAt, [Globalization.CultureInfo]::InvariantCulture) }
            catch { Fail "build.verified_at 不是可解析时间：'$verifiedAt'" }

            if ($null -ne $verified) {
                $stale = 0
                foreach ($src in $sources) {
                    $full = Join-Path $RepoRoot $src
                    if (-not (Test-Path -LiteralPath $full)) { continue }
                    if ((Get-Item -LiteralPath $full).LastWriteTime -gt $verified) {
                        Fail "构建早于源文件最后修改，属旧构建：$src"
                        ++$stale
                    }
                }
                if ($stale -eq 0) { Pass "构建时间为 $verifiedAt，晚于全部声明源文件" }
            }
        }

        # ── 6. 测试证据 ─────────────────────────────────────────────────────
        $tests = NonEmptyArray $doc "tests"
        if ($tests.Count -eq 0) {
            Fail "实现任务必须至少有一条测试证据"
        }
        else {
            $badTests = 0
            $i = 0
            foreach ($t in $tests) {
                ++$i
                $name    = Text $t "name"
                $command = Text $t "command"
                $code    = $t.exit_code

                if ($name -eq "")    { Fail "tests[$i] 缺 name"; ++$badTests }
                if ($command -eq "") { Fail "tests[$i] 缺 command（'$name'）"; ++$badTests }
                if ($command -match '\|') {
                    Fail "tests[$i] command 含管道（'$name'）：exit_code 可能被覆盖"
                    ++$badTests
                }
                if ($null -eq $code -or [int]$code -ne 0) {
                    Fail "tests[$i] exit_code 不是 0（'$name' → '$code'）"
                    ++$badTests
                }
                if (-not (Has $t "passed") -or $t.passed -ne $true) {
                    Fail "tests[$i] 未声明 passed=true（'$name'）"
                    ++$badTests
                }
                if ((Has $t "skipped") -and $t.skipped -eq $true) {
                    Fail "tests[$i] 被 SKIP，不能作为通过证据（'$name'）"
                    ++$badTests
                }
            }
            if ($badTests -eq 0) { Pass "测试 $($tests.Count) 条均 exit 0、passed 且未 skip" }
        }
    }
}

# ── 7. 调查任务的交付物 ─────────────────────────────────────────────────────
if ($kind -eq "investigation") {
    $deliverables = @(NonEmptyArray $doc "deliverables" | ForEach-Object { ([string]$_).Trim() } | Where-Object { $_ -ne "" })
    if ($deliverables.Count -eq 0) {
        Fail "调查任务必须声明 deliverables"
    }
    else {
        $missing = 0
        foreach ($d in $deliverables) {
            if (-not (Test-Path -LiteralPath (Join-Path $RepoRoot $d))) {
                Fail "交付文件不存在：$d"
                ++$missing
            }
        }
        if ($missing -eq 0) { Pass "交付文件 $($deliverables.Count) 项存在" }
    }

    if ($commit -ne "") {
        $exists = RunGit @("cat-file", "-e", "$commit^{commit}")
        if ($exists.Code -ne 0) { Fail "声明了 commit 但对象不存在：$commit" }
    }
}

# ── 8. 推送任务 ─────────────────────────────────────────────────────────────
if ($kind -eq "push") {
    $remotes = NonEmptyArray $doc "remotes"
    if ($remotes.Count -eq 0) {
        Fail "push 任务必须逐远端记录 ref 核对结果"
    }
    else {
        $badRemote = 0
        foreach ($r in $remotes) {
            $remote   = Text $r "remote"
            $ref      = Text $r "ref"
            $expected = Text $r "expected_sha"
            $actual   = Text $r "actual_sha"
            $code     = $r.exit_code
            $external = (Has $r "external") -and ($r.external -eq $true)

            if ($remote -eq "") { Fail "remotes 存在缺 remote 的条目"; ++$badRemote; continue }
            if ($ref -eq "")    { Fail "远端 $remote 缺 ref"; ++$badRemote; continue }
            if ($expected -notmatch '^[0-9a-f]{40}([0-9a-f]{24})?$') {
                Fail "远端 $remote 的 expected_sha 不是完整提交 SHA：'$expected'"
                ++$badRemote
            }
            if ($actual -ne $expected) {
                Fail "远端 $remote 的 ref 未到达期望提交（actual '$actual' ≠ expected '$expected'）"
                ++$badRemote
            }
            if ($null -eq $code -or [int]$code -ne 0) {
                Fail "远端 $remote 的推送 exit_code 不是 0"
                ++$badRemote
            }
            if (-not $external -and $expected -ne $head) {
                Fail "远端 $remote 非外部工程，但 expected_sha 不等于 HEAD($head)"
                ++$badRemote
            }
        }
        if ($badRemote -eq 0) { Pass "远端 $($remotes.Count) 个 ref 均等于期望 SHA" }
    }
}

# ── 结果 ───────────────────────────────────────────────────────────────────
Write-Host ""
Write-Host "== 证据门禁：$task ($kind) =="
foreach ($c in $checks) { Write-Host "  PASS  $c" -ForegroundColor Green }

if ($failures.Count -eq 0) {
    Write-Host "RESULT: PASS（结构证据齐全，不代表验收语义已被证明）" -ForegroundColor Green
    exit 0
}

foreach ($f in $failures) { Write-Host "  FAIL  $f" -ForegroundColor Red }
Write-Host "RESULT: FAIL（$($failures.Count) 项），不得标记 $task 为 done" -ForegroundColor Red
exit 1
