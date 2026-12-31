# vs-fg build: one DLL per engine, driven by CMake + Ninja.
#
# build.bat is the entry point: it sets up MSVC (vcvars64) and passes the tool
# locations below as -D cache variables. The same variables fall back to the
# environment or the defaults from build.bat, so a standalone
#   cmake -S vs-fg/src -B vs-fg/obj/ninja -G Ninja -DCMAKE_BUILD_TYPE=Release
# also works from a developer prompt.
#
# Targets map 1:1 to the :build_one calls in the old build.bat:
#   vdlssg vxessfg vvfg vfsr4 vanr vanrvk vflyhigh vlsfg sront
# vdlssg/vxessfg/vvfg switch to the GPU-resident sources when the R82 headers
# and CUDA toolkit are present, exactly like the old script's VDLSSG_GPU /
# VFG_GPU detection.

cmake_minimum_required(VERSION 3.20)
project(vs_fg LANGUAGES C CXX)

# ---------------------------------------------------------------- paths
function(fg_default var default)
  if(NOT DEFINED ${var} OR "${${var}}" STREQUAL "")
    if(DEFINED ENV{${var}} AND NOT "$ENV{${var}}" STREQUAL "")
      set(${var} "$ENV{${var}}" PARENT_SCOPE)
    else()
      set(${var} "${default}" PARENT_SCOPE)
    endif()
  endif()
  file(TO_CMAKE_PATH "${${var}}" ${var})
  set(${var} "${${var}}" PARENT_SCOPE)
endfunction()

fg_default(NGX_SDK "${CMAKE_CURRENT_SOURCE_DIR}/../../ngxsdk")
fg_default(VS_INCLUDE "E:/code/VFI/.venv/Lib/site-packages/vapoursynth/include")
fg_default(VS_R82_INCLUDE "C:/msys64/clang64/lib/python3.14/site-packages/vapoursynth/include")
fg_default(VULKAN_SDK "C:/software/Vulkan-sdk")
fg_default(CUDA_PATH "C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v13.2")

set(FG_SRC "${CMAKE_CURRENT_SOURCE_DIR}")
set(FG_BIN "${CMAKE_CURRENT_SOURCE_DIR}/../bin")
set(NVOF_INC "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/nvof")

if(NOT EXISTS "${NGX_SDK}/include/nvsdk_ngx.h")
  message(FATAL_ERROR "NGX SDK not found, set NGX_SDK. Tried: ${NGX_SDK}")
endif()
if(NOT EXISTS "${VS_INCLUDE}/VapourSynth4.h")
  message(FATAL_ERROR "VapourSynth headers not found, set VS_INCLUDE. Tried: ${VS_INCLUDE}")
endif()
if(NOT EXISTS "${VULKAN_SDK}/Include/vulkan/vulkan.h")
  message(FATAL_ERROR "Vulkan headers not found, set VULKAN_SDK. Tried: ${VULKAN_SDK}")
endif()

# GPU-resident builds need the API 4.3 headers and the CUDA toolkit; without
# them the same sources build the CPU-only plugin (same fallback as build.bat).
if(EXISTS "${VS_R82_INCLUDE}/VSVulkan4.h")
  set(FG_HAVE_VS43 ON)
endif()
if(FG_HAVE_VS43
   AND EXISTS "${CUDA_PATH}/include/cuda.h"
   AND EXISTS "${CUDA_PATH}/bin/nvcc.exe")
  set(FG_HAVE_RESIDENT ON)
endif()
if(FG_HAVE_RESIDENT)
  message(STATUS "[vs-fg] GPU-resident branch enabled (VS_R82_INCLUDE + CUDA)")
else()
  message(STATUS "[vs-fg] GPU-resident branch skipped: needs VS_R82_INCLUDE/VSVulkan4.h and CUDA_PATH")
endif()

# ---------------------------------------------------------------- shared source groups
set(FG_CORE
  common/cpu_schedule.cpp common/frame_gen.cpp common/fg_create.cpp common/fg_filter.cpp
  common/fg_pair.cpp common/fg_props.cpp common/fg_scene.cpp common/fg_schedule.cpp)

