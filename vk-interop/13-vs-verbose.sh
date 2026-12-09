#!/usr/bin/env bash
source /e/code/dlssg-vfi/vk-interop/env.sh
cd /e/code/dlssg-vfi/vk-interop/test
PYTHONVERBOSE=2 ./vs_api_probe.exe > /e/code/dlssg-vfi/vk-interop/test/vs_verbose.log 2>&1
echo rc=$?
tail -40 /e/code/dlssg-vfi/vk-interop/test/vs_verbose.log
