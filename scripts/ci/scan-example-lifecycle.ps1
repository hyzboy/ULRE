<#
.SYNOPSIS
    审计 example 子树中的手动销毁与越权释放模式。

.DESCRIPTION
    扫描 example/**/*.cpp,*.h，按类别记录「业务层自己销毁托管资源」的候选点，
    并从 example/**/CMakeLists.txt 的 CreateProject() 解析权威构建目标清单。

    同时扫描 src/Tools 下**链接 ULRE::Engine** 的运行期工具宿主（与 example 同形态），
    例如 EnvSunPicker；构建期生成器与 TexConv（项目规范允许的独立 STL 子树）不扫描。

    默认只审计：输出摘要，可选写 JSON / Markdown，不影响退出码。
    -FailOnViolation 时，任何命中即返回 1（阶段 D 的零容忍模式）。

    命中不等于缺陷：注释内说明、借用归还（FontSourceLease / 租约 reset）、
    纯 CPU 对象的 AutoDelete 都可能是合法写法，须按
    doc/example-managed-lifecycle-inventory.md 的人工判定口径复核。

.PARAMETER Root
    仓库根目录。默认按脚本位置上溯两级。

.PARAMETER Json
    JSON 输出路径；为空则跳过。

.PARAMETER Markdown
    Markdown 清单输出路径；为空则跳过。

.PARAMETER FailOnViolation
    出现任何命中时返回非零退出码。

.EXAMPLE
    ./scripts/ci/scan-example-lifecycle.ps1 -Json out.json -FailOnViolation
#>
param(
    [string]$Root = "",
    [string]$Json = "",
    [string]$Markdown = "",
    [switch]$FailOnViolation
)

$ErrorActionPreference = "Stop"

if ([string]::IsNullOrWhiteSpace($Root)) {
    $Root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
}
$Root = (Resolve-Path -LiteralPath $Root).Path
$exampleRoot = Join-Path $Root "example"
if (-not (Test-Path -LiteralPath $exampleRoot)) {
    throw "example tree not found: $exampleRoot"
}

