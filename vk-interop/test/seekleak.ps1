# seekleak.ps1 - run the resident mpv package with periodic seeks and sample VRAM.
# NOTE: Windows PowerShell 5.1 reads BOM-less files as ANSI, so keep this file ASCII-only.
# Usage:
#   .\seekleak.ps1 -Name plain -Media <mkv> -Seeks 8
#   .\seekleak.ps1 -Name vfg   -Media <mkv> -Vf "~~/vs/MEMC_VFG_NV.vpy" -Seeks 6
#   -Capture        start mpv.com and keep stdout/stderr (plugin fprintf(stderr) visible)
#   -MaxSeconds N   hard cap, then kill (default 240)
#   -Env @{K=V}     temporary env vars for the mpv process (diagnostic switches)
param(
    [Parameter(Mandatory = $true)][string]$Name,
    [Parameter(Mandatory = $true)][string]$Media,
    [string]$Vf = "",
    [int]$Seeks = 8,
    [double]$Interval = 1.2,
    [double]$Warm = 10,
    [double]$Tail = 4,
    [switch]$Capture,
    [int]$MaxSeconds = 240,
    [string]$EnvList = "",
    [string]$MsgLevel = "all=info",
[switch]$NoConfig,
    [int]$SampleMs = 400,
    [string]$Pack = "E:\code\dlssg-vfi\vk-interop\dev\mpv-playkit-resident"
)

$ErrorActionPreference = "Stop"
$pack = $Pack
$lua = "E:\code\dlssg-vfi\vk-interop\test\seekleak.lua"
$outDir = "E:\code\dlssg-vfi\vk-interop\results\seekleak"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null

$log = Join-Path $outDir "$Name-mpv.log"
$csv = Join-Path $outDir "$Name-vram.csv"
$stderrFile = Join-Path $outDir "$Name-stderr.txt"
$stdoutFile = Join-Path $outDir "$Name-stdout.txt"
Remove-Item $log, $csv, $stderrFile, $stdoutFile -ErrorAction SilentlyContinue

$mpvArgs = @(
    $Media,
    "--focus-on=never", "--geometry=4000:3000", "--no-border",
    "--keep-open=yes", "--no-input-builtin-bindings",
    "--audio=no",
    "--script=$lua",
    "--script-opts=seekleak-n=$Seeks,seekleak-interval=$Interval,seekleak-warm=$Warm,seekleak-tail=$Tail",
    "--log-file=$log",
    "--msg-level=$MsgLevel"
)
if ($Vf) { $mpvArgs += "--vf=vapoursynth=$Vf" }
# -NoConfig: skip portable_config/mpv.conf entirely (profiles, interpolation, auto_profiles and the
# k7f Lua that swaps the vpy on its own). One variable to blame at a time.
if ($NoConfig) { $mpvArgs += "--no-config" }

$saved = @{}
$Env = @{}
foreach ($pair in ($EnvList -split "," | Where-Object { $_ })) {
    $kv = $pair -split "=", 2
    $Env[$kv[0]] = $kv[1]
}
foreach ($k in $Env.Keys) {
    $saved[$k] = [Environment]::GetEnvironmentVariable($k, "Process")
    [Environment]::SetEnvironmentVariable($k, [string]$Env[$k], "Process")
}

"start $(Get-Date -Format 'HH:mm:ss.fff') with: $($mpvArgs -join ' ')" | Out-File $csv -Encoding utf8
if ($Env.Count) { "env: $($Env.Keys | ForEach-Object { "$_=$($Env[$_])" })" | Add-Content $csv }

