"""Load-only check for the CPU-only vvfg build (bin/vvfg_cpu.dll).

Separate from plugins_load.py because it registers the same namespace as bin/vvfg.dll, and one
process cannot hold two plugins under com.vapoursynth.vvfg. The point is that the variant a machine
without CUDA gets still registers, on both an old and a new core.
"""
import sys

import vapoursynth as vs

core = vs.core
print(core.version())
core.std.LoadPlugin(path="E:/code/dlssg-vfi/vs-dlssg/bin/vvfg_cpu.dll")
has = getattr(core, "vvfg", None) is not None and getattr(core.vvfg, "FrameGen", None) is not None
print("vvfg_cpu: loaded, FrameGen=", has)
print("RESULT", "PASS" if has else "FAIL")
sys.exit(0 if has else 1)
