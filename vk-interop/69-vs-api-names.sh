#!/usr/bin/env bash
# 查询 R82 python API 里的常量名（格式枚举）
source "$(dirname "$0")/env.sh"
cd "$ROOT"
/clang64/bin/python3.14 - <<'PY'
import vapoursynth as vs
names = [n for n in dir(vs) if 'YUV420' in n or n.startswith('Preset')]
print("names:", names[:12])
core = vs.core
print("version:", vs.VapourSynthVersion)
try:
    print("GPUUpload:", hasattr(core.std, "GPUUpload"))
except Exception as exc:
    print("core err:", exc)
fmt = getattr(vs, "PresetVideoFormat", None)
print("PresetVideoFormat:", fmt)
if fmt is not None:
    print("members:", [n for n in dir(fmt) if '420' in n][:8])
PY
