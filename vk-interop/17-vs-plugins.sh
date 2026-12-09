#!/usr/bin/env bash
# 查看 VapourSynth 已加载插件与 autoload 目录（判断 vdlssg/mvtools 是否可用）
set -u
export PATH=/clang64/bin:/usr/bin:$PATH
cat > /tmp/plugins.py <<'EOF'
import vapoursynth as vs
core = vs.core
print("core:", core.version_number, core.version)
try:
    names = sorted({p.namespace for p in core.plugins()})
    print("plugins:", names)
except Exception as exc:  # noqa: BLE001
    print("plugins ERR", exc)
print("has vdlssg:", hasattr(core, "vdlssg"))
print("has mv:", hasattr(core, "mv"))
EOF
/clang64/bin/vspipe.exe --info /dev/null >/dev/null 2>&1
/clang64/bin/python.exe /tmp/plugins.py 2>&1 | tail -8
echo "== autoload dirs"
ls -d /clang64/lib/vapoursynth 2>/dev/null && ls /clang64/lib/vapoursynth | head -20
