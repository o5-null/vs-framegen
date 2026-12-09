#!/bin/bash
# 硬解方式横扫：看不同 --hwdec 下帧格式、滤镜是否可用、输出格式
cd /e/code/dlssg-vfi/vk-interop || exit 1
. ./env.sh
set +e
MPV=./mpv-src/build-interop/mpv.exe
OUT=results/hwdec
mkdir -p "$OUT"
for hw in no nvdec cuda d3d11va dxva2 vulkan auto-safe; do
  for f in nv12_bt709_tv p010_bt709_tv yuv444_bt709_tv; do
    tag="$hw-$f"
    timeout 60 $MPV "matrix/fmt/$f.mkv" --no-config --focus-on=never --vo=gpu-next --gpu-api=vulkan \
      --hwdec="$hw" --no-audio --length=2 --frames=30 --vf=vsgpu -v >"$OUT/$tag.log" 2>&1
    rc=$?
    inf=$(grep -m1 -A2 'User filter list' "$OUT/$tag.log" | tail -1 | sed 's/.*//')
    vfin=$(grep -m1 '^\[vf\] \[vsgpu\]' "$OUT/$tag.log" | sed 's/^\[vf\] \[vsgpu\] //' | cut -c1-26)
    outf=$(grep -m1 '^\[vf\] \[out\]' "$OUT/$tag.log" | sed 's/^\[vf\] \[out\] //' | cut -c1-26)
    dis=$(grep -c 'Disabling filter vsgpu' "$OUT/$tag.log")
    hwline=$(grep -oE 'Using hardware decoding \([a-z0-9_]+\)' "$OUT/$tag.log" | tail -1)
    printf '%-28s rc=%-3s %-26s in=%-26s out=%-26s dis=%s\n' "$tag" "$rc" "${hwline:-sw}" "$vfin" "$outf" "$dis"
  done
done
