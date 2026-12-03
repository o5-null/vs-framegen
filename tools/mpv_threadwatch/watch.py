"""
线程占用采样 + 时间线图。

用法：
  # 附着到正在跑的 mpv
  python tools/mpv_threadwatch/watch.py --pid 12345 -t 10

  # 自己拉起 mpv（后面所有参数原样传给它）
  python tools/mpv_threadwatch/watch.py -t 10 -- mpv.exe video.mkv --hwdec=d3d11va

  # 进程名自动找
  python tools/mpv_threadwatch/watch.py --process mpv.exe -t 8

产物（默认到 tools/mpv_threadwatch/out/）：
  threads.png   每线程一条泳道的时间线 + 总并行度曲线 + 累计 CPU 时间条形图
  threads.json  原始数据（每格每线程的占用率），可以再喂给别的脚本
"""

import argparse
import json
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from sampler import Sampler, merge_anonymous  # noqa: E402

import lanes_model  # noqa: E402
import metrics_gpu  # noqa: E402
import metrics_rows  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
OUT_DIR = os.path.join(HERE, "out")


def find_pid_by_name(name):
    """用 tasklist 找唯一进程；比 psutil 少一个依赖。"""
    out = subprocess.run(["tasklist", "/FO", "CSV", "/NH"],
                         capture_output=True, text=True, errors="replace").stdout
    hits = []
    want = name.lower()
    for line in out.splitlines():
        parts = [p.strip('"') for p in line.split('","')]
        if len(parts) < 2:
            continue
        if parts[0].lower() == want:
            hits.append(int(parts[1]))
    if not hits:
        raise SystemExit(f"找不到进程 {name}")
    if len(hits) > 1:
        raise SystemExit(f"{name} 有多个实例 {hits}，请用 --pid 指定")
    return hits[0]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pid", type=int)
    ap.add_argument("--process", help="按可执行文件名查 pid，如 mpv.exe")
    ap.add_argument("-t", "--seconds", type=float, default=8.0)
    ap.add_argument("-i", "--interval", type=float, default=10.0, help="采样间隔 ms")
    ap.add_argument("--warmup", type=float, default=0.0,
                    help="先等 N 秒再开始采样，避开进程启动期的一次性开销")
    ap.add_argument("--state-period", type=float, default=None,
                    help="状态/切换数快照周期 ms（默认 max(50, 5×间隔)）")
    ap.add_argument("--trace-pipe", default=None,
                    help="监听插件打点的命名管道名（默认 mpv_threadwatch）；"
                         "插件需设 VDLSSG_TRACE=1 或同名值")
    ap.add_argument("--no-trace", action="store_true", help="不监听插件打点")
    ap.add_argument("-o", "--out", default=os.path.join(OUT_DIR, "threads.png"))
    ap.add_argument("--json", dest="json_out",
                    default=os.path.join(OUT_DIR, "threads.json"))
    ap.add_argument("--title", default="mpv threads")
    ap.add_argument("--csv", dest="csv_out",
                    default=os.path.join(OUT_DIR, "threads.csv"))
    ap.add_argument("--html", dest="html_out",
                    default=os.path.join(OUT_DIR, "threads.html"))
    ap.add_argument("--no-png", action="store_true", help="只出 HTML / 数据")
    ap.add_argument("--merge-anon", action="store_true", default=True,
                    help="把无名字的碎线程合并成一条泳道（默认开）")
    ap.add_argument("--no-merge-anon", dest="merge_anon", action="store_false")
    ap.add_argument("--merge-parallel", action="store_true",
                    help="同一类打点按并行度拆行（合并后有几条泳道 = 同时几路在跑）")
    ap.add_argument("--no-gpu", action="store_true",
                    help="不跑 nvidia-smi dmon（默认有 N 卡就采 GPU/显存/PCIe）")
    ap.add_argument("cmd", nargs="*", help="-- 之后是 mpv 命令")
    args = ap.parse_args()

    child = None
    # 打点管道要先建好，插件才有地方连（否则它要惰性重试一会儿才接上）
    tracer = None
    if not args.no_trace:
        from vgtrace import TracePipe
        tracer = TracePipe(args.trace_pipe or "mpv_threadwatch").start()

    if args.cmd:
        cmd = args.cmd[1:] if args.cmd and args.cmd[0] == "--" else args.cmd
        print(f"启动：{' '.join(cmd)}")
        child = subprocess.Popen(cmd)
        pid = child.pid
    elif args.pid:
        pid = args.pid
    elif args.process:
        pid = find_pid_by_name(args.process)
    else:
        raise SystemExit("需要 --pid / --process / -- <命令> 三者之一")

    if args.warmup > 0:
        print(f"预热 {args.warmup:.1f}s，避开启动期一次性开销 …")
        deadline = time.time() + args.warmup
        while time.time() < deadline:
            if child is not None and child.poll() is not None:
                raise SystemExit("mpv 在预热期间退出")
            time.sleep(0.2)

    # 预热期间插件可能已经在发事件（尤其是盯着已在跑的 mpv），采样起点必须重新对齐
    if tracer is not None:
        tracer.clear()
    # GPU / 显存 / PCIe 也是普通泳道，有 nvidia-smi 就一并采
    gpu = None
    if not args.no_gpu:
        if metrics_gpu.available():
            gpu = metrics_gpu.DmonSampler()
            gpu.start()
    proc_stats = None
    s = Sampler(pid, args.interval, args.state_period).prepare()
    try:
        import metrics_win
        proc_stats = metrics_win.ProcStats(pid)
    except Exception:                            # noqa: BLE001
        proc_stats = None
    print(f"pid={pid}  TSC={s.ticks_per_ns:.4f} ticks/ns  "
          f"线程数={len(s.tracks)}  状态周期={s.state_period_ms:.0f} ms")
    print(f"按 {args.interval:.0f} ms 采样 {args.seconds:.1f}s …")

    start_wall = time.time()
    # 逐格推进，顺带把进程 CPU/内存 与 GPU 指标也采下来（和 GUI 同一套逻辑）
    metric_tracks = {}                 # name -> 行（track 逐次累积）
    gpu_metric_rows = []
    last_metric = 0.0
    last_proc = time.perf_counter()
    for _ in range(max(1, int(args.seconds * 1000 / max(1.0, args.interval)))):
        s.step()
        now = time.perf_counter()
        if now - last_metric > 0.2:
            last_metric = now
            step = None
            if proc_stats is not None:
                # 用两次采样的真实间隔算 CPU 占比；用名义 -i 会把占用率放大十几倍
                delta_ms = max(1.0, (now - last_proc) * 1000.0)
                last_proc = now
                try:
                    step = proc_stats.step(delta_ms)
                except Exception:                # noqa: BLE001
                    step = None
            if step:
                # 横坐标用实测墙钟：dt 是每格真实耗时，名义间隔会漂
                for row in metrics_rows.proc_rows(step, round(sum(s.dt_ms), 1)):
                    old = metric_tracks.get(row["name"])
                    if old is None:
                        metric_tracks[row["name"]] = row
                    else:
                        old["track"].extend(row["track"])
            if gpu is not None:
                try:
                    gt = gpu.tracks()
                except Exception:                # noqa: BLE001
                    gt = {}
                gpu_metric_rows = metrics_rows.gpu_rows(gt)
        time.sleep(max(0.0, args.interval / 1000.0))
    wall = time.time() - start_wall
    s.close()
    if proc_stats is not None:
        proc_stats.close()
    if gpu is not None:
        gpu.stop()

    if child is not None and child.poll() is None:
        print("采样结束，mpv 仍在运行；如需关闭请手动处理（pid=%d）" % pid)

    summary = s.summary()
    summary["wall_seconds_observed"] = wall
    summary["started_at"] = start_wall
    if tracer is not None:
        tr = tracer.summary(epoch_ns=s.t_start_ns)
        summary["trace"] = tr
        tracer.close()
        print()
        from vgtrace import report
        print(report(tr))
    if args.merge_anon:
        summary["lanes"] = merge_anonymous(summary["lanes"], summary["wall_ms"])
    tot = sum(l["total_busy_ms"] for l in summary["lanes"]) or 1
    summary["cores"] = tot / summary["wall_ms"] if summary["wall_ms"] else 0.0
    summary["metrics"] = list(metric_tracks.values()) + gpu_metric_rows
    summary["groups"] = list(lanes_model.DEFAULT_ORDER)

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.json_out, "w", encoding="utf-8") as f:
        json.dump(summary, f, ensure_ascii=False)
    with open(args.csv_out, "w", encoding="utf-8") as f:
        f.write("tid,name,total_busy_ms," +
                ",".join(f"s{i}" for i in range(summary["samples"])) + "\n")
        for l in summary["lanes"]:
            f.write(f"{l['tid']},{l['name']},{l['total_busy_ms']:.2f}," +
                    ",".join(f"{x:.3f}" for x in l["util"]) + "\n")

    print(f"\n并行度均值 {summary['cores']:.2f} 核；"
          f"{summary['samples']} 格 × {summary['interval_ms']:.0f} ms")
    print(f"{'线程':<22}{'累计CPU':>9}{'占比':>8}")
    tot = sum(l["total_busy_ms"] for l in summary["lanes"]) or 1
    for l in summary["lanes"][:20]:
        print(f"{l['name'][:20]:<22}{l['total_busy_ms'] / 1000:8.2f}s"
              f"{l['total_busy_ms'] / tot * 100:7.1f}%")

    try:
        from render import plot
        out = plot(summary, args.out, args.title)
        print(f"\n图：{out}")
    except ImportError as e:
        print(f"画图失败（缺 matplotlib？）：{e}")

    try:
        from render_html import render
        h = render(summary, args.html_out, args.title)
        print(f"交互时间线：{h}")
    except Exception as e:
        print(f"HTML 生成失败：{e}")

    print(f"数据：{args.json_out}\n      {args.csv_out}")


if __name__ == "__main__":
    main()
