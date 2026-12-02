@echo off
setlocal
call "C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
cl /nologo /std:c++17 /utf-8 /EHsc /O2 /MD vpc2020.cpp /Fe:vpc2020.exe /link d3d11.lib dxgi.lib
echo EXIT=%errorlevel%
