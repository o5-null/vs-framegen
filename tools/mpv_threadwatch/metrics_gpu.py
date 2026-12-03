"""
GPU / 显存 / PCIe 采样：`nvidia-smi dmon` 的逐秒输出。

这些值作为**普通泳道**（group="metric"）送进时间线，可与其它泳道一起拖动排序，
不做固定指标带。dmon 的列随驱动版本略有差异，所以按表头动态取列，取不到就跳过：

    # gpu sm  mem enc dec jpg ofa fb  bar1 ccpm rxpci txpci
      sm 调的是 SM 利用率%、mem 是显存带宽利用率%、fb 是帧缓冲占用 MiB、
      rxpci/txpci 是 PCIe 读/写 MB/s —— PCIe 主机的传输量就靠这两列。

dmon 每秒一行，与 10 ms 的线程采样并不同频，所以每个值用 `MetricTrack`
按时间戳插值（前向保持）贴到时间线格子上，跨格不重复消耗。
"""

import re
import shutil
import subprocess
import threading

# 关心的列 -> 内部名。顺序决定泳道默认顺序。
COLUMNS = [
    ("sm", "SM 利用率", "%"),
    ("mem", "显存带宽", "%"),
    ("enc", "NVENC", "%"),
    ("dec", "NVDEC", "%"),
    ("fb", "显存占用", "MiB"),
    ("rxpci", "PCIe 读", "MB/s"),
    ("txpci", "PCIe 写", "MB/s"),
]

COL_NAMES = [c for c, _l, _u in COLUMNS] + ["gpu"]
LABELS = {c: l for c, l, _u in COLUMNS}
UNITS = {c: u for c, _l, u in COLUMNS}
LABELS["gpu"] = "GPU 编号"
UNITS["gpu"] = ""


def available():
    """nvidia-smi 是否可用（没有 N 卡时整条 metric 泳道组不出现）。"""
    return shutil.which("nvidia-smi") is not None


class DmonSampler(threading.Thread):
    """后台跑 `nvidia-smi dmon -s umt -d <sec>`，解析成 {列名: 数值}。

    读线程独立，因为它按秒产出；主采样循环按格取最新值。
    `samples` 是 (perf_counter_ns, dict) 列表，由调用方按需截断。
    """

    def __init__(self, interval_s=1, ring=600):
        super().__init__(daemon=True)
        self.interval_s = max(1, int(interval_s))
        self.ring = ring
        self.samples = []           # [(t_ns, {col: value})]
        self.raw_tail = []          # 最近几行解析失败的原文，便于排查驱动列名差异
        self._lock = threading.Lock()
        self._stop = threading.Event()
        self._proc = None
        self.header = None
        self.error = None

    # --- 线程主体 -------------------------------------------------------
    def run(self):
        import time
        cmd = ["nvidia-smi", "dmon", "-s", "umt", "-d", str(self.interval_s)]
        try:
            self._proc = subprocess.Popen(
                cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                text=True, bufsize=1, universal_newlines=True)
        except Exception as exc:                       # noqa: BLE001
            self.error = f"{type(exc).__name__}: {exc}"
            return
        for line in self._proc.stdout:
            if self._stop.is_set():
                break
            s = line.strip()
            if not s:
                continue
            if s.startswith("#"):
                self._parse_header(s)
                continue
            vals = self._parse_row(s)
            if vals is None:
                with self._lock:
                    self.raw_tail.append(s)
                    del self.raw_tail[:-20]
                continue
            with self._lock:
                self.samples.append((time.perf_counter_ns(), vals))
                if len(self.samples) > self.ring:
                    del self.samples[:len(self.samples) - self.ring]
        # stdout 关闭：记录异常退出，避免"一个样本都没有"时无从排查
        try:
            rc = self._proc.wait(timeout=1.0)
        except Exception:                          # noqa: BLE001
            rc = None
        if rc not in (None, 0) and not self.samples:
            self.error = "nvidia-smi dmon 退出码 %s" % rc

    def _parse_header(self, line):
        # "# gpu   sm   mem   enc   dec  ..." -> 列名列表
        names = [x for x in re.split(r"\s+", line.lstrip("#").strip()) if x]
        if names and "gpu" in names:
            with self._lock:
                self.header = names

    def _parse_row(self, line):
        with self._lock:
            names = self.header
        if not names:
            return None
        parts = line.split()
        if len(parts) < len(names):
            return None
        out = {}
        for name, raw in zip(names, parts):
            if name not in COL_NAMES:
                continue
            try:
                out[name] = float(raw)
            except ValueError:
                out[name] = None          # "-" 之类
        return out or None

    def stop(self):
        self._stop.set()
        p = self._proc
        if p and p.poll() is None:
            try:
                p.terminate()
            except Exception:                  # noqa: BLE001
                pass

    # --- 取数 -----------------------------------------------------------
    def latest(self):
        with self._lock:
            return self.samples[-1] if self.samples else (0, {})

    def at(self, t_ns):
        """取不晚于 t_ns 的最近一次采样（前向保持）。"""
        with self._lock:
            best = None
            for t, v in reversed(self.samples):
                if t <= t_ns:
                    best = v
                    break
            return best if best is not None else {}

    def tracks(self):
        """转成 {列名: [(t_ms, value)]} 便于前端直接画。"""
        with self._lock:
            t0 = self.samples[0][0] if self.samples else 0
            out = {name: [] for name in COL_NAMES}
            for t, vals in self.samples:
                rel = (t - t0) / 1e6
                for name in COL_NAMES:
                    v = vals.get(name)
                    if v is not None:
                        out[name].append([round(rel, 1), v])
            return out
