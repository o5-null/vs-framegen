#!/usr/bin/env bash
export PATH=/clang64/bin:/usr/bin:$PATH
echo "== lib-dynload zlib"
ls /clang64/lib/python3.14/lib-dynload/ | grep -iE 'zlib' || echo "(none)"
echo "== import zlib with python.exe"
/clang64/bin/python.exe -c 'import zlib; print(getattr(zlib,"__file__","builtin"), zlib.ZLIB_VERSION)'
echo "== builtins"
/clang64/bin/python.exe -c 'import sys; print([m for m in sys.builtin_module_names if "zlib" in m])'
echo "== python.exe deps"
objdump -p /clang64/bin/python.exe | grep 'DLL Name' | head -10
