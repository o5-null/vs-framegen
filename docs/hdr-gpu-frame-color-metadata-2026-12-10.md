# GPU 帧路径丢失色彩元数据（HDR 显示异常）修复记录 — 2026-12-10

对象：`vk-interop/` 的 mpv 分支（`mpv-src`，branch `interop`，基于 mpv 0.41.0-945-g2a25ee395），
即 mpv 通过 `vf_vapoursynth` / `vf_vapoursynth_gpu` 直接吃 VapourSynth GPU 帧的那条路径。

## 1. 现象

用户反馈：`target-colorspace-hint = auto` 下播放 HDR 内容显示异常（截图整幅偏粉、发灰，
字幕正常）。GPU 驻留（DLSSG/插帧）开启时才有，普通软件解码播放正常。

## 2. 排查结论

日志直接给出答案。同一个 HDR10 文件（`测试数据/hdr/output2.mkv`，bt.2020-ncl/bt.2020/pq）：

| 路径 | VO reconfig 参数 |
|---|---|
| 普通播放 | `p010 bt.2020-ncl/bt.2020/pq/limited/display` |
| GPU 滤镜（修复前） | `vulkan[yuv420p10] bt.709/bt.709/bt.1886/limited/auto` |

所有颜色信息都被替换成了 BT.709 + BT.1886（SDR）。原因：

- `video/filter/vf_vapoursynth_gpu.c` 的 `setup_image()` 把每个输出帧的
  `colorspace/color_range/color_primaries/color_trc` 硬编码成 BT.709/MPEG/BT.709/BT.709；
- `vsxexport` 只导出平面（共享内存 + 时间线信号量），不导出颜色；
- `vf_vapoursynth.c` 的 `copy_mp_to_vs_frame_props_map()` 也只下发
  `_SARNum/_SARDen/_ColorRange/_ColorSpace/_ChromaLocation`，没有 `_Primaries/_Transfer`，
  所以反过来读 VS 帧属性也还原不出颜色。

结果：PQ/BT.2020 的 HDR 源被当成 SDR BT.709 交给 VO —— 不做色调映射、直方图按 SDR 算，
`target-colorspace-hint=auto` 也就永远走不到 HDR10 直通（libplacebo 认为源本来就是 SDR）。

## 3. 修改

### `mpv-src/video/filter/vf_vapoursynth.c`

- `struct priv` 新增（`color_lock` 是独立锁：`vs_frame_done` 在回调线程里跑，
  不能碰 `p->lock`，`vf_vapoursynth_process` 可能持锁进 VS）：

  ```c
  mp_mutex color_lock;
  struct mp_image_params gpu_color;   // 当帧输入帧的颜色参数
  struct AVBufferRef *gpu_dovi;       // 同帧 DV 元数据（持引用）
  bool gpu_color_valid;
  ```

- `vf_vapoursynth_process()`：每收一个输入视频帧，在 `color_lock` 下记录
  `color / repr / primaries_orig / transfer_orig / sys_orig / chroma_location / light`，
  并 `av_buffer_ref(mpi->dovi)`。逐帧记录而非只记 `fmt_in`：HDR 动态元数据会变。
- `vs_frame_done()` 的 GPU 分支：`vfgpu_frame()` 之后用上面的值覆盖 `gimg->params`：
  - `repr` 整体照搬，但只在两侧都是 YCbCr 时才算数；vpy 若输出 RGB，
    只取量化范围/位深，矩阵保持目标格式的（否则每帧解错）。
  - `repr.dovi` 是指针，不能按值复制：输出帧挂 `gimg->dovi = av_buffer_ref(p->gpu_dovi)`，
    `params.repr.dovi = (void *)gimg->dovi->data`。
  - `primaries_orig/transfer_orig/sys_orig` 一起搬，DV 的 `mp_image_params_restore_dovi_mapping()`
    等下游逻辑依赖它们。
- `vf_vapoursynth_reset()`：清 `gpu_dovi` 与 `gpu_color_valid`（换流/seek 重初始化时
  别把上一部片的 DV 元数据带过来）；`vf_vapoursynth_destroy()` 里 `av_buffer_unref`。

### `mpv-src/video/filter/vf_vapoursynth_gpu.c`

`setup_image()` 里的 BT.709 值改为显式注明"占位，真实值由调用方覆盖"。

## 4. 坑：DV 只搬 sys 会直接崩

第一版只复制 `repr.sys`，DV（Profile 5，ICtCp）片源 `0xC0000005` 访问违例：
`repr.sys = PL_COLOR_SYSTEM_DOLBYVISION` 而 `repr.dovi == NULL` 时 libplacebo 会用空指针。
`repr.dovi` 是 `pl_dovi_metadata *`，指向帧内 `AVBufferRef` 的数据，必须持引用一起搬
（见上）。搬齐之后 `dolbyvision/bt.2020/pq/limited/display` 与普通播放完全一致。

也验证过：`VFI_NO_SYS` 之类"只关 sys 复制"的补丁不崩，但 DV 片源颜色就错了，不是正解。

## 5. 验证

构建：`./37-mpv-main-build.sh`（MSYS2 CLANG64，产物 `mpv-src/build-main`，
复制 `mpv.exe`/`mpv.com` 到 `dev/mpv-playkit-resident`）。

- reconfig 与普通播放逐字段一致：
  - HDR10：`vulkan[yuv420p10] bt.2020-ncl/bt.2020/pq/limited/display CL=uhd`
  - DV：`vulkan[yuv420p10] dolbyvision/bt.2020/pq/limited/display CL=uhd`
  - SDR 1080p：`vulkan[yuv420p10] bt.709/bt.709/bt.1886/limited/display CL=mpeg2/4/h264`
- 截图逐像素比对（强制 SDR 目标 `--target-trc=srgb --target-prim=bt.709 --target-peak=203`，
  `--start --pause` 定点，`shot_once.lua`）：
  - HDR10 plain vs GPU：平均 4.41/765（0.6%），最大 151（差在测试链的 BoxBlur 边缘）
  - DV plain vs GPU：平均 14.15/765（1.9%）
  - 修复前同条件画面明显偏暗/发灰。
- seek 压力：三个素材各连续 seek 6 次（`seek_stress.lua`），全部 `exit=0`，无崩溃。
- `--target-colorspace-hint=auto` 下本机（Windows HDR 关闭）auto 等价于 no，行为不变、
  不崩溃；HDR 直通是否真正生效需要用 HDR 显示器验证。

## 6. 待办 / 边界

- 本机双 3080 无法跑完整 DLSSG 链路（VS 的 Vulkan 设备与引擎的 D3D12 设备不同），
  验证用的是等价的 GPU 驻留链 `_seekleak_gpu.vpy`（GPUUpload + BoxBlur）。颜色元数据
  的处理在滤镜层，与具体 vpy 无关。
- 用户需在 HDR 显示器上复测 `target-colorspace-hint=auto`；若仍有偏色，需要带
  `--log-file` 与源文件信息（尤其确认是否为 DV Profile 5）。
- 约束已写入 `vk-interop/AGENTS.md` §3 第 18、19 条。
