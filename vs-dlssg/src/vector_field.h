// 公用矢量场（光流）计算入口：给必须吃运动矢量的插件用，目前是 DLSS-SR。
//
// 插件本身只认「半精度 vx/vy 像素/帧」这一种矢量，形状即 Gpu::mapMotion() 的缓冲。
// 怎么得到这个场由这里决定：
//   NvOf — NVIDIA 光流引擎（nvofapi64.dll，D3D12），驱动级，质量最好，需要 NV 卡；
//   Cuda — 本项目的 CUDA 核（vector_kernels.cu），金字塔 + 块匹配，任何卡都能跑。
// 内部统一是「工作场」：S10.5 定点（1/32 像素），与 NVOF 的原生输出同格式；
// 最后一段公共放大把它写进 Gpu 的 half 场，两条方法只在「怎么算工作场」上不同。
#pragma once

#include <d3d12.h>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace vdlssg {

class Gpu;

// 方法选择。Auto 先试 NVOF，装不上再退 CUDA；NvOf/Cuda 是强制（调试、对照用）。
enum class VectorMethod { Auto = 0, NvOf = 1, Cuda = 2 };

// 用环境变量覆盖选择（"nvof" / "cuda" / 其他 = Auto）。
VectorMethod vectorMethodFromEnv(const char* envName);

// 放大目标：与 Gpu::mapMotion() 的缓冲完全同格式（half，vx/vy 像素，行间距字节）。
struct MotionSink {
  void* data = nullptr;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t rowPitch = 0;
};

class VectorField {
 public:
  VectorField();
  ~VectorField();

  // width/height 是源帧尺寸，grid 是工作场相对源帧的下采样（1/2/4，与 NVOF 的网格一致）。
  // 失败时 error 里是两条方法各自的原因，ready() 保持 false。
  bool init(ID3D12Device* device, uint32_t width, uint32_t height, uint32_t grid,
            VectorMethod method, std::string& error);
  bool ready() const { return method_ != VectorMethod::Auto; }

  VectorMethod method() const { return method_; }
  const char* methodName() const;

  // 引擎自己管两帧历史（第 0 次调用没有参考帧，返回 false，不算错误）。
  // 流重启、seek 之后调 reset()，下一帧就是新的基准。
  bool execute(Gpu& gpu, std::string& error);
  void reset();

  // 用外部已经算好的工作场（S10.5 定点，grid 分辨率，任意行距）填 sink。
  // 测试、或者别的插件自己算出的矢量，都复用这段放大。
  static bool writeFromField(const void* field, uint32_t fieldWidth, uint32_t fieldHeight,
                             uint32_t fieldRowPitch, const MotionSink& sink);

  void shutdown();

 private:
  struct Impl;
  bool initCuda(std::string& error);
  bool executeNvOf(Gpu& gpu, const MotionSink& sink, std::string& error);
  bool executeCuda(Gpu& gpu, const MotionSink& sink, std::string& error);

  std::unique_ptr<Impl> impl_;
  VectorMethod method_ = VectorMethod::Auto;
};

}  // namespace vdlssg
