# mpv-playkit 全驻留测试包（vk-interop，2026-12-09）

> 2026-12-09 23:36：工作区根从 `work/vk-interop` 迁到仓库根的 `vk-interop`；测试包从 `pack/` 整体移到 `dev/`。mpv / FFmpeg / libvapoursynth / vsxexport 哈希复核未变。23:42 又同步了 22:46–22:47 重编的引擎（vvfg `248908797449D179`、vxessfg `479132D6E2E16402`、vfsr4 `648F380738B943CF`；vdlssg 未变 `26AB6F6DC0356A83`），`dlss45|vfg|xessfg|fsr4` 目录按源镜像（去掉 `*.log`，runtime 日志共 43 MB 不进包）。


## 目标

用仓库根的 `vk-interop` 本地编译的 interop mpv 打包一个本地测试用 mpv-playkit：

- 可用 vsaji 与 vs-framegen（vsfg）引擎；
- 右键菜单（`MBTN_RIGHT` → `context-menu`，读 `portable_config/menu.conf`）里的 vpy 预设可用；
- 默认全驻留：vpy 里 `Resident = 2`（链头 `std.GPUUpLoad`、链尾不回读），GPU 帧直接交给 interop mpv 的 Vulkan VO；
- 只启用**已经实现全驻留**的 vpy：`MEMC_DLSSG_NV.vpy`（DLSS-G）与 `MEMC_VFG_NV.vpy`（NVIDIA VFG）。

## 产物

| 路径 | 说明 |
| --- | --- |
| `vk-interop/dev/mpv-playkit-resident/` | 解压即用（约 1.52 GB，914 文件） |
| （无归档） | 按用户要求**不生成 zip**，直接拷 `dev\mpv-playkit-resident` 目录即可 |
| `vk-interop/dev/mpv-playkit-resident/README-resident.md` | 包内说明 |

## 构造

基座取仓库外的 `E:\code\dlssg-vfi\dev\mpv`（mpv-playkit 本地 dev 包，2026.12.03），然后覆盖：

| 文件 | 来源 | sha256 前缀 / 大小 |
| --- | --- | --- |
| `mpv.exe` / `mpv.com` / `libmpv-2.dll` | `mpv-src/build-interop`（interop 分支，`v0.41.0-943-g3b1feb36b`，2026-12-09 22:11） | `20D4BAE8FC2FDDB5` / 3,353,600 |
| `avcodec-63` / `avdevice-63` / `avfilter-12` / `avformat-63` / `avutil-61` / `swresample-7` / `swscale-10` | `prefix/bin`（FFmpeg PR #24316，`N-126537-g022320ebd3`） | `A2DCB5EB268BC989`（avcodec） |
| `libvapoursynth.dll` + `libvapoursynthfilters*.dll` | `vs-build82`（R82 + GPU 驻留补丁：`getFrameResidency` / 平面导出） | `3EFB055B0BF2391A` / 3,461,120 |
| `vsscript.dll` | `prefix/bin/VSScript.dll`（R82，2026-12-08） | `69D44AC1EAFAE34C` / 71,168 |
| `Lib/site-packages/vapoursynth/vapoursynth.pyd` | 保留 dev 包的官方 wheel（cp312-abi3，兼容包内 Python 3.15） | `103B77C58AE70C66` / 736,768 |
| `vs-plugins/vsxexport.dll` + `Lib/site-packages/vapoursynth/plugins/vsxexport.dll` | `vs-plugin/vsxexport.dll`（2026-12-09 21:35，D16 修复） | `544707D88C9D44EE` / 25,600 |
| `vs-plugins/vdlssg.dll` | `vs-dlssg/bin`（GPU 构建，`resident=2`） | `26AB6F6DC0356A83` / 432,640 |
| `vs-plugins/vvfg.dll` | `vs-dlssg/bin`（GPU 构建） | `68BA28C904C86380` / 228,352 |

