param(
    [string]$Root = (Join-Path $PSScriptRoot "..\.."),
    [string[]]$Path = @("src", "inc", "CMCore"),
    [switch]$List,
    [switch]$FailOnLegacy
)

$rootFull = [System.IO.Path]::GetFullPath($Root)
$Path = @($Path | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
$files = @()
foreach ($p in $Path) {
    $full = Join-Path $rootFull $p
    if (Test-Path $full) {
        if (Test-Path $full -PathType Leaf) {
            $files += Get-Item $full
        } else {
            $files += Get-ChildItem $full -Recurse -File -Include *.h,*.hpp,*.cpp,*.cc | Where-Object {
                $_.FullName -notmatch "\\TexConv\\" -and $_.FullName -notmatch "\\build\\"
            }
        }
    }
}

$legacyPattern = '\b(?:G|M|F)?Log(?:Verbose|Debug|Info|Notice|Warning|Error|Fatal)\s*\('
$formatPattern = '\b(?:G|M|F)?Log(?:Verbose|Debug|Info|Notice|Warning|Error|Fatal)F\s*\('
$u8Pattern = '\bu8"'

$legacy = @()
$newf = @()
$u8 = @()

foreach ($f in $files) {
    $lineNo = 0
    foreach ($line in [System.IO.File]::ReadLines($f.FullName)) {
        $lineNo++
        if ($line -match $legacyPattern -and $line -match '%[0-9\.\-\+ #]*[diuoxXfFeEgGaAcspn%]') {
            $legacy += [pscustomobject]@{ File = $f.FullName.Substring($rootFull.Length).TrimStart('\'); Line = $lineNo; Text = $line.Trim() }
        }
        if ($line -match $formatPattern) {
            $newf += [pscustomobject]@{ File = $f.FullName.Substring($rootFull.Length).TrimStart('\'); Line = $lineNo; Text = $line.Trim() }
        }
        if ($line -match $legacyPattern -and $line -match $u8Pattern) {
            $u8 += [pscustomobject]@{ File = $f.FullName.Substring($rootFull.Length).TrimStart('\'); Line = $lineNo; Text = $line.Trim() }
        }
    }
}

Write-Host ("scanned files: {0}" -f $files.Count)
Write-Host ("legacy printf-style log lines: {0}" -f $legacy.Count)
Write-Host ("C++20 format log lines:       {0}" -f $newf.Count)
Write-Host ("legacy u8 literal log lines:  {0}" -f $u8.Count)

if ($List) {
    if ($legacy.Count -gt 0) {
        Write-Host "`n--- legacy printf-style ---"
        $legacy | ForEach-Object { "{0}:{1}: {2}" -f $_.File, $_.Line, $_.Text }
    }
    if ($u8.Count -gt 0) {
        Write-Host "`n--- legacy u8 literals ---"
        $u8 | ForEach-Object { "{0}:{1}: {2}" -f $_.File, $_.Line, $_.Text }
    }
}

if ($FailOnLegacy -and ($legacy.Count -gt 0 -or $u8.Count -gt 0)) {
    exit 1
}
exit 0
