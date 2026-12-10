# VS 插件 GPU 驻留能力盘点（2026-12-09）

> 新引擎接入与验收的契约见 `docs/vs-plugin-gpu-resident-spec.md`（注册类型、`resident` 语义、
> 帧/时间线契约、显式加载要求、验收清单）。


对象：`vs-dlssg`（vdlssg = DLSS-G 引擎）、`vvfg`（VFG 插帧）、`vsaji`（Rife/Upscale/TemporalFix）。
结论：**vvfg 与 vsaji 都已具备完整的入/出 GPU 驻留并实测通过；vdlssg 正在做（vsfg 族化，D3D12 共享 buffer 桥）；部署副本的 vvfg 已于 13:30、13:59 两次更新为 GPU 版。**

## 盘点表

| 插件 | 声明 | 输入 GPU 帧 | 输出 GPU 帧 | 结论 |
|---|---|---|---|---|
| vvfg | `clip:vnode:all`（`FG_GPU_RESIDENT` 构建） | 零拷贝导入 CUDA | `newGPUVideoFrame` + `setGPUPlaneProducer` | ✅ 已实现、已实测 |
| vdlssg | `clip:vnode:all`（`FG_RESIDENT_BUILD`） | 0 拷贝：D3D12 共享 buffer → CUDA 导入 | `newGPUVideoFrame` + `setGPUPlaneProducer` | ✅ 已实现、已实测（640×360，待真实 mv/1080p/退出收尾） |
| vsaji | `clip:vnode:all`（API≥4.3 运行时选型） | CUDA 导入 VS 平面 | `newGPUVideoFrame` + `setGPUPlaneProducer` | ✅ 已实现、已实测 |
| vsgpucopy（试点） | `clip:vnode:gpu` | 零拷贝 | 零拷贝 | ✅ 演示件，非产品 |
| vxessfg | `FG_RESIDENT_BUILD`（复用 dlssg 桥） | 同 vdlssg | 同 vdlssg | ⏳ 已接入，CPU 路径 3/3 正常，驻留待验 |
| vfsr4 | — | — | — | ⏸ 评估后暂不接（`vs-dlssg/docs/fsr4-bridge-evaluation-2026-12-09.md`） |

## 证据

### vvfg（已更新）

- 源码：`vs-dlssg/src/vfg_gpu.cpp`、`vfg_gpu_filter.cpp`、`vfg_gpu_stage.h`、`vfg_measure.h`；
  `frame_gen.cpp:74` 起 `#ifdef FG_GPU_RESIDENT` 分支注册
  `clip:vnode:all` 入参与返回 + `resident:int:opt`（0 跟随 / 1 只 CPU / 2 要求 GPU）。
- 构建：`vs-dlssg/src/build.bat:47` 只在 vvfg 目标加 `/DFG_GPU_RESIDENT` 并附
  `vfg_gpu.cpp`/`vfg_gpu_filter.cpp`/`vsgpu_cu.cpp`；缺 4.3 头或 CUDA 时回退 CPU-only。
- 产物：`vs-dlssg/bin/vvfg.dll`（12-09 00:18，含 `vnode:all`）、`bin/vsgpu_kernels.cubin`（00:20）。
- 实测（本次复跑 `work/vk-interop/test/vvfg_resident.py`，R82 python）：
  CPU/GPU 各 16 帧，`max |cpu-gpu| luma = 1`，`resident=1` 拒绝 GPU 剪辑、`resident=2` 拒绝
  CPU 剪辑，PASS。文档见 `vs-dlssg/docs/vvfg-gpu-resident.md`。

### vdlssg（进行中，vsfg 族化）

- `build.bat:33` 的 vdlssg 目标不带 `FG_GPU_RESIDENT`；`bin/vdlssg.dll` 中搜不到 `vnode:all`，
  说明注册的是裸 `vnode`，核心会在调用前自动插 `std.GPUDownload`。
- 引擎输入取自主机指针：`fg_filter.cpp:256/258`（`getReadPtr(feedA/feedB)`）、
  `fg_scene.cpp:47`、`fg_props.cpp:32/93`。
- `bin/vdlssg_r82.dll`（12-07 22:22）是旧 R82 构建，同样无驻留。
- 后果：GPU 剪辑进 vdlssg 会被核心下载、出滤镜再上传，活跃链路仍是 CPU 边界。

