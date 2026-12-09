#!/usr/bin/env bash
# vk-interop 构建环境（MSYS2 clang64）。由 01/02/03 脚本 source。
set -e

export MSYSTEM=CLANG64
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)   # 脚本所在目录，搬动工作区不影响
PREFIX=$ROOT/prefix
export PKG_CONFIG_PATH=$PREFIX/lib/pkgconfig
export PATH=$PREFIX/bin:/clang64/bin:/usr/bin:$PATH
JOBS=${JOBS:-8}

log() { printf '\n=== %s ===\n' "$*"; }
