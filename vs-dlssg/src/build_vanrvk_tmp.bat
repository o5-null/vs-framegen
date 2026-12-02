@echo off
call "C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "E:\code\dlssg-vfi\vs-dlssg\src"
if not exist "..\obj\vanrvk" mkdir "..\obj\vanrvk"
cl /nologo /std:c++17 /utf-8 /EHsc /O2 /MD /arch:AVX2 /W3 /DNDEBUG /DFG_PLUGIN_VANRVK /DVS_USE_LATEST_API /I"E:\code\dlssg-vfi\ngxsdk\include" /I"E:\code\VFI\.venv\Lib\site-packages\vapoursynth\include" /I"..\third_party\nvof" /I"C:\software\Vulkan-sdk\Include" /Fo:"..\obj\vanrvk\\" /Fe:"..\bin\vanrvk.dll" frame_gen.cpp fg_create.cpp fg_filter.cpp fg_props.cpp fg_scene.cpp anr_vk_session.cpp /link /DLL /SUBSYSTEM:WINDOWS /LIBPATH:"E:\code\dlssg-vfi\ngxsdk\lib\Windows_x86_64\x64" /LIBPATH:"C:\software\Vulkan-sdk\Lib" nvsdk_ngx_d.lib d3d12.lib dxgi.lib d3dcompiler.lib vulkan-1.lib advapi32.lib user32.lib shell32.lib ole32.lib version.lib
exit /b %errorlevel%
