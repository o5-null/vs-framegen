# 切镜/去重从 vsfg 移出，改为 k7 的 GPU 驻留公用阶段（2026-12-10）

## 1. 需求与取舍

用户（原文）：「把切镜去重逻辑从 vsfg 中移出，改为 k7 的公用函数，当前是全驻留所以应该不会有任何性能损耗」。
表单选择 A，备注原文：「把 dlssg 和 vfg 的之前新增的 HOG 切镜和去重提取出来移到 k7 内做成 GPU 驻留检测」。

取舍（可逆）：

- 驻留链（`Resident=1/2`）上的 `vvfg` / `vdlssg`：检测移出到 k7，插件只读帧属性。
- 非驻留链与旧 DLL：保留插件内建检测（`fg_scene.cpp measureScene` / `vfg_gpu` 的
  `measurePair`），因为那是唯一能覆盖 CPU 路径的实现；若确认不再需要可再删。
- 只移 HOG 切镜 + 重复帧测量，不引入"删帧/改时间轴"（那属于 `DEDUP` 离线路线）。

## 2. 实现

### 2.1 新插件阶段 `vsgpucopy.Scene`

`vs-dlssg/src/vsgpu_pilot.cpp`：

- `enum class Mode { Copy, ToRgb, FromRgb, Interp, Scene }`；`Scene` 只收 3 平面 YUV。
- `getFrameScene(n)`：
  - `arInitial` 对 `n` 请求两次（一次给透传的原帧、一次给 `getExportableFrameFilter` 的导出版），
    并按 `numFrames` 守 `n+1`（尾帧不请求，避免自己比自己误判重复）；
  - `arAllFramesReady`：`cuCtxSetCurrent` → `d->lock` 串行化（节点是 `fmUnordered`）→
    `getFrameFilter(n)` / `getExportableFrameFilter(n)` / `getExportableFrameFilter(n+1)` →
    逐平面 `waitInput` → `measureScenePair` → 释放导出帧 →
    `newVideoFrame2(..., {a,a,a}, {0,1,2}, a, core)` 共享原帧平面 → 写
    `_SceneChangeNext` / `_DuplicateNext`（含 0，每帧都写）。
  - 不调用 `setGPUPlaneProducer`（共享平面时是 fatal）；返回帧仍是 GPU 驻留帧。
- `measureScenePair`：`exportGPUPlane` → CUDA import → `memsetD8Async` →
  `scene_measure` 核（16×16 网格，step=4）→ D2H 回读 `sizeof(VfgGpuMeasure)`（88 字节）→
  `cuStreamSynchronize` → 主机归约，口径与 `vfg_gpu.cpp` / `fg_scene.cpp` 逐句一致：
  9 个方向 bin、coverage ≥ 5% 采样、`hog = 0.5·Σ|hA/ΣA − hB/ΣB|`，
  `cut = scene>0 && hog>=scene`，`duplicate = !cut && duplicate>0 && blockMax<duplicate`。
- `createCommon` 的 `Scene` 分支读 `scene_threshold`（0.12）/`duplicate_threshold`（0.005，钳 0..1）；
  依赖改成 `rpGeneral`，filterMode 改成 `fmUnordered`（与 vvfg 的 GPU 节点一致）。
- 注册：`vsgpucopy.Scene(clip:vnode:gpu; scene_threshold:float:opt; duplicate_threshold:float:opt;)`。

### 2.2 插件侧只读属性

- `vs-dlssg/src/fg_pair.cpp` `decidePairFromMeasure`：读 `_DuplicateNext`(a) /
  `_DuplicatePrev`(b) 得 `externalDuplicate`；存在时 `checkDuplicate=false`，
  `duplicate` 直接取属性；cut 仍读 `_SceneChangeNext` / `_SceneChangePrev`。
- `vs-dlssg/src/vfg_gpu_filter.cpp` `decide()`：同样读取 duplicate 属性，存在时跳过 `measurePair`。
- `vs-dlssg/src/dlssg_gpu_filter.cpp`：先探测四种属性得 `haveExternal`，
  `needsMeasure = !haveExternal && (sceneThreshold>0 || duplicateThreshold>0)`，
  把 `needsMeasure ? &measure : nullptr` 交给 `decidePairFromMeasure`。
