<#
.SYNOPSIS
    ResourceHandle 任务完成门禁：校验「某任务可以标记 done」的证据结构。

.DESCRIPTION
    计划要求每一步都有可追溯的构建、测试、提交与前置证据。本脚本只做**可以自动
    核对的部分**，不代替人工判断验收语义是否成立：

      · 前置任务逐项声明 done 且有证据
      · 证据文件自身 status 必须是 done（缺省按 done）；声明 withdrawn/partial 即拒绝
      · corrections 逐条必须写清 scope/verdict/basis/required，且与 status=done 互斥
      · 本任务与其前置在权威任务图中显式声明的 status 必须是 done（图↔证据交叉核验）
      · 验收条目非空、状态为 met、附具体证据（"x"、"略"之类笼统表述一律拒绝）
      · 命令/测试名/交付路径不含占位符：<each target>、<cfg>、^(16 targets)$ 等一律拒绝
      · 实现任务：提交对象存在、是 HEAD 祖先、改动包含声明的源文件
      · 实现任务：源文件相对 HEAD 无未提交漂移，且在该提交的树中存在
      · 实现任务：构建命令为 cmake --build、--target 在构建目录中真实存在、exit_code 为 0
      · 实现任务：verified_at 为本地 ISO 时间、不晚于当前时钟、不早于源文件最后提交
      · 实现任务：测试命令可复现（ctest 必须带 --test-dir 与锚定的 -R，名称确在 CTest 清单内）
      · 实现任务：GPU 测试必须有界 --timeout 且记录实际 device 名
      · 实现任务：改动公共头必须同时提供 build-bridge 配置的测试证据
      · 实现任务：至少一条测试，exit_code 0、passed、未 skip（GPU SKIP 不算通过）
      · 调查任务：交付文件真实存在、已入库且无未提交漂移；不得记录占位构建
      · 推送任务：每个远端的实际 ref == 期望 SHA，且 ULRE 期望 SHA == HEAD

    任何一项不满足即 FAIL 且退出码 1；不提供 --force 之类的绕过开关。
    门禁通过只表示证据结构齐全，不表示验收结论正确。
    注意：tests[].log 指向的 logs/ 目录被 .gitignore 的 *.log 排除、从未入库，门禁只校验
    JSON 内的记录字段，既不读取也不检查这些日志文件是否存在。复核结论请重跑验证命令。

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
    # PS7 的 ConvertFrom-Json 会把 ISO 字符串自动转成 DateTime，须还原为统一格式再比较
    if ($v -is [datetime]) { return $v.ToString("yyyy-MM-ddTHH:mm:ss") }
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

# ── 占位符识别 ──────────────────────────────────────────────────────────────
# 证据里出现下面任一片段，说明该命令从未被真正执行过：它是「计划要跑什么」的
# 草稿，而不是「实际跑了什么」的记录。
$PlaceholderPatterns = @(
    # <each target> / <cfg> / <SHA>。前面的 (?<!...) 将紧跟标识符的尖括号排除：
    # C++ 模板名（hgl::SharedPtr<BufferLiveness>、BufferHandle<BufferTag>）是具体类型，
    # 不是待填的占位符；本仓库的验收证据无法避免书写模板类型名。
    '(?<![A-Za-z0-9_:])<[^<>]*>',
    '[{]\s*[A-Za-z_]+\s*[}]',        # ${name}
    '\.\.\.',                        # 省略号
    [regex]::Escape([char]0x2026),   # …
    '\bTBD\b', '\bTODO\b', '\bFIXME\b', '\bXXX\b',
    '\b\d+\s+(resource\s+|affected\s+|unit\s+)?targets?\b',
    '\beach\s+target\b', '\ball\s+targets\b',
    '\*\.(h|c|cc|cpp|cxx|hpp|hxx|md|txt|json)',   # 通配符路径不是具体文件
    '多个目标', '各目标', '每个目标', '全部目标', '同上'
)

