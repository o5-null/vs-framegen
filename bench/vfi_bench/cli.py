"""vfi-bench 命令行入口。"""
from __future__ import annotations

import argparse
import shlex
import sys
import traceback

from . import __version__
from . import accuracy, analysis, batch, benchmark, inventory, quality, throughput_mpv, throughput_theory
from .result import Run


def _csv(v):
    if v is None:
        return None
    if isinstance(v, (list, tuple)):
        return [str(x) for x in v]
    return [x.strip() for x in str(v).split(",") if x.strip()]


def _env_item(s: str):
    """解析 --env KEY=VALUE；KEY= 表示清除该变量。"""
    if "=" not in s:
        raise argparse.ArgumentTypeError("--env 需要 KEY=VALUE 格式")
    k, v = s.split("=", 1)
    k = k.strip()
    if not k:
        raise argparse.ArgumentTypeError("--env 的 KEY 不能为空")
    return (k, None if v == "" else v)


def _env_overrides(items):
    return dict(items or [])


def _add_common(p):
    p.add_argument("--tag", default="", help="运行标签（写入 id/结果）")
    p.add_argument("--out-dir", default=None, help="输出目录（默认 bench/out/<时间>_<套件>）")


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="vfi.py",
        description="vfi-bench：统一性能 / 吞吐 / 质量 / 准确度 / 基准测试 / 性能分析框架",
    )
    parser.add_argument("--version", action="version", version=f"vfi-bench {__version__}")
    sub = parser.add_subparsers(dest="cmd", required=True)

    # ---------------- inventory
    p = sub.add_parser("inventory", help="列出纳管的全部测试组件及可用性")
    _add_common(p)

    # ---------------- throughput
    p = sub.add_parser("throughput", help="吞吐测试：理论性能（VS 进程内）+ mpv 实际性能")
    _add_common(p)
    p.add_argument("--mode", choices=["theory", "mpv", "both"], default="both")
    # 理论吞吐
    p.add_argument("--backend", choices=["vs", "transfer", "all"], default="vs", help="理论吞吐后端")
    p.add_argument("--engines", default="vdlssg,vvfg", help="理论吞吐引擎（逗号分隔：vdlssg,vvfg,vxessfg）")
    p.add_argument("--paths", default="cpu,gpu", help="理论吞吐路径（逗号分隔：cpu,gpu）")
    p.add_argument("--frames", type=int, default=30, help="理论吞吐源帧数")
    p.add_argument("--w", type=int, default=None, help="理论吞吐源宽（默认 perf_ab 1920x816）")
    p.add_argument("--h", type=int, default=None)
    p.add_argument("--clip", default=None, help="测试片：键名(1080p/720p/2k/4k) 或文件路径")
    p.add_argument("--start", type=float, default=0.0, help="理论吞吐起播秒")
    p.add_argument("--lanes", type=int, default=None, help="理论 vvfg lanes 参数")
    p.add_argument("--log-split", action="store_true", help="理论：打开插件逐帧日志并解析 eval/up/rb/gpu")
    p.add_argument("--steady-seconds", type=float, default=20.0,
                   help="理论吞吐采样时长（秒，默认20，从首帧起算含预热；0=perf_ab 按 --frames 短跑）")
    p.add_argument("--plugins-dir", default=None,
                   help="理论吞吐插件目录（默认 vs-fg/bin；可指向旧发布/其它构建对比）")
    p.add_argument("--env", action="append", default=[], type=_env_item, metavar="KEY=VALUE",
                   help="子进程环境变量覆盖（可重复；如 VFG_MODE=1、VVFG_CADENCE=0；KEY= 表示清除）")
    p.add_argument("--pix", choices=["yuv8", "yuv10"], default="yuv8",
                   help="稳态理论吞吐输入位深（yuv8/yuv10）")
    p.add_argument("--repeat", type=int, default=1, help="每用例重复轮数（短跑与稳态均生效，结果带 .rN 后缀）")
    p.add_argument("--transfer-size", default="3840x2160", help="传输测试尺寸 WxH")
    p.add_argument("--transfer-frames", type=int, default=12)
    p.add_argument("--transfer-start", type=float, default=10.0)
    p.add_argument("--transfer-clip", default=None)
    # mpv 实际吞吐
    p.add_argument("--method", choices=["wall", "lua"], default="lua",
                   help="mpv 测量方法：lua 100ms 采样探针（默认）/wall 墙钟差")
    p.add_argument("--mpv-seconds", type=float, default=20.0,
                   help="mpv lua 观察时长（秒，从播放开始含预热段，默认20）")
    p.add_argument("--packages", default="dev", help="测试包（逗号分隔：dev,resident 或路径）")
    p.add_argument("--mpv-engines", default="vvfg", help="mpv 实际吞吐引擎（逗号分隔）")
    p.add_argument("--mpv-lanes", default="vs", help="mpv 车道（逗号分隔：plain,vs,playkit）")
    p.add_argument("--res", default="1080p", help="mpv 分辨率档位（逗号分隔：720p,1080p,2k,4k,original）")
    p.add_argument("--multi", type=int, default=2, help="倍率（理论默认，也是 mpv 默认）")
    p.add_argument("--mpv-multi", default=None, help="mpv 倍率列表（覆盖 --multi，如 2,4）")
    p.add_argument("--profile", choices=["auto", "d3d11", "resident"], default="auto", help="mpv 档位配置探测")
    p.add_argument("--warm-frames", type=int, default=30, help="mpv 预热输出帧数")
    p.add_argument("--meas-frames", type=int, default=600, help="mpv 测量输出帧数")
    p.add_argument("--timeout", type=float, default=600, help="单次外部命令超时秒")
    p.add_argument("--vpy-log", action="store_true", help="打开 vpy 引擎插件日志（<NS>_LOG=1）")
    p.add_argument("--playkit-log", action="store_true", help="playkit 滤镜 log=yes")
    p.add_argument("--playkit-debug", action="store_true", help="playkit 滤镜 PLAYKIT_DEBUG=0x2")
    p.add_argument("--script", default=None, help="自定义 vpy 脚本（相对包目录或绝对路径）")
    p.add_argument("--mpv-args", default="", help="追加 mpv 参数（shell 引号语法）")

    # ---------------- quality
    p = sub.add_parser("quality", help="插帧质量：bench8 引擎帧 / 目录对比 / 合成窗口自检")
    _add_common(p)
    p.add_argument("--mode", choices=["dirs", "bench8", "synth"], default="bench8")
    p.add_argument("--dist", default=None, help="mode=dirs：生成帧目录")
    p.add_argument("--ref", default=None, help="mode=dirs：参考帧目录")
    p.add_argument("--name", default="", help="mode=dirs 名称")
    p.add_argument("--engines", default=None, help="mode=bench8 引擎过滤（逗号分隔）")
    p.add_argument("--synth-engines", default="vvfg", help="mode=synth 引擎（逗号分隔）")
    p.add_argument("--size", default="1280x720", help="mode=synth 窗口尺寸 WxH")
    p.add_argument("--frames", type=int, default=6, help="mode=synth 源帧数")
    p.add_argument("--step", type=int, default=8, help="mode=synth 相邻源帧平移像素（须被 multi 整除）")
    p.add_argument("--multi", type=int, default=2)
    p.add_argument("--still", default=None, help="mode=synth 底图（默认 测试数据/1080p/0001.png）")
    p.add_argument("--x0", type=int, default=200)
    p.add_argument("--y0", type=int, default=120)
    p.add_argument("--timeout", type=float, default=300)

    # ---------------- accuracy
    p = sub.add_parser("accuracy", help="准确度：逐像素对比 / 确定性 / hash 回归 / 像素格式矩阵")
    _add_common(p)
    p.add_argument("--mode", choices=["rawdiff", "hash", "determinism", "format"], default="rawdiff")
    p.add_argument("--a", default=None, help="rawdiff/hash 文件 A")
    p.add_argument("--b", default=None, help="rawdiff/hash 文件 B")
    p.add_argument("--width", type=int, default=None)
    p.add_argument("--height", type=int, default=None)
    p.add_argument("--raw-format", dest="raw_format", choices=["yuv420p8", "yuv420p10le", "rgb24"], default="yuv420p8")
    p.add_argument("--tolerance", type=int, default=0, help="rawdiff：样本差超过该值计为不一致")
    p.add_argument("--frames", type=int, default=6)
    p.add_argument("--multi", type=int, default=2)
    p.add_argument("--engine", default="vvfg")
    p.add_argument("--path", default="cpu")
    p.add_argument("--engines", default=None)
    p.add_argument("--paths", default=None)
    p.add_argument("--formats", default=None, help="format 模式格式档位（逗号分隔；默认全部）")
    p.add_argument("--pipeline", type=int, default=1)
    p.add_argument("--w", type=int, default=None)
    p.add_argument("--h", type=int, default=None)
    p.add_argument("--clip", default=None)
    p.add_argument("--start", type=float, default=1.0)
    p.add_argument("--timeout", type=float, default=600)

    # ---------------- analysis
    p = sub.add_parser("analysis", help="性能分析：GPU 采样 / nsys / threadwatch / 结果对比")
    _add_common(p)
    p.add_argument("--action", choices=["gpu-sample", "nsys", "threadwatch", "compare"], required=True)
    p.add_argument("--out-name", default=None)
    p.add_argument("--interval", type=float, default=100.0, help="gpu-sample 采样间隔 ms；threadwatch 采样间隔 s")
    p.add_argument("--seconds", type=float, default=8.0, help="threadwatch 持续时间 s")
    p.add_argument("--warmup", type=float, default=2.0, help="threadwatch 预热 s")
    p.add_argument("--title", default=None, help="threadwatch 标题")
    p.add_argument("--timeout", type=float, default=None)
    p.add_argument("--a", default=None, help="compare：result.json 或结果目录 A")
    p.add_argument("--b", default=None, help="compare：result.json 或结果目录 B")
    p.add_argument("wrap_cmd", nargs=argparse.REMAINDER, help="gpu-sample/nsys/threadwatch 包裹的命令（写在 -- 之后）")

    # ---------------- batch
    p = sub.add_parser("batch", help="batch：按 JSON 计划批量跑 throughput 并自动生成 A/B 对比")
    _add_common(p)
    p.add_argument("--plan", required=True, help="计划 JSON 路径（见 bench/plans/VFI_BENCH.md）")
    p.add_argument("--var", action="append", default=[], type=_env_item, metavar="KEY=VALUE",
                   help="覆盖计划 vars 中的变量（可重复，如 --var old=D:/old/vs-plugins）")
    p.add_argument("--dry-run", action="store_true", help="只解析并打印每条子命令，不执行")
    p.add_argument("--timeout", type=float, default=7200, help="单个子运行超时秒（默认 7200）")

    # ---------------- benchmark
    p = sub.add_parser("benchmark", help="benchmark：调用 bench/src 既有 8 引擎基准流程")
    _add_common(p)
    p.add_argument("--what", choices=["throughput", "quality", "metrics", "charts", "compare", "pv_compare", "all", "status"],
                   default="status")
    p.add_argument("--engines", default=None, help="bench 引擎过滤（如 vfg,dlssg,xess）")
    p.add_argument("--res", default=None, help="throughput 分辨率（如 1080p,4k）")
    p.add_argument("--force", action="store_true")
    p.add_argument("--timeout", type=float, default=3600)
    return parser


