// dispatch.cpp - ABI 4 提交队列的实现（设计 §3.11）。
//
// 一个线程、一个 FIFO、每条 ticket 一个 auto-reset 事件。线程体只做"取一条 → 执行 →
// 写结果 → 置事件"，所有等待都发生在滤镜线程的 wait()/result() 上，没有忙等。

#include "common/dispatch.h"
#include "common/fg_log.h"

#include <windows.h>
#include <process.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>

namespace vdlssg {
namespace {

void putError(char* dst, size_t cap, const char* msg) {
  if (!dst || cap == 0 || !msg) return;
  size_t n = std::strlen(msg);
  if (n > cap - 1) n = cap - 1;
  std::memcpy(dst, msg, n);
  dst[n] = '\0';
}

bool debugBit(uint32_t bit) {
  static const uint32_t mask = [] {
    const char* value = std::getenv("PLAYKIT_DEBUG");
    return value && *value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 0)) : 0u;
  }();
  return (mask & bit) != 0;
}

// SEH 保护：引擎调用里的访问违例必须变成 E_ENGINE，而不是带走 mpv。
// 本函数只碰 POD，不能有需要析构的局部对象（MSVC 对 __try 的限制）。
void runGuarded(Dispatcher::Exec exec, void* owner, const WorkItem* work, TicketResult* out) {
  __try {
    exec(owner, *work, *out);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    out->status = VDLSSG_E_ENGINE;
    out->frames_written = 0;
    putError(out->error, sizeof(out->error), "engine call raised a structured exception");
  }
}

}  // namespace

struct Dispatcher::Slot {
  enum State { Queued, Running, Done };

  uint64_t ticket = 0;
  void* event = nullptr;  // auto-reset，初始未置位
  WorkItem work;
  TicketResult result;
  State state = Queued;
  bool cancel_requested = false;
};

Dispatcher::Dispatcher(uint32_t capacity, Exec exec, void* owner)
    : capacity_(capacity ? capacity : 1), exec_(exec), owner_(owner) {
  const uintptr_t handle =
      _beginthreadex(nullptr, 0, &Dispatcher::threadEntry, this, 0, nullptr);
  thread_ = reinterpret_cast<void*>(handle);
}

Dispatcher::~Dispatcher() {
  // abandoned 的线程仍引用 this，调用方（bridge_close）不会走到这里。
  if (!closed_) close();
}

unsigned int __stdcall Dispatcher::threadEntry(void* self) {
  // 这个线程是常驻的，它抛出任何异常都会 std::terminate → ucrtbase!abort，整个播放进程随之
  // 退出（vvfg 5 分钟长播崩溃的调用栈正是这条）。threadMain 内部已把引擎调用和回调各自兜住，
  // 这里是最后一道网：兜不住也要留下日志，并让线程体面结束而不是 abort。
  try {
    static_cast<Dispatcher*>(self)->threadMain();
  } catch (const std::exception& e) {
    FGLOG_I("vdlssg", "dispatch: worker thread terminated by an exception: %s", e.what());
    std::fflush(stderr);
  } catch (...) {
    FGLOG_I("vdlssg", "dispatch: worker thread terminated by an unknown exception");
    std::fflush(stderr);
  }
  return 0;
}

std::shared_ptr<Dispatcher::Slot> Dispatcher::findLocked(uint64_t ticket) const {
  auto it = slots_.find(ticket);
  return it == slots_.end() ? nullptr : it->second;
}

uint32_t Dispatcher::outstandingLocked() const {
  return static_cast<uint32_t>(pending_.size()) + (running_ ? 1u : 0u);
}

