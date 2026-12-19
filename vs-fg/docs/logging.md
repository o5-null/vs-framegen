# Logging: how to write a line in vs-fg

The contract lives in `docs\logging.md` (the full "Logging (global)" spec; the root `AGENT.md` keeps only a summary). This file only
maps that contract onto the plugin code: what to call, which sink, and what is still legacy.

If this file and `docs\logging.md` ever disagree, `docs\logging.md` wins.

## 1. Line shape

```
[<tag>] <subject>: <key>=<value> <key>=<value>
[<tag>] error: <subject>: <stage> hr=0x887a0005
[<tag>] warn: <subject>: fallback=<what> reason=<why>
```

- ASCII English only, no Chinese, no emoji, no colour, one trailing newline.
- `tag` is one of the registered tags: `vdlssg`, `vdlssg sr`, `vvfg`, `vfsr4`, `vanr`, `vanrvk`,
  `vflyhigh`, `vsgpu`. A new component adds its tag to `AGENT.md` first.
- Severity is a keyword right after the tag: `error:` or `warn:`. Absence of a keyword means
  "not a failure" (info/debug).
- Units are fixed: time `ms` with 2 decimals, memory `MiB`, resolution `1920x1080`, counts plain
  integers. Status codes: `hr=0x%08lx`, `ngx=0x%08x`, `win32=%lu`.
- A failure line always carries the stage name and the code; `failed` alone is not a line.

## 2. Levels and sinks

| Level | Emitted when | Sink |
|---|---|---|
| `error:` | the operation failed and the caller cannot continue | stderr, always, never rate-limited, never a file sink |
| `warn:` | degraded but continuing: fallback taken, feature disabled | stderr |
| info | lifecycle transitions only: create/close, adapter chosen, config applied | stderr |
| debug | per-frame or high-frequency diagnostics | `fglog::debug_stream()` (stderr or `VDLSSG_LOG_FILE`) |

## 3. Switches

| Variable / option | Effect |
|---|---|
| `VDLSSG_LOG=error\|warn\|info\|debug` | process-wide threshold, default `info` |
| `VDLSSG_LOG_FILE=<path>` | debug lines go to a 1 MiB buffered file instead of stderr |
| `Config::log` / session `log` option | same as threshold `debug` (`fglog::setVerbose(true)`) |
| `VDLSSG_TRACE` | `vtrace.h` span timing to `\\.\pipe\mpv_threadwatch`; a trace, not a log |

Debug lines still need their own gate registered in `AGENT.md` (`VDLSSG_TIMING`, `VFG_DIAG`, …)
and must aggregate: a summary every N frames, not every frame.

## 4. API

```cpp
#include "fg_log.h"

FGLOG_E("vdlssg", "create feature: engine=dlssg ngx=0x%08x", code);
FGLOG_W("vvfg", "resident span: have=%.1fMiB want=%.1fMiB action=patch", have, want);
FGLOG_I("vdlssg sr", "adapter: index=%d name=%s luid=%08x", index, name, luid);
FGLOG_D("vanr", "pair: index=%lld cut=%.4f dup=%d", pairIndex, cut, dup ? 1 : 0);

// Pre-built text, e.g. the same message returned through `std::string& error`:
fglog::writeString(fglog::Level::Error, "vdlssg", text.c_str());
```

Do not write `fprintf(stderr, ...)`, `printf`, `OutputDebugString` or `std::cerr`.

## 5. Errors: one wording per failure

`bool` + `std::string& error` interfaces and the `TicketResult::error` field carry the same text as
the matching `FGLOG_E` line. Build the wording once:

```cpp
char msg[240];
std::snprintf(msg, sizeof(msg), "import prev frame: stage=import cuda=0x%08x", code);
FGLOG_E("vdlssg", "%s", msg);
error = msg;
```

The line is printed at the origin (the layer that detects the failure); callers propagate the
message and do not re-print it.

## 6. Migration status

`fg_log.h` is usable now. Legacy helpers are converted as their files are touched:

| Legacy helper | Location | Replacement |
|---|---|---|
| `describe(stage, result)` | `ngx_session.cpp` (used by every ngx TU) | keep the signature, print through `FGLOG_E("vdlssg", ...)` |
| `logLine(fmt, ...)` | `anr_session.cpp` | `FGLOG_*("vanr", ...)` |
| `hr(stage, HRESULT)` | `d3d12_internal.h` | keep as a text builder for `error`, print through `FGLOG_E("vdlssg", ...)` |
| `cudaError(...)` | `dlssg_gpu.cpp`, `vfg_gpu.cpp` | `FGLOG_E` / `FGLOG_W` by recoverability |
| `hrText(what, hr)` | `vfg_bridge_gpu.cpp` | same, tag `vvfg` |
| `ngxLogCallback` | `ngx_session.h` | unchanged NGX callback; forward as `FGLOG_D("vdlssg", ...)` |

Status (2026-12-12): `fg_log.h` is the single entry. The legacy ad-hoc tags `[dlssg]` / `[fg]` /
`[free]` are gone, `anr_session.cpp`'s `logLine()` and the frame-timing lines in `fg_filter.cpp`
go through it, and the last 157 `fprintf(stderr, ...)` sites were migrated in one pass
(19 `FGLOG_E`, 136 `FGLOG_I`, 1 `FGLOG_D`, all mapped to the registered tags). `git grep
"fprintf(stderr"` in `vs-fg/src` returns nothing today — a new hit is a regression, not a task.
Keep the level semantics: real failures stay `error:`, recoverable probe failures become `warn:`,
lifecycle becomes info.

Audit before committing a line:

```bash
git grep -n -E "fprintf\(stderr" -- vs-fg/src        # each hit must be error/warn or a gated one-shot
git grep -n -P "(fprintf|snprintf|vsnprintf|printf)\(.*[^\x00-\x7F]" -- "vs-fg/src/*.cpp" "vs-fg/src/*.h"
```

The second command must print nothing: log text is ASCII.