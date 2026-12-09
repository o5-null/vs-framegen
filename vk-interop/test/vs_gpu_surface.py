import vapoursynth as vs

c = vs.core
print("gpu-ish filters:", sorted(n for n in dir(c) if "GPU" in n or "gpu" in n))
for ns in ("std", "resize", "fmtc"):
    try:
        mod = getattr(c, ns)
        print(ns, ":", sorted(n for n in dir(mod) if not n.startswith("_")))
    except Exception as e:
        print(ns, "unavailable:", e)
