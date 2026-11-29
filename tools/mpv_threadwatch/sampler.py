"""
mpv 线程采样器：每线程 CPU 时间 / 运行状态 / 等待原因 / 上下文切换。

CPU 时间的原理与 mpv 自己一致（mpv-src/osdep/timer-win32.c:228）：
  OpenThread + QueryThreadCycleTime 拿线程累计 TSC 周期，除以校准的 ticks/ns。
相邻两次的周期差 / 实际间隔 = 该线程在这一格里的占用率（0..1）。
所有线程同一格占用率之和 = 那一刻的并行度（等效核数）。

状态与等待原因来自 NtQuerySystemInformation（见 ntquery.py）。那是一次全系统
查询，单次约 30 ms —— 放在主循环里会把采样周期撑歪（10 ms 变成 10/30 交替），
所以它跑在后台线程里，主循环只管读周期计数器。
"""

import ctypes
import ctypes.wintypes as wintypes
import threading
import time
from dataclasses import dataclass, field

import ntquery

k32 = ctypes.WinDLL("kernel32", use_last_error=True)

THREAD_QUERY_INFORMATION = 0x0040
THREAD_QUERY_LIMITED_INFORMATION = 0x0800

k32.OpenThread.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
k32.OpenThread.restype = wintypes.HANDLE
k32.CloseHandle.argtypes = [wintypes.HANDLE]
k32.QueryThreadCycleTime.argtypes = [wintypes.HANDLE, ctypes.POINTER(ctypes.c_ulonglong)]
k32.QueryThreadCycleTime.restype = wintypes.BOOL
k32.GetThreadDescription.argtypes = [wintypes.HANDLE, ctypes.POINTER(ctypes.c_wchar_p)]
k32.GetThreadDescription.restype = ctypes.c_long
k32.GetCurrentThreadId.restype = wintypes.DWORD

STATE_RUNNING, STATE_WAITING, STATE_OTHER, STATE_GONE = 0, 1, 2, 3
STATE_LABELS = ("RUNNING", "WAITING", "OTHER", "GONE")


def _now_ns():
    return time.perf_counter_ns()


def _thread_cycles(tid):
    h = k32.OpenThread(THREAD_QUERY_INFORMATION, False, tid)
    if not h:
        return None
    try:
        cycles = ctypes.c_ulonglong(0)
        if not k32.QueryThreadCycleTime(h, ctypes.byref(cycles)):
            return None
        return cycles.value
    finally:
        k32.CloseHandle(h)


def calibrate_tsc(sample_s=0.25):
    """同一线程上比较 TSC 周期增量与 QPC 时间，得到 ticks/ns。"""
    end = time.perf_counter() + sample_s
    c0 = _thread_cycles(k32.GetCurrentThreadId())
    t0 = _now_ns()
    while time.perf_counter() < end:
        pass
    t1 = _now_ns()
    c1 = _thread_cycles(k32.GetCurrentThreadId())
    if not c0 or not c1 or c1 <= c0 or t1 == t0:
        return 0.0
    return (c1 - c0) / (t1 - t0)


def thread_name(tid):
    """SetThreadDescription 设置的名字；mpv 每个线程都设了（osdep/threads-win32.h:161）。"""
    h = k32.OpenThread(THREAD_QUERY_LIMITED_INFORMATION, False, tid)
    if not h:
        return None
    try:
        p = ctypes.c_wchar_p()
        hr = k32.GetThreadDescription(h, ctypes.byref(p))
        if hr < 0 or not p.value:
            return None
        return p.value
    finally:
        k32.CloseHandle(h)


@dataclass
class ThreadTrack:
    tid: int
    name: str = ""
    util: list = field(default_factory=list)     # 0..1，-1 = 该格线程已退出
    state: list = field(default_factory=list)    # 索引见 STATE_LABELS
    wait: list = field(default_factory=list)     # 该格的等待原因名
    ctx: list = field(default_factory=list)      # 该格上下文切换次数（可为小数）
    busy_ms: list = field(default_factory=list)

    @property
    def total_busy_ms(self):
        return sum(self.busy_ms)

    @property
    def total_ctx(self):
        return sum(self.ctx)

    def wait_profile(self):
        d = {}
        for w, s in zip(self.wait, self.state):
            if s == STATE_GONE or not w:
                continue
            d[w] = d.get(w, 0) + 1
        n = sum(d.values()) or 1
        return {k: v / n for k, v in sorted(d.items(), key=lambda kv: -kv[1])}


