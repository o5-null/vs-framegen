// YUV ⇄ 平面 RGB 的 CUDA 核，由 nvcc 编成 cubin 交给插件按名字加载。
//
// 所有运算先换算成「8 bit 单位」（0..255）再按 BT.601/709/2020 的系数做矩阵，
// 这样 8/10/12/16 bit 与 limited/full 只影响传进来的几个标量，核本身不用分支。
#include <cuda_runtime.h>

#include "common/vfg_measure.h"

namespace {

__device__ __forceinline__ float load8(const unsigned char* p, int pitch, int x, int y, int bytes,
                                       float to8) {
  const unsigned char* row = p + static_cast<size_t>(y) * pitch;
  if (bytes == 1) return static_cast<float>(row[x]) * to8;
  if (bytes == 4) return reinterpret_cast<const float*>(row)[x] * 255.0f;
  return static_cast<float>(reinterpret_cast<const unsigned short*>(row)[x]) * to8;
}

__device__ __forceinline__ void store8(unsigned char* p, int pitch, int x, int y, float v,
                                       float from8) {
  int i = __float2int_rn(v * from8);
  i = i < 0 ? 0 : (i > 255 ? 255 : i);
  p[static_cast<size_t>(y) * pitch + x] = static_cast<unsigned char>(i);
}

__device__ __forceinline__ void store16(unsigned char* p, int pitch, int x, int y, float v,
                                        float from8) {
  int i = __float2int_rn(v * from8);
  i = i < 0 ? 0 : (i > 65535 ? 65535 : i);
  reinterpret_cast<unsigned short*>(p + static_cast<size_t>(y) * pitch)[x] =
      static_cast<unsigned short>(i);
}

__device__ __forceinline__ void store32(unsigned char* p, int pitch, int x, int y, float v) {
  reinterpret_cast<float*>(p + static_cast<size_t>(y) * pitch)[x] = v / 255.0f;
}

__device__ __forceinline__ void storeOut(unsigned char* p, int pitch, int x, int y, int bytes,
                                         float v, float from8) {
  if (bytes == 1)
    store8(p, pitch, x, y, v, from8);
  else if (bytes == 4)
    store32(p, pitch, x, y, v);
  else
    store16(p, pitch, x, y, v, from8);
}

}  // namespace

// yuv -> 平面 RGB（gbrp 的平面顺序由主机传指针决定）
extern "C" __global__ void yuv_to_rgb(const unsigned char* yp, int ypitch,
                                      const unsigned char* up, int upitch,
                                      const unsigned char* vp, int vpitch, unsigned char* rp,
                                      int rpitch, unsigned char* gp, int gpitch,
                                      unsigned char* bp, int bpitch, int width, int height,
                                      int subX, int subY, int inBytes, int outBytes, float inTo8,
                                      float outFrom8, float yOff, float yScale, float cOff,
                                      float cScale, float rv, float gu, float gv, float bu) {
  const int x = blockIdx.x * blockDim.x + threadIdx.x;
  const int y = blockIdx.y * blockDim.y + threadIdx.y;
  if (x >= width || y >= height) return;

  const float yn = (load8(yp, ypitch, x, y, inBytes, inTo8) - yOff) * yScale;
  const float cb = (load8(up, upitch, x >> subX, y >> subY, inBytes, inTo8) - cOff) * cScale;
  const float cr = (load8(vp, vpitch, x >> subX, y >> subY, inBytes, inTo8) - cOff) * cScale;

  const float R = yn + rv * cr;
  const float G = yn + gu * cb + gv * cr;
  const float B = yn + bu * cb;
  storeOut(rp, rpitch, x, y, outBytes, R * 255.0f, outFrom8);
  storeOut(gp, gpitch, x, y, outBytes, G * 255.0f, outFrom8);
  storeOut(bp, bpitch, x, y, outBytes, B * 255.0f, outFrom8);
}