### vsaji（已更新，2026-12-09 14:05）

- 运行时按核心选注册类型：`src/plugin.cpp:1206-1226`，`coreApi >= VS_MAKE_VERSION(4,3)` 才用
  `clip:vnode:all;` + `resident:int:opt`，否则退回 `clip:vnode;` 并打一次性 warning（R74 实测有
  warning 且四函数正常注册，无 `API MISUSE`）。
- 输入：`getExportableFrameFilter` → `exportGPUPlane` → `cuImportExternalMemory`（`src/aji_gpu.cpp`，
  按 `memoryId` 缓存、`cuDeviceGetUuid` 与 VS Vulkan 设备核对）；输出：`newGPUVideoFrame` +
  `setGPUPlaneProducer`。
- 与 libaji 共用 VS 保留的 primary context 与同一条非阻塞流（`src/aji_host.cpp:229/235/239/318`），
  GPU 路径无 `cuMemcpyDtoH/HtoD`（grep 为空），唯一拷贝是设备→设备的 `cuMemcpy2DAsync`
  （`aji_gpu.cpp:339`）。
- 实测（R82，RTX 3080）：Rife 320×180/720p/1080p、Upscale 640×360、TemporalFix 6 帧，
  CPU vs GPU `max|cpu-gpu| = 0`；GPU 节点帧 `gpu_resident == True`（读像素报错，证明无回读）；
  两条 `resident=` 拒绝路径按设计报错；`resident=1` 与 12-03 旧 DLL 逐帧三平面 sha256 全等。
- 耗时：720p 6.2 → 6.0 ms/帧、1080p 9.8 → 9.9 ms/帧（引擎占主导，收益是省掉 1.4–1.8 ms 往返与
  0.5–1.1 ms 打包/拆分；只有上下游都在显存里才划算）。
- 分发：`bin/vsaji.dll` 为 GPU 构建（`Version()["gpu"]==1`），`aji_gpu.cubin` 必须与 DLL 同层，
  `scripts/pack.ps1:59-60` 已自动带上。
- 未覆盖：老驱动/WSL 缺 `exportHandleType` 的文案、`vf_vapoursynth` 边界仍
  每帧下载、48 个导入上限与 seek/倒放下的导入复用稳定性。
  （双卡 `device=` 指错已处理：驻留链上传前按 mpv VO 卡的 UUID/LUID 钉 Vulkan，
  见 `mpv-playkit/docs/DECISIONS.md` 第 47 条。）

### 部署副本

`dev/mpv/vs-plugins/` 下 `vvfg.dll` 已是 GPU 版（`68ba28c9…`，含 `vnode:all`，13:59 第二次更新），
`vdlssg.dll` 与 `aji/vsaji.dll` 仍是 12-03 版。注意 `dev/mpv` 是主线 mpv，没有 `vf_vapoursynth_gpu`，
跨 vf 仍会回读；全驻留只在 `work/vk-interop` 的 interop 构建里成立。

## 补齐成本（若要三件齐）

- **vdlssg**：比 vvfg 贵。VFG 引擎吃 CUDA surface，vvfg 的导入链可复用；DLSS-G 走 D3D12 资源
  （`d3d12_ctx.cpp`），需要 VS Vulkan 平面 → CUDA → 共享纹理/D3D12 堆，或者改走 NGX 的
  Vulkan(DLSS-G VK) 路径，才能避免在引擎前把帧放回主机。
- **vsaji**：需要 libaji 暴露 GPU 表面入口（Vulkan 或 CUDA 外部内存），插件侧再改
  `vnode:all` 注册 + 平面导入；现成可参考 `vsgpucopy` 与 `vfg_gpu.*`。
- **部署**：把 `vs-dlssg/bin/vvfg.dll` + `vsgpu_kernels.cubin` 同步到 `dev/mpv/vs-plugins/`
  （需 R82 核心，`std.GPUUpLoad` 之后才走驻留路径）。

## 部署与实测（2026-12-09 13:30）

### 部署

- 来源：`vs-dlssg/bin/vvfg.dll`（227,328 B，12-09 00:18:51，含 `vnode:all`）、
  `vs-dlssg/bin/vsgpu_kernels.cubin`（41,248 B，00:20:29）。
