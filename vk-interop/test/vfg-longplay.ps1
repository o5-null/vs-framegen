# 5-minute long-play crash repro for the VapourSynth frame-generation chains (task 3).
#
# Plays the given file on a VapourSynth chain through gpu-next, keeps it looping for the whole window,
# then reports whether mpv survived, how far playback got, and which crash signatures the log carries
# (Disabling filter, the abort() family, and the two guards added in dispatch.cpp / vfg_session.cpp).
#
# Only this script's own mpv process tree is killed; never "taskkill /IM mpv.exe".
#
# Usage:
#   .\vfg-longplay.ps1                                  # 300 s, VFG chain, 720p SDR clip
#   .\vfg-longplay.ps1 -Vpy MEMC_DLSSG_NV.vpy -Seconds 300 -Tag dlssg-long
#   .\vfg-longplay.ps1 -Media E:\code\dlssg-vfi\测试数据\hdr10.mkv -Seconds 120 -Tag vfg-hdr-long
param(
    [string]$Media = "E:/code/dlssg-vfi/vk-interop/results/long720p.mkv",
    [string]$Vpy = "MEMC_VFG_NV.vpy",
    [int]$Seconds = 300,
    [string]$Tag = "vfg-longplay",
    [string]$Msg = "all=info"
)

$ErrorActionPreference = 'Stop'
$pack = "E:\code\dlssg-vfi\vk-interop\dev\mpv-playkit-resident"
$cfg = "$pack\portable_config"
$results = "E:\code\dlssg-vfi\vk-interop\results"
$log = Join-Path $results "$Tag.log"
$sum = Join-Path $results "$Tag.summary.txt"
$vpyPath = "~~/vs/$Vpy"

$mpvArgs = @(
    "--vo=gpu-next", "--gpu-api=vulkan", "--hwdec=auto",
    "--msg-level=$Msg", "--no-border", "--focus-on=never", "--geometry=4000:3000",
    "--video-sync=audio", "--ao=null",
    # A short clip still fills the window: playback restarts at EOF instead of ending early.
    "--loop-file=inf",
    "--vf=vapoursynth:file=$vpyPath",
    "--log-file=$log",
    $Media
)

Write-Host "[longplay] tag=$Tag media=$Media vpy=$Vpy window=${Seconds}s"
$p = Start-Process -FilePath "$pack\mpv.exe" -WorkingDirectory $cfg -ArgumentList $mpvArgs -PassThru

# Wall-clock window plus a generous stop margin; a hang is itself a result, not a reason to wait.
$deadline = (Get-Date).AddSeconds($Seconds + 30)
while (-not $p.HasExited -and (Get-Date) -lt $deadline) {
    Start-Sleep -Seconds 5
    $p.Refresh()
}
$aliveAtEnd = -not $p.HasExited
$exitCode = if ($p.HasExited) { $p.ExitCode } else { $null }
if ($aliveAtEnd) {
    Write-Host "[longplay] still running after ${Seconds}s; stopping PID $($p.Id) tree"
    & taskkill /PID $p.Id /T /F | Out-Null
    Start-Sleep -Seconds 2
}

$patterns = @(
    'Disabling filter',
    'DOUBLE FREE',
    'ILLEGAL_ADDRESS',
    'access violation',
    'Assertion failed',
    'terminate called',
    'std::terminate',
    '[vvfg] parallelRows',
    'dispatch: worker thread',
    'dispatch: notify callback',
    'NGX 0x',
    '[vdlssg] error',
    '[vvfg] error'
)
$hits = @()
$lastPlayback = @()
$voLines = @()
if (Test-Path $log) {
    foreach ($pat in $patterns) {
        $n = @(Select-String -Path $log -SimpleMatch $pat -ErrorAction SilentlyContinue).Count
        if ($n -gt 0) { $hits += ("{0} x{1}" -f $pat, $n) }
    }
    $lastPlayback = @(Select-String -Path $log -Pattern 'AV:|vapoursynth.*frame|\[vvfg\]' -ErrorAction SilentlyContinue |
        Select-Object -Last 8 | ForEach-Object { $_.Line.Trim() })
    $voLines = @(Select-String -Path $log -Pattern 'VO: \[gpu-next\]|reconfig to|\[vo/gpu-next\]' -ErrorAction SilentlyContinue |
        Select-Object -Last 4 | ForEach-Object { $_.Line.Trim() })
}

$report = @()
$report += "tag: $Tag"
$report += "media: $Media"
$report += "vpy: $Vpy"
$report += "window_seconds: $Seconds"
$report += "survived_window: $aliveAtEnd"
$report += "exit_code: $exitCode"
$report += "crash_or_error_signatures: $(if ($hits.Count) { $hits -join '; ' } else { 'none' })"
$report += "vo_lines:"
$voLines | ForEach-Object { $report += "  $_" }
$report += "tail:"
$lastPlayback | ForEach-Object { $report += "  $_" }
$report | Set-Content -Encoding UTF8 $sum
$report | ForEach-Object { Write-Host $_ }
Write-Host "[longplay] summary: $sum"
