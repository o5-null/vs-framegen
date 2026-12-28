// 原生 CUDA 稠密光流：主机端实现（驱动 API 动态绑定、资源管理、逐级调度）。
//
// 内核在 cuda_flow_kernels.cu，随本模块编成 cuda_flow_kernels.cubin 放在 DLL 同目录。
// 这里不链接 cuda.lib / cudart，只用 LoadLibrary("nvcuda.dll") + GetProcAddress 调驱动接口，
// 这样没有 CUDA 运行时依赖，节点只要求机器装了驱动。

#include "flow/cuda_flow.h"

#include "d3d12/fg_io.h"

#include <cuda.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// 由 common/frame_gen.cpp 提供：当前 DLL 所在目录（不带结尾反斜杠）。
std::wstring fgModuleDirectory();

namespace vdlssg {
namespace {

// 参数结构在原型（.scratch/anr-quality/torch_flow.py）基础上制成预设：
// VDLSSG_ANR_FLOW_QUALITY=fast|balanced|high（默认 fast = 调优后的高速档，balanced = 原原型配置），
// 调试/调参可用 VDLSSG_ANR_FLOW_PARAMS="sweeps=16;iters=9,9,9,9,9,9,9;alpha=6" 逐项覆盖。
constexpr int kMaxLevels = 8;
constexpr int kGuidedR = 16;  // 引导滤波半径（引导滤波内核共享 tile 按 r<=16 设计，固定）
constexpr uint32_t kMinDim = 64;
constexpr unsigned kTile = 16;
// box_to_coef 可分离盒滤波动态共享内存：5 通道 40x40 输入 + 5 通道 40x32 水平和 = 57600 B。
constexpr unsigned kBoxSmem = 5u * 40u * 40u * sizeof(float) + 5u * 40u * 32u * sizeof(float);
constexpr unsigned kSweepThreads = 48u * 16u;  // clg_local_sweeps 块内线程数（48 列 x 16 行）

struct FlowParams {
  int levels = 7;                                      // 金字塔最多级数
  int iters[kMaxLevels] = {14, 10, 8, 8, 6, 6, 4, 4};  // 下标 0 = 全分辨率
  int sweeps = 24;                                     // 每次 GN 迭代内块内 Jacobi 扫描次数
  float eps = 2.0f;                                    // Charbonnier 鲁棒权重 1/sqrt(r^2 + eps^2)
  float alpha = 6.0f;                                  // CLG 变分平滑权重（乘 Laplacian）
  float maxStep = 8.0f;                                // 单次 GN 更新幅值上限（像素）
  float diffuse = 0.5f;                                // GN 更新后 5x5 扩散混合比例
  int median = 1;                                      // 每级结束是否做 3x3 中值
  float guidedEps = 0.005f;                            // 引导滤波正则
  int guidedPasses = 1;                                // 引导滤波遍数（u、v 各一遍算 1 遍）
};

void setIters(FlowParams& p, const int* it) {
  for (int i = 0; i < kMaxLevels; ++i) p.iters[i] = it[i];
}

// 预设：fast（默认，优化后的高速档）、balanced（原全量 29.888 dB 配置，仅内核提速）、
// high（更多迭代/扫描，质量优先）。
FlowParams presetParams(const char* name) {
  FlowParams p;
  if (name != nullptr && std::strcmp(name, "balanced") == 0) {
    // 原参数：iters={14,10,8,8,6,6,4}、sweeps=24（其余字段默认值即原值）。
  } else if (name != nullptr && std::strcmp(name, "high") == 0) {
    const int it[kMaxLevels] = {20, 14, 10, 8, 8, 6, 6, 4};
    setIters(p, it);
    p.sweeps = 32;
  } else {
    // fast：默认档（基准 16 帧 PSNR 29.898 dB，1080p RGBS 每对 estimate 中位 ~23 ms）。
    // 消融显示把迭代集中在便宜的中粗层（下标 1..6 与最细层同为 9 次）比堆最细层划算；
    // 中粗层再往上加（16/24/32 次）反而掉质量，sweeps 18 只能多 +0.0001 dB 却多 ~1 ms。
    const int it[kMaxLevels] = {9, 9, 9, 9, 9, 9, 9, 9};
    setIters(p, it);
    p.sweeps = 16;
  }
  return p;
}

// VDLSSG_ANR_FLOW_PARAMS 覆盖：分号分隔 key=value，未知键忽略；iters 为逗号列表。
void applyParamOverrides(FlowParams& p, const char* spec) {
  if (spec == nullptr) return;
  const std::string s(spec);
  size_t pos = 0;
  while (pos <= s.size()) {
    const size_t end = s.find(';', pos);
    const std::string kv = s.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
    pos = (end == std::string::npos) ? s.size() + 1 : end + 1;
    const size_t eq = kv.find('=');
    if (eq == std::string::npos) continue;
    const std::string key = kv.substr(0, eq);
    const std::string val = kv.substr(eq + 1);
    auto asFloat = [&](float def) {
      char* tail = nullptr;
      const double v = std::strtod(val.c_str(), &tail);
      return tail != val.c_str() ? float(v) : def;
    };
    auto asIntList = [&](int* dst) {
      size_t q = 0;
      int n = 0;
      while (q <= val.size() && n < kMaxLevels) {
        const size_t comma = val.find(',', q);
        const std::string tok =
            val.substr(q, comma == std::string::npos ? std::string::npos : comma - q);
        const int v = std::atoi(tok.c_str());
        dst[n++] = v > 0 ? v : 1;
        if (comma == std::string::npos) break;
        q = comma + 1;
      }
      for (int i = n; i < kMaxLevels; ++i) dst[i] = dst[n > 0 ? n - 1 : 0];
    };
    if (key == "levels") {
      p.levels = std::atoi(val.c_str());
    } else if (key == "iters") {
      asIntList(p.iters);
    } else if (key == "sweeps") {
      p.sweeps = std::atoi(val.c_str());
    } else if (key == "eps") {
      p.eps = asFloat(p.eps);
    } else if (key == "alpha") {
      p.alpha = asFloat(p.alpha);
    } else if (key == "max_step") {
      p.maxStep = asFloat(p.maxStep);
    } else if (key == "diffuse") {
      p.diffuse = asFloat(p.diffuse);
    } else if (key == "median") {
      p.median = std::atoi(val.c_str());
    } else if (key == "guided_eps") {
      p.guidedEps = asFloat(p.guidedEps);
    } else if (key == "guided_passes") {
      p.guidedPasses = std::atoi(val.c_str());
    }
  }
}

FlowParams selectFlowParams() {
  FlowParams p = presetParams(std::getenv("VDLSSG_ANR_FLOW_QUALITY"));
  applyParamOverrides(p, std::getenv("VDLSSG_ANR_FLOW_PARAMS"));
  if (p.levels < 1) p.levels = 1;
  if (p.levels > kMaxLevels) p.levels = kMaxLevels;
  if (p.sweeps < 1) p.sweeps = 1;
  if (p.guidedPasses < 0) p.guidedPasses = 0;
  return p;
}

inline uint32_t ceilDiv(uint32_t a, uint32_t b) { return (a + b - 1) / b; }

std::string wideToUtf8(const std::wstring& w) {
  if (w.empty()) return std::string();
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), nullptr, 0, nullptr,
                                    nullptr);
  if (n <= 0) return std::string();
  std::string s(size_t(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), s.data(), n, nullptr, nullptr);
  return s;
}

