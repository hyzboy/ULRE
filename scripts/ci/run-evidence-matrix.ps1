param(
    [Parameter(Mandatory = $true)][string]$Task,
    # 取证基准提交：证据门禁要求「该提交修改了每一个声明的 source」且
    # build.verified_at 晚于这些 source 的最后提交时间。默认取当前 HEAD。
    [string]$Commit = "HEAD",
    # 本节点声明的源文件（相对仓库根，须与证据 JSON 的 sources 完全一致）
    [string[]]$Sources = @(),
    # 需要构建的测试目标（一次 MSBuild 调用建全，避免「某目录缺目标」返工）
    [string[]]$Targets = @(),
    # 主目标：证据 JSON 的 build.command 用它生成单 --target 命令（门禁只解析第一个 --target）
    [string]$PrimaryTarget = "",
    # 需要逐条取证的 CTest 名（每条生成一个锚定 -R ^名$ 命令）
    [string[]]$Tests = @(),
    [string[]]$Dirs = @("build", "build-bridge"),
    [string[]]$Configs = @("Debug", "Release"),
    [int]$Timeout = 300,
    [string]$Device = "",
    [string]$LogDir = "",
    [string]$Out = "",
    [switch]$SkipBuild,
    [switch]$SkipTest,
    [switch]$Configure,
    # 只做证据结构预检（秒级，不构建不跑测试）：提交前先把门禁会 FAIL 的点找出来
    [switch]$PreflightOnly,
    # 两个构建目录并行取证（各自独立对象目录；已加 /nodeReuse:false 规避常驻节点抢文件）
    [switch]$Parallel,
    # 只打印并行子进程的命令行并退出（回归用：证明含空格的值被正确引用）
    [switch]$DumpArgLine
)

# ─────────────────────────────────────────────────────────────────────────────
# 证据矩阵执行器（rh* 节点提速用）
#
# 为什么需要它：证据门禁 scripts/ci/check-resource-task-evidence.ps1 要求
#   · build.verified_at 晚于每个声明 source 的最后提交时间 ⇒ 全矩阵必须在「实现提交之后」跑；
#   · tests[].command 会被门禁逐条重放，且 -R 必须锚定单个测试名；
#   · GPU 测试必须记录真实 device 名，SKIP 不算通过；
#   · 改动 inc/hgl/(core|vk|ecs|math) 公共头必须有 build-bridge 证据。
# 手工做这件事的成本是「往返次数」而非「计算量」（实测：no-op 增量构建 ~2s，
# 3 条 ctest 合计 ~0.6s，但每轮往返要付编译 + 工具调用延迟）。本脚本把
# 「预检 → 一次建全目标 → 逐条重放取证 → 生成可直接粘贴的 JSON 片段」压成一条命令。
#
# 推荐用法（配合「提交后单次全矩阵 + amend」流程）：
#   # 1) 调试期：只跑受影响的最小配置（不取证）
#   pwsh scripts/ci/run-evidence-matrix.ps1 -Task rh6-compute -Sources ... -Targets ... `
#        -Dirs build -Configs Debug -Tests ... -SkipTest:$false -PreflightOnly
#   # 2) 实现提交之后：一次全矩阵取证
#   pwsh scripts/ci/run-evidence-matrix.ps1 -Task rh6-compute -Commit <sha> `
#        -Sources a,b -Targets T1,T2 -PrimaryTarget T1 -Tests T1,T2,T3 -Parallel
#   # 3) 把打印的片段（build + tests）粘进 scripts/ci/evidence/<task>.json，再跑门禁
#
# 退出码：0 = 预检无致命项且矩阵全绿；1 = 存在构建/测试失败；2 = 参数或预检阻断。
# ─────────────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Continue"

# pwsh -File 传参不会把 "a,b" 拆成数组，这里统一按逗号展开，两种调用方式都可用
function Expand-List([string[]]$list) {
    if (-not $list) { return @() }
    return @($list | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ -ne "" })
}
$Sources = Expand-List $Sources
$Targets = Expand-List $Targets
$Tests   = Expand-List $Tests
$Dirs    = Expand-List $Dirs
$Configs = Expand-List $Configs
if ($Dirs.Count -eq 0)   { $Dirs = @("build", "build-bridge") }
if ($Configs.Count -eq 0) { $Configs = @("Debug", "Release") }

