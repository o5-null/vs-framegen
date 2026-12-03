"""枚举可采样的进程。

面板只关心 mpv：别的进程选中了也没有管道可接，列表里混着它们只是噪音。
`mpv[标题]` 里的标题取的是顶层窗口文字（mpv 默认把 media-title 写进标题），
拿不到窗口时退回可执行文件名。
"""

import ctypes
import ctypes.wintypes as wt
import re

import psutil

# mpv 的进程名（不带扩展名比较）；mpv.com 是控制台壳，不采。
MPV_NAMES = ("mpv",)

_TITLE_TAIL = re.compile(r"\s*[-\u2013]\s*mpv.*$", re.IGNORECASE)


def _base_name(name):
    name = (name or "").lower()
    return name[:-4] if name.endswith(".exe") else name


def _windows_of(pid):
    """该 pid 的可见顶层窗口标题（按窗口标题长度取最长的那个）。"""
    user32 = ctypes.WinDLL("user32", use_last_error=True)
    titles = []

    WNDENUMPROC = ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)

    def _cb(hwnd, _lparam):
        if not user32.IsWindowVisible(hwnd):
            return True
        wpid = wt.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(wpid))
        if wpid.value != pid:
            return True
        n = user32.GetWindowTextLengthW(hwnd)
        if n <= 0:
            return True
        buf = ctypes.create_unicode_buffer(n + 1)
        user32.GetWindowTextW(hwnd, buf, n + 1)
        text = buf.value.strip()
        if text:
            titles.append(text)
        return True

    try:
        user32.EnumWindows(WNDENUMPROC(_cb), 0)
    except OSError:
        return []
    return titles


def window_title(pid):
    """mpv 窗口标题 → 视频名。取不到返回空串。"""
    titles = _windows_of(int(pid))
    if not titles:
        return ""
    # mpv 的标题通常是 "文件名 - mpv"；同名多个窗口时取最长的（信息最多）
    titles.sort(key=len, reverse=True)
    clean = _TITLE_TAIL.sub("", titles[0]).strip()
    return clean or titles[0]


def _cmdline_title(pid):
    """没有窗口时的兜底：命令行里第一个非选项参数（通常就是片子）。"""
    try:
        args = psutil.Process(int(pid)).cmdline()
    except (psutil.NoSuchProcess, psutil.AccessDenied):
        return ""
    for i, a in enumerate(args[1:], 1):
        if not a or a.startswith("-") or a.startswith("/"):
            continue
        name = a.replace("/", "\\").rsplit("\\", 1)[-1]
        if name.lower().endswith(".exe"):
            continue
        return name
    return ""


def list_mpv():
    """当前在跑的 mpv 进程，带窗口标题。

    按"有窗口的优先、线程多的优先"排序：用户几乎总是想采那个正在播的实例。
    """
    out = []
    for p in psutil.process_iter(["pid", "name", "num_threads"]):
        try:
            info = p.info
            if _base_name(info.get("name")) not in MPV_NAMES:
                continue
            pid = int(info["pid"])
            if pid == psutil.Process().pid:     # 自己（万一被重命名）不算
                continue
            title = window_title(pid) or _cmdline_title(pid)
            out.append({
                "pid": pid,
                "name": info.get("name") or "mpv.exe",
                "title": title,
                "threads": info.get("num_threads") or 0,
            })
        except (psutil.NoSuchProcess, psutil.AccessDenied):
            continue
    out.sort(key=lambda d: (not d["title"], -d["threads"]))
    return out


def label(p):
    """选择器里的一行：mpv[标题]，没标题就 mpv[pid]。"""
    title = p.get("title") or ("pid %d" % p["pid"])
    return "mpv[%s]" % title


def is_alive(pid):
    try:
        return psutil.pid_exists(pid) and psutil.Process(pid).is_running()
    except (psutil.NoSuchProcess, psutil.AccessDenied):
        return False
