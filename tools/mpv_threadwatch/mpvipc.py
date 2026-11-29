"""
mpv 的 JSON IPC 客户端：读播放位置，让时间线可以按"媒体时间"走。

为什么需要它：
  采样器的横轴是墙钟毫秒（QPC），而"跟随播放进度"要的是视频时间。两者在
  不暂停、不变速时是线性的，但一 seek 就整体跳一下，所以必须真的从 mpv 取
  time-pos，再把它和取到它的那一刻的墙钟配成对，前端做分段线性映射。

协议很朴素：一行一个 JSON，命令 {"command":[...]}，事件 {"event":...}。
先 observe_property 订阅 time-pos / pause / speed / duration / path，之后 mpv
自己会推送变化，轮询都省了。

Windows 上 --input-ipc-server 是一个命名管道，Python 可以直接当文件打开。
mpv 没起来或已退出时连接会失败，所以这里是"惰性重连"，和插件侧同一个思路。
"""

import json
import os
import threading
import time

DEFAULT_PIPE = "mpv-threadwatch-ipc"   # 注意不能叫 mpv-threadwatch：那是打点管道的名字


def pipe_path(name):
    """把用户填的名字（或整条路径）变成可打开的管道路径。"""
    name = (name or DEFAULT_PIPE).strip()
    if name.startswith("\\\\"):
        return name
    if os.sep in name or "/" in name:
        return name
    return "\\\\.\\pipe\\" + name


class MpvIpc(threading.Thread):
    """后台线程：连上管道，订阅属性，维护一份最新状态快照。"""

    def __init__(self, name=DEFAULT_PIPE, interval=0.03):
        super().__init__(daemon=True)
        self.path = pipe_path(name)
        self.interval = interval
        self._run = True
        self._lock = threading.Lock()
        self._state = {
            "pos": None,        # 播放位置（秒）
            "pause": None,
            "speed": None,
            "duration": None,
            "path": None,
            "connected": False,
            "since": None,      # 最后一次收到数据的时间（perf_counter）
        }

    # ---- 对外 ----

    def snapshot(self):
        with self._lock:
            return dict(self._state)

    def stop(self):
        self._run = False

    def command(self, *args):
        """发一条命令（不需要回复时也能发，比如 seek）。失败返回 False。"""
        with self._lock:
            fh = getattr(self, "_fh", None)
            if fh is None:
                return False
            try:
                fh.write((json.dumps({"command": list(args)}) + "\n").encode("utf-8"))
                fh.flush()
                return True
            except OSError:
                return False

    # ---- 线程 ----

    def run(self):
        while self._run:
            fh = self._connect()
            if fh is None:
                time.sleep(0.25)
                continue
            try:
                self._serve(fh)
            except OSError:
                pass
            finally:
                with self._lock:
                    self._fh = None
                    self._state["connected"] = False
                try:
                    fh.close()
                except OSError:
                    pass

    def _connect(self):
        try:
            fh = open(self.path, "r+b", buffering=0)
        except OSError:
            return None
        with self._lock:
            self._fh = fh
            self._state["connected"] = True
        for i, prop in enumerate(("time-pos", "pause", "speed", "duration", "path"), 1):
            try:
                fh.write((json.dumps({"command": ["observe_property", i, prop]})
                          + "\n").encode("utf-8"))
            except OSError:
                return None
        return fh

    def _serve(self, fh):
        buf = b""
        while self._run:
            chunk = fh.read(4096)
            if not chunk:
                return
            buf += chunk
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                line = line.strip()
                if not line:
                    continue
                try:
                    msg = json.loads(line.decode("utf-8", "replace"))
                except ValueError:
                    continue
                self._apply(msg)

    def _apply(self, msg):
        name = msg.get("name")
        if "data" in msg and name:
            key = {"time-pos": "pos", "pause": "pause", "speed": "speed",
                   "duration": "duration", "path": "path"}.get(name)
            if key is None:
                return
            with self._lock:
                self._state[key] = msg["data"]
                self._state["since"] = time.perf_counter()
        elif msg.get("event") == "end-file":
            with self._lock:
                self._state["pos"] = None


def attach(name=DEFAULT_PIPE):
    """起一个已经跑起来的客户端；连不上也不算错，它自己会重试。"""
    t = MpvIpc(name)
    t.start()
    return t
