// 原生 CUDA 稠密光流（ANR 无宿主 mv 时的运动来源）。
//
// 通过 nvcuda.dll 的驱动 API 加载同目录下的 cuda_flow_kernels.cubin，纯 CUDA 内核完成
// 两帧 8 位亮度之间的稠密光流（金字塔 + 由粗到细的 LK/CLG + 引导滤波），不依赖 NVOF、
// OpenCV 或任何外部运行时。资源（设备缓冲、pinned 主机缓冲、stream、CUDA context）在 init
// 时一次申请，compute 复用，任何一步失败都返回错误字符串，由调用方决定回退。

#pragma once

#include "common/fg_types.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace vdlssg {

// 一个 2 倍对的光流输出槽：半精度 (vx, vy) 交错，一个 uint32 一个像素（R16G16），
// 单位是像素/帧，方向 current -> previous（与 DLSS-G motion 纹理约定一致）。
struct FlowSink {
  uint8_t* data = nullptr;
  uint32_t width = 0;
  uint32_t height = 0;
  size_t rowPitch = 0;
};

class CudaFlow {
 public:
  CudaFlow();
  ~CudaFlow();
  CudaFlow(const CudaFlow&) = delete;
  CudaFlow& operator=(const CudaFlow&) = delete;

  // 按帧尺寸初始化：加载 cubin、建 context/stream、申请全部缓冲。错误写 error。
  bool init(uint32_t width, uint32_t height, std::string& error);
  // 释放全部资源（可重复调用）。
  void shutdown();
  bool ready() const;

  // 计算 prev -> cur 两帧之间的光流（输出放在 sink 里，方向为 cur -> prev）。
  // 格式支持 RGBS(float32 planar) 与 planar YUV（只读 Y 平面，8/10/12/16 bit）。
  bool compute(const fg::PlaneView& prev, const fg::PlaneView& cur, const fg::ColorFormat& format,
               const FlowSink& sink, std::string& error);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace vdlssg
