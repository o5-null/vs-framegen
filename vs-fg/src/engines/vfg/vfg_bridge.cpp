// vfg_bridge.cpp - ABI 5 export layer of vvfg.dll.
//
// The filter (vf_playkit) loads vvfg.dll exactly like vdlssg.dll: it queries the caps, opens with the
// D3D11 LUID, configures NV12/P010, then submits pairs of shared NT handles plus a shared fence and
// waits for tickets. This file answers that contract; the pixel work is in vfg_bridge_gpu.cpp and the
// queue is dispatch.cpp, shared with the DLSS bridge.
//
// Differences from the DLSS bridge worth knowing:
//   - the engine is VFG, which reads and writes linear CUDA buffers, so there is a VP + cuMemcpy2D
//     stage around it (see vfg_bridge.h);
//   - CAP_SCENE_CUT is advertised: the bridge computes the same HOG/blockMax metric as the VS
//     plugin on the GPU and holds the previous frame on a cut or a duplicate pair;
//   - max_multi is capped at 8 because the filter has seven output textures per pair (PK_MAX_OUT).
//
// There is no ABI 3 shell here: only the ABI 4/5 playkit filter loads this DLL.

#include "common/pk_abi.h"

#include "common/fg_types.h"
#include "common/profiles.h"
#include "engines/vfg/vfg_bridge.h"
#include "engines/vfg/vfg_session.h"
#include "common/fg_log.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

namespace {

constexpr uint32_t kMaxOutstanding = 2;
constexpr uint32_t kMaxMulti = 8;  // PK_MAX_OUT = 7 output textures per pair
constexpr uint32_t kOutFormats = VDLSSG_OUT_NV12 | VDLSSG_OUT_P010;
constexpr uint32_t kCapFlags = VDLSSG_CAP_ASYNC | VDLSSG_CAP_YUV_OUT | VDLSSG_CAP_SCENE_CUT |
                               VDLSSG_CAP_RECONFIGURE | VDLSSG_CAP_MULTI_OUTSTANDING |
                               VDLSSG_CAP_LUID | VDLSSG_CAP_RESET | VDLSSG_CAP_FENCE |
                               VDLSSG_CAP_SETTINGS;

struct Bridge {
  vfgb::Gpu* gpu = nullptr;
  vfg::VfgSession* session = nullptr;
  std::unique_ptr<vdlssg::Dispatcher> dispatch;
  std::atomic<uint64_t> stream{1};
  vdlssg_bridge_format in{};
  vdlssg_bridge_format out{};
  uint32_t max_multi = kMaxMulti;
  std::atomic<bool> closed{false};
  std::mutex error_lock;
  std::mutex wake_lock;
  vdlssg_wakeup_fn wake_cb = nullptr;
  void* wake_ud = nullptr;
  char last_error[512] = {};
};

Bridge* as_bridge(void* handle) { return static_cast<Bridge*>(handle); }

void bridge_wakeup(void* ud) {
  Bridge* bridge = static_cast<Bridge*>(ud);
  std::lock_guard<std::mutex> guard(bridge->wake_lock);
  if (bridge->wake_cb)
    bridge->wake_cb(bridge->wake_ud);
}

uint32_t debugMask() {
  static const uint32_t mask = [] {
    const char* value = std::getenv("PLAYKIT_DEBUG");
    return value && *value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 0)) : 0u;
  }();
  return mask;
}

void set_error(char* out, size_t cap, const std::string& msg) {
  // The bridge layer has no VapourSynth error channel: this line is the only console report.
  FGLOG_E(FG_NS, "%s", msg.c_str());
  std::fflush(stderr);
  if (!out || cap == 0)
    return;
  const size_t n = msg.size() < cap - 1 ? msg.size() : cap - 1;
  std::memcpy(out, msg.data(), n);
  out[n] = '\0';
}

void set_last_error(Bridge* bridge, const std::string& msg) {
  std::lock_guard<std::mutex> guard(bridge->error_lock);
  const size_t cap = sizeof(bridge->last_error);
  const size_t n = msg.size() < cap - 1 ? msg.size() : cap - 1;
  std::memcpy(bridge->last_error, msg.data(), n);
  bridge->last_error[n] = '\0';
}

fg::ColorFormat colorOf(const vdlssg_bridge_format& f) {
  fg::ColorFormat c;
  c.space = fg::ColorSpace::Yuv;
  c.bits = static_cast<int>(f.bits);
  c.subW = static_cast<int>(f.sub_w);
  c.subH = static_cast<int>(f.sub_h);
  c.fullRange = f.full_range != 0;
  c.matrix = f.matrix;
  c.chromaLocation = static_cast<int>(f.chroma_location);
  return c;
}

