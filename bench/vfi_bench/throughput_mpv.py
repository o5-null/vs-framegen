"""吞吐 · mpv 实际性能：plain（解码+缩放+VO 基线）/ vs（vapoursynth 滤镜）/ playkit（原生滤镜）。

支持两个测试包：
- dev      : playkit-pre 主线 CPU 驻留（官方 mpv + d3d11 + playkit 滤镜 + vapoursynth）
- resident : vk-interop GPU 驻留（vulkan 互操作 mpv + vapoursynth 滤镜 + vsxexport）

方法：
- wall : 两段 `--frames`（预热段 + 测量段）墙钟差，扣掉启动/预热（默认）
- lua  : 调用包内 installer/mpv_filter_bench.lua 稳定帧率探针

安全约束：mpv 窗口放到屏幕外 `--geometry=4000:3000 --no-border --focus-on=never`，
不抢焦点；不需要 VO 时请用 `nop` 之类命令。运行失败的关键特征（vapoursynth.Error /
Disabling filter）会被识别为 error，绝不产出假数据。
"""
from __future__ import annotations

import json
import re
import subprocess
import time
from functools import lru_cache
from pathlib import Path

from .config import Settings, get_settings
from .proc import run as run_proc
from .sampling import analyze_samples, parse_samples_tsv
from .throughput_theory import parse_plugin_log

RES_SCALE = {"720p": 720 / 1080.0, "1080p": 1.0, "2k": 2560 / 1920.0, "4k": 2.0, "original": None}
VPY = {
    "vdlssg": "MEMC_DLSSG_NV.vpy", "vvfg": "MEMC_VFG_NV.vpy", "vxessfg": "MEMC_XESSFG_NV.vpy",
    "vfsr4": "MEMC_FSR4.vpy", "vanr": "MEMC_ANR.vpy",
}
PLAYKIT = {
    "vdlssg": ("vdlssg.dll", "dlss45"), "vvfg": ("vvfg.dll", "vfg"),
    "vxessfg": ("vxessfg.dll", "xessfg"), "vfsr4": ("vfsr4.dll", "fsr4"),
}
ENV_NS = {"vdlssg": "VDLSSG", "vvfg": "VVFG", "vxessfg": "VXESSFG", "vfsr4": "VFSR4", "vanr": "VANR"}
_FATAL_RE = re.compile(r"could not init VS|Disabling filter|vapoursynth\.Error|Failed to initialize.*[Vv]apour|Could not initialize video chain", re.I)
_BENCH_FPS_RE = re.compile(r"\[bench\].*?->\s*([\d.]+)\s*out fps\s*\|\s*([\d.]+)\s*src fps")
PROBE_LUA = Path(__file__).with_name("mpv_filter_bench.lua")


def resolve_clip(s: Settings, value: str | None) -> Path:
    if not value:
        if "1080p" in s.clips:
            return s.clips["1080p"]
        raise FileNotFoundError("没有默认 1080p 测试片，请用 --clip 指定")
    if value in s.clips:
        return s.clips[value]
    p = Path(value).expanduser().resolve()
    if not p.exists():
        raise FileNotFoundError(f"测试片不存在：{p}")
    return p


def probe_mpv_fps(clip: Path, s: Settings) -> float:
    ffprobe = Path(s.ffmpeg_vs).with_name("ffprobe.exe") if s.ffmpeg_vs else None
    candidates = [str(ffprobe)] if ffprobe and ffprobe.exists() else []
    candidates += [x for x in ("ffprobe",) if x]
    for exe in candidates:
        try:
            r = subprocess.run([exe, "-v", "error", "-select_streams", "v:0", "-show_entries", "stream=r_frame_rate",
                                "-of", "default=nk=1:nw=1", str(clip)], capture_output=True, text=True, timeout=15)
            if r.returncode == 0 and "/" in r.stdout.strip():
                a, b = r.stdout.strip().split("/")
                val = float(a) / float(b) if float(b) else 0.0
                if val > 0:
                    return val
        except Exception:
            continue
    return 30.0


