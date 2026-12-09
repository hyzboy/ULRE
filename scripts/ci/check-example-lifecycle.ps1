<#
.SYNOPSIS
    示例生命周期门禁：禁止业务层新增手动销毁 / 越权释放。

.DESCRIPTION
    复用 scan-example-lifecycle.ps1 的扫描结果，并按两种模式判定：

    - 默认（存量清零前）：与基线 JSON 比对，只要出现“基线里没有”的违规候选
      （按 文件+类别 计数）就失败；已有存量不阻塞提交。
    - -RequireZero：任何命中都失败（存量清零后的最终形态）。

    命中口径与人工判定规则见 doc/example-managed-lifecycle-inventory.md。

.PARAMETER Root
    仓库根目录。默认按脚本位置上溯两级。

.PARAMETER Baseline
    基线 JSON 路径。默认 scripts/ci/evidence/rh12-example-lifecycle-baseline.json。

.PARAMETER RequireZero
    零容忍模式。

.EXAMPLE
    ./scripts/ci/check-example-lifecycle.ps1
    ./scripts/ci/check-example-lifecycle.ps1 -RequireZero
#>
param(
    [string]$Root = "",
    [string]$Baseline = "",
    [switch]$RequireZero
)

$ErrorActionPreference = "Stop"

if ([string]::IsNullOrWhiteSpace($Root)) {
    $Root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
}
$Root = (Resolve-Path -LiteralPath $Root).Path

if ([string]::IsNullOrWhiteSpace($Baseline)) {
    $Baseline = Join-Path $Root "scripts/ci/evidence/rh12-example-lifecycle-baseline.json"
}

$scanner = Join-Path $PSScriptRoot "scan-example-lifecycle.ps1"
if (-not (Test-Path -LiteralPath $scanner)) {
    Write-Host "FAIL: scanner not found: $scanner" -ForegroundColor Red
    exit 1
}

$tmpJson = Join-Path ([System.IO.Path]::GetTempPath()) ("example-lifecycle-" + [guid]::NewGuid().ToString('N') + ".json")

try {
    & $scanner -Root $Root -Json $tmpJson | Out-Null
    if ($LASTEXITCODE -ne 0) {
        Write-Host "FAIL: scanner execution failed" -ForegroundColor Red
        exit 1
    }

    $current = Get-Content -LiteralPath $tmpJson -Raw -Encoding UTF8 | ConvertFrom-Json
    $findings = @($current.findings)
    if ($findings.Count -eq 0) {
        if ($findings -isnot [array]) { $findings = @() }
    }

    Write-Host ("当前命中: {0} 条 / {1} 个文件" -f @($findings).Count, $current.summary.hit_files)

    if (@($findings).Count -eq 0) {
        Write-Host "PASS: 示例树没有生命周期违规候选" -ForegroundColor Green
        exit 0
    }

    if ($RequireZero) {
        foreach ($f in @($findings)) {
            Write-Host ("  {0}:{1} [{2}] {3}" -f $f.file, $f.line, $f.category, $f.snippet)
        }
        Write-Host "FAIL: 零容忍模式下存在违规候选" -ForegroundColor Red
        exit 1
    }

    # 存量模式：逐 文件+类别 比较计数，超出基线即为新增。
    if (-not (Test-Path -LiteralPath $Baseline)) {
        Write-Host "FAIL: 未找到基线 $Baseline；存量清零前必须提供基线" -ForegroundColor Red
        exit 1
    }

    $base = Get-Content -LiteralPath $Baseline -Raw -Encoding UTF8 | ConvertFrom-Json
    $baseCount = @{}
    foreach ($b in @($base.findings)) {
        $key = "$($b.file)|$($b.category)"
        if ($baseCount.ContainsKey($key)) { $baseCount[$key]++ } else { $baseCount[$key] = 1 }
    }

    $curCount = @{}
    foreach ($c in @($findings)) {
        $key = "$($c.file)|$($c.category)"
        if ($curCount.ContainsKey($key)) { $curCount[$key]++ } else { $curCount[$key] = 1 }
    }

    $added = New-Object System.Collections.Generic.List[string]
    foreach ($key in $curCount.Keys) {
        $allowed = if ($baseCount.ContainsKey($key)) { $baseCount[$key] } else { 0 }
        if ($curCount[$key] -gt $allowed) {
            $added.Add(("{0} 新增 {1} 处（基线 {2}）" -f $key, ($curCount[$key] - $allowed), $allowed))
        }
    }

    if ($added.Count -gt 0) {
        foreach ($a in $added) { Write-Host "  $a" }
        Write-Host "FAIL: 出现基线之外的新增违规候选" -ForegroundColor Red
        exit 1
    }

    Write-Host "PASS: 未超出基线存量（存量清零后请改用 -RequireZero）" -ForegroundColor Green
    exit 0
}
finally {
    if (Test-Path -LiteralPath $tmpJson) {
        Remove-Item -LiteralPath $tmpJson -Force -ErrorAction SilentlyContinue
    }
}
