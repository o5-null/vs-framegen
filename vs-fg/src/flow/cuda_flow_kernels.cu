// 原生 CUDA 稠密光流内核（ANR 无宿主 mv 时的运动来源）。
//
// 算法与调参用的 PyTorch 原型（.scratch/anr-quality/torch_flow.py，最终配置 tf_e_a6it，对应 balanced 预设）
// 一一对应：
//   7 级高斯金字塔 -> 由粗到细的稠密 Gauss-Newton（warp 上一帧及其梯度、Charbonnier 鲁棒权重、
//   9x9 结构张量窗口和（可分离盒滤波））-> 每次 GN 迭代里解一个带 alpha*Laplacian 耦合的 2x2 线性系统
//   （CLG 变分平滑，sweeps 次块内 Jacobi 扫描；T=32 的 tile + 8 圈 halo 放共享内存，48x16 线程每线程 3 行，
//   矩阵系数缓存寄存器）-> 更新幅值限幅 8 像素 + 5x5 扩散（0.5）-> 每级结束 3x3 中值（19 比较器无分支网络）->
//   全分辨率最后过一遍 r=16 的引导滤波。
//
// 所有核函数都用 extern "C" 导出，主机端按名字 cuModuleGetFunction 从 cubin 取函数。

#include <cuda_fp16.h>

