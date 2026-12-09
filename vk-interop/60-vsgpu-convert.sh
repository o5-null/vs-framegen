#!/usr/bin/env bash
# 跑 GPU 转换核的对照测试（ToRGB 对 CPU 公式 + 往返误差）。
set -u
export PATH=/clang64/lib/python3.14/site-packages/vapoursynth:/clang64/bin:/usr/bin
cd /e/code/dlssg-vfi/vk-interop/test
python vsgpu_convert.py 2>&1 | tail -20
