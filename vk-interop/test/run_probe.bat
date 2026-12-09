@echo off
call C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat >nul
cd /d E:\code\dlssg-vfi\work\vk-interop\test
cl /nologo /EHsc /O2 cu_d3d12_probe.cpp /Fe_probe.exe d3d12.lib dxgi.lib ole32.lib
if errorlevel 1 exit /b 1
_probe.exe
