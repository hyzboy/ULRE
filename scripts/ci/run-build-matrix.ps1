param(
    # 参与矩阵的构建目录（相对仓库根）。允许第三个目录：证据门禁只把
    # build / build-bridge 认作 ctest/exe/build.config 证据，第三目录的结果
    # 由本脚本产出、再以 `pwsh -File scripts/ci/run-build-matrix.ps1 ...` 记入 tests。
    [string[]]$Dirs = @("build", "build-bridge"),
    [string[]]$Configs = @("Debug", "Release"),
    # 显式目标名。与 -FromLabel / -AlsoTargets 取并集。
    [string[]]$Targets = @(),
    # 从 CTest 标签推导目标名（标签名与目标名在本仓库一致）
    [string]$FromLabel = "",
    # 无条件并入的目标名（例如 TestCaptureGroup：correction 85.3 禁止再把它排除在覆盖之外）
    [string[]]$AlsoTargets = @(),
    # 机器可读结果（必填）
    [Parameter(Mandatory = $true)][string]$Out,
    # 逐条构建/测试日志目录（必填）
    [Parameter(Mandatory = $true)][string]$LogDir,
    [int]$Timeout = 300,
    # 构建成功后在同一目录同一配置逐条跑 CTest（第三目录的功能覆盖只能这样取得）
    [switch]$RunTests,
    # 只枚举解决方案成员与目标可用性，不构建
    [switch]$ListOnly,
    # 构建前对每个目录重跑一次 cmake 配置（沿用既有 cache）
    [switch]$Configure
)

# ─────────────────────────────────────────────────────────────────────────────
# 逐目标构建矩阵执行器（rh9-build-matrix 载体）
#
# 为什么需要它：correction 85.2 第 2 条把本节点的验收从「全量构建整体作门禁」
# 改成「按解决方案内已存在的目标逐个构建并留证」。全量构建里存在与本任务链
# 无关的既有失败（WasmCScriptHost_codegen / CMAudio src-evaluate / vcpkg z-applocal 等），
# 整体退出码无法作为放行依据；而一次 MSBuild 调用建多个目标又会触发
# `ULRE.ECS.Render.lib : fatal error LNK1235`（多项目并行链接读写同一 .lib）。
#
# 本脚本固化两条实测规避：
#   · $env:MSBUILDDISABLENODEREUSE = "1"（常驻节点会跨调用抢文件）
#   · 一次调用只给一个 --target，并附 /nologo /v:m /m:1 /p:BuildInParallel=false
#
# 目标可用性按目录的解决方案文件（ULRE.slnx / ULRE.sln）枚举，而不是写死清单：
# ULRE_ENABLE_PROFILING / ULRE_ENABLE_DEBUG_BRIDGE 会条件删源与条件加测试
# （src/ecs/CMakeLists.txt:483-500、:733-753；src/Vulkan/CMakeLists.txt:276-294），
# 不同配置的目标集本就不同。某目录解决方案里没有的目标记入 absent，
# 不算失败，也不静默丢弃。
#
# SndFile / CMAudio 是否接入 ULRE 解决方案单独记录在 solution_membership，
# 不与构建结果混淆（correction 85.2 第 2 条 / 85.3 第 1 条：不修 sndfile）。
#
# 退出码：0 = 声明的构建（以及 -RunTests 时的测试）全部通过；1 = 存在失败；2 = 参数阻断。
# ─────────────────────────────────────────────────────────────────────────────

$ErrorActionPreference = "Continue"

function Expand-List([string[]]$list) {
    if (-not $list) { return @() }
    return @($list | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ -ne "" })
}

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
Set-Location $repoRoot
$env:MSBUILDDISABLENODEREUSE = "1"

$Dirs = Expand-List $Dirs
$Configs = Expand-List $Configs
$Targets = Expand-List $Targets
$AlsoTargets = Expand-List $AlsoTargets

if ($Dirs.Count -eq 0 -or $Configs.Count -eq 0) { Write-Host "FAIL: Dirs/Configs 为空"; exit 2 }
if (-not (Get-Command cmake -ErrorAction SilentlyContinue)) { Write-Host "FAIL: 找不到 cmake"; exit 2 }

$logRoot = if ([IO.Path]::IsPathRooted($LogDir)) { $LogDir } else { Join-Path $repoRoot $LogDir }
$outPath = if ([IO.Path]::IsPathRooted($Out)) { $Out } else { Join-Path $repoRoot $Out }
New-Item -ItemType Directory -Force -Path $logRoot | Out-Null
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $outPath) | Out-Null