# The provider layer: interface/registry plus both providers. Sm86 ties into ngx_lease.cpp, which
# is in FG_NGX (vdlssg / sront); FG_NGX_CPU has the same set without ngx_lease (vxessfg's CPU
# build; the provider sources compile there but the Sm86 provider is never reached for XeSS).
set(FG_NGX_PROVIDERS
  engines/ngx/ngx_provider.cpp engines/ngx/ngx_provider_sm86.cpp
  engines/ngx/ngx_provider_mfg.cpp engines/ngx/ngx_provider_mfg_params.cpp
  engines/ngx/ngx_provider_mfg_runtime.cpp engines/ngx/ngx_provider_mfg_scan.cpp
  engines/ngx/ngx_provider_xemfg.cpp
  engines/ngx/mfg/ampere_device_gate.cpp engines/ngx/mfg/ampere_gpu.cpp engines/ngx/mfg/ampere_mask_transform.cpp
  engines/ngx/mfg/ampere_provider_arch.cpp engines/ngx/mfg/dlssg_provider_policy.cpp
  engines/ngx/mfg/third_party/minhook/src/hde/hde64.c)

set(FG_NGX
  engines/ngx/bridge.cpp engines/ngx/bridge_pipeline.cpp
  engines/ngx/ngx_session.cpp engines/ngx/ngx_session_init.cpp engines/ngx/ngx_session_vulkan.cpp
  engines/ngx/ngx_session_host.cpp engines/ngx/ngx_session_pass.cpp
  engines/ngx/ngx_engine.cpp engines/ngx/ngx_math.cpp
  engines/ngx/ngx_color_io.cpp engines/ngx/ngx_generate.cpp engines/ngx/ngx_sr_bridge.cpp
  engines/ngx/ngx_resident.cpp engines/ngx/ngx_lease.cpp engines/ngx/sr_session.cpp
  engines/ngx/sr_ini.cpp ${FG_NGX_PROVIDERS})

set(FG_NGX_CPU
  engines/ngx/ngx_session.cpp engines/ngx/ngx_session_init.cpp engines/ngx/ngx_session_vulkan.cpp
  engines/ngx/ngx_session_host.cpp engines/ngx/ngx_session_pass.cpp
  engines/ngx/ngx_engine.cpp engines/ngx/ngx_math.cpp
  engines/ngx/ngx_color_io.cpp engines/ngx/ngx_generate.cpp engines/ngx/ngx_sr_bridge.cpp
  engines/ngx/ngx_resident.cpp ${FG_NGX_PROVIDERS})

set(FG_D3D12
  d3d12/d3d12_ctx.cpp d3d12/d3d12_ctx_yuv.cpp d3d12/d3d12_ctx_sr.cpp
  d3d12/d3d12_ctx_shared.cpp d3d12/d3d12_ctx_resident.cpp d3d12/d3d12_shaders.cpp)

set(FG_FLOW nvof/nvof_motion.cpp flow/vector_field.cpp)

set(FG_NGX_GPU
  common/dispatch.cpp gpu/vsgpu_cu.cpp gpu/gpu_stage.cpp gpu/gpu_filter.cpp
  engines/ngx/dlssg_gpu.cpp engines/ngx/dlssg_gpu_filter.cpp)

set(FG_NGX_CPU_EXTRA common/dispatch.cpp gpu/vsgpu_cu.cpp)

set(FG_VFG_CORE
  engines/vfg/vfg_session.cpp engines/vfg/vfg_plugin_pin.cpp engines/vfg/vfg_reuse.cpp
  engines/vfg/vfg_bridge.cpp engines/vfg/vfg_bridge_gpu.cpp common/dispatch.cpp)

set(FG_VFG_GPU gpu/vsgpu_cu.cpp gpu/gpu_stage.cpp gpu/gpu_filter.cpp engines/vfg/vfg_gpu.cpp engines/vfg/vfg_gpu_filter.cpp)

# vlsfg's CPU and GPU builds share the session/Vulkan pipeline; the GPU build adds the shared
# GPU-resident stage and its own stage/filter halves (plus the shared vsgpu conversion kernels).
set(FG_VLSFG_CORE
  engines/lsfg/lsfg_session.cpp engines/lsfg/lsfg_vk.cpp engines/lsfg/lsfg_pipeline.cpp
  engines/lsfg/lsfg_yuv_convert.cpp engines/lsfg/lsfg_border.cpp
  engines/lsfg/lsfg4_shaders.cpp engines/lsfg/lsfg4_pipeline.cpp
  engines/lsfg/lsfg4_vk_signature.cpp engines/lsfg/lsfg4_vk_shaders.cpp
  engines/lsfg/lsfg4_vk_pipeline.cpp)

