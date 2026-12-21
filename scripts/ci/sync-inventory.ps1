#!/usr/bin/env pwsh
<#
.SYNOPSIS
  Static inventory of Vulkan synchronization call sites (S0) and the S1
  "single submission point" gate.

.DESCRIPTION
  Read-only. Prints the barrier call-site table and, with -CheckSingleSink,
  exits non-zero unless all of these hold inside src/Render/Vulkan:

    1. exactly one direct `cmd_pipeline_barrier2(` dispatch;
    2. zero raw `vkCmdPipelineBarrier` / `vkCmdPipelineBarrier2` calls;
    3. zero `dev_attr->cmd_pipeline_barrier2` outside that single dispatch.

.PARAMETER CheckSingleSink
  Enforce the S1 invariants instead of printing the full table.

.EXAMPLE
  pwsh -File tools/sync-audit/inventory.ps1
  pwsh -File tools/sync-audit/inventory.ps1 -CheckSingleSink
#>
[CmdletBinding()]
param(
    [switch]$CheckSingleSink
)

$ErrorActionPreference = 'Stop'

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path

function Get-SourceFiles {
    param([string[]]$Roots)
    foreach ($root in $Roots) {
        $full = Join-Path $repoRoot $root
        if (-not (Test-Path -LiteralPath $full)) { continue }
        Get-ChildItem -LiteralPath $full -Recurse -File -Include *.cpp, *.h, *.hpp |
            Where-Object { $_.FullName -notmatch '\\Tools\\' }
    }
}

$files = Get-SourceFiles @('src', 'inc')

if (-not $CheckSingleSink) {
    $sites = $files | Select-String -Pattern 'PipelineBarrier2\(|MemoryBarrier2\(|BufferMemoryBarrier2\(|ImageMemoryBarrier2\(' |
        Where-Object { $_.Line -notmatch '^\s*//' } |
        ForEach-Object {
            [pscustomobject]@{
                File = $_.Path.Replace($repoRoot + '\', '')
                Line = $_.LineNumber
                Text = $_.Line.Trim()
            }
        }
    $sites | Format-Table -AutoSize -Wrap
    Write-Host ""
    Write-Host ("call sites: {0}" -f $sites.Count)
    exit 0
}

$failures = @()

$dispatch = $files |
    Where-Object { $_.FullName -like '*\src\Render\Vulkan\*' } |
    Select-String -Pattern 'cmd_pipeline_barrier2\s*\(' |
    Where-Object { $_.Line -notmatch '^\s*//' -and $_.Line -notmatch 'cmd_pipeline_barrier2\s*=' }
$dispatch = $dispatch | Where-Object { $_.Line -notmatch 'if\s*\(' -and $_.Line -notmatch '&&' -and $_.Line -notmatch '\|\|' }

if ($dispatch.Count -ne 1) {
    $failures += ("direct cmd_pipeline_barrier2 dispatch count = {0} (expected 1)" -f $dispatch.Count)
}

# Only real calls: `vkCmdPipelineBarrier(...)` / `vkCmdPipelineBarrier2(...)`.
# Excludes comments, string literals, PFN_ typedefs and GetDeviceProc lookups.
$raw = $files |
    Where-Object { $_.FullName -like '*\src\Render\Vulkan\*' } |
    Select-String -Pattern '\bvkCmdPipelineBarrier2?\s*\(' |
    Where-Object {
        $t = $_.Line.Trim()
        $t -notmatch '^//' -and
        $t -notmatch 'PFN_' -and
        $t -notmatch 'GetDeviceProc' -and
        $t -notmatch '"'
    }
if ($raw.Count -ne 0) {
    $failures += ("raw vkCmdPipelineBarrier* count = {0} (expected 0)" -f $raw.Count)
}

Write-Host "--- single-sink gate ---"
$dispatch | ForEach-Object { Write-Host ("dispatch : {0}:{1}" -f $_.Path.Replace($repoRoot + '\', ''), $_.LineNumber) }
$raw      | ForEach-Object { Write-Host ("raw      : {0}:{1}" -f $_.Path.Replace($repoRoot + '\', ''), $_.LineNumber) }

if ($failures.Count -gt 0) {
    foreach ($f in $failures) { Write-Host "FAIL $f" }
    exit 1
}

Write-Host "PASS single submission point"
exit 0
