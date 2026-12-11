// 公用矢量场计算的实现。
//
// 结构分三段：
//   1. 两条方法各自把工作场算出来，格式统一为 S10.5 定点（1/32 像素）的 int16：
//      NVOF 直接写它自己的纹理；CUDA 核写到一块 CPU 可读的矢量缓冲上；
//   2. 两条方法各自拿到「工作场的可读指针 + 行距」；
//   3. 共用的放大（Upsampler）把工作场写成 Gpu 的 half 场。第 3 段从 nvof_motion.cpp
//      搬过来，两条方法走同一份代码。
#include "vector_field.h"

#include "d3d12_ctx.h"
#include "nvof_motion.h"
#include "vsgpu_cu.h"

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
        const int32_t vx = rowTop_[k + 0] * (65536 - wy) + bottom[k + 0] * wy;
        const int32_t vy = rowTop_[k + 1] * (65536 - wy) + bottom[k + 1] * wy;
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
  vsgpu::Cu cu;
  bool cudaLoaded = false;
  CUmodule module = nullptr;
  CUfunction kCoarse = nullptr, kRefine = nullptr;
  // 显存里的两层亮度（上一帧、当前帧），8 位整帧；两块矢量缓冲交替使用。
  CUdeviceptr lumaPrev = 0, lumaCur = 0;
  CUdeviceptr vecA = 0, vecB = 0;
  std::vector<uint8_t> lumaPrevCpu, lumaCurCpu;
  std::vector<int16_t> fieldCpu;  // 工作场（CPU）

  void reset() {
    if (cu.lib) {
      cudaLoaded = false;
    }
    nvof.reset();
    havePrev = false;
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
    if (nvof->init(device, width, height, impl_->grid, nvofError)) {
      impl_->nvof = std::move(nvof);
      method_ = VectorMethod::NvOf;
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
  std::fprintf(stderr, "[vdlssg] vector field method=%s %ux%u grid=%u\n", methodName(), width,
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
  impl_->havePrev = false;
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
// CUDA 路径：块匹配。
bool VectorField::initCuda(std::string& error) {
  Impl& s = *impl_;
  if (!s.cu.load()) {
    error = "cuda driver library not available";
    return false;
  }
  // 按当前线程的 D3D 设备去找对应 CU / CUDA 设备；这里只做启用，具体上下文留给 execute。
  error = "cuda vector field path is not wired yet";
  return false;
}

bool VectorField::executeCuda(Gpu& gpu, const MotionSink& sink, std::string& error) {
  (void)gpu;
  (void)sink;
  (void)error;
  return false;
}

}  // namespace vdlssg
