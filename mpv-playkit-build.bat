@echo off
chcp 65001 >nul


set "HERE=%~dp0"
set "HERE=%HERE:~0,-1%"
set "SCRIPT=%HERE%\mpv_playkit_build.py"

if not exist "%SCRIPT%" (
  echo [x] 找不到 %SCRIPT%
  echo     本脚本必须和 mpv_playkit_build.py 放在同一个目录。
  exit /b 1
)

if defined UV goto :have_uv
where uv >nul 2>&1
if not errorlevel 1 (
  set "UV=uv"
  goto :have_uv
)
if exist "%USERPROFILE%\.local\bin\uv.exe" (
  set "UV=%USERPROFILE%\.local\bin\uv.exe"
  goto :have_uv
)
if exist "%LOCALAPPDATA%\uv\uv.exe" (
  set "UV=%LOCALAPPDATA%\uv\uv.exe"
  goto :have_uv
)

echo [x] 找不到 uv
echo     装法: powershell -c "irm https://astral.sh/uv/install.ps1 ^| iex"
echo     或用 set UV=C:\path\to\uv.exe 指定。
exit /b 1

:have_uv
rem --no-project：不吃本目录的 pyproject；--with pyyaml：构建链唯一的第三方依赖。
"%UV%" run --no-project --with pyyaml "%SCRIPT%" %*
exit /b %errorlevel%