- 目标：`dev/mpv/vs-plugins/`（cubin 必须与 DLL 同目录：`vfg_gpu.cpp:235` 按模块目录加载
  `vsgpu_kernels.cubin`）。
- 步骤：先复制成 `.new-20261209133017`，校验 SHA-256 与源一致、DLL 字节里含 `vnode:all`，
  再 `os.replace` 覆盖；旧 DLL 备份为 `vvfg.dll.bak-20261209133017`（194,560 B，12-03 21:06:27，
  sha256 `ec28e869…`）。cubin 原目录没有旧文件，因此无备份。
- 部署后：

| 文件 | 大小 | sha256 |
|---|---|---|
| `dev/mpv/vs-plugins/vvfg.dll` | 227,328 | `91e995ded24c549062482f5ce3dd44e6624b1f59318ec3a57386b58fd2c9a13e` |
| `dev/mpv/vs-plugins/vsgpu_kernels.cubin` | 41,248 | `29a7459573302caf001678fce7c6f60600fa5d4ad7ccb86d5a5c5270faabfd99` |

### mpv 实际加载路径

- `k7sfunc/src/k7sfunc/mod_vpy.py:874-911` 的 `VPY_LOAD_PLUGIN` 第一条候选是
  `<包根>/vs-plugins/<ns>.dll`，`_pack_root()` 由 `Lib/site-packages/k7sfunc` 上溯三级得到 `dev/mpv`。
- 实测 mpv 日志：`vvfg dll: e:\code\dlssg-vfi\dev\mpv\vs-plugins\vvfg.dll`，
  确认加载的是部署目录，不是开发树 `vs-dlssg/bin`。
- 启动需要 `VSSCRIPT_PATH=dev/mpv/Lib/site-packages/vapoursynth/vsscript.dll`；包根的
  `vsscript.dll` 依赖全局 `%APPDATA%\vapoursynth\vapoursynth.toml`，而本机那份指向 msys64 的
  python 3.14。做法与 `mpv-playkit/installer/mpv-FilterBench.bat:32-33,209-222` 一致。

### 验收脚本（部署副本）

- 原脚本 `work/vk-interop/test/vvfg_resident.py` 把 `PLUGIN` 硬编码成 `vs-dlssg/bin/vvfg.dll`。
  为验证部署副本，复制到 `%TEMP%\opencode\vvfg_resident_deployed.py`，只改 `PLUGIN` 一行，
  测试语义未动。
- 命令：`C:\msys64\clang64\bin\python.exe <临时脚本>`，退出码 **0**，输出 `PASS`：

```
1) CPU 路径（兼容性）
   frames: 16 luma: [20, 41, 60, 83, 100, 123, 140, 162, 180, 202, 220, 213, 200, 188, 160, 160]
2) GPU 驻留路径
   frames: 16 luma: [20, 41, 60, 83, 100, 123, 140, 162, 180, 202, 220, 213, 200, 187, 160, 160]
   max |cpu-gpu| luma: 1
3) resident=1 拒绝 GPU 剪辑
   rejected: vvfg: resident=1 asks for the CPU path, but this clip's frames are GPU resident ...
4) resident=2 拒绝 CPU 剪辑
   rejected: vvfg: resident=2 needs a GPU resident clip: put std.GPUUpload() before FrameGen ...
PASS
```

### mpv 真实播放冒烟

- 播放器：`dev/mpv/mpv.exe`（`mpv v0.42.0-dev-g40b16dcdc-dirty`，FFmpeg 9.1）；
  片源：`work/vk-interop/matrix/fmt/nv12_bt709_tv.mkv`（1920×816 HEVC）；
  参数：`--no-config --no-audio --vo=null --frames=12`。
- 临时 vpy（`work/vk-interop/results/vvfg_mpv_smoke.vpy`）：
  `k7f.VPY_LOAD_PLUGIN("vvfg")` → `std.GPUUpload(video_in)` → `core.vvfg.FrameGen(multi=2, log=1)`
  → `std.GPUDownload` → `set_output`。
- 退出码 **0**，无断言/崩溃。关键日志（stderr）：

