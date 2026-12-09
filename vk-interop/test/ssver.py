import ctypes

p = r"C:/msys64/clang64/lib/python3.14/site-packages/vapoursynth/libvsscript.dll"
lib = ctypes.CDLL(p)
lib.vsscript_getApiVersion.restype = ctypes.c_int
print("apiver", hex(lib.vsscript_getApiVersion()))
lib.getVSScriptAPI.argtypes = [ctypes.c_int]
lib.getVSScriptAPI.restype = ctypes.c_void_p
for v in (0x40004, 0x40003, 0x40002, 0x40001, 0x40000, 0x30002):
    print(hex(v), lib.getVSScriptAPI(v))
lib.vsscript_init.restype = ctypes.c_int
print("init", lib.vsscript_init())
lib.vsscript_getError.argtypes = [ctypes.c_void_p]
lib.vsscript_getError.restype = ctypes.c_char_p
print("err", lib.vsscript_getError(None))
