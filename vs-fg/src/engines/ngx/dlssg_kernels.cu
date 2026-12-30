// CUDA kernels for vdlssg's GPU-resident path, built into bin\dlssg_kernels.cubin.
//
// They are separate from yuv_kernels.cu on purpose: that file's cubin (vsgpu_kernels.cubin) is the
// one vvfg ships and loads, so nothing here may change its contents. The three kernels below mirror
// the CPU transfers dlssg already runs (UploadColorImpl / the fused RGBA16F readback / UploadMotionImpl)
// so a resident frame differs from the CPU path by rounding alone.
//
// Differences from yuv_kernels.cu, and why:
//   - colour packs the full 10 bits from the float RGB instead of quantising to 8 bits first;
//   - the readback averages chroma over the subW x subH block, which is what YuvRowWriter and the
//     fused half readback do on the CPU (the shared rgba_to_yuv takes the top-left sample);
//   - motion is packed as half2 with a nearest-neighbour resample, matching UploadMotionImpl.
#include <cuda_fp16.h>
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

// [0,1] -> 10-bit UNORM with round-to-nearest, the same arithmetic as packRgb10 in ngx_session.cpp.
__device__ __forceinline__ unsigned int to10(float v) {
  if (!(v > 0.0f)) return 0u;
  if (v >= 1.0f) return 1023u;
  return static_cast<unsigned int>(v * 1023.0f + 0.5f);
}

__device__ __forceinline__ void storeSample(unsigned char* p, int pitch, int x, int y, int bytes,
                                            float v, int maxValue) {
  if (!(v > 0.0f)) v = 0.0f;  // also catches NaN
  if (v > float(maxValue)) v = float(maxValue);
  unsigned char* dst = p + static_cast<size_t>(y) * pitch + static_cast<size_t>(x) * bytes;
  if (bytes == 1) {
    *dst = static_cast<unsigned char>(v + 0.5f);
    return;
  }
  *reinterpret_cast<unsigned short*>(dst) = static_cast<unsigned short>(v + 0.5f);
}

}  // namespace

// Planar YUV -> packed R10G10B10A2 (alpha 3), the DLSS-G backbuffer the resident session creates.
// The float RGB is left in display-referred [0,1]: the resident path refuses HDR transfers, so no
// PQ/HLG curve is applied here (the CPU RGB10 experiment encodes because its buffer holds PQ code).
extern "C" __global__ void yuv_to_rgb10(const unsigned char* yp, int ypitch,
                                        const unsigned char* up, int upitch,
                                        const unsigned char* vp, int vpitch, unsigned int* out,
                                        int outPitchPixels, int width, int height, int subX,
                                        int subY, int inBytes, float yOff, float yScale,
                                        float cOff, float cScale, float rv, float gu, float gv,
                                        float bu) {
  const int x = blockIdx.x * blockDim.x + threadIdx.x;
  const int y = blockIdx.y * blockDim.y + threadIdx.y;
  if (x >= width || y >= height) return;

  const float yn = (load8(yp, ypitch, x, y, inBytes, 1.0f) - yOff) * yScale;
  const float cb = (load8(up, upitch, x >> subX, y >> subY, inBytes, 1.0f) - cOff) * cScale;
  const float cr = (load8(vp, vpitch, x >> subX, y >> subY, inBytes, 1.0f) - cOff) * cScale;

  const float R = yn + rv * cr;
  const float G = yn + gu * cb + gv * cr;
  const float B = yn + bu * cb;
  out[static_cast<size_t>(y) * outPitchPixels + x] =
      to10(R) | (to10(G) << 10) | (to10(B) << 20) | (3u << 30);
}

