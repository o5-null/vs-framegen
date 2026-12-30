# 切镜检查额外耗时与切镜卡顿修复（2026-12-30）

## 结论

切镜相关的问题分两层：一是检测链路重复测量/同步等待导致的额外耗时，二是切镜 hold 的观感停顿与 `corr/mae` 回退误报。

## 逐项修复

1. **驻留路径外部切镜属性被跳过**（`vs-fg/src/gpu/gpu_filter_helpers.h`、`vs-fg/src/engines/ngx/dlssg_gpu_filter.cpp`）
   - 原 `decideResidentPair` 在 `haveCadence=true` 时整体跳过 `decidePairFromMeasure`，而 `_SceneChangeNext/_SceneChangePrev` 只在该函数里读取；k7 驻留模板恒有 `GPU_CADENCE` 属性，导致 `vvfg/vlsfg` 驻留链上 `run==1` 普通切镜不生效。`dlssg_gpu_filter` 的 `haveCadence ? PairDecision{}` 同理。
   - 现拆分为 `builtinAllowed = !haveCadence`：外部属性始终读取；仅当 `builtinAllowed` 且无外部属性/需要重复检测时才在设备上测量。`haveCadence` 时仍读外部 cut、不再触发设备测量。

2. **CPU 路径 pair 级测量缓存**（`vs-fg/src/common/fg_scene.h`、`fg_scene.cpp`、`fg_filter.h`、`fg_pair.cpp`、`fg_filter.cpp`）
   - 新增 `SceneMeasureCache` 与 `measureSceneCached`，按 pair 首帧号 + 颜色格式缓存最近 4 条测量；同一对源帧在 `multi` 个输出 slot、cadence 窗口重测、cutEnd 复测时只测一次。

3. **GPU 检测合并与新判据**（`vs-fg/src/experiments/vsgpu_detect.cpp`、`vsgpu_pilot.cpp`、`k7sfunc/src/k7sfunc/mod_vpy.py`、`MEMC_DLSSG_NV.vpy`、`MEMC_VFG_NV.vpy`）
   - `vsgpu_detect.cpp` 的 `reduce` 接入 `fg::sceneCutFromMeasure`（HOG 主判据 + mae/corr 回退 + whiteFlash），与 CPU/驻留过滤路径一致。
   - `vsgpucopy` 新增 `Detect` 节点（`scene_threshold` + `cadence_threshold`）：一次 `scene_measure` 测量同时写 `_SceneChangeNext` 与 `_CadenceStart/_CadenceRun`，替代原来的 `Scene` + `Cadence` 两个节点（重复导出/导入/内核/D2H/event）。k7 新增 `GPU_DETECT` 包装，旧版插件无 `Detect` 时回退到 `GPU_SCENE + GPU_CADENCE`；k7sfunc 两个模板改用 `GPU_DETECT`。
   - `build_pilot.bat` 修复：nvcc 加 `-Xcompiler /utf-8`（中文注释按 UTF-8 解析），去掉已删除的 `vfg_row_pack.cpp`，补 `vfg_reuse.cpp`、`common/cpu_schedule.cpp`、`common/dispatch.cpp` 链接项。

4. **hold 帧共享平面零拷贝**（`vs-fg/src/common/fg_pair.cpp`）
   - `makeHold` 非 SR 路径由 `copyFrameWithProps` 整帧 CPU memcpy 改为调用 `holdSourceFrame`（`newVideoFrame2` 共享源帧平面、只换时间轴属性），与 GPU 驻留路径一致。

5. **`corr/mae` 回退孤立峰确认**（`vs-fg/src/common/fg_pair.h`、`fg_pair.cpp`、`fg_filter.cpp`、`vs-fg/src/experiments/vsgpu_detect.h`、`vsgpu_detect.cpp`、`vsgpu_pilot.cpp`）
   - `PairDecision.cutByFallback` / `DetectOutcome.cutByFallback,mae` 标记回退命中。
   - 回退切镜必须是孤立峰：相邻两对（前后各一对）的 `mae` 都 `< 0.5 × 当前 mae` 才成立；HOG 切镜不受影响。
   - CPU 路径在 cadence 请求窗口内取邻帧确认（`requestCadenceWindow` 份数 2→3 预留一次取帧额度）；GPU `Detect` 节点直接用窗口内已测量的 `pairInfo` 判断。
   - 合成验证（vvfg CPU，8 帧：A,A,B,B + 连续随机帧）：孤立 A→B 切镜输出 `_DLSSGFallback=1,_DLSSGSceneCut=1`；连续随机变化段无切镜误报。

## 验证记录

- `vs-fg/src/build.bat`（全目标）通过；`vs-fg/src/build_pilot.bat` 通过。
- `vsgpucopy.Detect` 冒烟（`.venv` VapourSynth，`[v,v,h,h,v,h,h]`）：切镜帧 1/3/4，节奏组 0-1/2-3/5-6，正确。
- `pytest test/suite/cases/test_10_vs_headless.py test_70_vdlssg.py test_80_k7.py -q`：15 passed；失败为已知 mpv 阶段环境问题（mpv-playkit stage 包 `pin disconnect`/退出问题，与改动无关），其中 `test_frame_gen_doubles_frames_and_rate` 单独复跑通过。
- 未部署到 `vk-interop/dev/mpv-playkit-resident`（由用户统一部署；旧模板仍可用 `Scene`/`Cadence` 节点，新模板需同步 `GPU_DETECT` 与新版 `vsgpucopy.dll`）。
