"""GPU-resident 构建在旧核心（API < 4.3）上的回退验收。

R74 核心不认识 `vnode:all` 修饰符，以前整条注册都会失败（只看到一句 API MISUSE，命名空间里
没有 FrameGen）。构建现在必须：打一条 stderr warning（log= 不参与），并把 CPU 版注册串
（`clip:vnode;`）注册上去，让 CPU 剪辑照常出帧；`resident=2` 报一条能读懂的错误。

用法：
    .venv/Scripts/python.exe work/vk-interop/test/vvfg_r74_fallback.py
"""
import sys

import vapoursynth as vs

PLUGIN = "E:/code/dlssg-vfi/vs-dlssg/bin/vvfg.dll"
W, H = 640, 360
LUMA = [20, 60, 100, 140, 180, 220, 200, 160]

core = vs.core
core.std.LoadPlugin(path=PLUGIN)

fails = []
import re

desc = str(core)
print("core=%s" % desc)
api = (0, 0)
m = re.search(r"API R(\d+)\.(\d+)", desc)
if m:
    api = (int(m.group(1)), int(m.group(2)))
print("api=%d.%d" % api)
if api >= (4, 3):
    fails.append("this script is the API<4.3 check; run it on R74/R80, got %d.%d" % api)

names = [n for n in dir(core.vvfg) if not n.startswith("_")]
print("namespace_functions=%s" % names)
if "FrameGen" not in names:
    fails.append("FrameGen did not register (the vnode:all rejection came back)")

# 源：每帧一个实心亮度，成对之间有真实运动。
clips = [core.std.BlankClip(width=W, height=H, format=vs.YUV420P8, length=1,
                            color=[v, 128, 128]) for v in LUMA]
src = core.std.Splice(clips)

values = []
try:
    cpu = core.vvfg.FrameGen(src, multi=2)
    print("cpu_frames=%d" % cpu.num_frames)
    for n in range(cpu.num_frames):
        f = cpu.get_frame(n)
        values.append(int(f[0][0, W // 2]))
except Exception as exc:  # noqa: BLE001 - the text is the evidence
    fails.append("CPU path failed: %s" % exc)

print("cpu_luma=%s" % values)
if len(values) != len(LUMA) * 2:
    fails.append("CPU path returned %d frames, expected %d" % (len(values), len(LUMA) * 2))
else:
    # slot 0 是源帧本身：偶数字段必须逐一等于源亮度。
    even = values[0::2]
    if even != LUMA:
        fails.append("slot 0 does not repeat the source frames: %s" % even)
    # 奇数帧是插值：至少有一个不等于任何源亮度，说明引擎真的跑了。
    odd = values[1::2]
    if all(v in set(LUMA) for v in odd):
        fails.append("no interpolated frame: %s" % odd)

# resident=2 在 4.2 上必须被拒绝，且错误里点名 API 4.3。
try:
    bad = core.vvfg.FrameGen(src, multi=2, resident=2)
    bad.get_frame(0)
    fails.append("resident=2 was accepted on an API<4.3 core")
except Exception as exc:  # noqa: BLE001
    text = str(exc)
    last = text.strip().splitlines()[-1][:200]
    print("resident2_rejected=%s" % last)
    if "4.3" not in text:
        fails.append("resident=2 error does not mention API 4.3: %s" % last)

print()
if fails:
    for f in fails:
        print("FAIL", f)
    print("RESULT FAIL")
    sys.exit(1)
print("RESULT PASS")
