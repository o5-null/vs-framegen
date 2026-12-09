import vapoursynth as vs
core = vs.core
print("core", core.core_version)
for ns in core.plugins():
    if "vsxexport" in str(ns) or "export" in str(ns).lower():
        print("plugin:", ns, core.plugins()[ns].namespace)
for name in ("BlankClip", "GPUUpload", "BoxBlur"):
    f = getattr(core.std, name, None)
    print(name, "->", f.__doc__ if f else None)
print("Export:", getattr(core.vsxexport, "Export", None).__doc__ if hasattr(core, "vsxexport") else "no vsxexport")
