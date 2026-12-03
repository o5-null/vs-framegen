"""GUI 冒烟：真的把 MainWindow 起起来，等页面加载完、截一张、退出。

用法（headless）：
  set QT_QPA_PLATFORM=offscreen
  python _gui_probe.py out/gui_probe.png
退出码 0 = 页面 loadFinished(ok=True) 且 Timeline 存在。
"""
import json
import os
import sys

APP = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, APP)
sys.path.insert(0, os.path.dirname(APP))

from PySide6.QtCore import QTimer                       # noqa: E402
from PySide6.QtWidgets import QApplication              # noqa: E402

import main                                             # noqa: E402

out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(APP), "out", "gui_probe.png")
state = {"ok": False, "js": None}

app = QApplication([])
win = main.MainWindow()
win.resize(1500, 1000)
win.show()


def after_load():
    if not win.page_ready:
        state["js"] = "page not ready"
        app.quit()
        return
    win.view.page().runJavaScript(
        "JSON.stringify({has: !!window.Timeline, keys: window.Timeline ? Object.keys(window.Timeline) : []})",
        _got)


def _got(res):
    state["js"] = res
    try:
        info = json.loads(res)
        state["ok"] = bool(info.get("has")) and len(info.get("keys") or []) >= 16
    except Exception:                                   # noqa: BLE001
        state["ok"] = False
    # 让 WebEngine 把首帧合成出来再抓
    QTimer.singleShot(400, _shot)


def _shot():
    try:
        win.view.grab().save(out)
        # 另有整窗截图：进程下拉/工具栏在 QMainWindow 那一层，view.grab() 拍不到
        whole = os.path.splitext(out)[0] + "_window.png"
        win.grab().save(whole)
    except Exception as e:                              # noqa: BLE001
        print("grab failed:", e)
    app.quit()


QTimer.singleShot(1500, after_load)
QTimer.singleShot(6000, app.quit)       # 兜底
app.exec()
print("ready:", win.page_ready)
print("api:", state["js"])
print("combo:", win.combo.count(), repr(win.combo.currentText()), "pid=", win._current_pid())
print("ok:", state["ok"])
sys.exit(0 if state["ok"] else 1)
