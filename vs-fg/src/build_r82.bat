@echo off
rem Rebuild only vdlssg against the R82 headers; output goes to bin\vdlssg_r82.dll
rem so the deployed plugin in bin\vdlssg.dll stays untouched.
setlocal
set ROOT=%~dp0
set NGX_SDK=%ROOT%..\..\ngxsdk
set VS_INCLUDE=C:\msys64\clang64\lib\python3.14\site-packages\vapoursynth\include
set VCVARS=C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat

if not exist "%NGX_SDK%\include\nvsdk_ngx.h" (echo no ngx & exit /b 1)
if not exist "%VS_INCLUDE%\VapourSynth4.h" (echo no vs headers & exit /b 1)
if not exist "%VCVARS%" (echo no vcvars & exit /b 1)

call "%VCVARS%" >nul
if not exist "%ROOT%..\obj\r82" mkdir "%ROOT%..\obj\r82"
pushd "%ROOT%"

cl /nologo /std:c++17 /utf-8 /EHsc /O2 /MD /arch:AVX2 /W3 /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /DFG_PLUGIN_VDLSSG /DVS_USE_LATEST_API /I"%ROOT%." /I"%NGX_SDK%\include" /I"%VS_INCLUDE%" /I"%ROOT%..\third_party\nvof" /Fo:"%ROOT%..\obj\r82\\" /Fe:"%ROOT%..\bin\vdlssg_r82.dll" common\frame_gen.cpp common\fg_create.cpp common\fg_filter.cpp common\fg_props.cpp common\fg_scene.cpp engines\ngx\ngx_session.cpp engines\ngx\sr_session.cpp gpu\d3d12\d3d12_ctx.cpp gpu\d3d12\nvof_motion.cpp engines\ngx\bridge.cpp engines\ngx\bridge_pipeline.cpp common\dispatch.cpp /link /DLL /SUBSYSTEM:WINDOWS /LIBPATH:"%NGX_SDK%\lib\Windows_x86_64\x64" nvsdk_ngx_d.lib d3d12.lib d3d11.lib dxgi.lib d3dcompiler.lib advapi32.lib user32.lib shell32.lib ole32.lib version.lib

set RC=%errorlevel%
popd
exit /b %RC%