function PlaceholderHit([string]$text) {
    if ([string]::IsNullOrWhiteSpace($text)) { return "" }
    foreach ($p in $PlaceholderPatterns) {
        $m = [regex]::Match($text, $p, 'IgnoreCase')
        if ($m.Success) { return $m.Value }
    }
    return ""
}

function IsGeneric([string]$text) {
    $t = ([string]$text).Trim()
    if ($t.Length -le 3) { return $true }
    return [bool]($t -imatch '^(x|X|-+|N/?A|无|待定|略|同上|待补|todo|tbd)$')
}

# ── 构建目录 / 目标 / CTest 清单缓存 ────────────────────────────────────────
$script:ProjectCache = @{}   # dir -> HashSet[string] 目标名
$script:TestCache    = @{}   # dir -> HashSet[string] CTest 测试名

function Get-Targets([string]$dir) {
    if ($script:ProjectCache.ContainsKey($dir)) { return $script:ProjectCache[$dir] }
    $set = [System.Collections.Generic.HashSet[string]]::new()
    $root = Join-Path $RepoRoot $dir
    if (Test-Path -LiteralPath $root) {
        foreach ($f in @(Get-ChildItem -LiteralPath $root -Recurse -Filter *.vcxproj -File -ErrorAction SilentlyContinue)) {
            [void]$set.Add($f.BaseName)
        }
    }
    $script:ProjectCache[$dir] = $set
    return $set
}

function Get-CTestNames([string]$dir) {
    if ($script:TestCache.ContainsKey($dir)) { return $script:TestCache[$dir] }
    $set = [System.Collections.Generic.HashSet[string]]::new()
    $root = Join-Path $RepoRoot $dir
    if (Test-Path -LiteralPath $root) {
        try {
            $list = & ctest --test-dir $root -C Debug -N 2>&1
            foreach ($line in @($list)) {
                $m = [regex]::Match([string]$line, 'Test\s*#\d+:\s*(.+)$')
                if ($m.Success) { [void]$set.Add($m.Groups[1].Value.Trim()) }
            }
        }
        catch { }   # 无 ctest 时不判该项，其余规则照常
    }
    $script:TestCache[$dir] = $set
    return $set
}

