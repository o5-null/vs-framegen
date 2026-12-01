r"""ANR 几何判据真值对照：证明重心法测 t 的 ±0.04 偏差来自测量工具。

复现 anr_multi_geometry.py 的高斯条带生成与重心法，对已知 t 的"理想线性混合帧"
（数学上精确为 s/MULTI）做同样的反推。如果理想混合帧也测出 0.3125/0.6875 这种
1/16 量化偏差，就证明偏差来自重心法（阈值 0.5 截断 + 像素索引取整），
而不是 ANR 生成错误。

同时读取 测试数据/results/anr_multi_geometry.json 的 ANR 实测值并排对照。

Usage: python test\anr_centroid_truth.py
"""

import json
import os

import numpy as np

ROOT = r"E:\code\dlssg-vfi"
BAR_W = 40
STEP = 8
W = 960
SIGMA = BAR_W / 5.0

xs = np.arange(W, dtype=np.float32)


def bar_row(n):
    """与 anr_multi_geometry.py 完全一致：高斯剖面量化到 uint8 再读回 float 0..1。"""
    center = n * STEP + BAR_W / 2.0
    profile = np.exp(-0.5 * ((xs - center) / SIGMA) ** 2)
    u8 = (profile * 255.0).astype(np.uint8)
    return u8.astype(np.float32) / 255.0


def centroid(row):
    """与 anr_multi_geometry.py 的 centroid() 一致：阈值 0.5 的像素索引均值。"""
    idx = np.flatnonzero(row > 0.5)
    return float(idx.mean()) if idx.size else None


def measure(t, k):
    """对 pair (k, k+1) 的理想 t 混合帧反推 t。"""
    mix = (1.0 - t) * bar_row(k) + t * bar_row(k + 1)
    c = centroid(mix)
    if c is None:
        return None
    return (c - (k * STEP + BAR_W / 2.0)) / float(STEP)


def main():
    # 与 anr_multi_geometry.py 相同的稳定对区间：2 <= k < FRAMES-2（FRAMES=41）。
    ks = range(2, 39)

    # 读 ANR 实测值做对照。
    truth_path = os.path.join(ROOT, "测试数据", "results", "anr_multi_geometry.json")
    anr = {}
    if os.path.exists(truth_path):
        with open(truth_path, encoding="utf-8") as fh:
            data = json.load(fh)
        for rep in data.get("reports", []):
            for s, v in rep.get("slots", {}).items():
                anr[(rep["multi"], int(s))] = v["t_mean"]

    print("多倍  槽  t_理想   重心法(真值帧)   偏差      ANR实测")
    print("-" * 66)
    for mult in range(2, 7):
        for s in range(1, mult):
            t_ideal = s / float(mult)
            vals = [v for v in (measure(t_ideal, k) for k in ks) if v is not None]
            t_meas = float(np.mean(vals))
            err = t_meas - t_ideal
            anr_v = anr.get((mult, s))
            anr_s = "%.4f" % anr_v if anr_v is not None else "   -   "
            print("%d×   %d  %.4f     %.4f          %+.4f    %s" %
                  (mult, s, t_ideal, t_meas, err, anr_s))

    print()
    print("解读：若 '重心法(真值帧)' 一列与 'ANR实测' 列的偏差同号同量级，")
    print("则 ±0.04 的偏差来自重心法（阈值 0.5 截断 + 像素索引取整），非 ANR 生成错误。")


if __name__ == "__main__":
    main()
