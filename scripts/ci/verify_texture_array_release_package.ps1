param(
    [ValidateSet('Debug', 'Release')]
    [string]$Config = 'Release',
    [switch]$KeepTemp
)

$ErrorActionPreference = 'Continue'
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$outDir = Join-Path $repoRoot "build\out\Windows_64_$Config"
$bakeExe = Join-Path $outDir 'AssetBakeTool.exe'
$helperExe = Join-Path $outDir 'TestTextureArrayReleasePackageGPU.exe'

if (-not (Test-Path $bakeExe)) { throw "AssetBakeTool 不存在：$bakeExe" }
if (-not (Test-Path $helperExe)) { throw "TestTextureArrayReleasePackageGPU 不存在：$helperExe" }

$sourceRes = Join-Path $repoRoot 'res'
$sourceManifest = Join-Path $sourceRes '.asset_manifest.toml'
$recipeLogical = 'asset/recipe/Examples/Texture/TextureAsyncArray.UnlitTexture'
$recipeTomlRel = "$recipeLogical.recipe.toml"
$arrayLogical = 'image/icon/freepik/freepik_icons_50.texarray/freepik_icons_50'
$arrayTomlRel = "$arrayLogical.texarray.toml"
$arrayFbRel = "$arrayLogical.texarray.fb"

if (-not (Test-Path $sourceManifest)) { throw "缺少源清单：$sourceManifest" }
if (-not (Test-Path (Join-Path $sourceRes $recipeTomlRel))) { throw "缺少作者配方：$recipeTomlRel" }
if (-not (Test-Path (Join-Path $sourceRes $arrayTomlRel))) { throw "缺少作者数组规约：$arrayTomlRel" }

function Write-Utf8NoBom {
    param([string]$Path, [string]$Text)
    [System.IO.File]::WriteAllText($Path, $Text, (New-Object System.Text.UTF8Encoding($false)))
}

function Get-Field {
    param([string]$Block, [string]$Name)
    $pattern = '(?m)^' + [regex]::Escape($Name) + ' = "([^"]*)"'
    $m = [regex]::Match($Block, $pattern)
    if ($m.Success) { return $m.Groups[1].Value }
    return $null
}

function Get-ManifestBlocks {
    param([string]$Text)
    $blocks = @()
    $pattern = '(?ms)^\[\[assets\]\]\r?\n.*?(?=^\[\[assets\]\]\r?\n|\z)'
    foreach ($m in [regex]::Matches($Text, $pattern)) {
        $blocks += $m.Value.Trim()
    }
    return $blocks
}

function New-ManifestEntry {
    param([string]$Id, [string]$Type, [string]$Path, [string]$File)
    return "[[assets]]`nid = `"$Id`"`ntype = `"$Type`"`npath = `"$Path`"`nfile = `"$File`"`n"
}

$arrayTomlText = Get-Content -Raw -Encoding UTF8 (Join-Path $sourceRes $arrayTomlRel)
$arrayId = Get-Field $arrayTomlText 'id'
if (-not $arrayId) { throw "作者数组缺少 id：$arrayTomlRel" }

$layerBlocks = @()
$layerPattern = '(?ms)^\[\[layers\]\]\r?\n.*?(?=^\[\[layers\]\]\r?\n|\z)'
foreach ($m in [regex]::Matches($arrayTomlText, $layerPattern)) {
    $block = $m.Value.Trim()
    $uri = Get-Field $block 'uri'
    $guid = Get-Field $block 'guid'
    if (-not $uri -or -not $guid) { throw "作者数组层缺少 uri/guid" }
    if (-not $uri.StartsWith('pack(res):')) { throw "作者数组层不是 pack(res) 来源：$uri" }
    $rel = $uri.Substring('pack(res):'.Length)
    $layerBlocks += [pscustomobject]@{ Rel = $rel; Guid = $guid }
}
if ($layerBlocks.Count -ne 50) { throw "作者数组层数不是 50：$($layerBlocks.Count)" }
$uniqueGuids = @($layerBlocks | Select-Object -ExpandProperty Guid -Unique)
if ($uniqueGuids.Count -ne 50) { throw "作者数组层 GUID 不唯一" }

