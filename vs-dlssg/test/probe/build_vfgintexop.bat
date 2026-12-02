@echo off
rem Builds the CUDA/D3D11 texture interop probe (vfgintexop.cpp). No CUDA SDK: nvcuda.dll is loaded
rem through GetProcAddress, so the driver API structs live in the probe itself.
rem Usage: build_vfgintexop.bat  (from vs-dlssg\test\probe)
setlocal
if not defined VCVARS set VCVARS=C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat
call "%VCVARS%" >nul || exit /b 1
cl /nologo /std:c++17 /utf-8 /EHsc /O2 /MD /arch:AVX2 vfgintexop.cpp /Fe:vfgintexop.exe /link d3d11.lib dxgi.lib
exit /b %errorlevel%
