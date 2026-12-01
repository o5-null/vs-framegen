@echo off
rem Builds the one-off DLSS super-resolution probe (srprobe.cpp) against the NGX SDK.
rem Usage: build.bat  (from vs-dlssg\test\probe)
setlocal
set ROOT=%~dp0..\..\..\
set NGX_SDK=%ROOT%ngxsdk
if not defined VCVARS set VCVARS=C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat
call "%VCVARS%" >nul || exit /b 1
cl /nologo /std:c++17 /utf-8 /EHsc /O2 /MD /I"%NGX_SDK%\include" srprobe.cpp ^
  /Fe:srprobe.exe /link /LIBPATH:"%NGX_SDK%\lib\Windows_x86_64\x64" ^
  nvsdk_ngx_d.lib d3d12.lib dxgi.lib d3dcompiler.lib user32.lib advapi32.lib
exit /b %errorlevel%
