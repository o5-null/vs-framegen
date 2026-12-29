@echo off
rem Build the vs-fg plugins with CMake + Ninja (parallel and incremental).
rem One DLL per engine: every plugin is a single engine fixed at compile time (profiles.h),
rem so a package never carries a model it cannot run. Needs MSVC x64, CMake, Ninja, NGX SDK,
rem VapourSynth R82 headers. Override with env: NGX_SDK, VS_INCLUDE, VCVARS, VULKAN_SDK, CUDA_PATH,
rem VS_R82_INCLUDE.
rem
rem Usage: build.bat [target ...]
rem   no arguments : configure and build every DLL and the CUDA cubins
rem   target names : build only those targets (e.g. build.bat vvfg)
rem
rem The GPU-resident branch (vdlssg/vxessfg/vvfg) is picked automatically when VS_R82_INCLUDE
rem has VSVulkan4.h and CUDA_PATH has cuda.h + nvcc.exe; without either the same sources build
rem the CPU-only plugin and resident= is rejected at run time instead of being ignored.
setlocal
set ROOT=%~dp0

if "%NGX_SDK%"=="" set NGX_SDK=%ROOT%..\..\ngxsdk
if "%VS_INCLUDE%"=="" set VS_INCLUDE=%ROOT%..\..\.venv\Lib\site-packages\vapoursynth\include
if "%VCVARS%"=="" set VCVARS=C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat
if "%VULKAN_SDK%"=="" set VULKAN_SDK=C:\software\Vulkan-sdk
if "%VS_R82_INCLUDE%"=="" set VS_R82_INCLUDE=C:\msys64\clang64\lib\python3.14\site-packages\vapoursynth\include
if "%CUDA_PATH%"=="" set CUDA_PATH=C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v13.2

if not exist "%NGX_SDK%\include\nvsdk_ngx.h" goto no_ngx
if not exist "%VS_INCLUDE%\VapourSynth4.h" goto no_vs
if not exist "%VCVARS%" goto no_vcvars
if not exist "%VULKAN_SDK%\Include\vulkan\vulkan.h" goto no_vulkan

where cmake >nul 2>nul
if errorlevel 1 goto no_cmake
where ninja >nul 2>nul
if errorlevel 1 goto no_ninja

call "%VCVARS%" >nul
if errorlevel 1 goto vcvars_failed
if not exist "%ROOT%..\bin" mkdir "%ROOT%..\bin"
set BUILD=%ROOT%..\obj\ninja
if not exist "%BUILD%" mkdir "%BUILD%"
pushd "%ROOT%"

cmake -S "%ROOT%." -B "%BUILD%" -G Ninja -DCMAKE_BUILD_TYPE=Release ^
  -DNGX_SDK="%NGX_SDK%" -DVS_INCLUDE="%VS_INCLUDE%" -DVS_R82_INCLUDE="%VS_R82_INCLUDE%" ^
  -DVULKAN_SDK="%VULKAN_SDK%" -DCUDA_PATH="%CUDA_PATH%" || goto build_failed

if "%~1"=="" (
  cmake --build "%BUILD%" --parallel || goto build_failed
) else (
  cmake --build "%BUILD%" --parallel --target %* || goto build_failed
)

popd
exit /b 0

:build_failed
echo [build] failed
popd
exit /b 1

:no_ngx
echo [build] NGX SDK not found, set NGX_SDK. Tried: %NGX_SDK%
exit /b 1

:no_vs
echo [build] VapourSynth headers not found, set VS_INCLUDE. Tried: %VS_INCLUDE%
exit /b 1

:no_vcvars
echo [build] vcvars64.bat not found, set VCVARS. Tried: %VCVARS%
exit /b 1

:vcvars_failed
echo [build] vcvars64.bat failed to run, check VCVARS. Tried: %VCVARS%
exit /b 1

:no_vulkan
echo [build] Vulkan headers not found, set VULKAN_SDK. Tried: %VULKAN_SDK%
exit /b 1

:no_cmake
echo [build] cmake not found in PATH
exit /b 1

:no_ninja
echo [build] ninja not found in PATH
exit /b 1
