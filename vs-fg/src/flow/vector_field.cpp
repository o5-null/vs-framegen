// 公用矢量场计算的实现。
//
// 结构分三段：
//   1. 两条方法各自把工作场算出来，格式统一为 S10.5 定点（1/32 像素）的 int16：
//      NVOF 直接写它自己的纹理；CUDA 核写到一块 CPU 可读的矢量缓冲上；
//   2. 两条方法各自拿到「工作场的可读指针 + 行距」；
//   3. 共用的放大（Upsampler）把工作场写成 Gpu 的 half 场。第 3 段从 nvof_motion.cpp
//      搬过来，两条方法走同一份代码。
#include "flow/vector_field.h"

#include "d3d12/d3d12_ctx.h"
#include "nvof/nvof_motion.h"
#include "gpu/vsgpu_cu.h"
#include "common/fg_log.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace vdlssg {
namespace {

// 半精度转换：与本仓已有的 floatToHalfFast 同义，取最近的 half，溢出夹到最大有限值。
inline uint16_t floatToHalf(float f) {
  uint32_t bits = 0;
  std::memcpy(&bits, &f, sizeof(bits));
  const uint32_t sign = (bits >> 16) & 0x8000u;
  int32_t exp = int32_t((bits >> 23) & 0xff) - 127 + 15;
  const uint32_t mant = bits & 0x7fffffu;
  if (exp >= 31) return uint16_t(sign | 0x7bffu);
  if (exp <= 0) {
    if (exp < -10) return uint16_t(sign);
    const uint32_t m = (mant | 0x800000u) >> uint32_t(1 - exp);
    return uint16_t(sign | (m >> 13));
  }
  return uint16_t(sign | (uint32_t(exp) << 10) | (mant >> 13));
}

// ---------------------------------------------------------------------------
// 放大：工作场（grid 分辨率，S10.5 定点）双线性放大到 sink（源帧分辨率、half 场）。
// 从 nvof_motion.cpp 原样搬来；列积分表只在 sink 宽度变化时重建。
class Upsampler {
 public:
  void write(const uint8_t* field, uint32_t fieldPitch, uint32_t ow, uint32_t oh,
             const MotionSink& sink) {
    const uint32_t mw = sink.width;
    const uint32_t mh = sink.height;
    if (!mw || !mh || !ow || !oh || !sink.data) return;
    if (colX0_.size() != mw || colW_.size() != mw) {
      colX0_.resize(mw);
      colW_.resize(mw);
      for (uint32_t x = 0; x < mw; ++x) {
        const float fx = ((float(x) + 0.5f) * float(ow) / float(mw)) - 0.5f;
        const int32_t i0 = (std::max)(0, (std::min)(int32_t(ow) - 1, int32_t(std::floor(fx))));
        colX0_[x] = uint32_t(i0);
        colW_[x] = uint16_t((std::max)(0.0f, (std::min)(1.0f, fx - float(i0))) * 65535.0f + 0.5f);
      }
    }
    const size_t rowSpan = size_t(mw) * 2;
    rowTop_.resize(rowSpan);
    rowBottom_.resize(rowSpan);
    auto accumulate = [&](uint32_t gridRow, std::vector<int32_t>& out) {
      const int16_t* src = reinterpret_cast<const int16_t*>(field + size_t(gridRow) * fieldPitch);
      for (uint32_t x = 0; x < mw; ++x) {
        const uint32_t i0 = colX0_[x];
        const uint32_t i1 = (std::min)(ow - 1, i0 + 1);
        const int32_t ww = int32_t(colW_[x]);
        out[size_t(x) * 2 + 0] =
            int32_t(src[2 * i0 + 0]) * (65536 - ww) + int32_t(src[2 * i1 + 0]) * ww;
        out[size_t(x) * 2 + 1] =
            int32_t(src[2 * i0 + 1]) * (65536 - ww) + int32_t(src[2 * i1 + 1]) * ww;
      }
    };
    // S10.5 网格值 x 两个 16 位权重（各 /65536）x 1/32 = 像素。
    static const float kFlowToPixel = 1.0f / (65536.0f * 65536.0f * 32.0f);
    int32_t topRow = -1;
    for (uint32_t y = 0; y < mh; ++y) {
      const float fy = ((float(y) + 0.5f) * float(oh) / float(mh)) - 0.5f;
      const int32_t j0 = (std::max)(0, (std::min)(int32_t(oh) - 1, int32_t(std::floor(fy))));
      const int32_t wy =
          int32_t((std::max)(0.0f, (std::min)(1.0f, fy - float(j0))) * 65535.0f + 0.5f);
      const int32_t j1 = (std::min)(int32_t(oh) - 1, j0 + 1);
      if (topRow != j0) {
        accumulate(uint32_t(j0), rowTop_);
        topRow = j0;
      }
      const int32_t* bottom = rowTop_.data();
      if (j1 != j0 && wy > 0) {
        accumulate(uint32_t(j1), rowBottom_);
        bottom = rowBottom_.data();
      }
      uint16_t* dst = reinterpret_cast<uint16_t*>(static_cast<uint8_t*>(sink.data) +
                                                  size_t(y) * sink.rowPitch);
      for (uint32_t x = 0; x < mw; ++x) {
        const size_t k = size_t(x) * 2;
        // 列插值的结果已经是 65536 倍量级，再乘 16 位行权重会到 2^40 上下，必须用 int64 防溢出。
        const int64_t vx =
            int64_t(rowTop_[k + 0]) * (65536 - wy) + int64_t(bottom[k + 0]) * wy;
        const int64_t vy =
            int64_t(rowTop_[k + 1]) * (65536 - wy) + int64_t(bottom[k + 1]) * wy;
        dst[2 * x + 0] = floatToHalf(float(vx) * kFlowToPixel);
        dst[2 * x + 1] = floatToHalf(float(vy) * kFlowToPixel);
      }
    }
  }

