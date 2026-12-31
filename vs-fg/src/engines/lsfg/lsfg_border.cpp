// lsfg_border.cpp - border pad/mask implementations for the LSFG pipelines (see lsfg_border.h).
//
// Pure pixel transforms on host buffers. They are only called when BorderCrop::active() and only
// touch the bar pixels (plus the picture's outer rows for the replicate), so the per-frame cost is
// a few hundred KB of copies even at 4K with wide bars.
#include "engines/lsfg/lsfg_border.h"

#include <algorithm>
#include <cstring>

namespace lsfg {
namespace {

// Inclusive picture extent inside a luma plane.
void lumaExtent(uint32_t w, uint32_t h, const BorderCrop& c, uint32_t& x0, uint32_t& x1,
                uint32_t& y0, uint32_t& y1) {
  x0 = c.left;
  x1 = w - 1 - c.right;
  y0 = c.top;
  y1 = h - 1 - c.bottom;
}

// Inclusive picture extent inside a chroma plane (4:2:0, left-sited: luma / 2).
void chromaExtent(uint32_t w, uint32_t h, const BorderCrop& c, uint32_t& x0, uint32_t& x1,
                  uint32_t& y0, uint32_t& y1) {
  x0 = c.left >> 1;
  x1 = (w - 1 - c.right) >> 1;
  y0 = c.top >> 1;
  y1 = (h - 1 - c.bottom) >> 1;
}

// 8-bit plane: replicate the nearest picture pixel into the bars. Horizontal expansion runs first
// on the picture rows, then the top/bottom bar rows copy the already-expanded edge row, so the
// corners come out right without a per-pixel clamp.
void padPlane(uint8_t* plane, uint32_t stride, uint32_t w, uint32_t h, uint32_t x0, uint32_t x1,
              uint32_t y0, uint32_t y1) {
  if (x0 > x1 || y0 > y1) return;
  for (uint32_t y = y0; y <= y1; y++) {
    uint8_t* row = plane + size_t(y) * stride;
    for (uint32_t x = 0; x < x0; x++) row[x] = row[x0];
    for (uint32_t x = x1 + 1; x < w; x++) row[x] = row[x1];
  }
  for (uint32_t y = 0; y < y0; y++)
    std::memcpy(plane + size_t(y) * stride, plane + size_t(y0) * stride, w);
  for (uint32_t y = y1 + 1; y < h; y++)
    std::memcpy(plane + size_t(y) * stride, plane + size_t(y1) * stride, w);
}

void maskPlane(uint8_t* plane, uint32_t stride, uint32_t w, uint32_t h, uint32_t x0, uint32_t x1,
               uint32_t y0, uint32_t y1, uint8_t value) {
  if (x0 > x1 || y0 > y1) return;
  for (uint32_t y = 0; y < y0; y++) std::memset(plane + size_t(y) * stride, value, w);
  for (uint32_t y = y0; y <= y1; y++) {
    uint8_t* row = plane + size_t(y) * stride;
    std::memset(row, value, x0);
    if (x1 + 1 < w) std::memset(row + x1 + 1, value, w - (x1 + 1));
  }
  for (uint32_t y = y1 + 1; y < h; y++) std::memset(plane + size_t(y) * stride, value, w);
}

// 32-bit-per-pixel plane (RGBA8) variants: the same row logic with 4-byte pixels.
void padPlane32(uint8_t* plane, uint32_t w, uint32_t h, uint32_t x0, uint32_t x1, uint32_t y0,
                uint32_t y1) {
  if (x0 > x1 || y0 > y1) return;
  uint32_t* px = reinterpret_cast<uint32_t*>(plane);
  for (uint32_t y = y0; y <= y1; y++) {
    uint32_t* row = px + size_t(y) * w;
    for (uint32_t x = 0; x < x0; x++) row[x] = row[x0];
    for (uint32_t x = x1 + 1; x < w; x++) row[x] = row[x1];
  }
  for (uint32_t y = 0; y < y0; y++)
    std::memcpy(px + size_t(y) * w, px + size_t(y0) * w, size_t(w) * 4);
  for (uint32_t y = y1 + 1; y < h; y++)
    std::memcpy(px + size_t(y) * w, px + size_t(y1) * w, size_t(w) * 4);
}

void maskPlane32(uint8_t* plane, uint32_t w, uint32_t h, uint32_t x0, uint32_t x1, uint32_t y0,
                 uint32_t y1) {
  if (x0 > x1 || y0 > y1) return;
  uint32_t* px = reinterpret_cast<uint32_t*>(plane);
  for (uint32_t y = 0; y < y0; y++) std::memset(px + size_t(y) * w, 0, size_t(w) * 4);
  for (uint32_t y = y0; y <= y1; y++) {
    uint32_t* row = px + size_t(y) * w;
    std::memset(row, 0, size_t(x0) * 4);
    if (x1 + 1 < w) std::memset(row + x1 + 1, 0, size_t(w - (x1 + 1)) * 4);
  }
  for (uint32_t y = y1 + 1; y < h; y++) std::memset(px + size_t(y) * w, 0, size_t(w) * 4);
}

bool parseField(const char*& p, uint32_t& out) {
  while (*p == ' ' || *p == '\t') p++;
  if (*p < '0' || *p > '9') return false;
  uint64_t v = 0;
  while (*p >= '0' && *p <= '9') {
    v = v * 10 + uint64_t(*p - '0');
    if (v > 0xFFFFFFFFull) return false;
    p++;
  }
  out = uint32_t(v);
  return true;
}

}  // namespace

bool parseBorderCrop(const std::string& text, BorderCrop& out) {
  BorderCrop c{};
  const char* p = text.c_str();
  while (*p == ' ' || *p == '\t') p++;
  if (*p == 0) {
    out = c;
    return true;
  }
  uint32_t v[4] = {};
  for (int i = 0; i < 4; i++) {
    if (!parseField(p, v[i])) return false;
    while (*p == ' ' || *p == '\t') p++;
    if (i < 3) {
      if (*p != ',') return false;
      p++;
    }
  }
  while (*p == ' ' || *p == '\t') p++;
  if (*p != 0) return false;
  c.left = v[0];
  c.top = v[1];
  c.right = v[2];
  c.bottom = v[3];
  out = c;
  return true;
}

void padRgbaBorder(uint8_t* rgba, uint32_t w, uint32_t h, const BorderCrop& c) {
  if (!rgba || !c.active() || !c.validFor(w, h)) return;
  uint32_t x0, x1, y0, y1;
  lumaExtent(w, h, c, x0, x1, y0, y1);
  padPlane32(rgba, w, h, x0, x1, y0, y1);
}

void maskRgbaBorder(uint8_t* rgba, uint32_t w, uint32_t h, const BorderCrop& c) {
  if (!rgba || !c.active() || !c.validFor(w, h)) return;
  uint32_t x0, x1, y0, y1;
  lumaExtent(w, h, c, x0, x1, y0, y1);
  maskPlane32(rgba, w, h, x0, x1, y0, y1);
}

void padYuv420Border(uint8_t* packed, uint32_t w, uint32_t h, const BorderCrop& c) {
  if (!packed || !c.active() || !c.validFor(w, h)) return;
  const YuvPackedLayout l = yuvPackedLayout(w, h);
  uint32_t x0, x1, y0, y1;
  lumaExtent(w, h, c, x0, x1, y0, y1);
  padPlane(packed, l.yStride, w, h, x0, x1, y0, y1);
  chromaExtent(w, h, c, x0, x1, y0, y1);
  padPlane(packed + l.uOff, l.cwStride, l.cw, l.ch, x0, x1, y0, y1);
  padPlane(packed + l.vOff, l.cwStride, l.cw, l.ch, x0, x1, y0, y1);
}

void maskYuv420Border(uint8_t* packed, uint32_t w, uint32_t h, const BorderCrop& c, uint8_t blackY,
                      uint8_t neutralChroma) {
  if (!packed || !c.active() || !c.validFor(w, h)) return;
  const YuvPackedLayout l = yuvPackedLayout(w, h);
  uint32_t x0, x1, y0, y1;
  lumaExtent(w, h, c, x0, x1, y0, y1);
  maskPlane(packed, l.yStride, w, h, x0, x1, y0, y1, blackY);
  chromaExtent(w, h, c, x0, x1, y0, y1);
  maskPlane(packed + l.uOff, l.cwStride, l.cw, l.ch, x0, x1, y0, y1, neutralChroma);
  maskPlane(packed + l.vOff, l.cwStride, l.cw, l.ch, x0, x1, y0, y1, neutralChroma);
}

}  // namespace lsfg
