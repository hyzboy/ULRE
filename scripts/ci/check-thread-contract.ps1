<#
.SYNOPSIS
    Buffer / 线程契约的分层验证入口（快速契约 → 受影响集成 → 可选诊断）。

.DESCRIPTION
    分三层，逐层报告 PASS / FAIL / SKIPPED / UNSUPPORTED，绝不把「未运行」当通过：

      1. FAST      设备无关契约：ctest -L fast（UseEvidenceCore + HolderRights），秒级。
      2. INTEGRATION 受影响的行为套件：C03 证据、准入、生命周期修复。
        只有显式 -WithIntegration 才运行；未运行时报告 SKIPPED。
      3. DIAGNOSTIC 动态诊断（TSan/ASan）：本机 MSVC 工具链不可用，
         报告 UNSUPPORTED 并说明原因；不静默跳过。

    退出码：0 = 选中的层全部 PASS（未选中的层不算失败）；1 = 任一层 FAIL。

.PARAMETER BuildDir
    构建目录，缺省 `build`。

.PARAMETER Config
    构建配置，缺省 `Debug`。

.PARAMETER WithIntegration
    额外构建并运行受影响的集成套件。

.EXAMPLE
    pwsh scripts/ci/check-thread-contract.ps1

.EXAMPLE
    pwsh scripts/ci/check-thread-contract.ps1 -WithIntegration
#>
param(
    [string]$RepoRoot = ".",
    [string]$BuildDir = "build",
    [string]$Config   = "Debug",
    [string]$FastLabel = "fast",
    [switch]$WithIntegration
)

$ErrorActionPreference = "Stop"

# 原生命令的 stderr 是诊断信息，不是 PowerShell 异常；否则构建失败会被
# NativeCommandError 提前打断，丢失我们想保留的日志。
$PSNativeCommandUseErrorActionPreference = $false

$repo  = (Resolve-Path -LiteralPath $RepoRoot).Path
$build = Join-Path $repo $BuildDir

if (-not (Test-Path -LiteralPath (Join-Path $build "CMakeCache.txt"))) {
    Write-Error "[ThreadContract] 找不到构建目录：$build（先配置 CMake）"
}

$failed = $false
$results = @()

function Add-Result([string]$Layer, [string]$Status, [string]$Detail) {
    $script:results += [pscustomobject]@{ Layer = $Layer; Status = $Status; Detail = $Detail }
}

# 构建失败必须保留诊断：全量 Out-Null 会让"为什么失败"永久丢失。
function Invoke-TargetBuild([string]$Target) {
    $script:lastBuildLog = $null

    $output = & cmake --build $build --config $Config --target $Target -- /m:1 2>&1
    $code   = $LASTEXITCODE

    if ($code -ne 0) {
        $script:lastBuildLog = @($output)
    }

    return $code
}

# 每次运行使用唯一日志，避免并行/连续运行的半截日志互相覆盖。
function New-RunLogPath([string]$Suffix) {
    $name = "ulre-thread-contract-$Suffix-{0}.log" -f [guid]::NewGuid().ToString("N")
    return Join-Path ([System.IO.Path]::GetTempPath()) $name
}

function Show-Diagnostics([string]$Path, [string]$Layer, [string]$Detail) {
    Add-Result $Layer "FAIL" "$Detail（日志：$Path）"

    if (Test-Path -LiteralPath $Path) {
        Get-Content -LiteralPath $Path -Tail 40 | ForEach-Object { Write-Host "    $_" }
    }
}

# ── 1. FAST：设备无关契约 ─────────────────────────────────────────────────────
$fastTargets = @(
    "TestUseEvidenceCore",
    "TestResourceHolderRights",
    "TestThreadTeardown",
    "TestTextTeardown",
    "TestRetirementCredentialClock",
    "TestProductionTokenContract",
    "TestProductionRetireWiring",
    "TestRetirementReservation",
    "TestRetirementQueueSource",
    "TestBufferHandleLifecycle",
    "TestBufferLifecycleRepair",
    "TestBufferC03Evidence",
    "TestBufferLifecycleAdmission",
    "TestBufferCloseGate",
    "TestLifecycleOrderInvariants",
    "TestDeferredRetirementQueue"
)