namespace {

__device__ __forceinline__ int clamp_i(int v, int lo, int hi) { return min(max(v, lo), hi); }

// 双线性采样，像素坐标，边界 clamp（对应原型 grid_sample align_corners=True, border）。
__device__ __forceinline__ float sample_bilinear(const float* __restrict__ img, int w, int h,
                                                 float fx, float fy) {
  fx = fminf(fmaxf(fx, 0.0f), float(w - 1));
  fy = fminf(fmaxf(fy, 0.0f), float(h - 1));
  int x0 = int(floorf(fx));
  int y0 = int(floorf(fy));
  if (x0 > w - 1) x0 = w - 1;
  if (y0 > h - 1) y0 = h - 1;
  const int x1 = min(x0 + 1, w - 1);
  const int y1 = min(y0 + 1, h - 1);
  const float tx = fx - float(x0);
  const float ty = fy - float(y0);
  const float* r0 = img + size_t(y0) * w;
  const float* r1 = img + size_t(y1) * w;
  const float top = r0[x0] + tx * (r0[x1] - r0[x0]);
  const float bot = r1[x0] + tx * (r1[x1] - r1[x0]);
  return top + ty * (bot - top);
}

// 引导滤波里双线性上采样用的坐标映射（align_corners=False 语义，与 torch 一致）。
__device__ __forceinline__ float bilinear_align_false(const float* __restrict__ img, int w, int h,
                                                      float fx, float fy) {
  fx = fminf(fmaxf(fx, 0.0f), float(w - 1));
  fy = fminf(fmaxf(fy, 0.0f), float(h - 1));
  int x0 = int(floorf(fx));
  int y0 = int(floorf(fy));
  if (x0 > w - 1) x0 = w - 1;
  if (y0 > h - 1) y0 = h - 1;
  const int x1 = min(x0 + 1, w - 1);
  const int y1 = min(y0 + 1, h - 1);
  const float tx = fx - float(x0);
  const float ty = fy - float(y0);
  const float* r0 = img + size_t(y0) * w;
  const float* r1 = img + size_t(y1) * w;
  const float top = r0[x0] + tx * (r0[x1] - r0[x0]);
  const float bot = r1[x0] + tx * (r1[x1] - r1[x0]);
  return top + ty * (bot - top);
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. 金字塔下采样：高斯 blur(5, sigma=1) 后接 2x2 平均（等价于先水平后垂直 blur 再 avg_pool）。
//    合并权重 = 1D gaussian 与 2 点盒平均的卷积，结果严格等价，6x6 tap。
extern "C" __global__ void pyramid_down(const float* __restrict__ src, float* __restrict__ dst,
                                        int sw, int sh, int dw, int dh) {
  const int x = blockIdx.x * blockDim.x + threadIdx.x;
  const int y = blockIdx.y * blockDim.y + threadIdx.y;
  if (x >= dw || y >= dh) return;
  const float wgt[6] = {0.054488685f, 0.298690027f, 0.646821289f,
                        0.646821289f, 0.298690027f, 0.054488685f};
  const int ybase = 2 * y - 2;
  const int xbase = 2 * x - 2;
  float acc = 0.0f;
#pragma unroll
  for (int i = 0; i < 6; ++i) {
    const int sy = clamp_i(ybase + i, 0, sh - 1);
    const float* row = src + size_t(sy) * sw;
    float rowsum = 0.0f;
#pragma unroll
    for (int j = 0; j < 6; ++j) {
      const int sx = clamp_i(xbase + j, 0, sw - 1);
      rowsum += wgt[j] * row[sx];
    }
    acc += wgt[i] * rowsum;
  }
  // 6 抽头系数 wgt = 2 * (高斯 5 抽头 σ=1 与 2x 均值池化的卷积)，正常一维系数为 wgt/2；
  // 二维可分离卷积按 wgt_i * wgt_j 会多出 4 倍，因此乘 0.25 归一（等价于各维乘 0.5），
  // 保持各层亮度与全分辨率一致（原型 blur + avg_pool2d 为 1 倍）。
  dst[size_t(y) * dw + x] = 0.25f * acc;
}

// ---------------------------------------------------------------------------
// 2. 上一帧 P 的中心差分梯度（边界 replicate）。
extern "C" __global__ void compute_grad(const float* __restrict__ P, float* __restrict__ Px,
                                        float* __restrict__ Py, int w, int h) {
  const int x = blockIdx.x * blockDim.x + threadIdx.x;
  const int y = blockIdx.y * blockDim.y + threadIdx.y;
  if (x >= w || y >= h) return;
  const int xm = max(x - 1, 0), xp = min(x + 1, w - 1);
  const int ym = max(y - 1, 0), yp = min(y + 1, h - 1);
  const size_t i = size_t(y) * w + x;
  Px[i] = 0.5f * (P[size_t(y) * w + xp] - P[size_t(y) * w + xm]);
  Py[i] = 0.5f * (P[size_t(yp) * w + x] - P[size_t(ym) * w + x]);
}

// ---------------------------------------------------------------------------
// 3. warp + 残差 + 鲁棒权重 + 结构张量分量的逐像素乘积（下一步做 9x9 窗口和）。
extern "C" __global__ void warp_residual(const float* __restrict__ P, const float* __restrict__ C,
                                         const float* __restrict__ Px, const float* __restrict__ Py,
                                         const float* __restrict__ fu, const float* __restrict__ fv,
                                         float* __restrict__ oa, float* __restrict__ ob,
                                         float* __restrict__ oc, float* __restrict__ od,
                                         float* __restrict__ oe, int w, int h, float eps) {
  const int x = blockIdx.x * blockDim.x + threadIdx.x;
  const int y = blockIdx.y * blockDim.y + threadIdx.y;
  if (x >= w || y >= h) return;
  const size_t i = size_t(y) * w + x;
  const float fx = float(x) + fu[i];
  const float fy = float(y) + fv[i];
  const float pw = sample_bilinear(P, w, h, fx, fy);
  const float gx = sample_bilinear(Px, w, h, fx, fy);
  const float gy = sample_bilinear(Py, w, h, fx, fy);
  const float r = pw - C[i];
  const float wgt = 1.0f / sqrtf(r * r + eps * eps);
  oa[i] = wgt * gx * gx;
  ob[i] = wgt * gx * gy;
  oc[i] = wgt * gy * gy;
  od[i] = wgt * gx * r;
  oe[i] = wgt * gy * r;
}

// ---------------------------------------------------------------------------
// 4. 9x9 窗口和（win=4，共享内存 tile 32x32 + halo 4）并折算成 CLG 线性系统系数：
//      m = 1/det * (C+4a, -B, A+4a)  (对称 2x2)，rhs = (D, E)；Lu/Lv 在下一支扫描核里按 tile 边界算。
constexpr int kBoxWin = 4;
constexpr int kBoxTile = 32;
constexpr int kBoxTs = kBoxTile + 2 * kBoxWin;  // 40
// 动态共享内存（主机端 cuda_flow.cpp 的 kBoxSmem 必须与此一致）：5 通道 40x40 输入 tile（32 KB）
// + 5 通道 40 行 x 32 列水平 9 抽头和（25.6 KB）= 57600 B。

extern "C" __global__ void box_to_coef(const float* __restrict__ a, const float* __restrict__ b,
                                       const float* __restrict__ c, const float* __restrict__ d,
                                       const float* __restrict__ e, float4* __restrict__ mOut,
                                       float2* __restrict__ rhsOut, int w, int h, float alpha) {
  extern __shared__ float smem[];
  float* s = smem;                                  // [5][kBoxTs * kBoxTs]
  float* hs = s + 5 * kBoxTs * kBoxTs;              // [5][kBoxTs * kBoxTile]
  constexpr int kHsN = kBoxTs * kBoxTile;           // 1280
  const int tx = threadIdx.x, ty = threadIdx.y;     // 32x32
  const int bx = blockIdx.x * kBoxTile, by = blockIdx.y * kBoxTile;
  const int tid = ty * blockDim.x + tx;
  const int nthr = blockDim.x * blockDim.y;
  for (int idx = tid; idx < kBoxTs * kBoxTs; idx += nthr) {
    const int sy = idx / kBoxTs, sx = idx % kBoxTs;
    const int gy = clamp_i(by + sy - kBoxWin, 0, h - 1);
    const int gx = clamp_i(bx + sx - kBoxWin, 0, w - 1);
    const size_t gi = size_t(gy) * w + gx;
    s[0 * kBoxTs * kBoxTs + idx] = a[gi];
    s[1 * kBoxTs * kBoxTs + idx] = b[gi];
    s[2 * kBoxTs * kBoxTs + idx] = c[gi];
    s[3 * kBoxTs * kBoxTs + idx] = d[gi];
    s[4 * kBoxTs * kBoxTs + idx] = e[gi];
  }
  __syncthreads();
  // 水平 9 抽头和（可分离盒滤波第一遍）：40 行 x 32 列 x 5 通道。
  for (int idx = tid; idx < kHsN; idx += nthr) {
    const int row = idx / kBoxTile, col = idx % kBoxTile;
#pragma unroll
    for (int ch = 0; ch < 5; ++ch) {
      const float* r = s + (ch * kBoxTs + row) * kBoxTs + col;
      hs[ch * kHsN + idx] = r[0] + r[1] + r[2] + r[3] + r[4] + r[5] + r[6] + r[7] + r[8];
    }
  }
  __syncthreads();
  const int x = bx + tx, y = by + ty;
  if (x >= w || y >= h) return;
  // 垂直 9 抽头和（第二遍）：每像素只需 9x5 次共享内存读，原来 81x5 次。
  float A = 0.0f, B = 0.0f, Cc = 0.0f, D = 0.0f, E = 0.0f;
#pragma unroll
  for (int dy = 0; dy < 2 * kBoxWin + 1; ++dy) {
    const int hi = (ty + dy) * kBoxTile + tx;
    A += hs[0 * kHsN + hi];
    B += hs[1 * kHsN + hi];
    Cc += hs[2 * kHsN + hi];
    D += hs[3 * kHsN + hi];
    E += hs[4 * kHsN + hi];
  }
  const float invN = 1.0f / float((2 * kBoxWin + 1) * (2 * kBoxWin + 1));
  A *= invN;
  B *= invN;
  Cc *= invN;
  D *= invN;
  E *= invN;
  const float a2 = A + 4.0f * alpha;
  const float c2 = Cc + 4.0f * alpha;
  const float det = fmaxf(a2 * c2 - B * B, 1e-12f);
  const float inv = 1.0f / det;
  const size_t i = size_t(y) * w + x;
  mOut[i] = make_float4(c2 * inv, -B * inv, a2 * inv, 0.0f);
  rhsOut[i] = make_float2(D, E);
}

// ---------------------------------------------------------------------------
// 5. CLG 变分耦合的块内 Jacobi 扫描：每块处理 32x32 的输出 tile，带 8 圈 halo（48x48）。
//    线程布局 48x16 = 768：线程 (sx,ty) 固定负责 3 行（sy = ty, ty+16, ty+32），把该像素的
//    m00/m01/m11 与右端项 bu/bv 一次性读进寄存器，扫描循环里只读写 du/dv 两套共享数组
//    （4 x 2304 x 4B = 36864 B），省去整数除法/取模和每轮 9 平面的重载。
//    参考原型 local_clg：所有 halo 边界按 replicate（clamp 到 tile 边缘）处理，Lu/Lv 也按
//    tile 边界的四邻域求和（与原型把整块 tile 取出后做 nbr_sum 一致）。
constexpr int kSweepTile = 32;
constexpr int kSweepHalo = 8;
constexpr int kSweepTs = kSweepTile + 2 * kSweepHalo;  // 48
constexpr int kSweepPix = kSweepTs * kSweepTs;         // 2304

extern "C" __global__ void __launch_bounds__(768, 2)
clg_local_sweeps(const float4* __restrict__ mIn, const float2* __restrict__ rhsIn,
                 const float* __restrict__ fu, const float* __restrict__ fv,
                 float2* __restrict__ dOut, int w, int h, int sweeps, float alpha) {
  __shared__ float smem[4 * kSweepPix];
  float* sdu = smem;
  float* sdv = sdu + kSweepPix;
  float* snu = sdv + kSweepPix;
  float* snv = snu + kSweepPix;

  const int sx = threadIdx.x;  // 0..47
  const int ty = threadIdx.y;  // 0..15
  const int bx = blockIdx.x * kSweepTile, by = blockIdx.y * kSweepTile;
  const int xm = sx > 0 ? sx - 1 : 0;
  const int xp = sx < kSweepTs - 1 ? sx + 1 : kSweepTs - 1;
  const int gx = clamp_i(bx + sx - kSweepHalo, 0, w - 1);
  const int gxm = clamp_i(bx + xm - kSweepHalo, 0, w - 1);
  const int gxp = clamp_i(bx + xp - kSweepHalo, 0, w - 1);

  float m00[3], m01[3], m11[3], bu[3], bv[3];
  int rowIdx[3];
#pragma unroll
  for (int k = 0; k < 3; ++k) {
    const int sy = ty + k * 16;
    rowIdx[k] = sy * kSweepTs;
    const int idx = rowIdx[k] + sx;
    const int gy = clamp_i(by + sy - kSweepHalo, 0, h - 1);
    const int ym = sy > 0 ? sy - 1 : 0;
    const int yp = sy < kSweepTs - 1 ? sy + 1 : kSweepTs - 1;
    const int gym = clamp_i(by + ym - kSweepHalo, 0, h - 1);
    const int gyp = clamp_i(by + yp - kSweepHalo, 0, h - 1);
    const size_t gi = size_t(gy) * w + gx;
    const float4 mm = mIn[gi];
    const float2 rr = rhsIn[gi];
    m00[k] = mm.x;
    m01[k] = mm.y;
    m11[k] = mm.z;
    // Lu/Lv 按 tile 内坐标做 replicate 四邻域（等价原型取 tile 后 nbr_sum）。
    const float uc = fu[gi], vc = fv[gi];
    const float lu = 4.0f * uc - (fu[size_t(gy) * w + gxm] + fu[size_t(gy) * w + gxp] +
                                  fu[size_t(gym) * w + gx] + fu[size_t(gyp) * w + gx]);
    const float lv = 4.0f * vc - (fv[size_t(gy) * w + gxm] + fv[size_t(gy) * w + gxp] +
                                  fv[size_t(gym) * w + gx] + fv[size_t(gyp) * w + gx]);
    bu[k] = -(rr.x + alpha * lu);
    bv[k] = -(rr.y + alpha * lv);
    sdu[idx] = 0.0f;
    sdv[idx] = 0.0f;
  }
  __syncthreads();

  for (int s = 0; s < sweeps; ++s) {
#pragma unroll
    for (int k = 0; k < 3; ++k) {
      const int sy = ty + k * 16;
      const int idx = rowIdx[k] + sx;
      const int ym = sy > 0 ? sy - 1 : 0;
      const int yp = sy < kSweepTs - 1 ? sy + 1 : kSweepTs - 1;
      const float nbu = sdu[rowIdx[k] + xm] + sdu[rowIdx[k] + xp] +
                        sdu[ym * kSweepTs + sx] + sdu[yp * kSweepTs + sx];
      const float nbv = sdv[rowIdx[k] + xm] + sdv[rowIdx[k] + xp] +
                        sdv[ym * kSweepTs + sx] + sdv[yp * kSweepTs + sx];
      const float rhsu = bu[k] + alpha * nbu;
      const float rhsv = bv[k] + alpha * nbv;
      snu[idx] = m00[k] * rhsu + m01[k] * rhsv;
      snv[idx] = m01[k] * rhsu + m11[k] * rhsv;
    }
    __syncthreads();
    float* t = sdu;
    sdu = snu;
    snu = t;
    t = sdv;
    sdv = snv;
    snv = t;
  }

  // 只写回 tile 内部 32x32（halo 的结果丢弃）。
#pragma unroll
  for (int k = 0; k < 3; ++k) {
    const int sy = ty + k * 16;
    if (sx >= kSweepHalo && sx < kSweepHalo + kSweepTile && sy >= kSweepHalo &&
        sy < kSweepHalo + kSweepTile) {
      const int gxw = bx + sx - kSweepHalo, gyw = by + sy - kSweepHalo;
      if (gxw < w && gyw < h) {
        const int idx = rowIdx[k] + sx;
        dOut[size_t(gyw) * w + gxw] = make_float2(sdu[idx], sdv[idx]);
      }
    }
  }
}

// ---------------------------------------------------------------------------
// 6. 更新 + 扩散：u_tmp = u + clamp(du, maxStep)；u_new = 0.5*u_tmp + 0.5*box5x5(u_tmp)。
constexpr int kUpdTile = 16;
constexpr int kUpdR = 2;
constexpr int kUpdTs = kUpdTile + 2 * kUpdR;  // 20

extern "C" __global__ void apply_update_diffuse(const float* __restrict__ fu,
                                                const float* __restrict__ fv,
                                                const float2* __restrict__ d,
                                                float* __restrict__ uOut,
                                                float* __restrict__ vOut, int w, int h,
                                                float maxStep, float diffuse) {
  __shared__ float su[kUpdTs * kUpdTs];
  __shared__ float sv[kUpdTs * kUpdTs];
  const int tx = threadIdx.x, ty = threadIdx.y;
  const int bx = blockIdx.x * kUpdTile, by = blockIdx.y * kUpdTile;
  const int tid = ty * blockDim.x + tx;
  const int nthr = blockDim.x * blockDim.y;
  for (int idx = tid; idx < kUpdTs * kUpdTs; idx += nthr) {
    const int sy = idx / kUpdTs, sx = idx % kUpdTs;
    const int gy = clamp_i(by + sy - kUpdR, 0, h - 1);
    const int gx = clamp_i(bx + sx - kUpdR, 0, w - 1);
    const size_t gi = size_t(gy) * w + gx;
    float du = d[gi].x, dv = d[gi].y;
    const float mag = sqrtf(du * du + dv * dv);
    if (mag > maxStep) {
      const float sc = maxStep / mag;
      du *= sc;
      dv *= sc;
    }
    su[idx] = fu[gi] + du;
    sv[idx] = fv[gi] + dv;
  }
  __syncthreads();
  const int x = bx + tx, y = by + ty;
  if (x >= w || y >= h) return;
  float sumu = 0.0f, sumv = 0.0f;
#pragma unroll
  for (int dy = 0; dy < 2 * kUpdR + 1; ++dy) {
#pragma unroll
    for (int dx = 0; dx < 2 * kUpdR + 1; ++dx) {
      const int si = (ty + dy) * kUpdTs + (tx + dx);
      sumu += su[si];
      sumv += sv[si];
    }
  }
  const int ci = (ty + kUpdR) * kUpdTs + (tx + kUpdR);
  const float invN = 1.0f / float((2 * kUpdR + 1) * (2 * kUpdR + 1));
  const size_t oi = size_t(y) * w + x;
  uOut[oi] = (1.0f - diffuse) * su[ci] + diffuse * (sumu * invN);
  vOut[oi] = (1.0f - diffuse) * sv[ci] + diffuse * (sumv * invN);
}

// ---------------------------------------------------------------------------
// 7. 3x3 中值（分量独立，replicate 边界）。
constexpr int kMedTile = 16;
constexpr int kMedTs = kMedTile + 2;  // 18

// 19 次比较的无分支中值网络（9! 全排列验证输出恒为中位数）。
__device__ __forceinline__ float median9(float v[9]) {
#define CF_CE(i, j)                         \
  {                                         \
    const float lo = fminf(v[i], v[j]);     \
    const float hi = fmaxf(v[i], v[j]);     \
    v[i] = lo;                              \
    v[j] = hi;                              \
  }
  CF_CE(1, 2) CF_CE(4, 5) CF_CE(7, 8)
  CF_CE(0, 1) CF_CE(3, 4) CF_CE(6, 7)
  CF_CE(1, 2) CF_CE(4, 5) CF_CE(7, 8)
  CF_CE(0, 3) CF_CE(5, 8) CF_CE(4, 7)
  CF_CE(3, 6) CF_CE(1, 4) CF_CE(2, 5)
  CF_CE(4, 7) CF_CE(4, 2) CF_CE(6, 4)
  CF_CE(4, 2)
#undef CF_CE
  return v[4];
}

extern "C" __global__ void median3_flow(const float* __restrict__ uIn,
                                        const float* __restrict__ vIn, float* __restrict__ uOut,
                                        float* __restrict__ vOut, int w, int h) {
  __shared__ float su[kMedTs * kMedTs];
  __shared__ float sv[kMedTs * kMedTs];
  const int tx = threadIdx.x, ty = threadIdx.y;
  const int bx = blockIdx.x * kMedTile, by = blockIdx.y * kMedTile;
  const int tid = ty * blockDim.x + tx;
  const int nthr = blockDim.x * blockDim.y;
  for (int idx = tid; idx < kMedTs * kMedTs; idx += nthr) {
    const int sy = idx / kMedTs, sx = idx % kMedTs;
    const int gy = clamp_i(by + sy - 1, 0, h - 1);
    const int gx = clamp_i(bx + sx - 1, 0, w - 1);
    const size_t gi = size_t(gy) * w + gx;
    su[idx] = uIn[gi];
    sv[idx] = vIn[gi];
  }
  __syncthreads();
  const int x = bx + tx, y = by + ty;
  if (x >= w || y >= h) return;
  float a[9], b[9];
  int n = 0;
  for (int dy = 0; dy < 3; ++dy) {
    for (int dx = 0; dx < 3; ++dx) {
      const int si = (ty + dy) * kMedTs + (tx + dx);
      a[n] = su[si];
      b[n] = sv[si];
      ++n;
    }
  }
  const size_t oi = size_t(y) * w + x;
  uOut[oi] = median9(a);
  vOut[oi] = median9(b);
}

// ---------------------------------------------------------------------------
// 8. 光流双线性上采样 x2（align_corners=False 坐标映射，与 torch 的 interpolate 一致）。
extern "C" __global__ void upsample_flow(const float* __restrict__ uIn,
                                         const float* __restrict__ vIn, int cw, int ch,
                                         float* __restrict__ uOut, float* __restrict__ vOut,
                                         int fw, int fh) {
  const int x = blockIdx.x * blockDim.x + threadIdx.x;
  const int y = blockIdx.y * blockDim.y + threadIdx.y;
  if (x >= fw || y >= fh) return;
  const float sx = (float(x) + 0.5f) * (float(cw) / float(fw)) - 0.5f;
  const float sy = (float(y) + 0.5f) * (float(ch) / float(fh)) - 0.5f;
  const size_t oi = size_t(y) * fw + x;
  uOut[oi] = 2.0f * bilinear_align_false(uIn, cw, ch, sx, sy);
  vOut[oi] = 2.0f * bilinear_align_false(vIn, cw, ch, sx, sy);
}

// ---------------------------------------------------------------------------
// 9. 引导滤波（guide = 当前帧亮度/255，r=16，eps=0.005，1 遍）：
//    pass1 水平 33-tap box 同时算 guide, p, guide^2, guide*p（4 路）
//    pass2 垂直 33-tap box + 写系数 a,b
//    pass3 对 a,b 做水平 box；pass4 垂直 box 并输出 box(a)*guide + box(b)
//    box = 二维均值（先水平后垂直），边界 replicate。
constexpr int kGfTile = 16;
constexpr int kGfR = 16;
constexpr int kGfTw = kGfTile + 2 * kGfR;  // 48

extern "C" __global__ void guided_boxh_src(const float* __restrict__ C, const float* __restrict__ u,
                                           float* __restrict__ o0, float* __restrict__ o1,
                                           float* __restrict__ o2, float* __restrict__ o3,
                                           int w, int h) {
  __shared__ float s[4][kGfTile * kGfTw];  // 12 KB
  const int tx = threadIdx.x, ty = threadIdx.y;
  const int bx = blockIdx.x * kGfTile, by = blockIdx.y * kGfTile;
  const int tid = ty * blockDim.x + tx;
  const int nthr = blockDim.x * blockDim.y;
  for (int idx = tid; idx < kGfTile * kGfTw; idx += nthr) {
    const int row = idx / kGfTw, col = idx % kGfTw;
    const int gy = min(by + row, h - 1);
    const int gx = clamp_i(bx + col - kGfR, 0, w - 1);
    const size_t gi = size_t(gy) * w + gx;
    const float g = C[gi] * (1.0f / 255.0f);
    const float uu = u[gi];
    s[0][idx] = g;
    s[1][idx] = uu;
    s[2][idx] = g * g;
    s[3][idx] = g * uu;
  }
  __syncthreads();
  const int x = bx + tx, y = by + ty;
  if (x >= w || y >= h) return;
  const int base = ty * kGfTw + tx;
  float m0 = 0.0f, m1 = 0.0f, m2 = 0.0f, m3 = 0.0f;
#pragma unroll
  for (int dx = 0; dx < 2 * kGfR + 1; ++dx) {
    m0 += s[0][base + dx];
    m1 += s[1][base + dx];
    m2 += s[2][base + dx];
    m3 += s[3][base + dx];
  }
  const float inv = 1.0f / float(2 * kGfR + 1);
  const size_t oi = size_t(y) * w + x;
  o0[oi] = m0 * inv;
  o1[oi] = m1 * inv;
  o2[oi] = m2 * inv;
  o3[oi] = m3 * inv;
}

extern "C" __global__ void guided_coef_boxv(const float* __restrict__ t0,
                                            const float* __restrict__ t1,
                                            const float* __restrict__ t2,
                                            const float* __restrict__ t3,
                                            float* __restrict__ aOut, float* __restrict__ bOut,
                                            int w, int h, float eps) {
  __shared__ float s[4][kGfTw * kGfTile];  // 48 rows x 16 cols, 12 KB
  const int tx = threadIdx.x, ty = threadIdx.y;
  const int bx = blockIdx.x * kGfTile, by = blockIdx.y * kGfTile;
  const int tid = ty * blockDim.x + tx;
  const int nthr = blockDim.x * blockDim.y;
  for (int idx = tid; idx < kGfTw * kGfTile; idx += nthr) {
    const int row = idx / kGfTile, col = idx % kGfTile;
    const int gy = clamp_i(by + row - kGfR, 0, h - 1);
    const int gx = min(bx + col, w - 1);
    const size_t gi = size_t(gy) * w + gx;
    s[0][idx] = t0[gi];
    s[1][idx] = t1[gi];
    s[2][idx] = t2[gi];
    s[3][idx] = t3[gi];
  }
  __syncthreads();
  const int x = bx + tx, y = by + ty;
  if (x >= w || y >= h) return;
  float mI = 0.0f, mp = 0.0f, cI = 0.0f, cIp = 0.0f;
#pragma unroll
  for (int dy = 0; dy < 2 * kGfR + 1; ++dy) {
    const int si = (ty + dy) * kGfTile + tx;
    mI += s[0][si];
    mp += s[1][si];
    cI += s[2][si];
    cIp += s[3][si];
  }
  const float inv = 1.0f / float(2 * kGfR + 1);
  mI *= inv;
  mp *= inv;
  cI *= inv;
  cIp *= inv;
  const float varI = cI - mI * mI;
  const float covIp = cIp - mI * mp;
  const float a = covIp / (varI + eps);
  const float b = mp - a * mI;
  const size_t oi = size_t(y) * w + x;
  aOut[oi] = a;
  bOut[oi] = b;
}

extern "C" __global__ void box_h(const float* __restrict__ src, float* __restrict__ dst, int w,
                                 int h, int r) {
  __shared__ float s[kGfTile * kGfTw];  // 16 rows x 48 cols (r <= 16)
  const int tx = threadIdx.x, ty = threadIdx.y;
  const int bx = blockIdx.x * kGfTile, by = blockIdx.y * kGfTile;
  const int tid = ty * blockDim.x + tx;
  const int nthr = blockDim.x * blockDim.y;
  for (int idx = tid; idx < kGfTile * kGfTw; idx += nthr) {
    const int row = idx / kGfTw, col = idx % kGfTw;
    const int gy = min(by + row, h - 1);
    const int gx = clamp_i(bx + col - r, 0, w - 1);
    s[idx] = src[size_t(gy) * w + gx];
  }
  __syncthreads();
  const int x = bx + tx, y = by + ty;
  if (x >= w || y >= h) return;
  float acc = 0.0f;
  const int base = ty * kGfTw + tx;
  for (int dx = 0; dx < 2 * r + 1; ++dx) acc += s[base + dx];
  dst[size_t(y) * w + x] = acc / float(2 * r + 1);
}

extern "C" __global__ void box_v(const float* __restrict__ src, float* __restrict__ dst, int w,
                                 int h, int r) {
  __shared__ float s[kGfTw * kGfTile];  // 48 rows x 16 cols
  const int tx = threadIdx.x, ty = threadIdx.y;
  const int bx = blockIdx.x * kGfTile, by = blockIdx.y * kGfTile;
  const int tid = ty * blockDim.x + tx;
  const int nthr = blockDim.x * blockDim.y;
  for (int idx = tid; idx < kGfTw * kGfTile; idx += nthr) {
    const int row = idx / kGfTile, col = idx % kGfTile;
    const int gy = clamp_i(by + row - r, 0, h - 1);
    const int gx = min(bx + col, w - 1);
    s[idx] = src[size_t(gy) * w + gx];
  }
  __syncthreads();
  const int x = bx + tx, y = by + ty;
  if (x >= w || y >= h) return;
  float acc = 0.0f;
  for (int dy = 0; dy < 2 * r + 1; ++dy) acc += s[(ty + dy) * kGfTile + tx];
  dst[size_t(y) * w + x] = acc / float(2 * r + 1);
}

extern "C" __global__ void guided_boxv_apply(const float* __restrict__ ah,
                                             const float* __restrict__ bh,
                                             const float* __restrict__ C, float* __restrict__ out,
                                             int w, int h, int r) {
  __shared__ float sa[kGfTw * kGfTile];
  __shared__ float sb[kGfTw * kGfTile];
  const int tx = threadIdx.x, ty = threadIdx.y;
  const int bx = blockIdx.x * kGfTile, by = blockIdx.y * kGfTile;
  const int tid = ty * blockDim.x + tx;
  const int nthr = blockDim.x * blockDim.y;
  for (int idx = tid; idx < kGfTw * kGfTile; idx += nthr) {
    const int row = idx / kGfTile, col = idx % kGfTile;
    const int gy = clamp_i(by + row - r, 0, h - 1);
    const int gx = min(bx + col, w - 1);
    const size_t gi = size_t(gy) * w + gx;
    sa[idx] = ah[gi];
    sb[idx] = bh[gi];
  }
  __syncthreads();
  const int x = bx + tx, y = by + ty;
  if (x >= w || y >= h) return;
  float boxA = 0.0f, boxB = 0.0f;
  for (int dy = 0; dy < 2 * r + 1; ++dy) {
    const int si = (ty + dy) * kGfTile + tx;
    boxA += sa[si];
    boxB += sb[si];
  }
  const float inv = 1.0f / float(2 * r + 1);
  const size_t oi = size_t(y) * w + x;
  const float guide = C[oi] * (1.0f / 255.0f);
  out[oi] = (boxA * inv) * guide + (boxB * inv);
}

// ---------------------------------------------------------------------------
// 10. 输出 half2 (vx, vy)：与 motion 纹理布局一致（R16G16_FLOAT，像素/帧，current->previous）。
//     dst 尺寸可以和帧尺寸不同（粗粒度运动纹理）：此时按像素中心双线性重采样。
extern "C" __global__ void flow_output(const float* __restrict__ fu,
                                       const float* __restrict__ fv,
                                       unsigned int* __restrict__ out, int w, int h, int dw,
                                       int dh) {
  const int x = blockIdx.x * blockDim.x + threadIdx.x;
  const int y = blockIdx.y * blockDim.y + threadIdx.y;
  if (x >= dw || y >= dh) return;
  float u, v;
  if (dw == w && dh == h) {
    const size_t i = size_t(y) * w + x;
    u = fu[i];
    v = fv[i];
  } else {
    const float sx = (float(x) + 0.5f) * (float(w) / float(dw)) - 0.5f;
    const float sy = (float(y) + 0.5f) * (float(h) / float(dh)) - 0.5f;
    u = bilinear_align_false(fu, w, h, sx, sy);
    v = bilinear_align_false(fv, w, h, sx, sy);
  }
  const __half2 hv = __floats2half2_rn(u, v);
  out[size_t(y) * dw + x] = *reinterpret_cast<const unsigned int*>(&hv);
}