// nvcuda.dll 的最小绑定，只取用到的入口。
struct CuApi {
  HMODULE lib = nullptr;
  decltype(&cuInit) init = nullptr;
  decltype(&cuDeviceGetCount) deviceGetCount = nullptr;
  decltype(&cuDeviceGet) deviceGet = nullptr;
  decltype(&cuDeviceGetName) deviceGetName = nullptr;
  decltype(&cuDevicePrimaryCtxRetain) primaryCtxRetain = nullptr;
  decltype(&cuDevicePrimaryCtxRelease) primaryCtxRelease = nullptr;
  decltype(&cuCtxSetCurrent) ctxSetCurrent = nullptr;
  decltype(&cuModuleLoad) moduleLoad = nullptr;
  decltype(&cuModuleUnload) moduleUnload = nullptr;
  decltype(&cuModuleGetFunction) moduleGetFunction = nullptr;
  decltype(&cuFuncSetAttribute) funcSetAttribute = nullptr;
  decltype(&cuLaunchKernel) launchKernel = nullptr;
  decltype(&cuMemAlloc) memAlloc = nullptr;
  decltype(&cuMemFree) memFree = nullptr;
  decltype(&cuMemHostAlloc) memHostAlloc = nullptr;
  decltype(&cuMemFreeHost) memFreeHost = nullptr;
  decltype(&cuMemcpyHtoDAsync) memcpyHtoDAsync = nullptr;
  decltype(&cuMemcpyDtoHAsync) memcpyDtoHAsync = nullptr;
  decltype(&cuMemsetD8Async) memsetD8Async = nullptr;
  decltype(&cuStreamCreate) streamCreate = nullptr;
  decltype(&cuStreamDestroy) streamDestroy = nullptr;
  decltype(&cuStreamSynchronize) streamSynchronize = nullptr;
  decltype(&cuGetErrorName) getErrorName = nullptr;

