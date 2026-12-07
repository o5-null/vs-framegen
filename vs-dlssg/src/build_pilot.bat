@echo off
rem Build the R82 GPU zero-copy pilot plugin (vsgpucopy) as bin\vsgpucopy.dll
setlocal
set ROOT=%~dp0
set VS_INCLUDE=C:\msys64\clang64\lib\python3.14\site-packages\vapoursynth\include
set VULKAN_SDK=C:\software\Vulkan-sdk
set CUDA_INC=C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v13.2\include
set VCVARS=C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat

if not exist "%VS_INCLUDE%\VapourSynth4.h" (echo no vs headers & exit /b 1)
if not exist "%CUDA_INC%\cuda.h" (echo no cuda.h & exit /b 1)

call "%VCVARS%" >nul
if not exist "%ROOT%..\obj\pilot" mkdir "%ROOT%..\obj\pilot"
pushd "%ROOT%"

cl /nologo /std:c++17 /utf-8 /EHsc /O2 /MD /arch:AVX2 /W3 /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /DVS_USE_LATEST_API /I"%VS_INCLUDE%" /I"%VULKAN_SDK%\Include" /I"%CUDA_INC%" /Fo:"%ROOT%..\obj\pilot\\" /Fe:"%ROOT%..\bin\vsgpucopy.dll" vsgpu_pilot.cpp /link /DLL /SUBSYSTEM:WINDOWS /LIBPATH:"%VULKAN_SDK%\Lib" vulkan-1.lib advapi32.lib

set RC=%errorlevel%
popd
exit /b %RC%
