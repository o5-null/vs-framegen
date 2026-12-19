#pragma once
// ABI 4 引擎侧 bridge 的内部契约：会话、dispatch 队列、共享 fence 缓存与校验/执行函数。
// 只有 bridge.cpp（导出层）与 bridge_pipeline.cpp（校验+执行+open）包含它。

#include "common/pk_abi.h"

#include "common/dispatch.h"
#include "engines/ngx/ngx_session.h"

#include <atomic>
#include <cstdint>
#include <d3d12.h>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <wrl/client.h>

namespace br {

using vdlssg::Dispatcher;
using vdlssg::TicketResult;
using vdlssg::WorkItem;

// 一条 dispatch 线程，队列深度等于滤镜的 ring 深（设计 §3.11）
constexpr uint32_t kMaxOutstanding = 2;
constexpr uint32_t kOutFormats = VDLSSG_OUT_NV12 | VDLSSG_OUT_P010;
constexpr uint32_t kCapFlags = VDLSSG_CAP_ASYNC | VDLSSG_CAP_YUV_OUT | VDLSSG_CAP_SCENE_CUT |
                               VDLSSG_CAP_RECONFIGURE | VDLSSG_CAP_MULTI_OUTSTANDING |
                               VDLSSG_CAP_LUID | VDLSSG_CAP_RESET | VDLSSG_CAP_FENCE |
                               VDLSSG_CAP_SETTINGS;

struct Bridge {
  vdlssg::NgxSession* session = nullptr;
  std::unique_ptr<Dispatcher> dispatch;
  std::atomic<uint64_t> stream{0};
  int64_t pair = -1;
  vdlssg_bridge_format in{};
  vdlssg_bridge_format out{};
  uint32_t max_multi = 6;
  bool compat = false;
  std::atomic<bool> closed{false};
  // 兼容壳的 scene-cut 查询（ABI 3 的 vdlssg_bridge_scene_cut 读这两个字段）
  int last_cut = 0;
  double last_cut_diff = 0.0;
  // 共享 fence 缓存：key 是滤镜的 NT 句柄，句柄归滤镜，close 只 Release ID3D12Fence
  std::mutex fence_lock;
  std::unordered_map<void*, Microsoft::WRL::ComPtr<ID3D12Fence>> fences;
  std::unordered_map<void*, uint64_t> fence_max;
  // last_error 的便利访问器（并发下不可靠，不参与判定）
  std::mutex error_lock;
  char last_error[512] = {};
  // 可选唤醒回调：dispatch 线程完成后调用；wake_lock 让 set_wakeup(NULL)
  // 能等待正在执行的回调，避免滤镜销毁后还被唤醒。
  std::mutex wake_lock;
  vdlssg_wakeup_fn wake_cb = nullptr;
  void* wake_ud = nullptr;
};

uint32_t debugMask();
void set_error(char* out, size_t cap, const std::string& msg);
void set_last_error(Bridge* bridge, const std::string& msg);

// dispatch 完成回调的桥内分发：读 wake_cb 并在 wake_lock 下调用。
void bridge_wakeup(void* bridge);

// 滤镜的 D3D11 LUID -> DXGI 枚举 index（跨 adapter 打不开共享句柄，故非可选）
bool adapter_index_for_luid(uint32_t low, int32_t high, int& index, std::string& error);

fg::ColorFormat colorOf(const vdlssg_bridge_format& f);
bool format_ok(const vdlssg_bridge_format& f, bool is_out, std::string& error);
bool formats_match(const vdlssg_bridge_format& in, const vdlssg_bridge_format& out,
                   std::string& error);
void fill_caps(Bridge* bridge, vdlssg_bridge_caps* caps);
void fill_format(vdlssg_bridge_format& f, uint32_t width, uint32_t height, int bits, int matrix,
                 bool full_range);

// submit 时在滤镜线程上做的校验/缓存（返回 VDLSSG_E_*）
int ensure_fence(Bridge* bridge, void* handle, uint64_t value, std::string& error);
int validate_inputs(Bridge* bridge, const vdlssg_bridge_input* in, bool require_fence,
                    WorkItem& work, std::string& error);

// dispatch 线程里的执行体：先排 fence，再调引擎
void exec_ticket(void* owner, const WorkItem& work, TicketResult& out);

// open 的完整流程（ABI 4 导出与 ABI 3 兼容壳共用）
// auto_adapter_if_no_luid：仅兼容壳传 true，让零 LUID 的老调用方退回按 proxy 安装记录选卡
Bridge* open_impl(const vdlssg_bridge_desc* desc, vdlssg_bridge_caps* caps_out,
                  std::string& error, bool auto_adapter_if_no_luid = false);

}  // namespace br