void Dispatcher::threadMain() {
  std::unique_lock<std::mutex> lock(mutex_);
  for (;;) {
    cv_.wait(lock, [this] { return stop_ || !pending_.empty(); });
    if (stop_) break;

    std::shared_ptr<Slot> slot = pending_.front();
    pending_.pop_front();
    slot->state = Slot::Running;
    running_ = slot;
    lock.unlock();

    TicketResult outcome;
    outcome.status = VDLSSG_E_ENGINE;
    // runGuarded 的 __try/__except 只接 SEH；C++ 异常（bad_alloc 等）会穿过它。若放任穿越，
    // 异常越过 threadMain 就是 std::terminate。这里把它变成一条失败的 ticket，等待者照常醒来。
    try {
      runGuarded(exec_, owner_, &slot->work, &outcome);
    } catch (const std::exception& e) {
      outcome.status = VDLSSG_E_ENGINE;
      outcome.frames_written = 0;
      putError(outcome.error, sizeof(outcome.error), e.what());
    } catch (...) {
      outcome.status = VDLSSG_E_ENGINE;
      outcome.frames_written = 0;
      putError(outcome.error, sizeof(outcome.error), "engine call raised an unknown C++ exception");
    }

    lock.lock();
    // 执行中被 cancel：事件照常置位，但结果按契约一律是 E_CANCELLED（§3.11 表）
    if (slot->cancel_requested) {
      outcome.status = VDLSSG_E_CANCELLED;
      putError(outcome.error, sizeof(outcome.error), "cancelled while running");
    }
    slot->result = outcome;
    if (running_.get() == slot.get()) running_.reset();
    slot->state = Slot::Done;
    ::SetEvent(static_cast<HANDLE>(slot->event));
    cv_.notify_all();

    // 回调在锁外执行：滤镜的 mp_filter_wakeup 只入队，但不要让它有机会
    // 回调用到 dispatch 的锁。notify_ 在 open 后固定，无需担心生命周期。
    Notify notify = notify_;
    void* notify_ud = notify_ud_;
    if (notify) {
      lock.unlock();
      // 滤镜的 wakeup 回调同样在自己的栈上被调用；它一抛，线程就回不来了。
      try {
        notify(notify_ud);
      } catch (const std::exception& e) {
        FGLOG_I("vdlssg", "dispatch: notify callback threw: %s (ignored)", e.what());
        std::fflush(stderr);
      } catch (...) {
        FGLOG_I("vdlssg", "dispatch: notify callback threw an unknown exception (ignored)");
        std::fflush(stderr);
      }
      lock.lock();
    }
  }

  // close：还在排队的 ticket 一律作废并置事件，避免等它们的线程永远睡着
  for (auto& slot : pending_) {
    if (slot->state == Slot::Done) continue;
    slot->result = TicketResult{};
    slot->result.status = VDLSSG_E_CANCELLED;
    putError(slot->result.error, sizeof(slot->result.error), "bridge closed");
    slot->state = Slot::Done;
    ::SetEvent(static_cast<HANDLE>(slot->event));
  }
  pending_.clear();
}

int Dispatcher::submit(const WorkItem& work, uint64_t* ticket) {
  if (!ticket) return VDLSSG_E_INVALID_ARG;
  std::lock_guard<std::mutex> guard(mutex_);
  if (stop_ || draining_) return VDLSSG_E_BUSY;
  if (outstandingLocked() >= capacity_) return VDLSSG_E_BUSY;

  auto slot = std::make_shared<Slot>();
  slot->event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!slot->event) return VDLSSG_E_OOM;
  slot->ticket = ++next_ticket_;
  slot->work = work;
  *ticket = slot->ticket;
  slots_.emplace(slot->ticket, slot);
  pending_.push_back(slot);
  cv_.notify_one();
  return VDLSSG_OK;
}

int Dispatcher::poll(uint64_t ticket) {
  // 直接读状态而不是 WaitForSingleObject(...,0)：auto-reset 事件会被 0 超时等待消费，
  // 那样 poll 就会把 wait 的信号吃掉。设计要求 poll 不消费。
  std::lock_guard<std::mutex> guard(mutex_);
  auto slot = findLocked(ticket);
  if (!slot) return VDLSSG_E_INVALID_ARG;
  return slot->state == Slot::Done ? 1 : 0;
}

int Dispatcher::wait(uint64_t ticket, uint32_t timeout_ms) {
  std::shared_ptr<Slot> slot;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    slot = findLocked(ticket);
  }
  if (!slot) return VDLSSG_E_INVALID_ARG;
  // 滤镜线程单线程使用 bridge；result() 才会销毁事件，故此处 event 一定有效。
  const DWORD r = ::WaitForSingleObject(static_cast<HANDLE>(slot->event), timeout_ms);
  // wait 只回答"完成与否"（设计 §3.11）：ticket 自己的 status 由 result 给出。
  if (r == WAIT_OBJECT_0) return VDLSSG_OK;
  if (r == WAIT_TIMEOUT) return VDLSSG_E_TIMEOUT;
  return VDLSSG_E_ENGINE;
}

