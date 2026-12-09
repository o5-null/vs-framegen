# 对比 GPU 零拷贝路径与 CPU 路径的 VO 输出：同一画面两个版本各截一张图
# 截图通过 mpv 的 IPC 管道触发（本 fork 未编译 lua 脚本支持）
set -u
cd "$(dirname "$0")"
export PATH="$PWD/prefix/bin:/clang64/bin:/usr/bin:$PWD/mpv-src/build-interop"
MPV="$PWD/mpv-src/build-interop/mpv.exe"
SRC="av://lavfi:testsrc=size=320x240:rate=25:duration=3"
mkdir -p shots

run() { # $1 vpy, $2 png, $3 log, $4 pipe
    "$MPV" --vo=gpu-next --gpu-api=vulkan --hwdec=no --no-config --focus-on=never --geometry=4000:3000 --no-border \
        --frames=60 --input-ipc-server="$4" \
        --screenshot-directory="$PWD/shots" --screenshot-format=png \
        --vf="vapoursynth=$1" "$SRC" --log-file="$3" >/dev/null 2>&1 &
}

shot() { # $1 pipe, $2 png
    python - "$1" "$2" <<'PY'
import json, sys, time, os
pipe, out = sys.argv[1], sys.argv[2]
time.sleep(1.2)
f = open(pipe, 'r+b', buffering=0)
f.write(json.dumps({"command": ["screenshot-to-file", out, "video"]}).encode() + b'\n')
time.sleep(0.6)
f.write(json.dumps({"command": ["quit"]}).encode() + b'\n')
PY
}

P1='\\.\pipe\mpvshot1'
P2='\\.\pipe\mpvshot2'
run "test/mpv_gpu.vpy"     "shots/gpu.png" shots/gpu.log "$P1"
shot "$P1" "$PWD/shots/gpu.png"
wait
run "test/mpv_gpu_cpu.vpy" "shots/cpu.png" shots/cpu.log "$P2"
shot "$P2" "$PWD/shots/cpu.png"
wait

[ -f shots/gpu.png ] && echo "gpu md5: $(md5sum shots/gpu.png | cut -d' ' -f1)" || echo "gpu: 无截图"
[ -f shots/cpu.png ] && echo "cpu md5: $(md5sum shots/cpu.png | cut -d' ' -f1)" || echo "cpu: 无截图"
if [ -f shots/gpu.png ] && [ -f shots/cpu.png ]; then
    python - <<'PY'
import hashlib
a=open('shots/gpu.png','rb').read(); b=open('shots/cpu.png','rb').read()
print("screenshot MATCH" if a==b else "screenshot DIFF")
PY
fi
grep -a "GPU path enabled" shots/gpu.log | head -1
grep -a "output node residency" shots/cpu.log | head -1