# ---------------------------------------------------------------- plugin helper
# fg_plugin(<name> <profile> <vs_include> SOURCES ... [DEFS ...] [INCS ...] [LIBDIRS ...])
function(fg_plugin NAME PROFILE VS_INC)
  cmake_parse_arguments(P "" "" "SOURCES;DEFS;INCS;LIBDIRS" ${ARGN})
  add_library(${NAME} SHARED ${P_SOURCES})
  set_target_properties(${NAME} PROPERTIES
    OUTPUT_NAME "${NAME}"
    RUNTIME_OUTPUT_DIRECTORY "${FG_BIN}"
    ARCHIVE_OUTPUT_DIRECTORY "${FG_BIN}"
    LIBRARY_OUTPUT_DIRECTORY "${FG_BIN}")

  target_compile_definitions(${NAME} PRIVATE
    ${PROFILE} ${P_DEFS} VS_USE_LATEST_API NDEBUG _CRT_SECURE_NO_WARNINGS)
  target_compile_options(${NAME} PRIVATE
    /nologo /std:c++17 /utf-8 /EHsc /O2 /MD /arch:AVX2 /W3)

  target_include_directories(${NAME} PRIVATE
    "${FG_SRC}"
    "${NGX_SDK}/include"
    "${VS_INC}")
  if(FG_HAVE_VS43)
    target_include_directories(${NAME} PRIVATE "${VS_R82_INCLUDE}")
  endif()
  target_include_directories(${NAME} PRIVATE
    "${VULKAN_SDK}/Include"
    "${NVOF_INC}"
    ${P_INCS})

  target_link_options(${NAME} PRIVATE
    /DLL /SUBSYSTEM:WINDOWS
    "/LIBPATH:${NGX_SDK}/lib/Windows_x86_64/x64")
  target_link_libraries(${NAME} PRIVATE
    "${NGX_SDK}/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib"
    d3d12 d3d11 dxgi d3dcompiler
    advapi32 user32 shell32 ole32 version wintrust crypt32 bcrypt psapi)
  foreach(dir IN LISTS P_LIBDIRS)
    if(EXISTS "${dir}/vulkan-1.lib")
      target_link_directories(${NAME} PRIVATE "${dir}")
      target_link_libraries(${NAME} PRIVATE vulkan-1)
    endif()
  endforeach()
endfunction()

# CUDA cubin compiled next to the DLL; loaded by name at run time.
function(fg_cubin TARGET_NAME CU SOURCE_FILE)
  set(out "${FG_BIN}/${CU}")
  add_custom_command(
    OUTPUT "${out}"
    COMMAND "${CUDA_PATH}/bin/nvcc.exe" "-I${FG_SRC}" -Xcompiler /utf-8
            -cubin -arch=sm_86 -o "${out}" "${FG_SRC}/${SOURCE_FILE}"
    DEPENDS "${FG_SRC}/${SOURCE_FILE}"
    COMMENT "[build] ${TARGET_NAME} kernels"
    VERBATIM)
  add_custom_target(${TARGET_NAME}_kernels DEPENDS "${out}")
endfunction()

# ---------------------------------------------------------------- targets
if(FG_HAVE_RESIDENT)
  fg_plugin(vdlssg FG_PLUGIN_VDLSSG "${VS_R82_INCLUDE}"
    SOURCES ${FG_CORE} ${FG_NGX} ${FG_D3D12} ${FG_FLOW} ${FG_NGX_GPU}
    DEFS FG_RESIDENT_BUILD
    INCS "${CUDA_PATH}/include")
  fg_cubin(dlssg dlssg_kernels.cubin engines/ngx/dlssg_kernels.cu)
  add_dependencies(vdlssg dlssg_kernels)
else()
  fg_plugin(vdlssg FG_PLUGIN_VDLSSG "${VS_INCLUDE}"
    SOURCES ${FG_CORE} ${FG_NGX} ${FG_D3D12} ${FG_FLOW} ${FG_NGX_CPU_EXTRA})
endif()

if(FG_HAVE_RESIDENT)
  # vxessfg shares the NGX bridge and the dlssg cubin built above.
  fg_plugin(vxessfg FG_PLUGIN_VXESSFG "${VS_R82_INCLUDE}"
    SOURCES ${FG_CORE} ${FG_NGX} ${FG_D3D12} ${FG_FLOW} ${FG_NGX_GPU}
    DEFS FG_RESIDENT_BUILD
    INCS "${CUDA_PATH}/include")
  add_dependencies(vxessfg dlssg_kernels)
