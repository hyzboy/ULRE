<#
.SYNOPSIS
    示例生命周期门禁的负例自测：违规样例必须被拒，合法样例必须通过。

.DESCRIPTION
    在临时目录里构造最小 example 树，分别用 scan-example-lifecycle.ps1 与
    check-example-lifecycle.ps1（零容忍）验证：

    - 违规样例（delete 几何、SAFE_CLEAR(pool)、new GeometryBufferPool、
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
ulre_example_project(BadApp
    SOURCES Bad.cpp
    LIBS ULRE.Work)
'@

    $legacyDir = Join-Path $root "example/Legacy"
    New-Item -ItemType Directory -Force -Path $legacyDir | Out-Null
    Set-Content -LiteralPath (Join-Path $legacyDir "CMakeLists.txt") -Encoding ASCII -Value @'
CreateProject(LegacyApp Legacy.cpp)
'@
    Set-Content -LiteralPath (Join-Path $legacyDir "Legacy.cpp") -Encoding ASCII -Value @'
int LegacyEntry() { return 0; }
'@

    Set-Content -LiteralPath (Join-Path $exampleDir "Bad.cpp") -Encoding ASCII -Value @'
#include <hgl/framework/WorkManager.h>
#include <hgl/scene/geo/detail/GeometryFactoryInternal.h>
#include <hgl/vk/buffer/detail/BufferLifecycleAccess.h>

struct Geometry;

class BadApp : public hgl::WorkObject
{
    Geometry *geometry = nullptr;
    void *pool = nullptr;

    ~BadApp()
    {
        delete geometry;
        SAFE_CLEAR(pool)
        if (auto *registry = GetGeometryAssetRegistry())
            registry->Clear();
        pool = new GeometryBufferPool(nullptr, {});
        vkDestroyBuffer(nullptr, 0, nullptr);
        GeometryFactory::Destroy(geometry);
        GeometryFactory::DestroyRef(geometry);
        GetGeometryAssetRegistry()->RegisterOwnedAsset(nullptr);
        GetGeometryAssetRegistry()->ClearForTests();
        hgl::graph::GeometryAssetRegistryTestAccess::RegisterOwned(registry, nullptr);
        AutoDelete<Geometry> leaked;
        AutoDelete<DeviceBuffer> leaked_buffer;
        BufferAutoDelete<DeviceBuffer> internal_buffer;
        graph::TileFont *bad_tile_font = new graph::TileFont(nullptr, nullptr);
        FontSourceLease bad_lease(new graph::FontSource(0));
#include <hgl/scene/geo/detail/GeometryDataLifecycleAccess.h>
#include <hgl/scene/module/detail/TextureLifecycleAccess.h>
        std::exit(3);
    }
};
'@

    $json = Join-Path $root "bad.json"
    & $scanner -Root $root -Json $json | Out-Null
    $scanExit = $LASTEXITCODE
    $scan = Get-Content -LiteralPath $json -Raw | ConvertFrom-Json
    $cats = @($scan.findings | ForEach-Object { $_.category } | Select-Object -Unique)

    Assert ($scanExit -eq 0) "违规样例的审计模式仍返回 0（审计不失败）"
    $targetNames = @($scan.targets | ForEach-Object { $_.target })
    Assert ($scan.summary.build_targets -ge 2) "现行 ulre_example_project 与旧 CreateProject 都计入权威构建目标"
    Assert ($targetNames -contains 'BadApp' -and $targetNames -contains 'LegacyApp') "构建目标清单包含新旧宏声明"
    $badTarget = @($scan.targets | Where-Object { $_.target -eq 'BadApp' } | Select-Object -First 1)
    Assert ($badTarget.Count -eq 1 -and @($badTarget[0].sources) -contains 'Bad/Bad.cpp') "ulre_example_project 的 SOURCES 段被解析为目标源文件"
    Assert (@($scan.findings).Count -ge 5) "违规样例被识别为多条命中"
    foreach ($expect in @('geometry_delete', 'scoped_clear_vertex_pool', 'registry_clear', 'new_vertex_pool', 'vk_destroy',
            'test_backdoor', 'geometry_factory_bypass', 'internal_header_include', 'buffer_internal_header_include',
            'buffer_internal_raii', 'owned_asset_registration', 'managed_raii_wrapper',
            'geometry_data_internal_header_include', 'texture_internal_header_include',
            'font_owned_lifecycle',
            'tagged_test_accessor')) {
        Assert ($cats -contains $expect) "识别类别 $expect"
    }

    & $check -Root $root | Out-Null
    Assert ($LASTEXITCODE -ne 0) "check-example-lifecycle 零容忍拒绝违规样例"

    # ── 合法样例 ─────────────────────────────────────────────────────────────
    Set-Content -LiteralPath (Join-Path $exampleDir "Bad.cpp") -Encoding ASCII -Value @'
