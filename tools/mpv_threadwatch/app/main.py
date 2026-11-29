"""
mpv_threadwatch 桌面界面。

外壳用 Qt（原生菜单/工具栏/停靠面板/文件对话框），时间线的绘制仍然交给
timeline.js —— 也就是说 GUI 和导出的静态 HTML 是同一份渲染代码，不会漂移。
数据通过 runJavaScript 送进页面（比 QWebChannel 每格一次往返轻得多），
采样跑在 QThread 里，主线程只负责 UI。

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

import procs
from sampler import Sampler, merge_anonymous
from render_html import PAGE, TIMELINE_JS, slim
from vgtrace import TracePipe


# ---------------------------------------------------------------- 采样线程

class SamplerThread(QThread):
    """跑 Sampler，把每一批新格子连同打点推给 UI 线程。"""

    meta = Signal(object)      # {pid, ticks_per_ns, interval_ms}
    tick = Signal(object)      # {dt:[...], cores, samples, lanes:[...]}
    traceRows = Signal(object)  # [{name,cat,count,median_ms,events:[[t,dur]]}]
    mediaState = Signal(object)  # {pos, speed, pause, wall}，wall 是换算到采样横轴的 ms
    failed = Signal(str)

    def __init__(self, pid, interval_ms=10.0, use_trace=True, max_lanes=28,
                 tracer=None, media=None, parent=None):
        super().__init__(parent)
        self.pid = int(pid)
        self.interval_ms = float(interval_ms)
        self.use_trace = use_trace and tracer is not None
        self.max_lanes = int(max_lanes)
        self.tracer = tracer          # 外部先建好（必须早于插件 init）
        self.media = media            # mpvipc.MpvIpc，可为 None（不看播放位置）
        self._run = True
        self.sampler = None

    def stop(self):
        self._run = False

    def run(self):
        tracer = self.tracer if self.use_trace else None
        try:
            s = Sampler(self.pid, self.interval_ms).prepare()
            self.sampler = s
            self.meta.emit({
                "pid": self.pid,
                "ticks_per_ns": s.ticks_per_ns,
                "interval_ms": self.interval_ms,
            })
            sent = 0
            last_trace = 0.0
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
                    self.traceRows.emit(self._trace(tracer, s.t_start_ns))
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
                self.traceRows.emit(self._trace(tracer, s.t_start_ns))
                tracer.close()
        except Exception as e:                     # noqa: BLE001
            self.failed.emit(str(e))
        finally:
            if self.sampler is not None:
                self.sampler.close()

    def _payload(self, s, since):
        """只发 since 之后的格子。

        与 CLI 一致：先合并无名线程，再看这一段里的占用率丢掉几乎不占 CPU 的
        泳道 —— 否则实时视图会被一群 0.00s 的线程占满屏幕。
        """
        dt = s.dt_ms[since:] if since < len(s.dt_ms) else []
        if not dt:
            return None
        wall_all = sum(s.dt_ms) or 1.0
        lanes_full = merge_anonymous(s.lanes(), wall_all)
        # 这一段里的实际占用，用于筛选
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
        # 太多也只画前 MAX_LANES 条，剩下的不画（表格仍只有这些）
        keep.sort(key=lambda t: -t[0])
        keep = keep[:self.max_lanes]
        lanes = []
        for b, l, seg_u in keep:
            lanes.append({
                "tid": l["tid"],
                "name": l["name"],
                "named": not l["name"].startswith("tid "),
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
        })

    @staticmethod
    def _trace(tracer, epoch_ns):
        tr = tracer.summary(epoch_ns=epoch_ns)
        rows = sorted((tr.get("lanes") or []),
                      key=lambda g: (g["name"] != "cut", g["name"] != "dup", g["cat"], g["name"]))
        return [{
            "name": g["name"],
            "cat": g["cat"],
            "count": g["count"],
            "median_ms": round(g["median_ms"], 3),
            "instant": bool(g.get("instant")),
            # cut/dup 这类瞬时事件把 args 带上，悬停和表里才能看到是哪一帧、凭什么判的
            "events": [[round(e["t_ms"], 2), 0.0, e.get("args") or {}] if g.get("instant")
                       else [round(e["t_ms"], 2), round(max(e["dur_ms"], 0.0), 3)]
                       for e in g["events"]],
        } for g in rows]


# ---------------------------------------------------------------- 主窗口

class MainWindow(QMainWindow):
    def __init__(self, pid=None):
        super().__init__()
        self.setWindowTitle("mpv threadwatch")
        self.resize(1400, 900)
        self.thread = None
        self.child = None
        self.trace_cache = []
        self.pending_js = []
        self.page_ready = False
        self.tracer = None          # 命名管道服务端，整个窗口生命周期内只建一次
        self.media = None           # mpvipc 客户端（可选，看播放位置时才建）

        self.view = QWebEngineView(self)
        self.view.loadFinished.connect(self._on_load)
        self.setCentralWidget(self.view)
        self._load_shell()
        self._build_toolbar()
        self._build_dock()
        self._refresh_procs()
        if pid:
            self._select_pid(pid)

    # ---- 界面 ----

    def _load_shell(self):
        with open(TIMELINE_JS, encoding="utf-8") as f:
            js = f.read()
        empty = {"pid": "?", "samples": 0, "interval_ms": 10, "dt": [],
                 "wall_ms": 0, "ticks_per_ns": 0, "cores": 0,
                 "lanes": [], "trace": []}
        html = (PAGE.replace("__TITLE__", "mpv threadwatch")
                    .replace("__TIMELINE_JS__", js)
                    .replace("__DATA__", json.dumps(empty)))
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
        """顶部一行：目标进程下拉 + 命令行启动。做成停靠在底部，省屏幕宽度。"""
        box = QWidget(self)
        lay = QHBoxLayout(box)
        lay.setContentsMargins(8, 4, 8, 4)
        lay.addWidget(QLabel("进程"))
        self.combo = QComboBox(box)
        self.combo.setMinimumWidth(280)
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

    def _js(self, code):
        if self.page_ready:
            self.view.page().runJavaScript(code)
        else:
            self.pending_js.append(code)

    def _on_load(self, ok):
        self.page_ready = bool(ok)
        for code in self.pending_js:
            self.view.page().runJavaScript(code)
        self.pending_js.clear()

    def _refresh_procs(self):
        cur = self.combo.currentData()
        self.combo.clear()
        for p in procs.list_processes(min_threads=4):
            self.combo.addItem(f"{p['name']}  ({p['pid']})  {p['threads']} 线程",
                               p["pid"])
        if cur is not None:
            self._select_pid(cur)

    def _select_pid(self, pid):
        i = self.combo.findData(int(pid))
        if i < 0:
            # 列表里没有（刚启动/被过滤），插一条
            self.combo.insertItem(0, f"pid {pid}", int(pid))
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
        tracer = self._ensure_tracer()
        media = self._ensure_media()
        # 清掉上一次采样（或上一次播放）留下的事件，否则时间轴起点对不上
        if tracer is not None:
            tracer.clear()
        self._js("Timeline.live({pid:%d})" % pid)
        self._js(f"Timeline.setSpan({self.spin_span.value() * 1000})")
        self._js(f"Timeline.setProgress({json.dumps(self._progress())})")
        self.thread = SamplerThread(pid, self.spin_itv.value(), use_trace=True,
                                    tracer=tracer, media=media, parent=self)
        self.thread.meta.connect(self._on_meta)
        self.thread.tick.connect(self._on_tick)
        self.thread.traceRows.connect(self._on_trace)
        self.thread.mediaState.connect(self._on_media)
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
        # 跟随播放位置需要 mpv 的 JSON IPC；没写就补上，否则这个模式用不了
        try:
            import mpvipc
            pipe = mpvipc.DEFAULT_PIPE
        except Exception:                        # noqa: BLE001
            pipe = None
        if pipe and not any(a.startswith("--input-ipc-server") for a in argv):
            argv.append(f"--input-ipc-server=\\\\.\\pipe\\{pipe}")
        # 管道先于子进程建好：插件虽然会每 250 ms 惰性重连，但先建好仍最稳
        self._ensure_tracer()
        try:
            self.child = subprocess.Popen(argv)
        except OSError as e:
            QMessageBox.critical(self, "启动失败", str(e))
            return
        # 客户端可以立刻连：连不上会自己退避重试，mpv 起来后自然接上
        if self._progress() == "playback":
            self._ensure_media()
        QTimer.singleShot(600, lambda: self._select_pid(self.child.pid))
        QTimer.singleShot(700, self.start_sampling)
        self.statusBar().showMessage(f"已启动 pid {self.child.pid}")

    def _on_meta(self, m):
        self._js(f"Timeline.live({{pid:{m['pid']},interval_ms:{m['interval_ms']}}});"
                 f"Timeline.setSpan({self.spin_span.value() * 1000});"
                 f"Timeline.setProgress({json.dumps(self._progress())})")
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

    def _on_media(self, m):
        self._js("Timeline.setMedia(%s)" % json.dumps(m, ensure_ascii=False,
                                                      separators=(",", ":")))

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
        with open(TIMELINE_JS, encoding="utf-8") as f:
            js = f.read()
        html = (PAGE.replace("__TITLE__", "mpv threadwatch")
                    .replace("__TIMELINE_JS__", js)
                    .replace("__DATA__", json.dumps(summary, ensure_ascii=False,
                                                    separators=(",", ":"))))
        with open(path, "w", encoding="utf-8") as f:
            f.write(html)
        self.statusBar().showMessage(f"已保存 {path}")

    def export_json(self):
        path, _ = QFileDialog.getSaveFileName(self, "导出 JSON", "threads.json",
                                              "JSON (*.json)")
        if not path:
            return
        self.view.page().runJavaScript("JSON.stringify(Timeline.data())",
                                       lambda d: open(path, "w", encoding="utf-8").write(d or "{}"))

    # ---- 关闭 ----

    def closeEvent(self, e):
        self.stop_sampling()
        if self.media is not None:
            try:
                self.media.stop()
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
