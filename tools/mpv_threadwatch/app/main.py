"""
mpv_threadwatch 桌面界面。

外壳用 Qt（原生菜单/工具栏/停靠面板/文件对话框），时间线的绘制仍然交给
timeline.js —— 也就是说 GUI 和导出的静态 HTML 是同一份渲染代码，不会漂移。
数据通过 runJavaScript 送进页面（比 QWebChannel 每格一次往返轻得多），
采样跑在 QThread 里，主线程只负责 UI。

这个界面看的是**滤镜管线**：VS 脚本、VS 插件、原生滤镜（vf_playkit）的耗时与
主线程等待，加上 GPU/显存/PCIe 这类外部指标；mpv 编解码只占一条泳道、只看耗时。

用法：
  python tools/mpv_threadwatch/app/main.py
  python tools/mpv_threadwatch/app/main.py --pid 12345
"""

import argparse
import json
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, ROOT)

from PySide6.QtCore import QThread, QTimer, QUrl, Qt, Signal
from PySide6.QtGui import QAction, QKeySequence
from PySide6.QtWidgets import (
    QApplication, QComboBox, QFileDialog, QHBoxLayout, QLabel, QLineEdit,
    QMainWindow, QMessageBox, QPushButton, QSpinBox, QToolBar, QVBoxLayout,
    QWidget,
)
from PySide6.QtWebEngineWidgets import QWebEngineView

import lanes_model
import metrics_gpu
import metrics_rows
import metrics_win
import procs
from sampler import Sampler, merge_anonymous
from render_html import build_page
from vgtrace import TracePipe


# ---------------------------------------------------------------- 设置文件

def settings_path():
    """%APPDATA%\\mpv_threadwatch\\settings.json。

    不放仓库/不放 exe 旁边：同一个工具会从不同目录启动，设置应该跟着人走。
    """
    base = os.environ.get("APPDATA") or os.path.expanduser("~")
    return os.path.join(base, "mpv_threadwatch", "settings.json")


def load_settings():
    """读不到或读坏了都当空设置，不让一次坏文件把界面弄挂。"""
    path = settings_path()
    try:
        with open(path, "r", encoding="utf-8") as f:
            obj = json.load(f)
        return obj if isinstance(obj, dict) else {}
    except (OSError, ValueError):
        return {}


def save_settings(obj):
    """原子写：先写临时文件再 os.replace，崩溃时不会留下半个 JSON。"""
    path = settings_path()
    try:
        os.makedirs(os.path.dirname(path), exist_ok=True)
        tmp = path + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(obj, f, ensure_ascii=False, indent=1)
        os.replace(tmp, path)
        return True
    except OSError:
        return False


# ---------------------------------------------------------------- 采样线程