def detect_profile(pkg: Path, override: str = "auto") -> str:
    if override and override != "auto":
        return override
    if (pkg / "README-resident.md").exists():
        return "resident"
    conf = pkg / "portable_config" / "mpv.conf"
    if conf.exists():
        try:
            text = conf.read_text(encoding="utf-8", errors="replace")
            if re.search(r"^\s*gpu-api\s*=\s*vulkan", text, re.M):
                return "resident"
        except Exception:
            pass
    return "d3d11"


def mpv_exe(pkg: Path) -> Path:
    com = pkg / "mpv.com"
    return com if com.exists() else pkg / "mpv.exe"


@lru_cache(maxsize=8)
def _available_vfs(pkg_str: str) -> str | None:
    pkg = Path(pkg_str)
    exe = mpv_exe(pkg)
    if not exe.exists():
        return None
    try:
        r = subprocess.run([str(exe), "--vf=help"], cwd=str(pkg), capture_output=True, text=True,
                           errors="replace", timeout=20)
        return r.stdout + r.stderr
    except Exception:
        return None


def has_vf(pkg: Path, name: str) -> bool | None:
    text = _available_vfs(str(pkg))
    if text is None:
        return None
    return name in text


def resolve_packages(s: Settings, names: list[str]) -> list[tuple[str, Path]]:
    out = []
    for name in names:
        if name in s.packages:
            p = s.packages[name]
            if not p.exists():
                raise FileNotFoundError(f"测试包 {name} 不存在：{p}")
            out.append((name, p))
        else:
            p = Path(name).expanduser().resolve()
            if not p.exists():
                raise FileNotFoundError(f"测试包路径不存在：{p}")
            out.append((p.name, p))
    return out


def _default_vpy(pkg: Path, engine: str) -> Path | None:
    fn = VPY.get(engine)
    if not fn:
        return None
    p = pkg / "portable_config" / "vs" / fn
    return p if p.exists() else None


def build_vf(lane: str, engine: str, multi: int, scale: float | None, pkg: Path,
             script: str | None = None, playkit_log: bool = False) -> str | None:
    parts = []
    if scale is not None:
        parts.append(f"d3d11vpp=scale={scale:.6f}")
    if lane == "plain":
        return ",".join(parts) if parts else None
    if lane == "vs":
        if script:
            sp = Path(script)
            vpy = sp if sp.is_absolute() else (pkg / sp)
        else:
            vpy = _default_vpy(pkg, engine)
            if vpy is None:
                raise FileNotFoundError(f"包 {pkg.name} 没有 {engine} 的 vpy（portable_config/vs/{VPY.get(engine)}）")
        parts.append(f"vapoursynth={vpy.relative_to(pkg).as_posix() if vpy.is_relative_to(pkg) else vpy.as_posix()}")
        return ",".join(parts)
    if lane == "playkit":
        dll, proxy = PLAYKIT.get(engine, PLAYKIT["vdlssg"])
        parts.append(f"playkit=multi={multi}:log={'yes' if playkit_log else 'no'}:dll=vs-plugins/{dll}:proxy_dir=vs-plugins/{proxy}")
        return ",".join(parts)
    raise ValueError(f"未知 lane: {lane}")


def _fatal_in(text: str) -> str | None:
    for line in text.splitlines():
        if _FATAL_RE.search(line):
            return line.strip()
    return None


def _profile_args(profile: str) -> list[str]:
    """两个 profile 的公共 mpv 参数；wall 与 lua 两种方法共用，不读包内 mpv.conf。"""
    if profile == "resident":
        return ["--vo=gpu-next", "--gpu-api=vulkan", "--hwdec=vulkan", "--hwdec-codecs=all",
                "--keep-open=no", "--idle=no", "--save-position-on-quit=no",
                "--video-sync=display-desync", "--untimed=yes", "--no-audio", "--sub=no",
                "--osc=no", "--osd-level=0", "--force-window=yes",
                "--geometry=4000:3000", "--no-border", "--focus-on=never"]
    return ["--vo=gpu-next", "--gpu-context=d3d11", "--hwdec=d3d11va",
            "--hwdec-codecs=all", "--d3d11-flip=no", "--d3d11-sync-interval=0",
            "--video-sync=display-desync", "--untimed=yes", "--no-audio", "--sub=no",
            "--osc=no", "--osd-level=0", "--force-window=yes", "--hidpi-window-scale=no",
            "--geometry=4000:3000", "--no-border", "--focus-on=never"]


