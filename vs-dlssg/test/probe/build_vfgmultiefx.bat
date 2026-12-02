@echo off
rem Builds the multi-effect VFG probe (vfgmultiefx.cpp). No CUDA SDK and no NGX SDK: the probe
rem includes vfg_session.cpp, which loads nvcuda/NVVideoEffects/NVCVImage through GetProcAddress.
rem Usage: build_vfgmultiefx.bat  (from vs-dlssg\test\probe)
setlocal
if not defined VCVARS set VCVARS=C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat
call "%VCVARS%" >nul || exit /b 1
cl /nologo /std:c++17 /utf-8 /EHsc /O2 /MD /arch:AVX2 vfgmultiefx.cpp /Fe:vfgmultiefx.exe /link dxgi.lib
exit /b %errorlevel%
