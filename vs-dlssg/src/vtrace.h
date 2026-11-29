// vtrace.h - 把插件内部的耗时打点实时送到命名管道，供 tools/mpv_threadwatch 叠加到线程时间线上。
//
// 为什么是管道而不是日志文件：日志只能得到"读完那一刻"的时间，分不出一个 span 的起止，也没法和
// 采样器（每 10 ms 一格）对齐。管道里的每行自带 QPC 时间戳，而 QPC 是系统级、自开机起算的计数器，
// 与本机 watch.py 用的 time.perf_counter_ns() 同一刻度，不需要任何对齐或偏移。
//
// 用法：
//   VDLSSG_TRACE=1                        -> \\.\pipe\mpv_threadwatch
//   VDLSSG_TRACE=\\.\pipe\别的名字         -> 指定管道
//   VDLSSG_TRACE=mywatch                  -> \\.\pipe\mywatch
// 未设置则整个模块是空操作（enabled() 为假，连时间戳都不取）。
//
// 每行是一个 JSON 对象（JSONL），时间是 QPC 周期数（除 meta 里的 qpc_freq 得秒）：
//   {"t":<QPC ticks>,"tid":<线程号>,"cat":"vfg","name":"generate","d":<QPC ticks>,"args":{...}}
//   {"ph":"M","qpc_freq":<频率>,"pid":<pid>}
// 第一行是 meta，读端拿 qpc_freq 把 ticks 换成 ns，并把自己的时钟与之对齐。
//
// 写失败（读端退出）就彻底关闭，不会反复重连；读端卡住时 WriteFile 会阻塞调用线程，
// 这是刻意的取舍——调试期间读端就是 watch.py，它不会卡住。

#ifndef VTRACE_H
#define VTRACE_H

#include <Windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

namespace vtrace {

inline std::mutex& lock() {
  static std::mutex m;
  return m;
}

// INVALID_HANDLE_VALUE 表示"没在跟踪"，NULL 表示"还没试过"
inline HANDLE& handle() {
  static HANDLE h = nullptr;
  return h;
}

inline bool& resolved() {
  static bool r = false;
  return r;
}

inline unsigned long long qpcFreq() {
  static unsigned long long f = [] {
    LARGE_INTEGER v{};
    QueryPerformanceFrequency(&v);
    return static_cast<unsigned long long>(v.QuadPart ? v.QuadPart : 1);
  }();
  return f;
}

inline unsigned long long nowQpc() {
  LARGE_INTEGER v{};
  QueryPerformanceCounter(&v);
  return static_cast<unsigned long long>(v.QuadPart);
}

inline bool enabled() {
  if (!resolved()) {
    resolved() = true;
    const char* env = std::getenv("VDLSSG_TRACE");
    if (!env || !*env || env[0] == '0') {
      handle() = INVALID_HANDLE_VALUE;
      return false;
    }
    std::string name;
    if (std::strcmp(env, "1") == 0)
      name = "\\\\.\\pipe\\mpv_threadwatch";
    else if (env[0] == '\\')
      name = env;  // 已经是完整路径
    else
      name = std::string("\\\\.\\pipe\\") + env;

    // 读端可能比本 DLL 晚几毫秒起来，重试一小会儿
    for (int i = 0; i < 20; ++i) {
      HANDLE h = CreateFileA(name.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
      if (h != INVALID_HANDLE_VALUE) {
        handle() = h;
        char meta[160];
        const int n = std::snprintf(meta, sizeof(meta),
                                    "{\"ph\":\"M\",\"qpc_freq\":%llu,\"pid\":%lu}\n", qpcFreq(),
                                    static_cast<unsigned long>(GetCurrentProcessId()));
        DWORD wrote = 0;
        WriteFile(h, meta, static_cast<DWORD>(n), &wrote, nullptr);
        return true;
      }
      Sleep(10);
    }
    handle() = INVALID_HANDLE_VALUE;
    return false;
  }
  return handle() != INVALID_HANDLE_VALUE;
}

// 整行写出，避免多线程的字节交错
inline void writeLine(const std::string& line) {
  std::lock_guard<std::mutex> guard(lock());
  if (handle() == nullptr || handle() == INVALID_HANDLE_VALUE) return;
  DWORD wrote = 0;
  const DWORD len = static_cast<DWORD>(line.size());
  if (!WriteFile(handle(), line.data(), len, &wrote, nullptr) || wrote != len) {
    CloseHandle(handle());
    handle() = INVALID_HANDLE_VALUE;  // 读端没了：这一帧之后的 event 全部丢弃
  }
}

inline void emit(const char* cat, const char* name, unsigned long long t0, unsigned long long t1,
                 const std::string& args) {
  char head[256];
  const int n = std::snprintf(head, sizeof(head),
                              "{\"t\":%llu,\"tid\":%lu,\"cat\":\"%s\",\"name\":\"%s\"",
                              t0, static_cast<unsigned long>(GetCurrentThreadId()), cat, name);
  std::string line(head, static_cast<size_t>(n));
  if (t1 >= t0) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), ",\"d\":%llu", t1 - t0);
    line += buf;
  }
  if (!args.empty()) {
    line += ",\"args\":";
    line += args;
  }
  line += "}\n";
  writeLine(line);
}

// RAII span：构造时取时间戳，析构时一行写出。不做 begin/end 配对，读端无需维护状态机。
class Span {
 public:
  Span(const char* cat, const char* name, std::string args = std::string())
      : cat_(cat), name_(name), args_(std::move(args)), live_(enabled()) {
    if (live_) t0_ = nowQpc();
  }
  ~Span() {
    if (live_) emit(cat_, name_, t0_, nowQpc(), args_);
  }
  Span(const Span&) = delete;
  Span& operator=(const Span&) = delete;

  unsigned long long t0() const { return t0_; }
  bool live() const { return live_; }

 private:
  const char* cat_;
  const char* name_;
  std::string args_;
  unsigned long long t0_ = 0;
  bool live_ = false;
};

// 一个瞬时事件（没有时长），常用于把一帧的各阶段耗时记成一条
inline void instant(const char* cat, const char* name, const std::string& args) {
  if (!enabled()) return;
  const unsigned long long t = nowQpc();
  char head[256];
  const int n = std::snprintf(head, sizeof(head), "{\"t\":%llu,\"tid\":%lu,\"cat\":\"%s\",\"name\":\"%s\"",
                              t, static_cast<unsigned long>(GetCurrentThreadId()), cat, name);
  std::string line(head, static_cast<size_t>(n));
  if (!args.empty()) {
    line += ",\"args\":";
    line += args;
  }
  line += "}\n";
  writeLine(line);
}

}  // namespace vtrace

#endif  // VTRACE_H
