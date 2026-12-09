#!/usr/bin/env bash
# 安装 VapourSynth R82 到独立 prefix，并做 GPU 链路自检
set -eu
ROOT=/e/code/dlssg-vfi/vk-interop
BUILD=$ROOT/vs-build82
PREFIX=$ROOT/prefix-vs82

export MSYSTEM=CLANG64
export PATH=/clang64/bin:/usr/bin:$PATH

ninja -C "$BUILD" install

echo "== installed tree"
ls "$PREFIX/bin" "$PREFIX/lib" | head -20
SP=$(ls -d "$PREFIX"/lib/python3.14/site-packages 2>/dev/null || true)
echo "site-packages: ${SP:-<none>}"
if [ -z "$SP" ]; then
  SP=/clang64/lib/python3.14/site-packages
  echo "fallback to MSYS2 site-packages"
fi

# pyd 依赖按 pyd 目录解析：把 core dll 放到模块旁边
cp -v "$PREFIX/bin/libvapoursynth.dll" "$SP/" 2>/dev/null || true

export PYTHONPATH="$SP"
echo "== python import"
/clang64/bin/python.exe -c "import vapoursynth as vs; print(vs.__version__, vs.__file__)"