class Sampler:
    def __init__(self, pid, interval_ms=10.0, state_period_ms=None):
        self.pid = pid
        self.interval_ms = interval_ms
        # 状态快照周期：一次全系统查询约 30 ms，别设得比它小
        self.state_period_ms = state_period_ms or max(50.0, interval_ms * 5)
        self.ticks_per_ns = 0.0
        self.tracks = {}
        self.order = []
        self.prev_cycles = {}
        self.prev_ctx = {}
        self.samples = 0
        self.dt_ms = []          # 每格的实际间隔，画图的时间轴用它
        self._prev_t = None
        self.t_start_ns = None   # 采样区间的起点（perf_counter_ns），打点按它对齐
        # 后台快照线程共享的状态
        self._snap = None          # 最新的 {tid: {...}}
        self._snap_seq = 0
        self._snap_used = 0
        self._stop = threading.Event()
        self._thr = None

    # ---- 启动 ----

    def prepare(self):
        self.ticks_per_ns = calibrate_tsc()
        if self.ticks_per_ns <= 0:
            raise RuntimeError("TSC 校准失败")
        # 采样窗口的起点（perf_counter_ns，即 QPC）。插件打点按这个零点换算横坐标。
        self.t_start_ns = _now_ns()
        # 第一格从窗口起点算起，否则 pre-prepare 到第一格之间的时间就不在图上了
        self._prev_t = self.t_start_ns
        self._take_snapshot()
        self._thr = threading.Thread(target=self._state_loop, daemon=True)
        self._thr.start()
        return self

    def _take_snapshot(self):
        try:
            states = ntquery.snapshot_threads(self.pid)
        except Exception:
            return
        if not states:
            return
        for tid in states:
            if tid not in self.tracks:
                self.tracks[tid] = ThreadTrack(tid=tid, name=thread_name(tid) or "")
                self.order.append(tid)
                self.prev_ctx[tid] = states[tid]["ctx"]
        self._snap = states
        self._snap_seq += 1

    def _state_loop(self):
        while not self._stop.is_set():
            t0 = _now_ns()
            self._take_snapshot()
            spend = (_now_ns() - t0) / 1e6
            self._stop.wait(max(0.0, (self.state_period_ms - spend) / 1000.0))

    def close(self):
        self._stop.set()
        if self._thr:
            self._thr.join(timeout=1.0)

    # ---- 一格 ----

    def step(self):
        now = _now_ns()
        if self._prev_t is None:
            self._prev_t = now
            return 0.0
        dt_ns = now - self._prev_t
        self._prev_t = now
        dt_ms = dt_ns / 1e6 if dt_ns > 0 else self.interval_ms
        self.dt_ms.append(dt_ms)

        # 快照有更新就消化它（每格最多一次）
        new_snap = self._snap is not None and self._snap_seq != self._snap_used
        snap = self._snap if new_snap else None
        if new_snap:
            self._snap_used = self._snap_seq

        idx = self.samples
        last_state_idx = idx - 1 if idx else 0

        for tid in self.order:
            tr = self.tracks[tid]
            c = _thread_cycles(tid)
            if c is None:
                tr.util.append(-1.0)
                tr.busy_ms.append(0.0)
                tr.state.append(STATE_GONE)
                tr.wait.append("")
                tr.ctx.append(0.0)
                continue

            prev = self.prev_cycles.get(tid)
            self.prev_cycles[tid] = c
            busy_ns = 0.0 if prev is None or c < prev else (c - prev) / self.ticks_per_ns
            tr.util.append(min(busy_ns / dt_ns, 1.0) if dt_ns > 0 else 0.0)
            tr.busy_ms.append(busy_ns / 1e6)

            if snap is None:
                # 这一格没赶上新快照：沿用上一格的状态，切换数记 0
                tr.state.append(tr.state[-1] if tr.state else STATE_OTHER)
                tr.wait.append(tr.wait[-1] if tr.wait else "")
                tr.ctx.append(0.0)
                continue

            s = snap.get(tid)
            if s is None:
                tr.state.append(STATE_OTHER)
                tr.wait.append("")
                tr.ctx.append(0.0)
                continue

            st = s["state"]
            tr.state.append(STATE_RUNNING if st == 2 else
                            STATE_WAITING if st == 5 else STATE_OTHER)
            tr.wait.append("-" if st == 2 else (s["wait_name"] or ""))
            # 切换数的增量覆盖自上次快照以来的所有格，均摊回每格
            pc = self.prev_ctx.get(tid, s["ctx"])
            self.prev_ctx[tid] = s["ctx"]
            delta = max(0, s["ctx"] - pc)
            back = idx - last_state_idx          # 需要回填的格数
            per = delta / back if back else 0.0
            for k in range(last_state_idx, idx):
                if k < len(tr.ctx):
                    tr.ctx[k] += per
            tr.ctx.append(per)

        self.samples += 1
        return dt_ms

    def run(self, seconds, on_tick=None):
        deadline = _now_ns() + int(seconds * 1e9)
        while _now_ns() < deadline:
            start = _now_ns()
            self.step()
            if on_tick:
                on_tick(self.samples, self.dt_ms)
            spend = (_now_ns() - start) / 1e6
            sleep_ms = self.interval_ms - spend
            if sleep_ms > 0:
                time.sleep(sleep_ms / 1000.0)
        return self

    # ---- 汇总 ----

    def lanes(self, include_idle=False):
        n = self.samples
        out = []
        for tid in self.order:
            tr = self.tracks[tid]
            if not tr.util:
                continue
            if not include_idle and tr.total_busy_ms <= 0:
                continue

            def pad(v, fill):
                return (list(v) + [fill] * (n - len(v)))[:n]

            util = pad(tr.util, -1.0)
            snap_state = pad(tr.state, STATE_GONE)
            # 状态快照周期几十毫秒，期间可能已经发生多次切换；CPU 占用率是每格精确的。
            # 所以"跑没跑"以占用率为准，快照只用来区分"在等"还是"可运行但没被调度"。
            derived = []
            for u, s in zip(util, snap_state):
                if s == STATE_GONE:
                    derived.append("GONE")
                elif u >= 0.5:
                    derived.append("RUNNING")       # 半格以上有 CPU：实质在跑
                elif u > 0:
                    derived.append("ACTIVE")        # 有 CPU 但很碎（每格只跑几百微秒）
                elif s in (STATE_RUNNING, STATE_OTHER):
                    derived.append("READY")         # 可运行却没拿到 CPU
                else:
                    derived.append("WAITING")

            out.append({
                "tid": tid,
                "name": tr.name or f"tid {tid}",
                "total_busy_ms": tr.total_busy_ms,
                "total_ctx": tr.total_ctx,
                "util": util,
                "state": derived,
                "wait": pad(tr.wait, ""),
                "ctx": pad(tr.ctx, 0.0),
                "wait_profile": tr.wait_profile(),
            })
        out.sort(key=lambda d: -d["total_busy_ms"])
        return out

    def summary(self):
        n = self.samples
        wall_ms = sum(self.dt_ms)
        lanes = self.lanes()
        total = sum(l["total_busy_ms"] for l in lanes)
        mean_dt = wall_ms / n if n else self.interval_ms
        return {
            "pid": self.pid,
            "samples": n,
            "interval_ms": mean_dt,
            "dt": [round(x, 3) for x in self.dt_ms],
            "wall_ms": wall_ms,
            "ticks_per_ns": self.ticks_per_ns,
            "cores": total / wall_ms if wall_ms else 0.0,
            "lanes": lanes,
        }


