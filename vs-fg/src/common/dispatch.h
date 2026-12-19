#pragma once
// ABI 4 的提交队列：bridge 内唯一的 dispatch 线程 + FIFO（设计 §3.11 / §2.5）。
//
// 引擎的每次 process 都在 d3d12_ctx 的 endAndWait 上同步阻塞，所以 ABI 4 的 submit 只能
// "入队"，真正的引擎调用由本文件的线程串行执行。排队、per-ticket 事件、cancel 三态、
// reset 排空与 close 的 5 s 退出上限都在这里，bridge.cpp 只回答"一条 ticket 怎么执行"。
//
// 约定：
//   - 句柄（prev/cur/out/fence）只按值拷贝，所有权始终在滤镜，滤镜在 result 之前保活它们；
//   - 结果与错误文本存在 ticket 记录里，wait/poll 只回答"完成没有"；
//   - close 超时后线程标记 abandoned：不 join、不 TerminateThread、不释放任何对象（宁可泄漏）。

#include "common/pk_abi.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace vdlssg {

// 一条 ticket 的结果记录（dispatch 线程写，滤镜线程读）
struct TicketResult {
  int32_t status = VDLSSG_E_ENGINE;
  uint32_t frames_written = 0;
  uint32_t scene_cut = 0;
  uint32_t suppressed = 0;  // ABI 3 兼容壳的 stats.suppressed
  float cut_diff = 0.0f;
  float wall_ms = 0.0f;
  float gpu_ms = 0.0f;
  float evaluate_ms = 0.0f;
  char error[240] = {};
};

// 入队时拷贝的工作项：句柄按值保存，不接管所有权
struct WorkItem {
  void* prev = nullptr;
  void* cur = nullptr;
  std::vector<void*> outs;
  uint32_t multi = 2;
  int64_t pair_index = 0;
  uint64_t stream_id = 0;
  void* fence_handle = nullptr;
  uint64_t fence_value = 0;
  // 该对的输入描述（submit 时快照，避免 configure/reset 与执行线程竞争）
  struct vdlssg_bridge_format in;
};

class Dispatcher {
 public:
  // 在 dispatch 线程里执行一次引擎调用（含 fence 等待）。不得抛异常。
  using Exec = void (*)(void* owner, const WorkItem& work, TicketResult& out);
  // 一个 ticket 完成后在 dispatch 线程上回调；滤镜用它 mp_filter_wakeup。
  using Notify = void (*)(void* ud);

  Dispatcher(uint32_t capacity, Exec exec, void* owner);
  ~Dispatcher();

  Dispatcher(const Dispatcher&) = delete;
  Dispatcher& operator=(const Dispatcher&) = delete;

  bool valid() const { return thread_ != nullptr; }

  int submit(const WorkItem& work, uint64_t* ticket);   // VDLSSG_OK / E_BUSY / E_OOM
  int poll(uint64_t ticket);                            // 1 完成 / 0 未完成 / <0
  int wait(uint64_t ticket, uint32_t timeout_ms);       // 完成返 OK / 超时 E_TIMEOUT
  int result(uint64_t ticket, TicketResult* out);       // 取结果并释放 ticket
  int cancel(uint64_t ticket);                          // 三态 cancel
  int drain(uint32_t timeout_ms);                       // reset ①②③：停止入队 + 排空 + 等在跑的
  void resume();                                        // reset ⑥：恢复接受提交
  bool close();                                         // 返回 true = 线程 abandoned
  // 每个 ticket 完成时回调一次（异步滤镜的唤醒源）；只在 dispatch 线程调用。
  void set_notify(Notify cb, void* ud);

  bool abandoned() const { return abandoned_; }

 private:
  struct Slot;

  static unsigned int __stdcall threadEntry(void* self);
  void threadMain();
  std::shared_ptr<Slot> findLocked(uint64_t ticket) const;
  uint32_t outstandingLocked() const;

  uint32_t capacity_;
  Exec exec_;
  void* owner_;
  void* thread_ = nullptr;  // HANDLE，避免头文件引入 windows.h
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::shared_ptr<Slot>> pending_;
  std::unordered_map<uint64_t, std::shared_ptr<Slot>> slots_;
  std::shared_ptr<Slot> running_;
  uint64_t next_ticket_ = 0;
  Notify notify_ = nullptr;
  void* notify_ud_ = nullptr;
  bool stop_ = false;
  bool draining_ = false;
  bool closed_ = false;
  bool abandoned_ = false;
};

}  // namespace vdlssg
