@echo off
rem Build one DLL per engine: every plugin is a single engine fixed at compile time (profiles.h),
rem so a package never carries a model it cannot run. Needs MSVC x64, NGX SDK, VapourSynth R74+.
rem Override with env: NGX_SDK, VS_INCLUDE, VCVARS.
setlocal
set ROOT=%~dp0

if "%NGX_SDK%"=="" set NGX_SDK=%ROOT%..\..\ngxsdk
if "%VS_INCLUDE%"=="" set VS_INCLUDE=E:\code\VFI\.venv\Lib\site-packages\vapoursynth\include
if "%VCVARS%"=="" set VCVARS=C:\software\msvc\VC\Auxiliary\Build\vcvars64.bat
if "%VULKAN_SDK%"=="" set VULKAN_SDK=C:\software\Vulkan-sdk
rem The GPU-resident vvfg branch needs two things the other engines do not: the API 4.3 headers
rem (VSVulkan4.h, ffGPUOutput, createVideoFilterEx2) and the CUDA toolkit (imports of exported
rem memory, a cubin of the YUV kernels). Both are optional: without them vvfg still builds as the
rem CPU-only plugin it has always been, so a machine without R82 or CUDA is not left without a frame
rem generator.
if "%VS_R82_INCLUDE%"=="" set VS_R82_INCLUDE=C:\msys64\clang64\lib\python3.14\site-packages\vapoursynth\include
if "%CUDA_PATH%"=="" set CUDA_PATH=C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v13.2

if not exist "%NGX_SDK%\include\nvsdk_ngx.h" goto no_ngx
if not exist "%VS_INCLUDE%\VapourSynth4.h" goto no_vs
if not exist "%VCVARS%" goto no_vcvars

call "%VCVARS%" >nul
if not exist "%ROOT%..\bin" mkdir "%ROOT%..\bin"
if not exist "%ROOT%..\obj" mkdir "%ROOT%..\obj"
pushd "%ROOT%"