  bool load(std::string& error) {
    lib = LoadLibraryW(L"nvcuda.dll");
    if (!lib) {
      error = "CUDA flow: cannot load nvcuda.dll";
      return false;
    }
    std::string missing;
    bool ok = true;
    auto take = [&](const char* name, auto& fn) {
      fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(lib, name));
      if (!fn) {
        ok = false;
        if (!missing.empty()) missing += ", ";
        missing += name;
      }
    };
    auto takeVer = [&](const char* name_v2, const char* name_v1, auto& fn) {
      using Fn = std::remove_reference_t<decltype(fn)>;
      fn = reinterpret_cast<Fn>(GetProcAddress(lib, name_v2));
      if (!fn) fn = reinterpret_cast<Fn>(GetProcAddress(lib, name_v1));
      if (!fn) {
        ok = false;
        if (!missing.empty()) missing += ", ";
        missing += name_v2;
      }
    };
    take("cuInit", init);
    take("cuDeviceGetCount", deviceGetCount);
    take("cuDeviceGet", deviceGet);
    take("cuDeviceGetName", deviceGetName);
    take("cuDevicePrimaryCtxRetain", primaryCtxRetain);
    take("cuDevicePrimaryCtxRelease", primaryCtxRelease);
    take("cuCtxSetCurrent", ctxSetCurrent);
    take("cuModuleLoad", moduleLoad);
    take("cuModuleUnload", moduleUnload);
    take("cuModuleGetFunction", moduleGetFunction);
    take("cuFuncSetAttribute", funcSetAttribute);
    take("cuLaunchKernel", launchKernel);
    takeVer("cuMemAlloc_v2", "cuMemAlloc", memAlloc);
    takeVer("cuMemFree_v2", "cuMemFree", memFree);
    take("cuMemHostAlloc", memHostAlloc);
    take("cuMemFreeHost", memFreeHost);
    takeVer("cuMemcpyHtoDAsync_v2", "cuMemcpyHtoDAsync", memcpyHtoDAsync);
    takeVer("cuMemcpyDtoHAsync_v2", "cuMemcpyDtoHAsync", memcpyDtoHAsync);
    take("cuMemsetD8Async", memsetD8Async);
    take("cuStreamCreate", streamCreate);
    takeVer("cuStreamDestroy_v2", "cuStreamDestroy", streamDestroy);
    take("cuStreamSynchronize", streamSynchronize);
    take("cuGetErrorName", getErrorName);
    if (!ok) {
      error = "CUDA flow: nvcuda.dll is missing symbols: " + missing;
      unload();
      return false;
    }
    return true;
  }

  void unload() {
    if (lib) {
      FreeLibrary(lib);
      lib = nullptr;
    }
  }
};

std::string cuError(CuApi& cu, const char* what, CUresult rc) {
  const char* name = nullptr;
  if (cu.getErrorName) cu.getErrorName(rc, &name);
  char buf[256];
  std::snprintf(buf, sizeof(buf), "CUDA flow: %s failed (%s %d)", what, name ? name : "error",
                int(rc));
  return buf;
}