foreach ($t in $fastTargets) {
    if ((Invoke-TargetBuild $t) -ne 0) {
        Add-Result "FAST" "FAIL" "构建失败：$t"

        if ($script:lastBuildLog) {
            $script:lastBuildLog | Select-Object -Last 40 | ForEach-Object { Write-Host "    $_" }
        }

        $failed = $true
    }
}

if (-not $failed) {
    # 未匹配到任何测试必须报错：否则「零测试」会被 CTest 当成成功。
    $fastLog = New-RunLogPath "fast"
    $fastOut = & ctest --test-dir $build -C $Config -L $FastLabel --no-tests=error --output-on-failure 2>&1
    $fastCode = $LASTEXITCODE

    $fastOut | Set-Content -LiteralPath $fastLog -Encoding utf8

    if ($fastCode -ne 0) {
        Show-Diagnostics $fastLog "FAST" "ctest -L $FastLabel 未通过"
        $failed = $true
    }
    else {
        Add-Result "FAST" "PASS" "ctest -L $FastLabel"
    }
}

# ── 2. INTEGRATION：受影响的行为套件 ─────────────────────────────────────────
if ($WithIntegration) {
    $integration = @(
        "TestBufferC03Evidence",
        "TestBufferLifecycleAdmission",
        "TestBufferLifecycleRepair",
        "TestBufferHandleLifecycle"
    )

    foreach ($t in $integration) {
        if ((Invoke-TargetBuild $t) -ne 0) {
            Add-Result "INTEGRATION" "FAIL" "构建失败：$t"

            if ($script:lastBuildLog) {
                $script:lastBuildLog | Select-Object -Last 40 | ForEach-Object { Write-Host "    $_" }
            }

            $failed = $true
            continue
        }

        # 通过 CTest 运行而不是拼 `out/Windows_64_<Config>`：后者把脚本
        # 绑死在某个生成器/配置的目录布局上。
        $log = New-RunLogPath $t
        $out = & ctest --test-dir $build -C $Config -R "^$t$" --no-tests=error --output-on-failure 2>&1
        $code = $LASTEXITCODE

        $out | Set-Content -LiteralPath $log -Encoding utf8

        if ($code -ne 0) {
            Show-Diagnostics $log "INTEGRATION" $t
            $failed = $true
        }
        else {
            Add-Result "INTEGRATION" "PASS" $t
        }
    }
}
else {
    Add-Result "INTEGRATION" "SKIPPED" "未指定 -WithIntegration"
}

# ── 3. DIAGNOSTIC：动态诊断可用性 ────────────────────────────────────────────
$clangCl = Get-Command clang-cl -ErrorAction SilentlyContinue
$clang   = Get-Command clang   -ErrorAction SilentlyContinue

if ($null -eq $clangCl -and $null -eq $clang) {
    Add-Result "DIAGNOSTIC" "UNSUPPORTED" "无 clang/clang-cl：无 TSan；MSVC 仅提供 ASan(/fsanitize=address)，本仓库未配置"
}
else {
    Add-Result "DIAGNOSTIC" "UNSUPPORTED" "检测到 clang，但工程未配置 sanitizer 目标；需单独加 -fsanitize=thread 构建（与 ASan 不同，不能互相替代）"
}

# ── 汇总 ─────────────────────────────────────────────────────────────────────
foreach ($r in $results) {
    Write-Host ("[{0,-11}] {1,-11} {2}" -f $r.Layer, $r.Status, $r.Detail)
}

if ($failed) {
    Write-Host "[ThreadContract] 存在失败层"
    exit 1
}

Write-Host "[ThreadContract] 选中层全部通过"
exit 0
