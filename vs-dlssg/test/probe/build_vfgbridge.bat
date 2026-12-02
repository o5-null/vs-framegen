@echo off
rem Builds the ABI 4 probe for vvfg's zero-copy VFG bridge (vfgbridge.cpp).
rem Usage: build_vfgbridge.bat  (from vs-dlssg\test\probe)
setlocal
if not defined VCVARS set VCVARS=C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat
call "%VCVARS%" >nul || exit /b 1
cl /nologo /std:c++17 /utf-8 /EHsc /O2 /MD /arch:AVX2 vfgbridge.cpp /Fe:vfgbridge.exe /link d3d11.lib dxgi.lib
exit /b %errorlevel%
