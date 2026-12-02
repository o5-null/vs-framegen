// Minimal probe for the single-context VFG question.
//
// It runs the same synthetic pair through the two ways of asking VFG for a pair's in-betweens:
//   A) the plugin's old design: one CUDA context/effect per in-between, each run once with
//      SrcImage0/SrcImage1/DstImage0 rebound and an explicit "Timestep" (free-time mode);
//   B) one CUDA context/effect, the pair bound once, "FrameMultiplier" = count+1 and one Run per
//      "FrameIndex" (the documented multiplier mode, as NVIDIA's sample and Veyra-NRVideo use).
//
// If B matches A within noise and differs from the current frame, the extra contexts are not needed.
// Raw frames can be dumped for an outside PSNR check; the probe also prints PSNR itself.
//
// Build (from vs-dlssg\test\probe):  build_vfgctxprobe.bat
// Run:  vfgctxprobe.exe  (optional: PROBE_VFG_DIR=<engine folder>, PROBE_DUMP=1)
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

// The probe links the session source directly: it reuses the driver loader, the sm_89 -> sm_86 unlock,
// the NvVFX entry points and the pack kernel, so nothing about the engine path is re-typed here.
#include "../../src/vfg_session.cpp"

namespace vfg {
namespace {

constexpr unsigned kWidth = 1920, kHeight = 1080;
constexpr unsigned kCount = 5;     // in-betweens of one pair (the plugin's multi=6)
constexpr unsigned kMultiplier = kCount + 1;

struct Frame {
  unsigned w = 0, h = 0;
  std::vector<unsigned> px;  // packed R10G10B10A2, one word per pixel
};

// A frame pair that clearly moves: a ramp plus a bright block, so an interpolated frame has to put the
// block somewhere between the two positions. A pass-through would return the second frame exactly.
Frame makeFrame(unsigned w, unsigned h, int shift, int boxX) {
  Frame f;
  f.w = w;
  f.h = h;
  f.px.assign(static_cast<size_t>(w) * h, 0);
  std::vector<float> r(w), g(w), b(w);
  for (unsigned y = 0; y < h; y++) {
    for (unsigned x = 0; x < w; x++) {
      r[x] = static_cast<float>(x + shift) / static_cast<float>(w);
      g[x] = static_cast<float>(y) / static_cast<float>(h);
      b[x] = 0.25f;
    }
    if (y > h / 3 && y < h / 3 + 400) {
      for (int x = boxX; x < boxX + 120; x++) {
        if (x >= 0 && x < static_cast<int>(w))
          r[static_cast<size_t>(x)] = 0.9f;
      }
    }
    packRow(r.data(), g.data(), b.data(), f.px.data() + static_cast<size_t>(y) * w, w, false);
  }
  return f;
}

// PSNR over the 10-bit RGB channels of two packed frames (alpha ignored).
double psnr(const Frame& a, const Frame& b) {
  if (a.px.size() != b.px.size())
    return 0.0;
  double mse = 0.0;
  for (size_t i = 0; i < a.px.size(); i++) {
    const unsigned x = a.px[i], y = b.px[i];
    for (int s = 0; s < 3; s++) {
      const int shift = s * 10;
      const double d = static_cast<double>((x >> shift) & 1023u) - static_cast<double>((y >> shift) & 1023u);
      mse += d * d;
    }
  }
  mse /= static_cast<double>(a.px.size()) * 3.0;
  if (mse <= 0.0)
    return 99.0;
  return 10.0 * std::log10(1023.0 * 1023.0 / mse);
}

// How many pixels are bit-identical, in percent; a pass-through is 100%.
double identicalPercent(const Frame& a, const Frame& b) {
  size_t same = 0;
  for (size_t i = 0; i < a.px.size() && i < b.px.size(); i++)
    if (a.px[i] == b.px[i])
      same++;
  return 100.0 * static_cast<double>(same) / static_cast<double>(a.px.size());
}

double meanAbsDiff(const Frame& a, const Frame& b) {
  double sum = 0.0;
  for (size_t i = 0; i < a.px.size(); i++) {
    const unsigned x = a.px[i], y = b.px[i];
    for (int s = 0; s < 3; s++) {
      const int shift = s * 10;
      sum += std::fabs(static_cast<double>((x >> shift) & 1023u) - static_cast<double>((y >> shift) & 1023u));
    }
  }
  return sum / (static_cast<double>(a.px.size()) * 3.0);
}

bool dump(const char* name, const Frame& f) {
  char path[512];
  std::snprintf(path, sizeof path, "%s_%ux%u.bin", name, f.w, f.h);
  FILE* file = std::fopen(path, "wb");
  if (!file)
    return false;
  const size_t written = std::fwrite(f.px.data(), 4, f.px.size(), file);
  std::fclose(file);
  return written == f.px.size();
}

struct Probe {
  CudaApi cuda;
  NvVfxApi api;
  CUdevice device = 0;
  std::string error;