# ── 运行期工具范围（CI-1）────────────────────────────────────────────────────
# `src/Tools` 同时包含构建期生成器（GLTFConvert / ShaderTooling / TexConv …）与
# 运行期宿主工具（EnvSunPicker）。生成器不创建 Vulkan/ECS 资源，对它们套用
# 「业务层不得销毁托管资源」只会产生噪声。
#
# 判定口径：CMakeLists 里 `target_link_libraries(... ULRE::Engine)` ⇒ 该工具是
# 运行期宿主（与 example 同形态），必须纳入扫描。`TexConv` 是项目规范允许的
# 独立 STL 子树，显式排除；`src/Tools` 自身的 CMakeLists 只做 add_subdirectory，
# 不作为扫描根。
$toolsRoot = Join-Path $Root "src/Tools"
$runtimeToolDirs = New-Object System.Collections.Generic.List[string]
if (Test-Path -LiteralPath $toolsRoot) {
    Get-ChildItem -LiteralPath $toolsRoot -Recurse -Filter CMakeLists.txt -File | Sort-Object FullName | ForEach-Object {
        $dirRel = ($_.FullName.Substring($Root.Length).TrimStart('\', '/') -replace '\\', '/')
        if ($dirRel -eq 'src/Tools/CMakeLists.txt') { return }
        if ($dirRel -match '^src/Tools/TexConv(/|$)') { return }
        if (-not (Select-String -LiteralPath $_.FullName -Pattern 'ULRE::Engine' -Quiet)) { return }
        $runtimeToolDirs.Add((Split-Path -Parent $_.FullName))
    }
}
$runtimeToolDirs = @($runtimeToolDirs | Select-Object -Unique)

# ── 迁移批次（与 doc/example-managed-lifecycle-inventory.md 保持一致）──────────
$script:BatchMap = @{
    'Environment/BasicLitSunDirection.cpp'          = 'C1'
    'Environment/IBLEnvironment.cpp'                = 'C1'
    'Geometry/MixedBufferMeshes.cpp'                = 'C1'
    'Material/FullPrecisionLitMeshes.cpp'           = 'C1'
    'Material/PBRAdvanced.cpp'                      = 'C1'
    'Material/PBRMatrix.cpp'                        = 'C1'
    'Material/SingleSphereMaterialSwitch.cpp'       = 'C1'
    'Shadow/AlphaTestShadow.cpp'                    = 'C1'
    'Debug/RenderBoundBox.cpp'                      = 'C1'
    'Physics/PhysicsAppCommon.h'                    = 'C1'

    'Environment/AtmosphereSkyAmbient.cpp'          = 'C2'
    'Environment/SkyEnvironmentShowcase.cpp'        = 'C2'
    'Interaction/RayPicking.cpp'                    = 'C2'
    'Material/MaterialErrorFallback.cpp'            = 'C2'
    'Shadow/DualWorldShadows.cpp'                   = 'C2'
    'Instancing/GPUInstancedDataRows.cpp'           = 'C2'
    'Instancing/GPUInstancedMultiMesh.cpp'          = 'C2'

    'Geometry/LoadGeometry/LoadGeometry.cpp'        = 'C3'
    'Material/BasicLitMeshes.cpp'                   = 'C4'
    'Offscreen/RenderToTexture.cpp'                 = 'C5'
    'Offscreen/RenderToTextureColorDepth.cpp'       = 'C5'
    'Texture/TextureFormat.cpp'                     = 'C6'
    'Text/TextDrawMonoBitmap.cpp'                   = 'C6'
    'Geometry/LoadModel/LoadModel.cpp'              = 'C6'
    'ApiValidation/ComputeIndirectCount.cpp'        = 'C8'
    'ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp' = 'C7'
    'Geometry/_Obsolete/WallsFromPolyline.cpp'      = 'C7'
}

$script:MigratedMap = @{
    'Shadow/CascadeShadowMap.cpp'            = '已迁移（借用共享池，已验证）'
    'Material/PBRMeshTextureArrayGrid.cpp'   = '已迁移（借用共享池，无析构）'
}

# ── 检测类别 ─────────────────────────────────────────────────────────────────
$script:Categories = @(
    [pscustomobject]@{
        Id      = 'new_vertex_pool'
        Pattern = '\bnew\s+GeometryBufferPool\b'
        Note    = '示例自建顶点池；共享池应由 GeometryManager::CreateGeometryBufferPool 创建'
    }
    [pscustomobject]@{
        Id      = 'owned_vertex_pool_wrapper'
        Pattern = 'AutoDelete\s*<\s*GeometryBufferPool\s*>'
        Note    = '示例用 RAII 独占顶点池；自动析构不等于经过统一退休'
    }
    [pscustomobject]@{
        Id      = 'scoped_clear_vertex_pool'
        Pattern = 'SAFE_CLEAR\s*\(\s*\w*(?:vdm|pool)\w*\s*\)'
        Note    = '示例在析构中拆除顶点池'
    }
    [pscustomobject]@{
        Id      = 'registry_clear'
        Pattern = 'Clear\s*\(\s*\)'
        Note    = '需人工确认是否为共享注册表整表清空（仅当同行含 Registry 时计为命中）'
        RequireRegistry = $true
    }
    [pscustomobject]@{
        Id      = 'manager_teardown'
        Pattern = '(GetManager\s*<\s*GeometryManager\s*>\s*\(\s*\)|geometry_manager|geometry_manager_)\s*->\s*Release\s*\('
        Note    = '业务层调用管理器销毁入口；模块由 GraphModuleManager 统一释放'
    }
    [pscustomobject]@{
        Id      = 'geometry_add_of_registry_owned'
        Pattern = '->Add\s*\('
        Note    = '把 GetGeometry 返回的注册表持有几何又交给 GeometryManager::Add（双重所有权）'
        Special = 'geometry_add'
    }
    [pscustomobject]@{
        Id      = 'geometry_delete'
        Pattern = '\bdelete\s*(\[\s*\])?\s*(geometry|geo)\b'
        Note    = '直接销毁几何对象；所有权应归 GeometryAssetRegistry'
    }
    [pscustomobject]@{
        Id      = 'manual_delete'
        Pattern = '(?<![\w.>])delete\s*(\[\s*\])?\s*[A-Za-z_]'
        Note    = '手写 delete（含失败回滚路径）'
    }
    [pscustomobject]@{
        Id      = 'vk_destroy'
        Pattern = '\bvkDestroy\w*\s*\(|\bvkFree\w*\s*\('
        Note    = '直接销毁/释放 Vk 对象，绕过统一退休'
    }
    [pscustomobject]@{
        Id      = 'scoped_clear_offscreen'
        Pattern = 'SAFE_CLEAR\s*\(\s*offscreen\s*\)'
        Note    = '示例手动拆除离屏子世界；应走显式作用域关闭'
    }
    [pscustomobject]@{
        Id      = 'process_exit'
        Pattern = '(?<![\w.])(?:::|std::)?_?exit\s*\(|\bExitProcess\s*\(|\babort\s*\(|\bstd\s*::\s*terminate\s*\('
        Note    = '业务层直接终结进程：会跳过设备静默、资源退休与关闭报告；应改用 hgl::RequestAppExit(code) 并 return'
    }

    # ── CI-2：后门与旁路（批次一/二）────────────────────────────────────────
    [pscustomobject]@{
        Id      = 'test_backdoor'
        Pattern = '\b\w*ForTests\s*\('
        Note    = '公开测试后门（*ForTests / ClearForTests / Destroy*ForTests）；生产代码不得调用，测试走 friend 访问器'
    }
    [pscustomobject]@{
        Id      = 'geometry_factory_bypass'
        Pattern = 'GeometryFactory\s*::\s*(?:Destroy|DestroyRef)\s*\('
        Note    = '绕过 GeometryFactoryInternal 的直接物理销毁；业务层只能经资产注册表/退休流程释放'
    }
    [pscustomobject]@{
        Id      = 'internal_header_include'
        Pattern = '#\s*include\s*[<"]hgl/scene/geo/detail/GeometryFactoryInternal\.h'
        Note    = '业务层包含引擎内部头（GeometryFactoryInternal）；仅引擎内部模块可包含'
    }
    [pscustomobject]@{
        Id      = 'buffer_internal_header_include'
        Pattern = '#\s*include\s*[<"]hgl/vk/buffer/detail/BufferLifecycleAccess\.h'
        Note    = '业务层包含引擎内部头（BufferLifecycleAccess）；受管缓冲只能经 BufferManager 句柄释放'
    }
    [pscustomobject]@{
        Id      = 'buffer_internal_raii'
        Pattern = '\bBufferAutoDelete\s*<'
        Note    = '业务层使用引擎内部缓冲 RAII；受管缓冲必须走句柄退休'
    }
    [pscustomobject]@{
        Id      = 'geometry_data_internal_header_include'
        Pattern = '#\s*include\s*[<"]hgl/scene/geo/detail/GeometryDataLifecycleAccess\.h'
        Note    = '业务层包含引擎内部头（GeometryDataLifecycleAccess）；几何数据只能由 Geometry/工厂释放'
    }
    [pscustomobject]@{
        Id      = 'texture_internal_header_include'
        Pattern = '#\s*include\s*[<"]hgl/scene/module/detail/TextureLifecycleAccess\.h'
        Note    = '业务层包含引擎内部头（TextureLifecycleAccess）；纹理只能走句柄退休/份额归还/关闭仲裁'
    }
    [pscustomobject]@{
        Id      = 'font_owned_lifecycle'
        Pattern = '\bnew\s+(?:hgl\s*::\s*)?(?:graph\s*::\s*)?(?:FontSource|TileFont|MonoBitmapFontSource)\b|#\s*include\s*[<"]hgl/scene/font/(?:MonoBitmapFontSource|TileFont)\.h'
        Note    = '业务层自建字体聚合体/图集壳体/点阵数据源；统一走 FontSourceRegistry（RequestFontSource / AdoptMonoBitmapFont）'
    }
    [pscustomobject]@{
        Id      = 'owned_asset_registration'
        Pattern = '\bRegisterOwnedAsset\s*\('
        Note    = '外部强行塞入所有权；统一走 AdoptLoadedGeometry / AdoptRuntimeGeometry / GetOr*'
    }
    [pscustomobject]@{
        Id      = 'tagged_test_accessor'
        Pattern = '\b(?:GeometryAssetRegistryTestAccess|ModelAssetRegistryTestAccess|PrimitiveAssetRegistryTestAccess|EnvironmentAssetRegistryTestAccess|TextureManagerTestAccess|MaterialDataBlockRegistryTestAccess|BufferLifecycleTestAccess)\s*::'
        Note    = '业务层引用测试访问器（friend 后门）；生产代码只能经管理器/句柄入口'
    }
    [pscustomobject]@{
        Id      = 'managed_raii_wrapper'
        Pattern = '(?:std\s*::\s*unique_ptr|AutoDelete)\s*<\s*(?:hgl\s*::\s*)?(?:graph\s*::\s*)?(?:Geometry|GeometryAsset|Texture|GeometryBufferPool|BufferOwner|DeviceBuffer|IndexBuffer|VertexAttribBuffer|StagedBuffer|ReBarBuffer)\s*>'
        Note    = '用 RAII 包装受管资源：析构即物理销毁，绕过统一退休；仅覆盖已封口类型'
    }
)

# 注释剥离：把块注释替换成等量换行以保持行号，再逐行截断 // 之后的内容。
function Remove-SourceComments {
    param([string]$Text)

    $result = [regex]::Replace($Text, '(?s)/\*.*?\*/', {
            param($m)
            $count = ([regex]::Matches($m.Value, "`n")).Count
            return ("`n" * $count)
        })

    $lines = $result -split "`n"
    for ($i = 0; $i -lt $lines.Length; $i++) {
        $line = $lines[$i]
        $searchFrom = 0
        while ($true) {
            $idx = $line.IndexOf('//', $searchFrom)
            if ($idx -lt 0) { break }
            # 保留 http:// 之类协议串
            if ($idx -gt 0 -and $line[$idx - 1] -eq ':') {
                $searchFrom = $idx + 2
                continue
            }
            $line = $line.Substring(0, $idx)
            break
        }
        $lines[$i] = $line
    }
    return ($lines -join "`n")
}

function Get-RelativeExamplePath {
    param([string]$FullName)
    $rel = $FullName.Substring($exampleRoot.Length).TrimStart('\', '/')
    return ($rel -replace '\\', '/')
}

function Get-RelativeRepoPath {
    param([string]$FullName)
    $rel = $FullName.Substring($Root.Length).TrimStart('\', '/')
    return ($rel -replace '\\', '/')
}

# ── 1. 权威构建目标清单：ulre_example_project(...) / CreateProject(...) ──────
$targets = New-Object System.Collections.Generic.List[object]
Get-ChildItem -LiteralPath $exampleRoot -Recurse -Filter CMakeLists.txt -File | Sort-Object FullName | ForEach-Object {
    $cmake = $_
    $dirRel = Get-RelativeExamplePath (Split-Path -Parent $cmake.FullName)
    if ($dirRel -eq 'Shared' -or $dirRel.StartsWith('Shared/')) { return }

    $raw = Get-Content -LiteralPath $cmake.FullName -Raw -Encoding UTF8
    if ($null -eq $raw) { return }
    $cmakeText = ($raw -split "`n" | ForEach-Object { ($_ -replace '#.*$', '') }) -join "`n"
    $seenTargets = @{}

    # 现行显式声明宏：解析 SOURCES 段，兼容多行声明与共享源文件。
    [regex]::Matches($cmakeText, '(?ms)^\s*ulre_example_project\s*\(([^)]*)\)') | ForEach-Object {
        $tokens = @($_.Groups[1].Value -split '\s+' | Where-Object { $_ })
        if ($tokens.Count -lt 1) { return }

        $name = $tokens[0].Trim('"')
        if ($name.StartsWith('$') -or $name.StartsWith('{')) { return }

        $sources = New-Object System.Collections.Generic.List[string]
        $section = ''
        for ($i = 1; $i -lt $tokens.Count; ++$i) {
            $tok = $tokens[$i].Trim('"')
            if ($tok -in @('SOURCES', 'LIBS', 'CAPABILITIES')) {
                $section = $tok
                continue
            }
            if ($section -eq 'SOURCES' -and $tok -notmatch '\$\{|\$<') {
                $sources.Add($tok)
            }
        }
        if ($sources.Count -lt 1) { $sources.Add("$name.cpp") }

        $relSources = @($sources | ForEach-Object {
                if ($dirRel.Length -gt 0) { "$dirRel/$_" } else { $_ }
            })
        if ($seenTargets.ContainsKey($name)) { return }
        $seenTargets[$name] = $true
        $targets.Add([pscustomobject]@{
                target  = $name
                source  = $relSources[0]
                sources = $relSources
                cmake   = (Get-RelativeExamplePath $cmake.FullName)
            })
    }

    # 兼容旧 CreateProject(Name Source)，供历史夹具与门禁自测使用。
    Select-String -LiteralPath $cmake.FullName -Pattern '^\s*CreateProject\(' | ForEach-Object {
        $line = $_.Line.Trim()
        if ($line -match '^CreateProject\(\s*([^\)]+)\)') {
            $tokens = @(($Matches[1] -replace ',', ' ') -split '\s+' | Where-Object { $_ })
            if ($tokens.Count -lt 1) { return }

            $name = $tokens[0]
            if ($seenTargets.ContainsKey($name)) { return }
            $sources = if ($tokens.Count -ge 2) { @($tokens[1..($tokens.Count - 1)]) } else { @("$name.cpp") }
            $sources = @($sources | ForEach-Object { $_.Trim('"') })
            $relSources = @($sources | ForEach-Object {
                    if ($dirRel.Length -gt 0) { "$dirRel/$_" } else { $_ }
                })
            $seenTargets[$name] = $true
            $targets.Add([pscustomobject]@{
                    target  = $name
                    source  = $relSources[0]
                    sources = $relSources
                    cmake   = (Get-RelativeExamplePath $cmake.FullName)
                })
        }
    }
}

# ── 2. 扫描源文件（example + 运行期工具宿主）──────────────────────────────────
$sourceFiles = New-Object System.Collections.Generic.List[object]
$seenSources = @{}

Get-ChildItem -LiteralPath $exampleRoot -Recurse -File |
    Where-Object { $_.Extension -in @('.cpp', '.h', '.hpp', '.cc') } |
    Sort-Object FullName | ForEach-Object {
        $seenSources[$_.FullName] = $true
        $sourceFiles.Add([pscustomobject]@{ FullName = $_.FullName; Scope = 'example' })
    }

foreach ($toolDir in $runtimeToolDirs) {
    Get-ChildItem -LiteralPath $toolDir -Recurse -File |
        Where-Object { $_.Extension -in @('.cpp', '.h', '.hpp', '.cc') } |
        Sort-Object FullName | ForEach-Object {
            if ($seenSources.ContainsKey($_.FullName)) { return }
            $seenSources[$_.FullName] = $true
            $sourceFiles.Add([pscustomobject]@{
                    FullName = $_.FullName
                    Scope    = (Split-Path -Leaf $toolDir)
                })
        }
}

$findings = New-Object System.Collections.Generic.List[object]
$scanned = 0

foreach ($file in $sourceFiles) {
    $rel = if ($file.Scope -eq 'example') { Get-RelativeExamplePath $file.FullName } else { Get-RelativeRepoPath $file.FullName }
    $scope = $file.Scope
    $scanned++

    $raw = Get-Content -LiteralPath $file.FullName -Raw -Encoding UTF8
    if ($null -eq $raw) { continue }
    $stripped = Remove-SourceComments $raw
    $lines = $stripped -split "`n"

    # 本文件里「由 GetGeometry(...) 赋值」的表达式集合（用于 geometry_add 规则）
    $registryOwned = @{}
    foreach ($m in [regex]::Matches($stripped, '([A-Za-z_][\w.>\-]*)\s*=\s*GetGeometry\s*\(')) {
        $registryOwned[$m.Groups[1].Value] = $true
    }

    for ($i = 0; $i -lt $lines.Length; $i++) {
        $line = $lines[$i]
        if ([string]::IsNullOrWhiteSpace($line)) { continue }

        foreach ($cat in $script:Categories) {
            if ($cat.RequireRegistry -and ($line -notmatch 'Registry')) { continue }

            if ($cat.Special -eq 'geometry_add') {
                $add = [regex]::Match($line, '->Add\s*\(\s*([A-Za-z_][\w.>\-]*)\s*\)')
                if (-not $add.Success) { continue }

                $arg = $add.Groups[1].Value
                $isRegistryOwned = $false
                foreach ($expr in $registryOwned.Keys) {
                    if ($arg -eq $expr -or $arg.EndsWith('.' + $expr) -or $expr.EndsWith('.' + $arg)) {
                        $isRegistryOwned = $true
                        break
                    }
                }
                if (-not $isRegistryOwned) { continue }

                $snippet = $line.Trim()
                if ($snippet.Length -gt 180) { $snippet = $snippet.Substring(0, 180) + '…' }

                $batch = if ($script:BatchMap.ContainsKey($rel)) { $script:BatchMap[$rel] } else { '' }
                $findings.Add([pscustomobject]@{
                        file     = $rel
                        scope    = $scope
                        line     = $i + 1
                        category = $cat.Id
                        snippet  = $snippet
                        batch    = $batch
                        note     = $cat.Note
                    })
                continue
            }

            $m = [regex]::Match($line, $cat.Pattern)
            if (-not $m.Success) { continue }

            $snippet = $line.Trim()
            if ($snippet.Length -gt 180) { $snippet = $snippet.Substring(0, 180) + '…' }

            $batch = if ($script:BatchMap.ContainsKey($rel)) { $script:BatchMap[$rel] } else { '' }
            $findings.Add([pscustomobject]@{
                    file     = $rel
                    scope    = $scope
                    line     = $i + 1
                    category = $cat.Id
                    snippet  = $snippet
                    batch    = $batch
                    note     = $cat.Note
                })
        }
    }
}

# ── 3. 汇总 ──────────────────────────────────────────────────────────────────
$byCategory = [ordered]@{}
foreach ($cat in $script:Categories) {
    $byCategory[$cat.Id] = @($findings | Where-Object { $_.category -eq $cat.Id }).Count
}

$hitFiles = @($findings | Select-Object -ExpandProperty file -Unique)

$targetRows = foreach ($t in ($targets | Sort-Object source)) {
    $hits = @($findings | Where-Object { $t.sources -contains $_.file }).Count
    $status = if ($script:MigratedMap.ContainsKey($t.source)) {
        $script:MigratedMap[$t.source]
    } elseif ($hits -gt 0) {
        '待迁移'
    } else {
        '未命中'
    }
    $batch = '—'
    foreach ($s in $t.sources) {
        if ($script:BatchMap.ContainsKey($s)) { $batch = $script:BatchMap[$s]; break }
    }
    [pscustomobject]@{
        target  = $t.target
        source  = $t.source
        sources = $t.sources
        cmake   = $t.cmake
        hits    = $hits
        batch   = $batch
        status  = $status
    }
}

# 未进入 CreateProject 但被扫描命中的源文件（如 _Obsolete、共享辅助头）
$listedSources = @($targetRows | ForEach-Object { $_.sources } | Select-Object -Unique)
$exampleHitFiles = @($findings | Where-Object { $_.scope -eq 'example' } | Select-Object -ExpandProperty file -Unique)
$toolHitFiles = @($findings | Where-Object { $_.scope -ne 'example' } | Select-Object -ExpandProperty file -Unique)
$unlistedHitFiles = @($exampleHitFiles | Where-Object { $listedSources -notcontains $_ })

$toolFileCount = @($sourceFiles | Where-Object { $_.Scope -ne 'example' }).Count

$summary = [pscustomobject]@{
    generated_at   = (Get-Date).ToString('s')
    root           = $Root
    build_targets  = $targets.Count
    files_scanned  = $scanned
    hit_matches    = $findings.Count
    hit_files      = $hitFiles.Count
    runtime_tools  = @($runtimeToolDirs | ForEach-Object { Split-Path -Leaf $_ } | Sort-Object -Unique)
    tool_files_scanned = $toolFileCount
    tool_hit_files = $toolHitFiles
    by_category    = $byCategory
    migrated_files = @($script:MigratedMap.Keys | Sort-Object)
    unlisted_hit_files = $unlistedHitFiles
}

# ── 4. 输出 ──────────────────────────────────────────────────────────────────
Write-Host "== 示例/运行期工具生命周期审计 =="
Write-Host ("构建目标      : {0}" -f $summary.build_targets)
Write-Host ("运行期工具    : {0}" -f (@($summary.runtime_tools) -join ', '))
Write-Host ("扫描源文件    : {0}（example {1} / tools {2}）" -f $summary.files_scanned, ($summary.files_scanned - $toolFileCount), $toolFileCount)
Write-Host ("命中文件/条目 : {0} / {1}" -f $summary.hit_files, $summary.hit_matches)
foreach ($key in $byCategory.Keys) {
    if ($byCategory[$key] -gt 0) {
        Write-Host ("  {0,-26} {1}" -f $key, $byCategory[$key])
    }
}
foreach ($row in ($targetRows | Where-Object { $_.hits -gt 0 })) {
    Write-Host ("  [{0}] {1} ({2} 处)" -f $row.batch, $row.source, $row.hits)
}
foreach ($f in $toolHitFiles) {
    $n = @($findings | Where-Object { $_.file -eq $f }).Count
    Write-Host ("  [tools] {0} ({1} 处)" -f $f, $n)
}

if (-not [string]::IsNullOrWhiteSpace($Json)) {
    $payload = New-Object System.Collections.Specialized.OrderedDictionary
    $payload['summary'] = $summary
    $payload['targets'] = @($targetRows)
    $payload['findings'] = $findings.ToArray()
    $jsonFull = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Json)
    $jsonDir = Split-Path -Parent $jsonFull
    if ($jsonDir -and -not (Test-Path -LiteralPath $jsonDir)) {
        New-Item -ItemType Directory -Force -Path $jsonDir | Out-Null
    }
    $payload | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $jsonFull -Encoding UTF8
    Write-Host ("JSON -> {0}" -f $jsonFull)
}

if (-not [string]::IsNullOrWhiteSpace($Markdown)) {
    $md = New-Object System.Text.StringBuilder
    [void]$md.AppendLine('# 示例托管生命周期清单（自动生成，需人工复核）')
    [void]$md.AppendLine('')
    [void]$md.AppendLine(("生成时间：{0}　构建目标：{1}　扫描源文件：{2}　命中文件：{3}　命中条目：{4}" -f `
                $summary.generated_at, $summary.build_targets, $summary.files_scanned, $summary.hit_files, $summary.hit_matches))
    [void]$md.AppendLine('')
    [void]$md.AppendLine('> 本表由 `scripts/ci/scan-example-lifecycle.ps1 -Markdown` 生成。“待迁移”表示存在候选命中，')
    [void]$md.AppendLine('> 不等于已确认缺陷；判定口径见文末“人工判定规则”。`_Obsolete` 项按已批准方案删除。')
    [void]$md.AppendLine('')
    [void]$md.AppendLine('## 1. 构建目标')
    [void]$md.AppendLine('')
    [void]$md.AppendLine('| 构建目标 | 源文件 | 批次 | 命中 | 状态 |')
    [void]$md.AppendLine('| --- | --- | --- | --- | --- |')
    foreach ($row in $targetRows) {
        [void]$md.AppendLine(("| {0} | `{1}` | {2} | {3} | {4} |" -f $row.target, $row.source, $row.batch, $row.hits, $row.status))
    }
    [void]$md.AppendLine('')
    [void]$md.AppendLine('## 1.1 运行期工具宿主（`ULRE::Engine`）')
    [void]$md.AppendLine('')
    if ($toolFileCount -eq 0) {
        [void]$md.AppendLine('（未发现链接 `ULRE::Engine` 的工具宿主）')
    }
    else {
        [void]$md.AppendLine(("扫描文件：{0}；命中文件：{1}" -f $toolFileCount, $toolHitFiles.Count))
        if ($toolHitFiles.Count -gt 0) {
            [void]$md.AppendLine('')
            [void]$md.AppendLine('| 文件 | 命中 |')
            [void]$md.AppendLine('| --- | --- |')
            foreach ($f in ($toolHitFiles | Sort-Object)) {
                $n = @($findings | Where-Object { $_.file -eq $f }).Count
                [void]$md.AppendLine(("| `{0}` | {1} |" -f $f, $n))
            }
        }
    }
    [void]$md.AppendLine('')
    [void]$md.AppendLine('## 1.2 示例中未进入构建目标的命中文件')
    [void]$md.AppendLine('')
    if ($unlistedHitFiles.Count -eq 0) {
        [void]$md.AppendLine('（无）')
    }
    else {
        [void]$md.AppendLine('| 文件 | 命中 | 批次 | 说明 |')
        [void]$md.AppendLine('| --- | --- | --- | --- |')
        foreach ($f in ($unlistedHitFiles | Sort-Object)) {
            $n = @($findings | Where-Object { $_.file -eq $f }).Count
            $b = if ($script:BatchMap.ContainsKey($f)) { $script:BatchMap[$f] } else { '—' }
            $why = if ($f -match '_Obsolete') { '不参与构建；按已批准方案登记后删除' } else { '共享辅助头，随包含它的目标一并迁移' }
            [void]$md.AppendLine(("| `{0}` | {1} | {2} | {3} |" -f $f, $n, $b, $why))
        }
    }
    [void]$md.AppendLine('')
    [void]$md.AppendLine('## 2. 命中明细')
    [void]$md.AppendLine('')
    [void]$md.AppendLine('| 文件:行 | 类别 | 批次 | 片段 |')
    [void]$md.AppendLine('| --- | --- | --- | --- |')
    foreach ($m in ($findings | Sort-Object file, line)) {
        $snip = $m.snippet -replace '\|', '\|'
        $batch = if ($m.batch) { $m.batch } else { '—' }
        [void]$md.AppendLine(("| `{0}:{1}` | {2} | {3} | `{4}` |" -f $m.file, $m.line, $m.category, $batch, $snip))
    }
    [void]$md.AppendLine('')
    $mdFull = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Markdown)
    $mdDir = Split-Path -Parent $mdFull
    if ($mdDir -and -not (Test-Path -LiteralPath $mdDir)) {
        New-Item -ItemType Directory -Force -Path $mdDir | Out-Null
    }
    Set-Content -LiteralPath $mdFull -Value $md.ToString() -Encoding UTF8
    Write-Host ("Markdown -> {0}" -f $mdFull)
}

if ($FailOnViolation -and $findings.Count -gt 0) {
    Write-Host ("FAIL: {0} 处生命周期违规候选（零容忍模式）" -f $findings.Count) -ForegroundColor Red
    exit 1
}

exit 0

