#!/bin/bash
# 汇总格式/色域矩阵：输入颜色标签、VO 格式、硬解、丢帧
cd /e/code/dlssg-vfi/vk-interop || exit 1
for f in results/fmt/plain-*.log; do
  b=$(basename "$f" .log); b=${b#plain-}
  line=$(grep -m1 '^\[vf\] \[in\]' "$f" | sed 's/^\[vf\] \[in\] //')
  vo=$(grep -m1 'VO: \[gpu-next\]' "$f" | sed 's/.*VO: \[gpu-next\] //')
  hw=$(grep -oE 'Using hardware decoding \([a-z0-9_]+\)' "$f" | tail -1)
  dl=$(grep -c 'HW-downloading' "$f")
  st=$(grep '\[statusline\] STAT' "$f" | tail -1 | sed 's/.*STAT //')
  printf '%-22s | %-40s | VO:%-22s | %-28s | dl=%s | %s\n' "$b" "$line" "$vo" "${hw:-software}" "$dl" "$st"
done
echo "--- vsgpu 滤镜错误检查"
for f in results/fmt/vsgpu-*.log; do
  e=$(grep -m1 -E '不支持的|vsgpu.*失败|Failed|unsupported' "$f")
  [ -n "$e" ] && echo "$(basename "$f" .log): $e"
done
