// C ABI (ABI 4) used by the mpv filter playkit: D3D11 NV12/P010 shared NT handles in, the
// engine writes the generated frames straight back into NV12/P010 shared textures.
//
// There is no VideoProcessor and no RGBA8 path here: an engine that can only write RGBA8 is
// bypassed by the filter, not by this file. Every entry point that takes handles only hands the
// engine calls to the dispatch thread (dispatch.cpp); the only blocking call is wait/result.
//
// The ABI 3 shell (_create/_process/_scene_cut/_destroy) stays for filters built before ABI 4.
// It opens the bridge once in _create and reuses it, so a per-pair call is a submit, not a cold
// engine start (that used to cost ~2 s per pair).
//
// This file is the export layer only: argument unpacking, error text and status mapping. The
// D3D12 work (validation, fence wait, engine call, open) lives in bridge_pipeline.cpp.

#include "pk_abi.h"

#include "bridge_internal.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

// 保持 ABI 3 的布局：兼容壳用它填 stats。
struct VdlssgBridgeStats {
  double wall_ms;
  double evaluate_ms;
  double gpu_ms;
  int suppressed;
};

namespace {

using br::Bridge;

// 句柄为空时所有入口都只回一个错误码，绝不 deref。
Bridge* as_bridge(void* handle) { return static_cast<Bridge*>(handle); }

}  // namespace

namespace br {

void bridge_wakeup(void* ud) {
  Bridge* bridge = static_cast<Bridge*>(ud);
  std::lock_guard<std::mutex> guard(bridge->wake_lock);
  if (bridge->wake_cb) bridge->wake_cb(bridge->wake_ud);
}

}  // namespace br

extern "C" {

// ABI 4 的导出：abi() 仍返回 4，让旧滤镜的 "abi >= 2 能写 YCbCr" 判定继续成立。
__declspec(dllexport) int vdlssg_bridge_abi(void) { return VDLSSG_BRIDGE_ABI; }

__declspec(dllexport) int vdlssg_bridge_query(uint32_t want_abi, vdlssg_bridge_caps* caps,
                                              uint32_t caps_size) {
  if (!caps || caps_size < 8) return VDLSSG_E_INVALID_ARG;
  const uint32_t bytes = caps_size < sizeof(*caps) ? caps_size : sizeof(*caps);
  std::memset(caps, 0, bytes);
  caps->struct_size = sizeof(*caps);
  caps->abi = VDLSSG_BRIDGE_ABI;
  if (want_abi != VDLSSG_BRIDGE_ABI) return VDLSSG_E_ABI;
  if (bytes < sizeof(*caps)) return VDLSSG_OK;  // 旧调用方只认识 abi/struct_size
  br::fill_caps(nullptr, caps);
  return VDLSSG_OK;
}

__declspec(dllexport) void* vdlssg_bridge_open(const vdlssg_bridge_desc* desc,
                                               vdlssg_bridge_caps* caps_out, char* error,
                                               uint32_t error_cap) {
  std::string err;
  Bridge* bridge = br::open_impl(desc, caps_out, err);
  if (!bridge) br::set_error(error, error_cap, err);
  return bridge;
}

__declspec(dllexport) int vdlssg_bridge_configure(void* handle, const vdlssg_bridge_format* in,
                                                  const vdlssg_bridge_format* out, char* error,
                                                  uint32_t error_cap) {
  Bridge* bridge = as_bridge(handle);
  std::string err;
  if (!bridge || !in || !out) {
    br::set_error(error, error_cap, "null bridge or format");
    return VDLSSG_E_INVALID_ARG;
  }
  if (!br::format_ok(*in, false, err) || !br::format_ok(*out, true, err) ||
      !br::formats_match(*in, *out, err)) {
    br::set_error(error, error_cap, err);
    br::set_last_error(bridge, err);
    return VDLSSG_E_FORMAT;
  }
  // 引擎一次只建一种尺寸/位深的会话；布局变了只能 close + 重新 open。
  if (in->width != bridge->in.width || in->height != bridge->in.height ||
      in->dxgi_format != bridge->in.dxgi_format || in->bits != bridge->in.bits) {
    err = "E_UNSUPPORTED: changing size or pixel layout needs a new bridge";
    br::set_error(error, error_cap, err);
    br::set_last_error(bridge, err);
    return VDLSSG_E_UNSUPPORTED;
  }
  // 颜色编码是每帧属性（ColorFormat 随调用传入），可以原地更新。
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
    br::set_error(error, error_cap, "null bridge");
    return VDLSSG_E_INVALID_ARG;
  }
  br::WorkItem work;
  const int validate = br::validate_inputs(bridge, in, true, work, err);
  if (validate != VDLSSG_OK) {
    br::set_error(error, error_cap, err);
    br::set_last_error(bridge, err);
    return validate;
  }
  const int rc = bridge->dispatch->submit(work, ticket);
  if (rc != VDLSSG_OK) {
    err = rc == VDLSSG_E_BUSY ? "bridge queue is full (max_outstanding)"
                              : "cannot create the ticket event";
    br::set_error(error, error_cap, err);
    br::set_last_error(bridge, err);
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
    br::set_error(error, error_cap, "null bridge");
    return VDLSSG_E_INVALID_ARG;
  }
  const int rc = bridge->dispatch->wait(ticket, timeout_ms);
  if (rc == VDLSSG_E_TIMEOUT) {
    br::set_error(error, error_cap, "timed out waiting for the ticket");
    br::set_last_error(bridge, "E_TIMEOUT: wait() timed out");
  } else if (rc == VDLSSG_E_INVALID_ARG) {
    br::set_error(error, error_cap, "unknown ticket");
  }
  return rc;
}

