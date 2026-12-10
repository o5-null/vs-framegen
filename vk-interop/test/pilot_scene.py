# Scene 模式自检：切镜 / 重复帧标记是否按预期写进帧属性。
# 用法： python pilot_scene.py   （需要 R82 + Vulkan GPU）
import vapoursynth as vs

core = vs.core
core.std.LoadPlugin(r"E:/code/dlssg-vfi/vs-dlssg/bin/vsgpucopy.dll")
print("Scene available:", hasattr(core.vsgpucopy, "Scene"))


def props(clip, n):
    f = clip.get_frame(n)
    return f.props.get("_SceneChangeNext"), f.props.get("_DuplicateNext"), bytes(f[0])


def ramp(vertical):
    """8 像素宽的亮度台阶：横排=竖条纹，竖排=横条纹，两种朝向的 HOG 直方图相反。"""
    strips = [core.std.BlankClip(width=8, height=8, length=1, format=vs.YUV420P8,
                                 color=[v, 128, 128])
              for v in range(8, 256, 8)]
    stack = core.std.StackVertical(strips) if vertical else core.std.StackHorizontal(strips)
    return core.resize.Point(stack, width=640, height=360, format=vs.YUV420P8)


# 1) 同一画面重复：相邻帧应判重复、不判切镜
static = core.std.BlankClip(width=640, height=360, length=4, format=vs.YUV420P8,
                            color=[80, 128, 128])
g = core.std.GPUUpload(static)
s = core.vsgpucopy.Scene(g, scene_threshold=0.12, duplicate_threshold=0.005)
d = core.std.GPUDownload(s)
rows = [props(d, n) for n in range(4)]
print("static flags:", [(r[0], r[1]) for r in rows])
assert all(r[0] == 0 for r in rows), "static must not cut"
assert props(core.std.GPUDownload(g), 0)[2] == rows[0][2], "pixels must pass through unchanged"

# 2) 朝向突变：竖条纹 -> 横条纹，相邻帧应判切镜、不判重复
v = ramp(vertical=True)
h = ramp(vertical=False)
cut = core.std.Splice([v, v, h, h])
s2 = core.vsgpucopy.Scene(core.std.GPUUpload(cut))
d2 = core.std.GPUDownload(s2)
flags = [(props(d2, n)[0], props(d2, n)[1]) for n in range(4)]
print("cut flags:", flags)
assert flags[0] == (0, 1), "identical neighbours must be duplicate, not cut"
assert flags[1] == (1, 0), "orientation jump must be cut, not duplicate"
assert flags[2] == (0, 1), "identical neighbours must be duplicate"
assert flags[3] == (0, 0), "tail frame has no successor"
print("OK")