$recipeTomlText = Get-Content -Raw -Encoding UTF8 (Join-Path $sourceRes $recipeTomlRel)
$recipeArrayRef = [regex]::Match($recipeTomlText, 'asset\s*=\s*"texarray:pack\(res\):id:([0-9a-f]+)"')
if (-not $recipeArrayRef.Success -or $recipeArrayRef.Groups[1].Value -ne $arrayId) {
    throw "作者配方未引用目标 50 层数组 GUID"
}

$manifestText = Get-Content -Raw -Encoding UTF8 $sourceManifest
$manifestById = @{}
foreach ($block in (Get-ManifestBlocks $manifestText)) {
    $id = Get-Field $block 'id'
    if ($id) { $manifestById[$id] = $block }
}

$recipeAuthorBlock = $null
foreach ($block in $manifestById.Values) {
    if ((Get-Field $block 'path') -eq $recipeLogical -and (Get-Field $block 'type') -eq 'rcp') {
        $recipeAuthorBlock = $block
        break
    }
}
if (-not $recipeAuthorBlock) { throw "源清单中找不到配方条目：$recipeLogical" }
$recipeId = Get-Field $recipeAuthorBlock 'id'
if (-not $recipeId) { throw "源配方条目缺少 id" }

foreach ($layer in $layerBlocks) {
    if (-not $manifestById.ContainsKey($layer.Guid)) {
        throw "源清单中缺少层 GUID 对应条目：$($layer.Guid)"
    }
    if (-not (Test-Path (Join-Path $sourceRes $layer.Rel))) {
        throw "缺少本地层纹理：$($layer.Rel)（忽略文件需在开发机存在）"
    }
}

$tempRoot = Join-Path ([System.IO.Path]::GetTempPath()) ("ulre_texarray_release_" + [Guid]::NewGuid().ToString('N'))
$authorRes = Join-Path $tempRoot 'res'
$skip = $false