def _print_result(payload: dict, outdir):
    print(f"\n== vfi-bench · {payload.get('suite')} ==")
    print(f"结果目录: {outdir}")
    print(f"摘要: {outdir / 'summary.md'}")
    print(f"JSON: {outdir / 'result.json'}")
    n_ok = sum(1 for c in payload["cases"] if c["status"] == "ok")
    n_warn = sum(1 for c in payload["cases"] if c["status"] == "warn")
    n_err = sum(1 for c in payload["cases"] if c["status"] == "error")
    print(f"用例: {len(payload['cases'])} (ok={n_ok}, warn={n_warn}, error={n_err})，耗时 {payload['elapsed_s']:.1f}s")
    for c in payload["cases"]:
        mark = {"ok": "[ok]  ", "warn": "[warn]", "error": "[ERR] "}.get(c["status"], c["status"])
        metrics = "; ".join(f"{k}={v}" for k, v in (c.get("metrics") or {}).items())
        line = f"{mark} {c['name']}" + (f"  {metrics}" if metrics else "")
        if c.get("error"):
            line += f"  ERROR: {str(c['error']).splitlines()[0][:240]}"
        print(line)
    return n_err


def main(argv=None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    suite = args.cmd
    run_obj = Run(suite, tag=getattr(args, "tag", ""), out_dir=getattr(args, "out_dir", None))
    try:
        if suite == "inventory":
            payload, outdir = inventory.run(args, run_obj)
        elif suite == "throughput":
            theory_ns = argparse.Namespace(**vars(args))
            theory_ns.engines = _csv(args.engines)
            theory_ns.paths = _csv(args.paths)
            env_over = _env_overrides(args.env)
            theory_ns.env_overrides = env_over
            mpv_ns = argparse.Namespace(**vars(args))
            mpv_ns.engines = _csv(args.mpv_engines)
            mpv_ns.lanes = _csv(args.mpv_lanes)
            mpv_ns.res = _csv(args.res)
            mpv_ns.packages = _csv(args.packages)
            mpv_ns.multi_mpv = [int(x) for x in _csv(args.mpv_multi)] if args.mpv_multi else [args.multi]
            mpv_ns.extra = shlex.split(args.mpv_args or "")
            mpv_ns.env_overrides = env_over
            if args.mode in ("theory", "both"):
                throughput_theory.execute(theory_ns, run_obj)
            if args.mode in ("mpv", "both"):
                throughput_mpv.execute(mpv_ns, run_obj)
            if args.mode == "both":
                run_obj.params["mode"] = "both"
            payload, outdir = run_obj.finish()
        elif suite == "batch":
            payload, outdir = batch.run(args, run_obj)
        elif suite == "quality":
            args.engines = _csv(args.engines)
            args.synth_engines = _csv(args.synth_engines)
            payload, outdir = quality.run(args, run_obj)
        elif suite == "accuracy":
            args.engines = _csv(args.engines)
            args.paths = _csv(args.paths)
            args.formats = _csv(args.formats)
            payload, outdir = accuracy.run(args, run_obj)
        elif suite == "analysis":
            args.cmd = list(args.wrap_cmd)
            if args.action == "gpu-sample":
                args.interval = int(args.interval)
            payload, outdir = analysis.run(args, run_obj)
        elif suite == "benchmark":
            args.engines = _csv(args.engines)
            args.res = _csv(args.res)
            payload, outdir = benchmark.run(args, run_obj)
        else:
            raise SystemExit(f"未知子命令 {suite}")
    except SystemExit:
        raise
    except KeyboardInterrupt:
        run_obj.add_case(f"{suite}.interrupted", "error", error="用户中断")
        payload, outdir = run_obj.finish()
    except Exception as e:  # noqa: BLE001
        run_obj.add_case(f"{suite}.fatal", "error", error=f"{type(e).__name__}: {e}",
                         details={"traceback": traceback.format_exc()})
        payload, outdir = run_obj.finish()
    n_err = _print_result(payload, outdir)
    return 1 if n_err else 0


if __name__ == "__main__":
    sys.exit(main())
