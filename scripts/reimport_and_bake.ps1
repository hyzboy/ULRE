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

    $sources = Get-ChildItem -LiteralPath $resRoot -Recurse -File |
        Where-Object { $_.Extension -in '.gltf', '.glb' } |
        Sort-Object FullName
    $outputKeys = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
    $failed = [System.Collections.Generic.List[string]]::new()

    foreach ($source in $sources) {
        $outputKey = Join-Path $source.DirectoryName ($source.BaseName + '.StaticMesh')
        if (!$outputKeys.Add($outputKey)) {
            throw "Multiple glTF inputs target the same output directory: $outputKey"
        }

        Write-Host "[Reimport] $($source.FullName)"
        & $converter $source.FullName
        if ($LASTEXITCODE -ne 0) {
            $failed.Add("$($source.FullName) (exit $LASTEXITCODE)")
        }
    }

    if ($failed.Count -gt 0) {
        $failed | ForEach-Object { Write-Error "GLTFConvert failed: $_" }
        throw "Reimport stopped before baking because $($failed.Count) source(s) failed."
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
