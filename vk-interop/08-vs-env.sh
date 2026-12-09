#!/usr/bin/env bash
# 摸底 VapourSynth 运行时（MSYS2 clang64）
export MSYSTEM=CLANG64
export PATH=/clang64/bin:/usr/bin:$PATH
pacman -Q 2>/dev/null | grep -i -E "vapour|python" || echo "no pacman hits"
ls -l /clang64/bin/vspipe.exe /clang64/lib/libvapoursynth*.dll 2>&1 | head
/clang64/bin/python.exe -c 'import vapoursynth as vs; print("VS", vs.__version__)'
/clang64/bin/python.exe -c 'import vapoursynth as vs; print([x for x in dir(vs) if "Frame" in x or "Compute" in x])'
