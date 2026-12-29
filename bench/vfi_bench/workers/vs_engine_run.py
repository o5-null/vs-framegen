#!/usr/bin/env python3
"""VS 引擎 worker：读取 YUV420P10LE 原始帧，GPU 上传 + 引擎 FrameGen，输出全部帧（YUV420P10LE）。

用法：vs_engine_run.py <dll> <engine> <raw_in> <raw_out> <w> <h> <n_src> <multi>

用途：质量/准确度测试的合成用例（固定底图平移窗口）和插件格式矩阵等。
只依赖 vapoursynth + ctypes，不依赖 numpy。
"""
import ctypes
import json
import os
import sys


def main():
    if len(sys.argv) < 9:
        print("usage: vs_engine_run.py <dll> <engine> <raw_in> <raw_out> <w> <h> <n_src> <multi>", file=sys.stderr)
        return 2
    dll, engine, raw_in, raw_out = sys.argv[1:5]
    w, h, n_src, multi = (int(x) for x in sys.argv[5:9])

    def addr(p):
        """R82 的 get_*_ptr 返回 c_void_p，统一成整数地址。"""
        return p.value if hasattr(p, "value") else int(p)

    import vapoursynth as vs
    core = vs.core
    core.std.LoadPlugin(path=dll)

    data = open(raw_in, "rb").read()
    planes = [(w, h), (w // 2, h // 2), (w // 2, h // 2)]
    frame_bytes = sum(pw * ph * 2 for pw, ph in planes)
    if len(data) < frame_bytes * n_src:
        raise SystemExit("raw input too small: %d < %d" % (len(data), frame_bytes * n_src))
    srcbuf = (ctypes.c_ubyte * len(data)).from_buffer_copy(data)
    src_addr = ctypes.addressof(srcbuf)

    blank = core.std.BlankClip(width=w, height=h, format=vs.YUV420P10, length=n_src, fpsnum=24, fpsden=1)

    def fill(n, f):
        fb = f.copy()
        base = n * frame_bytes
        off = 0
        for p, (pw, ph) in enumerate(planes):
            ptr = addr(fb.get_write_ptr(p))
            stride = fb.get_stride(p)
            rowbytes = pw * 2
            for y in range(ph):
                ctypes.memmove(ptr + y * stride, src_addr + base + off + y * rowbytes, rowbytes)
            off += ph * rowbytes
        return fb

    src = core.std.ModifyFrame(blank, blank, fill)
    # GPU 驻留：上传到 GPU 后把 GPU 节点交给引擎（resident=2），输出仍在 GPU
    uploaded = core.std.GPUUpload(src)
    node = getattr(core, engine).FrameGen(uploaded, multi=multi, gpu=0, resident=2)
    sink = core.std.GPUDownload(node)  # 回读成 CPU 帧才能按平面读取
    total = sink.num_frames

    with open(raw_out, "wb") as out:
        for i in range(total):
            f = sink.get_frame(i)
            for p, (pw, ph) in enumerate(planes):
                ptr = addr(f.get_read_ptr(p))
                stride = f.get_stride(p)
                rowbytes = pw * 2
                for y in range(ph):
                    out.write(ctypes.string_at(ptr + y * stride, rowbytes))
            del f
            f = None

    print(json.dumps({"out_frames": total, "in_frames": n_src, "multi": multi, "width": w, "height": h}))
    sys.stdout.flush()
    # 引擎卸载时可能崩溃；结果已产出，直接退出
    os._exit(0)


if __name__ == "__main__":
    sys.exit(main())