  bool open() {
    const char* dir = std::getenv("PROBE_VFG_DIR");
    const std::wstring engineDir = dir && *dir ? std::wstring(dir, dir + std::strlen(dir)) : std::wstring(L"E:\\code\\dlssg-vfi\\vs-dlssg\\bin\\vfg");
    if (!cuda.load(error)) {
      std::printf("[probe] cuda: %s\n", error.c_str());
      return false;
    }
    if (!api.open(engineDir, error)) {
      std::printf("[probe] engine: %s\n", error.c_str());
      return false;
    }
    int count = 0;
    if (cuda.init_(0) != 0 || cuda.deviceGetCount(&count) != 0 || count <= 0) {
      std::printf("[probe] no CUDA device\n");
      return false;
    }
    if (cuda.deviceGet(&device, 0) != 0) {
      std::printf("[probe] cuDeviceGet failed\n");
      return false;
    }
    if (cuda.deviceGetName) {
      char name[256] = {};
      cuda.deviceGetName(name, sizeof name, device);
      std::printf("[probe] device: %s\n", name);
    }
    return true;
  }

  bool cu(int rc, const char* what) {
    if (rc == 0)
      return true;
    std::printf("[probe] %s failed: %s (%d)\n", what, cuda.errorName(rc), rc);
    return false;
  }

  bool nv(int rc, const char* what) {
    if (rc == 0)
      return true;
    std::printf("[probe] %s failed: %s (%d)\n", what, api.why(rc), rc);
    return false;
  }

  // Fill one VfgImage over an existing device buffer.
  bool image(VfgImage& img, CUdeviceptr buffer, unsigned w, unsigned h) {
    return nv(api.imageInit(&img, w, h, static_cast<int>(w * 4), reinterpret_cast<void*>(buffer),
                            kVfgRgb10a2, kVfgP32, kVfgInterleaved, kVfgCuda),
              "NvCVImage_Init");
  }

  // Path B: one context, one effect, one binding per pair, FrameMultiplier/FrameIndex.
  bool single(const Frame& a, const Frame& b, std::vector<Frame>& out) {
    std::printf("\n[probe] --- B: single context + multiplier mode ---\n");
    CUcontext ctx = nullptr;
    CUstream stream = nullptr;
    void* effect = nullptr;
    std::vector<CUdeviceptr> dst(kCount, 0);
    CUdeviceptr src[2] = {0, 0};
    std::vector<Frame> result(kCount);
    bool ok = cu(cuda.ctxCreate(&ctx, 0, device), "cuCtxCreate") && cu(cuda.streamCreate(&stream, 0), "cuStreamCreate");
    if (ok) {
      ok = nv(api.create("VideoFrameGeneration", &effect), "NvVFX_CreateEffect") &&
           nv(api.setStream(effect, "CudaStream", stream), "SetCudaStream") &&
           nv(api.setU32(effect, "InputWidth", a.w), "InputWidth") &&
           nv(api.setU32(effect, "InputHeight", a.h), "InputHeight") &&
           nv(api.setU32(effect, "Mode", kVfgModeMedium), "Mode") &&
           nv(api.setU32(effect, "AutomaticShotChangeDetectionEnabled", 0), "AutomaticShotChangeDetectionEnabled");
    }
    const double loadStart = nowMs();
    if (ok)
      ok = nv(api.load(effect), "NvVFX_Load");
    const double loadMs = nowMs() - loadStart;
    if (!ok)
      return false;
    std::printf("[probe] model load: %.0f ms\n", loadMs);

    const size_t bytes = static_cast<size_t>(a.w) * a.h * 4;
    ok = cu(cuda.memAlloc(&src[0], bytes), "cuMemAlloc src0") && cu(cuda.memAlloc(&src[1], bytes), "cuMemAlloc src1");
    for (unsigned i = 0; i < kCount && ok; i++)
      ok = cu(cuda.memAlloc(&dst[i], bytes), "cuMemAlloc dst");
    void* host = nullptr;
    if (ok)
      ok = cu(cuda.memAllocHost(&host, bytes), "cuMemAllocHost");
    if (!ok)
      return false;

    // Upload the pair once, then bind it once: the whole point of the test.
    ok = cu(cuda.memcpyHtoDAsync(src[0], a.px.data(), bytes, stream), "H2D prev") &&
         cu(cuda.memcpyHtoDAsync(src[1], b.px.data(), bytes, stream), "H2D cur") &&
         cu(cuda.streamSynchronize(stream), "stream sync after upload");
    VfgImage imgSrc[2], imgDst[kCount];
    ok = ok && image(imgSrc[0], src[0], a.w, a.h) && image(imgSrc[1], src[1], a.w, a.h);
    for (unsigned i = 0; i < kCount && ok; i++)
      ok = image(imgDst[i], dst[i], a.w, a.h);
    ok = ok && nv(api.setImage(effect, "SrcImage0", &imgSrc[0]), "SetImage SrcImage0") &&
         nv(api.setImage(effect, "SrcImage1", &imgSrc[1]), "SetImage SrcImage1") &&
         nv(api.setU32(effect, "ShotChange", 0), "SetU32 ShotChange") &&
         nv(api.setU32(effect, "FrameMultiplier", kMultiplier), "SetU32 FrameMultiplier");
    if (!ok)
      return false;

    for (unsigned i = 0; i < kCount; i++) {
      const double t0 = nowMs();
      // Only the output and the selector change; the pair stays bound.
      const bool ran = nv(api.setImage(effect, "DstImage0", &imgDst[i]), "SetImage DstImage0") &&
                       nv(api.setU32(effect, "FrameIndex", i + 1), "SetU32 FrameIndex") &&
                       nv(api.run(effect, 0), "NvVFX_Run") &&
                       cu(cuda.memcpyDtoHAsync(host, dst[i], bytes, stream), "D2H") &&
                       cu(cuda.streamSynchronize(stream), "stream sync");
      const double ms = nowMs() - t0;
      if (!ran) {
        std::printf("[probe] B index %u failed\n", i + 1);
        return false;
      }
      result[i].w = a.w;
      result[i].h = a.h;
      result[i].px.resize(static_cast<size_t>(a.w) * a.h);
      std::memcpy(result[i].px.data(), host, bytes);
      std::printf("[probe] B index=%u t=%.4f  run+copy=%.2f ms\n", i + 1, static_cast<double>(i + 1) / kMultiplier, ms);
    }

    out.swap(result);
    // Teardown, so the five-lane path gets the memory back.
    api.destroy(effect);
    cuda.memFreeHost(host);
    for (unsigned i = 0; i < kCount; i++)
      cuda.memFree(dst[i]);
    cuda.memFree(src[0]);
    cuda.memFree(src[1]);
    cuda.streamDestroy(stream);
    cuda.ctxDestroy(ctx);
    return true;
  }

