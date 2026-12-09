import vapoursynth as vs

# 直接加载 vs-dlssg 插件（不做 autoload），在 mpv 的 VS 过滤器里跑真实 GPU 帧生成
core = vs.core
core.std.LoadPlugin(r"E:/code/dlssg-vfi/vs-dlssg/bin/vdlssg.dll")

clip = video_in
try:
    out = core.vdlssg.FrameGen(clip, multi=2, gpu=0, log=1)
except Exception as exc:  # noqa: BLE001 - 让 mpv 日志暴露失败原因
    raise RuntimeError(f"vdlssg.FrameGen failed: {exc}")

out.set_output()