# 校验一条测试命令是否「照着就能跑」。返回 $null 表示没问题，否则返回拒绝原因。
function Assert-TestCommand([string]$name, [string]$command, [string]$field) {
    if ($command -match '\|') {
        return "$field command 含管道（'$name'）：exit_code 可能被下游命令覆盖"
    }
    $ph = PlaceholderHit $command
    if ($ph -ne "") {
        return "$field command 含占位符 '$ph'（'$name'）：该命令从未实际执行"
    }
    if ($command -notmatch '^\s*(ctest|cmake|pwsh|powershell)\b' -and
        $command -notmatch '^\s*"?[A-Za-z]:\\') {
        return "$field command 不是可直接复现的命令行（'$name'）：'$command'"
    }
    if ($command -match '^\s*ctest\b') {
        $dirM = [regex]::Match($command, '--test-dir\s+(\S+)')
        if (-not $dirM.Success) {
            return "$field command 缺 --test-dir，无法确定测的是哪个构建目录（'$name'）"
        }
        $tdir = $dirM.Groups[1].Value
        if (@("build", "build-bridge") -notcontains $tdir) {
            return "$field command 的 --test-dir 必须是 build/build-bridge，实际 '$tdir'（'$name'）"
        }
        $reM = [regex]::Match($command, '(?:-R|--tests-regex)\s+(\S+)')
        if (-not $reM.Success) {
            return "$field command 缺 -R <^名$>，实际跑了整个套件而非该测试（'$name'）"
        }
        $re = $reM.Groups[1].Value
        if ($re -notmatch '^\^.+\$$') {
            return "$field command 的 -R 正则未锚定（'$re'），会误匹配其他测试（'$name'）"
        }
        $known = @(Get-CTestNames $tdir)
        if ($known.Count -gt 0) {
            $matched = @($known | Where-Object { $_ -match $re })
            if ($matched.Count -eq 0) {
                return "$field 的 -R $re 在 $tdir 的 CTest 清单中匹配 0 个测试（'$name'）：测试名不存在"
            }
            $byName = @($known | Where-Object { $_ -eq $name })
            if ($byName.Count -eq 0) {
                return "$field 声明的测试名 '$name' 不在 $tdir 的 CTest 清单中"
            }
        }
        if ($name -match 'GPU' -and $command -notmatch '--timeout\s+\d+') {
            return "$field GPU 测试 '$name' 必须有界 --timeout，否则挂死与跳过无法区分"
        }
    }
    elseif ($command -match '^\s*(pwsh|powershell)\b') {
        $fM = [regex]::Match($command, '-File\s+(\S+)')
        $scriptPath = ""
        if ($fM.Success) { $scriptPath = $fM.Groups[1].Value }
        else {
            $plain = [regex]::Match($command, '(?im)([\w\./\-]+\.ps1)')
            if ($plain.Success) { $scriptPath = $plain.Groups[1].Value }
        }
        if ($scriptPath -eq "") {
            return "$field command 用 pwsh 但未指明 -File 脚本（'$name'）"
        }
        $abs = if ([IO.Path]::IsPathRooted($scriptPath)) { $scriptPath } else { Join-Path $RepoRoot $scriptPath }
        if (-not (Test-Path -LiteralPath $abs)) {
            return "$field command 引用的脚本不存在：$scriptPath（'$name'）"
        }
    }
    elseif ($command -match '^\s*"?(?<exe>[A-Za-z]:\\.+\.exe)"?\s*$') {
        # 不经 CTest、直接运行测试可执行文件：必须落在构建输出目录且文件确在，
        # 否则「跑过 exe」无法与「跑过某个旧 exe」区分。
        $exe = $Matches['exe']
        if ($exe -notmatch '(?i)\\(build|build-bridge)\\out\\') {
            return "$field command 直接运行的 exe 不在 build/build-bridge 的 out 目录下（'$name'）：'$exe'"
        }
        if ([IO.Path]::GetFileNameWithoutExtension($exe) -ne $name) {
            return "$field command 的 exe 名与声明的测试名 '$name' 不一致（'$exe'）"
        }
        if (-not (Test-Path -LiteralPath $exe)) {
            return "$field command 引用的可执行文件不存在：$exe（'$name'）"
        }
        if ($name -match 'GPU') {
            return "$field GPU 测试 '$name' 直接运行时无法加 --timeout，须改用 ctest --timeout 记录"
        }
    }
    return $null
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

# 证据文件可声明 status（缺省按 done 处理，以兼容既有证据）。一旦显式声明为
# withdrawn/partial，本文件就不再是「完成证明」：引用它为前置的任务会随之失败。
$docStatus = Text $doc "status"
if ($docStatus -eq "") { $docStatus = "done" }
if (@("done", "withdrawn", "partial") -notcontains $docStatus) {
    Fail "证据 status '$docStatus' 非法：只能是 done/withdrawn/partial（缺省按 done）"
}
elseif ($docStatus -ne "done") {
    Fail "证据文件 status='$docStatus'：已撤回或部分完成的证据不能证明任务完成"
}

# corrections 是更正记录：存在就必须逐条写清「针对什么、结论如何、依据、重验要求」。
if (Has $doc "corrections") {
    $corrections = @($doc.corrections)
    if ($corrections.Count -gt 0) {
        $ci = 0
        foreach ($c in $corrections) {
            ++$ci
            foreach ($field in @("scope", "verdict", "basis", "required")) {
                $cv = Text $c $field
                if ($cv -eq "") {
                    Fail "corrections[$ci] 缺 $field 字段"
                }
                elseif ((IsGeneric $cv) -or ((PlaceholderHit $cv) -ne "")) {
                    Fail "corrections[$ci].$field 过于笼统或含占位符：'$cv'"
                }
            }
        }
        if ($docStatus -eq "done") {
            Fail "证据含 $($corrections.Count) 条 corrections 却仍标 done：有更正记录说明原结论不可信"
        }
    }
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
        elseif ((IsGeneric $evidence)) {
            Fail "acceptance[$index] 证据过于笼统（'$item' → '$evidence'）：必须指向具体测试/断言/文件"
        }
        elseif ((PlaceholderHit $evidence) -ne "") {
            Fail "acceptance[$index] 证据含占位符（'$(PlaceholderHit $evidence)'）：不能证明实际验证过"
        }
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

        # 权威任务图里的 status 是交叉核验：证据自报 done 不算，图也须 done。
        # 缺省视为 done（既有节点未逐一声明）。
        $graphStatus = Text $graphTask "status"
        if ($graphStatus -ne "" -and @("planned", "partial", "withdrawn", "done", "blocked") -notcontains $graphStatus) {
            Fail "任务 $task 的图内 status '$graphStatus' 非法：只能是 planned/partial/withdrawn/done/blocked"
            ++$badPre
        }
        elseif ($graphStatus -ne "" -and $graphStatus -ne "done") {
            Fail "任务 $task 在权威任务图中 status='$graphStatus'（非 done）：证据不得单方面声明完成"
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
            # 交叉核验权威任务图：图中该前置若显式声明非 done，证据自报 done 不成立。
            if ($graphTasks.ContainsKey($id)) {
                $preStatus = Text $graphTasks[$id] "status"
                if ($preStatus -ne "" -and @("planned", "partial", "withdrawn", "done", "blocked") -notcontains $preStatus) {
                    Fail "前置 $id 的图内 status '$preStatus' 非法：只能是 planned/partial/withdrawn/done/blocked"
                    ++$badPre
                    continue
                }
                if ($preStatus -ne "" -and $preStatus -ne "done") {
                    Fail "前置 $id 在权威任务图中 status='$preStatus'（非 done）：自报 done 与任务图冲突"
                    ++$badPre
                    continue
                }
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

            # 撤回过的证据即使被改写成 "commit xxx" 形式引用，也依然是无效前置：
            # 按约定路径查该任务的证据文件，若其 status 非 done 直接判定依赖未满足。
            $stdEv = Join-Path $RepoRoot ("scripts\ci\evidence\{0}.json" -f $id)
            if (Test-Path -LiteralPath $stdEv) {
                # fail-closed：解析不出来既不能证明 done，也不能证明撤回，只能算未满足。
                # 旧实现把解析失败静默让给下方提交捷径，等于「损坏的证据 + 任意提交」即可通过。
                $stdDoc = $null
                try {
                    $stdDoc = Get-Content -LiteralPath $stdEv -Raw | ConvertFrom-Json
                }
                catch {
                    Fail "前置 $id 的证据文件无法解析为 JSON：$stdEv（损坏的证据不能充当已满足的依赖）"
                    ++$badPre
                    continue
                }
                if ($null -eq $stdDoc) {
                    Fail "前置 $id 的证据文件为空或不含 JSON 对象：$stdEv（空证据不能充当已满足的依赖）"
                    ++$badPre
                    continue
                }
                $stdStatus = Text $stdDoc "status"
                if ($stdStatus -eq "") { $stdStatus = "done" }
                if ($stdStatus -ne "done") {
                    Fail "前置 $id 的证据文件 status='$stdStatus'（非 done）：已撤回或部分完成的证据不能充当已满足的依赖"
                    ++$badPre
                    continue
                }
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
        $commitDates = @{}
        foreach ($src in $sources) {
            $srcGit = ($src -replace '\\', '/')
            $full = Join-Path $RepoRoot $srcGit
            if ((PlaceholderHit $srcGit) -ne "") {
                Fail "source 含占位符（'$(PlaceholderHit $srcGit)'）：$src"
                ++$dirty
                continue
            }
            if (-not (Test-Path -LiteralPath $full)) {
                Fail "source 不存在：$src"
                ++$dirty
                continue
            }

            if ($commit -ne "") {
                # 未提交漂移：验证过的内容必须已落在 HEAD 里，不能只在工作区。
                $diff = RunGit @("diff", "--quiet", "HEAD", "--", $srcGit)
                if ($diff.Code -ne 0) {
                    Fail "source 有未提交改动，验证对象不在任何提交中：$src"
                    ++$dirty
                }
                # 该提交必须含此文件（后续任务再改它不影响本步的历史事实）
                $inTree = RunGit @("cat-file", "-e", "$commit`:$srcGit")
                if ($inTree.Code -ne 0) {
                    Fail "提交 $commit 的树中不存在 source：$src"
                    ++$dirty
                }
                # 本步验证时间必须不早于该文件在提交链中的最后改动时间
                $lastTouch = RunGit @("log", "-1", "--format=%ct", $commit, "--", $srcGit)
                if ($lastTouch.Code -eq 0 -and $lastTouch.Out -match '^\d+$') {
                    $commitDates[$srcGit] = [datetime]::ParseExact(
                        ([DateTimeOffset]::FromUnixTimeSeconds([int64]$lastTouch.Out.Trim())).LocalDateTime.ToString("yyyy-MM-ddTHH:mm:ss"),
                        "yyyy-MM-ddTHH:mm:ss", [Globalization.CultureInfo]::InvariantCulture)
                }
                if ($touched -notcontains $srcGit) {
                    Fail "提交 $commit 未修改声明的 source：$src"
                    ++$untouched
                }
            }
        }
        if ($dirty -eq 0 -and $untouched -eq 0) {
            Pass "源文件 $($sources.Count) 项已提交、无未提交漂移且确被该提交修改"
        }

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
            $ph = PlaceholderHit $command
            if ($ph -ne "") {
                Fail "build.command 含占位符 '$ph'：该命令从未实际执行，不能作为构建证据"
            }
            if ($null -eq $exitCode -or [int]$exitCode -ne 0) {
                Fail "build.exit_code 不是 0（实际 '$exitCode'）"
            }

            # 声明的目标必须真实存在于构建目录（VS 生成器：每个目标一个 .vcxproj）
            $tgtMatch = [regex]::Match($command, '--target\s+(\S+)')
            if (-not $tgtMatch.Success) {
                Fail "build.command 未使用 --target 指定具体目标：'$command'"
            }
            elseif ($config -in @("build", "build-bridge") -and (@(Get-Targets $config).Count -gt 0)) {
                $tgt = $tgtMatch.Groups[1].Value
                if (@(Get-Targets $config) -notcontains $tgt) {
                    Fail "构建目标 '$tgt' 不存在于 $config（不可能是刚构建过的目标）"
                }
            }

            $verified = $null
            if ($verifiedAt -notmatch '^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}$') {
                Fail "build.verified_at 必须是本地 ISO 时间（yyyy-MM-ddTHH:mm:ss），实际 '$verifiedAt'"
            }
            else {
                try { $verified = [datetime]::ParseExact($verifiedAt, "yyyy-MM-ddTHH:mm:ss", [Globalization.CultureInfo]::InvariantCulture) }
                catch { Fail "build.verified_at 不可解析：'$verifiedAt'" }
            }

            if ($null -ne $verified) {
                if ($verified -gt (Get-Date).AddMinutes(5)) {
                    Fail "build.verified_at 晚于当前时间（'$verifiedAt'）：自报时间不可信，需重跑并如实记录"
                }
                $stale = 0
                foreach ($srcGit in $commitDates.Keys) {
                    if ($commitDates[$srcGit] -gt $verified) {
                        Fail "构建早于源文件 $srcGit 的最后提交，属旧构建"
                        ++$stale
                    }
                }
                if ($stale -eq 0) { Pass "构建时间 $verifiedAt 有效且晚于源文件提交时间" }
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
                elseif ((PlaceholderHit $name) -ne "") {
                    Fail "tests[$i] name 含占位符（'$(PlaceholderHit $name)'）：测试名必须是具体 CTest 名"
                    ++$badTests
                }
                if ($command -eq "") { Fail "tests[$i] 缺 command（'$name'）"; ++$badTests }
                else {
                    $why = Assert-TestCommand $name $command "tests[$i]"
                    if ($null -ne $why) { Fail $why; ++$badTests }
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
                if ($name -match 'GPU') {
                    $dev = Text $t "device"
                    if ($dev -eq "") {
                        Fail "tests[$i] GPU 测试 '$name' 必须记录 device（实际运行到的 GPU 名），否则「通过」可能来自无设备环境"
                        ++$badTests
                    }
                    elseif ((PlaceholderHit $dev) -ne "" -or (IsGeneric $dev)) {
                        Fail "tests[$i] GPU 测试 '$name' 的 device 记录不合格：'$dev'"
                        ++$badTests
                    }
                }
            }
            if ($badTests -eq 0) { Pass "测试 $($tests.Count) 条均可复现、exit 0、passed 且未 skip" }

            # 公共头改动必须双配置验证（build 与 build-bridge 的编译期宏不同）
            $publicHeader = @($sources | Where-Object {
                $_ -match '(?i)^inc[/\\]hgl[/\\](core|vk|ecs|math)[/\\]'
            })
            if ($publicHeader.Count -gt 0) {
                $bridge = @($tests | Where-Object {
                    $c = Text $_ "command"
                    ($c -match '--test-dir\s+build-bridge') -or ($c -match '(?i)\\build-bridge\\')
                })
                if ($bridge.Count -eq 0) {
                    Fail "改动公共头（$($publicHeader -join ', ')）必须提供 build-bridge 配置的测试证据"
                }
                else { Pass "含 $($bridge.Count) 条 build-bridge 配置测试证据" }
            }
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
            $dGit = ($d -replace '\\', '/')
            if ((PlaceholderHit $dGit) -ne "") {
                Fail "交付文件含占位符（'$(PlaceholderHit $dGit)'）：$d"
                ++$missing
                continue
            }
            if (-not (Test-Path -LiteralPath (Join-Path $RepoRoot $dGit))) {
                Fail "交付文件不存在：$d"
                ++$missing
                continue
            }
            # 交付物必须已入库且与工作区一致，否则「文档已写」只存在于本地
            $tracked = RunGit @("ls-files", "--error-unmatch", $dGit)
            if ($tracked.Code -ne 0) {
                Fail "交付文件未被 git 跟踪（不构成交付）：$d"
                ++$missing
                continue
            }
            $drift = RunGit @("diff", "--quiet", "HEAD", "--", $dGit)
            if ($drift.Code -ne 0) {
                Fail "交付文件相对 HEAD 有未提交改动，证据未固化：$d"
                ++$missing
            }
        }
        if ($missing -eq 0) { Pass "交付文件 $($deliverables.Count) 项存在、已入库且无未提交漂移" }
    }

    # 调查任务不需要构建；若声称构建，则必须是可核对的真实构建（拒绝 --target x 之类占位）
    if (Has $doc "build") {
        $ibc = Text $doc.build "command"
        $iph = PlaceholderHit $ibc
        if ($iph -ne "") {
            Fail "调查任务的 build.command 含占位符 '$iph'：文档类任务不应记录未实际执行的构建"
        }
        $iTgt = [regex]::Match($ibc, '--target\s+(\S+)')
        $iCfg = Text $doc.build "config"
        if ($iTgt.Success -and @("build", "build-bridge") -contains $iCfg -and
            (@(Get-Targets $iCfg).Count -gt 0) -and
            (@(Get-Targets $iCfg) -notcontains $iTgt.Groups[1].Value)) {
            Fail "调查任务的 build 目标 '$($iTgt.Groups[1].Value)' 不存在于 $iCfg：疑似占位构建记录"
        }
    }

    if ($commit -ne "") {
        $exists = RunGit @("cat-file", "-e", "$commit^{commit}")
        if ($exists.Code -ne 0) { Fail "声明了 commit 但对象不存在：$commit" }
        else {
            $anc = RunGit @("merge-base", "--is-ancestor", $commit, "HEAD")
            if ($anc.Code -ne 0) { Fail "调查任务的 commit $commit 不是 HEAD 祖先：交付未进入当前历史" }
        }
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
