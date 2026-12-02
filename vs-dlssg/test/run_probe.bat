@echo off
setlocal
set PROBE_BB=97
"%~dp0..\obj\ngxvk_probe.exe" --path vulkan-packed
echo EXIT=%ERRORLEVEL%