```
[vvfg] core API 4.3, args: gpu err=1 index=0 auto=1 log=1 force8bit=0
[vvfg] cuda device 0: NVIDIA GeForce RTX 3080
[vvfg] one context, 1920x816, 10-bit RGBA, loaded in 1801 ms, 8731 MiB free of 10240 MiB
[vvfg] frame 3 src 1/2 slot 1 gpu-resident 9.77 ms
[vvfg] frame 5 src 2/3 slot 1 gpu-resident 7.73 ms
...
[vvfg] frame 37 src 18/19 slot 1 gpu-resident 6.42 ms
```

  `gpu-resident` 只出现在 `vfg_gpu_filter.cpp:276` 的 GPU 分支，CPU 路径打印的是
  `[vvfg] frame slot=...`，因此这些行是走了零拷贝路径的直接证据。
- CPU 回归：同一 mpv 跑 `portable_config/vs/MEMC_VFG_NV.vpy`（`--frames=8`）退出码 **0**，
  `k7sfunc` 报告 `dll e:\code\dlssg-vfi\dev\mpv\vs-plugins\vvfg.dll`、`版本 插件 0.1`，
  说明换成新 DLL 后普通 CPU 剪辑仍可用。

### 边界（不算失败）

- `dev/mpv` 的 `vf_vapoursynth` 只向核心要 CPU 帧。GPU 驻留节点接到这个 vf 边界时，核心会自动
  插入 `std.GPUDownload`；实测去掉显式 `GPUDownload` 的 `vvfg_mpv_nodl.vpy` 同样退出码 0，
  证明这里是**隐式 HW 下载**，不是崩溃或断言。
- 跨 vf 的零拷贝**已经实现**，但只在 interop 分支的 mpv（`work/vk-interop/mpv-src`，
  `vf_vapoursynth_gpu.c`/`_import.c`/`_copyout.c`，tip `be799eca7`，构建 `build-interop/mpv.exe`），
  需要打过补丁的 VS 核心（`newGPUImportedFrame`）。`dev/mpv` 用的播放器是另一条产品链构建，
  不带这组改动，所以本次实测仍是每帧一次隐式回读；细节见 `docs/vs-mpv-zerocopy-2026-12-08.md`
  与 `docs/vs-gpu-import-2026-12-08.md`。
- 没有用 `80-mpv-gpu-in.sh`：它是 interop 构建的输入侧（`vapoursynth=...:gpu-in`）验收，
  和 `dev/mpv` 这套包根 `vs-plugins` 加载链不是同一条；本次按任务允许改走 playkit/k7sfunc 链。

### 端到端（interop mpv，2026-12-09 14:44）

`build-interop/mpv.exe` + `vsxexport` + `vvfg(resident=2)` 跑 60 帧真实视频：`EXIT=0`，
日志 `GPU path enabled: 1920x816 8-bit, VO Vulkan device, planes exported by vsxexport`，
`gpu-resident` 34 次，`GPUDownload`/`HW-downloading` 0 次；拷贝帧与 CPU 路径逐字节相同，
插值帧差异只在运动边缘（约 0.07 个 8-bit 步）；引擎计时中位 4.29 ms/帧 vs CPU 10.37 ms/帧。
坑：引擎要 `VVFG_PROXY_DIR=E:/code/dlssg-vfi/vs-dlssg/bin/vfg`，否则 error 126。
详见 `docs/vvfg-interop-e2e-2026-12-09.md`。

### 已知缺陷：NGX 退出期 AV

主线 `dev/mpv` 上 `vdlssg` 进程退出崩溃 7/40 ≈ 17.5%，崩点在 `sm86_backend.dll+0x2b02*`
（红黑树查找时全局容器已析构，栈经 `nvngx_dlssg`）；两种缓解（PIN `version.dll`、退出期跳过
拆除）均无效。判为 NGX/解锁代理的结束竞态，插件侧不可修，记录不修。

interop `build-interop/mpv.exe` 的初始化崩溃已定位（12-09 22:35）：不是进程差异，而是插件被
**autoload**（`VAPOURSYNTH_EXTRA_PLUGIN_PATH`）时 sm86 代理把 hook 打进错误模块（写 `.rdata`）；
改用 `core.std.LoadPlugin` 显式加载后，interop 的 DLSS-G 全驻留跑通（`GPU path enabled`、0 次
下载、`cp 0.00`）。见 `vs-dlssg/docs/vdlssg-gpu-resident.md` §16。