**关键取舍：`vapoursynth.pyd` 必须用官方 wheel 的 cp312-abi3 版本。**
`vs-build82/vapoursynth.pyd` 是用 MSYS2 Python 3.14 编的，包内是 Python 3.15；直接替换会让
VSScript 报 `Failed to import the VapourSynth Python module: DLL load failed while importing vapoursynth`。
官方 pyd 与打过补丁的 `libvapoursynth.dll` ABI 兼容，`core.std.GPUUpLoad` / `GPUDownload` 都在。

## 配置改动

1. `portable_config/mpv.conf`：`vo = gpu-next` 后加 `gpu-api = vulkan`（interop 驻留要求 VO 是 Vulkan 设备）；`hwdec = auto-copy` 保持（源帧是软件帧，链头自己上传）。
2. `portable_config/vs/MEMC_DLSSG_NV.vpy`、`MEMC_VFG_NV.vpy`：`Resident = 0` → `Resident = 2`。
   其它 vpy（`MEMC_XESSFG_NV` / `MEMC_FSR4` / `MEMC_ANR` / `MEMC_MVT_LQ` / `MIX_*`）已从包里删掉。
3. `portable_config/menu.conf`： 「VS 滤镜 (&F)」只留清空 + DLSS-G + VFG；删除「原生滤镜」整段
   （interop mpv 没编 `vf_playkit`）；保留「DLSS 超分」「倍数」「设置」段（都走 `k7f_multi`，对 vpy 生效）。
4. `portable_config/input_uosc.conf`：`playkit-config:vf` 标记区同步为两个预设（`*` = DLSS-G，`)` = VFG）。
5. `Lib/site-packages/vapoursynth/plugins/vsxexport.dll`：随核心自动加载。

**为什么 vsxexport 要自动加载：**`vf_vapoursynth_gpu.c:1400` 用
`vsapi->getPluginByNamespace("vsxexport", core)` 找插件，找不到就打
`GPU path: vsxexport plugin not loaded` 并退回普通路径。k7sfunc 的 `FRAMEGEN_VPY` 只显式
`LoadPlugin` 引擎（vdlssg/vvfg），不加载 vsxexport；把 `vsxexport.dll` 放进 VS 标准插件目录
（`Lib/site-packages/vapoursynth/plugins/`）是最小改动，不用改 k7sfunc。
同时 **不要**设 `VAPOURSYNTH_EXTRA_PLUGIN_PATH`：vdlssg/vxessfg 在 autoload 下会让 NGX
在 `D3D12_Init` 崩溃，插件侧也会拒绝注册。

## 验证状态

按用户要求**没有做完整播放测试**。已做的唯一检查是包内 Python 的 VS 导入：

```
python.exe -c "import vapoursynth as vs; ..."
→ Core R82 / API R4.3；核心含 GPUUpLoad、GPUDownload；自动加载了 vsxexport、vsaji
→ exit 0
```

尚未在最终这份包上跑 `vf=vapoursynth=~~/vs/MEMC_DLSSG_NV.vpy` / `MEMC_VFG_NV.vpy` 的 1080p
播放。此前在临时 stage 上的首跑因 pyd ABI 错误失败（已修正），修正后没有重跑播放。
需要确认时看日志：

```
GPU path enabled: WxH N-bit, VO Vulkan device, planes exported by vsxexport
resident frame ...
```

且不应出现 `vsxexport plugin not loaded` / `HW-downloading` / 隐式 `GPUDownload`。

## 已知问题

- DLSS-G（NGX）退出阶段偶发 AV（rc=139），与驻留无关，见 `docs/vs-gpu-resident-status-2026-12-09.md`。
- 4K 高倍率显存吃紧（DLSS-G 6× / VFG 8×）。
- 包内保留了 vsaji 运行时与 vsaji 插件（`vs-plugins/aji`、`plugins/vsaji.dll`），但没有对应
  预设；vsaji 的驻留路径仍未验证，不放进「默认全驻留」。
