"""SR 运动矢量画质 A/B 对照实验。

回答"SR 有没有 MV、影响大不大"：构造带真实帧间位移的高分辨率 ground truth，
box 下采样成 SR 输入，喂匹配的运动矢量，让 SR 放大回高分辨率，与 GT 算
PSNR/SSIM。有/无 MV 分进程跑（NgxSession 进程级单例），单进程只跑一种模式。

用法:
    python sr_mv_ab.py --mv real --camera 0
    python sr_mv_ab.py --mv zero --camera 0
    python sr_mv_ab.py --mv real --camera 2
    python sr_mv_ab.py --mv zero --camera 2

输出一行 JSON，便于 shell 收集：每帧 psnr/ssim + 预热后均值。
"""
import argparse
import json
import os
import sys
import time

import numpy as np
import vapoursynth as vs
from skimage.metrics import peak_signal_noise_ratio as psnr
from skimage.metrics import structural_similarity as ssim

vs.core.max_cache_size = 1

W, H = 640, 360          # SR 输入（低分辨率）
OW, OH = 1280, 720       # SR 输出 / GT（高分辨率）
SCALE = OW // W          # = 2
N = 16                   # 总帧数
WARMUP = 4               # 跳过前几帧，等时域历史稳定
D_HR = int(os.environ.get("SR_DHR", "4"))  # 每帧 HR 域水平位移(px)
D_LR = D_HR // SCALE     # LR 域位移 = MV plane0 幅值
HERE = os.path.dirname(os.path.abspath(__file__))
PLUGIN_DIR = os.path.join(HERE, "..", "bin")
vs.core.std.LoadPlugin(os.path.join(PLUGIN_DIR, "vdlssg.dll"))
FMT = vs.core.query_video_format(vs.RGB, vs.FLOAT, 32, 0, 0)
PROXY = os.path.join(PLUGIN_DIR, "dlss45")