int Dispatcher::result(uint64_t ticket, TicketResult* out) {
  if (!out) return VDLSSG_E_INVALID_ARG;
  void* event = nullptr;
  int status = VDLSSG_E_INVALID_ARG;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    auto it = slots_.find(ticket);
    if (it == slots_.end()) return VDLSSG_E_INVALID_ARG;
    Slot& slot = *it->second;
    if (slot.state != Slot::Done) return VDLSSG_E_BUSY;  // 还在跑：先 wait
    *out = slot.result;
    status = slot.result.status;
    event = slot.event;
    slots_.erase(it);
  }
  ::CloseHandle(static_cast<HANDLE>(event));
  return status;
}

int Dispatcher::cancel(uint64_t ticket) {
  std::lock_guard<std::mutex> guard(mutex_);
  auto it = slots_.find(ticket);
  if (it == slots_.end()) return VDLSSG_E_INVALID_ARG;
  Slot& slot = *it->second;
  if (slot.state == Slot::Queued) {
    pending_.erase(std::remove(pending_.begin(), pending_.end(), it->second), pending_.end());
    slot.result = TicketResult{};
    slot.result.status = VDLSSG_E_CANCELLED;
    putError(slot.result.error, sizeof(slot.result.error), "cancelled before it started");
    slot.state = Slot::Done;
    ::SetEvent(static_cast<HANDLE>(slot.event));
    return VDLSSG_OK;
  }
  if (slot.state == Slot::Running) {
    slot.cancel_requested = true;  // 引擎调用不可中断：只让 result 报 E_CANCELLED
    return VDLSSG_OK;
  }
  return VDLSSG_OK;  // 已完成：幂等
}

int Dispatcher::drain(uint32_t timeout_ms) {
  std::unique_lock<std::mutex> lock(mutex_);
  draining_ = true;  // ① 新 submit 一律 E_BUSY

  // ② FIFO 里未开始的全部按 cancel 处理
  for (auto& slot : pending_) {
    slot->result = TicketResult{};
    slot->result.status = VDLSSG_E_CANCELLED;
    putError(slot->result.error, sizeof(slot->result.error), "reset while queued");
    slot->state = Slot::Done;
    ::SetEvent(static_cast<HANDLE>(slot->event));
  }
  pending_.clear();

  // ③ 等正在执行的那一次返回，上限由调用方给（设计 5 s）
  if (!running_) return VDLSSG_OK;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  // 用带谓词的版本：即使 notify 在进入等待之前发生也不会白等到超时
  if (!cv_.wait_until(lock, deadline, [this] { return running_ == nullptr; })) {
    return VDLSSG_E_TIMEOUT;
  }
  return VDLSSG_OK;
}

void Dispatcher::resume() {
  std::lock_guard<std::mutex> guard(mutex_);
  draining_ = false;
}

void Dispatcher::set_notify(Notify cb, void* ud) {
  std::lock_guard<std::mutex> guard(mutex_);
  notify_ = cb;
  notify_ud_ = ud;
}

bool Dispatcher::close() {
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (closed_) return abandoned_;
    closed_ = true;
    stop_ = true;
    draining_ = true;
    cv_.notify_all();
  }

  const bool finished =
      !thread_ || ::WaitForSingleObject(static_cast<HANDLE>(thread_), 5000) == WAIT_OBJECT_0;
  if (!finished) {
    // GPU 卡死时宁可泄漏一个线程与一份上下文，也不让 mpv 退出挂住（设计 §3.11）
    abandoned_ = true;
    if (debugBit(0x80)) FGLOG_I("vdlssg", "dispatch: abandoned");
    return true;
  }

  ::CloseHandle(static_cast<HANDLE>(thread_));
  thread_ = nullptr;
  for (auto& entry : slots_) ::CloseHandle(static_cast<HANDLE>(entry.second->event));
  slots_.clear();
  return false;
}

}  // namespace vdlssg
