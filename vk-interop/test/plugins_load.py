"""Load-only check for every plugin DLL this tree builds.

No frames are requested: LoadPlugin either registers the namespace or the plugin is missing. That is
enough to catch a registration that a profile's compile-time change broke (the 4.3-only argument
modifier, a namespace collision), and cheap enough that it never becomes a GPU task.
"""
import importlib.util
import sys

import vapoursynth as vs

BIN = "E:/code/dlssg-vfi/vs-dlssg/bin"
NAMES = ["vdlssg", "vxessfg", "vvfg", "vfsr4", "vanr", "vanrvk"]
# vvfg_cpu is the same namespace as vvfg, so it cannot load in the same process; its check is a
# separate run (test/plugins_load_cpu.py).

core = vs.core
print(core.version())
ok = True
for name in NAMES:
    path = f"{BIN}/{name}.dll"
    try:
        core.std.LoadPlugin(path=path)
        fn = "FrameGen" if hasattr(core, name) else "?"
        print(f"{name}: loaded, FrameGen={getattr(getattr(core, name, None), 'FrameGen', None) is not None}")
        if getattr(core, name, None) is None:
            ok = False
    except Exception as exc:  # noqa: BLE001 - the point is to report, not to handle
        print(f"{name}: FAILED {exc}")
        ok = False
print("RESULT", "PASS" if ok else "FAIL")
sys.exit(0 if ok else 1)