 private:
  std::vector<uint32_t> colX0_;
  std::vector<uint16_t> colW_;
  std::vector<int32_t> rowTop_, rowBottom_;
};

}  // namespace

// ---------------------------------------------------------------------------
// 公共放大入口：外部已经算好的工作场（测试或别的插件）也走这里。
bool VectorField::writeFromField(const void* field, uint32_t fieldWidth, uint32_t fieldHeight,
                                 uint32_t fieldRowPitch, const MotionSink& sink) {
  if (!field) return false;
  Upsampler up;
  up.write(static_cast<const uint8_t*>(field), fieldRowPitch, fieldWidth, fieldHeight, sink);
  return true;
}

// ---------------------------------------------------------------------------
struct VectorField::Impl {
  ID3D12Device* device = nullptr;
  uint32_t width = 0, height = 0, grid = 4;
  uint32_t fieldWidth = 0, fieldHeight = 0;

  Upsampler up;
  bool havePrev = false;  // 上一帧的亮度已经就位（不是基准帧）

  // ---- NVOF ----
  std::unique_ptr<NvOfMotion> nvof;

  // ---- CUDA ----
  // 两条方法的差别只在这里：CUDA 用的是一整帧 8 位亮度 + 一层半分辨率金字塔。
  vsgpu::Cu cu;
  CUcontext cuCtx = nullptr;
  bool cudaLoaded = false;
  uint32_t halfWidth = 0, halfHeight = 0;
  size_t fieldBytes = 0;        // 一块矢量缓冲：vx 块 + vy 块
  bool lumaReady = false;       // 本帧亮度已读进 CPU 侧，可以算
  CUmodule module = nullptr;
  CUfunction kCoarse = nullptr, kRefine = nullptr, kDown = nullptr;
  CUstream stream = nullptr;
  CUdeviceptr lumaCur = 0;      // 当前帧整帧亮度
  CUdeviceptr lumaPrev = 0;     // 上一帧整帧亮度（滚动复制）
  CUdeviceptr curHalf = 0, prevHalf = 0;
  CUdeviceptr vecA = 0, vecB = 0;  // 交替：粗层写 A，细层读 A 写 B
  std::vector<uint8_t> lumaCpu;    // 当前帧亮度（CPU 侧）
  std::vector<int16_t> fieldCpu;   // 当前帧工作场 vx 块 + vy 块（CPU 侧，供放大读）