if ($Capture) {
    # mpv.exe is a GUI subsystem binary, but Start-Process redirection still gives it a
    # valid stderr handle, so plugin fprintf(stderr) lands in the file. Do NOT use
    # mpv.com here: its grandchild mpv.exe inherits the pipe and a hung mpv keeps
    # Start-Process waiting on pipe EOF (measured).
    $p = Start-Process -FilePath (Join-Path $pack "mpv.exe") -ArgumentList $mpvArgs `
        -WorkingDirectory $pack -PassThru `
        -RedirectStandardError $stderrFile -RedirectStandardOutput $stdoutFile
} else {
    $p = Start-Process -FilePath (Join-Path $pack "mpv.exe") -ArgumentList $mpvArgs `
        -WorkingDirectory $pack -PassThru
}

$samples = New-Object System.Collections.Generic.List[string]
$t0 = Get-Date
$killed = $false
while (-not $p.HasExited -and ((Get-Date) - $t0).TotalSeconds -lt $MaxSeconds) {
    $line = (nvidia-smi --query-gpu=index,memory.used --format=csv,noheader,nounits) -join ";"
    $procMiB = -1; $sharedMiB = -1; $wsMiB = -1; $adapterMiB = -1; $procAdapter = -1
    try {
        # CIM perf classes: much faster than Get-Counter, so the 400 ms cadence holds.
        $pm = Get-CimInstance Win32_PerfFormattedData_GPUPerformanceCounters_GPUProcessMemory -ErrorAction Stop
        $mine = $pm | Where-Object { $_.Name -like "$pw*" }
        if ($mine) {
            $procMiB = [math]::Round((($mine | Measure-Object DedicatedUsage -Sum).Sum) / 1MB, 1)
            $sharedMiB = [math]::Round((($mine | Measure-Object SharedUsage -Sum).Sum) / 1MB, 1)
        }
        $am = Get-CimInstance Win32_PerfFormattedData_GPUPerformanceCounters_GPUAdapterMemory -ErrorAction Stop
        $adapterMiB = [math]::Round((($am | Measure-Object DedicatedUsage -Maximum).Maximum) / 1MB, 1)
        # mpv 自己进程的 Adapter 级 DedicatedUsage：驱动在进程退出/重置后才归还的
        # 外部内存（CUDA 导入、导出句柄）算在这里，而进程级计数会提前掉下来。
        $amMine = $am | Where-Object { $_.Name.StartsWith("pid_$($p.Id)_") }
        if ($amMine) {
            $procAdapter = [math]::Round((($amMine | Measure-Object DedicatedUsage -Maximum).Maximum) / 1MB, 1)
        }
        $wsMiB = [math]::Round($p.WorkingSet64 / 1MB, 1)
    } catch { }
    $t = ((Get-Date) - $t0).TotalSeconds
    $samples.Add(("{0:F1}`t{1}`t{2}`t{3}`t{4}`t{5}`t{6}" -f $t, $line, $procMiB, $sharedMiB, $wsMiB, $adapterMiB, $procAdapter))
    Start-Sleep -Milliseconds $SampleMs
}
if (-not $p.HasExited) { $killed = $true; Stop-Process -Id $p.Id -Force }

foreach ($k in $saved.Keys) { [Environment]::SetEnvironmentVariable($k, $saved[$k], "Process") }

$samples | Out-File $csv -Append -Encoding utf8

# summary: last sample of each whole second
"`n== $Name : per-second VRAM (sec  GPU0_MiB  GPU1_MiB  mpv_dedicated  mpv_shared  mpv_ws  adapter_dedicated  mpv_adapter)$(if ($killed) {'  [KILLED: process did not exit]'}) =="
$last = @{}
foreach ($s in $samples) {
    $parts = $s -split "`t"
    $t = [double]$parts[0]
    $mem = $parts[1] -split ";"
    $last[[math]::Floor($t)] = @($mem[0], $mem[1], $parts[2], $parts[3], $parts[4], $parts[5], $parts[6])
}
$last.Keys | Sort-Object | ForEach-Object {
    $m = $last[$_]
    "{0,4}`t{1,6}`t{2,6}`t{3,10}`t{4,9}`t{5,9}`t{6,10}`t{7,10}" -f $_, $m[0], $m[1], $m[2], $m[3], $m[4], $m[5], $m[6]
}
if ($Capture -and (Test-Path $stderrFile)) {
    "`n== $Name : stderr tail 40 =="
    Get-Content $stderrFile -Tail 40
}