def pattern(yy, xx, phase):
    """合成高频图案：锯齿 + 棋盘，带亚像素结构，便于暴露时域对齐差异。"""
    x = xx + phase
    saw = ((x + yy) % 16) / 16.0
    checker = ((x // 3 + yy // 3) % 2) * 0.5
    p0 = saw * 0.8 + checker * 0.2
    p1 = ((x * 0.5 + yy) % 16) / 16.0 * 0.9 + 0.05
    p2 = ((x // 5 + yy // 2) % 2) * 0.6 + saw * 0.3
    return [p0, p1, p2]


def build_gt(scene):
    """HR ground truth + box 下采样的 LR 输入。固定图案，跨进程完全一致。

    scene="global"：整幅画面每帧右移 D_HR（全局平移）。
    scene="local" ：静态棋盘背景 + 一个每帧右移 D_HR 的高频方块；MV 只在
                    方块区域非零（物体运动），这是 MV 时域重投影的价值场景。
    """
    yy_hi, xx_hi = np.mgrid[0:OH, 0:OW]
    gt, lr = [], []
    for n in range(N):
        hi = [p.astype(np.float32) for p in pattern(yy_hi, xx_hi, n * D_HR)]
        if scene == "local":
            # 静态背景（棋盘）覆盖整幅，移动方块叠加上去
            bg = (((xx_hi // 8 + yy_hi // 8) % 2) * 0.7 + 0.1).astype(np.float32)
            bx0 = 200 + n * D_HR
            block = (xx_hi >= bx0) & (xx_hi < bx0 + 240) & (yy_hi >= 240) & (yy_hi < 480)
            for p in range(3):
                hi[p] = np.where(block, hi[p], bg * (0.8 + 0.1 * p))
        gt.append(hi)
        lo = [p.reshape(H, SCALE, W, SCALE).mean(axis=(1, 3)).astype(np.float32) for p in hi]
        lr.append(lo)
    return gt, lr


def make_clip(planes_seq):
    """把每帧三平面 numpy 序列包成 VS RGBS float32 clip。"""
    base = vs.core.std.BlankClip(width=W, height=H, format=FMT, length=N)

    def fill(n, f):
        out = f.copy()
        for p in range(3):
            np.asarray(out[p])[...] = planes_seq[n][p]
        return out

    return vs.core.std.ModifyFrame(base, base, fill)


def make_mv_clip(mode, scene):
    """MV 三平面：real 时 plane0=+D_LR（项目约定：帧 n 相对 n-1 右移 D_LR），
    zero 时全零。两组装 clip 都走同一 mv 代码路径，只差数值。
    local 场景只在移动方块区域给非零 MV，背景为零（物体运动）。"""
    yy, xx = np.mgrid[0:H, 0:W]
    sign = float(os.environ.get("SR_MVSIGN", "1"))
    zv = np.zeros((H, W), dtype=np.float32)
    if mode == "zero":
        mv0 = zv.copy()
    elif scene == "local":
        bx0_lr = (200 + D_HR) // SCALE  # 方块 LR 域起点，随 n 由 fill 内更新
        mv0 = np.zeros((H, W), dtype=np.float32)
    else:
        mv0 = np.full((H, W), sign * D_LR, dtype=np.float32)

    def fill_mv(n, f):
        out = f.copy()
        if scene == "local" and mode == "real":
            bx0_lr = (200 + n * D_HR) // SCALE
            block = (xx >= bx0_lr) & (xx < bx0_lr + 240 // SCALE) & \
                    (yy >= 240 // SCALE) & (yy < 480 // SCALE)
            cur = np.where(block, sign * D_LR, 0.0).astype(np.float32)
            np.asarray(out[0])[...] = cur
            np.asarray(out[1])[...] = 0.0
            np.asarray(out[2])[...] = 0.0
        else:
            np.asarray(out[0])[...] = mv0
            np.asarray(out[1])[...] = 0.0
            np.asarray(out[2])[...] = 0.0
        return out

    base = vs.core.std.BlankClip(width=W, height=H, format=FMT, length=N)
    return vs.core.std.ModifyFrame(base, base, fill_mv)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mv", choices=["real", "zero"], required=True)
    ap.add_argument("--camera", type=int, default=0)
    ap.add_argument("--scene", choices=["global", "local"], default="global")
    args = ap.parse_args()

    gt, lr = build_gt(args.scene)
    src = make_clip(lr)
    mvclip = make_mv_clip(args.mv, args.scene)
    log = int(os.environ.get("SR_LOG", "0"))
    out = vs.core.vdlssg.FrameGen(
        src, multi=1, sr=f"{OW}x{OH}", camera=args.camera,
        mv=mvclip, log=log, proxy_dir=PROXY,
    )

    rows = []
    for n in range(N):
        t0 = time.perf_counter()
        f = out.get_frame(n)
        ms = (time.perf_counter() - t0) * 1000.0
        got = [np.asarray(f[p], dtype=np.float32) for p in range(3)]
        # 逐帧对 GT 算 PSNR/SSIM（三平面平均）
        ps = float(np.mean([psnr(gt[n][p], got[p], data_range=1.0) for p in range(3)]))
        ss = float(np.mean([ssim(gt[n][p], got[p], data_range=1.0) for p in range(3)]))
        rows.append({"n": n, "psnr": round(ps, 3), "ssim": round(ss, 5), "ms": round(ms, 3)})

    warm = rows[WARMUP:]
    result = {
        "mv": args.mv, "camera": args.camera, "scene": args.scene,
        "D_LR": D_LR, "frames": N,
        "warmup": WARMUP,
        "psnr_mean": round(float(np.mean([r["psnr"] for r in warm])), 3),
        "ssim_mean": round(float(np.mean([r["ssim"] for r in warm])), 5),
        "ms_mean": round(float(np.mean([r["ms"] for r in warm])), 3),
        "per_frame": rows,
    }
    print("SR_MV_AB " + json.dumps(result))
    sys.stdout.flush()
    sys.stderr.flush()
    # sm86 backend 卸载期崩溃，绕开
    os._exit(0)


if __name__ == "__main__":
    main()