  void reset() {
    releaseCuda();
    nvof.reset();
    havePrev = false;
    lumaReady = false;
  }

  void releaseCuda() {
    if (cu.lib && cudaLoaded) {
      cu.ctxSetCurrent(cuCtx);
      if (stream) {
        cu.streamDestroy(stream);
        stream = nullptr;
      }
      CUdeviceptr* bufs[] = {&lumaCur, &lumaPrev, &curHalf, &prevHalf, &vecA, &vecB};
      for (CUdeviceptr* p : bufs) {
        if (*p) {
          cu.memFree(*p);
          *p = 0;
        }
      }
      if (module) {
        cu.moduleUnload(module);
        module = nullptr;
        kCoarse = kRefine = kDown = nullptr;
      }
    }
    cudaLoaded = false;
  }

  ~Impl() { reset(); }
};

// ---------------------------------------------------------------------------
VectorField::VectorField() : impl_(new Impl()) {}
VectorField::~VectorField() {
  shutdown();
  impl_.reset();
}

VectorMethod vectorMethodFromEnv(const char* envName) {
  const char* v = envName ? std::getenv(envName) : nullptr;
  if (!v) return VectorMethod::Auto;
  if (std::strcmp(v, "nvof") == 0) return VectorMethod::NvOf;
  if (std::strcmp(v, "cuda") == 0) return VectorMethod::Cuda;
  return VectorMethod::Auto;
}

bool VectorField::init(ID3D12Device* device, uint32_t width, uint32_t height, uint32_t grid,
                       VectorMethod method, std::string& error) {
  impl_->device = device;
  impl_->width = width;
  impl_->height = height;
  impl_->grid = (grid == 1 || grid == 2 || grid == 4) ? grid : 4;
  impl_->fieldWidth = (width + impl_->grid - 1) / impl_->grid;
  impl_->fieldHeight = (height + impl_->grid - 1) / impl_->grid;

  std::string nvofError = "not requested";
  if (method == VectorMethod::Auto || method == VectorMethod::NvOf) {
    auto nvof = std::make_unique<NvOfMotion>();
    // 与已有的 NVOF 引擎共用 luma 纹理：两帧历史由那张引擎保存，这里只读它的 luma(0)/luma(1)，
    // 不占第二份 R8 显存，也不在设备上再建一套光流资源。
    if (nvof->init(device, width, height, impl_->grid, impl_->nvof.get(), nvofError)) {
      method_ = VectorMethod::NvOf;
      impl_->nvof = std::move(nvof);
    } else {
      nvofError = "failed: " + nvofError;
    }
  }
  if (method_ == VectorMethod::Auto &&
      (method == VectorMethod::Auto || method == VectorMethod::Cuda)) {
    if (initCuda(error)) {
      method_ = VectorMethod::Cuda;
    }
  }
  if (method_ == VectorMethod::Auto) {
    error = "no vector field backend: nvof(" + nvofError + ")";
    return false;
  }
  FGLOG_I("vdlssg", "vector field method=%s %ux%u grid=%u", methodName(), width,
               height, impl_->grid);
  return true;
}

const char* VectorField::methodName() const {
  switch (method_) {
    case VectorMethod::NvOf: return "nvof";
    case VectorMethod::Cuda: return "cuda";
    default: return "auto";
  }
}

bool VectorField::execute(Gpu& gpu, std::string& error) {
  if (!impl_) return false;
  MotionSink sink{};
  sink.data = gpu.mapMotion(error);
  if (!sink.data) return false;
  sink.width = gpu.motionWidth();
  sink.height = gpu.motionHeight();
  sink.rowPitch = gpu.motionRowPitch();

  bool ok = false;
  if (method_ == VectorMethod::NvOf) {
    ok = executeNvOf(gpu, sink, error);
  } else {
    ok = executeCuda(gpu, sink, error);
  }
  gpu.unmapMotion();
  return ok;
}