def _run_mpv(pkg: Path, exe: Path, clip: Path, profile: str, vf: str | None, frames: int,
             log_path: Path, env_extra: dict, msg_level: str, extra: list[str], timeout: float):
    # 两个 profile 都显式传入参数、不读包内 mpv.conf，避免配置差异（video-sync/glsl 着色器/脚本）污染吞吐
    cmd = [str(exe), str(clip), "--config=no", "--load-scripts=no", *_profile_args(profile)]
    if vf:
        cmd.append(f"--vf={vf}")
    cmd += [f"--frames={frames}", f"--msg-level={msg_level}", f"--log-file={log_path}", *extra]
    # 注意：--log-file 写的日志不能再用 proc.run 的同名 log_path 覆盖，这里单独追加控制台输出
    pr = run_proc(cmd, cwd=pkg, env=env_extra, timeout=timeout, log_path=None)
    try:
        with open(log_path, "a", encoding="utf-8") as f:
            f.write("\n### command: " + " ".join(cmd) + f"\n### rc={pr.rc} elapsed={pr.elapsed:.2f}s\n")
            if pr.out:
                f.write("--- stdout ---\n" + pr.out + "\n")
            if pr.err:
                f.write("--- stderr ---\n" + pr.err + "\n")
    except Exception:
        pass
    return pr


def _env_and_meta(lane: str, engine: str, multi: int, args) -> tuple[dict, str]:
    env_extra = {}
    if lane == "vs":
        ns = ENV_NS.get(engine, engine.upper())
        env_extra[f"{ns}_MULTI"] = str(multi)
        if args.vpy_log:
            env_extra[f"{ns}_LOG"] = "1"
        msg = "all=warn,vapoursynth=info,playkit=info"
    elif lane == "playkit":
        env_extra["PLAYKIT_DEBUG"] = "0x2" if args.playkit_debug else "0"
        msg = "all=warn,playkit=info,vapoursynth=info"
    else:
        msg = "all=warn,vapoursynth=info,playkit=info"
    return env_extra, msg


def _case_name(prefix: str, pkg_label: str, lane: str, engine: str, res_key: str, multi: int, tag: str) -> str:
    parts = [prefix, pkg_label, lane]
    if lane != "plain":
        parts.append(engine)
    parts.append(res_key)
    parts.append(f"m{multi}")
    return ".".join(parts)