bool format_ok(const vdlssg_bridge_format& f, bool is_out, std::string& error) {
  const char* side = is_out ? "out" : "in";
  if (f.struct_size < sizeof(vdlssg_bridge_format)) {
    error = std::string(side) + ": struct_size is smaller than vdlssg_bridge_format";
    return false;
  }
  if (f.width == 0 || f.height == 0) {
    error = std::string(side) + ": width/height must be non-zero";
    return false;
  }
  if (f.sub_w != 2 || f.sub_h != 2) {
    error = std::string(side) + ": only 4:2:0 (sub_w = sub_h = 2) is supported";
    return false;
  }
  const bool nv12 = f.dxgi_format == 103u;
  const bool p010 = f.dxgi_format == 104u;
  if (!nv12 && !p010) {
    error = std::string(side) + ": dxgi_format must be NV12 (103) or P010 (104)";
    return false;
  }
  if ((nv12 && f.bits != 8) || (p010 && f.bits != 10)) {
    error = std::string(side) + ": bits does not match dxgi_format (NV12 = 8, P010 = 10)";
    return false;
  }
  switch (f.matrix) {
    case 1:
    case 5:
    case 6:
    case 7:
    case 9:
    case 10:
      break;
    default:
      error = std::string(side) + ": matrix is not a VapourSynth matrix id (1/5/6/7/9/10)";
      return false;
  }
  return true;
}

bool formats_match(const vdlssg_bridge_format& in, const vdlssg_bridge_format& out,
                   std::string& error) {
  if (in.width != out.width || in.height != out.height) {
    error = "in/out dimensions differ; the filter must scale before the bridge";
    return false;
  }
  if (in.dxgi_format != out.dxgi_format || in.bits != out.bits) {
    error = "in/out pixel format differ; generated frames must stay NV12/P010 of the source";
    return false;
  }
  return true;
}

void fill_caps(Bridge* bridge, vdlssg_bridge_caps* caps) {
  std::memset(caps, 0, sizeof(*caps));
  caps->struct_size = sizeof(*caps);
  caps->abi = VDLSSG_BRIDGE_ABI;
  caps->engine = VDLSSG_ENGINE_VFG;
  caps->max_multi = bridge ? bridge->max_multi : kMaxMulti;
  caps->max_outstanding = kMaxOutstanding;
  caps->out_format_mask = kOutFormats;
  caps->flags = kCapFlags;
}

// submit() runs on the filter thread, execute() on the dispatch thread; the fence high-water mark is
// only touched here, so it needs no lock.
int validate_inputs(Bridge* bridge, const vdlssg_bridge_input* in, vdlssg::WorkItem& work,
                    std::string& error) {
  if (!in) {
    error = "input struct is null";
    return VDLSSG_E_INVALID_ARG;
  }
  if (!in->prev_handle || !in->cur_handle || !in->out_handles) {
    error = "prev/cur/out handles must not be null";
    return VDLSSG_E_INVALID_ARG;
  }
  if (in->multi < 2 || in->out_count == 0 || in->out_count != in->multi - 1) {
    error = "out_count must be multi - 1";
    return VDLSSG_E_INVALID_ARG;
  }
  if (in->multi > bridge->max_multi) {
    error = "multi exceeds the engine's max_multi";
    return VDLSSG_E_INVALID_ARG;
  }
  if ((in->flags & VDLSSG_IN_FENCE) == 0 || !in->fence_handle) {
    error = "ABI 5 requires VDLSSG_IN_FENCE with a shared fence handle";
    return VDLSSG_E_INVALID_ARG;
  }

  work = vdlssg::WorkItem{};
  work.prev = in->prev_handle;
  work.cur = in->cur_handle;
  work.outs.assign(in->out_handles, in->out_handles + in->out_count);
  work.multi = in->multi;
  work.pair_index = in->pair_index;
  work.stream_id = in->stream_id;
  work.fence_handle = in->fence_handle;
  work.fence_value = in->fence_value;
  work.in = bridge->in;

  for (size_t i = 0; i < work.outs.size(); i++) {
    std::string detail;
    if (!vfgb::check_output(bridge->gpu, work.outs[i], bridge->out, detail)) {
      error = "out handle " + std::to_string(i) + ": " + detail;
      return VDLSSG_E_FORMAT;
    }
  }
  return VDLSSG_OK;
}

