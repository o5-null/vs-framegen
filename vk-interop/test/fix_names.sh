#!/bin/bash
# 批量替换原型里的 CUDA 调用于新函数指针命名
f=/e/code/dlssg-vfi/work/vk-interop/test/vk_cuda_image.c
sed -i \
 -e 's/\bpInit(/pcuInit(/g' \
 -e 's/\bpGetDev(/pcuDeviceGet(/g' \
 -e 's/\bpCtxCreate(/pcuCtxCreate_v2(/g' \
 -e 's/\bpImportMem(/pcuImportExternalMemory(/g' \
 -e 's/\bpMapMip(/pcuExternalMemoryGetMappedMipmappedArray(/g' \
 -e 's/\bpGetLevel(/pcuMipmappedArrayGetLevel(/g' \
 -e 's/\bpCpy2D(/pcuMemcpy2DAsync_v2(/g' \
 -e 's/\bpArrayCreate(/pcuArrayCreate_v2(/g' \
 -e 's/\bpSync(/pcuStreamSynchronize(/g' \
 -e 's/\bcuImportExternalSemaphore(/pcuImportExternalSemaphore(/g' \
 -e 's/\bcuSignalExternalSemaphoresAsync(/pcuSignalExternalSemaphoresAsync(/g' \
 -e 's/\bcuGetErrorString(/pcuGetErrorString(/g' \
 "$f"
grep -n "pcu" "$f" | head -20