rem name=profile pairs; the profile macro is what selects the engine. Each engine links only the
rem translation units it needs (the NGX ones pull in D3D12; the VFG one is CUDA-only).
rem The filter core (frame_gen.cpp, fg_create.cpp, fg_filter.cpp, fg_props.cpp, fg_scene.cpp) is
rem shared by every engine; the engine-specific translation units follow it in each list.
rem vdlssg's GPU-resident path needs the Vulkan 4.3 headers (GPU frames and plane exports) and
rem CUDA; without either, the same sources build the CPU-only plugin and resident= is rejected at
rem run time instead of being ignored.
set VDLSSG_GPU=
if exist "%VS_R82_INCLUDE%\VSVulkan4.h" if exist "%CUDA_PATH%\include\cuda.h" if exist "%CUDA_PATH%\bin\nvcc.exe" set VDLSSG_GPU=1
rem vsgpu_cu.h 无条件包含 VSVulkan4.h：CPU-only 单元（vanr 也编译 vsgpu_cu.cpp）同样要能
rem 找到它，所以 4.3 头存在时统一加进 include 路径，与具体引擎无关。
set VS_R82_INC_ARG=
if exist "%VS_R82_INCLUDE%\VSVulkan4.h" set VS_R82_INC_ARG=/I"%VS_R82_INCLUDE%"
set VS_INCLUDE_CPU=%VS_INCLUDE%
if defined VDLSSG_GPU (
  set VS_INCLUDE=%VS_R82_INCLUDE%
  call :build_one vdlssg FG_PLUGIN_VDLSSG "common\frame_gen.cpp common\fg_create.cpp common\fg_filter.cpp common\fg_pair.cpp common\fg_props.cpp common\fg_scene.cpp engines\ngx\ngx_session.cpp engines\ngx\ngx_engine.cpp engines\ngx\ngx_math.cpp engines\ngx\ngx_color_io.cpp engines\ngx\ngx_generate.cpp engines\ngx\ngx_sr_bridge.cpp engines\ngx\ngx_resident.cpp engines\ngx\ngx_lease.cpp engines\ngx\sr_session.cpp engines\ngx\sr_ini.cpp gpu\d3d12\d3d12_ctx.cpp gpu\d3d12\d3d12_ctx_yuv.cpp gpu\d3d12\d3d12_ctx_sr.cpp gpu\d3d12\d3d12_ctx_shared.cpp gpu\d3d12\d3d12_ctx_resident.cpp gpu\d3d12\d3d12_shaders.cpp gpu\d3d12\nvof_motion.cpp gpu\d3d12\vector_field.cpp engines\ngx\bridge.cpp engines\ngx\bridge_pipeline.cpp common\dispatch.cpp gpu\vsgpu_cu.cpp engines\ngx\dlssg_gpu.cpp engines\ngx\dlssg_gpu_filter.cpp" "%CUDA_PATH%\include" "" "/DFG_RESIDENT_BUILD" || goto build_failed
  echo [build] vdlssg kernels
  "%CUDA_PATH%\bin\nvcc.exe" -I"%ROOT%." -Xcompiler /utf-8 -cubin -arch=sm_86 -o "%ROOT%..\bin\dlssg_kernels.cubin" engines\ngx\dlssg_kernels.cu || goto build_failed
  set VS_INCLUDE=%VS_INCLUDE_CPU%
) else (
  echo [build] vdlssg GPU path skipped: needs VS_R82_INCLUDE with VSVulkan4.h, and CUDA_PATH
  call :build_one vdlssg FG_PLUGIN_VDLSSG "common\frame_gen.cpp common\fg_create.cpp common\fg_filter.cpp common\fg_pair.cpp common\fg_props.cpp common\fg_scene.cpp engines\ngx\ngx_session.cpp engines\ngx\ngx_engine.cpp engines\ngx\ngx_math.cpp engines\ngx\ngx_color_io.cpp engines\ngx\ngx_generate.cpp engines\ngx\ngx_sr_bridge.cpp engines\ngx\ngx_resident.cpp engines\ngx\ngx_lease.cpp engines\ngx\sr_session.cpp engines\ngx\sr_ini.cpp gpu\d3d12\d3d12_ctx.cpp gpu\d3d12\d3d12_ctx_yuv.cpp gpu\d3d12\d3d12_ctx_sr.cpp gpu\d3d12\d3d12_ctx_shared.cpp gpu\d3d12\d3d12_ctx_resident.cpp gpu\d3d12\d3d12_shaders.cpp gpu\d3d12\nvof_motion.cpp gpu\d3d12\vector_field.cpp engines\ngx\bridge.cpp engines\ngx\bridge_pipeline.cpp common\dispatch.cpp gpu\vsgpu_cu.cpp" || goto build_failed
)
if defined VDLSSG_GPU (
  rem XeSS-FG runs through the same NGX frame generator and therefore the same bridge; the two
  rem plugins share the kernels, so the cubin built above serves both. The 4.3 headers have to come
  rem first here as well (the block above restored the configured include path).
  set VS_INCLUDE=%VS_R82_INCLUDE%
  call :build_one vxessfg FG_PLUGIN_VXESSFG "common\frame_gen.cpp common\fg_create.cpp common\fg_filter.cpp common\fg_pair.cpp common\fg_props.cpp common\fg_scene.cpp engines\ngx\ngx_session.cpp engines\ngx\ngx_engine.cpp engines\ngx\ngx_math.cpp engines\ngx\ngx_color_io.cpp engines\ngx\ngx_generate.cpp engines\ngx\ngx_sr_bridge.cpp engines\ngx\ngx_resident.cpp engines\ngx\ngx_lease.cpp engines\ngx\sr_session.cpp engines\ngx\sr_ini.cpp gpu\d3d12\d3d12_ctx.cpp gpu\d3d12\d3d12_ctx_yuv.cpp gpu\d3d12\d3d12_ctx_sr.cpp gpu\d3d12\d3d12_ctx_shared.cpp gpu\d3d12\d3d12_ctx_resident.cpp gpu\d3d12\d3d12_shaders.cpp gpu\d3d12\nvof_motion.cpp gpu\d3d12\vector_field.cpp engines\ngx\bridge.cpp engines\ngx\bridge_pipeline.cpp common\dispatch.cpp gpu\vsgpu_cu.cpp engines\ngx\dlssg_gpu.cpp engines\ngx\dlssg_gpu_filter.cpp" "%CUDA_PATH%\include" "" "/DFG_RESIDENT_BUILD" || goto build_failed
  set VS_INCLUDE=%VS_INCLUDE_CPU%
) else (
  echo [build] vxessfg GPU path skipped: needs VS_R82_INCLUDE with VSVulkan4.h, and CUDA_PATH
  call :build_one vxessfg FG_PLUGIN_VXESSFG "common\frame_gen.cpp common\fg_create.cpp common\fg_filter.cpp common\fg_pair.cpp common\fg_props.cpp common\fg_scene.cpp engines\ngx\ngx_session.cpp engines\ngx\ngx_engine.cpp engines\ngx\ngx_math.cpp engines\ngx\ngx_color_io.cpp engines\ngx\ngx_generate.cpp engines\ngx\ngx_sr_bridge.cpp engines\ngx\ngx_resident.cpp gpu\d3d12\d3d12_ctx.cpp gpu\d3d12\d3d12_ctx_yuv.cpp gpu\d3d12\d3d12_ctx_sr.cpp gpu\d3d12\d3d12_ctx_shared.cpp gpu\d3d12\d3d12_ctx_resident.cpp gpu\d3d12\d3d12_shaders.cpp gpu\d3d12\nvof_motion.cpp gpu\d3d12\vector_field.cpp" || goto build_failed
)
rem vvfg has two builds. With the 4.3 headers and CUDA present it is built with FG_GPU_RESIDENT: the
rem plugin then exports an ffGPUOutput node for GPU-resident clips and keeps the CPU path for the
rem rest. Without them the same sources build exactly the old CPU-only plugin, and resident= is
rem rejected at run time instead of silently ignored.
set VFG_GPU=
if exist "%VS_R82_INCLUDE%\VSVulkan4.h" if exist "%CUDA_PATH%\include\cuda.h" if exist "%CUDA_PATH%\bin\nvcc.exe" set VFG_GPU=1
rem vsgpu_cu.h 无条件包含 VSVulkan4.h：CPU-only 单元（vanr 也编译 vsgpu_cu.cpp）同样要能
rem 找到它，所以 4.3 头存在时统一加进 include 路径，与具体引擎无关。
set VS_R82_INC_ARG=
if exist "%VS_R82_INCLUDE%\VSVulkan4.h" set VS_R82_INC_ARG=/I"%VS_R82_INCLUDE%"
rem The VFG sources and the last few arguments are identical in both modes; only the include order,
rem the define and the two extra translation units differ. The 4.3 headers must come first, so the
rem GPU build swaps VS_INCLUDE for them and the CPU build keeps the configured one.
set VS_INCLUDE_CPU=%VS_INCLUDE%
if defined VFG_GPU (
  set VS_INCLUDE=%VS_R82_INCLUDE%
  call :build_one vvfg FG_PLUGIN_VVFG "common\frame_gen.cpp common\fg_create.cpp common\fg_filter.cpp common\fg_pair.cpp common\fg_props.cpp common\fg_scene.cpp engines\vfg\vfg_session.cpp engines\vfg\vfg_plugin_pin.cpp engines\vfg\vfg_row_pack.cpp engines\vfg\vfg_bridge.cpp engines\vfg\vfg_bridge_gpu.cpp common\dispatch.cpp gpu\vsgpu_cu.cpp engines\vfg\vfg_gpu.cpp engines\vfg\vfg_gpu_filter.cpp" "%CUDA_PATH%\include" "" "/DFG_RESIDENT_BUILD" || goto build_failed
  rem The kernels are loaded by name from a cubin next to the DLL; sm_86 is the oldest card this
  rem path targets (the 10 GB Ampere pair it is measured on). Rebuild the cubin for other arches.
  echo [build] vvfg kernels
  "%CUDA_PATH%\bin\nvcc.exe" -I"%ROOT%." -Xcompiler /utf-8 -cubin -arch=sm_86 -o "%ROOT%..\bin\vsgpu_kernels.cubin" gpu\yuv_kernels.cu || goto build_failed
  set VS_INCLUDE=%VS_INCLUDE_CPU%
) else (
  echo [build] vvfg GPU path skipped: needs VS_R82_INCLUDE with VSVulkan4.h, and CUDA_PATH
  call :build_one vvfg FG_PLUGIN_VVFG "common\frame_gen.cpp common\fg_create.cpp common\fg_filter.cpp common\fg_pair.cpp common\fg_props.cpp common\fg_scene.cpp engines\vfg\vfg_session.cpp engines\vfg\vfg_plugin_pin.cpp engines\vfg\vfg_row_pack.cpp engines\vfg\vfg_bridge.cpp engines\vfg\vfg_bridge_gpu.cpp common\dispatch.cpp" || goto build_failed
)
rem FSR4 drives smv_fsrfg_bridge.dll over Vulkan: the bridge hands out its shared textures as raw
rem Vulkan exports (the bundled vkd3d-proton is patched), so the host imports them with Vulkan.
if not exist "%VULKAN_SDK%\Include\vulkan\vulkan.h" goto no_vulkan
call :build_one vfsr4 FG_PLUGIN_VFSR4 "common\frame_gen.cpp common\fg_create.cpp common\fg_filter.cpp common\fg_pair.cpp common\fg_props.cpp common\fg_scene.cpp engines\fsr4\fsr4_session.cpp engines\fsr4\fsr4_gpu.cpp engines\fsr4\fsr4_vk.cpp engines\fsr4\fsr4_vk_device.cpp" "%VULKAN_SDK%\Include" "%VULKAN_SDK%\Lib" || goto build_failed
rem ANR is an OptiScaler-style custom provider: the host loads its nvngx_dlssg.dll itself and drives
rem the D3D12 exports with its own NVSDK_NGX_Parameter, so no _nvngx.dll is involved. It shares the
rem D3D12 GPU helper and the pixel IO with the NGX engines.
call :build_one vanr FG_PLUGIN_VANR "common\frame_gen.cpp common\fg_create.cpp common\fg_filter.cpp common\fg_pair.cpp common\fg_props.cpp common\fg_scene.cpp engines\anr\anr_session.cpp gpu\d3d12\d3d12_ctx.cpp gpu\d3d12\d3d12_ctx_yuv.cpp gpu\d3d12\d3d12_ctx_sr.cpp gpu\d3d12\d3d12_ctx_shared.cpp gpu\d3d12\d3d12_ctx_resident.cpp gpu\d3d12\d3d12_shaders.cpp gpu\d3d12\fg_io.cpp gpu\d3d12\nvof_motion.cpp gpu\d3d12\vector_field.cpp gpu\vsgpu_cu.cpp" "%CUDA_PATH%\include" "%CUDA_PATH%\lib\x64" || goto build_failed
rem vanrvk drives the same ANR package through its Vulkan exports on a device it creates itself:
rem one command buffer for all multi-frame slots and one staging readback. Output is still a CPU
rem frame, so it needs the Vulkan loader but not the VS Vulkan API.
call :build_one vanrvk FG_PLUGIN_VANRVK "common\frame_gen.cpp common\fg_create.cpp common\fg_filter.cpp common\fg_pair.cpp common\fg_props.cpp common\fg_scene.cpp engines\anr\anr_vk_session.cpp engines\anr\vk_device.cpp" "%VULKAN_SDK%\Include" "%VULKAN_SDK%\Lib" || goto build_failed
rem FlyHigh Engine runs on wgpu (Vulkan or DX12) behind a prebuilt flyhigh.dll loaded at run time
rem from the proxy dir, so the plugin needs no SDK beyond the C ABI header in third_party\flyhigh.
call :build_one vflyhigh FG_PLUGIN_VFLYHIGH "common\frame_gen.cpp common\fg_create.cpp common\fg_filter.cpp common\fg_pair.cpp common\fg_props.cpp common\fg_scene.cpp engines\flyhigh\flyhigh_session.cpp" "%ROOT%..\third_party\flyhigh" "" "" || goto build_failed
rem LSFG 3.1 reads its SPIR-V shaders out of lsfg-vk.dll at run time and runs them on a Vulkan
rem compute device of its own; the plugin links only the Vulkan loader.
call :build_one vlsfg FG_PLUGIN_VLSFG "common\frame_gen.cpp common\fg_create.cpp common\fg_filter.cpp common\fg_pair.cpp common\fg_props.cpp common\fg_scene.cpp engines\lsfg\lsfg_session.cpp engines\lsfg\lsfg_vk.cpp engines\lsfg\lsfg_pipeline.cpp" "%VULKAN_SDK%\Include" "%VULKAN_SDK%\Lib" "" || goto build_failed
rem sront: the DLSS super resolution session alone (engines\ngx\sr_session.cpp engines\ngx\sr_ini.cpp needs d3d12_ctx and the plane
rem helpers in engines\ngx\ngx_session.cpp engines\ngx\ngx_engine.cpp engines\ngx\ngx_math.cpp engines\ngx\ngx_color_io.cpp ngx_generate.cpp), with no frame generation feature in the process. It is the control
rem for the supersampling repro: same source, same plugin code, only without DLSS-G in the same
rem process. Only the frame generator's default size and format are fixed, so a plain VapourSynth
rem script can drive it (see test/sr_probe.py).
call :build_one sront FG_PLUGIN_VDLSSG "common\frame_gen.cpp common\fg_create.cpp common\fg_filter.cpp common\fg_pair.cpp common\fg_props.cpp common\fg_scene.cpp engines\ngx\ngx_session.cpp engines\ngx\ngx_engine.cpp engines\ngx\ngx_math.cpp engines\ngx\ngx_color_io.cpp engines\ngx\ngx_generate.cpp engines\ngx\ngx_sr_bridge.cpp engines\ngx\ngx_resident.cpp engines\ngx\ngx_lease.cpp engines\ngx\sr_session.cpp engines\ngx\sr_ini.cpp gpu\d3d12\d3d12_ctx.cpp gpu\d3d12\d3d12_ctx_yuv.cpp gpu\d3d12\d3d12_ctx_sr.cpp gpu\d3d12\d3d12_ctx_shared.cpp gpu\d3d12\d3d12_ctx_resident.cpp gpu\d3d12\d3d12_shaders.cpp gpu\d3d12\nvof_motion.cpp gpu\d3d12\vector_field.cpp gpu\vsgpu_cu.cpp" "%CUDA_PATH%\include" "%CUDA_PATH%\lib\x64" "/DFG_SR_ONLY" || goto build_failed

