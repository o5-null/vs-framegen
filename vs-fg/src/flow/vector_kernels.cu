// CUDA 块匹配矢量场：给 vector_field.cpp 的 Cuda 方法用。
//
// 输入是一整帧 8 位亮度，输出是 S10.5 定点（1/32 像素）的 vx/vy，尺寸 = ceil(w/step) ×
// ceil(h/step)，与 NVOF 输出的工作场完全同格式，后面共用同一段放大。
//
// 算法（任何 CUDA 卡都能跑，不依赖光流硬件）：
//   - 粗层：在整个搜索半径内逐点 SAD，得到大位移场；
//   - 细层：上一层矢量放大两倍作初值，在本层 ±k 范围内细化。
// 每层一次 launch，由 vector_field.cpp 驱动。
#include <cuda_runtime.h>
#include <cstdint>

namespace {

__device__ __forceinline__ int clampInt(int v, int lo, int hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

// a/b 都是同一尺寸的 8 位亮度；块边长 step 像素，越界取边缘像素（与放大阶段的夹取一致）。
__device__ int sadBlock(const uint8_t* a, const uint8_t* b, int pitch, int ax, int ay, int bx,
                        int by, int step, int fullW, int fullH) {
  int sad = 0;
  for (int dy = 0; dy < step; ++dy) {
    const uint8_t* pa = a + clampInt(ay + dy, 0, fullH - 1) * pitch;
    const uint8_t* pb = b + clampInt(by + dy, 0, fullH - 1) * pitch;
    for (int dx = 0; dx < step; ++dx) {
      sad += abs(int(pa[clampInt(ax + dx, 0, fullW - 1)]) -
                 int(pb[clampInt(bx + dx, 0, fullW - 1)]));
    }
  }
  return sad;
}

}  // namespace

// 粗层：全半径搜索。prevVx/prevVy 为空时从零开始（ref == cur 就等于零场）。
// prevShift：上一层矢量相对本层的缩放（像素数差，见 vector_field.cpp 里的 S10.5 换算）。
extern "C" __global__ void vectorSearchCoarse(const uint8_t* ref, const uint8_t* cur, int w,
                                              int h, int pitch, int step, int radius,
                                              const int16_t* prevVx, const int16_t* prevVy,
                                              int prevShift, int16_t* outVx, int16_t* outVy) {
  const int gx = blockIdx.x * blockDim.x + threadIdx.x;
  const int gy = blockIdx.y * blockDim.y + threadIdx.y;
  const int gridW = (w + step - 1) / step;
  const int gridH = (h + step - 1) / step;
  if (gx >= gridW || gy >= gridH) return;

  const int ax = gx * step;
  const int ay = gy * step;
  int cx = ax, cy = ay;
  if (prevVx && prevVy) {
    // 上一层（粗一层）的矢量，按 prevShift 换算回本层像素后作中心。
    cx = clampInt(ax + (int(prevVx[gy * gridW + gx]) / prevShift), 0, w - 1);
    cy = clampInt(ay + (int(prevVy[gy * gridW + gx]) / prevShift), 0, h - 1);
  }

  int best = 0x7fffffff;
  int bestX = cx, bestY = cy;
  for (int dy = -radius; dy <= radius; ++dy) {
    for (int dx = -radius; dx <= radius; ++dx) {
      const int bx = clampInt(cx + dx, 0, w - 1);
      const int by = clampInt(cy + dy, 0, h - 1);
      const int sad = sadBlock(ref, cur, pitch, ax, ay, bx, by, step, w, h);
      if (sad < best) {
        best = sad;
        bestX = bx;
        bestY = by;
      }
    }
  }
  const int idx = gy * gridW + gx;
  outVx[idx] = int16_t(clampInt((bestX - ax) * 32, -32768, 32767));  // S10.5：像素 ×32
  outVy[idx] = int16_t(clampInt((bestY - ay) * 32, -32768, 32767));
}

// 细层：只在小半径内细化，初值来自上一层。
extern "C" __global__ void vectorSearchRefine(const uint8_t* ref, const uint8_t* cur, int w,
                                              int h, int pitch, int step, int radius,
                                              const int16_t* prevVx, const int16_t* prevVy,
                                              int16_t* outVx, int16_t* outVy) {
  const int gx = blockIdx.x * blockDim.x + threadIdx.x;
  const int gy = blockIdx.y * blockDim.y + threadIdx.y;
  const int gridW = (w + step - 1) / step;
  const int gridH = (h + step - 1) / step;
  if (gx >= gridW || gy >= gridH) return;

  const int ax = gx * step;
  const int ay = gy * step;
  const int idx = gy * gridW + gx;
  const int cx = clampInt(ax + int(prevVx[idx]) / 32, 0, w - 1);
  const int cy = clampInt(ay + int(prevVy[idx]) / 32, 0, h - 1);

  int best = 0x7fffffff;
  int bestX = cx, bestY = cy;
  for (int dy = -radius; dy <= radius; ++dy) {
    for (int dx = -radius; dx <= radius; ++dx) {
      const int bx = clampInt(cx + dx, 0, w - 1);
      const int by = clampInt(cy + dy, 0, h - 1);
      const int sad = sadBlock(ref, cur, pitch, ax, ay, bx, by, step, w, h);
      if (sad < best) {
        best = sad;
        bestX = bx;
        bestY = by;
      }
    }
  }
  outVx[idx] = int16_t(clampInt((bestX - ax) * 32, -32768, 32767));
  outVy[idx] = int16_t(clampInt((bestY - ay) * 32, -32768, 32767));
}

// 2×2 降采样（金字塔上一层）：亮度直接用四个点的均值。
extern "C" __global__ void vectorDownsample(const uint8_t* src, int srcW, int srcH, int srcPitch,
                                            uint8_t* dst, int dstW, int dstH, int dstPitch) {
  const int x = blockIdx.x * blockDim.x + threadIdx.x;
  const int y = blockIdx.y * blockDim.y + threadIdx.y;
  if (x >= dstW || y >= dstH) return;
  const int sx = x * 2, sy = y * 2;
  int sum = 0;
  for (int dy = 0; dy < 2; ++dy) {
    const int yy = clampInt(sy + dy, 0, srcH - 1);
    const uint8_t* row = src + yy * srcPitch;
    for (int dx = 0; dx < 2; ++dx) {
      const int xx = clampInt(sx + dx, 0, srcW - 1);
      sum += row[xx];
    }
  }
  dst[y * dstPitch + x] = uint8_t(sum >> 2);
}