class SamplerThread(QThread):
    """跑 Sampler，把每一批新格子连同打点、指标推给 UI 线程。"""

    meta = Signal(object)        # {pid, ticks_per_ns, interval_ms}
    tick = Signal(object)        # {dt:[...], cores, samples, lanes:[...]}
    traceRows = Signal(object)   # [{name,cat,group,label,count,median_ms,events}]
    metricRows = Signal(object)  # [{name,cat,group,label,unit,track:[[t,v],...]}]
    mediaState = Signal(object)  # {pos, speed, pause, wall, codec, fps, drop}
    traceInfo = Signal(object)   # {connected, connections, pid, events, bad}，供状态栏提示
    failed = Signal(str)

    def __init__(self, pid, interval_ms=10.0, use_trace=True, max_lanes=28,
                 tracer=None, media=None, gpu=None, merge_parallel=False,
                 parent=None):
        super().__init__(parent)
        self.pid = int(pid)
        self.interval_ms = float(interval_ms)
        self.use_trace = use_trace and tracer is not None
        self.max_lanes = int(max_lanes)
        self.tracer = tracer          # 外部先建好（必须早于插件 init）
        self.media = media            # mpvipc.MpvIpc，可为 None（不看播放位置）
        self.gpu = gpu                # metrics_gpu.DmonSampler，可为 None
        self.merge_parallel = bool(merge_parallel)
        self._run = True
        self.sampler = None
        self.proc_stats = None
        self._metric_wall_ms = 0.0   # 上次发指标时的真实墙钟（ms）

    def stop(self):
        self._run = False

    def run(self):
        tracer = self.tracer if self.use_trace else None
        try:
            s = Sampler(self.pid, self.interval_ms).prepare()
            self.sampler = s
            try:
                self.proc_stats = metrics_win.ProcStats(self.pid)
            except Exception:                    # noqa: BLE001
                self.proc_stats = None
            self.meta.emit({
                "pid": self.pid,
                "ticks_per_ns": s.ticks_per_ns,
                "interval_ms": self.interval_ms,
                "gpu": self.gpu is not None,
                "merge_parallel": self.merge_parallel,
            })
            sent = 0
            last_trace = 0.0
            last_metric = 0.0
            last_media = 0.0
            while self._run:
                t0 = time.perf_counter()
                s.step()
                # 攒几格再发，减少 JS 往返；10 ms 间隔下约 30 ms 一批
                if s.samples - sent >= 3:
                    self.tick.emit(self._payload(s, sent))
                    sent = s.samples
                if tracer is not None and t0 - last_trace > 0.2:
                    last_trace = t0
                    self._emit_trace(tracer, s.t_start_ns)
                if t0 - last_metric > 0.5:
                    last_metric = t0
                    self._emit_metrics(s)
                if self.media is not None and t0 - last_media > 0.1:
                    last_media = t0
                    self._emit_media(s)
                spend = time.perf_counter() - t0
                nap = self.interval_ms / 1000.0 - spend
                if nap > 0:
                    time.sleep(nap)
            # 收尾：把剩下的格子和最后一批打点发完
            if s.samples > sent:
                self.tick.emit(self._payload(s, sent))
            if tracer is not None:
                self._emit_trace(tracer, s.t_start_ns)
                tracer.close()
        except Exception as e:                     # noqa: BLE001
            self.failed.emit(str(e))
        finally:
            if self.proc_stats is not None:
                try:
                    self.proc_stats.close()
                except Exception:                  # noqa: BLE001
                    pass
            if self.sampler is not None:
                self.sampler.close()

    def _payload(self, s, since):
        """只发 since 之后的格子。

        线程泳道在这个视角里是陪衬，但"主线程在等谁"要靠它，所以仍保留：
        先合并无名线程，再看这一段里的占用率丢掉几乎不占 CPU 的泳道。
        """
        dt = s.dt_ms[since:] if since < len(s.dt_ms) else []
        if not dt:
            return None
        wall_all = sum(s.dt_ms) or 1.0
        lanes_full = merge_anonymous(s.lanes(), wall_all)
        seg_wall = sum(dt) or 1.0
        scored = []
        for l in lanes_full:
            seg_u = l["util"][since:]
            b = 0.0
            for u, d in zip(seg_u, dt):
                if u > 0:
                    b += u * d
            scored.append((b, l, seg_u))
        keep = [t for t in scored if t[0] >= seg_wall * 0.005]
        dropped = len(scored) - len(keep)
        keep.sort(key=lambda t: -t[0])
        keep = keep[:self.max_lanes]
        lanes = []
        for b, l, seg_u in keep:
            lanes.append({
                "tid": l["tid"],
                "name": l["name"],
                "named": not l["name"].startswith("tid "),
                "group": "thread",
                "u": seg_u,
                "s": l["state"][since:],
                "w": l["wait"][since:],
                "c": l["ctx"][since:],
                "b": b,
                "tctx": l.get("total_ctx", 0.0),
                "anon_count": l.get("anon_count", 0),
                "anon_peak_cores": l.get("anon_peak_cores", 0.0),
            })
        total_busy = sum(t[0] for t in scored)
        return {
            "dt": dt,
            "samples": s.samples,
            "cores": total_busy / seg_wall,
            "lanes": lanes,
            "dropped": dropped,
        }

    def _emit_metrics(self, s):
        """CPU/内存/进程 IO 与 GPU/显存/PCIe —— 全部是普通泳道。

        两类数据频率不一样（进程指标逐格、dmon 逐秒），统一转成
        「相对采样起点的毫秒 + 数值」的 track，前端画折线，不必与 dt 对齐。
        """
        rows = []
        codec = self._codec_metric(s)
        if codec is not None:
            rows.append(codec)
        wall_ms = self._wall_ms(s)
        if self.proc_stats is not None:
            # 采样实际间隔常远大于名义值（GIL/调度），按真实间隔算 CPU 占比，
            # 否则 cpu 恒等于 0（或虚高 6 倍）
            delta = wall_ms - self._metric_wall_ms
            self._metric_wall_ms = wall_ms
            try:
                step = self.proc_stats.step(delta if delta > 0 else self.interval_ms)
            except Exception:                    # noqa: BLE001
                step = None
            if step:
                rows.extend(metrics_rows.proc_rows(step, wall_ms))
        if self.gpu is not None:
            try:
                tracks = self.gpu.tracks()
            except Exception:                    # noqa: BLE001
                tracks = {}
            rows.extend(metrics_rows.gpu_rows(tracks))
        if rows:
            self.metricRows.emit(rows)

    def _emit_media(self, s):
        """把 mpv 的播放位置换算到采样横轴上，前端才能定位。

        mpvipc 每收到一次 time-pos 就记下当时 perf_counter 的读数；这里把它减去
        采样起点，就是这条位置在时间线上的横坐标。seek 会让位置跳，所以每次都
        带一个新的锚点过去，前端按锚点分段插值。
        """
        try:
            snap = self.media.snapshot()
        except Exception:                        # noqa: BLE001
            return
        if snap.get("pos") is None:
            return
        since = snap.get("since")
        wall_ms = ((since * 1e9 - s.t_start_ns) / 1e6) if since else None
        self.mediaState.emit({
            "pos": snap["pos"],
            "pause": bool(snap.get("pause")),
            "speed": snap.get("speed") or 1.0,
            "wall": wall_ms,
            "codec": snap.get("codec"),
            "fps": snap.get("fps"),
            "drop": snap.get("dec_drop"),
        })

    def _emit_trace(self, tracer, epoch_ns):
        summary = tracer.summary(epoch_ns=epoch_ns)
        rows = lanes_model.build_trace(summary, merge_parallel=self.merge_parallel)
        self.traceRows.emit(rows)
        self.traceInfo.emit({
            "connected": bool(summary.get("connected")),
            "connections": int(summary.get("connections") or 0),
            "pid": summary.get("pid"),
            "events": len(summary.get("events") or []),
            "bad": int(summary.get("bad_lines") or 0),
        })

    @staticmethod
    def _wall_ms(s):
        """采样起点的真实毫秒数：dt 是实测每格耗时，不能用 samples*名义间隔。"""
        return float(sum(s.dt_ms)) if s.dt_ms else 0.0

    def _codec_metric(self, s):
        """mpv 编解码只占一条泳道、只看耗时：以帧间隔（ms）表示，附 fps 与编码器名。

        mpv 的 IPC 不暴露单帧解码耗时，所以这条泳道画的是"每帧的节拍"，真正
        的解码负载看 metric 组里的 NVDEC %（来自 dmon）。丢帧数放 info 里。
        """
        if self.media is None:
            return None
        try:
            snap = self.media.snapshot()
        except Exception:                        # noqa: BLE001
            return None
        fps = snap.get("fps")
        if not fps:
            return None
        return metrics_rows.codec_row(fps, snap.get("codec"),
                                      snap.get("dec_drop"), self._wall_ms(s))


