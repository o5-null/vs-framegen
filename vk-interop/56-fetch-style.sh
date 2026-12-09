#!/usr/bin/env bash
# 收集"写法规范"：mpv / ffmpeg 本地规范 + Khronos 文档规范 + C++ 核心准则
source "$(dirname "$0")/env.sh"
OUT="$ROOT/docs/style"
mkdir -p "$OUT"

log "mpv / ffmpeg 本地规范"
cp -f "$ROOT/mpv-src/DOCS/contribute.md"      "$OUT/mpv-contribute.md"
cp -f "$ROOT/ffmpeg-src/doc/developer.texi"   "$OUT/ffmpeg-developer.texi"

log "Vulkan-Docs wiki 页面列表"
curl -sSL "https://github.com/KhronosGroup/Vulkan-Docs/wiki" -o "$OUT/.wiki-home.html"
grep -oE 'href="/KhronosGroup/Vulkan-Docs/wiki/[^"]+"' "$OUT/.wiki-home.html" \
  | sed 's|href="||; s|"$||' | sort -u | head -40

log "C++ Core Guidelines"
curl -sSL "https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines" \
  -o "$OUT/cpp-core-guidelines.html"

ls -la "$OUT"
