#Requires -Version 5.1
<#
.SYNOPSIS
  vk-interop 本地编译一键脚本：从本仓库源码构建 mpv / vsxexport / 引擎 / FFmpeg / VapourSynth，
  并把产物同步到本地测试包 dev\mpv-playkit-resident。

.DESCRIPTION
  路径全部由脚本自身位置推导（脚本搬到哪就用哪，不再依赖写死的 work/vk-interop）。
  工具链：
    mpv / vsxexport / ffmpeg  → MSYS2 CLANG64（C:\msys64），经由 env.sh
    engines（vdlssg 等）        → MSVC vcvars64 + NGX SDK + CUDA（vs-dlssg\src\build.bat）
  构建都是长任务，输出实时打到控制台，同时存一份到 logs\。

.PARAMETER Target
  mpv        重建 mpv-src\build-interop（meson+ninja）
  vsxexport  重建 vs-plugin\vsxexport.dll
  engines    重建 vs-dlssg\bin 下的 vdlssg / vvfg / vxessfg / vfsr4 / vanr
  ffmpeg     重建 prefix\ 下的 FFmpeg（PR #24316）
  vs         重建 vs-build82（带 GPU 驻留补丁的 VapourSynth R82）
  all        mpv + vsxexport + engines（日常最常用）
  list       只列目标与工具链状态，不构建

.PARAMETER Clean
  构建前先删掉对应构建目录（mpv → build-interop，engines → vs-dlssg\obj）。

.PARAMETER NoSync
  不做产物同步，只编译。

.PARAMETER DryRun
  只打印将要执行的命令，不真正构建（用来检查环境）。

.EXAMPLE
  .\build.ps1                 # 重建 mpv 并同步到 dev 包
  .\build.ps1 -Target all     # mpv + vsxexport + 引擎
  .\build.ps1 -Target list    # 看工具链是否齐全
  .\build.ps1 -Target mpv -Clean -DryRun
#>
[CmdletBinding()]
param(
    [ValidateSet('mpv', 'vsxexport', 'engines', 'ffmpeg', 'vs', 'all', 'list')]
    [string]$Target = 'mpv',
    [switch]$Clean,
    [switch]$NoSync,
    [switch]$DryRun,
    [int]$Jobs = 8
)

$ErrorActionPreference = 'Stop'

# 根 = 本脚本所在目录；所有相对路径都从这里展开
$Root    = Split-Path -Parent $MyInvocation.MyCommand.Path
$Pack    = Join-Path $Root 'dev\mpv-playkit-resident'
$LogDir  = Join-Path $Root 'logs'
$Bash    = 'C:\msys64\usr\bin\bash.exe'
$Clang   = 'C:\msys64\clang64\bin\clang.exe'
$Vcvars  = 'C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat'
$RepoRoot = Split-Path -Parent $Root
$NgxSdk  = Join-Path $RepoRoot 'ngxsdk'
$EngSrc  = Join-Path $RepoRoot 'vs-dlssg'   # 引擎源码不在 vk-interop 内
$VsSrc   = Join-Path $Root 'vs-src'
$VsBuild = Join-Path $Root 'vs-build82'
$VsPrefix = Join-Path $Root 'prefix-vs82'

function ConvertTo-Posix([string]$Path) {
    # E:\code\x → /e/code/x
    $p = $Path -replace '\\', '/'
    if ($p -match '^([A-Za-z]):(.*)$') { $p = '/' + $Matches[1].ToLower() + $Matches[2] }
    return $p
}

$RootPosix = ConvertTo-Posix $Root

function Write-Head([string]$Text) {
    Write-Host ''
    Write-Host "=== $Text ===" -ForegroundColor Cyan
}

function Invoke-BuildStep {
    param([string]$Name, [string]$Exe, [string[]]$ArgList)

    Write-Head $Name
    $shown = "$Exe  " + ($ArgList -join ' ')
    Write-Host $shown -ForegroundColor DarkGray
    if ($DryRun) { return }

    New-Item -ItemType Directory -Force -Path $LogDir | Out-Null
    $log = Join-Path $LogDir ("{0}-{1}.log" -f $Name, (Get-Date -Format 'yyyyMMdd-HHmmss'))
    Write-Host "log: $log" -ForegroundColor DarkGray

    # PowerShell 5.1 的 Tee-Object 把 -FilePath 和 -Variable 分在不同参数集，
    # 一起传会 "Parameter set cannot be resolved"；失败时统一从日志取尾巴。
    # 原生程序的 stderr（clang 警告）在 ErrorActionPreference=Stop 下会变成
    # 终止性错误，调用的这段时间临时改回 Continue。
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    & $Exe @ArgList 2>&1 | Tee-Object -FilePath $log | ForEach-Object { $_ }
    $ErrorActionPreference = $prevEap
    if ($LASTEXITCODE -ne 0) {
        Write-Host "构建失败（exit $LASTEXITCODE）：$Name" -ForegroundColor Red
        Get-Content $log -Tail 40 | ForEach-Object { Write-Host $_ }
        throw "build step failed: $Name"
    }
    Write-Host "ok: $Name" -ForegroundColor Green
}

