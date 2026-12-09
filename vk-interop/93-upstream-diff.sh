#!/usr/bin/env bash
# 对比上游 FFmpeg master / mpv master 与我们所依赖的 PR
cd /e/code/dlssg-vfi/vk-interop || exit 1

echo "===== FFmpeg master tip ====="
git -C ffmpeg-src log -1 --format='%h %ad %s' --date=short origin/master
echo "--- PR #24316 四个提交是否已在 master ---"
for c in d515cc357c 01a237e971 40b67f32b6 022320ebd3; do
  if git -C ffmpeg-src merge-base --is-ancestor "$c" origin/master 2>/dev/null; then
    echo "$c IN master"
  else
    echo "$c NOT in master"
  fi
done

echo
echo "--- master: vulkan_export_to_cuda 的 multiplane 限制 ---"
git -C ffmpeg-src show origin/master:libavutil/hwcontext_vulkan.c 2>/dev/null \
  | grep -n "multiplane Vulkan image\|nb_images != planes\|step / elem_size" | head -5

echo
echo "--- master: vulkan_decode 帧池 multiplane/格式设置 ---"
git -C ffmpeg-src show origin/master:libavcodec/vulkan_decode.c 2>/dev/null \
  | grep -n "disable_multiplane\|hwfc->format\[0\]" | head -8

echo
echo "--- master: 我们打过补丁的能力检查处（vulkan_decode.c 附近） ---"
git -C ffmpeg-src show origin/master:libavcodec/vulkan_decode.c 2>/dev/null \
  | grep -n "avctx->pix_fmt = \|Your platform doesn't support\|capabilities" | head -10

echo
echo "--- master: d3d11va 是否有 vulkan/cuda 传输 ---"
git -C ffmpeg-src show origin/master:libavutil/hwcontext_d3d11va.c 2>/dev/null \
  | grep -n "vulkan\|cuda" | head -10

echo
echo "===== mpv master tip ====="
git -C mpv-src log -1 --format='%h %ad %s' --date=short origin/master
echo "--- master: vf_vapoursynth 是否支持 GPU 驻留输出节点 ---"
git -C mpv-src show origin/master:video/filter/vf_vapoursynth.c 2>/dev/null \
  | grep -n "sgfAllowGPUResident\|getOutputNodeEx\|getOutputNode\|VSScript\|vs_frame_done" | head -10
echo "--- master: d3d11vpp 是否从 VO 派生设备 ---"
git -C mpv-src show origin/master:video/filter/vf_d3d11vpp.c 2>/dev/null \
  | grep -n "derive\|mp_filter_get_named_param\|hwdevice" | head -8
echo "--- master: hwdec_vulkan 的 pl_vulkan_wrap / 设备获取 ---"
git -C mpv-src show origin/master:video/out/hwdec/hwdec_vulkan.c 2>/dev/null \
  | grep -n "pl_vulkan_wrap\|av_vkfmt_from_pixfmt\|lock_frame" | head -8
