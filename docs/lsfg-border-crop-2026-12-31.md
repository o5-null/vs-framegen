# LSFG 黑边扭曲修复（lsfg_crop，2026-12-31）

## 现象

带黑边的片源（letterbox / pillarbox）经 lsfg 系引擎补帧时，画面边界附近的运动矢量指向黑边区域，黑边被光流扭曲（黑边出现非黑像素/拉丝）。合成 640x480（黑边 L=80,T=60,R=80,B=60）验证：crop 关闭时插值帧黑边非黑像素 1101–1839 个（视频黑 16 ±12 外）。

## 方案

显式裁边参数 `lsfg_crop="left,top,right,bottom"`（像素，四段非负整数，空=不处理）：

- **输入前 pad**：有效画面四周用边缘像素向外延展（replicate）填满黑边，使引擎看到的整幅画面无纯黑边界，光流不再被黑边吸引。
- **输出后 mask**：插值输出帧把四个黑边区域写回黑（YUV：`lumaOutOffset+0.5` 黑电平、`chromaOutOffset+0.5` 中性色；RGBA：0,0,0,1）。
- 只作用于插值帧：透传的源帧保持原样。
- 参数进入 session options key（`;crop=...;`），同进程切换 crop 会重建 session；`VFG_LSFG_CROP` 环境变量可覆盖默认。
- 覆盖路径：CPU fastYuv（YUV420P8/420P10/420P12/422/444 等平面 YUV）的 pack/unpack、非 fastYuv 的 RGBA pack/unpack，以及 GPU 驻留路径（resident=2）的 `toSourceSlot` pad 与 `fromDstSlot` mask。

## 修改

- `vs-fg/src/engines/lsfg/lsfg_border.h` / `lsfg_border.cpp`（新增）
  - `BorderCrop{left,top,right,bottom, active(), validFor(w,h)}`、`parseBorderCrop(text, out)`。
  - `padRgbaBorder` / `maskRgbaBorder`（RGBA8/RGBA16F 行式）、`padYuv420Border` / `maskYuv420Border`（打包 YUV420，按 `YuvPackedLayout` 与黑电平/中性色写回）、`YuvPackedLayout` / `yuvPackedLayout(w,h)` 从 lsfg_session.cpp 迁移到这里。
- `vs-fg/src/common/fg_types.h`：`Config` 加 `lsfgCrop`、`lsfgCropGiven`。
- `vs-fg/src/common/fg_create.cpp`：`readLsfgOptions` 解析 `lsfg_crop` 文本。
- `vs-fg/src/common/frame_gen.cpp`：参数表加 `lsfg_crop:data:opt`。
- `vs-fg/src/engines/lsfg/lsfg_session.h` / `lsfg_session.cpp`：`ResolvedOptions.cropText`（`config.lsfgCropGiven ? config.lsfgCrop : getenv("VFG_LSFG_CROP")`）、key 含 `;crop=<text>;`、`BorderCrop crop` 成员（初始化时校验 `validFor`，非法/越界报错）、`hostPreparePair` pad、`hostUnpack` mask、`borderCrop()`。
- `vs-fg/src/engines/vfg/yuv_kernels.cu`：新增 `rgba_pad_border`、`rgba_mask_border` 内核。
- `vs-fg/src/gpu/vsgpu_cu.h` / `vsgpu_cu.cpp`：`Kernels` 加 `rgbaPadBorder` / `rgbaMaskBorder`（可选加载，未加载为 nullptr）。
- `vs-fg/src/engines/lsfg/lsfg_gpu.cpp`：`launchBorderKernel` 辅助；`toSourceSlot` 在 `convertYuvToRgba` 后 pad 目标槽；`fromDstSlot` 在 `convertRgbaToYuv` 前 mask readback；crop 激活而内核缺失时 `createStage` 失败。
- `vs-fg/src/CMakeLists.txt`：`FG_VLSFG_CORE` 加 `engines/lsfg/lsfg_border.cpp`。
- `vs-fg/docs/lsfg-engine.md`：参数表加 `lsfg_crop` 行。
- k7sfunc 接入（独立仓库 `k7sfunc`）：
  - `src/k7sfunc/mod_framegen_extra.py`：`_valid_lsfg_crop`；`_framegen_extra_args(..., lsfg_crop="")` 校验并写入 `extra["lsfg_crop"]`。
  - `src/k7sfunc/mod_framegen.py`：`FRAMEGEN_HUB` / `LSFG` 签名加 `lsfg_crop`。
  - `src/k7sfunc/mod_vpy.py`：`FRAMEGEN_VPY(..., lsfg_crop="")`、选项/中性值/值规格/`_FRAMEGEN_050_KEYS`、vlsfg 校验、`_publish_framegen` 报告参数；`VPY_PARSE_USER_DATA` 支持 `lsfg_crop=80,60,80,60` 这类逗号多值（无 `=` 片段接回上一个键）。
  - `mpv/portable_config/vs/MEMC_LSFG_3.1.vpy` / `MEMC_LSFG_4.0.vpy`：新增 `Lsfg_Crop = ""` 并传 `lsfg_crop=Lsfg_Crop`。
  - `doc/Windows.md`、`FORK.md` 同步。

## 验证（本机，`.venv\Scripts\python.exe`，VapourSynth R82）

- 构建：`cmd /c "cd /d E:\code\dlssg-vfi\vs-fg\src && build.bat vlsfg"` 成功（17 targets），产物 `vs-fg/bin/vlsfg.dll`、`vs-fg/bin/vsgpu_kernels.cubin`。
- `.scratch/lsfg-border-test/border_test.py yuv`：`crop=None` 黑边非黑像素 1101（单帧最多 100）；`crop="80,60,80,60"` 为 0（纯 16）。
- `.scratch/lsfg-border-test/verify_crop.py`：
  - CPU YUV：crop_off=1101、crop_on=0；非法参数报 `vlsfg: lsfg_crop must be "left,top,right,bottom" in pixels, got "a,b,c,d"`；大 crop `120,100,120,100` 的 mask 在真插值帧（1,3,7,9,13）上全黑。
  - GPU 驻留（`GPUUpload` + `resident=2` + `GPUDownload`）：crop_off=1341 非黑、crop_on=0。
- `.scratch/lsfg-border-test/gt_test.py`（块纹理每帧平移 4px，真值=平移 2px）：crop_on 使边界带（距边<8px）MAE 由约 6.0–6.3 降至 3.4–4.8，有效画面内部略增约 0.2。
- k7sfunc：
  - `k7_check.py`：`_valid_lsfg_crop`、`_framegen_extra_args`、非法报错、`resolve` 的 user_data/env/literal 三条路径、`FRAMEGEN_VPY` 校验均通过。
  - `k7_e2e.py`（`FRAMEGEN_VPY(..., engine="vlsfg", scene=0, duplicate=0)`，8 源帧→16 帧）：crop_off 黑边非黑 1839；`lsfg_crop="80,60,80,60"` 为 0；`user_data="multi=2;lsfg_crop=80,60,80,60"` 为 0；crop_off 与 crop_on 插值帧帧差不同，说明参数已下发。
- 复现坑：合成测试的黑边 mask 须 `np.ones` 后把内区设 `False`；若写成 `np.zeros` 会得到空 mask，统计恒为 0。

## 备注

- crop 改变整帧光流，crop_on 与 crop_off 的有效画面内部输出不同属预期；有效性以黑边 mask 与边界带 MAE 为准。
- 透传的源帧不经过 mask，黑边保持源值。
