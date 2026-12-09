import vapoursynth as vs

core = vs.core
devs = core.vulkan_devices
print(type(devs), len(devs))
for d in devs:
    print(d)
