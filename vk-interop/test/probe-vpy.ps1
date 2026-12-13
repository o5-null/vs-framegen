# launch mpv from the pack directory so "~~/vs/<vpy>" resolves for --vf (mpv docs: "~~/" maps to
# portable_config when the working directory is the portable config root).
param([string]$Vpy = "MEMC_VFG_NV.vpy", [string]$Media = "E:/code/dlssg-vfi/vk-interop/results/long720p.mkv",
      [string]$Extra = "", [int]$Length = 20, [double]$Start = 2, [string]$Out = "probe-out.txt",
      [string]$Tag = "probe", [string]$Msg = "all=info", [switch]$NoConfig)
$pack = "E:\code\dlssg-vfi\vk-interop\dev\mpv-playkit-resident"
$cfg = "$pack\portable_config"
$vpyPath = "~~/vs/$Vpy"
if ($Extra) { $vpyPath = "${vpyPath}:$Extra" }
$args = @(
    "--vo=gpu-next", "--gpu-api=vulkan", "--hwdec=auto",
    "--msg-level=$Msg", "--no-border", "--focus-on=never", "--geometry=4000:3000",
    "--video-sync=audio", "--ao=null", "--start=$Start", "--length=$Length",
    "--vf=vapoursynth:file=$vpyPath",
    "--log-file=E:\code\dlssg-vfi\vk-interop\results\$Tag.log",
    $Media
)
if ($NoConfig) { $args = @("--no-config") + $args }
Push-Location $cfg
try {
    & "..\mpv.com" @args *>&1 | Out-File -Encoding utf8 "E:\code\dlssg-vfi\vk-interop\results\$Out"
} finally { Pop-Location }
