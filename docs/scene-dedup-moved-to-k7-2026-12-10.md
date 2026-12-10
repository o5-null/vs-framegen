# 切镜/节奏检测移入 k7，去重改为节奏检测（2026-12-10）

## 1. 需求演进

1. 最初（m00001 / m00139）：把 vsfg 的 HOG 切镜与重复帧检测移出，做成 k7 的 GPU 驻留公用函数。
2. 中途（m00534）：检测不应由 `FRAMEGEN_VPY` 隐式插入，要在 `.vpy` 里显式调用 k7 公用函数；
   切镜通过参数告诉插帧组件，去重应在流上处理。
3. 最终（m00538 / 表单 m00551）：**重复帧去除不需要了**，替代为一拍二 / 一拍三检测；
   节奏交给 framegen，作为帧属性传入，插件跳 k 帧取真正的下一张做插值；公用函数拆成
   `GPU_SCENE`（切镜）与 `GPU_CADENCE`（节奏）两个。

## 2. 实现

### 2.1 vsgpucopy 的两个新阶段

`vs-dlssg/src/vsgpu_pilot.cpp`：

- `Mode::Scene`（切镜）：对 `(n, n+1)` 的亮度跑 `scene_measure`（step=4，16×16 网格），
  主机回读 88 字节，`hog = 0.5·Σ|hA/ΣA − hB/ΣB|`，`cut = hog ≥ scene_threshold`；
  输出帧共享原帧平面，只写 `_SceneChangeNext`（每帧都写，含 0）。
- `Mode::Cadence`（节奏）：按 `blockMax < cadence_threshold` 判定帧 `i` 与 `i-1` 重复，
  边界结果按对缓存；对每个输出帧求组 `[g, g+k-1]`（k ≤ 3），写
  `_CadenceStart` / `_CadenceRun`。窗口只需 `[n-2, n+3]`。
- 两者都是 `rpGeneral` + `fmUnordered` + 实例锁；`initCuda` 为两者分配测量块并要求 cubin
  带 `scene_measure`。

### 2.2 插件侧

- `fg_pair.cpp` / `vfg_gpu_filter.cpp` / `dlssg_gpu_filter.cpp`：切镜只读
  `_SceneChangeNext` / `_SceneChangePrev`，存在即不再测量；删掉上一版临时加的
  `_DuplicateNext/_DuplicatePrev` 读法。
- `vfg_gpu_filter.cpp`（vvfg GPU 驻留）：读 `_CadenceStart/_CadenceRun`，按
  **去重 + 拉长插值 + 复制保帧率** 处理：组 `[g, g+k-1]` 只留 g，用 `g → g+k` 按
  `multi` 个位置切分（t=p/multi），每个位置重复 k 次；输出帧号 n 对应
  `p = ⌊(n - g*multi)/k⌋`，p=0 输出 g，否则取第 p 个插值帧。引擎
  `FrameMultiplier = multi`，同组只生成一次（`Stage.cadenceG/cadenceK` 缓存）。
  组后没有不同帧（片尾）或组尾是切镜时退回逐对插值 / 整组复制。
- `dlssg_gpu_filter.cpp`：只接切镜，节奏暂未接入（仍逐对插值）。

### 2.3 k7

`k7sfunc/src/k7sfunc/mod_vpy.py`：

- `GPU_SCENE(input, *, scene_threshold=0.12, script_file=None)`；
- `GPU_CADENCE(input, *, cadence_threshold=0.005, script_file=None)`；
  两者都在插件缺失/未编对应模式时捕获 `vs.Error`、`_warn` 一次并返回原 clip。
- 删除 `FRAMEGEN_VPY` 内部自动插入的检测块；两个函数加入 `__all__`。
- 参数面：`scene_threshold` 仍可选（只对非驻留有效），`duplicate_threshold` 保留为旧名，
  新增 `cadence_threshold`；驻留时 `FRAMEGEN_VPY` 不再发送这三个阈值，直接调用插件且传了
  >0 的值会在日志里 warning 一次。非驻留时阈值生效，`log=1` 下打印内建检测一行。
  原生滤镜 bridge（`pk_abi.h` 的 desc 字段）本次不动，仍是旧语义。

