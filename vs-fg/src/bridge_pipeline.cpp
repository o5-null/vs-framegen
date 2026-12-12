// bridge_pipeline.cpp - ABI 4 引擎侧的"一条 ticket 怎么执行"与 open/校验。
//
// 导出层（bridge.cpp）只做参数解包与错误码转换；这里放需要 D3D12 与 ngx_session 的实质工作：
// LUID 选卡、格式校验、输出/fence 句柄校验、共享 fence 缓存、dispatch 执行体、open 流程。

#include "bridge_internal.h"
#include "fg_debug_log.h"
#include "profiles.h"

#include <dxgi1_6.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace br {
namespace {

// 写盘前的最后一道闸：每个输出句柄都能在引擎设备上打开，且 desc 与声明一致。
int check_out_handles(Bridge* bridge, const std::vector<void*>& outs, std::string& error) {
  // 临时实验开关：VDLSSG_NOOUTCHECK=1 跳过句柄校验，用于定位 teardown 崩溃。
  ID3D12Device* device = bridge->session->device();
  if (!device) {
    error = "engine device is gone";
    return VDLSSG_E_DEVICE_REMOVED;
  }
  for (size_t i = 0; i < outs.size(); ++i) {
    Microsoft::WRL::ComPtr<ID3D12Resource> res;
    const HRESULT hr =
        device->OpenSharedHandle(static_cast<HANDLE>(outs[i]), IID_PPV_ARGS(&res));
    if (FAILED(hr)) {
      error = "out handle " + std::to_string(i) + " cannot be opened on the engine device";
      return VDLSSG_E_FORMAT;
    }
    const D3D12_RESOURCE_DESC desc = res->GetDesc();
    // ABI 4 要求引擎直写 YUV，格式必须与声明一致；ABI 3 兼容壳不一样：旧滤镜
    // （vf_playkit.c 265df7e 的 out_tex 创建处）固定把输出纹理建成 R8G8B8A8_UNORM，
    // 由引擎在 recordConvertOutput 里按句柄的真实格式分流（YUV 或 RGBA8）。
    // 所以 compat 模式下 RGBA8 是合法输出，不能按声明的 P010/NV12 拒绝。
    const bool declared =
        desc.Format == static_cast<DXGI_FORMAT>(bridge->out.dxgi_format);
    const bool legacy_rgba = bridge->compat && desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
    if ((!declared && !legacy_rgba) || desc.Width != bridge->out.width ||
        desc.Height != bridge->out.height) {
      char detail[256];
      std::snprintf(detail, sizeof(detail),
                    "out handle %zu is %lux%lu fmt=%d mips=%u array=%u, declared %ux%u fmt=%d",
                    i, static_cast<unsigned long>(desc.Width),
                    static_cast<unsigned long>(desc.Height), static_cast<int>(desc.Format),
                    desc.MipLevels, desc.DepthOrArraySize, bridge->out.width,
                    bridge->out.height, static_cast<int>(bridge->out.dxgi_format));
      error = detail;
      return VDLSSG_E_FORMAT;
    }
    // D3D11 共享纹理在 D3D12 侧 Flags 恒为 NONE（D3D11 没有对应的创建标志），所以这里只
    // 拒绝深度/模板用途的纹理；要求 ALLOW_UNORDERED_ACCESS 会拒绝掉所有合法输出。
    if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) {
      error = "out handle " + std::to_string(i) + " is a depth/stencil resource";
      return VDLSSG_E_FORMAT;
    }
  }
  return VDLSSG_OK;
}

void configure_cfg(vdlssg::Config& cfg, const vdlssg_bridge_desc& desc, int adapter,
                   bool adapter_auto) {
  cfg.width = desc.in.width;
  cfg.height = desc.in.height;
  cfg.format = colorOf(desc.in);
  // The sm86 proxy patches exactly one card; desc tells us which one via LUID/adapter_index.
  // adapter_auto 只用于零 LUID 的旧调用方（按其安装记录选卡）。
  cfg.adapterAuto = adapter_auto;
  cfg.adapterIndex = adapter_auto ? 0 : adapter;
  cfg.engine = fg::Engine::Dlss;
  cfg.proxyDir = desc.proxy_dir ? desc.proxy_dir : L"";
  cfg.log = (debugMask() & 0x40u) != 0;
  cfg.sceneThreshold = desc.scene_threshold;
  cfg.duplicateThreshold = desc.duplicate_threshold;
  cfg.quiet = (desc.flags & VDLSSG_DESC_QUIET) != 0;
  // Test switch kept from the ABI 3 shell: 1 = require NVOF, 2 = auto/fail back to zero motion.
  if (const char* env = std::getenv("VDLSSG_NVOF")) {
    const int mode = std::atoi(env);
    if (mode == 1) cfg.motion = fg::MotionMode::Nvof;
    else if (mode == 2) cfg.motion = fg::MotionMode::Auto;
  }
  if (std::getenv("VDLSSG_NVOF_LOG")) cfg.log = true;
}

}  // namespace