try {
    New-Item -ItemType Directory -Path $authorRes -Force | Out-Null

    $authorBlocks = @()
    $authorBlocks += New-ManifestEntry -Id $recipeId -Type 'rcp' -Path $recipeLogical -File $recipeTomlRel
    $authorBlocks += New-ManifestEntry -Id $arrayId -Type 'texarray' -Path $arrayLogical -File $arrayTomlRel
    foreach ($layer in $layerBlocks) {
        $authorBlocks += New-ManifestEntry -Id $layer.Guid -Type 'tex' -Path $layer.Rel -File $layer.Rel
    }

    $authorManifest = "manifest_version = 1`npack_name = `"res`"`nhash_algorithm = `"XXH3-128`"`nupdated_at = $([DateTimeOffset]::UtcNow.ToUnixTimeSeconds())`n`n" + ($authorBlocks -join "`n")
    Write-Utf8NoBom -Path (Join-Path $authorRes '.asset_manifest.toml') -Text $authorManifest

    function Copy-PackageFile {
        param([string]$RelSource, [string]$RelDest)
        $src = Join-Path $sourceRes $RelSource
        $dst = Join-Path $authorRes $RelDest
        $dir = Split-Path -Parent $dst
        if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
        Copy-Item -Path $src -Destination $dst -Force
    }

    Copy-PackageFile -RelSource $recipeTomlRel -RelDest $recipeTomlRel
    Copy-PackageFile -RelSource $arrayTomlRel -RelDest $arrayTomlRel
    foreach ($layer in $layerBlocks) {
        Copy-PackageFile -RelSource $layer.Rel -RelDest $layer.Rel
    }

    $mountText = "[[mount]]`nname = `"res`"`nroot = `"res`"`nbuild_index = true`nload_manifest = true`nsave_manifest = false`nonly_read = true`n"
    Write-Utf8NoBom -Path (Join-Path $tempRoot 'asset_mount.toml') -Text $mountText

    Push-Location $tempRoot
    try {
        $bakeOutput = & $bakeExe --mount asset_mount.toml --force --verify-hash 2>&1
        $bakeCode = $LASTEXITCODE
    }
    finally {
        Pop-Location
    }
    Set-Content -Path (Join-Path $tempRoot 'bake.log') -Value $bakeOutput -Encoding UTF8
    if ($bakeCode -ne 0) {
        Get-Content (Join-Path $tempRoot 'bake.log') -Tail 30
        throw "AssetBakeTool 失败，退出码 $bakeCode"
    }

    $bakedRecipeFb = Join-Path $authorRes "$recipeLogical.recipe.fb"
    $bakedArrayFb = Join-Path $authorRes $arrayFbRel
    if (-not (Test-Path $bakedRecipeFb)) { throw "烘焙后缺少 recipe.fb" }
    if (-not (Test-Path $bakedArrayFb)) { throw "烘焙后缺少 texarray.fb" }

    $postBakeManifest = Get-Content -Raw -Encoding UTF8 (Join-Path $authorRes '.asset_manifest.toml')
    $postById = @{}
    foreach ($block in (Get-ManifestBlocks $postBakeManifest)) {
        $id = Get-Field $block 'id'
        if ($id) { $postById[$id] = $block }
    }
    if (-not $postById.ContainsKey($recipeId)) { throw "发布清单缺少配方条目" }
    if (-not $postById.ContainsKey($arrayId)) { throw "发布清单缺少数组条目" }
    $releaseRecipePath = Get-Field $postById[$recipeId] 'path'
    $releaseRecipeFile = Get-Field $postById[$recipeId] 'file'
    $releaseArrayPath = Get-Field $postById[$arrayId] 'path'
    $releaseArrayFile = Get-Field $postById[$arrayId] 'file'
    if ($releaseRecipeFile -ne "$recipeLogical.recipe.fb") { throw "配方发布 path/file 解析异常：$releaseRecipeFile" }
    if ($releaseArrayFile -ne $arrayFbRel) { throw "数组发布 path/file 解析异常：$releaseArrayFile" }

    # 移除作者态与源文件名：层纹理只按 GUID 物理落位。
    Remove-Item -Force (Join-Path $authorRes $recipeTomlRel)
    Remove-Item -Force (Join-Path $authorRes $arrayTomlRel)
    $layersDir = Join-Path $authorRes 'release\layers'
    New-Item -ItemType Directory -Path $layersDir -Force | Out-Null
    $releaseBlocks = @()
    $releaseBlocks += New-ManifestEntry -Id $recipeId -Type 'rcp' -Path $releaseRecipePath -File $releaseRecipeFile
    $releaseBlocks += New-ManifestEntry -Id $arrayId -Type 'texarray' -Path $releaseArrayPath -File $releaseArrayFile
    foreach ($layer in $layerBlocks) {
        $oldPath = Join-Path $authorRes $layer.Rel
        $guidRel = "release/layers/$($layer.Guid).Tex2D"
        $newPath = Join-Path $authorRes $guidRel
        Move-Item -Path $oldPath -Destination $newPath -Force
        $releaseBlocks += New-ManifestEntry -Id $layer.Guid -Type 'tex' -Path $guidRel -File $guidRel
    }
    $oldImageDir = Join-Path $authorRes 'image'
    if (Test-Path $oldImageDir) {
        # 只删除已搬空的作者层目录，保留仍承载 texarray.fb 的发布目录。
        Get-ChildItem -Path $oldImageDir -Recurse -Directory -Force |
            Sort-Object { $_.FullName.Length } -Descending |
            ForEach-Object {
                if (-not (Get-ChildItem -Path $_.FullName -Force)) {
                    Remove-Item -Path $_.FullName -Force
                }
            }
    }
    $summaryBin = Join-Path $authorRes '.asset_summary.bin'
    if (Test-Path $summaryBin) { Remove-Item -Force $summaryBin }

    $releaseManifest = "manifest_version = 1`npack_name = `"res`"`nhash_algorithm = `"XXH3-128`"`nupdated_at = $([DateTimeOffset]::UtcNow.ToUnixTimeSeconds())`n`n" + ($releaseBlocks -join "`n")
    Write-Utf8NoBom -Path (Join-Path $authorRes '.asset_manifest.toml') -Text $releaseManifest

    $remainingTomls = @(Get-ChildItem -Path $authorRes -Recurse -File | Where-Object {
        $_.Extension -ieq '.toml' -and $_.Name -ne '.asset_manifest.toml'
    })
    if ($remainingTomls.Count -ne 0) {
        throw "发布包仍含作者 TOML：$($remainingTomls[0].FullName)"
    }
    $remainingLayerNames = @(Get-ChildItem -Path $authorRes -Recurse -File | Where-Object {
        $_.Name -match '^\d{3}-'
    })
    if ($remainingLayerNames.Count -ne 0) {
        throw "发布包仍含作者层文件名：$($remainingLayerNames[0].FullName)"
    }
    $releaseText = Get-Content -Raw -Encoding UTF8 (Join-Path $authorRes '.asset_manifest.toml')
    if ($releaseText -match 'source_file|source_size|source_mtime|bake_time') {
        throw "发布清单残留作者源元数据"
    }
    $releasedLayers = @(Get-ChildItem -Path $layersDir -Filter '*.Tex2D' -File)
    if ($releasedLayers.Count -ne 50) { throw "发布层文件不是 50：$($releasedLayers.Count)" }

    function Invoke-ReleaseHelper {
        param([string]$Root, [string]$Mode, [string]$LogName)
        $out = & $helperExe $Root $Mode 2>&1
        $code = $LASTEXITCODE
        Set-Content -Path (Join-Path $tempRoot $LogName) -Value $out -Encoding UTF8
        if ($code -ne 0 -and $code -ne 77) {
            Get-Content (Join-Path $tempRoot $LogName) -Tail 40
            throw "验收夹具 $Mode 失败，退出码 $code"
        }
        return $code
    }

    $acceptCode = Invoke-ReleaseHelper -Root $authorRes -Mode 'accept' -LogName 'accept.log'
    if ($acceptCode -eq 77) {
        Write-Host '[texture-array-release] SKIP: 当前无可用 Vulkan 设备'
        $skip = $true
    }
    else {
        $acceptLog = Get-Content -Raw -Encoding UTF8 (Join-Path $tempRoot 'accept.log')
        $checkMatch = [regex]::Match($acceptLog, '全部通过 checks=(\d+)')
        if (-not $checkMatch.Success) { throw '验收夹具未给出通过检查计数' }
        Write-Host "[texture-array-release] accept PASS checks=$($checkMatch.Groups[1].Value) (50 layers, baked-only)"

        $wrongCode = Invoke-ReleaseHelper -Root $authorRes -Mode 'wrong-guid' -LogName 'wrong-guid.log'
        if ($wrongCode -eq 77) { $skip = $true; Write-Host '[texture-array-release] SKIP: 错误 GUID 用例无设备' }
        else { Write-Host '[texture-array-release] wrong-guid PASS: 无作者 TOML 时错误 GUID 不可加载' }

        if (-not $skip) {
            $truncRes = Join-Path $tempRoot 'res_truncated'
            Copy-Item -Path $authorRes -Destination $truncRes -Recurse -Force
            $truncFb = Join-Path $truncRes $arrayFbRel
            $fbBytes = [System.IO.File]::ReadAllBytes($truncFb)
            $half = [int]($fbBytes.Length / 2)
            if ($half -lt 32) { throw "数组 .fb 过小，无法截断测试" }
            $cut = New-Object byte[] $half
            [Array]::Copy($fbBytes, 0, $cut, 0, $half)
            [System.IO.File]::WriteAllBytes($truncFb, $cut)
            $truncCode = Invoke-ReleaseHelper -Root $truncRes -Mode 'expect-fail' -LogName 'truncated.log'
            if ($truncCode -eq 77) { $skip = $true; Write-Host '[texture-array-release] SKIP: 截断用例无设备' }
            else { Write-Host '[texture-array-release] truncated-fb PASS: 明确失败且不回退 TOML' }

            $missingRes = Join-Path $tempRoot 'res_missing_layer'
            Copy-Item -Path $authorRes -Destination $missingRes -Recurse -Force
            $missingLayer = $layerBlocks[24].Guid
            Remove-Item -Force (Join-Path $missingRes "release/layers/$missingLayer.Tex2D")
            $missingCode = Invoke-ReleaseHelper -Root $missingRes -Mode 'expect-fail' -LogName 'missing-layer.log'
            if ($missingCode -eq 77) { $skip = $true; Write-Host '[texture-array-release] SKIP: 缺层用例无设备' }
            else { Write-Host '[texture-array-release] missing-layer PASS: 明确失败且不发布整组' }
        }
    }

    if ($KeepTemp) {
        Write-Host "[texture-array-release] 临时包保留：$tempRoot"
    }
}
finally {
    if (-not $KeepTemp -and (Test-Path $tempRoot)) {
        Remove-Item -Recurse -Force $tempRoot -ErrorAction SilentlyContinue
    }
}

if ($skip) { exit 77 }
exit 0
