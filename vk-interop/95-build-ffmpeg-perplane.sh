#!/usr/bin/env bash
# 增量重建 ffmpeg（含 FF_VK_DECODE_PERPLANE 实验补丁），并安装到 prefix
set -o pipefail
cd /e/code/dlssg-vfi/vk-interop || exit 1
source ./env.sh >/dev/null 2>&1
cd "$ROOT/ffmpeg-src" || exit 1

JOBS=$(nproc)
echo "jobs=$JOBS"
if make -j"$JOBS" > /tmp/ffmake.log 2>&1; then
  echo "MAKE_OK"
else
  echo "MAKE_FAIL"; tail -20 /tmp/ffmake.log; exit 1
fi
if make install > /tmp/ffinstall.log 2>&1; then
  echo "INSTALL_OK"
else
  echo "INSTALL_FAIL"; tail -20 /tmp/ffinstall.log; exit 1
fi
ls -l "$PREFIX/bin/libavcodec-63.dll" 2>/dev/null || ls -l "$PREFIX/bin/avcodec-63.dll"