# 解决方案成员： basename -> 相对构建目录的 .vcxproj 路径。
# 必须读解决方案文件而不是扫磁盘上的 .vcxproj：CMake 重新配置不会删除上一次
# 配置生成的工程文件，磁盘上会留下已移出解决方案的陈旧工程（实测 build 目录
# 留有 TestCaptureGroup.vcxproj，而当前 ULRE_ENABLE_DEBUG_BRIDGE=OFF 的解决方案
# 并不含它）。correction 85.2 的措辞是「解决方案内已存在的目标」，以解决方案为准。
# Visual Studio 18 2026 生成 XML 格式 ULRE.slnx；旧版生成 ULRE.sln，两者都支持。
function Get-SolutionProjects([string]$dir) {
    $map = @{}
    $full = Join-Path $repoRoot $dir
    if (-not (Test-Path $full)) { return $map }
    $slnx = Get-ChildItem -Path $full -Filter *.slnx -File | Select-Object -First 1
    if ($slnx) {
        [xml]$xml = Get-Content $slnx.FullName -Raw
        # 工程节点大多嵌在 <Folder> 里，必须取全部后代而不是 Solution.Project 直接子节点
        foreach ($p in $xml.SelectNodes("//Project")) {
            $rel = $p.Path
            if (-not $rel) { continue }
            $map[[IO.Path]::GetFileNameWithoutExtension($rel)] = $rel
        }
        return $map
    }
    $sln = Get-ChildItem -Path $full -Filter *.sln -File | Select-Object -First 1
    if ($sln) {
        foreach ($line in (Get-Content $sln.FullName)) {
            if ($line -match '^Project\("[^"]*"\)\s*=\s*"[^"]*",\s*"([^"]+)"') {
                $rel = $Matches[1]
                $map[[IO.Path]::GetFileNameWithoutExtension($rel)] = $rel
            }
        }
    }
    return $map
}

function Get-CTestNames([string]$dir, [string]$cfg) {
    $names = @()
    $txt = (& ctest --test-dir (Join-Path $repoRoot $dir) -C $cfg -N 2>&1 | Out-String)
    foreach ($line in ($txt -split "`n")) {
        if ($line -match 'Test\s*#\d+:\s*(.+?)\s*$') { $names += $Matches[1] }
    }
    return $names
}

$projects = @{}
$membership = @()
foreach ($d in $Dirs) {
    $full = Join-Path $repoRoot $d
    if (-not (Test-Path $full)) { Write-Host "FAIL: 构建目录不存在 $d"; exit 2 }
    if ($Configure) {
        & cmake -S $repoRoot -B $full *> (Join-Path $logRoot ("configure-{0}.log" -f $d))
        if ($LASTEXITCODE -ne 0) { Write-Host "FAIL: 配置失败 $d"; exit 2 }
    }
    $projects[$d] = Get-SolutionProjects $d
    $snd = @($projects[$d].Keys | Where-Object { $_ -match '(?i)sndfile' })
    $cma = @($projects[$d].Keys | Where-Object { $_ -match '(?i)^CMAudio' })
    $membership += [ordered]@{
        dir              = $d
        project_count    = $projects[$d].Count
        sndfile_projects = $snd
        cmaudio_projects = $cma
    }
    Write-Host ("{0,-14} projects={1} sndfile={2} cmaudio={3}" -f $d, $projects[$d].Count, $snd.Count, $cma.Count)
}

# 目标集：显式 ∪ 标签推导 ∪ 无条件并入
$wanted = @()
foreach ($t in $Targets) { $wanted += $t }
foreach ($t in $AlsoTargets) { $wanted += $t }
if ($FromLabel -ne "") {
    foreach ($d in $Dirs) {
        $txt = (& ctest --test-dir (Join-Path $repoRoot $d) -C $Configs[0] -L $FromLabel -N 2>&1 | Out-String)
        foreach ($line in ($txt -split "`n")) {
            if ($line -match 'Test\s*#\d+:\s*(.+?)\s*$') { $wanted += $Matches[1] }
        }
    }
}
$wanted = @($wanted | Select-Object -Unique | Sort-Object)
if ($wanted.Count -eq 0) { Write-Host "FAIL: 目标集为空（给 -Targets / -FromLabel / -AlsoTargets）"; exit 2 }
Write-Host "WANTED=$($wanted.Count)"

$entries = @()
$absent = @()
$testEntries = @()
$failures = @()

