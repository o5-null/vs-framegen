// Minimal probe for running several VFG effects concurrently inside one CUDA context.
//
// Question: the plugin now uses one context/effect and asks for a pair's in-betweens with
// FrameMultiplier/FrameIndex. Can the same context host several effects, each bound to the same pair
// and each given a disjoint slice of the FrameIndex values, to overlap their GPU work on separate
// streams? If yes, multi-effect is a way to raise throughput without a second GPU.
//
// It measures, on one synthetic pair (1920x1080, medium, 8x = 7 in-betweens):
//   B0) one effect, all 7 indices, runs submitted back to back, copies after the last run.
//   M)  N effects in the same context, one non-blocking stream each, index i goes to effect i%N.
//   S)  optional control: N effects but one shared stream, to show whether the streams mattered.
//
// Every M/S frame is compared with B0 by hash and PSNR. A mismatch means the effects share state the
// SDK does not isolate; identical frames plus a lower wall time means the overlap is usable.
//
// Build (from vs-dlssg\test\probe):  build_vfgmultiefx.bat
// Run:  vfgmultiefx.exe [count] [shared|block]
//   count   effects to create (default 2)
//   shared  put every effect on one stream instead of one stream each
//   block   give each effect a contiguous index range instead of round-robin
// Env: PROBE_VFG_DIR overrides the engine folder.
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
constexpr unsigned kCount = 7;   // in-betweens of one pair (the plugin's multi=8)
constexpr unsigned kRounds = 6;  // first rounds warm up modules/clocks; steady drops the first two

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

