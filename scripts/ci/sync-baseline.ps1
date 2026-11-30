#!/usr/bin/env pwsh
<#
.SYNOPSIS
  S0 baseline runner for resource-synchronization work.

.DESCRIPTION
  Runs one limited-frame engine launch and archives *evidence only*:
  git state, executable identity, environment, validation switches,
  stdout/stderr, exit code and produced artifacts.

  This script performs no verdicts. It never edits, resets or stashes the
  working tree. On timeout it terminates only the PID it started.

.PARAMETER Mode
  HZB mode passed as ULRE_HZB_MODE: off | single | two_phase.

.PARAMETER Frames
  Frame budget passed as CB_FRAMES.

.PARAMETER OutDir
  Evidence directory (created if missing).

.PARAMETER Exe
  Executable to run. Default: build/out/Windows_64_Release/GPUModelChessboard.exe

.PARAMETER TimeoutSeconds
  Hard external timeout. Default: max(120, Frames * 4).

.EXAMPLE
  pwsh -File tools/sync-audit/baseline.ps1 -Mode two_phase -Frames 60 -OutDir .ulre-analysis/sync-baseline
#>
[CmdletBinding()]
param(
    [ValidateSet('off', 'single', 'two_phase')]
    [string]$Mode = 'two_phase',

    [ValidateRange(1, 100000)]
    [int]$Frames = 60,

    [string]$OutDir = '',

    [string]$Exe = '',

    [int]$TimeoutSeconds = 0
)

$ErrorActionPreference = 'Stop'

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $repoRoot '.ulre-analysis\sync-baseline'
}
$OutDir = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutDir)
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

if ([string]::IsNullOrWhiteSpace($Exe)) {
    $Exe = Join-Path $repoRoot 'build\out\Windows_64_Release\GPUModelChessboard.exe'
}
$exePath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Exe)

if ($TimeoutSeconds -le 0) {
    $TimeoutSeconds = [Math]::Max(120, $Frames * 4)
}

function Invoke-Git {
    param([string[]]$GitArgs)
    try {
        $out = & git -C $repoRoot --no-pager @GitArgs 2>&1
        return (($out | Out-String).TrimEnd())
    } catch {
        return "ERROR: $($_.Exception.Message)"
    }
}

# ---------------------------------------------------------------- environment
$gitHead    = Invoke-Git @('rev-parse', 'HEAD')
$gitBranch  = Invoke-Git @('rev-parse', '--abbrev-ref', 'HEAD')
$gitStatus  = Invoke-Git @('status', '--short')
$gitDiff    = Invoke-Git @('diff')
$gitDiffHash = ''
if ($gitDiff) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    $bytes = [System.Text.Encoding]::UTF8.GetBytes($gitDiff)
    $gitDiffHash = -join ($sha.ComputeHash($bytes) | ForEach-Object { $_.ToString('x2') })
    $sha.Dispose()
}

$exeInfo = $null
if (Test-Path -LiteralPath $exePath) {
    $item = Get-Item -LiteralPath $exePath
    $exeInfo = [ordered]@{
        path       = $exePath
        length     = $item.Length
        last_write = $item.LastWriteTimeUtc.ToString('o')
        sha256     = (Get-FileHash -LiteralPath $exePath -Algorithm SHA256).Hash
    }
} else {
    $exeInfo = [ordered]@{ path = $exePath; missing = $true }
}

$gpuInfo = @()
try {
    $gpuInfo = Get-CimInstance Win32_VideoController |
        Select-Object Name, DriverVersion, DriverDate, AdapterRAM
} catch {
    $gpuInfo = @([pscustomobject]@{ Name = 'unavailable'; Error = $_.Exception.Message })
}

$vulkanSdk = ''
$cachePath = Join-Path $repoRoot 'build\CMakeCache.txt'
if (Test-Path -LiteralPath $cachePath) {
    $hit = Select-String -LiteralPath $cachePath -Pattern '^Vulkan_INCLUDE_DIR:PATH=' |
        Select-Object -First 1
    if ($hit) { $vulkanSdk = $hit.Line }
}

# ------------------------------------------------------------------- run env
$envMap = [ordered]@{
    CB_FRAMES        = "$Frames"
    CB_STATIC        = '1'
    CB_HZB_BENCH     = '1'
    ULRE_HZB_MODE    = $Mode
    # Validation layer is already enabled unconditionally by AppFramework.
    # VK_LAYER_ENABLES turns on synchronization validation inside it.
    VK_LAYER_ENABLES = 'VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT'
}