void exec_ticket(void* owner, const vdlssg::WorkItem& work, vdlssg::TicketResult& out) {
  auto* bridge = static_cast<Bridge*>(owner);
  vfgb::execute(bridge->gpu, work, out);
}

}  // namespace

extern "C" {

__declspec(dllexport) int vdlssg_bridge_abi(void) { return VDLSSG_BRIDGE_ABI; }

__declspec(dllexport) int vdlssg_bridge_query(uint32_t want_abi, vdlssg_bridge_caps* caps,
                                              uint32_t caps_size) {
  if (!caps || caps_size < 8)
    return VDLSSG_E_INVALID_ARG;
  const uint32_t bytes = caps_size < sizeof(*caps) ? caps_size : sizeof(*caps);
  std::memset(caps, 0, bytes);
  caps->struct_size = sizeof(*caps);
  caps->abi = VDLSSG_BRIDGE_ABI;
  if (want_abi != VDLSSG_BRIDGE_ABI)
    return VDLSSG_E_ABI;
  if (bytes < sizeof(*caps))
    return VDLSSG_OK;
  fill_caps(nullptr, caps);
  return VDLSSG_OK;
}

__declspec(dllexport) void* vdlssg_bridge_open(const vdlssg_bridge_desc* desc,
                                               vdlssg_bridge_caps* caps_out, char* error,
                                               uint32_t error_cap) {
  std::string err;
  if (!desc) {
    set_error(error, error_cap, "desc is null");
    return nullptr;
  }
  if (desc->struct_size < sizeof(*desc) || desc->abi != VDLSSG_BRIDGE_ABI) {
    set_error(error, error_cap, "desc does not describe ABI 5");
    return nullptr;
  }
  if (!format_ok(desc->in, false, err) || !format_ok(desc->out, true, err) ||
      !formats_match(desc->in, desc->out, err)) {
    set_error(error, error_cap, err);
    return nullptr;
  }
  uint32_t maxMulti = desc->max_multi == 0 ? kMaxMulti : desc->max_multi;
  if (maxMulti > kMaxMulti)
    maxMulti = kMaxMulti;
  if (maxMulti < 2) {
    set_error(error, error_cap, "E_UNSUPPORTED: max_multi must be at least 2");
    return nullptr;
  }

  int adapter = 0;
  vfgb::Gpu* gpu = vfgb::create(desc, desc->in, desc->out, adapter, err);
  if (!gpu) {
    set_error(error, error_cap, err);
    return nullptr;
  }

  fg::Config cfg{};
  cfg.width = desc->in.width;
  cfg.height = desc->in.height;
  cfg.format = colorOf(desc->in);
  cfg.adapterAuto = false;
  cfg.adapterIndex = adapter;
  cfg.engine = fg::Engine::Vfg;
  cfg.proxyDir = desc->proxy_dir ? desc->proxy_dir : L"";
  cfg.log = (debugMask() & 0x40u) != 0;
  cfg.mode = desc->mode <= 2 ? desc->mode : 1;  // 0 low / 1 medium / 2 high; VFG_MODE overrides
  vfgb::set_quiet(gpu, (desc->flags & VDLSSG_DESC_QUIET) != 0);
  vfgb::settings(gpu, desc->scene_threshold, desc->duplicate_threshold);

  vfg::VfgSession* session = vfg::VfgSession::acquire(cfg, err, vfgb::device(gpu));
  if (!session) {
    vfgb::destroy(gpu);
    set_error(error, error_cap, err);
    return nullptr;
  }
  if (!session->prepare(err) || !vfgb::attach(gpu, session, err)) {
    // The GPU stage unregisters its textures from the session's CUDA context, so it goes first;
    // releasing the session first would destroy that context under it (close() has the same order).
    vfgb::destroy(gpu);
    vfg::VfgSession::release(session, /*keep=*/false);
    set_error(error, error_cap, err);
    return nullptr;
  }

  Bridge* bridge = new Bridge();
  bridge->gpu = gpu;
  bridge->session = session;
  bridge->in = desc->in;
  bridge->out = desc->out;
  bridge->max_multi = maxMulti;
  bridge->stream.store(session->newStream());
  bridge->dispatch = std::make_unique<vdlssg::Dispatcher>(kMaxOutstanding, &exec_ticket, bridge);
  if (!bridge->dispatch->valid()) {
    bridge->dispatch.reset();
    // Same order as close(): the GPU stage unregisters against the session's live context.
    vfgb::destroy(gpu);
    vfg::VfgSession::release(session, /*keep=*/false);
    delete bridge;
    set_error(error, error_cap, "the dispatch thread could not be started");
    return nullptr;
  }
  bridge->dispatch->set_notify(&bridge_wakeup, bridge);
  if (caps_out)
    fill_caps(bridge, caps_out);
  if ((debugMask() & 0x40u) != 0) {
    FGLOG_I("vvfg", "bridge open: %ux%u fmt=%u multi<=%u adapter=%d",
                 bridge->in.width, bridge->in.height, bridge->in.dxgi_format,
                 bridge->max_multi, adapter);
  }
  return bridge;
}

__declspec(dllexport) int vdlssg_bridge_configure(void* handle, const vdlssg_bridge_format* in,
                                                  const vdlssg_bridge_format* out, char* error,
                                                  uint32_t error_cap) {
  Bridge* bridge = as_bridge(handle);
  std::string err;
  if (!bridge || !in || !out) {
    set_error(error, error_cap, "null bridge or format");
    return VDLSSG_E_INVALID_ARG;
  }
  if (!format_ok(*in, false, err) || !format_ok(*out, true, err) ||
      !formats_match(*in, *out, err)) {
    set_error(error, error_cap, err);
    set_last_error(bridge, err);
    return VDLSSG_E_FORMAT;
  }
  if (in->width != bridge->in.width || in->height != bridge->in.height ||
      in->dxgi_format != bridge->in.dxgi_format || in->bits != bridge->in.bits) {
    err = "E_UNSUPPORTED: changing size or pixel layout needs a new bridge";
    set_error(error, error_cap, err);
    set_last_error(bridge, err);
    return VDLSSG_E_UNSUPPORTED;
  }
  if (!vfgb::configure(bridge->gpu, *in, *out, err)) {
    set_error(error, error_cap, err);
    set_last_error(bridge, err);
    return VDLSSG_E_UNSUPPORTED;
  }
  bridge->in = *in;
  bridge->out = *out;
  return VDLSSG_OK;
}

__declspec(dllexport) int vdlssg_bridge_submit(void* handle, const vdlssg_bridge_input* in,
                                               uint64_t* ticket, char* error,
                                               uint32_t error_cap) {
  Bridge* bridge = as_bridge(handle);
  std::string err;
  if (!bridge) {
    set_error(error, error_cap, "null bridge");
    return VDLSSG_E_INVALID_ARG;
  }
  vdlssg::WorkItem work;
  const int validate = validate_inputs(bridge, in, work, err);
  if (validate != VDLSSG_OK) {
    set_error(error, error_cap, err);
    set_last_error(bridge, err);
    return validate;
  }
  const int rc = bridge->dispatch->submit(work, ticket);
  if (rc != VDLSSG_OK) {
    err = rc == VDLSSG_E_BUSY ? "bridge queue is full (max_outstanding)"
                              : "cannot create the ticket event";
    set_error(error, error_cap, err);
    set_last_error(bridge, err);
  }
  return rc;
}

__declspec(dllexport) int vdlssg_bridge_poll(void* handle, uint64_t ticket) {
  Bridge* bridge = as_bridge(handle);
  return bridge ? bridge->dispatch->poll(ticket) : VDLSSG_E_INVALID_ARG;
}

// 可选导出：ticket 完成时在 dispatch 线程回调，供异步滤镜 mp_filter_wakeup。
// 旧滤镜不调用它；旧 DLL 没有它时新滤镜退回阻塞 wait。
__declspec(dllexport) void vdlssg_bridge_set_wakeup(void* handle, vdlssg_wakeup_fn cb,
                                                    void* ud) {
  Bridge* bridge = as_bridge(handle);
  if (!bridge) return;
  std::lock_guard<std::mutex> guard(bridge->wake_lock);
  bridge->wake_cb = cb;
  bridge->wake_ud = ud;
}

__declspec(dllexport) int vdlssg_bridge_wait(void* handle, uint64_t ticket, uint32_t timeout_ms,
                                             char* error, uint32_t error_cap) {
  Bridge* bridge = as_bridge(handle);
  if (!bridge) {
    set_error(error, error_cap, "null bridge");
    return VDLSSG_E_INVALID_ARG;
  }
  const int rc = bridge->dispatch->wait(ticket, timeout_ms);
  if (rc == VDLSSG_E_TIMEOUT) {
    set_error(error, error_cap, "timed out waiting for the ticket");
    set_last_error(bridge, "E_TIMEOUT: wait() timed out");
  } else if (rc == VDLSSG_E_INVALID_ARG) {
    set_error(error, error_cap, "unknown ticket");
  }
  return rc;
}

__declspec(dllexport) int vdlssg_bridge_result(void* handle, uint64_t ticket,
                                               vdlssg_bridge_result* res) {
  Bridge* bridge = as_bridge(handle);
  if (!bridge || !res)
    return VDLSSG_E_INVALID_ARG;
  vdlssg::TicketResult outcome;
  const int rc = bridge->dispatch->result(ticket, &outcome);
  if (rc == VDLSSG_E_INVALID_ARG || rc == VDLSSG_E_BUSY)
    return rc;

  std::memset(res, 0, sizeof(*res));
  res->struct_size = sizeof(*res);
  res->status = outcome.status;
  res->frames_written = outcome.frames_written;
  res->scene_cut = outcome.scene_cut;
  res->cut_diff = outcome.cut_diff;
  res->wall_ms = outcome.wall_ms;
  res->gpu_ms = outcome.gpu_ms;
  res->evaluate_ms = outcome.evaluate_ms;
  if (outcome.status != VDLSSG_OK && outcome.error[0])
    set_last_error(bridge, outcome.error);
  return outcome.status;
}

__declspec(dllexport) int vdlssg_bridge_cancel(void* handle, uint64_t ticket) {
  Bridge* bridge = as_bridge(handle);
  return bridge ? bridge->dispatch->cancel(ticket) : VDLSSG_E_INVALID_ARG;
}

__declspec(dllexport) int vdlssg_bridge_reset(void* handle, char* error, uint32_t error_cap) {
  Bridge* bridge = as_bridge(handle);
  if (!bridge) {
    set_error(error, error_cap, "null bridge");
    return VDLSSG_E_INVALID_ARG;
  }
  const int drained = bridge->dispatch->drain(5000);
  if (drained != VDLSSG_OK) {
    const std::string err =
        "E_TIMEOUT: the engine call did not return within 5 s; close the bridge";
    set_error(error, error_cap, err);
    set_last_error(bridge, err);
    return drained;
  }
  // A seek makes the old pair history meaningless; the next submit starts a fresh stream. The shared
  // handles mpv handed out for the old position die with it, so the caches keyed by them go too.
  bridge->stream.store(bridge->session->newStream());
  vfgb::reset_caches(bridge->gpu);
  bridge->dispatch->resume();
  return VDLSSG_OK;
}

__declspec(dllexport) int vdlssg_bridge_stream(void* handle, uint64_t* stream_id) {
  Bridge* bridge = as_bridge(handle);
  if (!bridge || !stream_id)
    return VDLSSG_E_INVALID_ARG;
  *stream_id = bridge->stream.fetch_add(1) + 1;
  return VDLSSG_OK;
}

__declspec(dllexport) const char* vdlssg_bridge_last_error(void* handle) {
  Bridge* bridge = as_bridge(handle);
  return bridge ? bridge->last_error : "";
}

__declspec(dllexport) void vdlssg_bridge_close(void* handle) {
  Bridge* bridge = as_bridge(handle);
  if (!bridge || bridge->closed.exchange(true))
    return;
  // 先摘掉唤醒回调再停 dispatch：abandoned 时 Bridge 会故意泄漏，回调若还挂着
  // 就会在滤镜销毁后调用 mp_filter_wakeup。
  {
    std::lock_guard<std::mutex> guard(bridge->wake_lock);
    bridge->wake_cb = nullptr;
    bridge->wake_ud = nullptr;
  }
  const bool debug = (debugMask() & 0x40u) != 0;
  if (debug)
    FGLOG_I("vvfg", "close: begin");
  const bool abandoned = bridge->dispatch ? bridge->dispatch->close() : false;
  if (abandoned) {
    // The thread may still hold the GPU objects; leaking beats a use-after-free on teardown.
    return;
  }
  bridge->dispatch.reset();
  // The GPU stage unregisters its textures from the session's CUDA context, so it goes first.
  vfgb::destroy(bridge->gpu);
  bridge->gpu = nullptr;
  // keep=false: the bridge created this session for its own D3D11 context and nobody else holds it.
  vfg::VfgSession::release(bridge->session, /*keep=*/false);
  delete bridge;
  if (debug)
    FGLOG_I("vvfg", "close: done");
}

}  // extern "C"
