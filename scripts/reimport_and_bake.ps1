param(
    [switch]$VerifyHash
)

$ErrorActionPreference = 'Stop'
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$converter = Join-Path $repoRoot 'build\out\Windows_64_Release\GLTFConvert.exe'
$baker = Join-Path $repoRoot 'build\out\Windows_64_Debug\AssetBakeTool.exe'
$resRoot = Join-Path $repoRoot 'res'

Push-Location $repoRoot
try {
    if (!(Test-Path $converter)) {
        throw "GLTFConvert Release executable not found: $converter"
    }
    if (!(Test-Path $baker)) {
        throw "AssetBakeTool Debug executable not found: $baker"
    }

    # GLTFConvert takes the parent base directory and appends "<stem>.ModelAsset".
    # These canonical sources write their output tree outside their source directory.
    $fixedOutputBases = @{
        'model\Chess\ABeautifulGame.glb'                    = 'res'
        'model\DamagedHelmet\glTF\DamagedHelmet.gltf'       = 'res'
        'model\FlightHelmet\glTF\FlightHelmet.gltf'         = 'res'
        'model\vulkan_logo\scene.gltf'                      = 'res\model\vulkan_logo'
    }
    # Alternate copies of the same Khronos sample must not create duplicate output trees.
    $ignoredSources = @(
        'model\DamagedHelmet\DamagedHelmet.glb',
        'model\DamagedHelmet\glTF-Binary\DamagedHelmet.glb',
        'model\DamagedHelmet\glTF-Embedded\DamagedHelmet.gltf'
    )
    # The canonical examples already ship with LOD/DGF geometry; keep those features on reimport.
    $featureSources = @(
        'model\Chess\ABeautifulGame.glb',
        'model\DamagedHelmet\glTF\DamagedHelmet.gltf',
        'model\FlightHelmet\glTF\FlightHelmet.gltf',
        'model\vulkan_logo\scene.gltf'
    )
    # Hand-authored recipe that selects the offline-packed ORM texture.
    $preservedFiles = @(
        'res\DamagedHelmet.ModelAsset\GLTF.DamagedHelmet.Material_MR.recipe.toml'
    )

    $sources = Get-ChildItem -LiteralPath $resRoot -Recurse -File |
        Where-Object { $_.Extension -in '.gltf', '.glb' } |
        Sort-Object FullName
    $outputKeys = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
    $failed = [System.Collections.Generic.List[string]]::new()
    $saved = @{}
    foreach ($rel in $preservedFiles) {
        $path = Join-Path $repoRoot $rel
        if (Test-Path -LiteralPath $path) {
            $saved[$path] = [System.IO.File]::ReadAllBytes($path)
        }
    }

    try {
        foreach ($source in $sources) {
            $sourceKey = $source.FullName.Substring($resRoot.Length + 1)
            $relSource = $source.FullName.Substring($repoRoot.Length + 1)
            if ($ignoredSources -contains $sourceKey) {
                Write-Host "[Reimport] skip alternate glTF copy: $relSource"
                continue
            }

            if ($fixedOutputBases.ContainsKey($sourceKey)) {
                $relBase = $fixedOutputBases[$sourceKey]
            } else {
                $relBase = Split-Path -Parent $relSource
            }
            $targetDir = Join-Path (Join-Path $repoRoot $relBase) ($source.BaseName + '.ModelAsset')
            if (!$outputKeys.Add($targetDir)) {
                throw "Multiple glTF inputs target the same output directory: $targetDir"
            }

            $hasTextures = (Test-Path -LiteralPath $targetDir) -and
                ($null -ne (Get-ChildItem -LiteralPath $targetDir -File -Filter '*.Tex2D' -ErrorAction SilentlyContinue | Select-Object -First 1))

            $convertArgs = @()
            if ($hasTextures) {
                $convertArgs += '--no-images'
            }
            if ($featureSources -contains $sourceKey) {
                $convertArgs += @('--cluster-lod', '--lod-max-depth=auto', '--lod-error=auto', '--dgf')
            }
            if ($sourceKey -eq 'model\Chess\ABeautifulGame.glb') {
                $convertArgs += '--lod-boundary-lock=triangles'
            }
            $convertArgs += $relSource
            $convertArgs += $relBase

            Write-Host "[Reimport] $relSource -> $targetDir"
            & $converter @convertArgs
            if ($LASTEXITCODE -ne 0) {
                $failed.Add("$relSource (exit $LASTEXITCODE)")
            }
        }

        if ($failed.Count -gt 0) {
            $failed | ForEach-Object { Write-Error "GLTFConvert failed: $_" }
            throw "Reimport stopped before baking because $($failed.Count) source(s) failed."
        }
    }
    finally {
        foreach ($path in $saved.Keys) {
            [System.IO.File]::WriteAllBytes($path, $saved[$path])
        }
    }

    $bakeArgs = @('--mount', 'asset_mount.toml', '--force')
    if ($VerifyHash) {
        $bakeArgs += '--verify-hash'
    }
    Write-Host '[Bake] AssetBakeTool --mount asset_mount.toml --force'
    & $baker @bakeArgs
    if ($LASTEXITCODE -ne 0) {
        throw "AssetBakeTool failed with exit code $LASTEXITCODE"
    }
}
finally {
    Pop-Location
}
