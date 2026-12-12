@echo off
REM Build the minimal Vulkan-NGX probe. Run from this folder.
call "C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
cl /nologo /std:c++17 /EHsc /O2 /MD /utf-8 ^
  /I "..\..\ngxsdk\include" ^
  /I "C:\software\Vulkan-sdk\Include" ^
  ngxvk_probe.cpp ^
  /Fe:"..\obj\ngxvk_probe.exe" ^
  /link /LIBPATH:"C:\software\Vulkan-sdk\Lib" vulkan-1.lib
