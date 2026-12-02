@echo off
rem Builds the single-context VFG probe (vfgctxprobe.cpp). No CUDA SDK and no NGX SDK: the probe
rem includes vfg_session.cpp, which loads nvcuda/NVVideoEffects/NVCVImage through GetProcAddress.
rem Usage: build_vfgctxprobe.bat  (from vs-dlssg\test\probe)
setlocal
if not defined VCVARS set VCVARS=C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat
call "%VCVARS%" >nul || exit /b 1
cl /nologo /std:c++17 /utf-8 /EHsc /O2 /MD /arch:AVX2 vfgctxprobe.cpp /Fe:vfgctxprobe.exe /link dxgi.lib
exit /b %errorlevel%