__declspec(dllexport) int vdlssg_bridge_result(void* handle, uint64_t ticket,
                                               vdlssg_bridge_result* res) {
  Bridge* bridge = as_bridge(handle);
  if (!bridge || !res) return VDLSSG_E_INVALID_ARG;
  vdlssg::TicketResult outcome;
  const int rc = bridge->dispatch->result(ticket, &outcome);
  if (rc == VDLSSG_E_INVALID_ARG || rc == VDLSSG_E_BUSY) return rc;

  std::memset(res, 0, sizeof(*res));
  res->struct_size = sizeof(*res);
  res->status = outcome.status;
  res->frames_written = outcome.frames_written;
  res->scene_cut = outcome.scene_cut;
  res->cut_diff = outcome.cut_diff;
  res->wall_ms = outcome.wall_ms;
  res->gpu_ms = outcome.gpu_ms;
  res->evaluate_ms = outcome.evaluate_ms;
  bridge->last_cut = outcome.scene_cut ? 1 : 0;
  bridge->last_cut_diff = outcome.cut_diff;
  if (outcome.status != VDLSSG_OK && outcome.error[0]) {
    br::set_last_error(bridge, outcome.error);
  }
  return outcome.status;
}

__declspec(dllexport) int vdlssg_bridge_cancel(void* handle, uint64_t ticket) {
  Bridge* bridge = as_bridge(handle);
  return bridge ? bridge->dispatch->cancel(ticket) : VDLSSG_E_INVALID_ARG;
}

__declspec(dllexport) int vdlssg_bridge_reset(void* handle, char* error, uint32_t error_cap) {
  Bridge* bridge = as_bridge(handle);
  if (!bridge) {
    br::set_error(error, error_cap, "null bridge");
    return VDLSSG_E_INVALID_ARG;
  }
  // ①②③ 停止入队、作废未开始的 ticket、等正在执行的那一次返回（上限 5 s）
  const int drained = bridge->dispatch->drain(5000);
  if (drained != VDLSSG_OK) {
    const std::string err =
        "E_TIMEOUT: the engine call did not return within 5 s; close the bridge";
    br::set_error(error, error_cap, err);
    br::set_last_error(bridge, err);
    return drained;
  }
  // ④ 清引擎的配对历史（seek 后旧前缀不再等同于 cur - 1）
  bridge->session->resetHistory();
  // ⑤ 递增内部 stream 号
  bridge->stream.fetch_add(1);
  // ⑥ 恢复接受提交
  bridge->dispatch->resume();
  return VDLSSG_OK;
}