static bool g_quiet = false;

uint32_t debugMask() {
  if (g_quiet) return 0u;
  static const uint32_t mask = [] {
    const char* value = std::getenv("PLAYKIT_DEBUG");
    return value && *value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 0)) : 0u;
  }();
  return mask;
}

void set_error(char* out, size_t cap, const std::string& msg) {
  // The bridge layer has no VapourSynth error channel: this line is the only console report.
  std::fprintf(stderr, "[" FG_NS "] error: %s\n", msg.c_str());
  std::fflush(stderr);
  if (!out || cap == 0) return;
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

// The filter's D3D11 LUID -> DXGI enumerator index. Opening an NT shared handle on a D3D12 device
// of another adapter fails (0x887a0005 family), so this is a correctness requirement, not a
// preference.
bool adapter_index_for_luid(uint32_t low, int32_t high, int& index, std::string& error) {
  Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
    error = "CreateDXGIFactory1 failed";
    return false;
  }
  for (UINT i = 0;; ++i) {
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(adapter->GetDesc1(&desc))) continue;
    if (desc.AdapterLuid.LowPart == low &&
        static_cast<int32_t>(desc.AdapterLuid.HighPart) == high) {
      index = static_cast<int>(i);
      return true;
    }
  }
  error = "no DXGI adapter matches the D3D11 device LUID";
  return false;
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
  c.transfer = f.transfer;
  c.primaries = f.primaries;
  return c;
}

// Declared format must be self-consistent (design §3.5). Returns a message naming the field.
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
  const bool nv12 = f.dxgi_format == DXGI_FORMAT_NV12;
  const bool p010 = f.dxgi_format == DXGI_FORMAT_P010;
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
  if (is_out && (kOutFormats & (f.dxgi_format == DXGI_FORMAT_P010 ? VDLSSG_OUT_P010
                                                                  : VDLSSG_OUT_NV12)) == 0) {
    error = "out: dxgi_format is not in the engine's out_format_mask";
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
  caps->engine = VDLSSG_ENGINE_DLSS;
  caps->max_multi = bridge ? bridge->max_multi : 6;
  caps->max_outstanding = kMaxOutstanding;
  caps->out_format_mask = kOutFormats;
  caps->flags = kCapFlags;
}

void fill_format(vdlssg_bridge_format& f, uint32_t width, uint32_t height, int bits, int matrix,
                 bool full_range) {
  std::memset(&f, 0, sizeof(f));
  f.struct_size = sizeof(f);
  f.width = width;
  f.height = height;
  f.dxgi_format = bits == 10 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
  f.bits = bits == 10 ? 10u : 8u;
  f.sub_w = 2;
  f.sub_h = 2;
  f.full_range = full_range ? 1u : 0u;
  f.matrix = matrix;
  f.chroma_location = 0;
}

// 共享 fence：首次见到句柄时 OpenSharedHandle 并缓存；值必须单调递增（设计 §3.5）。
int ensure_fence(Bridge* bridge, void* handle, uint64_t value, std::string& error) {
  std::lock_guard<std::mutex> guard(bridge->fence_lock);
  if (bridge->fences.find(handle) == bridge->fences.end()) {
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    const HRESULT hr = bridge->session->device()->OpenSharedHandle(
        static_cast<HANDLE>(handle), IID_PPV_ARGS(&fence));
    if (FAILED(hr)) {
      error = "fence_handle cannot be opened as ID3D12Fence on the engine device";
      return VDLSSG_E_FORMAT;
    }
    bridge->fences.emplace(handle, fence);
  }
  auto maxIt = bridge->fence_max.find(handle);
  if (maxIt != bridge->fence_max.end() && value <= maxIt->second) {
    error = "fence_value must increase for every submitted pair";
    return VDLSSG_E_FORMAT;
  }
  bridge->fence_max[handle] = value;
  return VDLSSG_OK;
}

