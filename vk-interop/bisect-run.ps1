# Bisect runner: run the 720p --frames=1 --loop-file=inf repro and stop at
# crash / rebuild cap / wall-clock timeout, whichever comes first.
# Usage (set $env:VSX_xxx=1 in the same PowerShell process first):
#   & .\bisect-run.ps1 -Tag baseline
param(
    [Parameter(Mandatory=$true)][string]$Tag,
    [int]$Cap = 60,            # max observed core rebuilds (initializing...)
    [int]$TimeoutSec = 60,     # wall-clock limit
    [string]$Vpy = "test/mpv_gpu_video.vpy",
    [string]$Clip = "results/long720p.mkv"
)

$ErrorActionPreference = "Stop"
$root = "E:\code\dlssg-vfi\vk-interop"
$mpv  = "$root\mpv-src\build-interop\mpv.exe"
$log  = "$root\results\bisect-$Tag.log"
if (Test-Path $log) { Remove-Item $log -Force }

# Same environment as 74-mpv-gpu.sh / d9_regress_loop.ps1
$env:VAPOURSYNTH_EXTRA_PLUGIN_PATH = "$root\vs-plugin"
$env:PATH = "C:\msys64\clang64\lib\python3.14\site-packages;C:\msys64\clang64\bin;" + $env:PATH
$env:VSX_DEBUG = "1"

$switches = Get-ChildItem Env: | Where-Object { $_.Name -like 'VSX_*' } |
            ForEach-Object { "$($_.Name)=$($_.Value)" }
"TAG=$Tag SWITCHES=[$($switches -join ', ')]"

$mpvArgs = @(
    "--no-config", "--focus-on=never", "--geometry=4000:3000", "--no-border",
    "--no-audio", "--frames=1", "--loop-file=inf", "--vo=gpu-next",
    "--gpu-api=vulkan", "--hwdec=nvdec",
    "--vf=vapoursynth=$Vpy", $Clip, "--log-file=$log"
)

$t0 = Get-Date
$errFile = "$root\results\bisect-$Tag.err"
$outFile = "$root\results\bisect-$Tag.out"
if (Test-Path $errFile) { Remove-Item $errFile -Force }
if (Test-Path $outFile) { Remove-Item $outFile -Force }
$p = Start-Process -FilePath $mpv -ArgumentList $mpvArgs -WorkingDirectory $root -PassThru `
     -RedirectStandardError $errFile -RedirectStandardOutput $outFile
$stoppedBy = "exit"
$peakVram = 0
$tick = 0

while ($true) {
    Start-Sleep -Milliseconds 150
    $tick++
    $p.Refresh()
    if ($p.HasExited) { $stoppedBy = "process-exit"; break }
    $el = ((Get-Date) - $t0).TotalSeconds
    if ($el -ge $TimeoutSec) { $stoppedBy = "timeout"; break }
    if (Test-Path $log) {
        $c = (Select-String -Path $log -Pattern 'initializing\.\.\.' -AllMatches -ErrorAction SilentlyContinue).Count
        if ($c -ge $Cap) { $stoppedBy = "cap"; break }
    }
    # VRAM guard every ~2 s (leaking variants must not OOM the 10 GB card)
    if (($tick % 13) -eq 0) {
        $mu = nvidia-smi --query-gpu=memory.used --format=csv,noheader,nounits 2>$null
        if ($mu) { $mi = [int]$mu; if ($mi -gt $peakVram) { $peakVram = $mi }
                   if ($mi -gt 8500) { $stoppedBy = "vram-cap"; break } }
    }
}

if (-not $p.HasExited) {
    Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 400
    $p.Refresh()
}
$exitCode = $null
try { if ($p.HasExited) { $exitCode = $p.ExitCode } } catch {}

$elapsed = [int]((Get-Date) - $t0).TotalSeconds

$init = 0; $destroyed = 0; $lastLines = @()
if (Test-Path $log) {
    $txt = Get-Content $log -ErrorAction SilentlyContinue
    $init = ($txt | Select-String -Pattern 'initializing\.\.\.' -AllMatches).Count
    $destroyed = ($txt | Select-String -Pattern 'VS script destroyed' -AllMatches).Count
    $lastLines = $txt | Where-Object { $_.Trim() -ne "" } | Select-Object -Last 6
}

# WER Application/1000 within the last 120 s
$wer = $null
try {
    $evs = Get-WinEvent -FilterHashtable @{LogName='Application'; Id=1000} -MaxEvents 8 -ErrorAction SilentlyContinue
    # only events from THIS run (allow 3 s clock slack), so stale crashes are not misattributed
    $cut = $t0.AddSeconds(-3)
    $ev = $evs | Where-Object { $_.TimeCreated -ge $cut } | Select-Object -First 1
    if ($ev) {
        $pr = $ev.Properties
        $wer = "[$($ev.TimeCreated.ToString('HH:mm:ss'))] app=$($pr[0].Value) module=$($pr[3].Value) code=$($pr[6].Value) offset=$($pr[7].Value)"
    }
} catch {}

# settle: a crashing process can linger a moment while WER finalizes
Start-Sleep -Milliseconds 1500
$resid = Get-Process mpv -ErrorAction SilentlyContinue
$residN = @($resid).Count
if ($residN -gt 0) {
    $resid | Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 800
    $residN2 = @(Get-Process mpv -ErrorAction SilentlyContinue).Count
} else { $residN2 = 0 }

$compute = (nvidia-smi --query-compute-apps=pid,process_name --format=csv,noheader 2>$null) -join " | "

"RESULT tag=$Tag stopped=$stoppedBy exit=$exitCode elapsed=${elapsed}s rebuilds_init=$init destroyed=$destroyed cap=$Cap peakVramMB=$peakVram"
"WER=$wer"
"RESIDUAL_mpv_before=$residN after_kill=$residN2"
"COMPUTE_APPS=[$compute]"
"LASTLINES:"
$lastLines | ForEach-Object { "  $_" }

# plugin stderr diagnostics ([vsx] ...)
if (Test-Path $errFile) {
    $vsx = Get-Content $errFile -ErrorAction SilentlyContinue | Select-String '\[vsx\]'
    "VSX_STDERR_COUNT=$(@($vsx).Count)"
    $vsx | Select-Object -Last 4 | ForEach-Object { "  $($_.Line)" }
    $left = $vsx | Select-String 'left to core|pf_scan|vsxFree|take frame'
    if ($left) { "VSX_LEFT_SAMPLE:"; $left | Select-Object -Last 3 | ForEach-Object { "  $($_.Line)" } }
}