# ── 各目标命令 ─────────────────────────────────────────────────────────────

function Get-MpvArgs {
    $clean = if ($Clean) { 'rm -rf build-interop && ' } else { '' }
    $script = @"
cd '$RootPosix/mpv-src' && ${clean} \
if [ -f build-interop/build.ninja ]; then \
  ninja -j$Jobs -C build-interop; \
else \
  meson setup build-interop --prefix='$RootPosix/prefix' \
    --pkg-config-path='$RootPosix/prefix/lib/pkgconfig' \
    -Dlibmpv=true -Dd3d11=enabled -Dvulkan=enabled -Dshaderc=enabled \
    -Dvapoursynth=enabled -Dbuildtype=release && ninja -j$Jobs -C build-interop; \
fi
"@
    @('-lc', $script)
}

function Get-VsxExportArgs {
    $inc = 'C:/msys64/clang64/lib/python3.14/site-packages/vapoursynth/include'
    $script = @"
cd '$RootPosix' && \
clang -O2 -shared -std=c11 -DUNICODE -D_UNICODE \
  -I'$inc' -I'$RootPosix/vs-plugin' \
  -o '$RootPosix/vs-plugin/vsxexport.dll' \
  '$RootPosix/vs-plugin/vsxexport.c' \
  -lvapoursynth -lvulkan-1 \
  -Wl,--out-implib,'$RootPosix/vs-plugin/libvsxexport.dll.a'
"@
    @('-lc', $script)
}