int validate_inputs(Bridge* bridge, const vdlssg_bridge_input* in, bool require_fence,
                    WorkItem& work, std::string& error) {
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

  work = WorkItem{};
  work.prev = in->prev_handle;
  work.cur = in->cur_handle;
  work.outs.assign(in->out_handles, in->out_handles + in->out_count);
  work.multi = in->multi;
  work.pair_index = in->pair_index;
  work.stream_id = in->stream_id;
  work.in = bridge->in;

  const int outCheck = check_out_handles(bridge, work.outs, error);
  if (outCheck != VDLSSG_OK) return outCheck;

  if (!require_fence) return VDLSSG_OK;  // ABI 3 兼容壳：旧滤镜没有共享 fence

  work.fence_handle = in->fence_handle;
  work.fence_value = in->fence_value;
  if ((in->flags & VDLSSG_IN_FENCE) == 0 || !in->fence_handle) {
    error = "ABI 4 requires VDLSSG_IN_FENCE with a shared fence handle";
    return VDLSSG_E_INVALID_ARG;
  }
  return ensure_fence(bridge, in->fence_handle, in->fence_value, error);
}

// dispatch 线程里的执行体：先排 fence，再调引擎（引擎内部同步且自带 g_lock）。
void exec_ticket(void* owner, const WorkItem& work, TicketResult& out) {
  auto* bridge = static_cast<Bridge*>(owner);
  std::string error;

  if (work.fence_handle) {
    ID3D12Fence* fence = nullptr;
    {
      std::lock_guard<std::mutex> guard(bridge->fence_lock);
      auto it = bridge->fences.find(work.fence_handle);
      if (it != bridge->fences.end()) fence = it->second.Get();
    }
    ID3D12CommandQueue* queue = bridge->session->queue();
    if (!fence || !queue) {
      out.status = VDLSSG_E_FORMAT;
      std::snprintf(out.error, sizeof(out.error), "shared fence is not cached");
      return;
    }
    // 滤镜的 D3D11 拷贝与引擎的 D3D12 读取之间没有隐式排序，必须显式 Wait（设计 §4.3）。
    // 排进队列即可，不需要 CPU 等待。
    const HRESULT hr = queue->Wait(fence, work.fence_value);
    if (FAILED(hr)) {
      out.status = VDLSSG_E_DEVICE_REMOVED;
      std::snprintf(out.error, sizeof(out.error), "command queue fence wait failed: 0x%08lx",
                    static_cast<unsigned long>(hr));
      return;
    }
  }

  vdlssg::GenerateResult generated;
  const uint64_t stream = work.stream_id ? work.stream_id : bridge->stream.load();
  // ABI 4 的 multi 是"含 cur 的总帧数"，而 NGX DLSS-G 的 MultiFrameCount 是"要插的中间帧数"
  // （docs/vdlssg-multiframe.md:12-16：m 表示等分成 m+1 段）。所以这里必须减一；
  // 老引擎 b9294b9 的调用方也是直接把滤镜传来的 multi-1 当 MultiFrameCount 传下去的。
  const uint32_t mf_count = work.multi > 1 ? work.multi - 1 : 1;
  if ((debugMask() & 0x40u) != 0) {
    std::fprintf(fglog::debug_stream(), "[vdlssg] exec: pair=%lld multi=%u mf=%u outs=%zu stream=%llu\n",
                 static_cast<long long>(work.pair_index), work.multi, mf_count,
                 work.outs.size(), static_cast<unsigned long long>(stream));
  }
  const bool ok = bridge->session->generateTexturesMulti(
      work.prev, work.cur, stream, work.pair_index, mf_count, work.outs.data(),
      static_cast<uint32_t>(work.outs.size()), colorOf(work.in), generated, error);
  if ((debugMask() & 0x40u) != 0) {
    std::fprintf(fglog::debug_stream(), "[vdlssg] exec: generate done ok=%d\n", ok ? 1 : 0);
  }
  if (!ok) {
    // 引擎内部失败要区分"设备丢了"和"这次推理失败"：前者滤镜要永久旁路（设计 §7）。
    ID3D12Device* device = bridge->session->device();
    out.status = device && FAILED(device->GetDeviceRemovedReason()) ? VDLSSG_E_DEVICE_REMOVED
                                                                   : VDLSSG_E_ENGINE;
    std::snprintf(out.error, sizeof(out.error), "%s", error.c_str());
    return;
  }
  out.status = VDLSSG_OK;
  out.frames_written = static_cast<uint32_t>(work.outs.size());
  out.scene_cut = generated.sceneCut ? 1u : 0u;
  out.suppressed = generated.suppressed ? 1u : 0u;
  out.cut_diff = static_cast<float>(generated.cutDiff);
  out.wall_ms = static_cast<float>(generated.wallMs);
  out.gpu_ms = static_cast<float>(generated.gpuMs);
  out.evaluate_ms = static_cast<float>(generated.evaluateMs);
}

