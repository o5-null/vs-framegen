#!/bin/bash
f=/e/code/dlssg-vfi/work/vk-interop/test/vk_cuda_image.c
sed -i 's|    LOADC(cuStreamSynchronize, "cuStreamSynchronize");|    LOADC(cuStreamSynchronize, "cuStreamSynchronize");\n    LOADC(cuGetErrorString, "cuGetErrorString");|' "$f"
sed -i 's|!pcuMemcpy2DAsync_v2||pcuArrayCreate_v2||pcuStreamSynchronize){|!pcuMemcpy2DAsync_v2||!pcuArrayCreate_v2||!pcuStreamSynchronize||!pcuGetErrorString){|' "$f"
grep -n "cuGetErrorString" "$f"