// Packed R10G10B10A2 -> planar YUV. One thread owns one chroma block: it writes that block's luma
// samples and the box-averaged chroma, so the output matches the CPU readback sample for sample.
extern "C" __global__ void rgb10_to_yuv(const unsigned int* in, int inPitchPixels,
                                        unsigned char* yp, int ypitch, unsigned char* up,
                                        int upitch, unsigned char* vp, int vpitch, int width,
                                        int height, int subW, int subH, int outBytes,
                                        float lumaOff, float lumaScale, float chromaOff,
                                        float chromaScale, int maxValue, float kr, float kb) {
  const int cx = blockIdx.x * blockDim.x + threadIdx.x;
  const int cy = blockIdx.y * blockDim.y + threadIdx.y;
  const int chromaWidth = (width + subW - 1) / subW;
  const int chromaHeight = (height + subH - 1) / subH;
  if (cx >= chromaWidth || cy >= chromaHeight) return;

  const float kg = 1.0f - kr - kb;
  float sumR = 0.0f, sumG = 0.0f, sumB = 0.0f;
  int count = 0;
  const int y0 = cy * subH;
  const int x0 = cx * subW;
  for (int dy = 0; dy < subH; ++dy) {
    const int y = y0 + dy;
    if (y >= height) break;
    for (int dx = 0; dx < subW; ++dx) {
      const int x = x0 + dx;
      if (x >= width) break;
      const unsigned int px = in[static_cast<size_t>(y) * inPitchPixels + x];
      const float R = static_cast<float>((px >> 0) & 0x3FFu) * (1.0f / 1023.0f);
      const float G = static_cast<float>((px >> 10) & 0x3FFu) * (1.0f / 1023.0f);
      const float B = static_cast<float>((px >> 20) & 0x3FFu) * (1.0f / 1023.0f);
      const float Y = kr * R + kg * G + kb * B;
      storeSample(yp, ypitch, x, y, outBytes, lumaOff + Y * lumaScale, maxValue);
      sumR += R;
      sumG += G;
      sumB += B;
      ++count;
    }
  }
  if (count == 0) return;
  const float inv = 1.0f / float(count);
  const float R = sumR * inv, G = sumG * inv, B = sumB * inv;
  const float Y = kr * R + kg * G + kb * B;
  const float cb = (B - Y) / (2.0f * (1.0f - kb));
  const float cr = (R - Y) / (2.0f * (1.0f - kr));
  storeSample(up, upitch, cx, cy, outBytes, chromaOff + cb * chromaScale, maxValue);
  storeSample(vp, vpitch, cx, cy, outBytes, chromaOff + cr * chromaScale, maxValue);
}

// Two float32 motion planes -> the runtime's R16G16_FLOAT field, nearest-neighbour when the field
// and the texture differ (a half-size estimator feeding a full-size frame).
extern "C" __global__ void motion_pack(const float* up, int upitch, const float* vp, int vpitch,
                                       unsigned short* dst, int dstPitchPixels, int width,
                                       int height, int fieldWidth, int fieldHeight) {
  const int x = blockIdx.x * blockDim.x + threadIdx.x;
  const int y = blockIdx.y * blockDim.y + threadIdx.y;
  if (x >= width || y >= height) return;
  const int sx = min(fieldWidth - 1, static_cast<int>(static_cast<long long>(x) * fieldWidth / width));
  const int sy = min(fieldHeight - 1, static_cast<int>(static_cast<long long>(y) * fieldHeight / height));
  const float u = reinterpret_cast<const float*>(reinterpret_cast<const unsigned char*>(up) +
                                                 static_cast<size_t>(sy) * upitch)[sx];
  const float v = reinterpret_cast<const float*>(reinterpret_cast<const unsigned char*>(vp) +
                                                 static_cast<size_t>(sy) * vpitch)[sx];
  const __half2 h = __floats2half2_rn(u, v);
  reinterpret_cast<__half2*>(dst + static_cast<size_t>(y) * dstPitchPixels)[x] = h;
}

// fg::measureScene's kernel, unchanged: the resident path has to judge a pair exactly like the CPU
// path does, and that code is already tuned (and tested) there.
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