foreach ($d in $Dirs) {
    foreach ($cfg in $Configs) {
        $ctestNames = if ($RunTests) { Get-CTestNames $d $cfg } else { @() }
        foreach ($t in $wanted) {
            if (-not $projects[$d].ContainsKey($t)) {
                $absent += [ordered]@{ dir = $d; config = $cfg; target = $t }
                continue
            }
            if ($ListOnly) {
                Write-Host ("PRESENT {0,-14} {1,-7} {2}" -f $d, $cfg, $t)
                continue
            }
            $blog = Join-Path $logRoot ("build-{0}-{1}-{2}.log" -f $d, $cfg, $t)
            $cmd = "cmake --build $d --config $cfg --target $t -- /nologo /v:m /m:1 /p:BuildInParallel=false"
            $sw = [Diagnostics.Stopwatch]::StartNew()
            $stamp = (Get-Date).ToString("yyyy-MM-ddTHH:mm:ss")
            & cmake --build $d --config $cfg --target $t -- /nologo /v:m /m:1 /p:BuildInParallel=false *> $blog
            $code = $LASTEXITCODE
            $sw.Stop()
            $entries += [ordered]@{
                dir         = $d
                config      = $cfg
                target      = $t
                command     = $cmd
                exit_code   = $code
                seconds     = [math]::Round($sw.Elapsed.TotalSeconds, 1)
                log         = $blog
                verified_at = $stamp
            }
            Write-Host ("BUILD {0,-14} {1,-7} {2,-38} {3,6:N1}s exit={4}" -f $d, $cfg, $t, $sw.Elapsed.TotalSeconds, $code)
            if ($code -ne 0) { $failures += "build:$d/$cfg/$t"; continue }

            if ($RunTests -and ($ctestNames -contains $t)) {
                $tlog = Join-Path $logRoot ("test-{0}-{1}-{2}.log" -f $d, $cfg, $t)
                $tcmd = "ctest --test-dir $d -C $cfg -R ^$t`$ --timeout $Timeout --output-on-failure"
                $tsw = [Diagnostics.Stopwatch]::StartNew()
                & ctest --test-dir $d -C $cfg -R "^$t`$" --timeout $Timeout --output-on-failure *> $tlog
                $tcode = $LASTEXITCODE
                $tsw.Stop()
                $ttxt = (Get-Content $tlog -Raw)
                $ok = ($tcode -eq 0) -and ($ttxt -match '100% tests passed')
                $testEntries += [ordered]@{
                    dir       = $d
                    config    = $cfg
                    name      = $t
                    command   = $tcmd
                    exit_code = $tcode
                    passed    = $ok
                    seconds   = [math]::Round($tsw.Elapsed.TotalSeconds, 1)
                    log       = $tlog
                }
                Write-Host ("TEST  {0,-14} {1,-7} {2,-38} {3,6:N1}s exit={4} passed={5}" -f $d, $cfg, $t, $tsw.Elapsed.TotalSeconds, $tcode, $ok)
                if (-not $ok) { $failures += "test:$d/$cfg/$t" }
            }
        }
    }
}

$built = @($entries | Where-Object { $_.exit_code -eq 0 }).Count
$tested = @($testEntries | Where-Object { $_.passed }).Count
$result = [ordered]@{
    schema              = "ulre.build-matrix/1"
    generated_at        = (Get-Date).ToString("yyyy-MM-ddTHH:mm:ss")
    repo_root           = $repoRoot
    dirs                = $Dirs
    configs             = $Configs
    from_label          = $FromLabel
    wanted              = $wanted
    solution_membership = $membership
    builds              = $entries
    tests               = $testEntries
    absent              = $absent
    summary             = [ordered]@{
        wanted        = $wanted.Count
        build_total   = $entries.Count
        build_passed  = $built
        build_failed  = $entries.Count - $built
        test_total    = $testEntries.Count
        test_passed   = $tested
        test_failed   = $testEntries.Count - $tested
        absent_total  = $absent.Count
        failure_count = $failures.Count
    }
    failures            = $failures
}
$result | ConvertTo-Json -Depth 8 | Set-Content -Path $outPath -Encoding UTF8
Write-Host ("SUMMARY builds={0}/{1} tests={2}/{3} absent={4} failures={5}" -f `
        $built, $entries.Count, $tested, $testEntries.Count, $absent.Count, $failures.Count)
foreach ($f in $failures) { Write-Host "  FAIL $f" }
Write-Host "OUT=$outPath"
if ($failures.Count -gt 0) { exit 1 }
if (-not $ListOnly -and $entries.Count -eq 0) { Write-Host "FAIL: 没有任何构建条目"; exit 1 }
exit 0