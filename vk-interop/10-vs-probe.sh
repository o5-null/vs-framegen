#!/usr/bin/env bash
# VS 运行时自检：Python 侧常量与 API 版本，vspipe 最小图
set -u
export MSYSTEM=CLANG64
export PATH=/clang64/bin:/usr/bin:$PATH
export PYTHONHOME=/clang64
export PYTHONPATH=/clang64/lib/python3.14/site-packages
cat > /tmp/vs_probe.py <<'EOF'
import vapoursynth as vs
print("version", vs.__version__)
names = [n for n in dir(vs) if "420" in n or "P8" in n]
print("consts", names[:15])
core = vs.core
print("core API", core.version_number, core.version_string)
clip = core.std.BlankClip(width=64, height=64, format=0, length=3)  # 0 = GRAY8
print("frame", clip.get_frame(0).format.name)
EOF
/clang64/bin/python.exe /tmp/vs_probe.py 2>&1 | head -20
