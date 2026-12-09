#!/usr/bin/env bash
cd /e/code/dlssg-vfi/vk-interop || exit 1
echo "===== mpv master: VapourSynth GPU 节点支持 ====="
git -C mpv-src show origin/master:video/filter/vf_vapoursynth.c 2>/dev/null \
  | grep -n "getOutputNode\|sgfAllow\|GPUResident\|num_requested\|MP_IMGFMT" | head -12
echo "--- mpv master 里 d3d11vpp 文件是否存在 ---"
git -C mpv-src ls-tree origin/master video/filter/ --name-only | grep -i "d3d11\|vapour" | head
echo
echo "===== mpv PR 18300/18301 提交是否进 master ====="
for c in e823f837b 7b8915bc1 ce87c2ffa 390ebe2ea 72d912de0 4d171211a; do
  if git -C mpv-src merge-base --is-ancestor "$c" origin/master 2>/dev/null; then
    echo "$c IN master"
  else
    echo "$c NOT in master"
  fi
done
echo
echo "===== PR refs 是否还在（远端） ====="
git -C mpv-src ls-remote origin 'refs/pull/18300/*' 'refs/pull/18301/*' 2>&1 | head -4
echo
echo "===== ffmpeg PR refs ====="
git -C ffmpeg-src ls-remote origin 'refs/pull/24316/*' 2>&1 | head -3
