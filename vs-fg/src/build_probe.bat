@echo off
rem Build + run the CUDA external-memory import quota probe (vsgpucopy diagnosis).
setlocal
set ROOT=%~dp0
set CUDA_ROOT=C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v13.2
set VCVARS=C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat

if not exist "%CUDA_ROOT%\include\cuda.h" (echo no cuda.h & exit /b 1)
if not exist "%ROOT%..\obj" mkdir "%ROOT%..\obj"
pushd "%ROOT%"

call "%VCVARS%" >nul
cl /nologo /std:c++17 /utf-8 /EHsc /O2 /MD /W3 /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /I"%CUDA_ROOT%\include" /Fo:"%ROOT%..\obj\\" /Fe:"%ROOT%..\bin\import_probe.exe" experiments\import_probe.cpp /link /LIBPATH:"%CUDA_ROOT%\lib\x64" cuda.lib

set RC=%errorlevel%
popd
exit /b %RC%
