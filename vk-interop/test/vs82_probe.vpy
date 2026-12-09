# Probe for the "PlayKit mpv + our R82 core" combination: what core is in the process, whether the
# GPU-side filters exist, and whether a plain script evaluates at all.
import vapoursynth as vs

core = vs.core
print("[probe] core:", core.version())
print("[probe] GPUUpLoad:", hasattr(core.std, "GPUUpLoad"),
      "vdlssg:", hasattr(core, "vdlssg"),
      "vvfg:", hasattr(core, "vvfg"),
      "vxessfg:", hasattr(core, "vxessfg"))
video_in.set_output()
