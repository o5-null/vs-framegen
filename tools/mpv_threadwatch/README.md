# mpv_threadwatch

采样 mpv 进程里**每个线程**的 CPU 占用率、运行状态和上下文切换，画成泳道时间线图
（静态 PNG + 单文件交互 HTML）。用途：看 mpv 到底把 CPU 花在哪些线程、并行度多少、
哪段时间在等。

完整背景与实测结论见 `docs/mpv-thread-timeline-tool-2026-11-29.md`。

## 快速开始

```powershell
$env:PATH="C:\msys64\clang64\bin;C:\msys64\usr\bin;$env:PATH"   # 若 mpv 来自 build-msys
$py = "C:\software\Python312\python.exe"

# 采一个已在跑的进程
& $py watch.py --process mpv.exe -t 8

# 自己拉起 mpv 并采样（-- 之后是完整命令）
& $py watch.py -t 6 -i 10 --warmup 6 -o out/a.png --html out/a.html `
    -- mpv.exe video.mkv --vo=gpu-next --no-config
```

产物：`out/a.png`（静态）、`out/a.html`（可缩放平移、悬停读数）、`a.json`、`a.csv`。

## 参数

| 参数 | 说明 |
|---|---|
| `--pid N` / `--process mpv.exe` / `-- <命令>` | 监控对象三选一 |
| `-t` | 采样秒数（默认 8） |
| `-i` | 采样间隔 ms（默认 10） |
| `--warmup N` | 先等 N 秒再采样。**看播放负载必须加**，mpv 启动期有一次约 2.6 s 的固定开销 |
| `--state-period` | 状态/切换数快照周期 ms（默认 max(50, 5×间隔)） |
| `--merge-anon` / `--no-merge-anon` | 无名线程是否合并成一条泳道（默认合并） |
| `-o` `--json` `--csv` `--html` `--title` `--no-png` | 输出 |

## 文件

| 文件 | 作用 |
|---|---|
| `sampler.py` | 采样核心：CPU 时间 + 状态快照 + 泳道推导 + 无名线程合并 |
| `ntquery.py` | `NtQuerySystemInformation(SystemProcessInformation)` 封装，一次拿全系统线程状态 |
| `render.py` | matplotlib 静态泳道图 |
| `render_html.py` | 单文件交互 HTML |
| `watch.py` | CLI |
| `whois.py` | 排查用：按 CPU 排序列出线程与其所属模块（入口地址 → 模块+偏移） |
| `verify.py` | 校验：各线程 CPU 之和 vs `GetProcessTimes` 进程 CPU |
| `_selftest.py` | 自测：自旋 / ticker / 锁竞争线程 |
| `_waitcal.py` | 校准：不同等待场景下 Windows 报的等待原因 |
| `_whois3.py` | `NtQueryInformationThread` 取真实入口地址（`whois.py` 依赖它） |

## 无名线程怎么归属

入口地址这条路不通（所有 `std::thread` 的入口都在 `ucrtbase.dll+0x2CD00` 这个 CRT thunk 上）。
可行的是**开关对照法**：改一个参数，看哪组线程的线程数和 CPU 跟着变。

例（已实测）：`--vf=scale` 的线程数恒为 `52 + threads`，`threads=1/4/16` 分别对应
53/56/68 个线程、0.45/0.53/0.83 核 → 那批无名线程就是 libavfilter `scale` 的 libswscale
切片线程。详见 `docs/mpv-thread-timeline-tool-2026-11-29.md` 第 3 节。

## 已知限制

- 仅 Windows。
- 线程归属只到 DLL 类别：无名 `std::thread` 的入口几乎全在 `ucrtbase.dll` 的同一个 thunk，
  要定位到函数得看调用栈（WPA / ETW）。
- Windows 的 `KWAIT_REASON` 区分不了用户态的"等事件 / 等锁"，只做粗分。