def run_wall_case(run_obj, s: Settings, args, pkg_label: str, pkg: Path, profile: str, lane: str,
                  engine: str, res_key: str, scale: float | None, clip: Path, multi: int):
    name = _case_name("mpv", pkg_label, lane, engine, res_key, multi, args.tag)
    fields = {"suite_kind": "throughput", "method": "wall", "pkg": pkg_label, "lane": lane,
              "engine": engine if lane != "plain" else "plain", "res": res_key, "multi": multi,
              "size": f"{args.warm_frames}+{args.meas_frames}f"}
    # 能力检查：避免跑一轮才发现滤镜不存在
    if lane in ("vs", "playkit") and has_vf(pkg, lane if lane == "vs" else "playkit") is False:
        run_obj.add_case(name, "error", error=f"包 {pkg_label} 的 mpv 没有 {lane} 滤镜（vf=help 未列出）", **fields)
        return
    if profile == "resident" and lane == "playkit" and has_vf(pkg, "playkit") is False:
        run_obj.add_case(name, "error", error="resident 包为官方 mpv，没有 playkit 原生滤镜", **fields)
        return
    try:
        vf = build_vf(lane, engine, multi, scale, pkg, args.script, args.playkit_log)
    except Exception as e:  # noqa: BLE001
        run_obj.add_case(name, "error", error=str(e), **fields)
        return
    env_extra, msg = _env_and_meta(lane, engine, multi, args)
    # 用户 --env 覆盖在前，框架必需变量（如 VVFG_MULTI）在后，避免手误把 multi 改错
    env_extra = {**(getattr(args, "env_overrides", None) or {}), **env_extra}
    exe = mpv_exe(pkg)
    if not exe.exists():
        run_obj.add_case(name, "error", error=f"找不到 mpv：{exe}", **fields)
        return
    total_frames = args.warm_frames + args.meas_frames
    if args.meas_frames <= 0:
        run_obj.add_case(name, "error", error="--meas-frames 必须 > 0", **fields)
        return

    t0 = time.perf_counter()
    lp_warm = None
    t_warm = 0.0
    if args.warm_frames > 0:
        lp_warm = run_obj.log(f"warm_{name}")
        pr_w = _run_mpv(pkg, exe, clip, profile, vf, args.warm_frames, lp_warm, env_extra, msg, args.extra, args.timeout)
        t_warm = time.perf_counter() - t0
        wtext = (lp_warm.read_text(encoding="utf-8", errors="replace") if lp_warm.exists() else "") + pr_w.out + pr_w.err
        fatal = _fatal_in(wtext)
        if fatal or pr_w.timed_out:
            err = fatal or f"预热运行超时（{args.timeout}s）"
            run_obj.add_case(name, "error", error=err, details={"warm_rc": pr_w.rc, "warm_tail": pr_w.tail(12)}, log=lp_warm, **fields)
            return

    lp = run_obj.log(name)
    t1 = time.perf_counter()
    pr = _run_mpv(pkg, exe, clip, profile, vf, total_frames, lp, env_extra, msg, args.extra, args.timeout)
    t_total = time.perf_counter() - t1
    text = (lp.read_text(encoding="utf-8", errors="replace") if lp.exists() else "") + pr.out + pr.err
    fatal = _fatal_in(text)
    if fatal or pr.timed_out:
        err = fatal or f"测量运行超时（{args.timeout}s）"
        run_obj.add_case(name, "error", error=err, details={"rc": pr.rc, "tail": pr.tail(15)}, log=lp, **fields)
        return

    dt = t_total - t_warm
    if dt <= 0.05:
        run_obj.add_case(name, "error", error=f"测量窗口过短 dt={dt:.3f}s（提高 --meas-frames）",
                         details={"warm_s": round(t_warm, 3), "total_s": round(t_total, 3)}, log=lp, **fields)
        return
    out_fps = args.meas_frames / dt
    src_fps = out_fps / multi if lane != "plain" else out_fps
    metrics = {
        "out_fps": round(out_fps, 2),
        "src_fps": round(src_fps, 2),
        "ms_per_out": round(1000.0 / out_fps, 3),
        "ms_per_pair": round(1000.0 / src_fps, 3),
        "warm_s": round(t_warm, 3),
        "window_s": round(dt, 3),
        "warm_frames": args.warm_frames,
        "meas_frames": args.meas_frames,
    }
    parsed = parse_plugin_log(text)
    if parsed:
        metrics.update(parsed)
    status = "ok"
    if pr.rc not in (0, 3221225477, 3221226505):
        status = "warn"
    run_obj.add_case(name, status=status, metrics=metrics,
                     details={"rc": pr.rc, "cmd": pr.cmd, "elapsed_s": round(pr.elapsed, 2),
                              "x_src_24fps": round(out_fps / 24.0, 2)},
                     log=lp, **fields)


