#!/usr/bin/env bash
set -u
ROOT=/e/code/dlssg-vfi/vk-interop
cd "$ROOT/test"
echo "== vdlssg_r82 via VSScript (默认 flag=0, 会自动下载)"
./vs_gpu_consume.exe vdlssg_r82.vpy 20 2>&1 | tail -20
