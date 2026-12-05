<#
.SYNOPSIS
    核对「子模组内的提交」这一层交付，补齐证据门禁无法核验 gitlink 的缺口。

.DESCRIPTION
    引擎基础库（CMCore / CMCoreType / CMMath 等）在 ULRE 中是 git 子模组，父仓库只记录
    gitlink 指针。scripts/ci/check-resource-task-evidence.ps1 对 implementation 任务的
    sources 要求 `git cat-file -e <commit>:<src>` 成功，而 gitlink 指向的是子模组仓库里的
    commit 对象，父仓库对象库中并不存在（实测 git cat-file -e HEAD:CMCore 返回 1），因此
    子模组内路径与 gitlink 本身都无法作为 source 声明。本脚本把这条链拆成可机械复核的四步：

      · 该路径在父仓库指定引用中确为 gitlink（mode 160000）
      · 声明的子模组提交在子模组仓库中存在，且是子模组当前 HEAD
      · 父仓库该引用记录的 gitlink 值 == 声明的子模组提交（指针真的被推进）
      · 声明的子模组提交确实改动了给定的子模组内文件，且 diff 中出现给定正则

    任何一项不满足即 FAIL 且退出码 1；不提供绕过开关。

.PARAMETER Submodule
    子模组相对仓库根的路径，例如 CMCore。

.PARAMETER Commit
    子模组仓库内的提交 SHA（可用前缀）。

.PARAMETER Files
    该提交必须改动的子模组内文件路径（相对子模组根）。

.PARAMETER Pattern
    可选正则，必须出现在该提交对这些文件的 diff 中，用于证明改动内容而非仅文件名。

.PARAMETER ParentRef
    父仓库中核对 gitlink 的引用，缺省 HEAD。

.PARAMETER RepoRoot
    仓库根目录，缺省为本脚本上两级。

.EXAMPLE
    pwsh -NoProfile -File scripts/ci/verify-submodule-commit.ps1 -Submodule CMCore `
        -Commit 0a7f37f -Files inc/hgl/type/Smart.h -Pattern unref_weak
#>

param(
    [Parameter(Mandatory = $true)][string]$Submodule,
    [Parameter(Mandatory = $true)][string]$Commit,
    [string[]]$Files = @(),
    [string]$Pattern = "",
    [string]$ParentRef = "HEAD",
    [string]$RepoRoot = ""
)

$ErrorActionPreference = "Stop"
if ([string]::IsNullOrWhiteSpace($RepoRoot)) {
    $RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
}

$script:fail = 0
function Report-Ok([string]$m) { Write-Host "[PASS] $m" }
function Report-No([string]$m) { Write-Host "[FAIL] $m"; $script:fail++ }

function Invoke-Git {
    param([string]$Dir, [string[]]$GitArgs)
    if ($Dir) { $out = & git -C $Dir @GitArgs 2>&1 } else { $out = & git @GitArgs 2>&1 }
    return [pscustomobject]@{ Code = $LASTEXITCODE; Out = @($out | ForEach-Object { [string]$_ }) }
}

$subDir = Join-Path $RepoRoot $Submodule
if (-not (Test-Path -LiteralPath $subDir)) {
    Report-No "子模组目录不存在：$Submodule"
    Write-Host "verify-submodule-commit：1 项失败"
    exit 1
}
Report-Ok "子模组目录存在：$Submodule"

# ── 1. 父仓库中该路径确为 gitlink ────────────────────────────────────────────
$ls = Invoke-Git $RepoRoot @("ls-tree", $ParentRef, $Submodule)
if ($ls.Code -ne 0 -or $ls.Out.Count -eq 0) {
    Report-No "父仓库 $ParentRef 中不存在路径 $Submodule，无法作为 gitlink 核对"
}
elseif ($ls.Out[0] -notmatch '^160000\s+commit\s+') {
    Report-No "父仓库 $ParentRef 中 $Submodule 不是 gitlink（mode 160000）：'$($ls.Out[0])'"
}
else {
    Report-Ok "父仓库 $ParentRef 记录 $Submodule 为 gitlink"
}

# ── 2. 子模组提交存在、为当前 HEAD，且父仓库指针已推进 ───────────────────────
$exists = Invoke-Git $subDir @("cat-file", "-e", "$Commit^{commit}")
if ($exists.Code -ne 0) {
    Report-No "子模组 $Submodule 中不存在提交 $Commit"
}
else {
    Report-Ok "子模组 $Submodule 中存在提交 $Commit"
    $full = (Invoke-Git $subDir @("rev-parse", $Commit)).Out[0].Trim()
    Report-Ok "完整 SHA：$full"

    $head = (Invoke-Git $subDir @("rev-parse", "HEAD")).Out[0].Trim()
    if ($head -ne $full) {
        Report-No "子模组当前 HEAD($head) 与被核对提交($full) 不一致：验证对象不是当前检出的内容"
    }
    else {
        Report-Ok "子模组 HEAD 即被核对提交"
    }

    Report-Ok "子模组提交时间：$((Invoke-Git $subDir @('log', '-1', '--format=%ct %ci', $full)).Out[0].Trim())"

    $link = Invoke-Git $RepoRoot @("rev-parse", "${ParentRef}:$Submodule")
    if ($link.Code -ne 0) {
        Report-No "父仓库 $ParentRef 无法解析 $Submodule 的 gitlink 值"
    }
    elseif ($link.Out[0].Trim() -ne $full) {
        Report-No "父仓库 $ParentRef 记录的 gitlink($($link.Out[0].Trim())) != 子模组提交($full)"
    }
    else {
        Report-Ok "父仓库 $ParentRef 的 gitlink 指向该子模组提交"
    }

    # ── 3. 该提交确实改动了声明的文件与内容 ─────────────────────────────────
    if ($Files.Count -eq 0) {
        Report-No "未声明 Files：无法证明该提交改了什么"
    }
    else {
        $tree = Invoke-Git $subDir @("diff-tree", "--no-commit-id", "--name-only", "-r", $full)
        $touched = @($tree.Out | ForEach-Object { $_.Trim() } | Where-Object { $_ -ne "" })
        foreach ($f in $Files) {
            if ($touched -notcontains $f) {
                Report-No "子模组提交 $full 未改动声明文件：$f（实际改动：$($touched -join ', ')）"
            }
            else {
                Report-Ok "子模组提交 $full 改动了 $f"
            }
        }

        if ($Pattern -ne "") {
            $showArgs = @("--no-pager", "show", "--format=medium", $full, "--") + $Files
            $show = Invoke-Git $subDir $showArgs
            if (($show.Out -join "`n") -match $Pattern) {
                Report-Ok "diff 中出现声明的特征 '$Pattern'"
            }
            else {
                Report-No "diff 中未出现声明的特征 '$Pattern'：改动内容与结论不符"
            }
        }
    }
}

if ($script:fail -eq 0) {
    Write-Host "verify-submodule-commit：全部核对通过（$Submodule @ $Commit）"
    exit 0
}
Write-Host "verify-submodule-commit：$($script:fail) 项失败"
exit 1