void VectorField::reset() {
  if (!impl_) return;
  if (impl_->nvof) impl_->nvof->reset();
  // CUDA 路径的参考帧在 lumaPrev 里，不是向量场里的标记：不跨流带走，否则新的一段大位移会被
  // 当成相对上一个镜头的运动。
  impl_->havePrev = false;
  impl_->lumaReady = false;
}

void VectorField::shutdown() {
  if (impl_) impl_->reset();
}

// ---------------------------------------------------------------------------
// NVOF 路径：调用方已经把当前帧亮度写进 nvof->luma(1)、参考帧在 nvof->luma(0)。
bool VectorField::executeNvOf(Gpu& gpu, const MotionSink& sink, std::string& error) {
  const uint8_t* field = nullptr;
  uint32_t pitch = 0;
  if (!impl_->nvof->executeRaw(gpu, &field, &pitch)) {
    error = "NVOF execute failed";
    return false;
  }
  impl_->up.write(field, pitch, impl_->nvof->outWidth(), impl_->nvof->outHeight(), sink);
  return true;
}

// ---------------------------------------------------------------------------
// CUDA 路径：块匹配（vector_kernels.cu）。
//
// 两级金字塔：整帧 + 半分辨率。半分辨率上先用大半径搜索（快速吃掉大位移），再退回整帧、
// 以半分辨率结果为中心做小半径细化。工作场落在源帧 1/grid 的格点上，与 NVOF 同格式。
namespace {
// 半分辨率层的搜索半径（该层像素）：源帧 48 像素以内的大位移都在这里吃到。
constexpr int kCoarseRadius = 24;
// 整帧细化层的残差半径（源帧像素）。
constexpr int kRefineRadius = 2;
}  // namespace

bool VectorField::initCuda(std::string& error) {
  Impl& s = *impl_;
  if (!s.cu.load()) {
    error = "cuda driver library not available";
    return false;
  }
  int count = 0;
  if (s.cu.deviceGetCount(&count) != CUDA_SUCCESS || count <= 0) {
    error = "no CUDA device";
    return false;
  }
  // D3D12 插件一般只跑 0 号卡；CUDA 的设备顺序与 DXGI 不一定一致，但首次 execute 时
  // 没有可靠的 LUID 可比（Gpu 没暴露 adapter），所以按 0 号卡取 primary 上下文。
  if (s.cu.primaryCtxRetain(&s.cuCtx, 0) != CUDA_SUCCESS || !s.cuCtx) {
    error = "cuDevicePrimaryCtxRetain failed";
    return false;
  }
  if (s.cu.ctxSetCurrent(s.cuCtx) != CUDA_SUCCESS) {
    error = "cuCtxSetCurrent failed";
    return false;
  }
  // cubin 与插件 dll 同目录（与 yuv_to_rgb 那份同规则）。
  const std::wstring cubin =
      vsgpu::moduleDirectory(GetModuleHandleW(nullptr)) + L"\\vector_kernels.cubin";
  const std::string cubinUtf8 = vsgpu::toUtf8(cubin);
  if (s.cu.moduleLoad(&s.module, cubinUtf8.c_str()) != CUDA_SUCCESS) {
    error = "cuModuleLoad(" + cubinUtf8 + ") failed";
    return false;
  }
  if (s.cu.moduleGetFunction(&s.kCoarse, s.module, "vectorSearchCoarse") != CUDA_SUCCESS ||
      s.cu.moduleGetFunction(&s.kRefine, s.module, "vectorSearchRefine") != CUDA_SUCCESS ||
      s.cu.moduleGetFunction(&s.kDown, s.module, "vectorDownsample") != CUDA_SUCCESS) {
    error = "vector_kernels.cubin is missing vectorSearchCoarse / vectorSearchRefine / "
            "vectorDownsample";
    return false;
  }
  if (s.cu.streamCreate(&s.stream, CU_STREAM_NON_BLOCKING) != CUDA_SUCCESS) {
    error = "cuStreamCreate failed";
    return false;
  }

  s.halfWidth = (s.width + 1) / 2;
  s.halfHeight = (s.height + 1) / 2;
  // 一块矢量缓冲装一层：vx 块 + vy 块，各 工作场格点数 个 int16。
  // 一块矢量缓冲要同时装下两层的最大尺寸：整帧层是 fieldWidth × fieldHeight，
  // 半分辨率层按本该层像素宽 halfW 排（内核用它当 stride），可能是 fieldWidth 的
  // ⌈w/2/grid⌉ 与 ⌈w/grid⌉ 之差，取两者较大者。
  const size_t fullVecPts = size_t(s.fieldWidth) * s.fieldHeight;
  const size_t halfVecPtsMax = size_t(s.halfWidth) * s.halfHeight;
  s.fieldBytes = (std::max)(fullVecPts, halfVecPtsMax) * sizeof(int16_t) * 2;
  auto alloc = [&](CUdeviceptr* p, size_t bytes, const char* what) {
    if (s.cu.memAlloc(p, bytes) != CUDA_SUCCESS) {
      error = std::string("cuMemAlloc(") + what + ") failed";
      return false;
    }
    return true;
  };
  const size_t frameBytes = size_t(s.width) * s.height;
  const size_t halfBytes = size_t(s.halfWidth) * s.halfHeight;
  if (!alloc(&s.lumaCur, frameBytes, "luma") || !alloc(&s.lumaPrev, frameBytes, "prev luma") ||
      !alloc(&s.curHalf, halfBytes, "luma half") || !alloc(&s.prevHalf, halfBytes, "prev half") ||
      !alloc(&s.vecA, s.fieldBytes, "vec A") || !alloc(&s.vecB, s.fieldBytes, "vec B")) {
    s.releaseCuda();
    return false;
  }

  s.lumaCpu.assign(frameBytes, 0);
  s.fieldCpu.assign(size_t(s.fieldWidth) * s.fieldHeight * 2, 0);
  s.cudaLoaded = true;
  return true;
}

