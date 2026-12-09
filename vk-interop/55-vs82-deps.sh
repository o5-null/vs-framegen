#!/usr/bin/env bash
set -u
SP=/clang64/lib/python3.14/site-packages/vapoursynth
echo "== libvapoursynth deps"
objdump -p "$SP/libvapoursynth.dll" | grep 'DLL Name'
for d in libc++.dll libzimg-2.dll libz-1.dll libp2p.dll libssl-3-x64.dll libcrypto-3-x64.dll; do
  [ -f "/clang64/bin/$d" ] && cp -v "/clang64/bin/$d" "$SP/" || true
done
echo "== vspipe version"
"$SP/vspipe.exe" --version 2>&1 | head -3
