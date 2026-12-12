"""k7 side: FRAMEGEN_SR_SIZE / FRAMEGEN_VPY argument contract for the cap spelling."""
import sys
sys.path.insert(0, 'E:/code/dlssg-vfi/k7sfunc/src')
import k7sfunc.mod_framegen as fg
import k7sfunc.mod_vpy as vpy
import inspect

cases = [('1080', 1280, 720, '1920x1080'), ('h:1080', 1280, 720, '1920x1080'),
         ('w:1920', 1280, 720, '1920x1080'), ('h:1080,w:1920', 1280, 720, '1920x1080'),
         ('h:1080,w:1920', 3840, 2160, ''), ('1080', 1920, 1080, ''),
         ('dlaa', 1280, 720, ''), ('', 1280, 720, ''), ('2x', 640, 360, '1280x720')]
bad = 0
for spec, w, h, want in cases:
    got = fg.FRAMEGEN_SR_SIZE(spec, w, h)
    ok = got == want
    bad += 0 if ok else 1
    print(('ok  ' if ok else 'FAIL') + f' {spec!r} @{w}x{h} -> {got!r} (want {want!r})')

print('sr_order defaults:',
      inspect.signature(vpy.FRAMEGEN_VPY).parameters['sr_order'].default,
      inspect.signature(fg.DLSSG_NV).parameters['sr_order'].default,
      inspect.signature(fg.FRAMEGEN_HUB).parameters['sr_order'].default)
print('sharp spec:', vpy._FRAMEGEN_VALUE_SPECS.get('sr_sharpness'),
      inspect.signature(vpy.FRAMEGEN_VPY).parameters['sr_sharpness'].default)
sys.exit(1 if bad else 0)
