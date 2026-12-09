#!/usr/bin/env bash
dll=/clang64/bin/libvapoursynth-script-0.dll
echo "== strings: python/env/path"
strings -a "$dll" | grep -iE 'PYTHON[A-Z_]*|site-packages|vapoursynth\.py|libpython|python3' | sort -u | head -30
echo "== strings: error texts"
strings -a "$dll" | grep -iE 'failed|unable|error|cannot' | sort -u | head -30
