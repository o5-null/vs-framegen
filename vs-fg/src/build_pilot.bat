@echo off
rem Build the R82 GPU pilot plugin (vsgpucopy) as bin\vsgpucopy.dll plus bin\vsgpu_kernels.cubin
setlocal
set ROOT=%~dp0
set VS_INCLUDE=C:\msys64\clang64\lib\python3.14\site-packages\vapoursynth\include
set VULKAN_SDK=C:\software\Vulkan-sdk
set CUDA_ROOT=C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v13.2
set CUDA_INC=%CUDA_ROOT%\include
set VCVARS=C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat

if not exist "%VS_INCLUDE%\VapourSynth4.h" (echo no vs headers & exit /b 1)
if not exist "%CUDA_INC%\cuda.h" (echo no cuda.h & exit /b 1)
if not exist "%CUDA_ROOT%\bin\nvcc.exe" (echo no nvcc & exit /b 1)
if not exist "%ROOT%..\bin" mkdir "%ROOT%..\bin"
if not exist "%ROOT%..\obj\pilot" mkdir "%ROOT%..\obj\pilot"

pushd "%ROOT%"

rem Kernels: RTX 3080 is sm_86, so the cubin has to be built for it.
"%CUDA_ROOT%\bin\nvcc.exe" -I"%ROOT%." -Xcompiler /utf-8 -cubin -arch=sm_86 -o "%ROOT%..\bin\vsgpu_kernels.cubin" engines\vfg\yuv_kernels.cu
if errorlevel 1 (popd & exit /b 1)

call "%VCVARS%" >nul
cl /nologo /std:c++17 /utf-8 /EHsc /O2 /MD /arch:AVX2 /W3 /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /DVS_USE_LATEST_API /I"%ROOT%." /I"%VS_INCLUDE%" /I"%VULKAN_SDK%\Include" /I"%CUDA_INC%" /Fo:"%ROOT%..\obj\pilot\\" /Fe:"%ROOT%..\bin\vsgpucopy.dll" experiments\vsgpu_pilot.cpp gpu\vsgpu_cu.cpp experiments\vsgpu_detect.cpp engines\vfg\vfg_session.cpp engines\vfg\vfg_plugin_pin.cpp engines\vfg\vfg_reuse.cpp common\cpu_schedule.cpp common\dispatch.cpp /link /DLL /SUBSYSTEM:WINDOWS /LIBPATH:"%VULKAN_SDK%\Lib" vulkan-1.lib advapi32.lib

set RC=%errorlevel%
popd
exit /b %RC%