__declspec(dllexport) int vdlssg_bridge_stream(void* handle, uint64_t* stream_id) {
  Bridge* bridge = as_bridge(handle);
  if (!bridge || !stream_id) return VDLSSG_E_INVALID_ARG;
  *stream_id = bridge->stream.fetch_add(1) + 1;
  return VDLSSG_OK;
}

// 最近一次失败的文本（便利访问器：并发下不保证是"你的"那次失败，不参与判定）。
__declspec(dllexport) const char* vdlssg_bridge_last_error(void* handle) {
  Bridge* bridge = as_bridge(handle);
  return bridge ? bridge->last_error : "";
}

__declspec(dllexport) void vdlssg_bridge_close(void* handle) {
  Bridge* bridge = as_bridge(handle);
  if (!bridge || bridge->closed.exchange(true)) return;
  // 先摘掉唤醒回调再停 dispatch：abandoned 时 Bridge 会故意泄漏，回调若还挂着
  // 就会在滤镜销毁后调用 mp_filter_wakeup。wake_lock 同时等掉在飞的那一次回调。
  {
    std::lock_guard<std::mutex> guard(bridge->wake_lock);
    bridge->wake_cb = nullptr;
    bridge->wake_ud = nullptr;
  }
  const bool debug = (br::debugMask() & 0x40u) != 0;
  if (debug) std::fprintf(stderr, "[vdlssg] close: begin\n");
  const bool abandoned = bridge->dispatch ? bridge->dispatch->close() : false;
  if (debug) std::fprintf(stderr, "[vdlssg] close: dispatcher stopped abandoned=%d\n", abandoned ? 1 : 0);
  // 只 Release 缓存的 ID3D12Fence；NT 句柄归滤镜，绝不 CloseHandle。
  {
    std::lock_guard<std::mutex> guard(bridge->fence_lock);
    bridge->fences.clear();
    bridge->fence_max.clear();
  }
  if (abandoned) {
    // 线程可能仍引用会话与 D3D12 上下文：故意泄漏，避免 use-after-free（设计 §3.11）。
    return;
  }
  bridge->dispatch.reset();
  if (debug) std::fprintf(stderr, "[vdlssg] close: releasing session\n");
  // 宿主（mpv 的 D3D11 设备）随后就会销毁它创建的那些共享纹理；在这些引用消失之前，
  // 先把引擎侧从共享句柄打开的资源全部释放，否则 proxy 后端卸载时会访问已释放的共享资源。
  bridge->session->releaseSharedResources();
  // keep=false：close 表示滤镜生命周期结束，会话必须当场销毁（见 ngx_session.h 注释）。
  vdlssg::NgxSession::release(bridge->session, /*keep=*/false);
  if (debug) std::fprintf(stderr, "[vdlssg] close: session released\n");
  delete bridge;
  if (debug) std::fprintf(stderr, "[vdlssg] close: done\n");
}

// ---- ABI 3 兼容壳：一次 open 后复用，_process 只是 submit + wait + result ----

namespace {

// 老 ABI 3 的 matrix 取值域有两个来源，都不等于 ABI 4 契约里的集合：
// 1) 老引擎 b9294b9:vs-dlssg/src/bridge.cpp 只把 matrix 原样塞进 ColorFormat，
//    由 yuv.h:yuvCoefficients() 解释：认 1/4/5/6/7/9/10（H.273 编号），其余一律按 BT.709；
// 2) 老滤镜（dev/mpv 的 2026.11.23 构建）直接把用户选项 matrix 传下来，默认 0 表示
//    "没指定"，实测 create 收到 matrix=0、bits=10、full_range=0。
// 因此兼容壳里做 legacy -> ABI 4 的翻译；ABI 4 的 _open 仍只收 1/5/6/7/9/10，不放宽。
int legacy_matrix_to_abi4(int matrix, bool& translated) {
  translated = false;
  switch (matrix) {
    case 0:      // 未指定：老引擎按 BT.709 处理（yuvCoefficients 的 default 分支）
      translated = true;
      return 1;
    case 4:      // FCC 与 BT.601/170M 在 yuv.h 里是同一组系数，ABI 4 不带 4，折成 5
      translated = true;
      return 5;
    case 1:
    case 5:
    case 6:
    case 7:
    case 9:
    case 10:
      return matrix;
    default:     // 老引擎同样落到 BT.709 默认分支，保持一致
      translated = true;
      return 1;
  }
}

}  // namespace