# ---------------------------------------------------------------- 主窗口

class MainWindow(QMainWindow):
    def __init__(self, pid=None):
        super().__init__()
        self.setWindowTitle("mpv threadwatch")
        self.resize(1400, 900)
        self.thread = None
        self.child = None
        self.trace_cache = []
        self.metric_cache = []
        self.pending_js = []
        self.page_ready = False
        self.tracer = None          # 命名管道服务端，整个窗口生命周期内只建一次
        self.media = None           # mpvipc 客户端（可选，看播放位置时才建）
        self.gpu = None             # metrics_gpu.DmonSampler（nvidia-smi 可用才建）
        self.settings = load_settings()   # 泳道顺序/合并/折叠等，落在 %APPDATA%
        # 没有 mpv 在跑时慢速轮询：先开调试器等播放，比"先开 mpv 再开调试器"更顺手
        self.auto_scan = QTimer(self)
        self.auto_scan.setInterval(3000)
        self.auto_scan.timeout.connect(self._refresh_procs)

        self.view = QWebEngineView(self)
        self.view.loadFinished.connect(self._on_load)
        self.setCentralWidget(self.view)
        self._load_shell()
        self._build_toolbar()
        self._build_dock()
        self._refresh_procs()
        # 前端只在 setup 时置脏，这里定时把脏设置取回来写盘：runJavaScript 是单向的，
        # 由 Python 拉比在 JS 里回调 Python 省掉一整套 WebChannel 协议。
        self.settings_timer = QTimer(self)
        self.settings_timer.setInterval(700)
        self.settings_timer.timeout.connect(self._flush_settings)
        self.settings_timer.start()
        if pid:
            self._select_pid(pid)

    # ---- 设置持久化 ----

    def _flush_settings(self):
        """从页面取一次待写盘的设置。没有脏数据时 JS 返回 null。"""
        if not self.page_ready:
            return

        def _got(value):
            if not isinstance(value, str) or not value.strip():
                return
            try:
                obj = json.loads(value)
            except ValueError:
                return
            self.settings = obj
            if not save_settings(obj):
                self.statusBar().showMessage("设置写入失败：%s" % settings_path())

        self.view.page().runJavaScript("Timeline.flushSettings && Timeline.flushSettings()",
                                       _got)

    # ---- 界面 ----

    def _load_shell(self):
        empty = {"pid": "?", "samples": 0, "interval_ms": 10, "dt": [],
                 "wall_ms": 0, "ticks_per_ns": 0, "cores": 0,
                 "lanes": [], "trace": [], "metrics": [],
                 "groups": list(lanes_model.DEFAULT_ORDER)}
        # 桌面端把"设置落到 %APPDATA%"这条后端打开：TW_BRIDGE 让 persist 层不碰
        # localStorage，改成写内存 + 置脏，由 Python 定时 flush 到磁盘。
        prelude = ("window.TW_BRIDGE = true;\n"
                   "window.TW_SETTINGS = %s;" % json.dumps(self.settings, ensure_ascii=False))
        html = build_page("mpv threadwatch", empty, prelude=prelude)
        self.view.setHtml(html, QUrl("http://localhost/"))

    def _build_toolbar(self):
        tb = QToolBar("主", self)
        tb.setMovable(False)
        self.addToolBar(tb)

        self.btn_start = QAction("开始采样", self)
        self.btn_start.setShortcut(QKeySequence("F5"))
        self.btn_start.triggered.connect(self.start_sampling)
        tb.addAction(self.btn_start)

        self.btn_stop = QAction("停止", self)
        self.btn_stop.setShortcut(QKeySequence("Shift+F5"))
        self.btn_stop.setEnabled(False)
        self.btn_stop.triggered.connect(self.stop_sampling)
        tb.addAction(self.btn_stop)

        tb.addSeparator()
        tb.addWidget(QLabel(" 间隔 "))
        self.spin_itv = QSpinBox(self)
        self.spin_itv.setRange(5, 100)
        self.spin_itv.setValue(10)
        self.spin_itv.setSuffix(" ms")
        tb.addWidget(self.spin_itv)

        tb.addWidget(QLabel("  窗宽 "))
        self.spin_span = QSpinBox(self)
        self.spin_span.setRange(1, 120)
        self.spin_span.setValue(10)
        self.spin_span.setSuffix(" s")
        self.spin_span.valueChanged.connect(
            lambda v: self._js(f"Timeline.setSpan({v * 1000})"))
        tb.addWidget(self.spin_span)

        tb.addSeparator()
        self.chk_merge = QAction("同类合并", self)
        self.chk_merge.setCheckable(True)
        self.chk_merge.setToolTip(
            "同一类打点按并行度拆行：合并后有几条泳道，就说明同时有几路在处理")
        self.chk_merge.toggled.connect(self._on_merge_toggled)
        tb.addAction(self.chk_merge)

        tb.addWidget(QLabel(" 进度 "))
        self.combo_prog = QComboBox(self)
        # 两种进度：live 像 Chrome 录制面板一直往右滚；playback 跟着 mpv 的时间走
        self.combo_prog.addItem("跟随最新（Chrome 式）", "live")
        self.combo_prog.addItem("跟随 mpv 播放位置", "playback")
        self.combo_prog.addItem("手动", "off")
        self.combo_prog.currentIndexChanged.connect(self._on_progress)
        tb.addWidget(self.combo_prog)

        tb.addSeparator()
        act_png = QAction("导出 PNG…", self)
        act_png.triggered.connect(self.export_png)
        tb.addAction(act_png)
        act_html = QAction("导出 HTML…", self)
        act_html.triggered.connect(self.export_html)
        tb.addAction(act_html)
        act_json = QAction("导出 JSON…", self)
        act_json.triggered.connect(self.export_json)
        tb.addAction(act_json)

    def _build_dock(self):
        """底部一行：目标进程下拉 + 命令行启动。"""
        box = QWidget(self)
        lay = QHBoxLayout(box)
        lay.setContentsMargins(8, 4, 8, 4)
        lay.addWidget(QLabel("目标"))
        self.combo = QComboBox(box)
        self.combo.setMinimumWidth(340)
        self.combo.setEditable(False)
        lay.addWidget(self.combo)
        btn_refresh = QPushButton("刷新", box)
        btn_refresh.clicked.connect(self._refresh_procs)
        lay.addWidget(btn_refresh)

        lay.addSpacing(12)
        lay.addWidget(QLabel("或启动"))
        self.edit_cmd = QLineEdit(box)
        self.edit_cmd.setPlaceholderText(
            'mpv.exe "...\\视频.mkv" --vo=gpu-next   （相对路径以当前目录为准）')
        lay.addWidget(self.edit_cmd, 1)
        btn_launch = QPushButton("启动并采样", box)
        btn_launch.clicked.connect(self.launch_and_sample)
        lay.addWidget(btn_launch)

        tb2 = QToolBar("目标", self)
        tb2.setMovable(False)
        tb2.addWidget(box)
        self.addToolBar(Qt.BottomToolBarArea, tb2)
        self.statusBar().showMessage("就绪")
        self._ensure_tracer()   # 一开始就把管道挂上，免得错过插件 init 的 200 ms 窗口

    # ---- 数据 ----

    def _on_merge_toggled(self, on):
        """开关只管"怎么拆行"：改采样线程的标记，下一次推 trace 就按新规则重排。

        JS 侧同步一份是为了刷新底部 meta 的提示文字，以及让导出的 HTML 记住。
        """
        on = bool(on)
        self._js(f"Timeline.setMergeParallel({json.dumps(on)})")
        th = self.thread
        if th is not None:
            th.merge_parallel = on
        # 立刻重算一次，不用等下一个 0.2 s 周期
        if th is not None and self.trace_cache is not None and self.tracer is not None:
            try:
                rows = lanes_model.build_trace(
                    self.tracer.summary(getattr(getattr(th, "sampler", None),
                                                "t_start_ns", None)),
                    merge_parallel=on)
                self.trace_cache = rows
                self._js("Timeline.setTrace(%s)" % json.dumps(rows, ensure_ascii=False))
            except Exception:                    # noqa: BLE001
                pass

    def _js(self, code):
        if self.page_ready:
            self.view.page().runJavaScript(code)
        else:
            self.pending_js.append(code)

    def _on_load(self, ok):
        self.page_ready = bool(ok)
        if self.page_ready and self.settings:
            # prelude 里已经放了 TW_SETTINGS，这里再主动应用一次：即使 persist 层
            # 只在 mount 时读一次，也不会因为时序丢掉上次的泳道顺序。
            self.view.page().runJavaScript(
                "Timeline.applySettings && Timeline.applySettings(%s)"
                % json.dumps(self.settings, ensure_ascii=False))
        for code in self.pending_js:
            self.view.page().runJavaScript(code)
        self.pending_js.clear()

    def _refresh_procs(self):
        """只列在跑的 mpv；保持当前选择，没得选就自动选那个正在播的。

        别的进程选中了也没有管道可接，列表里混着只是噪音；标题取窗口文字，
        这样多个 mpv 实例（不同片子/不同滤镜链）一眼能分开。
        """
        cur = self.combo.currentData()
        found = procs.list_mpv()
        self.combo.blockSignals(True)
        self.combo.clear()
        for p in found:
            # 有标题才补 pid（标题本身能区分实例）；没标题时 label 已经是 mpv[pid N]
            text = procs.label(p)
            if p.get("title"):
                text += "  ·  pid %d" % p["pid"]
            self.combo.addItem(text, p["pid"])
            self.combo.setItemData(self.combo.count() - 1,
                                   "%d 线程  %s" % (p["threads"], p["name"] or "mpv.exe"),
                                   Qt.ToolTipRole)
        self.combo.blockSignals(False)

        if cur is not None and self.combo.findData(int(cur)) >= 0:
            self._select_pid(cur)
        elif self.combo.count():
            # 默认选第一个：列表已按"有窗口 → 线程多"排过序，通常就是正在播的那个
            self.combo.setCurrentIndex(0)
        self._auto_scan_watch(found)

    def _auto_scan_watch(self, found):
        """一个 mpv 都没有时慢速轮询：先开调试器、后开播放也能自动接上。"""
        if found:
            if self.auto_scan.isActive():
                self.auto_scan.stop()
        elif not self.auto_scan.isActive():
            self.auto_scan.start()

    def _select_pid(self, pid):
        i = self.combo.findData(int(pid))
        if i < 0:
            # 列表里没有（刚启动/还没枚举到），插一条；下一次刷新会被真实条目替换
            self.combo.insertItem(0, procs.label({"pid": int(pid)}), int(pid))
            i = 0
        self.combo.setCurrentIndex(i)

    def _current_pid(self):
        data = self.combo.currentData()
        return int(data) if data is not None else None

    # ---- 采样 ----

    def _ensure_tracer(self):
        """管道必须比插件更早存在：插件只重试约 200 ms 就放弃。
        所以窗口一建就开好，而不是等用户点开始采样。"""
        if self.tracer is None:
            try:
                self.tracer = TracePipe().start()
            except Exception as e:               # noqa: BLE001
                self.statusBar().showMessage(f"打点管道启动失败：{e}")
        return self.tracer

    def _ensure_gpu(self):
        """按需起 nvidia-smi dmon 采样；没有 N 卡就静默跳过（metric 组只剩进程指标）。"""
        if self.gpu is None and metrics_gpu.available():
            try:
                self.gpu = metrics_gpu.DmonSampler()
                self.gpu.start()
            except Exception as e:               # noqa: BLE001
                self.gpu = None
                self.statusBar().showMessage(f"GPU 采样不可用：{e}")
        return self.gpu

    # ---- 播放进度 ----

    def _progress(self):
        """当前进度模式（'live' / 'playback' / 'off'）。"""
        d = self.combo_prog.currentData()
        return d or "live"

    def _on_progress(self, _i):
        mode = self._progress()
        if mode == "playback":
            self._ensure_media()
        self._js(f"Timeline.setProgress({json.dumps(mode)})")
        if mode == "live":
            self.statusBar().showMessage("跟随最新：视窗贴在最新数据上")
            return
        if mode == "off":
            self.statusBar().showMessage("手动：拖动/滚轮定位，双击回到跟随最新")
            return
        # playback：把缺 IPC 的原因说清楚
        snap = self.media.snapshot() if self.media is not None else {}
        if not snap.get("connected"):
            try:
                import mpvipc
                hint = mpvipc.pipe_path(mpvipc.DEFAULT_PIPE)
            except Exception:                    # noqa: BLE001
                hint = r"\\.\pipe\mpv-threadwatch-ipc"
            self.statusBar().showMessage(
                f"要跟播放位置，需要 mpv 带 --input-ipc-server={hint} 启动")
        else:
            self.statusBar().showMessage("进度跟随 mpv 播放位置")

    def _ensure_media(self):
        """按需起 mpv 的 IPC 客户端；连不上只是没有进度，不影响采样。"""
        if self.media is None:
            try:
                import mpvipc
                self.media = mpvipc.attach()
            except Exception as e:               # noqa: BLE001
                self.statusBar().showMessage(f"播放进度不可用：{e}")
                self.media = None
        return self.media

    def start_sampling(self):
        pid = self._current_pid()
        if pid is None:
            QMessageBox.information(self, "选择进程", "先在下拉框里选一个进程。")
            return
        if not procs.is_alive(pid):
            QMessageBox.warning(self, "进程已退出", f"pid {pid} 不在了，刷新列表再试。")
            return
        if self.thread is not None:
            self.stop_sampling()
        self.trace_cache = []
        self.metric_cache = []
        tracer = self._ensure_tracer()
        media = self._ensure_media()      # 编解码泳道也要它，不只在 playback 模式
        gpu = self._ensure_gpu()
        # 清掉上一次采样（或上一次播放）留下的事件，否则时间轴起点对不上
        if tracer is not None:
            tracer.clear()
        self._js("Timeline.live({pid:%d})" % pid)
        self._js(f"Timeline.setSpan({self.spin_span.value() * 1000})")
        self._js(f"Timeline.setProgress({json.dumps(self._progress())})")
        self._js(f"Timeline.setMergeParallel({json.dumps(self.chk_merge.isChecked())})")
        self.thread = SamplerThread(pid, self.spin_itv.value(), use_trace=True,
                                    tracer=tracer, media=media, gpu=gpu,
                                    merge_parallel=self.chk_merge.isChecked(),
                                    parent=self)
        self.thread.meta.connect(self._on_meta)
        self.thread.tick.connect(self._on_tick)
        self.thread.traceRows.connect(self._on_trace)
        self.thread.metricRows.connect(self._on_metrics)
        self.thread.mediaState.connect(self._on_media)
        self.thread.traceInfo.connect(self._on_trace_info)
        self.thread.failed.connect(self._on_failed)
        self.thread.start()
        self.btn_start.setEnabled(False)
        self.btn_stop.setEnabled(True)
        self.statusBar().showMessage(f"采样中：pid {pid}，每 {self.spin_itv.value()} ms")

    def stop_sampling(self):
        if self.thread is None:
            return
        self.thread.stop()
        self.thread.wait(3000)
        self.thread = None
        self.btn_start.setEnabled(True)
        self.btn_stop.setEnabled(False)
        self.statusBar().showMessage("已停止")

    def launch_and_sample(self):
        cmd = self.edit_cmd.text().strip()
        if not cmd:
            QMessageBox.information(self, "输入命令", "填一条命令行，例如\n"
                                   'mpv.exe "视频.mkv" --vo=gpu-next')
            return
        import shlex
        argv = shlex.split(cmd, posix=False)
        argv = [a.strip('"') for a in argv]
        # 跟随播放位置 + 编解码泳道都靠 mpv 的 JSON IPC；没写就补上
        try:
            import mpvipc
            pipe = mpvipc.DEFAULT_PIPE
        except Exception:                        # noqa: BLE001
            pipe = None
        if pipe and not any(a.startswith("--input-ipc-server") for a in argv):
            argv.append(f"--input-ipc-server=\\\\.\\pipe\\{pipe}")
        # 打点管道与 nvidia-smi 都先于子进程建好：插件按 250 ms 惰性重连，先建最稳
        self._ensure_tracer()
        self._ensure_gpu()
        # 插件只在 VDLSSG_TRACE/PLAYKIT_TRACE 存在时才写打点；GUI 启动的子进程
        # 继承不到用户 shell 里临时设的变量，所以这里显式补上。用户若已设成别的
        # 值（例如 0/2），尊重原值不改写。
        env = os.environ.copy()
        for key in ("VDLSSG_TRACE", "PLAYKIT_TRACE"):
            env.setdefault(key, "1")
        try:
            self.child = subprocess.Popen(argv, env=env)
        except OSError as e:
            QMessageBox.critical(self, "启动失败", str(e))
            return
        # 客户端可以立刻连：连不上会自己退避重试，mpv 起来后自然接上
        self._ensure_media()
        def _pick_child():
            self._refresh_procs()
            self._select_pid(self.child.pid)
        QTimer.singleShot(600, _pick_child)
        QTimer.singleShot(700, self.start_sampling)
        self.statusBar().showMessage(f"已启动 pid {self.child.pid}")

    def _on_meta(self, m):
        self._js(f"Timeline.live({{pid:{m['pid']},interval_ms:{m['interval_ms']}}});"
                 f"Timeline.setSpan({self.spin_span.value() * 1000});"
                 f"Timeline.setProgress({json.dumps(self._progress())});"
                 f"Timeline.setMergeParallel({json.dumps(bool(m.get('merge_parallel')))})")
        if self.trace_cache:
            self._js("Timeline.setTrace(%s)" % json.dumps(self.trace_cache,
                                                          ensure_ascii=False))
        self.statusBar().showMessage(
            f"pid {m['pid']}  TSC {m['ticks_per_ns']:.4f} ticks/ns")

    def _on_tick(self, p):
        if not p:
            return
        self._js("Timeline.push(%s)" % json.dumps(p, ensure_ascii=False,
                                                 separators=(",", ":")))

    def _on_trace(self, rows):
        self.trace_cache = rows
        self._js("Timeline.setTrace(%s)" % json.dumps(rows, ensure_ascii=False,
                                                      separators=(",", ":")))

    def _on_metrics(self, rows):
        self.metric_cache = rows
        self._js("Timeline.setMetrics(%s)" % json.dumps(rows, ensure_ascii=False,
                                                        separators=(",", ":")))

    def _on_media(self, m):
        self._js("Timeline.setMedia(%s)" % json.dumps(m, ensure_ascii=False,
                                                      separators=(",", ":")))

    def _on_trace_info(self, info):
        """打点管道是否连上、收到多少事件——"没有 vsfg 泳道"时这是第一现场。"""
        if not info.get("connected"):
            self.statusBar().showMessage(
                "打点管道未连接：请确认 mpv 由本窗口启动，或已设 VDLSSG_TRACE=1")
            return
        if not info.get("events"):
            self.statusBar().showMessage(
                "打点已连接，等待事件…（插件需带 mpv_threadwatch 打点版本）")
            return
        self.statusBar().showMessage(
            "打点 %d 条  pid %s  坏行 %d" % (info.get("events") or 0,
                                            info.get("pid"), info.get("bad") or 0))

    def _on_failed(self, msg):
        self.stop_sampling()
        QMessageBox.critical(self, "采样失败", msg)

    # ---- 导出 ----

    def export_png(self):
        path, _ = QFileDialog.getSaveFileName(self, "导出 PNG", "threads.png",
                                              "PNG (*.png)")
        if not path:
            return
        pix = self.view.grab()
        if pix.save(path):
            self.statusBar().showMessage(f"已保存 {path}")
        else:
            QMessageBox.warning(self, "保存失败", path)

    def export_html(self):
        path, _ = QFileDialog.getSaveFileName(self, "导出 HTML", "threads.html",
                                              "HTML (*.html)")
        if not path:
            return
        self.view.page().runJavaScript(
            "JSON.stringify(Timeline.data())",
            lambda data: self._write_html(path, data))

    def _write_html(self, path, data):
        try:
            summary = json.loads(data) if data else {}
        except Exception:                        # noqa: BLE001
            summary = {}
            self.statusBar().showMessage("页面数据解析失败，导出为空视图")
        try:
            # 导出页是静态文件：设置走 localStorage，所以这里关掉桌面桥。
            html = build_page("mpv threadwatch", summary)
            with open(path, "w", encoding="utf-8") as f:
                f.write(html)
        except Exception as e:                   # noqa: BLE001
            QMessageBox.warning(self, "保存失败", str(e))
            return
        self.statusBar().showMessage(f"已保存 {path}")

    def export_json(self):
        path, _ = QFileDialog.getSaveFileName(self, "导出 JSON", "threads.json",
                                              "JSON (*.json)")
        if not path:
            return
        self.view.page().runJavaScript("JSON.stringify(Timeline.data())",
                                       lambda d: self._write_json(path, d))

    def _write_json(self, path, data):
        try:
            with open(path, "w", encoding="utf-8") as f:
                f.write(data or "{}")
        except Exception as e:                   # noqa: BLE001
            QMessageBox.warning(self, "保存失败", str(e))
            return
        self.statusBar().showMessage(f"已保存 {path}")

    # ---- 关闭 ----

    def closeEvent(self, e):
        self.stop_sampling()
        # 关窗前最后再拉一次设置：定时器 700 ms 的可能正好没跑到。
        if self.settings_timer.isActive():
            self.settings_timer.stop()
        if self.auto_scan.isActive():
            self.auto_scan.stop()
        # 关窗前最后落一次盘：runJavaScript 是异步的、这里等不到回调，
        # 所以直接写 self.settings（定时器已经把它更新到最近一次脏状态）。
        try:
            if self.settings:
                save_settings(self.settings)
        except Exception:                        # noqa: BLE001
            pass
        for obj, name in ((self.media, "media"), (self.gpu, "gpu")):
            if obj is None:
                continue
            try:
                obj.stop()
            except Exception:                    # noqa: BLE001
                pass
        if self.child is not None and self.child.poll() is None:
            try:
                self.child.terminate()
            except Exception:                    # noqa: BLE001
                pass
        super().closeEvent(e)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pid", type=int)
    args = ap.parse_args()
    app = QApplication(sys.argv)
    w = MainWindow(args.pid)
    w.show()
    sys.exit(app.exec())


if __name__ == "__main__":
    main()
