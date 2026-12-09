#!/usr/bin/env bash
# 诊断 VSScript 初始化：vspipe 能否跑 + mpv 侧补 python 的 PATH
set -u
source /e/code/dlssg-vfi/vk-interop/env.sh
export PYTHONHOME=/clang64
export PYTHONPATH=/clang64/lib/python3.14/site-packages
export PATH=/clang64/bin:$PATH
cd /e/code/dlssg-vfi/vk-interop/test
cat > mini.vpy <<'EOF'
import vapoursynth as vs
core = vs.core
clip = core.std.BlankClip(width=320, height=180, format=vs.YUV420P8, length=10)
clip = core.std.FlipVertical(clip)
clip.set_output()
EOF
echo "--- vspipe info ---" > ../vs-diag.txt
/clang64/bin/vspipe.exe --info mini.vpy >> ../vs-diag.txt 2>&1
echo "--- mpv VS filter ---" >> ../vs-diag.txt
../mpv-src/build-interop/mpv.exe --no-config --focus-on=never --no-audio --frames=20 \
  --vo=gpu-next --gpu-api=vulkan --hwdec=nvdec \
  --vf=vapoursynth=vs_boundary.vpy \
  --msg-level=all=v --log-file=../mpv-vs-boundary3.log \
  "/e/code/dlssg-vfi/测试数据/阿哈角色PV 1080p.mkv" >> ../vs-diag.txt 2>&1
echo "exit=$?" >> ../vs-diag.txt
