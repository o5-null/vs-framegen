#!/usr/bin/env bash
# Vulkan Tutorial：从 00_Introduction.html 起抓同站章节
source "$(dirname "$0")/env.sh"
cd "$ROOT"
mkdir -p docs/vulkan-tutorial
cd docs/vulkan-tutorial

BASE=https://docs.vulkan.org/tutorial/latest
get() {
  local n="$1"
  [ -s "$n" ] && return 0
  curl -fsSL --max-time 120 "$BASE/$n" -o "$n" 2>/dev/null || rm -f "$n"
}

get 00_Introduction.html
# 第一层链接
for p in $(grep -o 'href="[^"#?]*\.html"' 00_Introduction.html | sed 's/href="//;s/"//' | sort -u); do
  case "$p" in http*|../*) continue;; esac
  get "$p"
done
# 第二层：已下载页面里再找到的章节
for f in *.html; do
  for p in $(grep -o 'href="[^"#?]*\.html"' "$f" | sed 's/href="//;s/"//' | sort -u); do
    case "$p" in http*|../*) continue;; esac
    [ -s "$p" ] || get "$p"
  done
done
echo "tutorial pages: $(ls *.html 2>/dev/null | wc -l)"
du -sh .