  // Path A: what the plugin used to do, one context/effect per in-between, one Timestep run each.
  bool lanes(const Frame& a, const Frame& b, std::vector<Frame>& out) {
    std::printf("\n[probe] --- A: one context per in-between (old design) ---\n");
    std::vector<Frame> result(kCount);
    const size_t bytes = static_cast<size_t>(a.w) * a.h * 4;
    for (unsigned i = 0; i < kCount; i++) {
      CUcontext ctx = nullptr;
      CUstream stream = nullptr;
      void* effect = nullptr;
      CUdeviceptr src[2] = {0, 0}, dst = 0;
      void* host = nullptr;
      if (!cu(cuda.ctxCreate(&ctx, 0, device), "cuCtxCreate") || !cu(cuda.streamCreate(&stream, 0), "cuStreamCreate"))
        return false;
      const double loadStart = nowMs();
      bool ok = nv(api.create("VideoFrameGeneration", &effect), "NvVFX_CreateEffect") &&
                nv(api.setStream(effect, "CudaStream", stream), "SetCudaStream") &&
                nv(api.setU32(effect, "InputWidth", a.w), "InputWidth") &&
                nv(api.setU32(effect, "InputHeight", a.h), "InputHeight") &&
                nv(api.setU32(effect, "Mode", kVfgModeMedium), "Mode") &&
                nv(api.setU32(effect, "AutomaticShotChangeDetectionEnabled", 0), "AutomaticShotChangeDetectionEnabled") &&
                nv(api.load(effect), "NvVFX_Load") &&
                nv(api.setU32(effect, "FrameMultiplier", 0), "SetU32 FrameMultiplier 0");
      const double loadMs = nowMs() - loadStart;
      ok = ok && cu(cuda.memAlloc(&src[0], bytes), "cuMemAlloc src0") &&
           cu(cuda.memAlloc(&src[1], bytes), "cuMemAlloc src1") && cu(cuda.memAlloc(&dst, bytes), "cuMemAlloc dst") &&
           cu(cuda.memAllocHost(&host, bytes), "cuMemAllocHost");
      if (!ok)
        return false;
      VfgImage img[3];
      ok = cu(cuda.memcpyHtoDAsync(src[0], a.px.data(), bytes, stream), "H2D prev") &&
           cu(cuda.memcpyHtoDAsync(src[1], b.px.data(), bytes, stream), "H2D cur") &&
           cu(cuda.streamSynchronize(stream), "stream sync after upload") && image(img[0], src[0], a.w, a.h) &&
           image(img[1], src[1], a.w, a.h) && image(img[2], dst, a.w, a.h);
      const float t = static_cast<float>(i + 1) / static_cast<float>(kCount + 1);
      const double runStart = nowMs();
      ok = ok && nv(api.setImage(effect, "SrcImage0", &img[0]), "SetImage SrcImage0") &&
           nv(api.setImage(effect, "SrcImage1", &img[1]), "SetImage SrcImage1") &&
           nv(api.setImage(effect, "DstImage0", &img[2]), "SetImage DstImage0") &&
           nv(api.setU32(effect, "ShotChange", 0), "SetU32 ShotChange") && nv(api.setF32(effect, "Timestep", t), "SetF32 Timestep") &&
           nv(api.run(effect, 0), "NvVFX_Run") && cu(cuda.memcpyDtoHAsync(host, dst, bytes, stream), "D2H") &&
           cu(cuda.streamSynchronize(stream), "stream sync");
      const double runMs = nowMs() - runStart;
      if (!ok)
        return false;
      result[i].w = a.w;
      result[i].h = a.h;
      result[i].px.resize(static_cast<size_t>(a.w) * a.h);
      std::memcpy(result[i].px.data(), host, bytes);
      std::printf("[probe] A lane=%u t=%.4f  load=%.0f ms  run+copy=%.2f ms\n", i, static_cast<double>(t), loadMs, runMs);
      api.destroy(effect);
      cuda.memFreeHost(host);
      cuda.memFree(src[0]);
      cuda.memFree(src[1]);
      cuda.memFree(dst);
      cuda.streamDestroy(stream);
      cuda.ctxDestroy(ctx);
    }
    out.swap(result);
    return true;
  }
};

int run() {
  Probe probe;
  if (!probe.open())
    return 1;
  const Frame a = makeFrame(kWidth, kHeight, 0, 280);
  const Frame b = makeFrame(kWidth, kHeight, 8, 340);
  std::vector<Frame> singleFrames, laneFrames;
  if (!probe.single(a, b, singleFrames))
    return 1;
  if (!probe.lanes(a, b, laneFrames))
    return 1;

  std::printf("\n[probe] --- compare (t = i/%u) ---\n", kMultiplier);
  bool distinct = true, matches = true, notPassthrough = true;
  for (unsigned i = 0; i < kCount; i++) {
    const double vsLane = psnr(singleFrames[i], laneFrames[i]);
    const double vsCur = psnr(singleFrames[i], b);
    const double vsPrev = psnr(singleFrames[i], a);
    const double sameCur = identicalPercent(singleFrames[i], b);
    std::printf("[probe] i=%u t=%.4f  vs-lane=%.2f dB  vs-next=%.2f dB (identical %.1f%%)  vs-prev=%.2f dB\n", i + 1,
                static_cast<double>(i + 1) / kMultiplier, vsLane, vsCur, sameCur, vsPrev);
    if (vsLane < 40.0)
      matches = false;
    if (sameCur > 50.0)
      notPassthrough = false;
  }
  for (unsigned i = 0; i < kCount; i++)
    for (unsigned j = i + 1; j < kCount; j++)
      if (meanAbsDiff(singleFrames[i], singleFrames[j]) < 0.5)
        distinct = false;

  std::printf("\n[probe] single-context frames distinct: %s\n", distinct ? "yes" : "NO");
  std::printf("[probe] single matches the lane path (PSNR >= 40 dB at every index): %s\n", matches ? "yes" : "NO");
  std::printf("[probe] single is not a pass-through of the next frame: %s\n", notPassthrough ? "yes" : "NO");

  if (std::getenv("PROBE_DUMP")) {
    char name[64];
    for (unsigned i = 0; i < kCount; i++) {
      std::snprintf(name, sizeof name, "probeB_%u", i);
      dump(name, singleFrames[i]);
      std::snprintf(name, sizeof name, "probeA_%u", i);
      dump(name, laneFrames[i]);
    }
    dump("probe_next", b);
    dump("probe_prev", a);
    std::printf("[probe] raw frames written next to the working directory\n");
  }
  return (distinct && matches && notPassthrough) ? 0 : 2;
}

}  // namespace
}  // namespace vfg

int main(int argc, char** argv) {
  // --dump is the same switch as PROBE_DUMP, so it can be passed on a command line.
  if (argc > 1 && std::strcmp(argv[1], "--dump") == 0)
    _putenv_s("PROBE_DUMP", "1");
  return vfg::run();
}