$repoRoot = (Resolve-Path (Join-Path (Split-Path -Parent $PSCommandPath) "..\..")).Path
Set-Location $repoRoot

# Start-Process -ArgumentList 收到数组时只做「空格拼接」，不会为含空格的值加引号。
# 于是 `-Device "AMD Radeon RX 6700 XT"` 到子进程会变成三个独立参数，报
# 「A positional parameter cannot be found that accepts argument 'Radeon'」。
# 所有子进程参数统一在这里做命令行级引用，含空格的设备名、日志目录与路径都走同一条路。
function Quote-ProcessArg([string]$value) {
    if ($null -eq $value -or $value -eq "") { return '""' }
    if ($value -notmatch '[\s"]') { return $value }
    $escaped = [regex]::Replace($value, '(\\*)"', '$1$1\"')
    $escaped = [regex]::Replace($escaped, '(\\+)$', '$1$1')
    return '"' + $escaped + '"'
}

function Join-ProcessArgs([string[]]$values) {
    return (@($values | ForEach-Object { Quote-ProcessArg $_ }) -join ' ')
}

$warnings = [Collections.ArrayList]::new()
$failures = [Collections.ArrayList]::new()

function Add-Warn([string]$m) { [void]$warnings.Add($m); Write-Host "  WARN  $m" -ForegroundColor Yellow }
function Add-Fail([string]$m) { [void]$failures.Add($m);   Write-Host "  FAIL  $m" -ForegroundColor Red }
function Stamp { (Get-Date).ToString("yyyy-MM-ddTHH:mm:ss") }

function RunGit([string[]]$args_) {
    $o = & git -c core.quotepath=off @args_ 2>&1
    return [pscustomobject]@{ Code = $LASTEXITCODE; Out = @($o | ForEach-Object { "$_" }) }
}

function NowIso { return (Get-Date).ToString("yyyy-MM-ddTHH:mm:ss") }

# ── 0. 并行编排：每个构建目录派一个子进程，最后合并片段 ─────────────────────
if ($Parallel -and $Dirs.Count -gt 1 -and -not $PreflightOnly) {
    $env:RH_MATRIX_CHILD = "1"
    if (-not $Out) { $Out = Join-Path $repoRoot "build\evidence\$Task.fragment.json" }
    if ($DumpArgLine) { $Out = Join-Path $env:TEMP "rh-argline-probe.json" }
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Out) | Out-Null
    $tmpFrag = @()
    $jobs = @()
    foreach ($d in $Dirs) {
        $fragPath = Join-Path $env:TEMP ("rhfrag-{0}-{1}-{2}.json" -f $Task, $d, (Get-Random))
        $tmpFrag += , @{ Dir = $d; Frag = $fragPath }
        $argList = @(
            "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", $PSCommandPath,
            "-Task", $Task, "-Commit", $Commit, "-Dirs", $d, "-Out", $fragPath
        )
        if ($Sources)        { $argList += @("-Sources", ($Sources -join ",")) }
        if ($Targets)        { $argList += @("-Targets", ($Targets -join ",")) }
        if ($PrimaryTarget)  { $argList += @("-PrimaryTarget", $PrimaryTarget) }
        if ($Tests)          { $argList += @("-Tests", ($Tests -join ",")) }
        if ($Configs)        { $argList += @("-Configs", ($Configs -join ",")) }
        if ($Device)         { $argList += @("-Device", $Device) }
        if ($LogDir)         { $argList += @("-LogDir", $LogDir) }
        $argList += @("-Timeout", "$Timeout")
        if ($SkipBuild)      { $argList += @("-SkipBuild") }
        if ($SkipTest)       { $argList += @("-SkipTest") }
        if ($Configure)      { $argList += @("-Configure") }
        if ($DumpArgLine) { Write-Host "ARGV-LINE: $(Join-ProcessArgs $argList)"; exit 0 }
        $jobs += Start-Process -FilePath "pwsh" -ArgumentList (Join-ProcessArgs $argList) -PassThru -NoNewWindow
    }
    Write-Host "== 并行取证：$($Dirs -join ', ')" -ForegroundColor Cyan
    foreach ($j in $jobs) { $j.WaitForExit() }
    $merged = [ordered]@{ task = $Task; commit = ""; build = $null; tests = @(); warnings = @(); dir = $Dirs[0] }
    $builds = @(); $allTests = @(); $allWarn = @(); $commitSha = ""
    foreach ($f in $tmpFrag) {
        if (-not (Test-Path $f.Frag)) { Add-Fail "并行子进程未产出片段（$($f.Dir)）"; continue }
        $obj = Get-Content $f.Frag -Raw | ConvertFrom-Json
        if ($obj.build)  { $builds += $obj.build }
        if ($obj.tests) { $allTests += @($obj.tests) }
        if ($obj.warnings) { $allWarn += @($obj.warnings) }
        if ($obj.commit) { $commitSha = $obj.commit }
        Remove-Item $f.Frag -Force -ErrorAction SilentlyContinue
    }
    $primary = $builds | Where-Object { $_.config -eq "build" } | Select-Object -First 1
    if (-not $primary) { $primary = $builds | Select-Object -First 1 }
    $result = [ordered]@{
        task = $Task; commit = $commitSha; preflight = $true
        build = $primary; tests = $allTests
        warnings = @((@($allWarn) + @($builds | ForEach-Object { "build($($_.config)) verified_at=$($_.verified_at)" })) | Select-Object -Unique)
    }
    $json = $result | ConvertTo-Json -Depth 8
    if ($Out) { Set-Content -Path $Out -Value $json -Encoding utf8 }
    Write-Host "`n== 合并片段已输出到 $Out（build 取 $($primary.config)，tests $($allTests.Count) 条）" -ForegroundColor Green
    Write-Host $json
    exit $(if ($failures.Count) { 1 } else { 0 })
}

