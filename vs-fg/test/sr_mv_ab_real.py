"""SR 运动矢量画质 A/B —— 真实渲染内容。

补 sr_mv_ab.py 的证据边界（合成图案非真实渲染）。用 测试数据/ 的真实视频帧：
  - 1080p 帧 resize 到 1280x720 作 GT
  - 2x box 下采样到 640x360 作 SR 输入
  - 真实 MV 用 Farneback 光流从相邻 360p 帧估计（视频不含 MV ground truth，
    光流是标准代理），zero 模式全零；都走同一 mv clip 代码路径。
  - FrameGen(multi=1) 纯超分放大回 720p，对 GT 算 PSNR/SSIM。

NgxSession/SrSession 进程级单例，real/zero 分进程跑。用法：
    python sr_mv_ab_real.py --mv real --camera 0
    python sr_mv_ab_real.py --mv zero --camera 0
    python sr_mv_ab_real.py --mv real --camera 2

环境变量：SR_VIDEO（视频文件名，默认 test_60fps.mp4）、SR_START（起始帧，默认 300）、
SR_N（帧数，默认 16）、SR_MVSIGN（MV 符号，默认 1）、SR_LOG。
"""
import argparse
import json
import os
import sys

import cv2
import numpy as np
import vapoursynth as vs
from skimage.metrics import peak_signal_noise_ratio as psnr
from skimage.metrics import structural_similarity as ssim

vs.core.max_cache_size = 1

W, H = 640, 360          # SR 输入（低分辨率）
OW, OH = 1280, 720       # SR 输出 / GT
SCALE = OW // W          # = 2
N = int(os.environ.get("SR_N", "16"))
WARMUP = 4
START = int(os.environ.get("SR_START", "300"))  # 跳过视频开头（黑场/渐变）
VIDEO = os.environ.get("SR_VIDEO", "test_60fps.mp4")
TESTDIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "测试数据")
VIDEO_PATH = os.path.join(TESTDIR, VIDEO)
HERE = os.path.dirname(os.path.abspath(__file__))
PLUGIN_DIR = os.path.join(HERE, "..", "bin")
vs.core.std.LoadPlugin(os.path.join(PLUGIN_DIR, "vdlssg.dll"))
FMT = vs.core.query_video_format(vs.RGB, vs.FLOAT, 32, 0, 0)
PROXY = os.path.join(PLUGIN_DIR, "dlss45")


def load_frames():
    """读 N+1 帧真实视频：前 N 帧用于 GT/SR，多读 1 帧给最后一帧算光流。"""
    cap = cv2.VideoCapture(VIDEO_PATH)
    cap.set(cv2.CAP_PROP_POS_FRAMES, START)
    hi_frames = []
    for _ in range(N + 1):
        ok, bgr = cap.read()
        if not ok:
            break
        rgb = cv2.cvtColor(bgr, cv2.COLOR_BGR2RGB).astype(np.float32) / 255.0
        hi_frames.append(cv2.resize(rgb, (OW, OH), interpolation=cv2.INTER_AREA))
    cap.release()
    if len(hi_frames) < N + 1:
        raise RuntimeError(f"only {len(hi_frames)} frames decoded from {VIDEO_PATH} (need {N+1})")
    return hi_frames


def box_down(hi):
    """2x2 box 下采样 720p -> 360p（三平面 HWC）。"""
    return hi.reshape(H, SCALE, W, SCALE, 3).mean(axis=(1, 3)).astype(np.float32)


def optical_flow_mv(lr_frames, sign):
    """Farneback 光流估计相邻帧 MV。

    DLSS 的 mvec_curr2prev 语义：当前帧像素 (x,y) 对应上一帧的位置偏移。
    Farneback calcOpticalFlowFarneback(prev, curr) 返回 prev->curr 的位移场；
    curr2prev 取其负。输出按 SR 约定：plane0=水平(LR 像素)，plane1=垂直，plane2=0。
    """
    mvs = []
    prev_gray = cv2.cvtColor((lr_frames[0] * 255).astype(np.uint8), cv2.COLOR_RGB2GRAY)
    for i in range(N):
        curr_gray = cv2.cvtColor((lr_frames[i] * 255).astype(np.uint8), cv2.COLOR_RGB2GRAY)
        flow = cv2.calcOpticalFlowFarneback(
            prev_gray, curr_gray, None,
            pyr_scale=0.5, levels=3, winsize=15, iterations=3, poly_n=5, poly_sigma=1.2, flags=0,
        )
        # flow: prev->curr 位移；curr2prev = -flow
        mv0 = (-sign * flow[:, :, 0]).astype(np.float32)
        mv1 = (-sign * flow[:, :, 1]).astype(np.float32)
        mvs.append([mv0, mv1])
        prev_gray = curr_gray
    return mvs


def make_clip(planes_seq):
    """把每帧三平面 numpy 序列包成 VS RGBS float32 clip。"""
    base = vs.core.std.BlankClip(width=W, height=H, format=FMT, length=N)

    def fill(n, f):
        out = f.copy()
        for p in range(3):
            np.asarray(out[p])[...] = planes_seq[n][p]
        return out

    return vs.core.std.ModifyFrame(base, base, fill)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mv", choices=["real", "zero"], required=True)
    ap.add_argument("--camera", type=int, default=0)
    args = ap.parse_args()
    sign = float(os.environ.get("SR_MVSIGN", "1"))

    hi = load_frames()
    gt = [hi[i] for i in range(N)]
    lr = [box_down(hi[i]) for i in range(N)]
    lr_planes = [[f[:, :, p] for p in range(3)] for f in lr]

    src = make_clip(lr_planes)
    if args.mv == "real":
        flows = optical_flow_mv(lr, sign)
        mv_seq = [[flows[i][0], flows[i][1], np.zeros((H, W), np.float32)] for i in range(N)]
    else:
        z = np.zeros((H, W), np.float32)
        mv_seq = [[z, z, z] for _ in range(N)]
    mvclip = make_clip(mv_seq)

    log = int(os.environ.get("SR_LOG", "0"))
    out = vs.core.vdlssg.FrameGen(
        src, multi=1, sr=f"{OW}x{OH}", camera=args.camera,
        mv=mvclip, log=log, proxy_dir=PROXY,
    )

    rows = []
    for n in range(N):
        f = out.get_frame(n)
        got = [np.asarray(f[p], dtype=np.float32) for p in range(3)]
        ps = float(np.mean([psnr(gt[n][:, :, p], got[p], data_range=1.0) for p in range(3)]))
        ss = float(np.mean([ssim(gt[n][:, :, p], got[p], data_range=1.0) for p in range(3)]))
        rows.append({"n": n, "psnr": round(ps, 3), "ssim": round(ss, 5)})

    warm = rows[WARMUP:]
    result = {
        "source": "real", "video": VIDEO, "start": START, "mv": args.mv,
        "camera": args.camera, "scene": "real", "frames": N, "warmup": WARMUP,
        "psnr_mean": round(float(np.mean([r["psnr"] for r in warm])), 3),
        "ssim_mean": round(float(np.mean([r["ssim"] for r in warm])), 5),
        "per_frame": rows,
    }
    print("SR_MV_AB_REAL " + json.dumps(result))
    sys.stdout.flush()
    sys.stderr.flush()
    os._exit(0)  # sm86 backend 卸载期崩溃，绕开


if __name__ == "__main__":
    main()
