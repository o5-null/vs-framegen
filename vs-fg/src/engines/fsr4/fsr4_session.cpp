// The FSR4 session: bridge setup, the frame protocol, and the per-process singleton.
//
// The protocol, as fsrfg_bridge.cpp implements it: each fsrfg_frame_i feeds one real frame into the
// shared colour and motion textures and returns (through the shared output texture) the midpoint
// between the previously fed frame and this one. So the first frame of a sequence is fed with
// reset=1 and yields no tween, and every later frame yields the tween behind it. Consecutive pairs
// of one clip share their boundary frame - this pair's prev is the previous pair's cur - so the
// session skips the redundant feed and costs exactly one frame_i per real frame.

#include "engines/fsr4/fsr4_session.h"

#include "engines/fsr4/fsr4_bridge.h"
#include "engines/fsr4/fsr4_gpu.h"
#include "common/cpu_schedule.h"
#include "common/fg_log.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>

namespace fsr4 {
namespace {

constexpr double kFrameIntervalMs = 16.7;  // what the bridge is told each frame lasts (60 fps source)
constexpr int kInstance = 0;               // the bridge supports several; one plugin needs one

// Milliseconds since the first call, for the plugin's timing report.
double nowMs() {
  static const auto start = std::chrono::steady_clock::now();
  const auto delta = std::chrono::steady_clock::now() - start;
  return std::chrono::duration<double, std::milli>(delta).count();
}

std::mutex g_sessionLock;
Fsr4Session* g_session = nullptr;
int g_refs = 0;

}  // namespace

struct Fsr4Session::Impl : fg::HostSession {
  fg::Config config;
  Bridge bridge;
  Gpu gpu;
  std::mutex lock;
  // Shared host-side scheduler (common/cpu_schedule.h): the bridge emits one midpoint per pair
  // (multi is fixed at 2), so the ring carries the single-pass hooks and the pair protocol;
  // async overlap has no next in-between to prefetch here and the bridge keeps its sync fence.
  fg::HostScheduler scheduler;

  bool colorHalf = true;
  uint64_t fenceValue = 0;   // the highest value raised on the shared fence by either side
  uint64_t streamCounter = 0;

  // Where the protocol stands for the current pair. The bridge's own state is the only place the
  // previous frame lives, so these flags decide whether a pair still needs its first frame fed.
  uint64_t sequence = 0;     // streamId of the pair last generated
  int64_t lastPair = -1;     // its pair index
  int stage = 0;             // 0 = nothing fed, 1 = first frame fed, 2 = midpoint ready

  // Per-slot bookkeeping for HostScheduler: a submitted slot's bridge signal value and whether
  // it is a repeat readback (the bridge was not fed again, the output texture still holds it).
  uint64_t slotSignal[fg::kHostSlots] = {};
  bool slotPending[fg::kHostSlots] = {};
  bool slotRepeat[fg::kHostSlots] = {};
  bool hookRepeat = false;   // same stream+pair requested again: read the output without feeding

  // Pointers into the current generate() arguments, valid for the duration of scheduler.run().
  const fg::PlaneView* hookCur = nullptr;
  const fg::PlaneView* hookPrevMv = nullptr;
  const fg::PlaneView* hookCurMv = nullptr;
  const fg::ColorFormat* hookFormat = nullptr;
  uint64_t hookStreamId = 0;
  int64_t hookPairIndex = -1;

  bool cameraLogged = false;
  // Timing breakdown on stderr; off by default because it prints per fed frame.
  bool verbose = false;

  bool init(const fg::Config& cfg, std::string& error);
  void shutdown();
  bool feed(const fg::PlaneView& color, const fg::ColorFormat& format, const fg::PlaneView* motion,
            int reset, std::string& error);
  bool feedAsync(const fg::PlaneView& color, const fg::ColorFormat& format,
                 const fg::PlaneView* motion, int reset, int slot, std::string& error);
  void applyCamera(const fg::PlaneView* motion);

