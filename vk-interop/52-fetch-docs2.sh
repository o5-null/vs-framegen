#!/usr/bin/env bash
# 下载官方文档：Vulkan 规范（HTML+PDF）、CUDA 指南 PDF、Vulkan 教程/指南站点页
source "$(dirname "$0")/env.sh"
cd "$ROOT"
mkdir -p docs/vulkan-guide

fetch() { # name url
  local name="$1" url="$2"
  [ -s "docs/$name" ] && { echo "[skip] $name"; return 0; }
  printf '[get ] %-38s ' "$name"
  if curl -fsSL --retry 3 --retry-delay 2 --max-time 900 -o "docs/$name.part" "$url"; then
    mv "docs/$name.part" "docs/$name"; echo "ok $(du -h "docs/$name" | cut -f1)"
  else
    rm -f "docs/$name.part"; echo "FAIL $url"
  fi
}

fetch vkspec.html          https://registry.khronos.org/vulkan/specs/latest/html/vkspec.html
fetch vkspec.pdf           https://registry.khronos.org/vulkan/specs/latest/pdf/vkspec.pdf
fetch cuda-c-programming-guide.pdf https://docs.nvidia.com/cuda/pdf/CUDA_C_Programming_Guide.pdf
fetch cuda-driver-api.pdf  https://docs.nvidia.com/cuda/pdf/CUDA_Driver_API.pdf
fetch cuda-runtime-api.pdf https://docs.nvidia.com/cuda/pdf/CUDA_Runtime_API.pdf
fetch cuda-best-practices.pdf https://docs.nvidia.com/cuda/pdf/CUDA_C_Best_Practices_Guide.pdf
fetch vulkan-tutorial-index.html https://docs.vulkan.org/tutorial/latest/

# Vulkan Guide：按 index 里的相对链接抓一层
echo "[crawl] vulkan guide"
cd docs/vulkan-guide
curl -fsSL --max-time 300 https://docs.vulkan.org/guide/latest/index.html -o index.html || true
grep -o 'href="[^"#]*\.html"' index.html 2>/dev/null | sed 's/href="//;s/"//' | sort -u | while read -r p; do
  case "$p" in http*|../*) continue;; esac
  n=$(echo "$p" | tr '/' '_')
  [ -s "$n" ] && continue
  curl -fsSL --max-time 120 "https://docs.vulkan.org/guide/latest/$p" -o "$n" 2>/dev/null \
    && echo "  + $n" || rm -f "$n"
done
cd "$ROOT"

# PDF 转文本，便于 grep（有 pdftotext 才做）
if command -v pdftotext >/dev/null 2>&1; then
  for f in docs/*.pdf; do
    t="${f%.pdf}.txt"
    [ -s "$t" ] || pdftotext -layout "$f" "$t" 2>/dev/null && echo "[txt ] $(basename "$t")"
  done
else
  echo "[warn] 没有 pdftotext：PDF 保留原样，HTML 可直接 grep"
fi

echo
ls -lh docs | tail -25
echo "guide pages: $(ls docs/vulkan-guide | wc -l)"