$stamp      = Get-Date -Format 'yyyyMMdd-HHmmss'
$runDir     = Join-Path $OutDir "$stamp-$Mode-$Frames"
New-Item -ItemType Directory -Force -Path $runDir | Out-Null
$stdoutPath = Join-Path $runDir 'stdout.log'
$stderrPath = Join-Path $runDir 'stderr.log'

$env:CB_FRAMES        = $envMap.CB_FRAMES
$env:CB_STATIC        = $envMap.CB_STATIC
$env:CB_HZB_BENCH     = $envMap.CB_HZB_BENCH
$env:ULRE_HZB_MODE    = $envMap.ULRE_HZB_MODE
$env:VK_LAYER_ENABLES = $envMap.VK_LAYER_ENABLES

$startUtc   = [DateTime]::UtcNow
$exitCode   = $null
$timedOut   = $false
$procId     = $null
$startError = ''

if ($exeInfo.missing) {
    $startError = 'executable_missing'
} else {
    try {
        $proc = Start-Process -FilePath $exePath `
                              -WorkingDirectory $repoRoot `
                              -RedirectStandardOutput $stdoutPath `
                              -RedirectStandardError $stderrPath `
                              -PassThru
        $procId = $proc.Id

        $finished = $proc.WaitForExit($TimeoutSeconds * 1000)
        if (-not $finished) {
            $timedOut = $true
            try { Stop-Process -Id $procId -Force -ErrorAction Stop } catch { }
            try { $proc.WaitForExit(10000) | Out-Null } catch { }
        } else {
            $exitCode = $proc.ExitCode
        }
    } catch {
        $startError = $_.Exception.Message
    }
}

$endUtc  = [DateTime]::UtcNow
$elapsed = [Math]::Round(($endUtc - $startUtc).TotalSeconds, 3)

# --------------------------------------------------------------- artifacts
$artifactPatterns = @('*.raw', '*cbdump*', '*.json', '*.log')
$artifacts = @()
foreach ($pattern in $artifactPatterns) {
    $artifacts += Get-ChildItem -LiteralPath $repoRoot -Filter $pattern -File -ErrorAction SilentlyContinue |
        Where-Object { $_.LastWriteTimeUtc -ge $startUtc.AddSeconds(-5) } |
        Select-Object -ExpandProperty FullName
}
$artifacts = $artifacts | Sort-Object -Unique

$stdoutLines = 0
$stderrLines = 0
if (Test-Path -LiteralPath $stdoutPath) { $stdoutLines = (Get-Content -LiteralPath $stdoutPath | Measure-Object -Line).Lines }
if (Test-Path -LiteralPath $stderrPath) { $stderrLines = (Get-Content -LiteralPath $stderrPath | Measure-Object -Line).Lines }

$record = [ordered]@{
    schema_version    = 1
    started_utc       = $startUtc.ToString('o')
    ended_utc         = $endUtc.ToString('o')
    elapsed_seconds   = $elapsed
    mode              = $Mode
    frames            = $Frames
    timeout_seconds   = $TimeoutSeconds
    timed_out         = $timedOut
    pid               = $procId
    exit_code         = $exitCode
    start_error       = $startError
    executable        = $exeInfo
    environment       = $envMap
    git               = [ordered]@{
        head         = $gitHead
        branch       = $gitBranch
        status_short = $gitStatus
        diff_sha256  = $gitDiffHash
    }
    gpu               = $gpuInfo
    vulkan_cache_line = $vulkanSdk
    logs              = [ordered]@{
        stdout       = $stdoutPath
        stderr       = $stderrPath
        stdout_lines = $stdoutLines
        stderr_lines = $stderrLines
    }
    artifacts         = $artifacts
    notes             = 'evidence only; no verdict is produced by this script'
}

$recordPath = Join-Path $runDir 'run.json'
$record | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath $recordPath -Encoding utf8

Write-Host "run dir      : $runDir"
Write-Host "mode/frames  : $Mode / $Frames"
Write-Host "timed out    : $timedOut"
Write-Host "exit code    : $exitCode"
Write-Host "elapsed (s)  : $elapsed"
Write-Host "stdout/stderr: $stdoutLines / $stderrLines lines"
Write-Host "record       : $recordPath"
if ($startError) {
    Write-Host "start error  : $startError"
    exit 1
}
exit 0