popd
exit /b 0

:build_one
setlocal
set NAME=%~1
set PROFILE=%~2
set SOURCES=%~3
set EXTRA_INC=%~4
set EXTRA_LIBDIR=%~5
set EXTRA_DEF=%~6
set INC_ARG=
set LIB_ARG=
if not "%EXTRA_INC%"=="" set INC_ARG=/I"%EXTRA_INC%"
if not "%EXTRA_LIBDIR%"=="" if exist "%EXTRA_LIBDIR%\vulkan-1.lib" set LIB_ARG=/LIBPATH:"%EXTRA_LIBDIR%" vulkan-1.lib
rem VSVulkan4.h includes vulkan_core.h, so the 4.3 build needs the Vulkan headers on the include
rem path even though it calls no Vulkan function itself (getVulkanAPI hands it the core's table).
set VK_INC_ARG=
if exist "%VULKAN_SDK%\Include\vulkan\vulkan_core.h" set VK_INC_ARG=/I"%VULKAN_SDK%\Include"
echo [build] %NAME%
if not exist "..\obj\%NAME%" mkdir "..\obj\%NAME%"
cl /nologo /std:c++17 /utf-8 /EHsc /O2 /MD /arch:AVX2 /W3 /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /D%PROFILE% %EXTRA_DEF% /DVS_USE_LATEST_API /I"%ROOT%." /I"%NGX_SDK%\include" /I"%VS_INCLUDE%" %VS_R82_INC_ARG% %VK_INC_ARG% /I"%ROOT%..\third_party\nvof" %INC_ARG% ^
   /Fo:..\obj\%NAME%\ /Fe:..\bin\%NAME%.dll ^
   %SOURCES% ^
   /link /DLL /SUBSYSTEM:WINDOWS ^
   /LIBPATH:"%NGX_SDK%\lib\Windows_x86_64\x64" ^
   nvsdk_ngx_d.lib d3d12.lib d3d11.lib dxgi.lib d3dcompiler.lib %LIB_ARG% ^
   advapi32.lib user32.lib shell32.lib ole32.lib version.lib
endlocal & exit /b %errorlevel%

:build_failed
echo [build] failed
popd
exit /b 1

:no_ngx
echo [build] NGX SDK not found, set NGX_SDK. Tried: %NGX_SDK%
exit /b 1

:no_vs
echo [build] VapourSynth headers not found, set VS_INCLUDE. Tried: %VS_INCLUDE%
exit /b 1

:no_vcvars
echo [build] vcvars64.bat not found, set VCVARS. Tried: %VCVARS%
exit /b 1

:no_vulkan
echo [build] Vulkan headers not found, set VULKAN_SDK. Tried: %VULKAN_SDK%
exit /b 1
