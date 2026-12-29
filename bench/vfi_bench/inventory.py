"""组件盘点：列出统一框架纳管的全部测试组件及其可用性。"""
from __future__ import annotations

from pathlib import Path

from .config import Settings, get_settings

# group -> [(组件名, 来源路径, 说明, 检查函数)]
COMPONENTS = [
    # ---------------- 吞吐：理论性能 ----------------
    ("吞吐·理论·VS 端到端", "vk-interop/test/perf_ab.py", "VS 进程内端到端生成吞吐（引擎+GPU 驻留+回读，PEAK 同款）", "perf_ab"),
    ("吞吐·理论·原始传输", "vk-interop/test/gpu_xfer_4k.py", "纯上传/下载/拷贝带宽（upload/download/blur 分段）", "perf_transfer"),
    ("吞吐·理论·VFG 深调", "vs-fg/docs/performance.md", "VFG 8ms/帧逐段拆解、tee_batch、prompt 等调参验证", "doc"),
    ("吞吐·理论·规划模型", "docs/interp-fps-budget.md", "插帧输出 fps 上限/单帧成本估算 + 10x 预算目标", "doc"),
    # ---------------- 吞吐：mpv 实际 ----------------
    ("吞吐·mpv 端到端", "work/perf_wall.py", "mpv.com --frames 两段墙钟差测 out_fps（去启动/预热）", "perf_wall"),
    ("吞吐·mpv lua 探针", "work/k7-vs-speed-test.py", "mpv_filter_bench.lua 稳定帧率探针（PLAIN/VS/playkit 三方对比）", "lua_probe"),
    ("吞吐·mpv 实际（内建）", "bench/vfi_bench/throughput_mpv.py", "统一 mpv 实际吞吐：plain/vs/playkit 三车道，多包多档位", "builtin"),
    ("吞吐·理论（内建）", "bench/vfi_bench/throughput_theory.py", "统一理论吞吐：perf_ab/transfer/engine/bench8 归纳", "builtin"),
    ("吞吐·A/B 批量计划", "bench/vfi_bench/batch.py", "按 JSON 计划批量执行 throughput（--env/--repeat/--var）并自动生成 compare.md", "builtin"),
    # ---------------- 质量 ----------------
    ("质量·VMAF/PSNR/SSIM", "bench/src/metrics.py", "libvmaf 三项指标 + MAE + 锐度（cv2/numpy）", "bench_metrics"),
    ("质量·生成帧评估", "bench/vfi_bench/quality.py", "统一生成帧质量评估（bench8 引擎帧 / 目录对比 / 合成窗口）", "builtin"),
    ("质量·合成自检用例", "bench/vfi_bench/workers/vs_engine_run.py", "固定底图窗口插帧 vs 线性混合基线（PSNR/MAE，离线可重复）", "worker"),
    # ---------------- 准确度 ----------------
    ("准确度·固定输入回归", "test/suite/cases/test_70_vdlssg.py", "pytest 套件：帧数/属性/mpv 链路/颜色/时间轴等自动判定", "suite"),
    ("准确度·固定输入（内建）", "bench/vfi_bench/accuracy.py", "固定 raw 回归 + 确定性（双跑 hash）+ hash 对比 + 插件格式解耦", "builtin"),
    ("准确度·格式解耦矩阵", "vk-interop/test/perf_fmt.py", "像素格式 N 种设置下推理不崩、输出与 N 无关（hash 对比）", "perf_fmt"),
    ("准确度·注册/加载自检", "vk-interop/test/plugins_load.py", "插件加载、GPU 节点契约探测", "plugins_load"),
    # ---------------- 基准测试 ----------------
    ("基准·8 引擎全量", "bench/src/run_throughput.py", "8 引擎 × 多分辨率吞吐（bench/results/throughput.json）", "bench_run"),
    ("基准·质量评估", "bench/src/run_quality.py", "各引擎 19 帧质量评估（bench/results/quality.json）", "bench_run"),
    ("基准·图表", "bench/src/make_charts.py", "bench/results/charts/ 图表生成", "bench_run"),
    ("基准·RIFE ONNX", "bench/src/make_pv_compare.py", "A-1 PV(RIFE) 对比（需模型/pv_ONNX）", "bench_assets"),
    ("基准·镜像（内建）", "bench/vfi_bench/benchmark.py", "统一调用既有 bench 流程并归档产物", "builtin"),
    # ---------------- 性能分析 ----------------
    ("分析·GPU 采样", "bench/vfi_bench/analysis.py", "nvidia-smi 采样利用率/显存/功耗/时钟 + 汇总统计", "builtin"),
    ("分析·Nsight Systems", "_scratch/.../nsys_analyze.py", "nsys profile + cuda_api_sum/cuda_gpu_kern_sum 统计", "nsys"),
    ("分析·线程流水线", "tools/mpv_threadwatch/watch.py", "mpv 帧流水线/线程等待巡检（PNG/JSON/HTML）", "threadwatch"),
    ("分析·结果对比", "bench/vfi_bench/analysis.py", "两次测试 result.json 指标 delta/百分比对比", "builtin"),
]


