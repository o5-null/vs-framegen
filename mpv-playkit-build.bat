@echo off
rem ===========================================================================
rem  mpv-playkit 构建助手（薄壳）
rem
rem  真正的逻辑在 mpv_playkit_build.py，这里只负责：
rem    * 切到 UTF-8 控制台（脚本里也有，但先切一下保证 uv 自己的输出不乱码）
rem    * 找到 uv（PATH -> %USERPROFILE%\.local\bin -> %LOCALAPPDATA%\uv）
rem    * uv run --no-project --with pyyaml mpv_playkit_build.py %*
rem
rem  用法: mpv-playkit-build.bat [动作] [附加参数...]
rem    1/local  2/release  3/pack  4/smoke  5/regress  a/all
rem    c/config  d/dev  x/cl  p/pin  6/status  8/clean  s/shell
rem    x/cl 只重编本地插件 DLL（vs-fg + vsaji，MSVC cl），不装配/不打包
rem    不带动作 = 交互菜单
rem ===========================================================================
chcp 65001 >nul
setlocal EnableExtensions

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