def merge_anonymous(lanes, wall_ms, name_prefix="tid "):
    """把没名字（SetThreadDescription 没设）的线程合并成一条泳道。

    mpv 里几十个线程没有名字（ffmpeg 的 slice/frame 线程、GLib、NVIDIA 驱动
    起的线程都算），逐个画满屏反而看不清主线。合并泳道的柱子画该组**合计**
    占用率（可以超过 1，画图时按峰值归一化），标签里写明线程数与合计 CPU。
    """
    keep, anon = [], []
    for l in lanes:
        if l["name"].startswith(name_prefix):
            anon.append(l)
        else:
            keep.append(l)
    if len(anon) < 3:
        return lanes

    n = len(anon)
    ncell = max(len(l["util"]) for l in anon)
    util, state = [], []
    busy = ctx = peak = 0.0
    for i in range(ncell):
        s = 0.0
        alive = False
        for l in anon:
            u = l["util"][i] if i < len(l["util"]) else -1.0
            if u >= 0:
                alive = True
                if u > 0:
                    s += u
        util.append(s if alive else -1.0)
        peak = max(peak, s)
        if not alive:
            state.append("GONE")
        elif s >= 0.5:
            state.append("RUNNING")
        elif s > 0:
            state.append("ACTIVE")
        else:
            state.append("WAITING")
    for l in anon:
        busy += l["total_busy_ms"]
        ctx += l["total_ctx"]

    keep.append({
        "tid": -1,
        "name": f"未命名线程 ×{n}",
        "total_busy_ms": busy,
        "total_ctx": ctx,
        "util": util,
        "state": state,
        "wait": [""] * ncell,
        "ctx": [0.0] * ncell,
        "wait_profile": {},
        "anon_count": n,
        "anon_peak_cores": peak,
    })
    keep.sort(key=lambda d: -d["total_busy_ms"])
    return keep
