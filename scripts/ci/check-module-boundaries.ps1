param(
    [string]$RepoRoot = ""
)

$ErrorActionPreference = "Stop"
if (-not $RepoRoot) {
    $RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
}

$python = Get-Command python -ErrorAction SilentlyContinue
if (-not $python) {
    Write-Error "Python 3 is required for module boundary checks."
    exit 1
}

Push-Location $RepoRoot
try {
    & $python.Source -B gate\boundary\check_module_boundaries.py --repo-root $RepoRoot
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & $python.Source -B gate\boundary\tests\test_module_manifests.py
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & $python.Source -B gate\boundary\tests\test_module_boundaries.py
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & $python.Source -B gate\boundary\tests\test_module_links.py
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & $python.Source -B gate\boundary\tests\test_architecture_transitions.py
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & $python.Source -B gate\boundary\check_example_dependencies.py --repo-root $RepoRoot
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & $python.Source -B gate\boundary\tests\test_example_dependencies.py
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}
finally {
    Pop-Location
}