# ── 1. 参数与提交预检 ────────────────────────────────────────────────────────
Write-Host "== 证据矩阵：$Task" -ForegroundColor Cyan
Write-Host "  目录=$($Dirs -join ',')  配置=$($Configs -join ',')  目标=$($Targets -join ',')  测试=$($Tests -join ',')"

if (-not $PrimaryTarget -and $Targets.Count -gt 0) { $PrimaryTarget = $Targets[0] }

$g = RunGit @("rev-parse", "--verify", "$Commit^{commit}")
if ($g.Code -ne 0 -or $g.Out.Count -eq 0) { Add-Fail "提交不存在：$Commit"; exit 2 }
$commitSha = $g.Out[0].Trim()

$g2 = RunGit @("merge-base", "--is-ancestor", $commitSha, "HEAD")
if ($g2.Code -ne 0) { Add-Fail "$commitSha 不是 HEAD 的祖先（门禁会拒绝）" }

$touched = @()
$g3 = RunGit @("diff-tree", "--no-commit-id", "--name-only", "-r", $commitSha)
if ($g3.Code -eq 0) { $touched = @($g3.Out | Where-Object { $_ -ne "" }) }

foreach ($s in $Sources) {
    if ($touched -notcontains $s) {
        Add-Fail "source 未被 $commitSha 修改：$s（门禁要求「提交必须修改每个声明的 source」，需把它并入同一提交）"
    }
    $gt = RunGit @("cat-file", "-e", "${commitSha}:$s")
    if ($gt.Code -ne 0) { Add-Fail "source 不在该提交树中：$s" }
    $gd = RunGit @("diff", "--quiet", "HEAD", "--", $s)
    if ($gd.Code -ne 0) { Add-Fail "source 相对 HEAD 有未提交漂移：$s（先提交再取证）" }
}

