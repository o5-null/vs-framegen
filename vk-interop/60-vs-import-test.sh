#!/usr/bin/env bash
set -eu
export PATH=/clang64/bin:/usr/bin:$PATH
ROOT=/e/code/dlssg-vfi/vk-interop
INC=/c/msys64/clang64/lib/python3.14/site-packages/vapoursynth/include
cd "$ROOT/test"
clang -O1 -g -DVS_USE_LATEST_API -o vs_import_test.exe vs_import_test.c -I"$INC" -I/clang64/include \
  -L"$ROOT/vs-build82" -lvapoursynth -lvulkan-1
echo "built"
./vs_import_test.exe > vs_import_test.log 2>&1 && rc=0 || rc=$?
echo "rc=$rc" >> vs_import_test.log
cat vs_import_test.log
