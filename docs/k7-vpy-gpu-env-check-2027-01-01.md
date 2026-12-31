# k7 vpy 模板：开头显式环境检查 + 显式 GPU 链头尾（2027-01-01）

> **后续更新**：同日后续重构已去掉全部 `Resident` 选项与模块 `resident/stack` 参数，
> 模板开头用 `VPY_GPU_ENV()` 检查核心能力、`VPY_GPU_CHAIN(env=_Gpu_Env).head()` 自动上传
> 链头，链尾不再手动 `GPUDownload`；插件按输入帧驻留自动选路。现行说明见
> `docs/gpu-frame-chain-detection-2027-01-01.md`，本文保留上一轮设计记录。

## 背景

VapourSynth R82（API 4.3）的 GPU 帧链标准写法是：链头 `std.GPUUpload` 一次、中间串任意 GPU 驻留处理、链尾 `std.GPUDownload` 一次（或 `Resident=2` 不回读直接交给 interop mpv）。

此前 k7sfunc 的 vpy 模板两套写法并存：`MEMC_DLSSG_NV.vpy` / `MEMC_VFG_NV.vpy` / `MIX_AJI.vpy` 显式插链头链尾，其余 9 个模板依赖 `FRAMEGEN_VPY` / `AJI_VPY` 在 `stack=False` 时自动插。另外只有 `DLSSG` / `VFG` 在开头做了 `VPY_GPU_CHAIN` 检查，且 `if Resident` 时才构造。

## 本次改动

### 1. 模板开头显式环境检查（不越界检查互操作宿主）

`k7sfunc/src/k7sfunc/mod_vpy.py`：

- 新增公开函数 `VPY_GPU_ENV()`，返回 dict：`supported` / `upload` / `download` / `api` / `reason`。
  - 只检查本进程 VS 核心能力：`std.GPUUpload`、`std.GPUDownload` 是否存在，以及 `vs.__api_version__`（如 `"4.3"`）。
  - **不做**宿主互操作探测（mpv 是否 interop 构建、`vsxexport` 是否可用等不属于模板职责；`Resident=2` 的宿主提示仍由 `VPY_GPU_CHAIN` 打一条 warning）。
- `VPY_GPU_CHAIN.__init__(resident, env=None)` 改为接收模板开头传入的 `env`（不传则内部调用 `VPY_GPU_ENV()`）；`Resident>0` 而环境不支持时打印原因并退回 `resident=0`。
- `FRAMEGEN_VPY` / `AJI_VPY` 在 `stack=True` 时锁定 `values["resident"]` 为脚本传入值，环境变量 / `user_data` 不能再改 `resident`，避免模板链与插件状态错位。

### 2. 全部模板统一为显式链头/链尾

k7sfunc `mpv/portable_config/vs/` 下 12 个模板（9 个 `MEMC_*` + 3 个 `MIX_*`）统一写成：

```python
# 开头显式检查环境：R82 / API 4.3 才有 std.GPUUpload / std.GPUDownload（GPU 帧/互操作链的前提）；
# 只检查本进程 VS 核心能力，不越界检查宿主（interop mpv / vsxexport 由宿主负责）
_Gpu_Env = k7f.VPY_GPU_ENV()
_Gpu_Chain = k7f.VPY_GPU_CHAIN(Resident, env=_Gpu_Env)
Resident = _Gpu_Chain.resident
clip = _Gpu_Chain.head(video_in, "<引擎名>"[, Proxy])
...
out = k7f.framegen.<引擎>(clip, ..., resident=Resident, stack=bool(Resident))
out = _Gpu_Chain.tail(out)
```

- 单引擎纯 GPU 引擎（`vxessfg` / `vvfg` / `vfsr4` / `vanr` / `vlsfg` / `vaji`）以及 `vaji_upscale` / `vaji_tfix`、`MIX_AJI` 全部不再依赖模块自动插 head/tail。
- `MIX_AJI.vpy` 的 `_Gpu_Chain` 改为无条件创建（即使 `stages` 为空也执行环境检查），`resident` 使用链解析后的值，sidecar 的 `resident` 字段同源；`stages` 为空时仍不 head/tail。
- `MEMC_DLSSG_NV.vpy` / `MEMC_VFG_NV.vpy` 的 `core.std.GPUDownload` 改为 `_Gpu_Chain.tail(out)`；`VFG` 原先的裸 `core.std.GPUUpload` 改为 `_Gpu_Chain.head(video_in, "vvfg")`（走 `_pin_vulkan_card` 选卡路径）。
- `vk-interop/dev/mpv-playkit-resident/portable_config/vs/MEMC_DLSSG_NV.vpy` 与 `MEMC_VFG_NV.vpy` 同步加显式 `VPY_GPU_ENV()` 检查，并改用 `VPY_GPU_CHAIN` 的 head/tail。

## 验证

环境：`.venv` Python + VapourSynth R82（`__api_version__` = 4.3，`GPUUpload`/`GPUDownload` 均存在），NVIDIA RTX 3080。

1. 语法编译：`py_compile` 检查 `mod_vpy.py`、12 个 k7 模板、2 个 resident 模板，共 15 个文件通过。
2. Python 单测（临时脚本 `k7_gpu_env_test.py`）：
   - `VPY_GPU_ENV()` → `{'supported': True, 'upload': True, 'download': True, 'api': '4.3', 'reason': ''}`；
   - `VPY_GPU_CHAIN(2, env=env)` → `resident=2`；
   - 注入 `env={'supported': False, 'reason': 'test missing GPUUpload'}` → `VPY_GPU_CHAIN(2)` 退回 `resident=0` 并输出 warning；
   - `Resident=3` 抛 `vs.Error`；`VPY_GPU_CHAIN(1)` 自动探测通过。
3. 无头 `vspipe` 真实链路（临时脚本 `k7_gpu_chain_smoke.vpy`）：
   - `VPY_GPU_CHAIN(1)`：`head()` 后帧 `gpu_resident=True`，`tail()` 后 `gpu_resident=False`，Output 2 frames。
4. `MIX_AJI.vpy` 空 `stages` 模板执行（临时脚本 `k7_mixaji_empty_smoke.vpy`，经 vspipe）：2 帧正常输出，`_Gpu_Env.supported=True`。
5. 模板一致性审计（临时脚本 `k7_tpl_audit.py`）：14 个模板都包含 `VPY_GPU_ENV()`、`VPY_GPU_CHAIN(`、`.head(`、`.tail(`、`stack=`，且无裸 `core.std.GPUUpload/GPUDownload` 调用。
6. `pytest test/suite/cases/test_80_k7.py -q`：**9 passed, 2 failed**。两条失败（`test_debug_works_in_mpv`、`test_scdetect_survives_mpv_bridge`）的 `mpv.log` 均为 `Failed to initialize VapourSynth VSScript library: Python executable and library path couldn't be determined...`，属于本地打包 mpv 的 VSScript Python 配置问题，与本次模板/k7sfunc 改动无关（失败用例走已部署 stage 的 mpv 二进制）。

## 备注

- 本次只改 k7sfunc 源码与模板、以及 resident 包里两个模板；未部署到 `dev/mpv`（按 k7sfunc AGENTS 约定由用户统一同步/部署）。
- `MEMC_*` 单引擎模板中只有 `DLSSG` / `VFG` 在驻留链上显式调用 `GPU_DETECT`；其余引擎维持原有模块行为（`FRAMEGEN_VPY` 驻留时移除插件阈值参数，插件读帧属性/回退内建检测），本次未改变该逻辑。