### 会话收尾（2026-12-09 17:00）

- 已实现并实测：vvfg、vdlssg、vsaji 三族驻留；vxessfg 复用同桥（CPU 3/3，驻留未验）；
  vfsr4 评估暂不接。
- 端到端：vvfg + interop mpv 全驻留 PASS（233 fps vs CPU 96 fps，零回读）。
- k7sfunc：`VPY_GPU_CHAIN` + `Resident=0/1/2`（链头 `std.GPUUpload`、链尾
  `std.GPUDownload`），9 个模板已同批部署到 `dev/mpv`（备份 `.bak-20261209165700`），
  VFG/DLSSG 冒烟均就绪。
- 未完成：vdlssg/vxessfg 的真实 GPU 运动场（P1）——受 sm86 解锁包安装不确定性限制
  （同代码 25/25 → 0/10 漂移），仅记录线索"k7f 入口与直连差别未定位"。

### 回滚

- 恢复旧 DLL：
  `Copy-Item dev/mpv/vs-plugins/vvfg.dll.bak-20261209133017 dev/mpv/vs-plugins/vvfg.dll -Force`
- 旧版是 CPU-only 构建，不需要 cubin：删除 `dev/mpv/vs-plugins/vsgpu_kernels.cubin` 即可
  （留着也无害，旧 DLL 不会加载它）。
- 回滚后 `vvfg.dll` 的 sha256 应回到 `ec28e869fc68ac0a71a876f12db33368b641a12a7c8254b158765423567a8e27`。

## 追加：旧核心（API < 4.3）上的注册回退（13:59）

**问题**：GPU 版 `vvfg.dll` 在 R74（API 4.2）上的参数串用了 `clip:vnode:all`，旧核心不认识
`all` 修饰符，整条注册被拒（`API MISUSE! ... unknown argument modifier 'all'`），`core.vvfg`
为空，插件等于没注册。

**修复**（`vs-dlssg/src/frame_gen.cpp`）：`FG_GPU_RESIDENT` / `FG_DLSSG_RESIDENT` 构建里按
`coreApi >= VS_MAKE_VERSION(4,3)` 选择注册串：
- 4.3+：与之前完全一致（`vnode:all`），不打任何提示；
- <4.3：注册 CPU 串（`clip:vnode;`），并往 stderr 打一次 warning（不受 `log=` 约束），说明
  核心版本、需要 R82 / API 4.3、GPU 驻留已禁用、`resident=` 不可用、已退回 CPU 路径。
`canUse()` 的 `apiOk` 判断保持原样，回退后不会触碰 `getNodeResidency`/`getVulkanAPI`。

**构建**：`bin/vvfg.dll` 228,352 B，sha256
`68ba28c904c863805f5074a2933cf7e1a5681bfcf6b44f7925db45dd37312fa2`（含 `vnode:all` 与 warning 串）；
`bin/vsgpu_kernels.cubin` 未变（`29a74595…`）。

**验证**
- R74（`.venv/Scripts/python.exe`，API 4.2）：`test/vvfg_r74_fallback.py` PASS —— warning 出现、
  `core.vvfg.FrameGen` 存在、16 帧亮度 `[20,41,60,83,…,160,160]`、`resident=2` 报
  “needs VapourSynth API 4.3 … this core reports 4.2”。
- R82（`C:\msys64\clang64\bin\python.exe`）：`test/vvfg_resident.py` PASS，无 warning，
  `max |cpu-gpu| luma = 1`。

**部署**：`dev/mpv/vs-plugins/vvfg.dll` → `68ba28c9…`（旧版备份 `vvfg.dll.bak-20261209135904`）；
cubin 已同 sha 未动。部署副本用 R82 冒烟加载通过（FrameGen 存在、出帧、无 warning）。

**回滚**：`Copy-Item dev/mpv/vs-plugins/vvfg.dll.bak-20261209135904 dev/mpv/vs-plugins/vvfg.dll -Force`

---

## 追加：vdlssg（DLSS-G）驻留路径跑通（15:00）

`resident=2` 的 DLSS-G 路径实现完毕并验收通过，细节见 `vs-dlssg/docs/vdlssg-gpu-resident.md`。

