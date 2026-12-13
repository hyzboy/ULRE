<#
.SYNOPSIS
    示例生命周期门禁：禁止业务层手动销毁托管资源、越权释放、或直接终结进程。

.DESCRIPTION
    复用 scan-example-lifecycle.ps1 的扫描结果，**零容忍**判定：任何命中都失败。

    这里不再有「基线存量模式」。基线是一份「允许缺陷继续存在」的清单：它会随
    代码漂移（重命名、挪行、新增一个合法写法）而悄悄失效，让人误以为门禁仍在守。
    存量已清零（`0 条 / 0 个文件`）之后，唯一诚实的门禁就是零命中。

    命中口径与人工判定规则见 doc/example-managed-lifecycle-inventory.md。

.PARAMETER Root
    仓库根目录。默认按脚本位置上溯两级。

.EXAMPLE
    ./scripts/ci/check-example-lifecycle.ps1
#>
param(
    [string]$Root = ""
)

$ErrorActionPreference = "Stop"

if ([string]::IsNullOrWhiteSpace($Root)) {
    $Root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
}
$Root = (Resolve-Path -LiteralPath $Root).Path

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
        Write-Host "PASS: 示例树没有生命周期违规（零容忍）" -ForegroundColor Green
        exit 0
    }

    foreach ($f in @($findings)) {
        Write-Host ("  {0}:{1} [{2}] {3}" -f $f.file, $f.line, $f.category, $f.snippet)
    }
    Write-Host "FAIL: 示例树存在生命周期违规（零容忍）" -ForegroundColor Red
    exit 1
}
finally {
    if (Test-Path -LiteralPath $tmpJson) {
        Remove-Item -LiteralPath $tmpJson -Force -ErrorAction SilentlyContinue
    }
}