def run_lua_case(run_obj, s: Settings, args, pkg_label: str, pkg: Path, profile: str, lane: str,
                 engine: str, res_key: str, scale: float | None, clip: Path, multi: int):
    """lua 稳态探针：忽略开头不稳定段（等待帧率收敛后才计时），支持 dev / resident 两个包。

    探针脚本由框架自带（bench/vfi_bench/mpv_filter_bench.lua），不再依赖包内 installer 文件；
    mpv 参数复用 _profile_args，与 wall 方法的运行条件一致。
    """
    name = _case_name("lua", pkg_label, lane, engine, res_key, multi, args.tag)
    fields = {"suite_kind": "throughput", "method": "lua", "pkg": pkg_label, "lane": lane,
              "engine": engine if lane != "plain" else "plain", "res": res_key, "multi": multi}
    if lane in ("vs", "playkit") and has_vf(pkg, lane if lane == "vs" else "playkit") is False:
        run_obj.add_case(name, "error", error=f"包 {pkg_label} 的 mpv 没有 {lane} 滤镜（vf=help 未列出）", **fields)
        return
    if profile == "resident" and lane == "playkit" and has_vf(pkg, "playkit") is False:
        run_obj.add_case(name, "error", error="resident 包为官方 mpv，没有 playkit 原生滤镜", **fields)
        return
    try:
        vf = build_vf(lane, engine, multi, scale, pkg, args.script, args.playkit_log)
    except Exception as e:  # noqa: BLE001
        run_obj.add_case(name, "error", error=str(e), **fields)
        return
    exe = mpv_exe(pkg)
    if not exe.exists():
        run_obj.add_case(name, "error", error=f"找不到 mpv：{exe}", **fields)
        return
    if not PROBE_LUA.exists():
        run_obj.add_case(name, "error", error=f"框架缺少 lua 探针：{PROBE_LUA}", **fields)
        return

    env_extra, msg = _env_and_meta(lane, engine, multi, args)
    # 用户 --env 覆盖在前；下方 MPV_BENCH_* 协议变量为框架保留，最后写入以保一致性
    env_extra = {**(getattr(args, "env_overrides", None) or {}), **env_extra}
    tag = f"{pkg_label}-{lane}-{engine if lane != 'plain' else 'plain'}-{res_key}-m{multi}"
    tsv = run_obj.path("lua", f"{tag}.tsv")
    samples_path = run_obj.path("raw", f"{tag}_samples.tsv")
    samples_path.parent.mkdir(parents=True, exist_ok=True)
    if samples_path.exists():
        samples_path.unlink()
    env_extra.update({"MPV_BENCH_TAG": tag, "MPV_BENCH_MULTI": str(multi), "MPV_BENCH_OUT": str(tsv),
                      "MPV_BENCH_REPORT": None, "MPV_BENCH_TSV": None,
                      "MPV_BENCH_SECONDS": str(max(1.0, float(getattr(args, "mpv_seconds", 20.0) or 20.0))),
                      "MPV_BENCH_SAMPLES": str(samples_path)})
    lp = run_obj.log(name)
    cmd = [str(exe), str(clip), "--config=no", "--load-scripts=no", *_profile_args(profile)]
    if vf:
        cmd.append(f"--vf={vf}")
    # --frames 只是安全上限（探针收敛后测约 3s 自行退出），写到 args.extra 之前以便用户覆盖
    cmd += ["--frames=20000", f"--msg-level={msg},mpv_filter_bench=info", f"--log-file={lp}",
            f"--script={PROBE_LUA.as_posix()}", *args.extra]
    pr = run_proc(cmd, cwd=pkg, env=env_extra, timeout=args.timeout, log_path=None)
    text = (pr.out or "") + "\n" + (pr.err or "")
    logtxt = lp.read_text(encoding="utf-8", errors="replace") if lp.exists() else ""
    fatal = _fatal_in(text + "\n" + logtxt)
    if fatal or pr.timed_out:
        err = fatal or f"lua 探针超时（{args.timeout}s）"
        run_obj.add_case(name, "error", error=err, details={"rc": pr.rc, "tail": pr.tail(15)}, log=lp, **fields)
        return
    matches = _BENCH_FPS_RE.findall(text + "\n" + logtxt)
    if not matches:
        run_obj.add_case(name, "error", error="未解析到 [bench] -> out fps 行",
                         details={"rc": pr.rc, "tail": pr.tail(20)}, log=lp, **fields)
        return
    out_fps, src_fps = (float(x) for x in matches[-1])
    src_fps = src_fps or (out_fps / multi if lane != "plain" else out_fps)
    metrics = {"out_fps": round(out_fps, 2), "src_fps": round(src_fps, 2),
               "ms_per_out": round(1000.0 / out_fps, 3), "ms_per_pair": round(1000.0 / src_fps, 3),
               "elapsed_s": round(pr.elapsed, 2)}
    parsed = parse_plugin_log(logtxt)
    if parsed:
        metrics.update(parsed)
    series = parse_samples_tsv(samples_path)
    if series:
        an = analyze_samples(series, multi)
        for k in ("samples_n", "duration_s", "total_out_frames", "overall_out_fps",
                  "warmup_s", "warmup_frames", "steady_s", "steady_frames",
                  "steady_out_fps", "steady_src_fps", "settled"):
            if an.get(k) is not None:
                metrics[k] = an[k]
    run_obj.add_case(name, "ok" if pr.rc in (0, 3221225477, 3221226505) else "warn", metrics=metrics,
                     details={"rc": pr.rc, "cmd": pr.cmd,
                              "samples": str(samples_path.relative_to(run_obj.dir))
                              if samples_path.is_relative_to(run_obj.dir) else str(samples_path)},
                     log=lp, **fields)