// 两帧 8 位亮度的并行提取（输出为 0..255 float，与 PyTorch 原型一致）。
bool extractLumaPair(const fg::PlaneView& prev, const fg::PlaneView& cur, const fg::ColorFormat& fmt,
                     uint32_t w, uint32_t h, float* prevOut, float* curOut, std::string& error) {
  if (fmt.space == fg::ColorSpace::Rgb) {
    // RGBS：平面 float32，按 Rec.709 亮度系数取 0..255 标度。
    for (int p = 0; p < 3; ++p) {
      if (!prev.data[p] || !cur.data[p]) {
        error = "CUDA flow: RGBS plane pointer is null";
        return false;
      }
    }
    fgParallelRows(h, [&](uint32_t y0, uint32_t y1) {
      for (uint32_t y = y0; y < y1; ++y) {
        const float* pr = reinterpret_cast<const float*>(prev.data[0] + size_t(y) * prev.stride[0]);
        const float* pg = reinterpret_cast<const float*>(prev.data[1] + size_t(y) * prev.stride[1]);
        const float* pb = reinterpret_cast<const float*>(prev.data[2] + size_t(y) * prev.stride[2]);
        const float* cr = reinterpret_cast<const float*>(cur.data[0] + size_t(y) * cur.stride[0]);
        const float* cg = reinterpret_cast<const float*>(cur.data[1] + size_t(y) * cur.stride[1]);
        const float* cb = reinterpret_cast<const float*>(cur.data[2] + size_t(y) * cur.stride[2]);
        float* op = prevOut + size_t(y) * w;
        float* oc = curOut + size_t(y) * w;
        for (uint32_t x = 0; x < w; ++x) {
          op[x] = 255.0f * (0.2126f * pr[x] + 0.7152f * pg[x] + 0.0722f * pb[x]);
          oc[x] = 255.0f * (0.2126f * cr[x] + 0.7152f * cg[x] + 0.0722f * cb[x]);
        }
      }
    });
    return true;
  }
  if (fmt.space != fg::ColorSpace::Yuv) {
    error = "CUDA flow: unsupported colour space";
    return false;
  }
  // YUV：只用 Y 平面（data[0]），按位深与 range 线性映射到 0..255。
  if (!prev.data[0] || !cur.data[0]) {
    error = "CUDA flow: Y plane pointer is null";
    return false;
  }
  if (fmt.bits < 8 || fmt.bits > 16) {
    error = "CUDA flow: unsupported bit depth";
    return false;
  }
  const int bits = fmt.bits;
  const uint32_t maxv = bits >= 16 ? 0xFFFFu : ((1u << bits) - 1u);
  const uint32_t mask = maxv;
  const int lo = fmt.fullRange ? 0 : int(16u << (bits - 8));
  const int hi = fmt.fullRange ? int(maxv) : int(235u << (bits - 8));
  const int span = hi - lo;
  const float scale = 255.0f / float(span);
  const bool wide = fmt.bytesPerSample() == 2;
  fgParallelRows(h, [&](uint32_t y0, uint32_t y1) {
    for (uint32_t y = y0; y < y1; ++y) {
      float* op = prevOut + size_t(y) * w;
      float* oc = curOut + size_t(y) * w;
      if (!wide) {
        const uint8_t* pp = prev.data[0] + size_t(y) * prev.stride[0];
        const uint8_t* pc = cur.data[0] + size_t(y) * cur.stride[0];
        for (uint32_t x = 0; x < w; ++x) {
          int dp = int(pp[x]) - lo;
          if (dp < 0) dp = 0;
          if (dp > span) dp = span;
          int dc = int(pc[x]) - lo;
          if (dc < 0) dc = 0;
          if (dc > span) dc = span;
          op[x] = float(dp) * scale;
          oc[x] = float(dc) * scale;
        }
      } else {
        const uint16_t* pp = reinterpret_cast<const uint16_t*>(prev.data[0] + size_t(y) * prev.stride[0]);
        const uint16_t* pc = reinterpret_cast<const uint16_t*>(cur.data[0] + size_t(y) * cur.stride[0]);
        for (uint32_t x = 0; x < w; ++x) {
          int dp = int(uint32_t(pp[x]) & mask) - lo;
          if (dp < 0) dp = 0;
          if (dp > span) dp = span;
          int dc = int(uint32_t(pc[x]) & mask) - lo;
          if (dc < 0) dc = 0;
          if (dc > span) dc = span;
          op[x] = float(dp) * scale;
          oc[x] = float(dc) * scale;
        }
      }
    }
  });
  return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// CudaFlow::Impl
struct CudaFlow::Impl {
  CuApi cu;
  CUdevice dev = 0;
  CUcontext ctx = nullptr;
  bool haveCtx = false;
  CUmodule mod = nullptr;
  CUstream stream = nullptr;

  CUfunction kDown = nullptr, kGrad = nullptr, kWarp = nullptr, kBox = nullptr,
             kSweep = nullptr, kUpdate = nullptr, kMedian = nullptr, kUpsample = nullptr,
             kGuideH = nullptr, kGuideCoef = nullptr, kBoxH = nullptr, kBoxV = nullptr,
             kGuideApply = nullptr, kOut = nullptr;

  uint32_t width = 0, height = 0;
  size_t pixels = 0;
  int levelCount = 0;
  uint32_t lw[kMaxLevels]{}, lh[kMaxLevels]{};
  size_t lOff[kMaxLevels]{};
  size_t totalPix = 0;
  FlowParams params;  // 运行时参数（预设 + env 覆盖，见 FlowParams）

  // 设备缓冲（float 元素个数视字段而定，见注释）。
  CUdeviceptr prevPyr = 0, curPyr = 0;  // totalPix 个 float（各级亮度拼接）
  CUdeviceptr px = 0, py = 0;           // pixels 个 float（上一帧梯度）
  CUdeviceptr fa = 0, fb = 0, fc = 0, fd = 0, fe = 0;  // pixels 个 float（warp 残差分量/临时）
  CUdeviceptr mCoef = 0;                // pixels 个 float4（CLG 系数）
  CUdeviceptr rhs = 0;                  // pixels 个 float2（CLG 右端项）
  CUdeviceptr dField = 0;               // pixels 个 float2（GN 更新量）
  CUdeviceptr uBuf[2]{0, 0};            // pixels 个 float（光流水平分量，双缓冲）
  CUdeviceptr vBuf[2]{0, 0};            // pixels 个 float（光流垂直分量，双缓冲）
  CUdeviceptr outHalf = 0;              // pixels 个 uint32（half2 输出）

  // pinned 主机缓冲（由驱动分配，DMA 直通）。
  float* prevHost = nullptr;
  float* curHost = nullptr;
  uint32_t* outHost = nullptr;

  bool loaded = false;
  bool broken = false;

  std::vector<CUdeviceptr> owned;  // 已申请的显存，releaseAll 统一释放

  ~Impl() { releaseAll(); }

  CUdeviceptr at(CUdeviceptr base, size_t elemOffset) const {
    return base + elemOffset * sizeof(float);
  }

  bool allocDevice(CUdeviceptr& p, size_t bytes, const char* what, std::string& error) {
    const CUresult rc = cu.memAlloc(&p, bytes);
    if (rc != CUDA_SUCCESS) {
      error = cuError(cu, what, rc);
      return false;
    }
    owned.push_back(p);
    return true;
  }

  bool allocHostMem(void** p, size_t bytes, const char* what, std::string& error) {
    const CUresult rc = cu.memHostAlloc(p, bytes, 0);
    if (rc != CUDA_SUCCESS) {
      error = cuError(cu, what, rc);
      return false;
    }
    return true;
  }

  bool resolve(const char* name, CUfunction& fn, std::string& error) {
    const CUresult rc = cu.moduleGetFunction(&fn, mod, name);
    if (rc != CUDA_SUCCESS) {
      error = cuError(cu, name, rc);
      return false;
    }
    return true;
  }

  // 统一的核函数启动：参数按值传进来，取地址交给驱动。
  template <typename... Args>
  bool launch(const char* name, CUfunction fn, uint32_t gx, uint32_t gy, uint32_t bx, uint32_t by,
              unsigned smem, std::string& error, Args... args) {
    void* params[] = {static_cast<void*>(&args)...};
    const CUresult rc = cu.launchKernel(fn, gx, gy, 1, bx, by, 1, smem, stream, params, nullptr);
    if (rc != CUDA_SUCCESS) {
      error = std::string(name) + ": " + cuError(cu, "cuLaunchKernel", rc);
      return false;
    }
    return true;
  }

  void releaseAll() {
    if (cu.lib) {
      if (haveCtx) cu.ctxSetCurrent(ctx);
      if (stream) {
        cu.streamSynchronize(stream);
        cu.streamDestroy(stream);
        stream = nullptr;
      }
      for (CUdeviceptr p : owned) {
        if (p) cu.memFree(p);
      }
      owned.clear();
      if (prevHost) {
        cu.memFreeHost(prevHost);
        prevHost = nullptr;
      }
      if (curHost) {
        cu.memFreeHost(curHost);
        curHost = nullptr;
      }
      if (outHost) {
        cu.memFreeHost(outHost);
        outHost = nullptr;
      }
      if (mod) {
        cu.moduleUnload(mod);
        mod = nullptr;
      }
      if (haveCtx) {
        cu.primaryCtxRelease(dev);
        haveCtx = false;
      }
      cu.unload();
    }
    prevPyr = curPyr = px = py = fa = fb = fc = fd = fe = 0;
    mCoef = rhs = dField = outHalf = 0;
    uBuf[0] = uBuf[1] = vBuf[0] = vBuf[1] = 0;
    kDown = kGrad = kWarp = kBox = kSweep = kUpdate = kMedian = kUpsample = nullptr;
    kGuideH = kGuideCoef = kBoxH = kBoxV = kGuideApply = kOut = nullptr;
    ctx = nullptr;
    dev = 0;
    levelCount = 0;
    totalPix = 0;
    loaded = false;
    broken = false;
  }

  bool init(uint32_t w, uint32_t h, std::string& error) {
    if (loaded) return true;
    if (w < kMinDim || h < kMinDim) {
      error = "CUDA flow: frame smaller than 64x64";
      return false;
    }
    width = w;
    height = h;
    pixels = size_t(w) * h;

    if (!cu.load(error)) return false;

    CUresult rc = cu.init(0);
    if (rc != CUDA_SUCCESS) {
      error = cuError(cu, "cuInit", rc);
      releaseAll();
      return false;
    }
    int count = 0;
    rc = cu.deviceGetCount(&count);
    if (rc != CUDA_SUCCESS || count <= 0) {
      error = rc == CUDA_SUCCESS ? "CUDA flow: no CUDA device" : cuError(cu, "cuDeviceGetCount", rc);
      releaseAll();
      return false;
    }
    // 设备默认 0 号卡；多卡环境可用 VDLSSG_ANR_CUDA_DEVICE 指定序号。
    int ordinal = 0;
    if (const char* env = std::getenv("VDLSSG_ANR_CUDA_DEVICE")) {
      const int v = std::atoi(env);
      if (v >= 0 && v < count) ordinal = v;
    }
    rc = cu.deviceGet(&dev, ordinal);
    if (rc != CUDA_SUCCESS) {
      error = cuError(cu, "cuDeviceGet", rc);
      releaseAll();
      return false;
    }
    rc = cu.primaryCtxRetain(&ctx, dev);
    if (rc != CUDA_SUCCESS) {
      error = cuError(cu, "cuDevicePrimaryCtxRetain", rc);
      releaseAll();
      return false;
    }
    haveCtx = true;
    rc = cu.ctxSetCurrent(ctx);
    if (rc != CUDA_SUCCESS) {
      error = cuError(cu, "cuCtxSetCurrent", rc);
      releaseAll();
      return false;
    }

    // cubin 与 DLL 放在同一目录（随构建产物部署）。
    const std::string cubinPath = wideToUtf8(fgModuleDirectory() + L"\\cuda_flow_kernels.cubin");
    rc = cu.moduleLoad(&mod, cubinPath.c_str());
    if (rc != CUDA_SUCCESS) {
      error = cuError(cu, "cuModuleLoad", rc) + " [" + cubinPath + "]";
      releaseAll();
      return false;
    }
    const bool ok =
        resolve("pyramid_down", kDown, error) && resolve("compute_grad", kGrad, error) &&
        resolve("warp_residual", kWarp, error) && resolve("box_to_coef", kBox, error) &&
        resolve("clg_local_sweeps", kSweep, error) && resolve("apply_update_diffuse", kUpdate, error) &&
        resolve("median3_flow", kMedian, error) && resolve("upsample_flow", kUpsample, error) &&
        resolve("guided_boxh_src", kGuideH, error) && resolve("guided_coef_boxv", kGuideCoef, error) &&
        resolve("box_h", kBoxH, error) && resolve("box_v", kBoxV, error) &&
        resolve("guided_boxv_apply", kGuideApply, error) && resolve("flow_output", kOut, error);
    if (!ok) {
      releaseAll();
      return false;
    }
    // box_to_coef 的可分离盒滤波需要 57.6 KB 动态共享内存，超过默认 48 KB 上限，必须显式放开。
    rc = cu.funcSetAttribute(kBox, CU_FUNC_ATTRIBUTE_MAX_DYNAMIC_SHARED_SIZE_BYTES,
                             int(kBoxSmem));
    if (rc != CUDA_SUCCESS) {
      error = cuError(cu, "cuFuncSetAttribute(box_to_coef)", rc);
      releaseAll();
      return false;
    }
    rc = cu.streamCreate(&stream, CU_STREAM_NON_BLOCKING);
    if (rc != CUDA_SUCCESS) {
      error = cuError(cu, "cuStreamCreate", rc);
      releaseAll();
      return false;
    }

    params = selectFlowParams();
    // 金字塔尺寸（逐级 floor 半尺寸，与 torch avg_pool2d 一致），最多 params.levels 级、最粗不低于 8x8。
    {
      int n = 0;
      uint32_t cw = width, ch = height;
      size_t off = 0;
      for (int i = 0; i < params.levels; ++i) {
        lw[i] = cw;
        lh[i] = ch;
        lOff[i] = off;
        off += size_t(cw) * ch;
        n = i + 1;
        const uint32_t nw = cw / 2, nh = ch / 2;
        if (nw < 8 || nh < 8) break;
        cw = nw;
        ch = nh;
      }
      levelCount = n;
      totalPix = off;
    }

    // 一次性申请全部设备缓冲。
    const size_t nf = pixels;
    const bool allocOk =
        allocDevice(prevPyr, totalPix * sizeof(float), "cuMemAlloc(pyramid prev)", error) &&
        allocDevice(curPyr, totalPix * sizeof(float), "cuMemAlloc(pyramid cur)", error) &&
        allocDevice(px, nf * sizeof(float), "cuMemAlloc(px)", error) &&
        allocDevice(py, nf * sizeof(float), "cuMemAlloc(py)", error) &&
        allocDevice(fa, nf * sizeof(float), "cuMemAlloc(fa)", error) &&
        allocDevice(fb, nf * sizeof(float), "cuMemAlloc(fb)", error) &&
        allocDevice(fc, nf * sizeof(float), "cuMemAlloc(fc)", error) &&
        allocDevice(fd, nf * sizeof(float), "cuMemAlloc(fd)", error) &&
        allocDevice(fe, nf * sizeof(float), "cuMemAlloc(fe)", error) &&
        allocDevice(mCoef, nf * 4 * sizeof(float), "cuMemAlloc(mCoef)", error) &&
        allocDevice(rhs, nf * 2 * sizeof(float), "cuMemAlloc(rhs)", error) &&
        allocDevice(dField, nf * 2 * sizeof(float), "cuMemAlloc(dField)", error) &&
        allocDevice(uBuf[0], nf * sizeof(float), "cuMemAlloc(u0)", error) &&
        allocDevice(vBuf[0], nf * sizeof(float), "cuMemAlloc(v0)", error) &&
        allocDevice(uBuf[1], nf * sizeof(float), "cuMemAlloc(u1)", error) &&
        allocDevice(vBuf[1], nf * sizeof(float), "cuMemAlloc(v1)", error) &&
        allocDevice(outHalf, nf * sizeof(uint32_t), "cuMemAlloc(outHalf)", error);
    if (!allocOk) {
      releaseAll();
      return false;
    }
    if (!allocHostMem(reinterpret_cast<void**>(&prevHost), nf * sizeof(float),
                      "cuMemHostAlloc(prev luma)", error) ||
        !allocHostMem(reinterpret_cast<void**>(&curHost), nf * sizeof(float),
                      "cuMemHostAlloc(cur luma)", error) ||
        !allocHostMem(reinterpret_cast<void**>(&outHost), nf * sizeof(uint32_t),
                      "cuMemHostAlloc(flow out)", error)) {
      releaseAll();
      return false;
    }

    loaded = true;
    return true;
  }

  bool compute(const fg::PlaneView& prev, const fg::PlaneView& cur, const fg::ColorFormat& format,
               const FlowSink& sink, std::string& error) {
    if (!loaded) {
      error = "CUDA flow: not initialised";
      return false;
    }
    if (broken) {
      error = "CUDA flow: disabled after earlier device error";
      return false;
    }
    if (!sink.data || sink.width == 0 || sink.height == 0) {
      error = "CUDA flow: invalid motion sink";
      return false;
    }
    if (size_t(sink.width) * sink.height > pixels) {
      error = "CUDA flow: motion sink larger than the frame";
      return false;
    }
    if (sink.rowPitch < size_t(sink.width) * 4) {
      error = "CUDA flow: motion sink row pitch too small";
      return false;
    }
    CUresult rc = cu.ctxSetCurrent(ctx);
    if (rc != CUDA_SUCCESS) {
      error = cuError(cu, "cuCtxSetCurrent", rc);
      return false;
    }

#define CF_LAUNCH(expr)          \
  do {                           \
    if (!(expr)) {               \
      broken = true;             \
      return false;              \
    }                            \
  } while (0)
#define CF_CU(rcExpr, what)                  \
  do {                                       \
    rc = (rcExpr);                           \
    if (rc != CUDA_SUCCESS) {                \
      error = cuError(cu, what, rc);         \
      broken = true;                         \
      return false;                          \
    }                                        \
  } while (0)

    // 1) 提取两帧亮度到 pinned 主机缓冲。
    if (!extractLumaPair(prev, cur, format, width, height, prevHost, curHost, error)) {
      return false;
    }

    // 2) 上传两帧全分辨率亮度并建好全部层的金字塔。
    CF_CU(cu.memcpyHtoDAsync(prevPyr, prevHost, pixels * sizeof(float), stream),
          "cuMemcpyHtoDAsync(prev luma)");
    CF_CU(cu.memcpyHtoDAsync(curPyr, curHost, pixels * sizeof(float), stream),
          "cuMemcpyHtoDAsync(cur luma)");
    for (int li = 1; li < levelCount; ++li) {
      const uint32_t sw = lw[li - 1], sh = lh[li - 1], dw = lw[li], dh = lh[li];
      const uint32_t gx = ceilDiv(dw, kTile), gy = ceilDiv(dh, kTile);
      CF_LAUNCH(launch("pyramid_down", kDown, gx, gy, kTile, kTile, 0, error,
                       at(prevPyr, lOff[li - 1]), at(prevPyr, lOff[li]), int(sw), int(sh), int(dw),
                       int(dh)));
      CF_LAUNCH(launch("pyramid_down", kDown, gx, gy, kTile, kTile, 0, error,
                       at(curPyr, lOff[li - 1]), at(curPyr, lOff[li]), int(sw), int(sh), int(dw),
                       int(dh)));
    }

    // 3) 由粗到细：每级 GN 迭代（warp -> 窗口和 -> CLG 扫描 -> 更新+扩散），中值，最后引导滤波。
    int curIdx = 0;
    for (int li = levelCount - 1; li >= 0; --li) {
      const uint32_t w = lw[li], h = lh[li];
      const uint32_t gx = ceilDiv(w, kTile), gy = ceilDiv(h, kTile);
      const uint32_t gx32 = ceilDiv(w, 32), gy32 = ceilDiv(h, 32);
      const CUdeviceptr P = at(prevPyr, lOff[li]);
      const CUdeviceptr C = at(curPyr, lOff[li]);

      if (li < levelCount - 1) {
        CF_LAUNCH(launch("upsample_flow", kUpsample, gx, gy, kTile, kTile, 0, error,
                         uBuf[curIdx], vBuf[curIdx], int(lw[li + 1]), int(lh[li + 1]),
                         uBuf[1 - curIdx], vBuf[1 - curIdx], int(w), int(h)));
        curIdx ^= 1;
      } else {
        // 最粗层：零初始化（只清当前层尺寸范围，后面各级由 upsample 覆盖）。
        CF_CU(cu.memsetD8Async(uBuf[curIdx], 0, size_t(w) * h * sizeof(float), stream),
              "cuMemsetD8Async(u)");
        CF_CU(cu.memsetD8Async(vBuf[curIdx], 0, size_t(w) * h * sizeof(float), stream),
              "cuMemsetD8Async(v)");
      }

      CF_LAUNCH(launch("compute_grad", kGrad, gx, gy, kTile, kTile, 0, error, P, px, py, int(w),
                       int(h)));

      for (int it = 0; it < params.iters[li]; ++it) {
        CF_LAUNCH(launch("warp_residual", kWarp, gx, gy, kTile, kTile, 0, error, P, C, px, py,
                         uBuf[curIdx], vBuf[curIdx], fa, fb, fc, fd, fe, int(w), int(h),
                         params.eps));
        CF_LAUNCH(launch("box_to_coef", kBox, gx32, gy32, 32, 32, kBoxSmem, error, fa, fb, fc, fd,
                         fe, mCoef, rhs, int(w), int(h), params.alpha));
        CF_LAUNCH(launch("clg_local_sweeps", kSweep, gx32, gy32, 48, 16, 0, error, mCoef, rhs,
                         uBuf[curIdx], vBuf[curIdx], dField, int(w), int(h), params.sweeps,
                         params.alpha));
        CF_LAUNCH(launch("apply_update_diffuse", kUpdate, gx, gy, kTile, kTile, 0, error,
                         uBuf[curIdx], vBuf[curIdx], dField, uBuf[1 - curIdx], vBuf[1 - curIdx],
                         int(w), int(h), params.maxStep, params.diffuse));
        curIdx ^= 1;
      }

      if (params.median) {
        CF_LAUNCH(launch("median3_flow", kMedian, gx, gy, kTile, kTile, 0, error, uBuf[curIdx],
                         vBuf[curIdx], uBuf[1 - curIdx], vBuf[1 - curIdx], int(w), int(h)));
        curIdx ^= 1;
      }

      if (li == 0 && params.guidedPasses > 0) {
        // 全分辨率引导滤波：guide = 当前帧亮度/255，r=16，eps=0.005；每遍对 u、v 各做一次。
        // 临时缓冲循环使用 px,py,fa,fb,fc,fd,fe（此时都空闲）。
        const CUdeviceptr U = uBuf[curIdx];
        const CUdeviceptr V = vBuf[curIdx];
        // 原型对 u、v 分别做 guided_filter；两者不能共用系数。
        for (int pass = 0; pass < 2 * params.guidedPasses; ++pass) {
          const CUdeviceptr Pflow = (pass & 1) == 0 ? U : V;
          CF_LAUNCH(launch("guided_boxh_src", kGuideH, gx, gy, kTile, kTile, 0, error, C, Pflow, px,
                           py, fa, fb, int(w), int(h)));
          CF_LAUNCH(launch("guided_coef_boxv", kGuideCoef, gx, gy, kTile, kTile, 0, error, px, py,
                           fa, fb, fc, fd, int(w), int(h), params.guidedEps));
          CF_LAUNCH(launch("box_h", kBoxH, gx, gy, kTile, kTile, 0, error, fc, fe, int(w), int(h),
                           kGuidedR));
          CF_LAUNCH(launch("box_h", kBoxH, gx, gy, kTile, kTile, 0, error, fd, px, int(w), int(h),
                           kGuidedR));
          CF_LAUNCH(launch("guided_boxv_apply", kGuideApply, gx, gy, kTile, kTile, 0, error, fe, px,
                           C, Pflow, int(w), int(h), kGuidedR));
        }
      }
    }

    // 4) 输出 half2 到 motion 槽尺寸，拷回 pinned 缓冲，再按行写进调用方的映射内存。
    const uint32_t ow = sink.width, oh = sink.height;
    CF_LAUNCH(launch("flow_output", kOut, ceilDiv(ow, kTile), ceilDiv(oh, kTile), kTile, kTile, 0,
                     error, uBuf[curIdx], vBuf[curIdx], outHalf, int(width), int(height), int(ow),
                     int(oh)));
    CF_CU(cu.memcpyDtoHAsync(outHost, outHalf, size_t(ow) * oh * sizeof(uint32_t), stream),
          "cuMemcpyDtoHAsync(flow out)");
    CF_CU(cu.streamSynchronize(stream), "cuStreamSynchronize");

    fgParallelRows(oh, [&](uint32_t y0, uint32_t y1) {
      for (uint32_t y = y0; y < y1; ++y) {
        std::memcpy(sink.data + size_t(y) * sink.rowPitch, outHost + size_t(y) * ow,
                    size_t(ow) * sizeof(uint32_t));
      }
    });

#undef CF_LAUNCH
#undef CF_CU
    return true;
  }
};

// ---------------------------------------------------------------------------
CudaFlow::CudaFlow() : impl_(new Impl()) {}
CudaFlow::~CudaFlow() = default;

bool CudaFlow::init(uint32_t width, uint32_t height, std::string& error) {
  return impl_ && impl_->init(width, height, error);
}

void CudaFlow::shutdown() {
  if (impl_) impl_->releaseAll();
}

bool CudaFlow::ready() const { return impl_ && impl_->loaded && !impl_->broken; }

bool CudaFlow::compute(const fg::PlaneView& prev, const fg::PlaneView& cur,
                       const fg::ColorFormat& format, const FlowSink& sink, std::string& error) {
  if (!impl_) {
    error = "CUDA flow: not constructed";
    return false;
  }
  return impl_->compute(prev, cur, format, sink, error);
}

}  // namespace vdlssg
