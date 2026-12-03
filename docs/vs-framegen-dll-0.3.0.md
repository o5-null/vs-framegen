# vs-framegen DLL 0.3.0：ANR 双引擎、VFG 8×、原生滤镜 ABI 5

2026-12-03

本版是 `v0.2.2`（`06a2a01`）之后的累积发行，源码提交范围 `06a2a01..v0.3.0`，共 88 个提交。
发行仍按 AGENT.md 的约定：安装/用法只维护 `docs/install.md`，release 正文只写本版改动与附件，
附件仍是一个 `vs-framegen-<版本>.zip`，`vs-plugins\` 下 DLL 与引擎包同级。

## 本版改动

### 新引擎：ANR（`core.vanr` / `core.vanrvk`）

- 新增 Apex Neural Rendering 帧生成的两个后端：`vanr`（D3D12，`7f7099f`）与 `vanrvk`
  （Vulkan，`3fd97a0`，单次拷贝回读）。两者共用一个 `anr\` 引擎包，`multi` 2–6。
- 多帧批处理按官方形状修正槽位时序（`07622bd`），`mvecScale=1,1` 与
  `FG_SESSION_RESET_ON_HOLD`（`3f3e843`）。
- **引擎包随附件分发**：`vs-plugins\anr\`，与 `vanr.dll` / `vanrvk.dll` 同级；`nr_fg.ini`
  必须在该目录，或由 `proxy_dir` / `VANR_PROXY_DIR` 指定。上游包未附 LICENSE/NOTICE，
  分发与再分发请自行确认授权；只有 DLL 时插件仍会报错退出。

### VFG（`core.vvfg`）：8× 与单 context

- 生成路径改为**单 context / 单 effect**：一对帧只绑一次，逐张按 `FrameMultiplier=multi`、
  `FrameIndex=1..multi-1` 出图，不再给每个 in-between 建一条 CUDA context（`15de504` 的探针与
  `docs/benchmark/vfg-single-context-2026-12-02.md`）。输出与旧 5-lane 路径逐位相同。
- `multi` 上限从 6 提到 **8**（`fg_types.h`），桥的 `kMaxMulti`/`kOutMax` 同步改为 8/7
  （`PK_MAX_OUT=7`）。
- 桥内每对增加分段计时：`blit_in / copy_in / gen / copy_out / blit_out`（`vfg_bridge_gpu.cpp`），
  日志仍是 `log=1` 或 `PLAYKIT_DEBUG` 才打。
- 模型档参数此前叫 `quality`，本版与 VS 参数统一为 **`mode`**（0 low / 1 medium / 2 high）。

### 原生滤镜桥（ABI 5）

- 零拷贝桥（`2f6d545`）之后的 ABI 5：`desc` 增加切镜/去重阈值与模型档，HDR（PQ/HLG）直通，
  引擎直接输出 P010/NV12（`d3e2419`、`c8ca561`、`9de81c3`）。
- 可选导出 `vdlssg_bridge_set_wakeup`：ticket 完成时在 dispatch 线程回调，滤镜据此走异步取回
  （`pk_ring_pop_ready`）；旧 DLL 没有该符号时滤镜自动退回阻塞 `wait`。`close` 会先摘回调再停
  dispatch，`abandoned` 泄漏路径不会在滤镜销毁后回调（`bridge.cpp`、`vfg_bridge.cpp`、
  `dispatch.cpp`）。
- `desc.quality` 改名为 `desc.mode`（偏移仍是 156，ABI 5 的 `reserved` 区），滤镜选项同步为
  `mode=`；旧滤镜二进制不受影响，重新编译的桥调用方需改名。

### vdlssg：DLSS 超分（SR）

- 打通 `sr` / `sr_order`：`sr` 给目标尺寸，`sr_order=0` 先超分再插帧（零拷贝）、`sr_order=1`
  先插帧再逐输出帧超分；`multi=1` 是只超分。运动矢量输入、camera 参数与 GPU copy 路径一并修复
  （`44be4f0`、`e19dfdf`、`c6ad69d`）。
- 转向 sm86 INT8 内核（`M-INT8` + `IsHDR`/`MVLowRes` flags + proxy 全路径检查，`09453f2`），
  并修正 ini 模式恢复时机（首次 `evaluate` 之后，`403004f`）；备份串改用 `std::string`，
  非 ASCII 不再被 `wstring` 截断。
- 引擎包 `dlss45\dlssg_sm86\sr\` 增加 SR 运行库（`sr_kernels.dll`、`nvngx_dlss.dll`），
  这是本版附件比 0.2.2 大约 97 MB 的原因。

### 公共行为与修复

- 切镜改用 HOG 检测，新增重复帧检测，HDR 色彩属性回退（`4e7f53f`）；阈值通过 ABI 5 下放到
  引擎侧，VS 参数 `scene_threshold` / `duplicate_threshold` 不变。
- session 跨 seek 保活，去掉每次帧步退的冷启动（`0be627f`）。
- 修生成帧全黑：颜色纹理在 `evaluate` 前重新上传（`e55613a`）。
- `log=0` 完全静默，新增 `VDLSSG_LOG_FILE` 缓冲出口（`5f20462`）；VS 滤镜错误同时写 stderr
  （`0ca7c3e`）。
- 构建：消除 `cl` 的 `getenv` 弃用洪泛与 `vanrvk` 计数格式告警（`c8c7606`）。

## 构建与打包

- 构建：`cmd /c vs-dlssg\src\build.bat`，日志 `work\build-0.3.0.log`，无 error/failed；
  一次产出七个 DLL（`vdlssg` / `vxessfg` / `vvfg` / `vfsr4` / `vanr` / `vanrvk` / `sront`），
  `sront.dll` 是 SR 对照构建，不发布。
- DLL 时间戳 2026-12-03 16:56:52–16:57:51，晚于最后一次源码提交，确认打进去的是 HEAD 源码。
- 打包脚本 `work\pack-0.3.0.ps1`：取六个 DLL + 五棵引擎（`dlss45` / `xessfg` / `vfg` / `fsr4` /
  `anr`），剔除 `*.log`（含 `anr\nr_fg-*.log`）与 `fsr4\shader_cache`，`sront.dll` 不入包，
  `tar -a` 压成 `vs-plugins\`。
- 资产 `work\vs-framegen-0.3.0.zip`：**356,024,506 B**，
  `sha256 6ca4b6eee74ea79823d2a7e0de78c37d6ef6ca51a2a3f88bf4fdb72d7648a47b`。

## 验证（本机，RTX 3080 10GB）

| 项目 | 命令 | 结果 |
| --- | --- | --- |
| 六插件加载 | `work\smoke-0.3.0.py`（`.venv`，R74 / API 4.2） | 六个都 `ok True`（`FrameGen` 存在） |
| vdlssg 6× 出帧 | `vspipe.exe -p test\mf6.vpy NUL` | `exit=0`（`cmd /c`），288 帧 4.10 s（70.26 fps） |
| vvfg 8× 出帧 | `VFG_MULTI=8 vspipe.exe -p test\vfg4.vpy NUL` | `exit=0`，192 帧 5.88 s，日志 slot 7/7 |
| vanr D3D12 | `work\smoke-anr-030.py vanr` | `exit=0`，6 源帧 ×2 = 12 输出帧 |
| vanrvk Vulkan | `work\smoke-anr-030.py vanrvk` | `exit=0`，12 输出帧 |
| 桥 vdlssg 6× | `dev\mpv\mpv.exe … --vf=playkit=multi=6:dll=vs-plugins/vdlssg.dll` | ABI 5，60 源帧 → 355（生成 295 = 59×5），`asynchronous result collection` |
| 桥 vvfg 8× | 同上，`multi=8` + `vvfg.dll` | `max_multi=8`，60 源帧 → 473（生成 413 = 59×7），异步取回 |
| 新导出 | `dumpbin /exports vdlssg.dll / vvfg.dll` | 两者都有 `vdlssg_bridge_set_wakeup`，`abi` 仍返回 5 |

冒烟 run 的 stderr 里仍有既有的 NGX 噪声（`failed to load NGXCore: 126`、随后从驱动目录加载成功），
与本次改动无关。

## 仍然没有验证到的部分

1. **SR 端到端**：`sr` / `sr_order` 与 INT8 路径本轮没有跑真实 SR 输出；只确认 `vdlssg` 主路径、
   VFG 8×、ANR 双后端与原生滤镜异步桥可用。
2. **HDR 直通**：ABI 5 的 PQ/HLG 只做了代码检查，没有用 HDR 片源做目视对比。
3. **性能数字未复测**：VFG 8× 与 ANR 的吞吐沿用各自提交时的实测；本轮只确认正确出帧。
4. **ANR 引擎包**：本轮验证用的是 `vs-dlssg\bin\anr`；包已随附件提供，但用户侧缺包时的报错路径
   未单独复测。

## 发行

- tag `v0.3.0` 指向 `0d549d9`；release
  <https://github.com/o5-null/vs-framegen/releases/tag/v0.3.0>，附件
  `vs-framegen-0.3.0.zip`：**356,024,506 B**，
  `sha256 6ca4b6eee74ea79823d2a7e0de78c37d6ef6ca51a2a3f88bf4fdb72d7648a47b`
  （附件已按“包含 ANR”的决定重打，GitHub 侧 digest 以重传后为准）。
- 发行时的 tag 指向 `0d549d9`；本条 ANR 补充记录随后单独提交，所以 main 会在 tag 之后多一个
  docs 提交，tag 不移动。
- release 正文草稿在 `work\release-0.3.0.md`；安装与目录布局见
  <https://github.com/o5-null/vs-framegen/blob/main/docs/install.md>。
- 下游（不在本仓库）：`mpv-playkit` 的 `sources.lock.json` 升到 0.3.0 与新 sha256，
  `k7sfunc` 的 ANR / VFG 8× / `mode` 参数按本版对齐。

## 教训

- PowerShell 里 `vspipe … 2> file` 之后 `$LASTEXITCODE` 会读到 -1，而 `cmd /c` 的 `%errorlevel%`
  是 0；判断退出码要用 `cmd /c`，否则会把成功的 run 当成失败。
- ANR 包上游没有 LICENSE/NOTICE；是否随包分发由发行者决定，打包脚本仍要显式列出引擎目录，
  不能“把 bin 下所有目录都带上”。
- 桥的唤醒回调需要在 `close` 里先摘掉再停 dispatch；否则 `abandoned` 的 Bridge 故意泄漏时，
  回调仍可能在滤镜销毁后触发。
