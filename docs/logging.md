# Logging (global)

> 从根 `AGENT.md` 拆出的完整日志规范（`## Logging (global)`）。根文件只留摘要与必须跨项目记住的硬约束；
> 改动日志前读本文件。代码映射（`FGLOG_*`、sink）见 `vs-fg\docs\logging.md`；两者冲突时以本文件为准。
> 已冻结的 `playkit: ` 行契约见 `docs\playkit-packaging-2026-11-28.md` 与
> `docs\playkit-rewrite-design-2026-11-28.md` 5.7 / 8.3（测试 `test\suite\lib\playkit.py` 解析它们）。

A log line exists to answer one question a reader actually has. If a line cannot change a
decision, a diagnosis or a measurement, do not emit it. Scope: every log line this workspace
emits: the C++ plugins (`vs-fg\src`, `vsaji\src`), the playkit filter
(`mpv-src\video\filter`), k7sfunc Python, and all bench / test / tool scripts.

No global logging spec existed before this section. The earlier rules were local: the playkit
log contract in `docs\playkit-packaging-2026-11-28.md` (the log-contract section, asserted by the
packaging smoke test) and
`docs\playkit-rewrite-design-2026-11-28.md` sections 5.7 / 8.3. Those lines are parsed by
`test\suite\lib\playkit.py` and stay frozen (see "Frozen lines"); this section governs everything
else and wins wherever the two do not conflict.

**Language**: log output is English by default, ASCII only: no Chinese, no emoji, no ANSI color,
no decorative punctuation. Comments stay free-form. Text whose reader is the end user in the UI
(OSD, menus, notifications, dialogs, the `vs.Error` message shown to the user) is not log output
and follows the terminology section above. Existing non-English log lines are legacy debt:
convert a line when you touch it, never copy its style.

**Line shape**: one event per line: `[<tag>] <subject>: <key>=<value> <key>=<value>`

- Tag = the component the reader would blame. Registered tags: `[vdlssg]` (DLSS-G plugin and
  shared bridge), `[vdlssg sr]` (SR session), `[vxessfg]` (XeSS-FG), `[vvfg]` (VFG), `[vfsr4]` (FSR4), `[vanr]` /
  `[vanrvk]` (ANR D3D12 / Vulkan), `[vsgpu]` (VS GPU helper), `[vsaji]`,
  `[aji-profile/plugin]`, `[aji-profile/trt]`, `[k7sfunc]`, `[vpy]`, `[playkit]`, `[vpy-debug]`,
  `[spike]` (throwaway tools, never in a shipped DLL). New component = one new tag, added here.
  Do not add lines under the ambiguous legacy tags `[dlssg]`, `[fg]`, `[free]`.
- Severity is a keyword right after the tag: `error:` or `warn:`. Info and debug lines carry no
  keyword: absence of a keyword means "not a failure". Legacy `warning:` becomes `warn:` when the
  line is touched.
- Keys are lowercase, `=` has no spaces, pairs are single-spaced, one trailing newline.
- Units are fixed: time in `ms` with 2 decimals (whole milliseconds only for coarse totals of
  100 ms or more, such as a load time), memory in `MiB`, resolution as `WxH` (`1920x1080`,
  machine form, lowercase `x`), frame indices and counts as plain integers.
- Status codes use one key each: `hr=0x%08lx` (HRESULT), `ngx=0x%08x` (NGX status),
  `win32=%lu` (GetLastError). Every failure line carries the stage name and the code; `"failed"`
  alone is not a log line.
- Handles/pointers only when they tell two live objects apart (`handle=%p`); otherwise omit.
- Print a path only when the path is what failed, and print the path alone, not a command line.
- Lines that predate this section keep their old shape until someone touches them: convert then,
  do not copy.

**Levels**

| Level | Emitted when | Extra rule |
| --- | --- | --- |
| `error:` | the operation failed and the caller cannot continue as intended | stage + code + object identity; always stderr, never a file sink; never rate-limited |
| `warn:` | degraded but continuing: fallback taken, feature disabled, retry | name what was disabled and why; may collapse to one line per session |
| info (no keyword) | lifecycle transitions only: create/close, adapter or backend chosen, config applied, feature on/off | once per transition, never per frame |
| debug (no keyword) | per-frame or high-frequency diagnostics | behind an env gate, aggregated, file sink |