// FNV-1a over the packed words: enough to say "bit-identical" without pulling in a crypto library.
unsigned long long hash64(const Frame& f) {
  unsigned long long h = 1469598103934665603ull;
  const unsigned char* p = reinterpret_cast<const unsigned char*>(f.px.data());
  const size_t n = f.px.size() * 4;
  for (size_t i = 0; i < n; i++) {
    h ^= p[i];
    h *= 1099511628211ull;
  }
  return h;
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

// One effect plus everything it owns. The source pair is shared by the context, so only the
// per-index output buffers and pinned readback slots live here.
struct Efx {  // "Effect" is already taken by the session source
  void* handle = nullptr;
  CUstream stream = nullptr;
  bool ownsStream = false;
  std::vector<unsigned> indices;  // global FrameIndex - 1 values this effect produces
  std::vector<CUdeviceptr> dst;
  std::vector<VfgImage> imgDst;
  std::vector<void*> host;
};

struct Probe {
  CudaApi cuda;
  NvVfxApi api;
  CUdevice device = 0;
  std::string error;

  bool open() {
    const char* dir = std::getenv("PROBE_VFG_DIR");
    const std::wstring engineDir =
        dir && *dir ? std::wstring(dir, dir + std::strlen(dir)) : std::wstring(L"E:\\code\\dlssg-vfi\\vs-dlssg\\bin\\vfg");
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

  bool image(VfgImage& img, CUdeviceptr buffer, unsigned w, unsigned h) {
    return nv(api.imageInit(&img, w, h, static_cast<int>(w * 4), reinterpret_cast<void*>(buffer), kVfgRgb10a2, kVfgP32,
                            kVfgInterleaved, kVfgCuda),
              "NvCVImage_Init");
  }

  size_t freeBytes() {
    size_t free = 0, total = 0;
    if (!cuda.memGetInfo || cuda.memGetInfo(&free, &total) != 0)
      return 0;
    return free;
  }

  // Build one effect on the context that is already current. Load is the expensive step, so it is
  // timed and the free VRAM is printed after each one to show whether the model is shared or copied.
  bool loadEffect(Efx& fx, const Frame& a, unsigned mode) {
    const double t0 = nowMs();
    if (!nv(api.create("VideoFrameGeneration", &fx.handle), "NvVFX_CreateEffect") ||
        !nv(api.setStream(fx.handle, "CudaStream", fx.stream), "SetCudaStream") ||
        !nv(api.setU32(fx.handle, "InputWidth", a.w), "InputWidth") ||
        !nv(api.setU32(fx.handle, "InputHeight", a.h), "InputHeight") ||
        !nv(api.setU32(fx.handle, "Mode", mode), "Mode") ||
        !nv(api.setU32(fx.handle, "AutomaticShotChangeDetectionEnabled", 0), "AutomaticShotChangeDetectionEnabled") ||
        !nv(api.load(fx.handle), "NvVFX_Load"))
      return false;
    std::printf("[probe] effect load: %.0f ms  free=%zu MiB\n", nowMs() - t0, freeBytes() >> 20);
    return true;
  }

  bool allocEffect(Efx& fx, const Frame& a) {
    const size_t bytes = static_cast<size_t>(a.w) * a.h * 4;
    fx.dst.resize(fx.indices.size());
    fx.imgDst.resize(fx.indices.size());
    fx.host.resize(fx.indices.size());
    for (size_t k = 0; k < fx.indices.size(); k++) {
      if (!cu(cuda.memAlloc(&fx.dst[k], bytes), "cuMemAlloc dst") ||
          !cu(cuda.memAllocHost(&fx.host[k], bytes), "cuMemAllocHost") || !image(fx.imgDst[k], fx.dst[k], a.w, a.h))
        return false;
    }
    return true;
  }

  // Bind the pair once, select multiplier mode once. Every later Run only changes the output image and
  // the FrameIndex, which is what keeps the SDK from treating each in-between as a new pair.
  bool bindPair(Efx& fx, const VfgImage& src0, const VfgImage& src1) {
    return nv(api.setImage(fx.handle, "SrcImage0", const_cast<VfgImage*>(&src0)), "SetImage SrcImage0") &&
           nv(api.setImage(fx.handle, "SrcImage1", const_cast<VfgImage*>(&src1)), "SetImage SrcImage1") &&
           nv(api.setU32(fx.handle, "ShotChange", 0), "SetU32 ShotChange") &&
           nv(api.setU32(fx.handle, "FrameMultiplier", kCount + 1), "SetU32 FrameMultiplier");
  }

  // Submit this effect's whole slice without waiting, then queue the readbacks on the same stream.
  // Separate output buffers per index make the "consume before the next Run" rule a non-issue.
  bool submit(Efx& fx) {
    for (size_t k = 0; k < fx.indices.size(); k++) {
      if (!nv(api.setImage(fx.handle, "DstImage0", &fx.imgDst[k]), "SetImage DstImage0") ||
          !nv(api.setU32(fx.handle, "FrameIndex", fx.indices[k] + 1), "SetU32 FrameIndex") ||
          !nv(api.run(fx.handle, 0), "NvVFX_Run"))
        return false;
    }
    const size_t bytes = static_cast<size_t>(kWidth) * kHeight * 4;
    for (size_t k = 0; k < fx.indices.size(); k++)
      if (!cu(cuda.memcpyDtoHAsync(fx.host[k], fx.dst[k], bytes, fx.stream), "D2H"))
        return false;
    return true;
  }

  bool finish(Efx& fx) { return cu(cuda.streamSynchronize(fx.stream), "stream sync"); }

  void destroy(Efx& fx) {
    if (fx.handle && api.destroy)
      api.destroy(fx.handle);
    for (void* host : fx.host)
      if (host)
        cuda.memFreeHost(host);
    for (CUdeviceptr p : fx.dst)
      if (p)
        cuda.memFree(p);
    if (fx.stream && fx.ownsStream)
      cuda.streamDestroy(fx.stream);
    fx = Efx{};
  }

  // One context holds a baseline effect (all indices) and N cooperating effects. Each round runs both
  // on the *same* new pair, alternating which goes first, so GPU clock drift and pair content cancel:
  // the B0/M ratio is measured inside one round instead of across two phases seconds apart. Returns the
  // last round's frames; mismatchedRounds counts rounds where any multi frame differed from B0's.
  bool compare(unsigned n, bool sharedStream, bool blockRanges, const std::vector<Frame>& prevs,
               const std::vector<Frame>& curs, std::vector<Frame>& baseOut, std::vector<Frame>& multiOut,
               std::vector<double>& baseWalls, std::vector<double>& multiWalls, unsigned mode,
               unsigned& mismatchedRounds) {
    const Frame& a = prevs[0];
    CUcontext ctx = nullptr;
    CUstream shared = nullptr;
    CUstream upload = nullptr;
    CUdeviceptr src[2] = {0, 0};
    VfgImage imgSrc[2];
    const size_t bytes = static_cast<size_t>(a.w) * a.h * 4;
    mismatchedRounds = 0;

    if (!cu(cuda.ctxCreate(&ctx, 0, device), "cuCtxCreate"))
      return false;
    // 0x1 is CU_STREAM_NON_BLOCKING; this translation unit has no CUDA header, only the minimal loader.
    if (sharedStream && !cu(cuda.streamCreate(&shared, 0x1u), "cuStreamCreate shared"))
      return false;
    if (!cu(cuda.streamCreate(&upload, 0), "cuStreamCreate upload"))
      return false;

    bool ok = cu(cuda.memAlloc(&src[0], bytes), "cuMemAlloc src0") && cu(cuda.memAlloc(&src[1], bytes), "cuMemAlloc src1") &&
              image(imgSrc[0], src[0], a.w, a.h) && image(imgSrc[1], src[1], a.w, a.h);

    // Baseline: every index through one effect, the shape the plugin uses today.
    Efx base;
    for (unsigned i = 0; i < kCount; i++)
      base.indices.push_back(i);
    base.ownsStream = true;
    if (ok)
      ok = cu(cuda.streamCreate(&base.stream, 0x1u), "cuStreamCreate baseline");
    if (ok)
      ok = loadEffect(base, a, mode);
    if (ok)
      ok = allocEffect(base, a);

    std::vector<Efx> fx(n);
    for (unsigned i = 0; i < n && ok; i++) {
      fx[i].indices = indexSlice(i, n, blockRanges);
      fx[i].stream = sharedStream ? shared : nullptr;
      fx[i].ownsStream = !sharedStream;
      if (!sharedStream)
        ok = cu(cuda.streamCreate(&fx[i].stream, 0x1u), "cuStreamCreate effect");
      if (ok)
        ok = loadEffect(fx[i], a, mode);
      if (ok)
        ok = allocEffect(fx[i], a);
    }

    for (size_t r = 0; r < kRounds && ok; r++) {
      ok = cu(cuda.memcpyHtoDAsync(src[0], prevs[r].px.data(), bytes, upload), "H2D prev") &&
           cu(cuda.memcpyHtoDAsync(src[1], curs[r].px.data(), bytes, upload), "H2D cur") &&
           cu(cuda.streamSynchronize(upload), "upload sync");
      if (!ok)
        break;
      ok = bindPair(base, imgSrc[0], imgSrc[1]);
      for (unsigned i = 0; i < n && ok; i++)
        ok = bindPair(fx[i], imgSrc[0], imgSrc[1]);
      if (!ok)
        break;

      // Alternate the order: a fixed order would let the first-run effect always pay the cache misses.
      const bool multiFirst = (r % 2) == 0;
      double wallMulti = 0.0, wallBase = 0.0;
      auto runMulti = [&]() {
        const double t = nowMs();
        for (unsigned i = 0; i < n && ok; i++)
          ok = submit(fx[i]);
        for (unsigned i = 0; i < n && ok; i++)
          ok = finish(fx[i]);
        wallMulti = nowMs() - t;
      };
      auto runBase = [&]() {
        const double t = nowMs();
        ok = submit(base) && finish(base);
        wallBase = nowMs() - t;
      };
      if (multiFirst) {
        runMulti();
        runBase();
      } else {
        runBase();
        runMulti();
      }
      if (!ok)
        break;
      baseWalls.push_back(wallBase);
      multiWalls.push_back(wallMulti);

      // Compare every round, not just the last: a concurrent effect must not leak state into another.
      bool sameRound = true;
      for (unsigned i = 0; i < n; i++)
        for (size_t k = 0; k < fx[i].indices.size(); k++)
          if (std::memcmp(base.host[fx[i].indices[k]], fx[i].host[k], bytes) != 0)
            sameRound = false;
      if (!sameRound)
        mismatchedRounds++;
    }

    auto grab = [&](const Efx& e, std::vector<Frame>& out) {
      out.assign(kCount, Frame{});
      for (size_t k = 0; k < e.indices.size(); k++) {
        Frame& f = out[e.indices[k]];
        f.w = a.w;
        f.h = a.h;
        f.px.resize(static_cast<size_t>(a.w) * a.h);
        std::memcpy(f.px.data(), e.host[k], bytes);
      }
    };
    if (ok) {
      grab(base, baseOut);
      multiOut.assign(kCount, Frame{});
      for (unsigned i = 0; i < n; i++) {
        std::vector<Frame> part;
        grab(fx[i], part);
        for (size_t k = 0; k < fx[i].indices.size(); k++)
          multiOut[fx[i].indices[k]] = std::move(part[fx[i].indices[k]]);
      }
    }

    for (unsigned i = 0; i < n; i++)
      destroy(fx[i]);
    destroy(base);
    if (shared)
      cuda.streamDestroy(shared);
    cuda.streamDestroy(upload);
    cuda.memFree(src[0]);
    cuda.memFree(src[1]);
    cuda.ctxDestroy(ctx);
    return ok;
  }

  // Round-robin spreads the t values evenly; block ranges keep each effect's indices increasing, which
  // would matter if the SDK's per-effect state expected a monotonic sequence.
  static std::vector<unsigned> indexSlice(unsigned which, unsigned n, bool block) {
    std::vector<unsigned> v;
    for (unsigned i = 0; i < kCount; i++) {
      if (block) {
        const unsigned per = (kCount + n - 1) / n;
        const unsigned lo = which * per, hi = (which + 1) * per;
        if (i >= lo && i < hi)
          v.push_back(i);
      } else if (i % n == which) {
        v.push_back(i);
      }
    }
    return v;
  }
};

int run(int argc, char** argv) {
  unsigned n = 2;
  bool shared = false, block = false, dumpRaw = false, high = false;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "shared") == 0)
      shared = true;
    else if (std::strcmp(argv[i], "block") == 0)
      block = true;
    else if (std::strcmp(argv[i], "high") == 0)
      high = true;
    else if (std::strcmp(argv[i], "--dump") == 0)
      dumpRaw = true;
    else if (argv[i][0] >= '0' && argv[i][0] <= '9')
      n = static_cast<unsigned>(std::atoi(argv[i]));
  }
  if (n < 1)
    n = 1;
  if (n > kCount)
    n = kCount;
  const unsigned mode = high ? kVfgModeHigh : kVfgModeMedium;

  Probe probe;
  if (!probe.open())
    return 1;
  // Every round is a different pair, so nothing can be served from a cached pair state. The cold round
  // (r=0) is reported but excluded from the steady-state figure.
  std::vector<Frame> prevs, curs;
  for (unsigned r = 0; r < kRounds; r++) {
    prevs.push_back(makeFrame(kWidth, kHeight, static_cast<int>(r * 16), static_cast<int>(280 + r * 40)));
    curs.push_back(makeFrame(kWidth, kHeight, static_cast<int>(r * 16 + 8), static_cast<int>(340 + r * 40)));
  }
  auto steady = [](std::vector<double> w) {
    if (w.size() > 2)
      w.erase(w.begin(), w.begin() + 2);
    if (w.empty())
      return 0.0;
    std::sort(w.begin(), w.end());
    return w[w.size() / 2];
  };

  std::printf("\n[probe] free VRAM after context setup is printed with each effect load\n");

  // Baseline and multi effects live in one context and run on the same pair per round; see compare().
  std::vector<Frame> base, multi;
  std::vector<double> baseWalls, multiWalls;
  unsigned mismatched = 0;
  if (!probe.compare(n, shared, block, prevs, curs, base, multi, baseWalls, multiWalls, mode, mismatched))
    return 1;
  for (size_t r = 0; r < baseWalls.size(); r++)
    std::printf("[probe] round %zu wall: B0 %.2f ms  M %.2f ms\n", r + 1, baseWalls[r], multiWalls[r]);
  const double baseMs = steady(baseWalls);
  const double multiMs = steady(multiWalls);
  std::printf("[probe] steady wall: B0 %.2f ms  M %.2f ms  speedup %.2fx\n", baseMs, multiMs,
              multiMs > 0.0 ? baseMs / multiMs : 0.0);
  std::printf("[probe] rounds with differing output: %u/%zu\n", mismatched, baseWalls.size());

  std::printf("\n[probe] --- compare M against B0 ---\n");
  bool identical = true, distinct = true;
  for (unsigned i = 0; i < kCount; i++) {
    const double p = psnr(base[i], multi[i]);
    const double same = identicalPercent(base[i], multi[i]);
    const bool bits = hash64(base[i]) == hash64(multi[i]);
    if (!bits)
      identical = false;
    std::printf("[probe] index=%u t=%.4f  hash=%016llx %s  vs-B0=%.2f dB (identical %.1f%%)\n", i + 1,
                static_cast<double>(i + 1) / (kCount + 1), hash64(multi[i]), bits ? "same" : "DIFF", p, same);
  }
  double minDiff = 1e9;
  for (unsigned i = 0; i < kCount; i++)
    for (unsigned j = i + 1; j < kCount; j++) {
      const double d = meanAbsDiff(multi[i], multi[j]);
      if (d < minDiff)
        minDiff = d;
      if (hash64(multi[i]) == hash64(multi[j]))
        distinct = false;
    }

  std::printf("\n[probe] M frames bit-identical to B0: %s\n", identical ? "yes" : "NO");
  std::printf("[probe] M frames mutually distinct: %s  (min mean-abs-diff %.4f)\n", distinct ? "yes" : "NO", minDiff);
  std::printf("[probe] throughput gain: %.2fx  (%s)\n", multiMs > 0.0 ? baseMs / multiMs : 0.0,
              multiMs < baseMs * 0.95 ? "overlap observed" : "no overlap");

  if (dumpRaw) {
    char name[64];
    for (unsigned i = 0; i < kCount; i++) {
      std::snprintf(name, sizeof name, "me_base_%u", i);
      dump(name, base[i]);
      std::snprintf(name, sizeof name, "me_multi_%u", i);
      dump(name, multi[i]);
    }
    std::printf("[probe] raw frames written next to the working directory\n");
  }

  // A different frame set or a shared stream is still a valid measurement; only corruption is a failure.
  return (identical && distinct) ? 0 : 2;
}

}  // namespace
}  // namespace vfg

int main(int argc, char** argv) {
  const int rc = vfg::run(argc, argv);
  std::fflush(stdout);
  return rc;
}