else()
  fg_plugin(vxessfg FG_PLUGIN_VXESSFG "${VS_INCLUDE}"
    SOURCES ${FG_CORE} ${FG_NGX_CPU} ${FG_D3D12} ${FG_FLOW})
endif()

if(FG_HAVE_RESIDENT)
  fg_plugin(vvfg FG_PLUGIN_VVFG "${VS_R82_INCLUDE}"
    SOURCES ${FG_CORE} ${FG_VFG_CORE} ${FG_VFG_GPU}
    DEFS FG_RESIDENT_BUILD
    INCS "${CUDA_PATH}/include")
else()
  fg_plugin(vvfg FG_PLUGIN_VVFG "${VS_INCLUDE}"
    SOURCES ${FG_CORE} ${FG_VFG_CORE})
endif()

fg_plugin(vfsr4 FG_PLUGIN_VFSR4 "${VS_INCLUDE}"
  SOURCES ${FG_CORE}
          engines/fsr4/fsr4_session.cpp engines/fsr4/fsr4_gpu.cpp
          engines/fsr4/fsr4_vk.cpp engines/fsr4/fsr4_vk_device.cpp
  INCS "${VULKAN_SDK}/Include"
  LIBDIRS "${VULKAN_SDK}/Lib")

fg_plugin(vanr FG_PLUGIN_VANR "${VS_INCLUDE}"
  SOURCES ${FG_CORE}
          engines/anr/anr_session.cpp
          ${FG_D3D12} d3d12/fg_io.cpp ${FG_FLOW} gpu/vsgpu_cu.cpp
          flow/cuda_flow.cpp
  INCS "${CUDA_PATH}/include"
  LIBDIRS "${CUDA_PATH}/lib/x64")
# Native CUDA optical flow cubin for ANR (loaded by cuda_flow.cpp from the DLL directory).
fg_cubin(vanr_flow cuda_flow_kernels.cubin flow/cuda_flow_kernels.cu)
add_dependencies(vanr vanr_flow_kernels)

fg_plugin(vanrvk FG_PLUGIN_VANRVK "${VS_INCLUDE}"
  SOURCES ${FG_CORE}
          engines/anr/anr_vk_session.cpp engines/anr/vk_device.cpp
  INCS "${VULKAN_SDK}/Include"
  LIBDIRS "${VULKAN_SDK}/Lib")

fg_plugin(vflyhigh FG_PLUGIN_VFLYHIGH "${VS_INCLUDE}"
  SOURCES ${FG_CORE} engines/flyhigh/flyhigh_session.cpp
  INCS "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/flyhigh")

if(FG_HAVE_RESIDENT)
  # The shared yuv <-> RGBA8 conversion cubin: vvfg and vlsfg both load it.
  fg_cubin(vsgpu vsgpu_kernels.cubin engines/vfg/yuv_kernels.cu)
  # vvfg is defined above (before the cubin target exists); declare its dependency here.
  add_dependencies(vvfg vsgpu_kernels)
  fg_plugin(vlsfg FG_PLUGIN_VLSFG "${VS_R82_INCLUDE}"
    SOURCES ${FG_CORE} ${FG_VLSFG_CORE}
            gpu/vsgpu_cu.cpp gpu/gpu_stage.cpp gpu/gpu_filter.cpp
            engines/lsfg/lsfg_gpu.cpp engines/lsfg/lsfg_gpu_filter.cpp
    DEFS FG_RESIDENT_BUILD
    INCS "${VULKAN_SDK}/Include" "${CUDA_PATH}/include"
    LIBDIRS "${VULKAN_SDK}/Lib")
  add_dependencies(vlsfg vsgpu_kernels)
else()
  fg_plugin(vlsfg FG_PLUGIN_VLSFG "${VS_INCLUDE}"
    SOURCES ${FG_CORE} ${FG_VLSFG_CORE}
    INCS "${VULKAN_SDK}/Include"
    LIBDIRS "${VULKAN_SDK}/Lib")
endif()

# sront: DLSS super resolution session alone, for the SR repro (no frame generation).
# sront 自己去掉了 dispatch.cpp（只有 FG_NGX_CPU_EXTRA 那组），要带一份。
fg_plugin(sront FG_PLUGIN_VDLSSG "${VS_INCLUDE}"
  SOURCES ${FG_CORE} ${FG_NGX} ${FG_D3D12} ${FG_FLOW} gpu/vsgpu_cu.cpp common/dispatch.cpp
  DEFS FG_SR_ONLY
  INCS "${CUDA_PATH}/include"
  LIBDIRS "${CUDA_PATH}/lib/x64")