def execute(args, run_obj):
    """执行 mpv 实际吞吐用例（不落盘）。"""
    s = get_settings()
    try:
        packages = resolve_packages(s, args.packages)
        base_clip = resolve_clip(s, args.clip)
    except Exception as e:  # noqa: BLE001
        run_obj.add_case("mpv.setup", "error", error=str(e))
        return
    run_obj.params = {**run_obj.params, **{
        "mode": "mpv", "method": args.method, "packages": args.packages, "lanes": args.lanes,
        "engines": args.engines, "res": args.res, "multi": args.multi_mpv, "clip": str(base_clip),
        "warm_frames": args.warm_frames, "meas_frames": args.meas_frames, "profile": args.profile,
        "vpy_log": args.vpy_log, "playkit_log": args.playkit_log,
        "mpv_seconds": getattr(args, "mpv_seconds", 20.0),
        "env": {k: v for k, v in (getattr(args, "env_overrides", None) or {}).items() if v is not None},
    }}
    src_fps = probe_mpv_fps(base_clip, s)
    run_obj.add_note(f"源片 {base_clip.name}，探测源帧率 {src_fps:.3f} fps；out_fps 为实际输出帧率（multi 倍于源时约等于 multi×源帧率）。")

    for pkg_label, pkg in packages:
        profile = detect_profile(pkg, args.profile)
        run_obj.add_note(f"包 {pkg_label}: {pkg}（profile={profile}）")
        for res_key in args.res:
            if res_key not in RES_SCALE:
                run_obj.add_case(f"mpv.{pkg_label}.{res_key}", "error", error=f"未知分辨率档位 {res_key}")
                continue
            if profile == "resident":
                # 官方 interop mpv 下 d3d11vpp 不可用：不缩放，优先用同分辨率原生片
                scale_for_res = None
                clip_for_res = base_clip
                if args.clip is None or args.clip in s.clips:
                    clip_for_res = s.clips.get(res_key, base_clip)
                if clip_for_res != base_clip:
                    run_obj.add_note(f"resident 档位 {res_key} 使用原生片 {clip_for_res.name}（不做缩放）")
            else:
                scale_for_res = RES_SCALE[res_key]
                clip_for_res = base_clip
            for lane in args.lanes:
                engines = ["plain"] if lane == "plain" else args.engines
                for engine in engines:
                    if lane == "playkit" and engine not in PLAYKIT:
                        run_obj.add_case(f"mpv.{pkg_label}.playkit.{engine}", "error",
                                         error=f"playkit 不支持引擎 {engine}（支持：{', '.join(PLAYKIT)}）")
                        continue
                    for multi in args.multi_mpv:
                        if args.method == "lua":
                            run_lua_case(run_obj, s, args, pkg_label, pkg, profile, lane, engine, res_key, scale_for_res, clip_for_res, multi)
                        else:
                            run_wall_case(run_obj, s, args, pkg_label, pkg, profile, lane, engine, res_key, scale_for_res, clip_for_res, multi)


def run(args, run_obj):
    execute(args, run_obj)
    return run_obj.finish()