#include <hgl/framework/WorkManager.h>
#include <hgl/type/Smart.h>

class GoodApp : public hgl::WorkObject
{
    // 注释里的示例代码不应命中：delete geometry; SAFE_CLEAR(pool) registry->Clear();
    hgl::AutoDelete<class CpuPolicy> policy_;

    ~GoodApp()
    {
        mesh_pool = nullptr;   // 借用指针，只放弃引用
    }
};
'@

    $json2 = Join-Path $root "good.json"
    & $scanner -Root $root -Json $json2 | Out-Null
    $scan2 = Get-Content -LiteralPath $json2 -Raw | ConvertFrom-Json

    Assert ($LASTEXITCODE -eq 0) "合法样例审计返回 0"
    Assert (@($scan2.findings).Count -eq 0) "合法样例 0 命中（注释已剥离）"

    & $check -Root $root | Out-Null
    Assert ($LASTEXITCODE -eq 0) "check-example-lifecycle 零容忍接受合法样例"

    # ── 运行期工具范围（CI-1：ULRE::Engine）────────────────────────────────
    $toolRoot = Join-Path $root "src/Tools"
    $engineTool = Join-Path $toolRoot "GoodTool"
    New-Item -ItemType Directory -Force -Path $engineTool | Out-Null
    Set-Content -LiteralPath (Join-Path $engineTool "CMakeLists.txt") -Encoding ASCII -Value @'
add_executable(GoodTool GoodTool.cpp)
target_link_libraries(GoodTool PRIVATE ULRE::Engine)
'@
    Set-Content -LiteralPath (Join-Path $engineTool "GoodTool.cpp") -Encoding ASCII -Value @'
void QuitBadly() { std::exit(2); }
'@

    $toolJson = Join-Path $root "tool.json"
    & $scanner -Root $root -Json $toolJson | Out-Null
    $toolScan = Get-Content -LiteralPath $toolJson -Raw | ConvertFrom-Json
    $toolFiles = @($toolScan.findings | Where-Object { $_.scope -ne 'example' } | Select-Object -ExpandProperty file -Unique)

    Assert (@($toolScan.summary.runtime_tools) -contains 'GoodTool') "识别链接 ULRE::Engine 的运行期工具"
    Assert (@($toolFiles | Where-Object { $_ -match 'src/Tools/GoodTool/' }).Count -ge 1) "运行期工具的退出路径被扫描"

    & $check -Root $root | Out-Null
    Assert ($LASTEXITCODE -ne 0) "运行期工具的违规退出被零容忍拒绝"

    # 排除项：TexConv（项目规范允许的独立 STL 子树）与不链接 Engine 的生成器
    Remove-Item -LiteralPath $engineTool -Recurse -Force
    foreach ($excluded in @('TexConv', 'Builder')) {
        $dir = Join-Path $toolRoot $excluded
        New-Item -ItemType Directory -Force -Path $dir | Out-Null
        $link = if ($excluded -eq 'TexConv') { 'target_link_libraries(TexConv PRIVATE ULRE::Engine)' } else { 'add_executable(Builder Builder.cpp)' }
        Set-Content -LiteralPath (Join-Path $dir "CMakeLists.txt") -Encoding ASCII -Value @"
add_executable($excluded $excluded.cpp)
$link
"@
        Set-Content -LiteralPath (Join-Path $dir "$excluded.cpp") -Encoding ASCII -Value @'
void Bad() { delete (void *)1; std::exit(4); }
'@
    }

    $excludeJson = Join-Path $root "excluded.json"
    & $scanner -Root $root -Json $excludeJson | Out-Null
    $excludeScan = Get-Content -LiteralPath $excludeJson -Raw | ConvertFrom-Json
    Assert (@($excludeScan.findings).Count -eq 0) "TexConv 与不链接 Engine 的生成器不进入扫描"

    & $check -Root $root | Out-Null
    Assert ($LASTEXITCODE -eq 0) "排除项下零容忍通过"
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
