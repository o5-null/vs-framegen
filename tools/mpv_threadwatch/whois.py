"""
线程归属合并视图：把采样器拿到的线程名 + 入口地址所属模块合到一起。

动机：mpv 里大量线程没有 SetThreadDescription（尤其 ffmpeg / GLib / NVIDIA
驱动起的线程），只看名字只能是 "tid 12345"，无法判断是谁创建的。
Windows 上 NtQuerySystemInformation 的 StartAddress 恒为 0，必须用
NtQueryInformationThread(ThreadQuerySetWin32StartAddress) 逐个取，
再映射到 EnumProcessModulesEx 的模块区间 —— 这里把两步合起来出结论。

用法：
    python whois.py --pid 12345
    python whois.py -- <mpv 命令...>
"""

import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import _whois3 as w3          # 模块枚举 + 单线程入口地址
import ntquery


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pid", type=int)
    ap.add_argument("--process", help="按 exe 名找 pid")
    ap.add_argument("cmd", nargs="*")
    args = ap.parse_args()

    import subprocess
    child = None
    if args.cmd:
        cmd = args.cmd[1:] if args.cmd[0] == "--" else args.cmd
        child = subprocess.Popen(cmd)
        pid = child.pid
        import time
        time.sleep(1.5)          # 等线程起来
    elif args.pid:
        pid = args.pid
    elif args.process:
        from watch import find_pid_by_name
        pid = find_pid_by_name(args.process)
    else:
        raise SystemExit("需要 --pid / --process / -- <命令>")

    mods = w3.list_modules(pid)
    snaps = ntquery.snapshot_threads(pid)

    rows = []
    for tid, s in snaps.items():
        addr = w3.thread_start_address(tid)
        cpu = (s["kernel_us"] + s["user_us"]) / 1e6
        rows.append((cpu, tid, addr, s))
    rows.sort(reverse=True)

    print(f"pid={pid}  线程数={len(rows)}")
    print(f"{'CPU(s)':>7}  {'tid':>7}  {'所属模块':<32} {'状态':<8} {'等待原因':<18} ctx")
    for cpu, tid, addr, s in rows:
        mod = w3.owner_module(addr, mods) if addr else "打不开"
        print(f"{cpu:7.3f}  {tid:>7}  {mod:<32} {s['state_name']:<8} "
              f"{s['wait_name']:<18} {s['ctx']}")

    if child is not None and child.poll() is None:
        child.terminate()


if __name__ == "__main__":
    main()
