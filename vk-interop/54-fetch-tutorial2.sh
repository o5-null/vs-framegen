#!/usr/bin/env bash
# Vulkan Tutorial 全站章节（BFS，最多 200 页），平铺保存并用 mapping.txt 记录原名
source "$(dirname "$0")/env.sh"
cd "$ROOT"
mkdir -p docs/vulkan-tutorial
cd docs/vulkan-tutorial

BASE=https://docs.vulkan.org/tutorial/latest
QUEUE=00_Introduction.html
: > mapping.txt
i=0
while [ -n "$QUEUE" ]; do
  p=${QUEUE%% *}
  [ "$p" = "$QUEUE" ] && QUEUE="" || QUEUE=${QUEUE#* }
  flat=$(echo "$p" | tr '/' '_')
  grep -q "^$flat " mapping.txt && continue
  i=$((i+1)); [ $i -gt 200 ] && break
  if curl -fsSL --max-time 60 "$BASE/$p" -o "$flat" 2>/dev/null; then
    echo "$flat $p" >> mapping.txt
    # 收集本章节到其它页面的链接
    for q in $(grep -o 'href="[^"#]*\.html"' "$flat" | sed 's/href="//;s/"//' | sort -u); do
      case "$q" in http*|../*|../../*) continue;; esac
      case " $QUEUE " in *" $q "*) continue;; esac
      QUEUE="$QUEUE $q"
    done
  else
    rm -f "$flat"
  fi
done
echo "pages=$(wc -l < mapping.txt)"
du -sh .
