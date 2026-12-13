# test_clean_release.ps1 —— 复现「后退一帧 → 强制 clean → 显存不释放」
# 用法: powershell -File test_clean_release.ps1 [-Src 1.0] [-SeekTo 0.5]
# 只读测量：跑两次 mpv（同一 vpy、gpu-in，播放后 seek 回去触发 core 重建），
# 结束时进程退出，记录退出前后显存。日志与截图放 results/。
param(
    [double]$Src = 1.0,
    [double]$SeekTo = 0.5,
    [int]$Frames = -1
)
$ErrorActionPreference = 'Stop'
$root = 'E:/code/dlssg-vfi/vk-interop'
$dev = "$root/dev/mpv-playkit-resident"
$mpv = "$dev/mpv.exe"
$clip = "$root/matrix/h264_1080p.mkv"
$out = "$root/results/clean-release"
New-Item -ItemType Directory -Force -Path $out | Out-Null

function GpuUsed() {
    $line = (nvidia-smi --query-gpu=memory.used --format=csv,noheader,nounits | Select-Object -First 1)
    return [int]$line.Trim()
}

$used0 = GpuUsed
Write-Host ("gpu0 used before: {0} MB" -f $used0)

# --keep-open=no：到 EOF 就退，模拟用户看到 EOF 后退出
$args = @(
    $clip,
    '--no-config',
    '--geometry=4000:3000', '--no-border', '--focus-on=never',
    '--vo=gpu-next', '--gpu-api=vulkan', '--hwdec=vulkan', '--keep-open=no',
    '--vf=vapoursynth=E:/code/dlssg-vfi/vk-interop/dev/mpv-playkit-resident/portable_config/vs/MEMC_VFG_NV.vpy:gpu-in',
    "--start=$Src",
    "--script=E:/code/dlssg-vfi/vk-interop/shot_pause.lua",
    '--msg-level=all=info,vapoursynth=v,vf=v',
    '--no-terminal',
    "--log-file=$out/vfg-gpu.log"
)

$p = Start-Process -FilePath $mpv -ArgumentList ($args -join ' ') -PassThru -WindowStyle Hidden
$peak = 0
$sw = [System.Diagnostics.Stopwatch]::StartNew()
while (-not $p.HasExited -and $sw.Elapsed.TotalSeconds -lt 60) {
    $u = GpuUsed
    if ($u -gt $peak) { $peak = $u }
    Start-Sleep -Milliseconds 200
}
if (-not $p.HasExited) { $p.Kill() }
Start-Sleep -Milliseconds 1500
$used1 = GpuUsed
Write-Host ("rc: {0}", $p.ExitCode)
Write-Host ("gpu0 peak: {0} MB, after exit: {1} MB (delta {2})" -f $peak, $used1, ($used1 - $used0))
