# test-evidence-matrix-args.ps1 —— rh11-gpu-evidence-harness：并行取证子进程参数引用的回归
#
# 缺口（§80.2 / §85）：run-evidence-matrix.ps1 用 `$argList += @("-Device", $Device)`
# 交给 Start-Process -ArgumentList，数组只做空格拼接，含空格的设备名到子进程会被
# 拆成多个参数，报「A positional parameter cannot be found that accepts argument 'Radeon'」。
#
# 本测试不重写引用规则，而是驱动被修脚本自己的 `-DumpArgLine` 出口，检查真正会传给
# 子进程的那一行：含空格的值必须被双引号包裹且只出现一次；不含空格的值不得被加引号。

$ErrorActionPreference = "Stop"

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$matrix    = Join-Path $scriptDir "run-evidence-matrix.ps1"

$passed = 0
$failed = 0

function Check([bool]$ok, [string]$what) {
    if ($ok) {
        $script:passed++
        Write-Host "  PASS  $what" -ForegroundColor Green
    } else {
        $script:failed++
        Write-Host "  FAIL  $what" -ForegroundColor Red
    }
}

function Get-ArgLine([string]$device) {
    $out = & pwsh -NoProfile -File $matrix -Task rh-argline-probe -Dirs "build,build-bridge" `
                   -Device $device -Targets "T1" -Tests "T1" -Parallel -DumpArgLine 2>&1
    if ($LASTEXITCODE -ne 0) { return $null }
    $line = @($out | Where-Object { $_ -like "ARGV-LINE:*" }) | Select-Object -First 1
    if (-not $line) { return $null }
    return ($line -replace '^ARGV-LINE:\s*', '')
}

# ── A1 设备名含空格：必须整体加引号，且不得被拆成多个裸词 ────────────────────
$line = Get-ArgLine "AMD Radeon RX 6700 XT"
Check ($null -ne $line) "A1 含空格的设备名能产出命令行"
Check ($line -match '-Device\s+"AMD Radeon RX 6700 XT"') "A1 含空格的设备名被双引号整体包裹"
Check ($line -notmatch '-Device\s+AMD\s') "A1 设备名不得以裸词开头（原缺陷形态）"
Check (@([regex]::Matches($line, 'AMD Radeon RX 6700 XT')).Count -eq 1) "A1 设备名只出现一次"

# ── A2 无空格的值不得被加引号（避免过度引用把 -R 正则等引成字面量） ──────────
Check ($line -match '-Task\s+rh-argline-probe') "A2 普通值不加引号"
Check ($line -notmatch '"rh-argline-probe"') "A2 普通值不被引号包裹"

# ── A3 其余参数仍在（引用改造不得漏参） ──────────────────────────────────────
foreach ($p in @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', '-Commit', '-Dirs', '-Out', '-Targets', '-Tests', '-Timeout')) {
    Check ($line -match ([regex]::Escape($p) + '(\s|$)')) "A3 参数 '$p' 仍在命令行中"
}

# ── A4 无空格设备名（对照）：不引入引号 ─────────────────────────────────────
$plain = Get-ArgLine "AMD_Radeon_RX_6700_XT"
Check ($plain -match '-Device\s+AMD_Radeon_RX_6700_XT(\s|$)') "A4 无空格设备名保持裸值"
Check ($plain -notmatch '"AMD_Radeon_RX_6700_XT"') "A4 无空格设备名不被加引号"

Write-Host ""
if ($failed -eq 0) {
    Write-Host "test-evidence-matrix-args 全部通过：$passed 项断言" -ForegroundColor Green
    exit 0
}

Write-Host "test-evidence-matrix-args 失败 $failed 项（通过 $passed 项）" -ForegroundColor Red
exit 1
