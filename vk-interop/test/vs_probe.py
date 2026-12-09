import vapoursynth as vs

print("file:", vs.__file__)
names = [n for n in dir(vs) if not n.startswith("_")]
print("count:", len(names))
print("names:", names)
# 尝试常见的 core 属性访问方式，确认 API 版本
core = vs.core
for attr in ("version_number", "version_string", "version", "num_threads"):
    try:
        print(attr, "=", getattr(core, attr))
    except Exception as exc:  # noqa: BLE001 - 诊断用途
        print(attr, "ERR", exc)
