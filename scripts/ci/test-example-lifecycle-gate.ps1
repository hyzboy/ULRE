<#
.SYNOPSIS
    示例生命周期门禁的负例自测：违规样例必须被拒，合法样例必须通过。

.DESCRIPTION
    在临时目录里构造最小 example 树，分别用 scan-example-lifecycle.ps1 与
    check-example-lifecycle.ps1 -RequireZero 验证：

    - 违规样例（delete 几何、SAFE_CLEAR(vdm)、new VertexDataManager、
      注册表 Clear、vkDestroy*）必须被判为命中 / 门禁失败；
    - 合法样例（借用池、AutoDelete 纯 CPU 对象、注释里的示例代码）必须 0 命中。

.PARAMETER KeepTemp
    保留临时目录便于排查。
#>
param(
    [switch]$KeepTemp
)

$ErrorActionPreference = "Stop"

$scanner = Join-Path $PSScriptRoot "scan-example-lifecycle.ps1"
$check = Join-Path $PSScriptRoot "check-example-lifecycle.ps1"
foreach ($f in @($scanner, $check)) {
    if (-not (Test-Path -LiteralPath $f)) {
        Write-Host "FAIL: 缺少脚本 $f" -ForegroundColor Red
        exit 1
    }
}

$root = Join-Path ([System.IO.Path]::GetTempPath()) ("example-lifecycle-selftest-" + [guid]::NewGuid().ToString('N'))
$exampleDir = Join-Path $root "example/Bad"
New-Item -ItemType Directory -Force -Path $exampleDir | Out-Null

$failed = 0
function Assert([bool]$condition, [string]$message) {
    if ($condition) {
        Write-Host "  OK   $message" -ForegroundColor Green
    }
    else {
        Write-Host "  FAIL $message" -ForegroundColor Red
        $script:failed++
    }
}

try {
    # ── 违规样例 ─────────────────────────────────────────────────────────────
    Set-Content -LiteralPath (Join-Path $exampleDir "CMakeLists.txt") -Encoding ASCII -Value @'
CreateProject(BadApp Bad.cpp)
'@

    Set-Content -LiteralPath (Join-Path $exampleDir "Bad.cpp") -Encoding ASCII -Value @'
#include <hgl/framework/WorkManager.h>

struct Geometry;

class BadApp : public hgl::WorkObject
{
    Geometry *geometry = nullptr;
    void *vdm = nullptr;

    ~BadApp()
    {
        delete geometry;
        SAFE_CLEAR(vdm)
        if (auto *registry = GetGeometryAssetRegistry())
            registry->Clear();
        vdm = new VertexDataManager(nullptr, {});
        vkDestroyBuffer(nullptr, 0, nullptr);
    }
};
'@

    $json = Join-Path $root "bad.json"
    & $scanner -Root $root -Json $json | Out-Null
    $scanExit = $LASTEXITCODE
    $scan = Get-Content -LiteralPath $json -Raw | ConvertFrom-Json
    $cats = @($scan.findings | ForEach-Object { $_.category } | Select-Object -Unique)

    Assert ($scanExit -eq 0) "违规样例的审计模式仍返回 0（审计不失败）"
    Assert (@($scan.findings).Count -ge 5) "违规样例被识别为多条命中"
    foreach ($expect in @('geometry_delete', 'scoped_clear_vertex_pool', 'registry_clear', 'new_vertex_pool', 'vk_destroy')) {
        Assert ($cats -contains $expect) "识别类别 $expect"
    }

    & $check -Root $root -RequireZero | Out-Null
    Assert ($LASTEXITCODE -ne 0) "check-example-lifecycle -RequireZero 拒绝违规样例"

    # ── 合法样例 ─────────────────────────────────────────────────────────────
    Set-Content -LiteralPath (Join-Path $exampleDir "Bad.cpp") -Encoding ASCII -Value @'
#include <hgl/framework/WorkManager.h>
#include <hgl/type/Smart.h>

class GoodApp : public hgl::WorkObject
{
    // 注释里的示例代码不应命中：delete geometry; SAFE_CLEAR(vdm) registry->Clear();
    hgl::AutoDelete<class CpuPolicy> policy_;

    ~GoodApp()
    {
        mesh_vdm = nullptr;   // 借用指针，只放弃引用
    }
};
'@

    $json2 = Join-Path $root "good.json"
    & $scanner -Root $root -Json $json2 | Out-Null
    $scan2 = Get-Content -LiteralPath $json2 -Raw | ConvertFrom-Json

    Assert ($LASTEXITCODE -eq 0) "合法样例审计返回 0"
    Assert (@($scan2.findings).Count -eq 0) "合法样例 0 命中（注释已剥离）"

    & $check -Root $root -RequireZero | Out-Null
    Assert ($LASTEXITCODE -eq 0) "check-example-lifecycle -RequireZero 接受合法样例"
}
finally {
    if (-not $KeepTemp) {
        Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
    }
    else {
        Write-Host "临时目录保留: $root"
    }
}

if ($failed -ne 0) {
    Write-Host ("FAIL: 门禁自测 {0} 项失败" -f $failed) -ForegroundColor Red
    exit 1
}

Write-Host "PASS: 门禁自测全部通过" -ForegroundColor Green
exit 0