__declspec(dllexport) void* vdlssg_bridge_create(uint32_t luid_low, int32_t luid_high,
                                                 uint32_t width, uint32_t height, int bits,
                                                 int matrix, int full_range,
                                                 const wchar_t* proxy_dir, char* error,
                                                 size_t error_cap) {
  vdlssg_bridge_desc desc{};
  // 老滤镜的 create 参数域与 ABI 4 不同，先把它记下来（PLAYKIT_DEBUG=0x40）再翻译。
  if ((br::debugMask() & 0x40u) != 0) {
    std::fprintf(stderr, "[vdlssg] create(legacy): %ux%u bits=%d matrix=%d full_range=%d\n", width,
                 height, bits, matrix, full_range);
  }
  bool translated = false;
  const int abi4_matrix = legacy_matrix_to_abi4(matrix, translated);
  if (translated && (br::debugMask() & 0x40u) != 0) {
    std::fprintf(stderr, "[vdlssg] create(legacy): matrix %d -> ABI 4 matrix %d\n", matrix,
                 abi4_matrix);
  }
  // 老滤镜只会传 8（NV12）或 10（P010）；其它值在老引擎里同样没有意义，直接拒绝。
  if (bits != 8 && bits != 10) {
    br::set_error(error, error_cap, "legacy create: bits must be 8 or 10");
    return nullptr;
  }
  desc.struct_size = sizeof(desc);
  desc.abi = VDLSSG_BRIDGE_ABI;
  desc.proxy_dir = proxy_dir;
  desc.luid_low = luid_low;
  desc.luid_high = static_cast<uint32_t>(luid_high);
  desc.adapter_index = 0xFFFFFFFFu;
  br::fill_format(desc.in, width, height, bits, abi4_matrix, full_range != 0);
  desc.out = desc.in;
  desc.max_multi = 6;
  std::string err;
  // 零 LUID 只出现在没填 LUID 的老调用方，允许其退回按 proxy 安装记录选卡。
  const bool no_luid = (luid_low == 0 && desc.luid_high == 0);
  Bridge* bridge = br::open_impl(&desc, nullptr, err, no_luid);
  if (!bridge) {
    br::set_error(error, error_cap, err);
    return nullptr;
  }
  bridge->compat = true;
  return bridge;
}