$publicHeaders = @($Sources | Where-Object { $_ -match '(?i)^inc[/\\]hgl[/\\](core|vk|ecs|math)[/\\]' })
if ($publicHeaders.Count -gt 0 -and $Dirs -notcontains "build-bridge" -and $env:RH_MATRIX_CHILD -ne "1") {
    Add-Warn "改动公共头（$($publicHeaders -join ', ')）必须有 build-bridge 测试证据，但本次 -Dirs 未含 build-bridge"
}
if ($Tests.Count -eq 0) { Add-Fail "未声明 -Tests，无法产生测试证据" }
if ($Targets.Count -eq 0 -and -not $SkipBuild) { Add-Warn "未声明 -Targets，将只做预检/测试" }
if (-not $PreflightOnly -and -not $SkipBuild -and -not $SkipTest) {
    if ($commitSha -eq (RunGit @("rev-parse", "HEAD")).Out[0].Trim() -and $Sources.Count -gt 0) {
        Write-Host "  提示 取证提交即 HEAD，符合「先提交、再验证、再写证据」" -ForegroundColor DarkGray
    } else {
        Add-Warn "取证提交不是 HEAD：门禁要求 verified_at 晚于 source 最后提交，确认中间没有后续改动"
    }
}

if ($PreflightOnly) {
    Write-Host "`n== 预检完成（未构建未跑测试）：FAIL=$($failures.Count) WARN=$($warnings.Count)" -ForegroundColor Cyan
    exit $(if ($failures.Count) { 1 } else { 0 })
}

# ── 2. 逐目录逐配置：一次建全目标 + 单目标重放取证 + 逐条测试 ────────────────
$dirName = $Dirs[0]
if ($LogDir -eq "") { $LogDir = Join-Path $repoRoot "$dirName\evidence-logs" }
if (-not $Out) { $Out = Join-Path $repoRoot "$dirName\evidence\$Task.fragment.json" }
New-Item -ItemType Directory -Force -Path $LogDir | Out-Null

function Get-TargetsIn([string]$dir) {
    if (-not (Test-Path $dir)) { return @() }
    return @(Get-ChildItem $dir -Recurse -Filter *.vcxproj -ErrorAction SilentlyContinue | ForEach-Object { $_.BaseName })
}

$buildObj = $null
$testObjs = [Collections.ArrayList]::new()
$deviceDetected = ""