// 把 gpu 当前帧的亮度读进 CPU 侧。彩色纹理是 RGBA8 或 R10G10B10A2，R 通道都在第 0 字节，
// 每像素 4 字节取首字节，两份格式对「近似灰度」都够用（块匹配只在乎相对亮度）。
bool VectorField::buildLuma(Gpu& gpu, std::string& error) {
  Impl& s = *impl_;
  if (!s.cudaLoaded) {
    error = "cuda backend is not loaded";
    return false;
  }
  const uint8_t* colour = gpu.mapColor(error);
  if (!colour) return false;
  // R16G16B16A16_FLOAT 的 R 不在第 0 字节，取首字节得到的是半个指数位。按真实位深换算。
  const uint32_t bits = gpu.colorBits();
  const uint32_t pitch = gpu.colorRowPitch();
  const uint32_t w = s.width, h = s.height;
  for (uint32_t y = 0; y < h; ++y) {
    const uint8_t* src = colour + size_t(y) * pitch;
    uint8_t* dst = s.lumaCpu.data() + size_t(y) * w;
    if (bits == 8) {
      // RGBA8：第 0 字节就是 R。
      for (uint32_t x = 0; x < w; ++x) dst[x] = src[x * 4];
    } else if (bits == 10) {
      // R10G10B10A2：低位 10 位是 R，不是 10 位归一化值；块匹配只在乎相对亮度，取全值即可。
      const uint32_t* px = reinterpret_cast<const uint32_t*>(src);
      for (uint32_t x = 0; x < w; ++x) dst[x] = uint8_t((px[x] & 0x3ffu) >> 2);
    } else if (bits == 16) {
      // R16G16B16A16_FLOAT：R 是半个 float（IEEE 754 半精度）。截尾数最高 8 位做近似亮度，
      // 亮度跨度足够，顺序与 float 单调一致；取首字节会把指数位当成亮度。
      const uint16_t* px = reinterpret_cast<const uint16_t*>(src);
      for (uint32_t x = 0; x < w; ++x) {
        const uint16_t v = px[x * 4];
        dst[x] = uint8_t(((v & 0x7fffu) >> 5) | ((v >> 15) << 7));
      }
    } else {
      // 其他位深：回落到首字节（近似），仍然只看相对亮度。
      for (uint32_t x = 0; x < w; ++x) dst[x] = src[x * 4];
    }
  }
  gpu.unmapColor();
  s.lumaReady = true;
  return true;
}

