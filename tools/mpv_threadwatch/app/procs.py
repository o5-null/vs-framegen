"""枚举可采样的进程。

只做一件事：给"目标进程"面板提供一份列表（名字、pid、线程数、CPU 占用）。
用 psutil，比 tasklist 少解析、还能直接拿到线程数。
"""

import psutil


def list_processes(min_threads=1):
    """按 CPU 占用降序返回进程列表；没权限的进程跳过。"""
    out = []
    for p in psutil.process_iter(["pid", "name", "num_threads", "cpu_percent"]):
        try:
            info = p.info
            n = info.get("num_threads") or 0
            if n < min_threads:
                continue
            out.append({
                "pid": info["pid"],
                "name": info.get("name") or "?",
                # 第一次调用 cpu_percent 必然返回 0，这里只是给个体量参考
                "threads": n,
                "cpu": info.get("cpu_percent") or 0.0,
            })
        except (psutil.NoSuchProcess, psutil.AccessDenied):
            continue
    out.sort(key=lambda d: (-d["threads"], d["name"].lower()))
    return out


def is_alive(pid):
    try:
        return psutil.pid_exists(pid) and psutil.Process(pid).is_running()
    except (psutil.NoSuchProcess, psutil.AccessDenied):
        return False
