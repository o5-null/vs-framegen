#!/usr/bin/env bash
out=/e/code/dlssg-vfi/vk-interop/exports.txt
: > "$out"
for f in /clang64/bin/libvapoursynth.dll /clang64/bin/libvapoursynth-script-0.dll; do
  echo "== $f" >> "$out"
  objdump -p "$f" >> "$out" 2>&1
done
grep -iE 'getVSScript|vsscript_|PyInit|getVSAPI' "$out" | head -20
echo "---- size"
wc -l "$out"
