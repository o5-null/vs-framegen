// fg_log.h - the plugin's single log entry point
//
// AGENT.md 的 "Logging (global)" 节是唯一的格式规范；本文件只是它的 C++ 实现，不另立规则：
//   [<tag>] <subject>: <key>=<value> <key>=<value>
// 失败行带 error:/warn: 关键字，info/debug 不带；英文 ASCII；错误永远落 stderr。
//
// 以前每个模块自带一套写法：ngx 的 describe()、anr 的 logLine()、d3d12 的 hr()、
// dlssg/vfg 的 cudaError()、bridge 的 hrText()，各自决定去哪、带什么前缀。这一层只统一
// "出口、等级、sink"，文案格式由调用方按 AGENT.md 写。
//
// 开关：
//   VDLSSG_LOG=error|warn|info|debug    进程级阈值，默认 info（debug 默认关闭）
//   VDLSSG_LOG_FILE=<path>              debug 行改写到文件（fglog::debug_stream，1 MiB 全缓冲）
//   Config::log / 会话的 log 开关        等价于阈值 debug（fglog::setVerbose）
//
// 约定：
//   - error 永远落 stderr，不受阈值与 sink 影响，也不做任何限流（AGENT.md: never rate-limited）。
//   - debug 只走 debug_stream()：逐帧诊断必须先在 AGENT.md 注册 gate，再自行聚合，
//     不要每帧一行。
//   - 行内加锁、不分配堆、不抛异常，可从任意线程调用。
#ifndef FG_LOG_H
#define FG_LOG_H
#include "common/fg_debug_log.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace fglog {

enum class Level : int { Error = 0, Warn = 1, Info = 2, Debug = 3 };

// Registered tags are listed in AGENT.md; pass them verbatim, e.g. "vdlssg", "vdlssg sr",
// "vvfg", "vfsr4", "vanr", "vanrvk", "vsgpu".
inline std::atomic<int>& levelRef()
{
    static std::atomic<int> level{[]() {
        const char *env = std::getenv("VDLSSG_LOG");
        if (!env || !*env)
            return int(Level::Info);
        if (std::strcmp(env, "error") == 0) return int(Level::Error);
        if (std::strcmp(env, "warn") == 0) return int(Level::Warn);
        if (std::strcmp(env, "debug") == 0) return int(Level::Debug);
        return int(Level::Info);
    }()};
    return level;
}

inline int level() { return levelRef().load(std::memory_order_relaxed); }
inline void setLevel(Level l) { levelRef().store(int(l), std::memory_order_relaxed); }

// Config::log 打开时提到 debug，关闭时回到环境变量决定的默认。
inline void setVerbose(bool on)
{
    if (on) {
        setLevel(Level::Debug);
        return;
    }
    const char *env = std::getenv("VDLSSG_LOG");
    setLevel(!env || std::strcmp(env, "error") == 0   ? Level::Error
             : std::strcmp(env, "warn") == 0          ? Level::Warn
             : std::strcmp(env, "debug") == 0         ? Level::Debug
                                                      : Level::Info);
}

inline bool enabled(Level l) { return int(l) <= level(); }

inline std::mutex& writeMutex()
{
    static std::mutex m;
    return m;
}

// One line, already formatted. `text` follows AGENT.md: "<subject>: key=value ...".
inline void writeLine(Level l, const char *tag, const char *text)
{
    if (l != Level::Error && !enabled(l))
        return;
    // error: stderr only (never a file sink). debug: the buffered file sink when configured.
    // warn/info: stderr, which is the default sink.
    FILE *sink = (l == Level::Debug) ? debug_stream() : stderr;
    std::lock_guard<std::mutex> guard(writeMutex());
    if (l == Level::Error)
        std::fprintf(sink, "[%s] error: %s\n", tag, text);
    else if (l == Level::Warn)
        std::fprintf(sink, "[%s] warn: %s\n", tag, text);
    else
        std::fprintf(sink, "[%s] %s\n", tag, text);
    std::fflush(sink);
}

// printf-style entry. Lines longer than 1024 bytes are truncated; keep them shorter.
inline void writef(Level l, const char *tag, const char *fmt, ...)
{
    if (l != Level::Error && !enabled(l))
        return;
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    writeLine(l, tag, line);
}

// Pre-built text (e.g. the message handed back through `std::string& error`) goes here.
inline void writeString(Level l, const char *tag, const char *text)
{
    writeLine(l, tag, text);
}

} // namespace fglog

// Short macros keep the tag visible at the call site so `git grep '\[vdlssg\]'` style audits work.
#define FGLOG_E(tag, ...) fglog::writef(fglog::Level::Error, tag, __VA_ARGS__)
#define FGLOG_W(tag, ...) fglog::writef(fglog::Level::Warn, tag, __VA_ARGS__)
#define FGLOG_I(tag, ...) fglog::writef(fglog::Level::Info, tag, __VA_ARGS__)
#define FGLOG_D(tag, ...) fglog::writef(fglog::Level::Debug, tag, __VA_ARGS__)

#endif // FG_LOG_H