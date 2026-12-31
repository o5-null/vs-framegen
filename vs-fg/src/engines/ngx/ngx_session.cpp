// NGX/DLSS-G session singleton: process-wide acquire/release, locking, logging and per-session
// state shared with the generate path. The lifecycle (init/shutdown) lives in ngx_session_init.cpp,
// host scheduler hooks in ngx_session_host.cpp and D3D12 pass recording in ngx_session_pass.cpp.

#include "engines/ngx/ngx_session.h"

#include "common/fg_props.h"
#include "common/fg_log.h"
#include "engines/ngx/ngx_internal.h"
#include "engines/ngx/ngx_session_impl.h"
#include "engines/ngx/ngx_lease.h"

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers_dlssg.h>
#include <nvsdk_ngx_helpers_dlssg_d3d.h>

#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>

namespace vdlssg {

namespace {

// The NGX project id and the Init call itself now live in ngx_lease.cpp, which owns the process-wide
// lifetime for both the frame generator and the SR session.
NgxSession* g_session = nullptr;
int g_refCount = 0;

void NVSDK_CONV ngxLogCallbackLocal(const char* message, NVSDK_NGX_Logging_Level level,
                                    NVSDK_NGX_Feature source) {
  if (!g_logEnabled.load(std::memory_order_relaxed)) return;
  FGLOG_D("vdlssg", "ngx %s fg=%d: %s",
               level == NVSDK_NGX_LOGGING_LEVEL_VERBOSE ? "V" : "I", int(source), message);
}

// True while the mfg provider's Vulkan channel owns the process NGX runtime. The SR session is
// D3D12-only, so it must not be lazily created (sr_order=1/DLAA) after that channel is up.
std::atomic<bool> g_mfgVulkanActive{false};

}  // namespace

// Serialises every GPU and NGX call: VapourSynth may call getFrame from several threads. Also taken
// by ngx_generate.cpp, so the definition sits at namespace scope.
std::mutex g_lock;

// Trace switch; only when the caller asks for logs (Config::log).
std::atomic<bool> g_logEnabled{false};

bool mfgVulkanChannelActive() { return g_mfgVulkanActive.load(std::memory_order_acquire); }

void setMfgVulkanChannelActive(bool active) {
  g_mfgVulkanActive.store(active, std::memory_order_release);
}

std::string describe(const char* stage, NVSDK_NGX_Result result) {
  char buf[256];
  std::snprintf(buf, sizeof(buf), "%s failed (NGX 0x%08x)", stage, static_cast<unsigned>(result));
  return buf;
}

void NVSDK_CONV ngxLogCallback(const char* message, int level, int source) {
  ngxLogCallbackLocal(message, NVSDK_NGX_Logging_Level(level), NVSDK_NGX_Feature(source));
}

NgxSession::NgxSession() : impl_(new Impl()) {}
NgxSession::~NgxSession() { impl_->shutdown(); }

uint32_t NgxSession::width() const { return impl_->width; }
uint32_t NgxSession::height() const { return impl_->height; }

NgxSession* NgxSession::acquire(const Config& config, std::string& error) {
  std::lock_guard<std::mutex> guard(g_lock);
  if (g_session) {
    const uint32_t mvW = config.motionWidth ? config.motionWidth : config.width;
    const uint32_t mvH = config.motionHeight ? config.motionHeight : config.height;
    // The proxy pinned one preset when this process loaded it; another value would need a restart.
    // The mfg provider owns its own runtime and never reads the sm86 preset INI, so it has no
    // pinned preset (its `preset` stays 0) and a script's `preset=` must not be compared against it.
    if (config.preset != 0 && g_session->impl_->providerKind != NgxProviderKind::MfgUnlocker &&
        g_session->impl_->preset != config.preset) {
      error = std::string("vdlssg: the DLSS-G preset is fixed for the process (pinned ") +
              presetName(g_session->impl_->preset) + "), but this filter asked for " +
              presetName(config.preset) + "; restart with a single preset";
      return nullptr;
    }
    if (g_refCount > 0 && g_session->impl_->rgb10 != config.rgb10Backbuffer) {
      // One feature per process, and its colour model is baked into the texture formats at create
      // time: a resident filter (10-bit UNORM back buffer) and a CPU filter (RGBA16F) cannot share
      // it, and the second one would otherwise silently write into the wrong layout.
      error = std::string("vdlssg: this process already runs DLSS-G with the ") +
              (g_session->impl_->rgb10 ? "10-bit (GPU-resident)" : "float (CPU)") +
              " back buffer; a filter that needs the other one has to run in its own process";
      return nullptr;
    }
    if (g_session->impl_->width == config.width && g_session->impl_->height == config.height &&
        g_session->impl_->motionWidth == mvW && g_session->impl_->motionHeight == mvH &&
        g_session->impl_->engine == config.engine &&
        g_session->impl_->format.sameLayout(config.format)) {
      // Per-call knobs are not part of the shape: take the new filter's values so a kept session
      // follows the script it is now serving (they are read on every generate, under this lock).
      g_session->impl_->camera = config.camera;
      g_session->impl_->motion = config.motion;
      // ABI 5 thresholds: mpv keeps the session across a filter reconfiguration, so a new desc must
      // reach the kept session as well, not just the one that created it.
      g_session->impl_->sceneThreshold = config.sceneThreshold;
      g_session->impl_->duplicateThreshold = config.duplicateThreshold;
      g_session->impl_->quiet = config.quiet;
      ++g_refCount;
      return g_session;
    }
    if (g_refCount > 0) {
      error = "vdlssg: only one frame size, pixel layout and engine per process is supported "
              "(restart with a single size)";
      return nullptr;
    }
    // An idle session from an earlier filter (mpv keeps it across a seek) and this filter asks for a
    // different shape: rebuild it, which is what the process did on every seek before the session
    // was kept.
    delete g_session;
    g_session = nullptr;
  }
  std::unique_ptr<NgxSession> session(new NgxSession());
  if (!session->impl_->init(config, error)) return nullptr;
  g_session = session.release();
  g_refCount = 1;
  return g_session;
}

void NgxSession::release(NgxSession* session, bool keep) {
  if (!session) return;
  std::lock_guard<std::mutex> guard(g_lock);
  if (session != g_session) return;
  if (--g_refCount > 0) return;
  // 原生桥传 keep=false：close 之后滤镜不会再要会话，宿主 D3D11 设备也马上要销毁，
  // 这时保留 D3D12 设备会让 proxy 在退出阶段碰到失效的共享资源（sm86_backend 崩溃）。
  if (!keep || !fg::keepSessionAcrossFilters()) {
    g_session = nullptr;
    delete session;
  }
}

uint64_t NgxSession::newStream() {
  std::lock_guard<std::mutex> guard(g_lock);
  return ++impl_->nextStreamId;
}

ID3D12Device* NgxSession::device() const {
  return impl_->gpu ? impl_->gpu->device() : nullptr;
}

ID3D12CommandQueue* NgxSession::queue() const {
  return impl_->gpu ? impl_->gpu->queue() : nullptr;
}

void NgxSession::resetHistory() {
  std::lock_guard<std::mutex> guard(g_lock);
  Impl& s = *impl_;
  // Wait out / drop whatever the scheduler still holds, then forget the pair caches. The Vulkan
  // channel's prefetched submission and texture-pair record go with them (hostDrain -> drain).
  if (s.gpu || s.vkRunner) s.scheduler.reset(s);
  s.nextHint.valid = false;
  for (float& v : s.hintAffineCur) v = 0.0f;
  s.lastPairIndex = -1;
  s.lastPairValid = false;
  s.seededPairIndex = -1;
  s.pairSeeded = false;
  s.lastHostSubmitSlot = -1;
}

void NgxSession::setNextPairHint(uint64_t streamId, int64_t pairIndex, const fg::PlaneView* cur,
                                 const fg::PlaneView* mv) {
  std::lock_guard<std::mutex> guard(g_lock);
  Impl& s = *impl_;
  // hintAffineCur is derived from nextHint and camera mode; keep them as one state under g_lock so
  // a hint from an earlier pair can never leak a stale affine into look-ahead prefetch.
  for (float& v : s.hintAffineCur) v = 0.0f;
  if ((!s.vkRunner && !s.gpu) || !cur) {
    s.nextHint.valid = false;
    return;
  }
  s.nextHint.valid = true;
  s.nextHint.streamId = streamId;
  s.nextHint.pairIndex = pairIndex;
  s.nextHint.cur = *cur;
  s.nextHint.hasMv = mv != nullptr;
  if (mv) {
    s.nextHint.mv = *mv;
    if (s.camera >= 2) {
      fitGlobalAffineLocal(s.nextHint.mv, s.mvWidth, s.mvHeight, s.hintAffineCur);
    }
  }
}

void NgxSession::releaseSharedResources() {
  std::lock_guard<std::mutex> guard(g_lock);
  if (impl_->gpu) impl_->gpu->dropSharedResources();
}

}  // namespace vdlssg