**Frequency**

- No ungated per-frame logging. Per-frame lines require an env gate (`VDLSSG_TIMING`,
  `VFG_TIMING`, `PLAYKIT_DEBUG`, `VSGPU_DEBUG`, `VFSR4_DEBUG`, `VFG_DIAG`, `AJI_PROFILE`, or
  another `VDLSSG_*` / `VFG_*` / `VSGPU_*` / `PLAYKIT_*` / `AJI_*` gate already in the tree) and,
  with the gate on, still aggregate: a summary every N frames, not every frame. Register a new
  gate here when you add one.
- Budget shape to copy: `k7sfunc\src\k7sfunc\_vpy_debug.py` (burst of 90 frames, then every 30,
  plus a summary every 240).
- Log a state change once, where it happens. No enter/leave pairs.
- Log at the origin: the layer that detects the failure prints it; callers propagate the message or
  code and do not re-print the same failure.
- One startup summary beats N per-item lines.

**Sinks**

- Every plugin log line inside `vs-fg\src` goes through `fg_log.h` (`FGLOG_E` / `FGLOG_W` / `FGLOG_I` / `FGLOG_D`); it applies this section, it does not add rules (`vs-fg\docs\logging.md` maps it).
- stderr is the default sink and the only sink for `error:`.
- High-frequency diagnostics go through `fglog::debug_stream()`; `VDLSSG_LOG_FILE=<path>` redirects
  them to a 1 MiB buffered file so the render thread does not block on a pipe
  (`vs-fg\src\fg_debug_log.h`).
- Span/stage timing for thread timelines goes to `vtrace` (`VDLSSG_TRACE`, JSONL over the named
  pipe `\\.\pipe\mpv_threadwatch`, `vs-fg\src\vtrace.h`). That is a trace, not a log: do not
  duplicate a span as a log line.
- The playkit filter logs through mpv (`mp_err` / `mp_warn` / `mp_info` / `mp_verbose` with the
  `playkit: ` prefix), not stderr; its level is mpv's `--msg-level`. Do not move those lines.
- User-visible text (OSD, menus, notifications) is not a log; it follows the terminology section
  above.

**Frozen lines**

The `playkit: ` lines are a test contract: `test\suite\lib\playkit.py` matches them
(`SKIP_MARKERS`, `_LUMA_RE`, `_CHROMA_RE`, `_CS_RE`, `_COLOURS_RE`, `_PAIR_RE`, `_NEWSTREAM_RE`,
`_HASH_RE`). Do not reformat, re-tag or translate them; new lines from that filter keep the
`playkit: ` prefix. The contract is written down in `docs\playkit-packaging-2026-11-28.md` and
`docs\playkit-rewrite-design-2026-11-28.md` sections 5.7 / 8.3.

**Vocabulary file (required)**

Project-wide wording needs one file, not per-file habits: create `docs\glossary.md` as the single
word list for the whole workspace (it does not exist yet). Per term it holds: the one allowed
form, the forms to reject, and where the term appears (log tag, log key, display name, menu label,
documentation). Rules:

- Log tags and log keys are drawn from that file; a new tag or key is added there first, then used.
- Display names stay governed by the terminology section above; the glossary records them so both
  sides read one table.
- Until the file exists, the terminology section above is the authority and the registered tags in
  this section are the word list for logs.

**Before committing a line**: which question does it answer; right tag and level; one ASCII English
line in `key=value` form with units; failure lines carry stage and code; gated and aggregated if
frequent; printed at the origin only.

```bash
git grep -n -E "\[(dlssg|fg|free)\]" -- vs-fg/src     # legacy ad-hoc tags (7 lines): do not add new ones
git grep -n -E "fprintf\(stderr" -- vs-fg/src        # audit: each hit must be error/warn or a gated one-shot
git grep -n -P "(fprintf|snprintf|vsnprintf|printf)\(.*[^\x00-\x7F]" -- "vs-fg/src/*.cpp" "vs-fg/src/*.h" "vsaji/src/*.cpp" "vsaji/src/*.h"   # expect 0
git grep -n -P "(print\(|mp\.msg\.[a-z]+\().*[^\x00-\x7F]" -- "*.py" "*.lua"   # legacy non-English log lines: convert on touch
```
