# 官方 mpv 构建（GitHub shinchiro 20261210）下的长播窗口。
#
# 与 vfg-longplay.ps1 的区别：宿主换成静态链接的官方 mpv.exe（本机自编译的
# 2.0.0.0 构建在本机连退出都会挂死，不能作为验收宿主），其余保持一致：
# 同一份 portable_config、同一批 vs-plugins、同样的 4000:3000 窗口尺寸。
#
# Usage:
#   .\official-mpv-longplay.ps1 -Vpy "_r82_cpu_dlssg.vpy" -Seconds 600 -Tag off-dlssg-cpu-600

param(
    [string]$Media = "E:/code/dlssg-vfi/vk-interop/results/long720p.mkv",
    [string]$Vpy = "_r82_cpu_dlssg.vpy",
    [int]$Seconds = 600,
    [string]$Tag = "off-dlssg-cpu",
    [string]$Msg = "all=info"
)
$ErrorActionPreference = 'Stop'
$pack = "E:\code\dlssg-vfi\vk-interop\dev\mpv-github"
$cfg = "$pack\portable_config"
$results = "E:\code\dlssg-vfi\vk-interop\results"
$log = Join-Path $results "$Tag.mpvlog"
$err = Join-Path $results "$Tag.stderr.log"
$sum = Join-Path $results "$Tag.summary.txt"
$started = Get-Date
$p = Start-Process -FilePath "$pack\mpv.exe" -WorkingDirectory $cfg -PassThru `
    -RedirectStandardError $err -RedirectStandardOutput (Join-Path $results "$Tag.stdout.log") `
    -ArgumentList @(
        "--vo=gpu-next", "--gpu-api=vulkan", "--hwdec=auto",
        "--msg-level=$Msg", "--no-border", "--focus-on=never", "--geometry=4000:3000",
        "--video-sync=audio", "--ao=null", "--loop-file=inf",
        "--log-file=$log",
        "--vf=vapoursynth:file=~~/vs/$Vpy",
        $Media)
$alive = -not $p.WaitForExit($Seconds * 1000)
if ($alive) { & taskkill /PID $p.Id /T /F | Out-Null }
$exit = if ($alive) { $null } else { $p.ExitCode }
$patterns = @('Disabling filter', 'DOUBLE FREE', 'ILLEGAL_ADDRESS', 'access violation', 'abort()', 'assert')
$lines = Get-Content $log -ErrorAction SilentlyContinue
$hits = foreach ($pat in $patterns) {
    $n = ($lines | Select-String -SimpleMatch $pat | Measure-Object).Count
    if ($n) { "$pat x$n" }
}
$pluginWarn = (Get-Content $err -ErrorAction SilentlyContinue |
    Select-String -Pattern '\[vdlssg\] (error|warn)|\[vvfg\] (error|warn)' | Measure-Object).Count
$report = @(
    "tag=$Tag vpy=$Vpy",
    "window=${Seconds}s started=$($started.ToString('HH:mm:ss')) ended=$((Get-Date).ToString('HH:mm:ss'))",
    "alive_at_end=$alive exit_code=$exit",
    "mpv_log_lines=$($lines.Count) crash_signatures=$(if($hits){$hits -join ', '}else{'none'})",
    "plugin_warn_or_error_lines=$pluginWarn",
    "stderr_lines=$((Get-Content $err -ErrorAction SilentlyContinue | Measure-Object).Count)"
)
$report | Set-Content -Path $sum -Encoding utf8
$report | ForEach-Object { Write-Host $_ }
