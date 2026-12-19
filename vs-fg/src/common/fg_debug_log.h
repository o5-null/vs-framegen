/*
 * fg_debug_log.h - 引擎调试日志的出口选择
 *
 * 默认仍写 stderr（控制台能看到）。调试时设置 VDLSSG_LOG_FILE=<path>
 * 可改写到文件：渲染线程只写 CRT 的 1 MiB 缓冲，不会在管道/控制台上
 * 逐行同步阻塞；缓冲满或进程退出时才真正落盘。
 *
 * 只用于高频/诊断行；错误路径继续直接写 stderr，避免错误被藏进文件。
 */

#ifndef FG_DEBUG_LOG_H
#define FG_DEBUG_LOG_H

#include <cstdio>
#include <cstdlib>

namespace fglog {

inline FILE *debug_stream()
{
    // 进程内只解析一次；magic static 保证多线程首次调用安全。
    static FILE *stream = []() -> FILE * {
        const char *path = std::getenv("VDLSSG_LOG_FILE");
        if (!path || !*path)
            return stderr;

        FILE *f = std::fopen(path, "ab");
        if (!f)
            return stderr;

        // 1 MiB 全缓冲：单行写入只 memcpy 进用户态缓冲。
        std::setvbuf(f, nullptr, _IOFBF, 1u << 20);
        return f;
    }();
    return stream;
}

} // namespace fglog

#endif // FG_DEBUG_LOG_H