- 交换层：会话自建 5 个 D3D12 共享 buffer（颜色 ×2 = R10G10B10A2、运动 ×2 = R16G16_FLOAT、输出 ×1）
  + 一个可共享 fence；CUDA 导入后由内核直接读写，主机不碰像素。
- 关键取值：导入 D3D12 resource 句柄必须 `flags = CUDA_EXTERNAL_MEMORY_DEDICATED`、`size = 真实分配字节数`，
  否则导入/映射返回 `CUDA_ERROR_INVALID_VALUE`。**此前探针得出的“D3D 内存无法映射”是探针取值错误，不成立。**
- 验收（`work/vk-interop/test/vdlssg_resident.py`，R82）：16 帧 640x360，`max |cpu-gpu| luma = 1`，
  插帧确实发生，1.3 ms/帧（引擎评估 0.7 ms/帧），`PASS`、退出码 0。
- CPU 路径回归：luma 序列与 12-07 基线完全一致；`plugins_load.py` / `plugins_load_cpu.py` PASS。
- 已知：`mv` 剪辑也必须在 GPU 上（host mv 会得到明确错误）；未测真实运动向量与 1080p；
  节点留到解释器退出才释放会在 `freeFilter` 里 AV（先 `del` + `clear_cache()` 则正常）。
- 未部署到 `dev/mpv/vs-plugins`，未 commit。

## 追加：autoload 才是初始化崩溃的原因，interop 已跑通（12-09 22:40）

**归因更正**：vdlssg 在 mpv 里的 SIGSEGV 与 `resident`、与宿主构建都无关，只与**加载方式**有关。
同一 build-interop mpv、同一 DLL：`VAPOURSYNTH_EXTRA_PLUGIN_PATH` autoload → 3/3 崩；
`core.std.LoadPlugin` 显式 → dev/mpv 5/6、interop 6/6 通过。12-03 旧 DLL 在 autoload 下同样崩，
所以是长期存在的路径缺陷，不是本日改动引入。崩溃签名是 sm86 代理把 hook 打进“当前被当作渲染
入口的模块”的只读段（dev/mpv 里 `vvfg.dll+0x38d50`，interop 里 `version.dll+0xb8d50`）。

**interop DLSS-G 全驻留（显式加载）**：`GPU path enabled: 1920x816 ... planes exported by
vsxexport`，`resident frame ... 2.51 ms (gpu 2.51 cp 0.00)`，`GPUDownload` 0 次、`cp 0.00`。
`82-vdlssg-e2e.sh` 真实 1080p 48 帧：驻留帧 28、下载 0、`finished playback, success`。
`83-vdl-bisect.sh` 三段 rc=0（stage2 需补 `vsxexport`，否则纯 GPU 帧进不了 VO）。

**代码/脚本**：新增 `work/vk-interop/test/_vfg_load.py`（显式加载 + 拒绝 autoload 环境变量）；
`test/vdlssg_gpu_e2e.vpy`、`vdl_e2e_2/3/3b/4.vpy` 改用它；`82/83/84` 改传 `VDLSSG_PLUGIN_DIR`，
并把插件 stderr 存成 `*.plugin.log` 再统计。

**仍未解决**：autoload 崩溃的根因（代理选错补丁目标）没定位；退出段 AV（17.5%，§9.2）与本轮无关；
vxessfg 驻留路径仍未验证（加载方式修好后可以补验）。

**autoload 已被插件自己拒绝（22:47）**：`frame_gen.cpp` 在注册前比对
`VAPOURSYNTH_EXTRA_PLUGIN_PATH` 与自身目录（归一化大小写/斜杠/尾分隔符），命中就不注册并打印
`core.std.LoadPlugin(...)` 的正确用法；`VDLSSG_ALLOW_AUTOLOAD=1` 可强制放行。只作用于
vdlssg / vxessfg（挂 `version.dll` 代理的两个引擎）。dev/mpv 实测：autoload 3/3 `rc=0`（原为
139）、显式加载 `82` 24 帧 PASS。部署 `dev/mpv/vs-plugins/vdlssg.dll` = 432640 B，
`26AB6F6D…`（备份 `.bak-20261209224500`）。代价：把 DLL 当普通 VS 插件丢进标准 plugins
目录的脚本必须改成显式加载。