### 2.4 模板（显式调用）

`MEMC_VFG_NV.vpy` / `MEMC_DLSSG_NV.vpy`（k7sfunc 源模板与 `dev/mpv`、
`vk-interop/dev/mpv-playkit-resident` 两个部署包）：

```python
clip = core.std.GPUUpload(video_in) if Resident else video_in
clip = k7f.GPU_SCENE(clip, scene=Scene, script_file=__file__) if Resident else clip
clip = k7f.GPU_CADENCE(clip, script_file=__file__) if Resident else clip
out = k7f.FRAMEGEN_VPY(clip, __file__, …, resident=Resident, stack=bool(Resident),
                       scene=Scene, duplicate=0 if Resident else Dup)
out = core.std.GPUDownload(out) if Resident == 1 else out
```

驻留时 `duplicate=0`，插件不再做重复帧测量/整组复制；非驻留仍用插件自己的阈值。
两个部署包的 `Resident` 默认仍为 2。

## 3. 验证

| 检查 | 命令 | 结果 |
| --- | --- | --- |
| 切镜 | `test/pilot_scene.py` | 静态无切镜；朝向突变在第 1 帧给出 `_SceneChangeNext=1`；像素透传；`OK` |
| 节奏 | `test/pilot_cadence.py` | 一拍二 `(0,2)(0,2)(2,2)(2,2)(4,2)(4,2)`；一拍三 `(0,3)×3 + (3,3)×3`；`OK` |
| vvfg 跨组插值 | `test/vvfg_cadence.py` | 4 帧源 `[V,V,H,H]`、multi=2 → 8 帧：`V,V,i,i,H,H,H,H`（采样 `8,224,224 ×2 → 77,71,149 ×2 → 72,8,72 ×4`），中间帧为 V→H 的中点，不再停一格 |
| 切镜属性等价 | `test/vvfg_props_e2e.py new` | 与旧插件（内建检测）10/10 帧字节相同 |
| 插件编译 | `_b.bat`（临时） | `vvfg`、`vdlssg` 链接通过；`vsgpucopy` 通过 |

注：vvfg 跨组插值测试样例里最后两个源帧是片尾的重复组，没有"下一张不同帧"，按设计退回
逐对插值，所以 4..7 帧基本停在 H。

## 4. 部署

- `vs-dlssg/bin/{vvfg.dll, vdlssg.dll, vsgpucopy.dll, vsgpu_kernels.cubin}` 已复制到
  `vk-interop/dev/mpv-playkit-resident/vs-plugins` 与 `dev/mpv/vs-plugins`；
- k7sfunc `mod_vpy.py` 已同步到两个包的 `Lib/site-packages/k7sfunc/`；
- `vk-interop/build.ps1` 部署表含 `vsgpucopy.dll`。

## 5. 已知限制 / 后续

- `vdlssg` 已按同一公式接入：`residentRun` 的 pass1 用组首 `g` 播种、pass2 用 `g+k` 与
  `multiFrameIndex = p`；本机独立 NGX 测试 `CreateDlssgFeature` 失败（0xbad00002），
  只做了编译验证，需在 playkit 包里跑一遍确认。
- 引擎的 `FrameMultiplier` 只跟 `multi` 走（`multi ≤ 8`），与一拍几无关；一拍三 + multi=3
  也只生成 2 张插值帧，不会超过 8 个输出面。
- 节奏检测每帧最多新测 1 条边界（缓存），但窗口请求 6 帧（明文+导出各一次），
  在 10 GB 卡上未见显存问题；4K 大倍率仍需实测。
- 插件内建 `duplicate_threshold`（CPU/非驻留路径）保留未删；一拍二/三在非驻留由
  `cadence_threshold` 接管，CPU 路径已按同一 `p = ⌊j/k⌋` 公式实现（`fg_filter.cpp`）。
- 原生滤镜 bridge ABI 未改。
- mpv 播放链路不删帧：去重仍不可能改变输出帧数，这一点与 `DEDUP` 的离线删帧区分开。
