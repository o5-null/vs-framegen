#!/usr/bin/env bash
# 扫描 vk-interop 下的"全 NUL 文件"（09:22 断电/复位导致写入丢失的残留）
source "$(dirname "$0")/env.sh"
cd "$ROOT"
find . -type f -size +0c \
  ! -path './mpv-src/build-*/*' ! -path './ffmpeg-src/build*/*' \
  ! -name '*.exe' ! -name '*.dll' ! -name '*.lib' ! -name '*.obj' \
  | while read -r f; do
      n=$(tr -d '\0' < "$f" | wc -c)
      if [ "$n" -eq 0 ]; then echo "ZERO $f ($(stat -c %s "$f") bytes)"; fi
    done
echo "--- scan done ---"