- CPU 路径 `fg_filter.cpp` 不改，仍走 `fg_scene.cpp`。

### 2.3 k7 公用函数

`k7sfunc/src/k7sfunc/mod_vpy.py`：

- 新增导出 `GPU_SCENE(input, *, scene_threshold=0.12, duplicate_threshold=0.005, script_file=None)`：
  `VPY_LOAD_PLUGIN("vsgpucopy", …)` 后 `core.vsgpucopy.Scene(input, …)`；加入 `__all__`。
- `FRAMEGEN_VPY` 在 `_announce_engine(...)` 之后插入：`chain.resident` 且引擎在
  `("vvfg","vdlssg")` 且 `src.format.color_family != vs.RGB` 时，`src = GPU_SCENE(src, …)`，
  成功则把已存在的 `args["scene_threshold"]` / `args["duplicate_threshold"]` 置 0，
  并记 `detect` 阶段；`vs.Error` 则 `_warn` 一次并保留插件内建检测。
- 部署副本 `vk-interop/dev/mpv-playkit-resident/Lib/site-packages/k7sfunc/mod_vpy.py` 已同步
  （与源码 md5 一致 `f8884e99ad1c…`）。

### 2.4 构建与部署

- `vs-dlssg/src/build_pilot.bat` 重建 `vsgpucopy.dll` + `vsgpu_kernels.cubin`（sm_86）。
- `vk-interop/build.ps1` 部署表新增 `vs-dlssg\bin\vsgpucopy.dll → vs-plugins\vsgpucopy.dll`。
- 本机已把 `vsgpucopy.dll` 复制到
  `vk-interop/dev/mpv-playkit-resident/vs-plugins` 与 `dev/mpv/vs-plugins`。

## 3. 验证（证据）

| 检查 | 命令 | 结果 |
| --- | --- | --- |
| Scene 节点行为 | `C:\\msys64\\clang64\\bin\\python.exe vk-interop\\test\\pilot_scene.py` | `static flags: [(0,1),(0,1),(0,1),(0,0)]`、`cut flags: [(0,1),(1,0),(0,1),(0,0)]`、`OK`；像素透传逐字节相同 |
| 三个改动 TU 编译 | 临时 `cl /c`（vvfg / vdlssg 两套宏） | `fg_pair.cpp`、`vfg_gpu_filter.cpp`、`dlssg_gpu_filter.cpp` 全部编译通过（仅 `dlssg_gpu_filter.cpp:84` 既有 C4267 警告） |
| vvfg 旧/新输出一致 | `vvfg_props_e2e.py old` vs `new` | 10/10 帧字节相同；旧插件打印"falling back to built-in"，新插件无该 warning（说明属性生效） |
| k7 导出 | `import k7sfunc; GPU_SCENE` | `True k7sfunc.mod_vpy` |

`pilot_scene.py` 与 `vvfg_props_e2e.py` 保留为回归用例；`probe_*` 临时脚本已删除。

## 4. 已知限制 / 后续

- `vdlssg` 只做了编译验证；其属性探测逻辑与 `vfg_gpu_filter` 相同，且共用 `fg_pair` 的
  `decidePairFromMeasure`（已在 vvfg E2E 覆盖）。如需逐字节对照，补一条 `vdlssg` 的 E2E。
- `vdlssg` + `sr=` 时 `src` 已转 RGBS，Scene 跳过，仍用插件内建检测（行为不变）。
- 插件内建检测代码暂时保留作回退；若要彻底"移出"，下一步删 `vfg_gpu` 的 `measurePair`
  调用与 `fg_scene.cpp` 的 HOG 实现（会同时影响 CPU 路径，属于单独决策）。
- `vsgpucopy` 仍未申报 `reserveGPUMemory`（试点插件原有缺口），多导入一张源帧的显存
  预算在 10 GB 卡上可能偏小；如出现预算告警再补。