  // fg::HostSession
  bool hostPreparePair(const fg::HostRequest& req, int slot, std::string& error) override;
  bool hostSubmit(uint32_t mfIndex, int slot, std::string& error) override;
  bool hostWait(int slot, std::string& error) override;
  bool hostUnpack(const fg::HostRequest& req, int slot, fg::GenerateResult& result,
                  std::string& error) override;
  void hostDrain() override;
};

bool Fsr4Session::Impl::init(const fg::Config& cfg, std::string& error) {
  config = cfg;
  if (!config.width || !config.height) {
    error = "vfsr4: the clip has no frame size";
    return false;
  }
  if (config.proxyDir.empty()) {
    error = "vfsr4: bin\\fsr4 not found beside the plugin DLL; point proxy_dir at it";
    return false;
  }
  if (!bridge.open(config.proxyDir, error)) return false;
  if (config.log) FGLOG_I("vfsr4", "bridge loaded");
  verbose = config.log && std::getenv("VFSR4_DEBUG") != nullptr;

  uint32_t luidLow = 0;
  int32_t luidHigh = 0;
  if (!pickAdapterLuid(config.adapterIndex, luidLow, luidHigh, error)) return false;
  if (config.log) {
    FGLOG_I("vfsr4", "adapter %d LUID %08lx:%08lx", config.adapterIndex,
                 static_cast<unsigned long>(luidLow), static_cast<unsigned long>(luidHigh));
  }

  // RGBA16F first: FSR4 is made for linear float frames and every other backend of this plugin uses
  // the same values, so the fallback to 8 bits is only for a runtime that refuses the format. The
  // bridge's fmt argument picks the surface and, in the same breath, the format FSR is configured
  // with, so 8-bit frames are quantised by FSR itself rather than converted here.
  Shared shared;
  if (config.log) FGLOG_I("vfsr4", "creating the bridge context");
  int rc = bridge.create(kInstance, config.width, config.height, luidLow, luidHigh, 1, shared);
  if (config.log) FGLOG_I("vfsr4", "create returned %d", rc);
  if (rc == 0) {
    colorHalf = true;
  } else {
    const std::string halfError = bridge.lastError();
    rc = bridge.create(kInstance, config.width, config.height, luidLow, luidHigh, 0, shared);
    if (rc != 0) {
      error = "vfsr4: the FSR bridge could not create a " + std::to_string(config.width) + "x" +
              std::to_string(config.height) + " context (RGBA16F: " + halfError + "; RGBA8: " +
              bridge.lastError() + ")";
      return false;
    }
    colorHalf = false;
    if (config.log) {
      FGLOG_I("vfsr4",
                   "FSR fell back to RGBA8 frames (16-bit surfaces are unavailable: %s)", halfError.c_str());
    }
  }

  if (config.log) FGLOG_I("vfsr4", "importing the shared textures");
  if (!gpu.init(shared, config.width, config.height, colorHalf, config.adapterIndex, config.log,
                error)) {
    gpu.shutdown();
    bridge.destroy(kInstance);
    return false;
  }

  if (config.log) {
    const char* provider = bridge.provider();
    FGLOG_I("vfsr4", "FSR %s on %s, %ux%u %s",
                 (provider && *provider) ? provider : "?", gpu.runtimeName(), config.width,
                 config.height, colorHalf ? "RGBA16F" : "RGBA8");
  }
  return true;
}

void Fsr4Session::Impl::shutdown() {
  // Drop any in-flight scheduler pass before the bridge and the device are torn down.
  scheduler.reset(*this);
  // The imported resources go before the bridge drops its handles (fsrfg_destroy_i closes them).
  gpu.shutdown();
  bridge.destroy(kInstance);
}

void Fsr4Session::Impl::applyCamera(const fg::PlaneView* motion) {
  // FSR's prepare takes a camera position, not a matrix, so a fitted camera becomes a pan: the mean
  // screen displacement of this frame's vectors, in pixels (the bridge scales it to view space).
  float mx = 0.0f;
  float my = 0.0f;
  const uint32_t mvW = config.motionWidth ? config.motionWidth : config.width;
  const uint32_t mvH = config.motionHeight ? config.motionHeight : config.height;
  if (motion && motion->data[0] && motion->data[1] && mvW && mvH) {
    double sumU = 0.0;
    double sumV = 0.0;
    for (uint32_t y = 0; y < mvH; ++y) {
      const float* u = reinterpret_cast<const float*>(motion->data[0] + y * motion->stride[0]);
      const float* v = reinterpret_cast<const float*>(motion->data[1] + y * motion->stride[1]);
      for (uint32_t x = 0; x < mvW; ++x) {
        sumU += u[x];
        sumV += v[x];
      }
    }
    const double count = double(mvW) * double(mvH);
    mx = float(sumU / count);
    my = float(sumV / count);
    // One bad field must not throw the camera: keep the step under a quarter of the frame.
    const float limitX = 0.25f * float(config.width);
    const float limitY = 0.25f * float(config.height);
    // windows.h defines min/max as macros, so the clamp is spelled out
    if (mx < -limitX) mx = -limitX;
    if (mx > limitX) mx = limitX;
    if (my < -limitY) my = -limitY;
    if (my > limitY) my = limitY;
  }
  bridge.setCamera(kInstance, mx, my, 1);
  if (config.log && !cameraLogged) {
    cameraLogged = true;
    FGLOG_I("vfsr4",
                 "camera input is approximated as a pan of the vectors' mean (FSR has no "
                 "matrix input)");
  }
}

bool Fsr4Session::Impl::feed(const fg::PlaneView& color, const fg::ColorFormat& format,
                             const fg::PlaneView* motion, int reset, std::string& error) {
  const uint32_t mvW = config.motionWidth ? config.motionWidth : config.width;
  const uint32_t mvH = config.motionHeight ? config.motionHeight : config.height;
  const double t0 = verbose ? nowMs() : 0.0;
  // A missing field is a zero field, which is what the DLSS and XeSS backends do with a null clip.
  if (!gpu.uploadColor(color, format, error)) return false;
  if (!gpu.uploadMotion(motion, mvW, mvH, error)) return false;
  const double t1 = verbose ? nowMs() : 0.0;

  const uint64_t writeValue = fenceValue + 1;
  if (!gpu.submit(writeValue, error)) return false;
  fenceValue = writeValue;
  const double t2 = verbose ? nowMs() : 0.0;

  if (config.camera != 0) applyCamera(motion);

  const uint64_t signalValue = writeValue + 1;
  const int rc = bridge.frame(kInstance, writeValue, signalValue, reset, kFrameIntervalMs);
  const double t3 = verbose ? nowMs() : 0.0;
  if (rc != 0) {
    error = "vfsr4: fsrfg_frame_i failed (" + std::to_string(rc) + "): " + bridge.lastError();
    return false;
  }
  fenceValue = signalValue;
  if (!gpu.waitShared(signalValue, error)) return false;
  if (verbose) {
    FGLOG_I("vfsr4",
                 "feed breakdown: pack %.2f ms, copy in %.2f ms, dispatch call %.2f ms, "
                 "wait %.2f ms",
                 t1 - t0, t2 - t1, t3 - t2, nowMs() - t3);
  }
  return true;
}

// The submit half of feed(): pack + upload + copy-in + fsrfg_frame_i, without waiting for the
// bridge to signal the timeline. hostWait does that wait, so the HostSession hooks line up with
// the scheduler contract even though one pair yields only one midpoint.
bool Fsr4Session::Impl::feedAsync(const fg::PlaneView& color, const fg::ColorFormat& format,
                                  const fg::PlaneView* motion, int reset, int slot,
                                  std::string& error) {
  const uint32_t mvW = config.motionWidth ? config.motionWidth : config.width;
  const uint32_t mvH = config.motionHeight ? config.motionHeight : config.height;
  const double t0 = verbose ? nowMs() : 0.0;
  if (!gpu.uploadColor(color, format, error)) return false;
  if (!gpu.uploadMotion(motion, mvW, mvH, error)) return false;
  const double t1 = verbose ? nowMs() : 0.0;

  const uint64_t writeValue = fenceValue + 1;
  if (!gpu.submit(writeValue, error)) return false;
  fenceValue = writeValue;
  const double t2 = verbose ? nowMs() : 0.0;

  if (config.camera != 0) applyCamera(motion);

  const uint64_t signalValue = writeValue + 1;
  const int rc = bridge.frame(kInstance, writeValue, signalValue, reset, kFrameIntervalMs);
  const double t3 = verbose ? nowMs() : 0.0;
  if (rc != 0) {
    error = "vfsr4: fsrfg_frame_i failed (" + std::to_string(rc) + "): " + bridge.lastError();
    return false;
  }
  fenceValue = signalValue;
  slotSignal[slot] = signalValue;
  slotPending[slot] = true;
  slotRepeat[slot] = false;
  if (verbose) {
    FGLOG_I("vfsr4", "async submit: pack %.2f ms, copy in %.2f ms, dispatch call %.2f ms",
            t1 - t0, t2 - t1, t3 - t2);
  }
  return true;
}

// ---- shared host scheduler hooks (single midpoint per pair) ----
// Slot indices 0..kHostSlots-1 only select the scheduler's slot bookkeeping: the bridge has one
// output texture and one timeline, so there is no per-slot GPU work to overlap. hostPreparePair
// feeds this pair's first frame (reset=1) unless the previous generate already fed it as its
// last frame; hostSubmit submits the second frame and records its signal; hostWait waits for the
// bridge; hostUnpack reads the output texture back into req.sink.

bool Fsr4Session::Impl::hostPreparePair(const fg::HostRequest& req, int slot, std::string& error) {
  (void)slot;
  if (!req.prev || !req.cur || !req.format || !req.sink || !hookFormat) {
    error = "vfsr4: the host request is incomplete";
    return false;
  }
  const bool sameSequence = stage != 0 && sequence == req.streamId;
  const bool repeat = stage == 2 && sameSequence && lastPair == req.pairIndex;
  const bool consecutive =
      stage == 2 && sameSequence && lastPair + 1 == static_cast<int64_t>(req.pairIndex);
  for (int i = 0; i < fg::kHostSlots; ++i) {
    slotPending[i] = false;
    slotRepeat[i] = false;
  }
  hookRepeat = repeat;
  if (!repeat && !consecutive) {
    // A new stream, a skipped pair or a scene change: the bridge knows nothing about this pair's
    // first frame, so it starts a sequence with reset=1 (which also resets the bridge's camera).
    stage = 0;
    if (!feed(*req.prev, *req.format, hookPrevMv, 1, error)) return false;
    stage = 1;
  }
  // else if consecutive: the previous generate fed exactly this pair's first frame as its last
  // frame, so feeding it again would advance FSR's frame counter with a duplicate; go straight to
  // the second frame. else repeat: the output texture still holds this pair's midpoint.
  return true;
}

bool Fsr4Session::Impl::hostSubmit(uint32_t mfIndex, int slot, std::string& error) {
  if (slot < 0 || slot >= fg::kHostSlots) {
    error = "vfsr4: the host slot index is out of range";
    return false;
  }
  if (mfIndex != 1 || !hookCur || !hookFormat) {
    error = "vfsr4: unexpected in-between index from the scheduler";
    return false;
  }
  if (hookRepeat) {
    // A repeated request for the same pair (stream+pairIndex identical to what is already ready)
    // does not feed the bridge again: the output texture still holds the midpoint.
    slotPending[slot] = true;
    slotRepeat[slot] = true;
    return true;
  }
  if (!feedAsync(*hookCur, *hookFormat, hookCurMv, 0, slot, error)) {
    stage = 0;
    return false;
  }
  return true;
}

bool Fsr4Session::Impl::hostWait(int slot, std::string& error) {
  if (slot < 0 || slot >= fg::kHostSlots) {
    error = "vfsr4: the host slot index is out of range";
    return false;
  }
  if (!slotPending[slot]) return true;
  if (!slotRepeat[slot]) {
    const double w0 = verbose ? nowMs() : 0.0;
    if (!gpu.waitShared(slotSignal[slot], error)) {
      stage = 0;
      slotPending[slot] = false;
      return false;
    }
    if (verbose) FGLOG_I("vfsr4", "wait bridge %.2f ms", nowMs() - w0);
    sequence = hookStreamId;
    lastPair = hookPairIndex;
    stage = 2;
  }
  slotPending[slot] = false;
  return true;
}

bool Fsr4Session::Impl::hostUnpack(const fg::HostRequest& req, int slot, fg::GenerateResult& result,
                                   std::string& error) {
  if (slot < 0 || slot >= fg::kHostSlots) {
    error = "vfsr4: the host slot index is out of range";
    return false;
  }
  const double r0 = verbose ? nowMs() : 0.0;
  if (!gpu.readback(*req.sink, *req.format, error)) {
    stage = 0;
    return false;
  }
  if (verbose) FGLOG_I("vfsr4", "readback %.2f ms", nowMs() - r0);
  result.valid = true;
  result.evaluateMs = 0.0;
  return true;
}

void Fsr4Session::Impl::hostDrain() {
  for (int i = 0; i < fg::kHostSlots; ++i) {
    if (slotPending[i] && !slotRepeat[i]) {
      std::string ignored;
      gpu.waitShared(slotSignal[i], ignored);
    }
    slotPending[i] = false;
    slotRepeat[i] = false;
  }
  stage = 0;
  hookRepeat = false;
}

Fsr4Session::Fsr4Session() : impl_(new Impl()) {}

Fsr4Session::~Fsr4Session() { impl_->shutdown(); }

uint32_t Fsr4Session::width() const { return impl_->config.width; }
uint32_t Fsr4Session::height() const { return impl_->config.height; }

uint64_t Fsr4Session::newStream() {
  std::lock_guard<std::mutex> guard(impl_->lock);
  return ++impl_->streamCounter;
}

Fsr4Session* Fsr4Session::acquire(const fg::Config& config, std::string& error) {
  std::lock_guard<std::mutex> guard(g_sessionLock);
  if (g_session) {
    // One bridge instance, one frame size and engine pack: the bridge is created for a fixed size
    // and loads FSR from one directory.
    if (g_session->width() == config.width && g_session->height() == config.height &&
        g_session->impl_->config.proxyDir == config.proxyDir &&
        g_session->impl_->config.adapterIndex == config.adapterIndex) {
      // Camera handling and the transfer depth are read per feed call, so they can follow the new
      // filter without rebuilding the bridge.
      g_session->impl_->config.camera = config.camera;
      g_session->impl_->config.force8Bit = config.force8Bit;
      ++g_refs;
      return g_session;
    }
    if (g_refs > 0) {
      error = "vfsr4: only one frame size per process is supported (restart with a single size)";
      return nullptr;
    }
    // An idle session from an earlier filter (mpv keeps it across a seek) and this filter asks for a
    // different shape: rebuild, which is what the process did on every seek before it was kept.
    delete g_session;
    g_session = nullptr;
  }
  std::unique_ptr<Fsr4Session> session(new Fsr4Session());
  if (!session->impl_->init(config, error)) return nullptr;
  g_session = session.release();
  g_refs = 1;
  return g_session;
}

void Fsr4Session::release(Fsr4Session* session) {
  if (!session) return;
  std::lock_guard<std::mutex> guard(g_sessionLock);
  if (session != g_session) return;
  if (--g_refs > 0) return;
  // Kept for the next filter instead of destroyed: the plugin pins its module in the process
  // (VapourSynthPluginInit2) and mpv re-creates the filter on every seek, so the bridge, the Vulkan
  // device and the FSR context are reused by a frame-back-step instead of paid again. The pair
  // protocol starts over on the new stream id, which every frame request carries.
  if (!fg::keepSessionAcrossFilters()) {
    g_session = nullptr;
    delete session;
  }
}

bool Fsr4Session::generate(const fg::PlaneView& prev, const fg::PlaneView& cur,
                           const fg::PlaneView* prevMv, const fg::PlaneView* curMv,
                           uint64_t streamId, int64_t pairIndex, uint32_t multiFrameCount,
                           uint32_t multiFrameIndex, const fg::ColorFormat& format,
                           const fg::PlaneSink& out, fg::GenerateResult& result,
                           std::string& error) {
  Impl& s = *impl_;
  std::lock_guard<std::mutex> guard(s.lock);
  result.suppressed = false;
  result.evaluateMs = 0.0;

  if (multiFrameCount != 1 || multiFrameIndex != 1) {
    error = "vfsr4: the FSR bridge generates one midpoint per frame pair, so multi must be 2";
    return false;
  }

  // Only the pointers live for the duration of scheduler.run(); the hooks read them there.
  s.hookCur = &cur;
  s.hookPrevMv = prevMv;
  s.hookCurMv = curMv;
  s.hookFormat = &format;
  s.hookStreamId = streamId;
  s.hookPairIndex = pairIndex;
  const bool sameSequence = s.stage != 0 && s.sequence == streamId;
  s.hookRepeat = sameSequence && s.stage == 2 && s.lastPair == pairIndex;

  fg::HostRequest req;
  req.prev = &prev;
  req.cur = &cur;
  req.streamId = streamId;
  req.pairIndex = pairIndex;
  // One midpoint per pair: one in-between (multiCount == 1, index 1) from the scheduler's view.
  req.mfCount = 1;
  req.mfIndex = 1;
  req.format = &format;
  req.sink = &out;

  const bool ok = s.scheduler.run(s, req, result, error);
  s.hookCur = nullptr;
  s.hookPrevMv = nullptr;
  s.hookCurMv = nullptr;
  s.hookFormat = nullptr;
  s.hookStreamId = 0;
  s.hookPairIndex = -1;
  return ok;
}

}  // namespace fsr4