// 平面 RGB -> yuv。色度按子采样块左上角的像素取值（最近邻），足够快且可逆性够用。
extern "C" __global__ void rgb_to_yuv(const unsigned char* rp, int rpitch,
                                      const unsigned char* gp, int gpitch,
                                      const unsigned char* bp, int bpitch, unsigned char* yp,
                                      int ypitch, unsigned char* up, int upitch,
                                      unsigned char* vp, int vpitch, int width, int height,
                                      int subX, int subY, int inBytes, int outBytes, float inTo8,
                                      float outFrom8, float kr1, float kb1, float yGain,
                                      float yOffset, float cGain) {
  const int x = blockIdx.x * blockDim.x + threadIdx.x;
  const int y = blockIdx.y * blockDim.y + threadIdx.y;
  if (x >= width || y >= height) return;

  const float kg = 1.0f - kr1 - kb1;
  const bool chroma = (x & ((1 << subX) - 1)) == 0 && (y & ((1 << subY) - 1)) == 0;

  const float R = load8(rp, rpitch, x, y, inBytes, inTo8);
  const float G = load8(gp, gpitch, x, y, inBytes, inTo8);
  const float B = load8(bp, bpitch, x, y, inBytes, inTo8);
  const float Y = kr1 * R + kg * G + kb1 * B;

  storeOut(yp, ypitch, x, y, outBytes, Y / 255.0f * yGain + yOffset, outFrom8);
  if (!chroma) return;
  const float U = (B - Y) / (2.0f * (1.0f - kb1));
  const float V = (R - Y) / (2.0f * (1.0f - kr1));
  storeOut(up, upitch, x >> subX, y >> subY, outBytes, U / 255.0f * cGain + 128.0f, outFrom8);
  storeOut(vp, vpitch, x >> subX, y >> subY, outBytes, V / 255.0f * cGain + 128.0f, outFrom8);
}

// yuv -> 打包 RGBA（VFG 的输入面）：10 bit 模式是 R10G10B10A2，8 bit 模式是 RGBA8。
extern "C" __global__ void yuv_to_rgba(const unsigned char* yp, int ypitch,
                                       const unsigned char* up, int upitch,
                                       const unsigned char* vp, int vpitch, unsigned int* out,
                                       int outPitchPixels, int width, int height, int subX, int subY,
                                       int inBytes, float inTo8, float yOff, float yScale,
                                       float cOff, float cScale, float rv, float gu, float gv,
                                       float bu, int eightBit) {
  const int x = blockIdx.x * blockDim.x + threadIdx.x;
  const int y = blockIdx.y * blockDim.y + threadIdx.y;
  if (x >= width || y >= height) return;

  const float yn = (load8(yp, ypitch, x, y, inBytes, inTo8) - yOff) * yScale;
  const float cb = (load8(up, upitch, x >> subX, y >> subY, inBytes, inTo8) - cOff) * cScale;
  const float cr = (load8(vp, vpitch, x >> subX, y >> subY, inBytes, inTo8) - cOff) * cScale;

  const float R = yn + rv * cr;
  const float G = yn + gu * cb + gv * cr;
  const float B = yn + bu * cb;

  int r = __float2int_rn(R * 255.0f);
  int g = __float2int_rn(G * 255.0f);
  int b = __float2int_rn(B * 255.0f);
  r = r < 0 ? 0 : (r > 255 ? 255 : r);
  g = g < 0 ? 0 : (g > 255 ? 255 : g);
  b = b < 0 ? 0 : (b > 255 ? 255 : b);

  unsigned int px;
  if (eightBit) {
    px = static_cast<unsigned int>(r) | (static_cast<unsigned int>(g) << 8) |
         (static_cast<unsigned int>(b) << 16) | (255u << 24);
  } else {
    px = (static_cast<unsigned int>(r * 1023 / 255)) |
         (static_cast<unsigned int>(g * 1023 / 255) << 10) |
         (static_cast<unsigned int>(b * 1023 / 255) << 20) | (3u << 30);
  }
  out[static_cast<size_t>(y) * outPitchPixels + x] = px;
}

// 打包 RGBA -> yuv。色度同样取子采样块左上角的像素。cOutOffset 是色度中性电平（8 bit 单位）：
// limited 是 128，full range 是 maxValue/2 折算回 8 bit，写死 128 会让全范围片源整体偏品红。
extern "C" __global__ void rgba_to_yuv(const unsigned int* in, int inPitchPixels,
                                       unsigned char* yp, int ypitch, unsigned char* up,
                                       int upitch, unsigned char* vp, int vpitch, int width,
                                       int height, int subX, int subY, int outBytes,
                                       float outFrom8, float krY, float kbY, float yGain,
                                       float yOffset, float cGain, float cOutOffset,
                                       int eightBit) {
  const int x = blockIdx.x * blockDim.x + threadIdx.x;
  const int y = blockIdx.y * blockDim.y + threadIdx.y;
  if (x >= width || y >= height) return;

  const unsigned int px = in[static_cast<size_t>(y) * inPitchPixels + x];
  float R, G, B;
  if (eightBit) {
    R = static_cast<float>(px & 0xFFu);
    G = static_cast<float>((px >> 8) & 0xFFu);
    B = static_cast<float>((px >> 16) & 0xFFu);
  } else {
    R = static_cast<float>((px >> 0) & 0x3FFu) * 255.0f / 1023.0f;
    G = static_cast<float>((px >> 10) & 0x3FFu) * 255.0f / 1023.0f;
    B = static_cast<float>((px >> 20) & 0x3FFu) * 255.0f / 1023.0f;
  }

  const float kg = 1.0f - krY - kbY;
  const bool chroma = (x & ((1 << subX) - 1)) == 0 && (y & ((1 << subY) - 1)) == 0;
  const float Y = krY * R + kg * G + kbY * B;
  storeOut(yp, ypitch, x, y, outBytes, Y / 255.0f * yGain + yOffset, outFrom8);
  if (!chroma) return;
  const float U = (B - Y) / (2.0f * (1.0f - kbY));
  const float V = (R - Y) / (2.0f * (1.0f - krY));
  storeOut(up, upitch, x >> subX, y >> subY, outBytes, U / 255.0f * cGain + cOutOffset, outFrom8);
  storeOut(vp, vpitch, x >> subX, y >> subY, outBytes, V / 255.0f * cGain + cOutOffset, outFrom8);
}

