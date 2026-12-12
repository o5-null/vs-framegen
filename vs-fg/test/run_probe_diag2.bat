@echo off
setlocal
set PROBE_BB=97
set PROBE_NOREL=1
set PROBE_NOSHUT=1
"%~dp0..\obj\ngxvk_probe.exe" --path vulkan-packed
echo EXIT=%ERRORLEVEL%
set PROBE_NOKILL=
