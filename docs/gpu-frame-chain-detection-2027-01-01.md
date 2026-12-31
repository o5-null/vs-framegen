# GPU 帧链宿主检测与 Framegen 职责拆分（2027-01-01）

## 目标

原先「是否走 GPU 驻留/互操作路径」由帧生成引擎的 `resident` 参数控制，模板里需要显式传 `Resident=2/1`、维护 `VPY_GPU_CHAIN(Resident, ...)` 的 head/tail。本次重构把宿主检测和 GPU 帧链控制统一上移到 vpy 公共层：

- 模板启动时统一检查宿主是否支持 GPU 帧链（`VPY_GPU_CHAIN(env=_Gpu_Env).head()`）。
- 帧生成入口不再接收/解析 `resident` 参数，也不再由引擎决定互操作；引擎只按输入帧的驻留位置自动选路（GPU 帧输入走 GPU 路径，CPU 帧输入走 CPU 路径并打印一次 fallback warning）。
- 官方 CPU 输出路径与互操作路径下，framegen 收到的都是 GPU 帧对象；是否需要回读 CPU 由 vpy 链的宿主检测结果决定。
- 不支持 GPU 帧链的引擎（FSR4 / ANR / FlyHigh）在模板检测层直接报错或保留 CPU 路径，不再把检测逻辑塞进 framegen。

## 实现摘要

### k7sfunc

- `src/k7sfunc/mod_vpy.py`：新增/重构 `VPY_GPU_CHAIN`、`_Gpu_Env`、`_Gpu_Chain` 等 GPU 帧链与宿主检测逻辑；自动上传输入到 GPU 帧、按宿主能力决定尾部输出；保留旧 DLL 参数过滤的 `_plugin_params`。`VPY_DEBUG_OVERLAY` 等使用 `_Gpu_Chain.active`。
- `src/k7sfunc/mod_vpy_framegen.py`、`src/k7sfunc/mod_aji.py`：framegen / AJI 包装移除 `resident` 控制与手动链管理，改为统一的 GPU 帧链入口；清理尾随空格。
- 12 个 `mpv/portable_config/vs/*.vpy` 模板统一改为 `env=_Gpu_Env` 检测 + `VPY_GPU_CHAIN(env=_Gpu_Env).head(...)`，移除 `Resident=` 参数和 `resident=` 透传；`MIX_AJI` 等多引擎链共用一条帧链。
- `utils/gpu_resident_check.py` 重写为直接驱动 `VPY_GPU_CHAIN` 的 CPU/GPU 对比工具，支持 `vvfg`、`vdlssg`、`vaji`、`stack` 四种用例，自动预载插件；对比 CPU baseline sha256 与 GPU 帧驻留/中间节点/亮度差。
- 文档：`AGENTS.md`、`FORK.md`、`doc/Windows.md` 更新为 GPU 帧链/宿主检测语义。

### vs-fg

- `src/common/fg_create.cpp`、`src/common/frame_gen.cpp`：移除 `resident` 参数与互操作控制分支；按输入帧是否 GPU 驻留自动选路，CPU 输入降级 CPU 路径并打 warning。
- `src/engines/ngx/dlssg_gpu.*`、`src/engines/vfg/vfg_gpu.*`、`src/engines/lsfg/lsfg_gpu.*`、`lsfg_session.cpp`：各引擎 GPU 路径改为统一由输入帧驻留触发，清理 resident 判断与相关字段。
- `vs-fg/mpv/VSFG_*.vpy`：6 个 vpy 模板改为显式宿主检测 + GPU 帧链 head，无需 resident。
- `src/build.bat` 同步构建参数；`AGENTS.md`、`docs/engines.md`、`docs/lsfg-engine.md` 及历史驻留文档顶部迁移说明更新。

### vsaji

- `src/plugin.cpp`、`src/aji_vs_gpu.cpp/.h`：移除 `resident` 参数与互操作控制，按输入帧驻留位置自动选择 GPU/CUDA 路径；CPU 帧输入回落 CPU 并打 warning。
- `scripts/test-resident.py` 改测无参数自动选路；`AGENTS.md`、`README.md`、`docs/gpu-resident.md` 同步。

### 根仓库文档

- `AGENT.md`、`docs/dev-player.md`、`SKILL/playkit-release-devmpv/SKILL.md` 更新本地播放器/两条帧路径/触发重建参数说明。
- 历史文档 `vs-fg/docs/vdlssg-gpu-resident.md`、`vvfg-gpu-resident.md`、`vsfg-resident-handle-leak-2026-12-14.md`、`docs/k7-vpy-gpu-env-check-2027-01-01.md` 顶部增加迁移说明。

## 验证

- `python -m py_compile`：全部 k7sfunc py、12 个模板、`utils/gpu_resident_check.py` 通过。
- `git diff --check`：root、k7sfunc、vsaji 均无空白错误。
- `k7sfunc/utils/gpu_resident_check.py`：
  - `baseline vvfg` + `compare vvfg`：`fails: []`，CPU `sha256_match=true`，GPU `out_gpu_resident=true`、`chain_active=true`、`max_luma_diff_vs_cpu=0`，exit 0。
  - `vdlssg`：compare `fails: []`，CPU `sha256_match=true`，GPU `out_gpu_resident=true`、`chain_active=true`、`max_luma_diff_vs_cpu=0`，exit 0；baseline 为已知既有 DLSS-G CPU 进程退出崩溃（输出 JSON 后 exit `-1073741819`）。
  - `stack`（vvfg + vaji upscale + vaji tfix）：compare `fails: []`，CPU `sha256_match=true`，GPU `out_gpu_resident=true`、`mid_gpu_resident={framegen:true,upscale:true,tfix:true}`、`chain_active=true`、`max_luma_diff_vs_cpu=6`（阈值 8），exit 0。
- `pytest test/suite -q`：51 passed、2 skipped、16 failed，但失败集中于 `mpv`/`vapoursynth` 相关用例；单独复跑 `test_70_vdlssg.py::test_frame_gen_doubles_frames_and_rate` 通过（1 passed），复跑 `test_20_mpv_frames.py::test_identity_vapoursynth_matches_plain` 失败原因为 stage mpv 在加载任何 `vapoursynth=` 滤镜前报：
  `Failed to initialize VapourSynth VSScript library: Python executable and library path couldn't be determined despite automatic configuration...`
  属于本机 stage mpv 的 VSScript/Python 路径环境问题，与本次代码改动无关。

## 待办 / 注意

- 未自动部署到 `dev/mpv`，待统一部署或运行 `dev/sync.cmd`。
- `vk-interop/dev/mpv-playkit-resident` 内的模板与 `Lib/site-packages/k7sfunc` 仍是旧版（含 `Resident=`/旧 `VPY_GPU_CHAIN` 调用），需随 vk-interop 流程同步；`vk-interop/AGENTS.md` 仍描述旧 `Resident=2` 语义。
- 本次仅做三仓库本地 commit，未 push。
