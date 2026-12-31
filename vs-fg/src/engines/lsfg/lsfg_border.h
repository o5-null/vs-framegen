// lsfg_border.h - black-bar (letterbox/pillarbox) handling for the LSFG pipelines.
//
// The LSFG optical flow runs over the whole frame. A letterboxed source has a hard step between
// the picture and the flat black bars; the flow pyramid reads that step as a moving edge and
// produces motion vectors pointing into the bars, so generated frames smear the bars and drag the
// picture edge into them. The fix sits at the frame boundary, outside the engine shaders:
//   - before a frame is uploaded to the engine, the bar area is filled with the nearest picture
//     edge pixel (clamp/replicate) so the flow sees one continuous picture instead of a step;
//   - after a frame is generated, the bar area is written back to black so the output keeps clean
//     bars (the engine never sees the bars, so it cannot distort them).
// Both operations are pure data transforms, so they cover every lsfg variant (3.1, 4.0 lsfg-vk,
// 4.0 MAKO) and both transfer paths (CPU upload slots, GPU-resident CUDA buffers).
#pragma once

#include <cstdint>
#include <cstddef>
#include <string>

namespace lsfg {

// Pixels cropped from each side of the frame: the picture is [left, width-right) x
// [top, height-bottom). All zero = no bars (every border pass is a no-op).
struct BorderCrop {
  uint32_t left = 0, top = 0, right = 0, bottom = 0;
  bool active() const { return left || top || right || bottom; }
  bool validFor(uint32_t w, uint32_t h) const {
    return left + right < w && top + bottom < h;
  }
};

// Parses "left,top,right,bottom" (whitespace allowed, empty = all zero). Returns false on any
// malformed or negative field or trailing garbage.
bool parseBorderCrop(const std::string& text, BorderCrop& out);

// Packed 8-bit 4:2:0 layout shared with the YUV conversion shaders (lsfg_yuv_shaders.h /
// lsfg_yuv_convert.cpp): luma rows padded to 4 bytes, chroma planes half size, left-sited.
struct YuvPackedLayout {
  uint32_t yStride, cw, ch, cwStride;
  size_t uOff, vOff;
};

inline YuvPackedLayout yuvPackedLayout(uint32_t w, uint32_t h) {
  YuvPackedLayout l{};
  l.yStride = (w + 3u) & ~3u;
  l.cw = (w + 1u) / 2u;
  l.ch = (h + 1u) / 2u;
  l.cwStride = (l.cw + 3u) & ~3u;
  l.uOff = size_t(l.yStride) * h;
  l.vOff = l.uOff + size_t(l.cwStride) * l.ch;
  return l;
}

// RGBA8 (4 bytes/pixel): fill the bars with the nearest picture edge pixel.
void padRgbaBorder(uint8_t* rgba, uint32_t w, uint32_t h, const BorderCrop& c);
// RGBA8: write black (0) into the bars. The YUV converters map RGBA 0 to the black level
// (limited 16 / full 0), so the same call works for both ranges.
void maskRgbaBorder(uint8_t* rgba, uint32_t w, uint32_t h, const BorderCrop& c);
// Packed 8-bit 4:2:0 YUV: replicate the nearest picture edge into the bars (luma and chroma).
void padYuv420Border(uint8_t* packed, uint32_t w, uint32_t h, const BorderCrop& c);
// Packed 8-bit 4:2:0 YUV: write blackY and neutral chroma (chromaOffset) into the bars.
void maskYuv420Border(uint8_t* packed, uint32_t w, uint32_t h, const BorderCrop& c, uint8_t blackY,
                      uint8_t neutralChroma);

}  // namespace lsfg
