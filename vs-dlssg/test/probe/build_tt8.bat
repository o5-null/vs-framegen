@echo off
rem Builds tt8.cpp: the plugin's frame generator with sr= on the same path the filter takes, so the
rem crash that lands in the plugin's host-side loops can be reproduced outside VapourSynth.
rem /Zi keeps a PDB, which is what names the function when it faults.
rem Usage: build_tt8.bat (from vs-dlssg\test\probe)
setlocal
if not defined VCVARS set VCVARS=C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat
call "%VCVARS%" >nul || exit /b 1
cl /nologo /std:c++17 /utf-8 /EHsc /O2 /Zi /MD /arch:AVX2 /D_CRT_SECURE_NO_WARNINGS ^
   /DFG_PLUGIN_VDLSSG /DVS_USE_LATEST_API ^
   /I..\..\src /I..\..\..\ngxsdk\include ^
   /IE:\code\VFI\.venv\Lib\site-packages\vapoursynth\include ^
   /I..\..\third_party\nvof tt8.cpp ^
   ..\..\src\frame_gen.cpp ..\..\src\fg_create.cpp ..\..\src\fg_filter.cpp ..\..\src\fg_props.cpp ^
   ..\..\src\fg_scene.cpp ..\..\src\ngx_session.cpp ..\..\src\sr_session.cpp ..\..\src\sr_variant.cpp ^
   ..\..\src\d3d12_ctx.cpp ..\..\src\nvof_motion.cpp ..\..\src\bridge.cpp ^
   ..\..\src\bridge_pipeline.cpp ..\..\src\dispatch.cpp /Fe:tt8.exe ^
   /link /DEBUG /LIBPATH:..\..\..\ngxsdk\lib\Windows_x86_64\x64 ^
   nvsdk_ngx_d.lib d3d12.lib dxgi.lib d3dcompiler.lib user32.lib advapi32.lib
exit /b %errorlevel%