// 把 CPU 侧的亮度推上显存，跑金字塔块匹配，再把工作场读回来。
bool VectorField::cudaField(std::string& error) {
  Impl& s = *impl_;
  if (s.cu.ctxSetCurrent(s.cuCtx) != CUDA_SUCCESS) {
    error = "cuCtxSetCurrent failed";
    return false;
  }
  const int fullW = int(s.width), fullH = int(s.height);
  const int halfW = int(s.halfWidth), halfH = int(s.halfHeight);
  const int halfGridW = int((s.halfWidth + s.grid - 1) / s.grid);
  const int halfGridH = int((s.halfHeight + s.grid - 1) / s.grid);
  const size_t gridPts = size_t(s.fieldWidth) * s.fieldHeight;
  const size_t halfPts = size_t(halfGridW) * halfGridH;

  // 当前帧整帧亮度上显存。
  {
    CUDA_MEMCPY2D mc{};
    mc.srcMemoryType = CU_MEMORYTYPE_HOST;
    mc.srcHost = s.lumaCpu.data();
    mc.srcPitch = size_t(s.width);
    mc.dstMemoryType = CU_MEMORYTYPE_DEVICE;
    mc.dstDevice = s.lumaCur;
    mc.WidthInBytes = size_t(s.width);
    mc.Height = s.height;
    if (s.cu.memcpy2DAsync(&mc, s.stream) != CUDA_SUCCESS) {
      error = "upload luma failed";
      return false;
    }
  }
  // 基准帧：上一帧等于当前帧，矢量自然是零场。
  if (!s.havePrev) {
    CUDA_MEMCPY2D mc{};
    mc.srcMemoryType = CU_MEMORYTYPE_DEVICE;
    mc.srcDevice = s.lumaCur;
    mc.srcPitch = size_t(s.width);
    mc.dstMemoryType = CU_MEMORYTYPE_DEVICE;
    mc.dstDevice = s.lumaPrev;
    mc.WidthInBytes = size_t(s.width);
    mc.Height = s.height;
    if (s.cu.memcpy2DAsync(&mc, s.stream) != CUDA_SUCCESS) {
      error = "seed previous luma failed";
      return false;
    }
  }

  const int blockX = 16, blockY = 4;
  auto launch = [&](CUfunction fn, int cols, int rows, void** args) {
    return s.cu.launchKernel(fn, (cols + blockX - 1) / blockX, (rows + blockY - 1) / blockY, 1,
                             blockX, blockY, 1, 0, s.stream, args, nullptr) == CUDA_SUCCESS;
  };  auto downsample = [&](CUdeviceptr src, CUdeviceptr dst) {
    CUdeviceptr s0 = src, d0 = dst;
    int sw = fullW, sh = fullH, sp = fullW, dw = halfW, dh = halfH, dp = halfW;
    void* args[] = {&s0, &sw, &sh, &sp, &d0, &dw, &dh, &dp};
    return launch(s.kDown, dw, dh, args);
  };
  if (!downsample(s.lumaPrev, s.prevHalf) || !downsample(s.lumaCur, s.curHalf)) {
    error = "vectorDownsample failed";
    return false;
  }

  const int step = int(s.grid);
  // 两个矢量缓冲都按「本层宽 × 本层高」的整块排：半分辨率层是 halfW × halfH，
  // 整帧层是 fieldWidth × fieldHeight。
  const size_t halfVecPts = size_t(halfW) * halfH;
  const CUdeviceptr halfA = s.vecA, halfB = s.vecA + halfVecPts * sizeof(int16_t);

  // 粗搜索：半分辨率层，格点边长 = grid（源帧 grid*2 像素），零矢量作中心。
  {
    CUdeviceptr ref = s.prevHalf, cur = s.curHalf, outA = halfA, outB = halfB;
    const int16_t* noPrev = nullptr;
    int w = halfW, h = halfH, pitch = halfW, st = step, radius = kCoarseRadius, shift = 32;
    void* args[] = {&ref, &cur, &w, &h, &pitch, &st, &radius, &noPrev, &noPrev, &shift, &outA,
                    &outB};
    if (!launch(s.kCoarse, halfGridW, halfGridH, args)) {
      error = "vectorSearchCoarse failed";
      return false;
    }
  }

  // 半分辨率结果放到整帧格点的中心：每源帧格点取它所在半分辨率格点的矢量。位移本身是
  // 源帧像素的 S10.5（粗层也是按源帧像素算的），可以直接当整帧层的初值。
  {
    s.fieldCpu.assign(gridPts * 2, 0);
    std::vector<int16_t> halfHost(halfVecPts * 2, 0);
    CUDA_MEMCPY2D mc{};
    // 内核把格点写成 [y * 本层宽 + x]，所以读回要按本层宽（halfW）的 stride。
    mc.srcMemoryType = CU_MEMORYTYPE_DEVICE;
    mc.srcPitch = size_t(halfW) * sizeof(int16_t);
    mc.dstMemoryType = CU_MEMORYTYPE_HOST;
    mc.dstPitch = size_t(halfW) * sizeof(int16_t);
    mc.WidthInBytes = size_t(halfW) * sizeof(int16_t);
    mc.Height = size_t(halfH);
    mc.srcDevice = halfA;
    mc.dstHost = halfHost.data();
    if (s.cu.memcpy2DAsync(&mc, s.stream) != CUDA_SUCCESS) {
      error = "read back coarse field failed";
      return false;
    }
    mc.srcDevice = halfB;
    mc.dstHost = halfHost.data() + halfVecPts;
    if (s.cu.memcpy2DAsync(&mc, s.stream) != CUDA_SUCCESS) {
      error = "read back coarse field failed";
      return false;
    }
    if (s.cu.streamSynchronize(s.stream) != CUDA_SUCCESS) {
      error = "cuda stream sync failed";
      return false;
    }
    for (uint32_t y = 0; y < s.fieldHeight; ++y) {
      for (uint32_t x = 0; x < s.fieldWidth; ++x) {
        // 源帧格点 (x,y) 落在半分辨率的 (x/2, y/2)；该层位移乘 2 → 源帧像素的 S10.5。
        const size_t hidx = size_t(y / 2) * size_t(halfW) + (x / 2);
        const int32_t vx = int32_t(halfHost[hidx]) * 2;
        const int32_t vy = int32_t(halfHost[halfVecPts + hidx]) * 2;
        const size_t didx = size_t(y) * s.fieldWidth + x;
        s.fieldCpu[didx] = int16_t((std::max)(-32768, (std::min)(32767, vx)));
        s.fieldCpu[gridPts + didx] = int16_t((std::max)(-32768, (std::min)(32767, vy)));
      }
    }
    mc.srcMemoryType = CU_MEMORYTYPE_HOST;
    mc.srcPitch = size_t(s.fieldWidth) * 2;
    mc.dstMemoryType = CU_MEMORYTYPE_DEVICE;
    mc.dstPitch = size_t(s.fieldWidth) * 2;
    mc.WidthInBytes = size_t(s.fieldWidth) * 2;
    mc.Height = s.fieldHeight;
    mc.srcHost = s.fieldCpu.data();
    mc.dstDevice = s.vecB;
    if (s.cu.memcpy2DAsync(&mc, s.stream) != CUDA_SUCCESS) {
      error = "seed refine field failed";
      return false;
    }
    mc.srcHost = s.fieldCpu.data() + gridPts;
    mc.dstDevice = s.vecB + gridPts * 2;
    if (s.cu.memcpy2DAsync(&mc, s.stream) != CUDA_SUCCESS) {
      error = "seed refine field failed";
      return false;
    }
  }

  // 细化：整帧层，以上一步的场为中心做小半径回搜。
  {
    CUdeviceptr ref = s.lumaPrev, cur = s.lumaCur;
    CUdeviceptr inVx = s.vecB, inVy = s.vecB + gridPts * 2;
    CUdeviceptr outVx = s.vecA, outVy = s.vecA + gridPts * 2;
    int w = fullW, h = fullH, pitch = fullW, st = step, radius = kRefineRadius;
    void* args[] = {&ref, &cur, &w, &h, &pitch, &st, &radius, &inVx, &inVy, &outVx, &outVy};
    if (!launch(s.kRefine, int(s.fieldWidth), int(s.fieldHeight), args)) {
      error = "vectorSearchRefine failed";
      return false;
    }
  }

  // 读回最终工作场：vx 块 + vy 块。
  {
    CUDA_MEMCPY2D mc{};
    mc.srcMemoryType = CU_MEMORYTYPE_DEVICE;
    mc.srcPitch = size_t(s.fieldWidth) * 2;
    mc.dstMemoryType = CU_MEMORYTYPE_HOST;
    mc.dstPitch = size_t(s.fieldWidth) * 2;
    mc.WidthInBytes = size_t(s.fieldWidth) * 2;
    mc.Height = s.fieldHeight;
    mc.srcDevice = s.vecA;
    mc.dstHost = s.fieldCpu.data();
    if (s.cu.memcpy2DAsync(&mc, s.stream) != CUDA_SUCCESS) {
      error = "read back field failed";
      return false;
    }
    mc.srcDevice = s.vecA + gridPts * 2;
    mc.dstHost = s.fieldCpu.data() + gridPts;
    if (s.cu.memcpy2DAsync(&mc, s.stream) != CUDA_SUCCESS) {
      error = "read back field failed";
      return false;
    }
    if (s.cu.streamSynchronize(s.stream) != CUDA_SUCCESS) {
      error = "cuda stream sync failed";
      return false;
    }
  }
  return true;
}