foreach ($d in $Dirs) {
    if (-not (Test-Path (Join-Path $d "CMakeCache.txt"))) {
        Add-Fail "构建目录 $d 不存在，先执行：cmake -S . -B $d"
        continue
    }
    if ($Configure) {
        $cl = "$d-configure-$(Get-Date -Format yyyyMMdd-HHmmss).log"
        $t = Measure-Command { & cmake -S . -B $d *> (Join-Path $LogDir $cl) }
        Write-Host ("  {0} 重配置 {1:N0}s exit={2}" -f $d, $t.TotalSeconds, $LASTEXITCODE)
        if ($LASTEXITCODE -ne 0) { Add-Fail "$d 重配置失败，见 $LogDir\$cl" ; continue }
    }
    $avail = Get-TargetsIn $d
    foreach ($tg in $Targets) {
        if ($avail.Count -gt 0 -and $avail -notcontains $tg) {
            Add-Fail "目标 $tg 不存在于 $d（需先 cmake -S . -B $d 注册；该目标不可作证据）"
        }
    }
    foreach ($cfg in $Configs) {
        $tag = "$d-$cfg"
        if (-not $SkipBuild -and $Targets.Count -gt 0) {
            $bl = "$tag-build-$(Get-Date -Format HHmmss).log"
            $t = Measure-Command {
                & cmake --build $d --config $cfg --target @Targets -- /nologo /v:m /nodeReuse:false *> (Join-Path $LogDir $bl)
            }
            $code = $LASTEXITCODE
            Write-Host ("  {0,-22} 建全目标 {1,4:N0}s exit={2}" -f $tag, $t.TotalSeconds, $code)
            if ($code -ne 0) { Add-Fail "$tag 构建失败，见 $LogDir\$bl"; continue }
        }
        # 证据里的 build.command 必须真实执行过：单目标重放一次（no-op 约 2s）
        if (-not $SkipBuild -and $PrimaryTarget) {
            $bc = "cmake --build $d --config $cfg --target $PrimaryTarget"
            $tl2 = Join-Path $LogDir "$tag-target.log"
            $t = Measure-Command { & cmake --build $d --config $cfg --target $PrimaryTarget -- /nologo /v:m /nodeReuse:false *> $tl2 }
            $code = $LASTEXITCODE
            $stamp = Stamp
            Write-Host ("  {0,-22} 主目标重放 {1,4:N0}s exit={2}" -f $tag, $t.TotalSeconds, $code)
            if ($code -ne 0) { Add-Fail "$tag 主目标重放失败：$bc" ; continue }
            if (-not $buildObj) {
                $buildObj = [ordered]@{
                    config      = $d
                    command     = $bc
                    exit_code   = 0
                    verified_at = $stamp
                    notes       = "$($Dirs -join '/') × $($Configs -join '/') 矩阵于提交 $( $commitSha.Substring(0,9) ) 之后重放通过；build.command 为该矩阵中实际执行并成功的单目标构建命令（$tag，耗时 $([math]::Round($t.TotalSeconds))s）"
                }
            }
        }
        if ($SkipTest) { continue }
        foreach ($tn in $Tests) {
            $cmd = "ctest --test-dir $d -C $cfg -R ^$tn`$ --timeout $Timeout --output-on-failure -V"
            $tl = "$tag-$tn-$(Get-Date -Format HHmmss).log"
            $tp = Join-Path $LogDir $tl
            $t = Measure-Command { & ctest --test-dir $d -C $cfg -R "^$tn$" --timeout $Timeout --output-on-failure -V *> $tp }
            $code = $LASTEXITCODE
            $outTxt = @(Get-Content $tp -ErrorAction SilentlyContinue) -join "`n"
            $passed  = ($code -eq 0) -and ($outTxt -match '\s+Passed\s+[\d.]+\s+sec')
            $skipped = ($outTxt -match '\*\*\*Skipped')
            $notRun  = ($code -eq 8 -and $outTxt -match 'No tests were found')
            if (-not $deviceDetected -and $tn -match 'GPU') {
                $m = [regex]::Match($outTxt, 'PhysicalDevice\[([^\]]+?)\s+v\d')
                if ($m.Success) { $deviceDetected = $m.Groups[1].Value.Trim() }
            }
            Write-Host ("  {0,-22} {1,-28} {2,4:N0}s exit={3} passed={4} skipped={5}" -f `
                $tag, $tn, $t.TotalSeconds, $code, $passed, $skipped)
            if ($notRun) { Add-Fail "$tag 的 CTest 清单里没有 $tn（先 cmake -S . -B $d 注册）"; continue }
            if (-not $passed) { Add-Fail "$tag $tn 未通过（exit=$code），见 $LogDir\$tl"; continue }
            if ($skipped) { Add-Fail "$tag $tn 被 SKIP，不能作为通过证据"; continue }
            $entry = [ordered]@{
                name      = $tn
                command   = $cmd
                exit_code = 0
                passed    = $true
                skipped   = $false
                log       = "$LogDir/$($tl -replace '\\','/')"
            }
            if ($tn -match 'GPU') {
                $dv = if ($Device) { $Device } else { $deviceDetected }
                if (-not $dv) { Add-Fail "$tn 为 GPU 测试但未取得 device 名（用 -Device 显式指定）"; continue }
                $entry["device"] = $dv
            }
            [void]$testObjs.Add($entry)
        }
    }
}

# ── 3. 输出证据片段 ─────────────────────────────────────────────────────────

New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Out) | Out-Null

$frag = [ordered]@{
    task     = $Task
    commit   = $commitSha
    sources  = $Sources
    build    = $buildObj
    tests    = $testObjs
    warnings = @($warnings)
}
Set-Content -Path $Out -Value ($frag | ConvertTo-Json -Depth 8) -Encoding utf8

Write-Host "`n== 矩阵完成：tests=$($testObjs.Count) FAIL=$($failures.Count) WARN=$($warnings.Count)" -ForegroundColor Cyan
Write-Host "  片段已写入 $Out" -ForegroundColor Green
Write-Host "  粘贴要点：build 对象取 config=build 那条；tests 数组可直接整段替换进 scripts/ci/evidence/$Task.json" -ForegroundColor DarkGray
if ($deviceDetected) { Write-Host "  实测 device：$deviceDetected" -ForegroundColor DarkGray }
exit $(if ($failures.Count) { 1 } else { 0 })
