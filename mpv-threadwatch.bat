@echo off
rem Open the mpv threadwatch desktop UI (Qt + QWebEngineView).
rem
rem Usage:  mpv-threadwatch.bat
rem         mpv-threadwatch.bat --pid 12345
rem
rem The UI takes its target from the process dropdown, or you type a full mpv
rem command line in the bottom bar and press "start and sample".
rem
rem Interpreter: THREADWATCH_PY wins if set. Otherwise candidates are tried in
rem order and the first one that can import PySide6 + psutil + matplotlib is
rem used (this project's .venv is a VapourSynth env, so it usually does not).

setlocal
set "HERE=%~dp0"
set "HERE=%HERE:~0,-1%"
set "TOOL=%HERE%\tools\mpv_threadwatch"

if not exist "%TOOL%\app\main.py" (
  echo [x] cannot find "%TOOL%\app\main.py"
  echo     this script must sit in the project root next to tools\
  exit /b 1
)

rem ---- mpv's msys DLLs, for a build-msys mpv --------------------------------
if exist "C:\msys64\clang64\bin" set "PATH=C:\msys64\clang64\bin;C:\msys64\usr\bin;%PATH%"

rem ---- pick an interpreter ---------------------------------------------------
set "PY="
set "BAD="
if defined THREADWATCH_PY call :try_py "%THREADWATCH_PY%"
if not defined PY call :try_py "%HERE%\.venv\Scripts\python.exe"
if not defined PY call :try_py "C:\software\Python312\python.exe"
if not defined PY call :try_py "python.exe"
if defined PY goto :run

echo [x] no Python with PySide6 + psutil + matplotlib.
echo.
echo     Tried:
echo %BAD%
echo.
echo     Fix one of these, then run again:
echo       set THREADWATCH_PY=C:\path\to\python.exe
echo       "C:\software\Python312\python.exe" -m pip install PySide6 psutil matplotlib
exit /b 1

:run
echo Using  %PY%
"%PY%" "%TOOL%\app\main.py" %*
exit /b %errorlevel%

rem ---------------------------------------------------------------- helpers
rem %1 = candidate, already quoted. Bare names are looked up on PATH.
:try_py
if defined PY goto :eof
if "%~1"=="" goto :eof
if "%~1"=="python.exe" (
  for %%P in (python.exe) do set "CAND=%%~$PATH:P"
  if not defined CAND goto :miss
) else (
  set "CAND=%~1"
  if not exist "%CAND%" goto :miss
)
"%CAND%" -c "import PySide6, psutil, matplotlib" >nul 2>&1
if errorlevel 1 goto :miss
set "PY=%CAND%"
goto :eof
:miss
set "BAD=%BAD%       %~1"
goto :eof