function Get-EnginesArgs {
    $bat = Join-Path $EngSrc 'src\build.bat'
    @('/c', "`"$bat`"")
}

# ── 产物同步到 dev 包 ─────────────────────────────────────────────────────

$SyncFiles = @{
    mpv        = @(
        @{ Src = 'mpv-src\build-interop\mpv.exe';         Dst = 'mpv.exe' }
        @{ Src = 'mpv-src\build-interop\mpv.com';         Dst = 'mpv.com' }
        @{ Src = 'mpv-src\build-interop\libmpv-2.dll';    Dst = 'libmpv-2.dll' }
    )
    vsxexport  = @(
        @{ Src = 'vs-plugin\vsxexport.dll'; Dst = 'vs-plugins\vsxexport.dll' }
        @{ Src = 'vs-plugin\vsxexport.dll'; Dst = 'Lib\site-packages\vapoursynth\plugins\vsxexport.dll' }
    )
    engines    = @(
        @{ Src = 'vs-dlssg\bin\vdlssg.dll';        Dst = 'vs-plugins\vdlssg.dll' }
        @{ Src = 'vs-dlssg\bin\vvfg.dll';          Dst = 'vs-plugins\vvfg.dll' }
        @{ Src = 'vs-dlssg\bin\vxessfg.dll';       Dst = 'vs-plugins\vxessfg.dll' }
        @{ Src = 'vs-dlssg\bin\vfsr4.dll';         Dst = 'vs-plugins\vfsr4.dll' }
        @{ Src = 'vs-dlssg\bin\dlssg_kernels.cubin'; Dst = 'vs-plugins\dlssg_kernels.cubin' }
        @{ Src = 'vs-dlssg\bin\vsgpu_kernels.cubin'; Dst = 'vs-plugins\vsgpu_kernels.cubin' }
        @{ Src = 'vs-dlssg\bin\vsgpucopy.dll';     Dst = 'vs-plugins\vsgpucopy.dll' }
    )
    ffmpeg     = @(
        @{ Src = 'prefix\bin\avcodec-63.dll';   Dst = '' }
        @{ Src = 'prefix\bin\avdevice-63.dll';  Dst = '' }
        @{ Src = 'prefix\bin\avfilter-12.dll';  Dst = '' }
        @{ Src = 'prefix\bin\avformat-63.dll';  Dst = '' }
        @{ Src = 'prefix\bin\avutil-61.dll';    Dst = '' }
        @{ Src = 'prefix\bin\swresample-7.dll'; Dst = '' }
        @{ Src = 'prefix\bin\swscale-10.dll';   Dst = '' }
    )
    vs         = @(
        @{ Src = 'vs-build82\libvapoursynth.dll';           Dst = 'libvapoursynth.dll' }
        @{ Src = 'vs-build82\libvapoursynthfilters.dll';    Dst = 'libvapoursynthfilters.dll' }
        @{ Src = 'vs-build82\libvapoursynthfilters_avx2.dll'; Dst = 'libvapoursynthfilters_avx2.dll' }
        @{ Src = 'vs-build82\libvapoursynthfilters_zn4.dll'; Dst = 'libvapoursynthfilters_zn4.dll' }
        # 包是走 Python 模块载入 VS 核心的（vapoursynth.pyd -> 同目录的 libvapoursynth.dll），
        # 只同步包根目录会让测试继续用旧核心，所以 site-packages 下的副本一起同步。
        @{ Src = 'vs-build82\libvapoursynth.dll';           Dst = 'Lib\site-packages\vapoursynth\libvapoursynth.dll' }
        @{ Src = 'vs-build82\libvapoursynthfilters.dll';    Dst = 'Lib\site-packages\vapoursynth\libvapoursynthfilters.dll' }
        @{ Src = 'vs-build82\libvapoursynthfilters_avx2.dll'; Dst = 'Lib\site-packages\vapoursynth\libvapoursynthfilters_avx2.dll' }
        @{ Src = 'vs-build82\libvapoursynthfilters_zn4.dll'; Dst = 'Lib\site-packages\vapoursynth\libvapoursynthfilters_zn4.dll' }
    )
}

# 引擎子目录（模型/运行时包）：整目录镜像
$SyncDirs = @(
    @{ Src = 'vs-dlssg\bin\dlss45';  Dst = 'vs-plugins\dlss45' }
    @{ Src = 'vs-dlssg\bin\vfg';     Dst = 'vs-plugins\vfg' }
    @{ Src = 'vs-dlssg\bin\xessfg';  Dst = 'vs-plugins\xessfg' }
    @{ Src = 'vs-dlssg\bin\fsr4';    Dst = 'vs-plugins\fsr4' }
)

function Resolve-Asset([string]$Rel) {
    # 产物既有 vk-interop 内的（mpv-src / vs-plugin / prefix / vs-build82），
    # 也有仓库根下的（vs-dlssg）；按顺序找第一个存在的。
    foreach ($base in @($Root, $RepoRoot)) {
        $p = Join-Path $base $Rel
        if (Test-Path $p) { return $p }
    }
    return $null
}

function Sync-Target([string]$Name) {
    if ($NoSync) { Write-Host '跳过同步（-NoSync）' -ForegroundColor DarkGray; return }
    if (-not (Test-Path $Pack)) {
        Write-Host "测试包不存在，跳过同步：$Pack" -ForegroundColor Yellow
        return
    }

    Write-Head "同步产物 → $Pack"
    $copied = 0
    foreach ($item in @($SyncFiles[$Name])) {
        if (-not $item) { continue }
        $src = Resolve-Asset $item.Src
        if (-not $src) { Write-Host "缺件，跳过：$($item.Src)" -ForegroundColor Yellow; continue }
        $dst = if ($item.Dst) { Join-Path $Pack $item.Dst } else { Join-Path $Pack (Split-Path $item.Src -Leaf) }
        try {
            Copy-Item -Force $src $dst
            $h = (Get-FileHash $src -Algorithm SHA256).Hash.Substring(0, 16)
            Write-Host ("  {0,-28} {1,10} B  {2}" -f $item.Src, (Get-Item $src).Length, $h)
            $copied++
        } catch {
            Write-Host "  复制失败（mpv 是否在运行？）：$($item.Src) — $($_.Exception.Message)" -ForegroundColor Red
        }
    }

    if ($Name -eq 'engines') {
        foreach ($d in $SyncDirs) {
            $src = Resolve-Asset $d.Src
            if (-not $src) { continue }
            $dst = Join-Path $Pack $d.Dst
            robocopy $src $dst /MIR /NFL /NDL /NJH /NJS /NP | Out-Null
            Write-Host ("  {0,-28} (目录镜像)" -f $d.Src)
            $copied++
        }
    }
    Write-Host "同步完成：$copied 项" -ForegroundColor Green
}

# ── 环境自检 ─────────────────────────────────────────────────────────────

function Test-Toolchain {
    $rows = @(
        @{ Name = '根目录';            Path = $Root;    Ok = (Test-Path $Root) }
        @{ Name = 'MSYS2 bash';        Path = $Bash;    Ok = (Test-Path $Bash) }
        @{ Name = 'CLANG64 clang';     Path = $Clang;   Ok = (Test-Path $Clang) }
        @{ Name = 'MSVC vcvars64';     Path = $Vcvars;  Ok = (Test-Path $Vcvars) }
        @{ Name = 'NGX SDK';           Path = $NgxSdk;  Ok = (Test-Path (Join-Path $NgxSdk 'include\nvsdk_ngx.h')) }
        @{ Name = 'mpv 源码';          Path = (Join-Path $Root 'mpv-src\meson.build'); Ok = (Test-Path (Join-Path $Root 'mpv-src\meson.build')) }
        @{ Name = 'vsxexport 源码';    Path = (Join-Path $Root 'vs-plugin\vsxexport.c'); Ok = (Test-Path (Join-Path $Root 'vs-plugin\vsxexport.c')) }
        @{ Name = 'vs-dlssg build.bat'; Path = (Join-Path $EngSrc 'src\build.bat'); Ok = (Test-Path (Join-Path $EngSrc 'src\build.bat')) }
        @{ Name = '测试包 dev/';       Path = $Pack;    Ok = (Test-Path $Pack) }
    )
    foreach ($r in $rows) {
        $mark = if ($r.Ok) { 'ok  ' } else { 'MISS' }
        $color = if ($r.Ok) { 'Green' } else { 'Red' }
        Write-Host ("  [{0}] {1,-18} {2}" -f $mark, $r.Name, $r.Path) -ForegroundColor $color
    }
}

# ── 主流程 ───────────────────────────────────────────────────────────────

Write-Host "vk-interop 本地编译" -ForegroundColor Cyan
Write-Host "  根目录 : $Root"
Write-Host "  测试包 : $Pack"
Write-Host "  目标   : $Target"
if ($DryRun) { Write-Host "  模式   : DryRun（只打印命令）" -ForegroundColor Yellow }

if ($Target -eq 'list') {
    Test-Toolchain
    Write-Host ''
    Write-Host '目标：mpv | vsxexport | engines | ffmpeg | vs | all'
    return
}

$env:MSYSTEM = 'CLANG64'
$env:JOBS = "$Jobs"

switch ($Target) {
    'mpv' {
        Invoke-BuildStep 'mpv' $Bash (Get-MpvArgs)
        if (-not $DryRun) { Sync-Target 'mpv' }
    }
    'vsxexport' {
        Invoke-BuildStep 'vsxexport' $Bash (Get-VsxExportArgs)
        if (-not $DryRun) { Sync-Target 'vsxexport' }
    }
    'engines' {
        if ($Clean) { Remove-Item -Recurse -Force (Join-Path $EngSrc 'obj') -ErrorAction SilentlyContinue }
        Invoke-BuildStep 'engines' 'cmd.exe' (Get-EnginesArgs)
        if (-not $DryRun) { Sync-Target 'engines' }
    }
    'ffmpeg' {
        Invoke-BuildStep 'ffmpeg' $Bash @('-lc', "cd '$RootPosix' && source ./env.sh && bash 02-ffmpeg.sh")
        if (-not $DryRun) { Sync-Target 'ffmpeg' }
    }
    'vs' {
        Invoke-BuildStep 'vs-setup' $Bash @('-lc', "cd '$RootPosix' && source ./env.sh && bash 43-vs-configure.sh")
        Invoke-BuildStep 'vs-install' $Bash @('-lc', "cd '$RootPosix' && source ./env.sh && bash 45-vs-install.sh")
        if (-not $DryRun) { Sync-Target 'vs' }
    }
    'all' {
        Invoke-BuildStep 'mpv' $Bash (Get-MpvArgs)
        Invoke-BuildStep 'vsxexport' $Bash (Get-VsxExportArgs)
        Invoke-BuildStep 'engines' 'cmd.exe' (Get-EnginesArgs)
        if (-not $DryRun) {
            Sync-Target 'mpv'
            Sync-Target 'vsxexport'
            Sync-Target 'engines'
        }
    }
}

Write-Host ''
Write-Host '完成。播放验证看日志里的 GPU path enabled / resident frame，' -ForegroundColor Cyan
Write-Host '且不应出现 vsxexport plugin not loaded 或 HW-downloading。' -ForegroundColor Cyan