__declspec(dllexport) int vdlssg_bridge_process(void* handle, void* prev, void* cur, void** outs,
                                                uint32_t out_count, uint32_t multi_count,
                                                VdlssgBridgeStats* stats, char* error,
                                                size_t error_cap) {
  Bridge* bridge = as_bridge(handle);
  if (!bridge) {
    br::set_error(error, error_cap, "null bridge");
    return 1;
  }
  if (!prev || !cur || !outs || out_count == 0) {
    br::set_error(error, error_cap, "null shared texture arguments");
    return 1;
  }

  // 老 ABI 3 的 multi_count 是"生成帧数"（= multi - 1），ABI 4 的 multi 是"含 cur 的总帧数"；
  // 老滤镜两个参数都传 multi - 1（vf_playkit.c: b->out_count 与 multi-1 同时传入），
  // 所以这里核对后把 multi 翻成 total。老引擎也是把该值当 multiFrameCount 用的。
  if (multi_count == 0 || out_count != multi_count) {
    br::set_error(error, error_cap, "legacy process: out_count must equal multi_count");
    return 1;
  }
  const uint32_t multi_total = multi_count + 1;

  vdlssg_bridge_input in{};
  in.prev_handle = prev;
  in.cur_handle = cur;
  in.out_handles = outs;
  in.out_count = out_count;
  in.multi = multi_total;
  in.pair_index = ++bridge->pair;
  in.stream_id = bridge->stream.load();

  // 旧滤镜没有共享 fence：不校验 VDLSSG_IN_FENCE（与 ABI 3 的行为一致）。
  br::WorkItem work;
  std::string err;
  int rc = br::validate_inputs(bridge, &in, false, work, err);
  // 诊断开关：VDLSSG_INLINE=1 时在调用线程直接执行引擎，用来判定崩溃是否与 dispatch
  // 线程的亲和性有关（DLSS-G proxy 可能假设 Init/Evaluate 在同一线程）。
  if (std::getenv("VDLSSG_INLINE")) {
    vdlssg::TicketResult direct;
    br::exec_ticket(bridge, work, direct);
    bridge->last_cut = direct.scene_cut ? 1 : 0;
    bridge->last_cut_diff = direct.cut_diff;
    if (stats) {
      stats->wall_ms = direct.wall_ms;
      stats->evaluate_ms = direct.evaluate_ms;
      stats->gpu_ms = direct.gpu_ms;
      stats->suppressed = static_cast<int>(direct.suppressed);
    }
    if ((br::debugMask() & 0x40u) != 0) {
      std::fprintf(stderr,
                   "[vdlssg] process: done(inline) status=%d frames=%u wall=%.2f eval=%.2f gpu=%.2f\n",
                   direct.status, direct.frames_written, direct.wall_ms,
                   direct.evaluate_ms, direct.gpu_ms);
    }
    if (direct.status != VDLSSG_OK) {
      const char* text = direct.error[0] ? direct.error : "engine call failed";
      br::set_error(error, error_cap, text);
      br::set_last_error(bridge, text);
      return 2;
    }
    return 0;
  }
  uint64_t ticket = 0;
  if (rc == VDLSSG_OK) rc = bridge->dispatch->submit(work, &ticket);
  if (rc != VDLSSG_OK) {
    if (err.empty()) err = rc == VDLSSG_E_BUSY ? "bridge queue is full" : "submit failed";
    br::set_error(error, error_cap, err);
    br::set_last_error(bridge, err);
    return 2;
  }
  if ((br::debugMask() & 0x40u) != 0) {
    std::fprintf(stderr, "[vdlssg] process: submitted ticket=%llu\n",
                 static_cast<unsigned long long>(ticket));
  }

  rc = bridge->dispatch->wait(ticket, 60000);
  if ((br::debugMask() & 0x40u) != 0) {
    std::fprintf(stderr, "[vdlssg] process: wait rc=%d ticket=%llu\n", rc,
                 static_cast<unsigned long long>(ticket));
  }
  if (rc == VDLSSG_E_TIMEOUT) {
    bridge->dispatch->cancel(ticket);
    br::set_error(error, error_cap, "timed out waiting for the engine");
    return 2;
  }

  vdlssg::TicketResult outcome;
  const int status = bridge->dispatch->result(ticket, &outcome);
  if (status != VDLSSG_OK) {
    const char* text = outcome.error[0] ? outcome.error : "engine call failed";
    br::set_error(error, error_cap, text);
    br::set_last_error(bridge, text);
    return 2;
  }
  bridge->last_cut = outcome.scene_cut ? 1 : 0;
  bridge->last_cut_diff = outcome.cut_diff;
  if ((br::debugMask() & 0x40u) != 0) {
    std::fprintf(stderr,
                 "[vdlssg] process: done status=%d frames=%u wall=%.2f eval=%.2f gpu=%.2f suppressed=%u\n",
                 status, outcome.frames_written, outcome.wall_ms, outcome.evaluate_ms,
                 outcome.gpu_ms, outcome.suppressed);
  }
  if (stats) {
    stats->wall_ms = outcome.wall_ms;
    stats->evaluate_ms = outcome.evaluate_ms;
    stats->gpu_ms = outcome.gpu_ms;
    stats->suppressed = static_cast<int>(outcome.suppressed);
  }
  return 0;
}

// 1 when the last pair looked like a shot change; 0 otherwise (also 0 for a null handle).
__declspec(dllexport) int vdlssg_bridge_scene_cut(void* handle, double* diff) {
  Bridge* bridge = as_bridge(handle);
  if (!bridge) {
    if (diff) *diff = 0.0;
    return 0;
  }
  if (diff) *diff = bridge->last_cut_diff;
  return bridge->last_cut;
}

__declspec(dllexport) void vdlssg_bridge_destroy(void* handle) { vdlssg_bridge_close(handle); }

}  // extern "C"