def check_component(key: str, s: Settings) -> tuple[bool, str]:
    if key == "builtin":
        return True, "ready"
    if key == "doc":
        return True, "doc"
    if key == "perf_ab":
        p = s.root / "vk-interop" / "test" / "perf_ab.py"
        ok = p.exists() and s.python_vs is not None
        return ok, ("ready" if ok else f"missing {'script' if not p.exists() else 'python_vs'}")
    if key == "perf_transfer":
        p = s.root / "vk-interop" / "test" / "gpu_xfer_4k.py"
        ok = p.exists() and s.python_vs is not None and s.ffmpeg_vs is not None
        return ok, ("ready" if ok else "missing script/python_vs/ffmpeg_vs")
    if key == "perf_wall":
        return (s.root / "work" / "perf_wall.py").exists(), "ready (需 mpv)"
    if key == "lua_probe":
        return (s.root / "work" / "k7-vs-speed-test.py").exists(), "ready (需 mpv)"
    if key == "bench_metrics":
        p = s.root / "bench" / "src" / "metrics.py"
        ok = p.exists() and s.python_bench is not None and s.ffmpeg is not None
        return ok, ("ready" if ok else "missing python_bench/ffmpeg")
    if key == "bench_run":
        p = s.root / "bench" / "src"
        ok = p.exists() and s.python_bench is not None
        return ok, ("ready" if ok else "missing python_bench")
    if key == "bench_assets":
        p = s.root / "bench" / "src" / "make_pv_compare.py"
        return p.exists(), "ready (资产按需检查)"
    if key == "worker":
        p = s.root / "bench" / "vfi_bench" / "workers" / "vs_engine_run.py"
        return p.exists() and s.python_vs is not None, ("ready" if p.exists() else "missing")
    if key == "suite":
        p = s.root / "test" / "suite" / "cases" / "test_00_env.py"
        ok = p.exists() and s.python_vs is not None
        return ok, ("ready" if ok else "missing suite")
    if key == "perf_fmt":
        p = s.root / "vk-interop" / "test" / "perf_fmt.py"
        ok = p.exists() and s.python_vs is not None and s.ffmpeg_vs is not None
        return ok, ("ready" if ok else "missing python_vs/ffmpeg_vs")
    if key == "plugins_load":
        p = s.root / "vk-interop" / "test" / "plugins_load.py"
        return p.exists(), ("ready" if p.exists() else "missing")
    if key == "nsys":
        return s.nsys is not None, ("ready" if s.nsys else "missing nsys")
    if key == "threadwatch":
        p = s.root / "tools" / "mpv_threadwatch" / "watch.py"
        ok = p.exists() and s.python_vs is not None
        return ok, ("ready" if ok else "missing")
    return False, "unknown"


def run(args, run):
    s = get_settings()
    data = s.env_report()
    run.params = {"action": "inventory"}
    run.add_case("env", status="ok" if data["python_vs"] != "missing" and data["ffmpeg"] != "missing" else "warn",
                 metrics={k: v for k, v in data.items() if isinstance(v, (bool, str))},
                 details=data)
    for name, source, desc, key in COMPONENTS:
        ok, state = check_component(key, s)
        run.add_case(name, status="ok" if ok else "warn",
                     metrics={"state": state},
                     details={"source": source, "desc": desc})
    run.add_note("状态含义：ok=就绪，warn=缺依赖/缺资产（查看 details.state）。")
    return run.finish()
