#!/usr/bin/env bash
# 构建带 PR #24316 的 FFmpeg（D3D11 <-> Vulkan/CUDA 直传）。
# 代码 = 上游最新 master + 本地 pr24316 分支保留的 4 个 PR 提交：
# 每次构建前 fetch 上游 master，并把 pr24316 rebase 到它上面；离线时沿用本地
# origin/master（FFMPEG_SKIP_FETCH=1 也可跳过 fetch）。rebase 冲突会停在脚本报错处，
# 手动解决后 `git rebase --continue` 再重跑即可。
source "$(dirname "$0")/env.sh"

cd "$ROOT/ffmpeg-src"
if [ "${FFMPEG_SKIP_FETCH:-0}" != "1" ]; then
    git fetch -q origin master || log "fetch origin master 失败，沿用本地 origin/master"
fi
git checkout -q pr24316
git rebase -q origin/master || {
    log "pr24316 rebase 到 origin/master 失败（有冲突），请手动解决后 git rebase --continue"
    exit 1
}
git log --oneline -1

log "configure"
./configure \
  --prefix="$PREFIX" \
  --cc=clang --cxx=clang++ --ld=clang \
  --enable-shared --disable-static \
  --enable-vulkan --enable-ffnvcodec \
  --enable-nvenc --enable-nvdec \
  --enable-d3d11va --enable-dxva2 \
  --disable-doc --disable-debug \
  --extra-cflags="-I$PREFIX/include" \
  --extra-ldflags="-L$PREFIX/lib" \
  "$@" > "$ROOT/ffmpeg-configure.log" 2>&1 || { tail -40 "$ROOT/ffmpeg-configure.log"; exit 1; }
grep -E "vulkan|ffnvcodec|d3d11va|dxva2" "$ROOT/ffmpeg-configure.log" | tail -8

log "make -j$JOBS"
make -j"$JOBS" > "$ROOT/ffmpeg-make.log" 2>&1
make install > "$ROOT/ffmpeg-install.log" 2>&1
ls "$PREFIX/lib/pkgconfig/libavcodec.pc" "$PREFIX/bin/avcodec-63.dll"
