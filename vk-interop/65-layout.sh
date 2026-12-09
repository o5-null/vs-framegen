#!/usr/bin/env bash
set -u
SP=/clang64/lib/python3.14/site-packages/vapoursynth
echo "== package dir"
ls "$SP" | head -40
echo "== package lib"
ls "$SP/lib" 2>/dev/null
echo "== clang64 lib vsscript"
ls /clang64/lib | grep -i vsscript || true
echo "== VSSCRIPT_API_VERSION in header"
grep -n 'VSSCRIPT_API_VERSION' "$SP/include/VSScript4.h"
