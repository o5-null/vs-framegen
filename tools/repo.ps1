# 多仓库工作区 dashboard。在仓库根下跑，一次看完所有子仓库状态。
#
# E:\code\dlssg-vfi 下有 6 个独立 git 仓库。这个脚本只做“看”和“批量执行”，
# 不替你决定提交什么——跨仓库改动仍然要分别 commit。
#
# 用法：
#   .\tools\repo.ps1 status
#   .\tools\repo.ps1 fetch
#   .\tools\repo.ps1 pull
#   .\tools\repo.ps1 log -Count 20
#   .\tools\repo.ps1 each "git status --short"
#
# 注意：PS 5.1 / 7 都能跑；只用内置 cmdlet 与 git，不依赖 rg 等外部工具。
# 文件必须是 UTF-8 with BOM，否则 Windows PowerShell 5.1 会按 ANSI 读中文并解析失败。

[CmdletBinding()]
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [ValidateSet('status', 'fetch', 'pull', 'log', 'each')]
    [string]$Command,

    [int]$Count = 5,

    [Parameter(Position = 1)]
    [string]$Cmdline
)

$ErrorActionPreference = 'Stop'

# 仓库根 = 本脚本所在目录的上一级。
# 全部用 script: 前缀：函数体内读裸变量走动态作用域，在 `& script.ps1` 这种调用
# 形式下拿不到脚本变量（实测 PS 5.1 会变成 null）。
$script:Root = Split-Path -Parent (Split-Path -Parent $PSCommandPath)
$script:ReadOnlyRepos = @('mpv-src', 'ngxsdk')
$script:Repos = @('k7sfunc', 'mpv-playkit', 'vsaji', 'k7sfunc-wiki', 'mpv-src', 'ngxsdk')

function Get-RepoPath([string]$Name) {
    Join-Path $script:Root $Name
}

function Test-RepoPresent([string]$Name) {
    Test-Path (Join-Path (Get-RepoPath $Name) '.git')
}

# 跑一条 git 命令，返回文本行。git 的 stderr 也抓，否则报错会被当成“无输出”。
function Invoke-GitText([string]$RepoPath, [string[]]$GitArgs) {
    $lines = & git -C $RepoPath @GitArgs 2>&1
    $code = $LASTEXITCODE
    [pscustomobject]@{ Code = $code; Text = (($lines | Out-String).Trim()) }
}

function Get-RepoState([string]$Name) {
    $path = Get-RepoPath $Name
    $branch = '?'
    $dirty = 0
    $ahead = ''
    $behind = ''

    $r = Invoke-GitText $path @('rev-parse', '--abbrev-ref', 'HEAD')
    if ($r.Code -eq 0 -and $r.Text) { $branch = $r.Text }

    $r = Invoke-GitText $path @('status', '--porcelain')
    if ($r.Text) { $dirty = ($r.Text -split "`n" | Where-Object { $_.Trim() }).Count }

    # ahead/behind 要有个上游才算得出来；没有上游时留空
    $r = Invoke-GitText $path @('rev-parse', '--abbrev-ref', '--symbolic-full-name', '@{u}')
    if ($r.Code -eq 0 -and $r.Text) {
        $c = Invoke-GitText $path @('rev-list', '--left-right', '--count', '@{u}...HEAD')
        # 输出形如 "1<TAB>2"：左边 behind，右边 ahead
        if ($c.Code -eq 0 -and $c.Text -match '^(\d+)\s+(\d+)$') {
            $behind = $Matches[1]
            $ahead = $Matches[2]
        }
    }

    [pscustomobject]@{
        Name   = $Name
        Branch = $branch
        Ahead  = $ahead
        Behind = $behind
        Dirty  = $dirty
        Note   = $(if ($script:ReadOnlyRepos -contains $Name) { '只读上游' } else { '' })
    }
}

switch ($Command) {
    'status' {
        $rows = @()
        foreach ($name in $script:Repos) {
            if (-not (Test-RepoPresent $name)) {
                $rows += [pscustomobject]@{ Repo = $name; Branch = '(missing)'; Ahead = ''; Behind = ''; Dirty = ''; Note = '' }
                continue
            }
            $s = Get-RepoState $name
            $rows += [pscustomobject]@{
                Repo   = $s.Name
                Branch = $s.Branch
                Ahead  = $(if ($s.Ahead -ne '')  { '+' + $s.Ahead } else { '-' })
                Behind = $(if ($s.Behind -ne '') { '-' + $s.Behind } else { '-' })
                Dirty  = $s.Dirty
                Note   = $s.Note
            }
        }
        $rows | Format-Table -AutoSize
    }

    'fetch' {
        foreach ($name in $script:Repos) {
            if (-not (Test-RepoPresent $name)) { continue }
            Write-Host ("==> " + $name) -ForegroundColor Cyan
            Invoke-GitText (Get-RepoPath $name) @('fetch', '--all', '--prune') | Out-Null
        }
    }

    'pull' {
        foreach ($name in $script:Repos) {
            if (-not (Test-RepoPresent $name)) { continue }
            if ($script:ReadOnlyRepos -contains $name) {
                Write-Host ("--> " + $name + " skipped (read-only upstream)") -ForegroundColor DarkGray
                continue
            }
            Write-Host ("==> " + $name) -ForegroundColor Cyan
            # --ff-only：有本地分叉就停下让人看，不自动造 merge commit
            $r = Invoke-GitText (Get-RepoPath $name) @('pull', '--ff-only')
            if ($r.Text) { Write-Host $r.Text }
            if ($r.Code -ne 0) { Write-Host ("!! " + $name + " pull failed (exit " + $r.Code + ")") -ForegroundColor Yellow }
        }
    }

    'log' {
        foreach ($name in $script:Repos) {
            if (-not (Test-RepoPresent $name)) { continue }
            Write-Host ("=== " + $name) -ForegroundColor Cyan
            $r = Invoke-GitText (Get-RepoPath $name) @('log', ('--max-count=' + $Count), '--pretty=format:%h %ad %s', '--date=short')
            if ($r.Text) { Write-Host $r.Text }
        }
    }

    'each' {
        if (-not $Cmdline) { throw 'each needs a command, e.g. .\tools\repo.ps1 each "git status --short"' }
        # 中文提示单独放：上面这句是英文，避免编码问题混进来
        foreach ($name in $script:Repos) {
            if (-not (Test-RepoPresent $name)) { continue }
            Write-Host ("=== " + $name) -ForegroundColor Cyan
            Push-Location (Get-RepoPath $name)
            try {
                # 走 cmd 是为了让 "git status --short" 这类整串被当成一条命令
                & cmd /c $Cmdline 2>&1 | Out-Host
            } finally {
                Pop-Location
            }
        }
    }
}
