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

# ── 1. FAST：设备无关契约 ─────────────────────────────────────────────────────
$fastTargets = @("TestUseEvidenceCore", "TestResourceHolderRights", "TestThreadTeardown")

foreach ($t in $fastTargets) {
    & cmake --build $build --config $Config --target $t -- /m:1 | Out-Null
    if ($LASTEXITCODE -ne 0) {
        Add-Result "FAST" "FAIL" "构建失败：$t"
        $failed = $true
    }
}

if (-not $failed) {
    # 未匹配到任何测试必须报错：否则「零测试」会被 CTest 当成成功。
    $fastLog = Join-Path $env:TEMP "thread-contract-fast.log"

    & ctest --test-dir $build -C $Config -L $FastLabel --no-tests=error --output-on-failure 2>&1 |
        Tee-Object -FilePath $fastLog | Out-Null

    if ($LASTEXITCODE -ne 0) {
        Add-Result "FAST" "FAIL" "ctest -L $FastLabel 未通过（详见 $fastLog）"
        Get-Content -LiteralPath $fastLog -Tail 20 | ForEach-Object { Write-Host "    $_" }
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
        & cmake --build $build --config $Config --target $t -- /m:1 | Out-Null
        if ($LASTEXITCODE -ne 0) {
            Add-Result "INTEGRATION" "FAIL" "构建失败：$t"
            $failed = $true
            continue
        }

        $exe = Join-Path $build "out/Windows_64_$Config/$t.exe"
        if (-not (Test-Path -LiteralPath $exe)) {
            Add-Result "INTEGRATION" "FAIL" "找不到可执行文件：$exe"
            $failed = $true
            continue
        }

        # 源码契约用例按仓库根为工作目录读取文件。
        Push-Location $repo
        try {
            & $exe | Out-Null
            if ($LASTEXITCODE -ne 0) {
                Add-Result "INTEGRATION" "FAIL" $t
                $failed = $true
            }
            else {
                Add-Result "INTEGRATION" "PASS" $t
            }
        }
        finally {
            Pop-Location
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
