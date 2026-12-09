#!/usr/bin/env bash
# mpv GPU 路径端到端测试：VS 脚本输出 GPU 驻留帧 -> mpv vf_vapoursynth 零拷贝 -> VO
source "$(dirname "$0")/env.sh"
cd "$ROOT"

# 脚本库与插件同目录：site-packages 里是 R82 的 libvapoursynth / libvsscript / vsxexport
export PATH="C:/msys64/clang64/lib/python3.14/site-packages:/clang64/bin:/usr/bin:$PATH"
export VAPOURSYNTH_EXTRA_PLUGIN_PATH="E:/code/dlssg-vfi/vk-interop/vs-plugin"
export VSX_DEBUG=1

bash "$ROOT/70-build-vsxexport.sh" > /dev/null || { echo "plugin build failed"; exit 1; }

MPV="$ROOT/mpv-src/build-interop/mpv.exe"
LOG="$ROOT/mpv-gpu.log"
rm -f "$LOG"

"$MPV" --no-config --focus-on=never --no-audio --frames=20 \
    --vo=gpu-next --gpu-api=vulkan --hwdec=no \
    --vf=vapoursynth=test/mpv_gpu.vpy \
    "av://lavfi:testsrc=size=320x240:rate=25:duration=2.4" \
    --msg-level=all=debug \
    --log-file="$ROOT/mpv-msg.log" \
    > "$LOG" 2>&1

echo "--- exit $? ---"
grep -E "GPU path|vsxexport|nrGPU|Failed|error|Error|Cannot|not " "$LOG" | head -25
echo "--- 帧计数 ---"
grep -cE "filtered frame|filter_output" "$LOG"
