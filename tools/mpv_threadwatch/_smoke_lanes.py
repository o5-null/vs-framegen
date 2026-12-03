"""冒烟：用假数据跑一遍 lanes_model + render_html，确认新泳道模型与页面能出图。"""
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import lanes_model
import render_html


def fake_trace():
    """模拟一次 mpv 播 10 秒：原生滤镜每对 ~16 ms、VS 生成稀疏、两条瞬时判定。"""
    ev_pop, ev_wait, ev_gen, ev_cut = [], [], [], []
    n = 0
    for k in range(300):
        t = k * 33.3
        ev_pop.append({"t_ms": t, "dur_ms": 12.5})
        ev_wait.append({"t_ms": t + 9.0, "dur_ms": 3.0})
        if k % 2 == 0:
            ev_gen.append({"t_ms": t + 2.0, "dur_ms": 20.0})
        if k % 25 == 0:
            ev_cut.append({"t_ms": t, "dur_ms": 0, "args": {"n": n, "by": "ext", "next": 0.3, "prev": 0.1}})
        n += 2
    return {"lanes": [
        {"name": "pop", "cat": "pk", "count": len(ev_pop), "median_ms": 12.5,
         "instant": False, "events": ev_pop},
        {"name": "wait", "cat": "pk", "count": len(ev_wait), "median_ms": 3.0,
         "instant": False, "events": ev_wait},
        {"name": "generate", "cat": "vfg", "count": len(ev_gen), "median_ms": 20.0,
         "instant": False, "events": ev_gen},
        {"name": "cut", "cat": "vfg", "count": len(ev_cut), "median_ms": 0.0,
         "instant": True, "events": ev_cut},
    ]}


def fake_summary():
    samples, dt = 300, [33.3] * 300
    lanes = []
    for tid, name in ((100, "vo"), (200, "worker 1"), (300, "worker 2")):
        util = [0.7 if (i + tid) % 3 else 0.1 for i in range(samples)]
        lanes.append({
            "tid": tid, "name": name, "total_busy_ms": sum(u * d for u, d in zip(util, dt)),
            "total_ctx": 1200, "util": util,
            "state": ["RUNNING" if u > 0.3 else "WAITING" for u in util],
            "wait": ["n/a"] * samples, "ctx": [4.0] * samples,
            "anon_count": 0, "anon_peak_cores": 0.0, "wait_profile": {"n/a": 1.0},
        })
    metrics = [
        {"name": "帧间隔", "cat": "mpv", "unit": "ms", "group": "codec",
         "info": "h264  23.98 fps", "track": [[i * 1000, 41.7 + (i % 3) * 0.4] for i in range(10)]},
        {"name": "SM 利用率", "cat": "gpu", "unit": "%", "group": "metric",
         "track": [[i * 1000, 40 + (i % 7) * 5] for i in range(10)]},
        {"name": "显存占用", "cat": "gpu", "unit": "MiB", "group": "metric",
         "track": [[i * 1000, 8800 + i * 3] for i in range(10)]},
        {"name": "PCIe 读", "cat": "pcie", "unit": "MB/s", "group": "metric",
         "track": [[i * 1000, 200 + i * 30] for i in range(10)]},
    ]
    return {
        "pid": 4242, "samples": samples, "interval_ms": 33.3, "dt": dt,
        "wall_ms": sum(dt), "ticks_per_ns": 3.2, "cores": 1.9,
        "lanes": lanes, "trace": fake_trace(), "metrics": metrics,
    }


def main():
    out_dir = os.path.join(HERE, "out")
    os.makedirs(out_dir, exist_ok=True)
    summ = fake_summary()
    html = render_html.render(summ, os.path.join(out_dir, "smoke.html"),
                             "mpv threadwatch · 冒烟", merge_parallel=True)
    data = json.loads(open(html, encoding="utf-8").read().split("const DATA = ", 1)[1]
                      .split(";\n", 1)[0])
    print("html:", html, os.path.getsize(html), "bytes")
    print("groups:", data["groups"])
    print("trace:", [(r["name"], r["group"], r["count"]) for r in data["trace"]])
    print("metrics:", [(r["name"], r["unit"], len(r["track"])) for r in data["metrics"]])


if __name__ == "__main__":
    main()
