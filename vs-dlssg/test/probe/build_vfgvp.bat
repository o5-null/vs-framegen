@echo off
rem Builds the VideoProcessor YUV<->RGB probe (vfgvp.cpp) used by the zero-copy VFG bridge.
rem Usage: build_vfgvp.bat  (from vs-dlssg\test\probe)
setlocal
if not defined VCVARS set VCVARS=C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat
call "%VCVARS%" >nul || exit /b 1
cl /nologo /std:c++17 /utf-8 /EHsc /O2 /MD /arch:AVX2 vfgvp.cpp /Fe:vfgvp.exe /link d3d11.lib dxgi.lib
exit /b %errorlevel%