Bridge* open_impl(const vdlssg_bridge_desc* desc, vdlssg_bridge_caps* caps_out,
                  std::string& error, bool auto_adapter_if_no_luid) {
  if (!desc || desc->struct_size < sizeof(vdlssg_bridge_desc)) {
    error = "desc is null or struct_size is too small";
    return nullptr;
  }
  if (desc->abi != VDLSSG_BRIDGE_ABI) {
    error = "desc.abi is " + std::to_string(desc->abi) + ", the engine implements " +
            std::to_string(VDLSSG_BRIDGE_ABI);
    return nullptr;
  }
  if (!format_ok(desc->in, false, error)) return nullptr;
  if (!format_ok(desc->out, true, error)) return nullptr;
  if (!formats_match(desc->in, desc->out, error)) return nullptr;

  g_quiet = (desc->flags & VDLSSG_DESC_QUIET) != 0;

  int adapter = 0;
  bool adapter_auto = false;
  if (desc->adapter_index != 0xFFFFFFFFu) {
    adapter = static_cast<int>(desc->adapter_index);
  } else if (auto_adapter_if_no_luid && desc->luid_low == 0 && desc->luid_high == 0) {
    // 必须按 LUID 选卡：传入的 LUID 就是滤镜真正持有共享纹理的那张卡，跨卡打开共享句柄
    // 正是双卡机 device removed 的根因。零 LUID 只可能来自没填 LUID 的老 ABI 3 调用方，
    // 这是唯一允许退回"按 proxy 安装记录自动选卡"的情形，且只告警一次，不静默跨卡。
    adapter_auto = true;
    static bool warned = false;
    if (!warned) {
      warned = true;
      std::fprintf(stderr, "playkit: bridge_create without LUID, falling back to auto adapter\n");
    }
  } else if (!adapter_index_for_luid(desc->luid_low, static_cast<int32_t>(desc->luid_high),
                                     adapter, error)) {
    error = "E_ADAPTER: " + error;
    return nullptr;
  }
  if ((debugMask() & 0x40u) != 0) {
    std::fprintf(stderr,
                 "[vdlssg] open: luid=%08x:%08x adapter=%d(auto=%d) %ux%u %s flags=0x%x "
                 "desc(cut=%.3f dup=%.3f mode=%u)\n",
                 desc->luid_low, desc->luid_high, adapter, adapter_auto ? 1 : 0, desc->in.width,
                 desc->in.height, desc->in.bits == 10 ? "P010" : "NV12", kCapFlags,
                 desc->scene_threshold, desc->duplicate_threshold, desc->mode);
  }

  vdlssg::Config cfg;
  configure_cfg(cfg, *desc, adapter, adapter_auto);
  if ((debugMask() & 0x40u) != 0) {
    std::fprintf(stderr, "[vdlssg] cfg: cut=%.3f dup=%.3f mode=%d\n", cfg.sceneThreshold,
                 cfg.duplicateThreshold, cfg.mode);
  }
  vdlssg::NgxSession* session = vdlssg::NgxSession::acquire(cfg, error);
  if (!session) return nullptr;

  auto* bridge = new Bridge();
  bridge->session = session;
  bridge->stream.store(session->newStream());
  bridge->in = desc->in;
  bridge->out = desc->out;
  bridge->max_multi = static_cast<uint32_t>(fg::engineMaxMulti(fg::Engine::Dlss));
  if (desc->max_multi && desc->max_multi < bridge->max_multi) {
    bridge->max_multi = desc->max_multi;
  }
  bridge->dispatch.reset(new Dispatcher(kMaxOutstanding, &exec_ticket, bridge));
  if (!bridge->dispatch->valid()) {
    bridge->dispatch.reset();
    vdlssg::NgxSession::release(session);
    delete bridge;
    error = "cannot start the bridge dispatch thread";
    return nullptr;
  }
  // 有唤醒回调时，滤镜才走非阻塞 pop；没有回调的调用方继续用 wait。
  bridge->dispatch->set_notify(&br::bridge_wakeup, bridge);
  if (caps_out) fill_caps(bridge, caps_out);
  return bridge;
}

}  // namespace br
