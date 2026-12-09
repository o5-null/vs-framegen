#!/bin/bash
# vsgpu 多格式验证：软解输入逐格式上传；vulkan 输入应透传；检查退出崩溃
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
MPV=./mpv-src/build-interop/mpv.exe
OUT=results/fmt2
mkdir -p "$OUT"
STAT='STAT ${=time-pos} ${=frame-drop-count} ${=decoder-frame-drop-count}'
run() {
  local tag="$1" hw="$2" file="$3"; shift 3
  local log="$OUT/$tag.log"
  $MPV "$file" --no-config --focus-on=never --vo=gpu-next --gpu-api=vulkan --hwdec="$hw" --no-audio \
    --length=4 --speed=1 --term-status-msg="$STAT" -v --vf=vsgpu "$@" >"$log" 2>&1
  local rc=$?
  local dis=$(grep -c 'Disabling filter' "$log")
  local dl=$(grep -c 'HW-downloading' "$log")
  local out=$(grep -m1 '^\[vf\] \[out\]' "$log" | sed 's/^\[vf\] \[out\] //' | cut -c1-34)
  local pool=$(grep -m1 '帧池:' "$log" | sed 's/.*帧池: //')
  local st=$(grep '\[statusline\] STAT' "$log" | tail -1 | sed 's/.*STAT //')
  printf '%-30s hw=%-5s rc=%-3s dis=%s dl=%s | %s | %s | %s\n' "$tag" "$hw" "$rc" "$dis" "$dl" "$pool" "$out" "$st"
}
echo "### 软解 + vsgpu（逐格式上传）"
for f in matrix/fmt/*.mkv; do
  b=$(basename "$f" .mkv)
  run "sw-$b" no "$f"
done
echo ""
echo "### vulkan 硬解/上传 + vsgpu（应透传，0 拷贝）"
for f in matrix/fmt/*.mkv; do
  b=$(basename "$f" .mkv)
  run "vk-$b" vulkan "$f"
done
echo ""
echo "### nvdec 硬解 + vsgpu（CUDA 帧，当前不支持，应被禁用）"
for f in matrix/fmt/nv12_bt709_tv.mkv matrix/fmt/p010_bt709_tv.mkv; do
  b=$(basename "$f" .mkv)
  run "nv-$b" nvdec "$f"
done
