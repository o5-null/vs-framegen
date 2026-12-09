"""验证 VapourSynth R82 自身 GPU 链路：
1) Vulkan 设备枚举与可用性
2) CPU -> GPUUpload -> GPU 上的 std.BoxBlur -> GPUDownload 与 CPU BoxBlur 的一致性
3) GPU 驻留链路与 CPU 往返的逐帧耗时
"""
import time
import vapoursynth as vs

core = vs.core

print("=== vulkan devices ===")
devs = core.vulkan_devices
for i, d in enumerate(devs):
    print(f"[{i}] {d['name']} type={d['type']} usable={d['usable']} mem={d['device_memory']/2**20:.0f}MiB"
          + ("" if d['usable'] else f" reason={d['reason']}"))

W, H, LEN = 1920, 816, 12
fmt = vs.YUV420P8

# 用不同亮度的竖条纹拼出有空间结构的测试图（避免平场导致模糊无差异）
stripe_w = 60
stripes = []
for i in range(W // stripe_w):
    lum = 16 if i % 2 == 0 else 235
    stripes.append(core.std.BlankClip(width=stripe_w, height=H, format=fmt,
                                      color=[lum, 128, 128], length=LEN))
src = core.std.StackHorizontal(stripes)

# GPU 链路：上传一次，模糊在 GPU 上，最后下载
t0 = time.perf_counter()
gpu_in = src.std.GPUUpload()
gpu_blur = core.std.BoxBlur(gpu_in, hradius=8, hpasses=2)
gpu_out = gpu_blur.std.GPUDownload()
t_build_gpu = time.perf_counter() - t0

# CPU 对照链路
cpu_blur = core.std.BoxBlur(src, hradius=8, hpasses=2)

# 纯传输往返：上传后立刻下载，与原始帧必须完全一致（验证 GPU 内存搬运无损）
roundtrip = src.std.GPUUpload().std.GPUDownload()

# std.MakeDiff 输出带 128 偏置：128 表示完全相同，>128 表示有差异
rt_diff = core.std.PlaneStats(core.std.MakeDiff(roundtrip, src))

# 差异统计：GPU 结果 vs CPU 结果
diff = core.std.PlaneStats(core.std.MakeDiff(gpu_out, cpu_blur))

print("\n=== residency check ===")
try:
    print("cpu frame residency:", core.get_frame_residency(src.get_frame(0)))
    print("gpu frame residency:", core.get_frame_residency(gpu_blur.get_frame(0)))
except Exception as exc:  # noqa: BLE001
    print("residency probe failed:", exc)


def frame_ms(node, n=8):
    """逐帧 get_frame 的平均耗时（含隐式传输）"""
    node.get_frame(0)  # 预热
    t = time.perf_counter()
    for i in range(n):
        node.get_frame(i)
    return (time.perf_counter() - t) / n * 1000


print("\n=== timing (ms/frame, 8 frames) ===")
print(f"cpu boxblur        {frame_ms(cpu_blur):7.2f}")
print(f"gpu upload only    {frame_ms(gpu_in):7.2f}")
print(f"gpu blur (resident){frame_ms(gpu_blur):7.2f}")
print(f"gpu blur + download{frame_ms(gpu_out):7.2f}")

print("\n=== upload/download roundtrip diff (must be 0) ===")
for i in range(3):
    p = rt_diff.get_frame(i).props
    print(f"frame {i}: avg={p.get('PlaneStatsAverage'):.6f} max={p.get('PlaneStatsMax')}")

print("\n=== gpu vs cpu blur diff (PlaneStats on difference) ===")
for i in range(3):
    f = diff.get_frame(i)
    props = f.props
    print(f"frame {i}: avg={props.get('PlaneStatsAverage'):.5f} max={props.get('PlaneStatsMax')}")

print(f"\ngraph build time {t_build_gpu*1000:.1f} ms")