// 一对源帧的场景测量：每 4 像素取一个亮度样本，算两帧的方向直方图、覆盖数与块内最大差。
// 网格与 fg_scene.cpp 的 CPU 版本逐点一致（取整、钳位、9 个 bin、幅值门限 0.02）。
// RGBA8 黑边处理（vlsfg 用）：光流输入前把黑边填成最近画面边缘像素（clamp/replicate），
// 生成帧输出前把黑边写黑。每线程一像素；in-place 安全——有效矩形内的像素只读不写，黑边
// 像素只写自己。
extern "C" __global__ void rgba_pad_border(unsigned int* buf, int width, int height, int left,
                                           int top, int right, int bottom) {
  const int x = blockIdx.x * blockDim.x + threadIdx.x;
  const int y = blockIdx.y * blockDim.y + threadIdx.y;
  if (x >= width || y >= height) return;
  const int x1 = width - right - 1, y1 = height - bottom - 1;
  if (x >= left && x <= x1 && y >= top && y <= y1) return;
  const int sx = x < left ? left : (x > x1 ? x1 : x);
  const int sy = y < top ? top : (y > y1 ? y1 : y);
  buf[static_cast<size_t>(y) * width + x] = buf[static_cast<size_t>(sy) * width + sx];
}

extern "C" __global__ void rgba_mask_border(unsigned int* buf, int width, int height, int left,
                                            int top, int right, int bottom) {
  const int x = blockIdx.x * blockDim.x + threadIdx.x;
  const int y = blockIdx.y * blockDim.y + threadIdx.y;
  if (x >= width || y >= height) return;
  if (x >= left && x < width - right && y >= top && y < height - bottom) return;
  buf[static_cast<size_t>(y) * width + x] = 0u;
}
extern "C" __global__ void scene_measure(const unsigned char* ya, int yaPitch,
                                         const unsigned char* yb, int ybPitch, int width,
                                         int height, int bytes, int step, float lumaOffset,
                                         float lumaScale, VfgGpuMeasure* out) {
  const int cols = (width + step - 1) / step;
  const int rows = (height + step - 1) / step;
  const int x = blockIdx.x * blockDim.x + threadIdx.x;
  const int y = blockIdx.y * blockDim.y + threadIdx.y;

  __shared__ float shA[9];
  __shared__ float shB[9];
  __shared__ unsigned int shCoverA, shCoverB;
  __shared__ float shSumA, shSumB, shSumA2, shSumB2, shSumAB, shSumAbs;
  const int tid = threadIdx.y * blockDim.x + threadIdx.x;
  if (tid < 9) {
    shA[tid] = 0.0f;
    shB[tid] = 0.0f;
  }
  if (tid == 0) {
    shCoverA = 0;
    shCoverB = 0;
    shSumA = shSumB = shSumA2 = shSumB2 = shSumAB = shSumAbs = 0.0f;
  }
  __syncthreads();
  // 越界的线程不清扫网格，但仍要走到最后的 __syncthreads()：块是一起同步的。
  float vA = 0.0f, vB = 0.0f, vA2 = 0.0f, vB2 = 0.0f, vAB = 0.0f, vAbs = 0.0f;
  if (x < cols && y < rows) {
    // 原始样本值（未归一化），归一化放在减/乘里做，和 CPU 的 quant.luma 等价。
    const int sx = (x * step) < (width - 1) ? (x * step) : (width - 1);
    const int sy = (y * step) < (height - 1) ? (y * step) : (height - 1);
    const auto sample = [&](const unsigned char* p, int pitch, int px, int py) -> float {
      const unsigned char* row = p + static_cast<size_t>(py) * pitch;
      if (bytes == 1) return static_cast<float>(row[px]);
      return static_cast<float>(reinterpret_cast<const unsigned short*>(row)[px]);
    };
    const float la = (sample(ya, yaPitch, sx, sy) - lumaOffset) * lumaScale;
    const float lb = (sample(yb, ybPitch, sx, sy) - lumaOffset) * lumaScale;

    // 块内最大差：非负浮点的位模式与整数同序，可以直接用整数 atomicMax。
    const float diff = fabsf(la - lb);
    vA = la;
    vB = lb;
    vA2 = la * la;
    vB2 = lb * lb;
    vAB = la * lb;
    vAbs = diff;
    atomicMax(reinterpret_cast<int*>(&out->blockMax), __float_as_int(diff));

    if (x + 1 < cols && y + 1 < rows) {
      const int nx = ((x + 1) * step) < (width - 1) ? ((x + 1) * step) : (width - 1);
      const int ny = ((y + 1) * step) < (height - 1) ? ((y + 1) * step) : (height - 1);
      const float ax1 = (sample(ya, yaPitch, nx, sy) - lumaOffset) * lumaScale;
      const float ay1 = (sample(ya, yaPitch, sx, ny) - lumaOffset) * lumaScale;
      const float bx1 = (sample(yb, ybPitch, nx, sy) - lumaOffset) * lumaScale;
      const float by1 = (sample(yb, ybPitch, sx, ny) - lumaOffset) * lumaScale;
      const float binsPerPi = 9.0f / 3.14159265358979323846f;
      const float gxa = ax1 - la, gya = ay1 - la;
      const float gxb = bx1 - lb, gyb = by1 - lb;
      const float magA = sqrtf(gxa * gxa + gya * gya);
      const float magB = sqrtf(gxb * gxb + gyb * gyb);
      if (magA > 0.02f) {
        float ang = atan2f(gya, gxa);
        if (ang < 0.0f) ang += 3.14159265358979323846f;
        int idx = static_cast<int>(ang * binsPerPi);
        idx = idx < 0 ? 0 : (idx >= 9 ? 8 : idx);
        atomicAdd(&shA[idx], magA);
        atomicAdd(&shCoverA, 1u);
      }
      if (magB > 0.02f) {
        float ang = atan2f(gyb, gxb);
        if (ang < 0.0f) ang += 3.14159265358979323846f;
        int idx = static_cast<int>(ang * binsPerPi);
        idx = idx < 0 ? 0 : (idx >= 9 ? 8 : idx);
        atomicAdd(&shB[idx], magB);
        atomicAdd(&shCoverB, 1u);
      }
    }
  }
  // 每个 warp 先做 shuffle 归约，再由 lane 0 对共享变量做一次原子加；16x16 块共 8 个 warp。
#pragma unroll
  for (int offset = 16; offset > 0; offset >>= 1) {
    vA += __shfl_down_sync(0xffffffffu, vA, offset);
    vB += __shfl_down_sync(0xffffffffu, vB, offset);
    vA2 += __shfl_down_sync(0xffffffffu, vA2, offset);
    vB2 += __shfl_down_sync(0xffffffffu, vB2, offset);
    vAB += __shfl_down_sync(0xffffffffu, vAB, offset);
    vAbs += __shfl_down_sync(0xffffffffu, vAbs, offset);
  }
  if ((tid & 31) == 0) {
    atomicAdd(&shSumA, vA);
    atomicAdd(&shSumB, vB);
    atomicAdd(&shSumA2, vA2);
    atomicAdd(&shSumB2, vB2);
    atomicAdd(&shSumAB, vAB);
    atomicAdd(&shSumAbs, vAbs);
  }
  __syncthreads();
  if (tid < 9) {
    if (shA[tid] > 0.0f) atomicAdd(&out->histA[tid], shA[tid]);
    if (shB[tid] > 0.0f) atomicAdd(&out->histB[tid], shB[tid]);
  }
  if (tid == 0) {
    atomicAdd(&out->coverA, shCoverA);
    atomicAdd(&out->coverB, shCoverB);
    atomicAdd(&out->sumA, shSumA);
    atomicAdd(&out->sumB, shSumB);
    atomicAdd(&out->sumA2, shSumA2);
    atomicAdd(&out->sumB2, shSumB2);
    atomicAdd(&out->sumAB, shSumAB);
    atomicAdd(&out->sumAbsDiff, shSumAbs);
  }
}