bool VectorField::executeCuda(Gpu& gpu, const MotionSink& sink, std::string& error) {
  Impl& s = *impl_;
  if (!s.cudaLoaded) {
    error = "cuda backend is not loaded";
    return false;
  }
  if (!s.lumaReady && !buildLuma(gpu, error)) return false;
  if (!cudaField(error)) return false;

  // 工作场布局是「整块 vx，再整块 vy」，放大段按「每格点 vx,vy 相邻」读，所以拼一份交错副本。
  const size_t gridPts = size_t(s.fieldWidth) * s.fieldHeight;
  std::vector<int16_t> interleaved(gridPts * 2);
  for (size_t i = 0; i < gridPts; ++i) {
    interleaved[i * 2 + 0] = s.fieldCpu[i];
    interleaved[i * 2 + 1] = s.fieldCpu[gridPts + i];
  }
  s.up.write(reinterpret_cast<const uint8_t*>(interleaved.data()), uint32_t(gridPts * 2 * 2),
             s.fieldWidth, s.fieldHeight, sink);

  // 这一帧变成下一帧的参考：整帧亮度滚过去，基准帧标记置位。
  s.cu.ctxSetCurrent(s.cuCtx);
  CUDA_MEMCPY2D mc{};
  mc.srcMemoryType = CU_MEMORYTYPE_DEVICE;
  mc.srcDevice = s.lumaCur;
  mc.srcPitch = size_t(s.width);
  mc.dstMemoryType = CU_MEMORYTYPE_DEVICE;
  mc.dstDevice = s.lumaPrev;
  mc.WidthInBytes = size_t(s.width);
  mc.Height = s.height;
  if (s.cu.memcpy2DAsync(&mc, s.stream) != CUDA_SUCCESS) {
    error = "roll luma failed";
    return false;
  }
  s.havePrev = true;
  s.lumaReady = false;  // 下一次是新的一帧
  return true;
}

}  // namespace vdlssg
