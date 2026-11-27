# playkit 档位：vs-mlrt 移除，改成 vs-aji 完整版（2026-11-28）

## 目标

用户要求：**修改 playkit，去掉 vs-mlrt 包，改为 vs-aji；包内包含 aji 依赖和模型**。
随后澄清：`vs-aji 是 vsdlssg 上包含了依赖和模型的完整版`。

即新的两个交付档位是：

| 包 | 定位 |
| --- | --- |
| `vsdlssg` | 默认档：四个帧生成插件 DLL + 四套引擎运行时 |
| `vs-aji` | 完整版：`vsdlssg` 的全部内容 + aji（插件、libaji 三个后端 DLL、TensorRT / TensorRT-RTX 运行库、conf、8 个模型） |

## 清单与配置改动

- 删除 `manifests/packs/vs-mlrt.yml`（vstrt-rtx、trt-rtx-libs、py-onnx / numpy / protobuf 等
  Python 依赖、六族模型、tensorrt-rtx 第三方说明）。
- 新增 `manifests/packs/vs-aji.yml`（`full: true`），两个组件：
  - `engine-framegen`：与 `vsdlssg` 完全相同的 vs-framegen 0.2.2 合并 zip（四棵运行时目录）；
  - `vsaji`：o5-null/vsaji 的 release zip，`install_to: vs-plugins`，把 `aji/` 整棵落到
    `vs-plugins/aji/`，再由 `copies` 把 `vsaji.dll` 复制到
    `Lib/site-packages/vapoursynth/plugins/vsaji.dll`。
- `manifests/packs/vsdlssg.yml`：删掉原来的 `vsaji` 组件（`disable: true`），头部说明改成
  「vs-aji 是本档全部内容 + aji」，避免两包各带一份。
- `manifests/config.yml`：
  - 去掉 `vs-mlrt` 档；
  - `vs-aji` 启用 `mvt_lq, dlssg, xessfg, vfg, fsr4, aji_rife, aji_upscale, aji_tfix, aji_stack`；
  - `dlssg_native` 原生滤镜的 `packs` 改为 `[vsdlssg, vs-aji, dev]`。
  - 六个依赖 vsmlrt 的旧预设（`rife_dml` / `drba_dml` / `rife_nv` / `drba_nv` / `uai_dml` /
    `uai_nv_trt`）保留在清单里，但**不再被任何档位包启用**；自带 vsmlrt 的用户仍可手动启用。
- `sources.lock.json`：删掉全部 16 个 `vs-mlrt/*` 键；新增
  - `vs-aji/engine-framegen`（复用 vsdlssg 的同一条：vs-framegen 0.2.2，253,832,410 B）；
  - `vs-aji/vsaji`：`1.0.0`，
    `https://github.com/o5-null/vsaji/releases/download/v1.0.0/vsaji-1.0.0-windows-x64.zip`，
    183,499,563 B，`sha256 54c2829d7e2cdc42adbc690b01074c2157a76e5bc3169b1392153deafdee491f`
    （与 release 页面一致；用 `python -m build.pin --pack vs-aji --id vsaji` 写入）。
- `.github/workflows/build.yml`：校验循环与 artifact 上传路径的两处 `vs-mlrt` 改成 `vs-aji`。
- 文档：`README.MD`、`docs/install.md`、`docs/BUILD.md`、`docs/TOOLKIT.md`、`AGENTS.md`、
  `docs/DECISIONS.md`（新增第 40 条）同步为「默认档 / 完整版」；
  `docs/vsaji-1.0.0.md` 是 vsaji 发布记录。

体积：`vsdlssg` 约 338 MB；`vs-aji` ≈ 338 MB + aji 资产 175 MB ≈ **510 MB**
（比原 `vs-mlrt` 的 ~681 MB 小）。

## 验证

1. `common.pack_names()` → `['vs-aji', 'vsdlssg']`，`default_pack()` → `vsdlssg`；
   `pack_components('vs-aji')` → `['vs-aji/engine-framegen', 'vs-aji/vsaji']`。
2. 下载 release 资产后核对 35 个 zip 条目：清单 `provides` 的 28 条
   `vs-plugins/aji/...` 全部存在，无多余文件；sha256 与 release 页面一致。
3. 用该 zip 调 `assemble.install_archive` + `apply_copies` 到临时 stage：
   28 个文件落到 `vs-plugins/aji/`，`Lib/site-packages/vapoursynth/plugins/vsaji.dll` 生成。
4. `config.apply(stage, pack)` 对 `base` / `vsdlssg` / `vs-aji` / `dev` 全部通过；
   `vs-aji` 保留 6 个 vpy（4 个 `MEMC_*` + `MVT_LQ` + `MIX_AJI`），
   `MIX_AJI.vpy` 由 K7sfunc 的 `mpv/portable_config/vs` 提供（k7sfunc 86b8f95）。
5. 未跑完整 `build all` / 7z 打包（长耗时），也未验证 CI。

## 备注

- `vsaji.dll` 的版本与源码都要和 lock 里钉的 zip 一致；换 zip 必须重新 `build.pin`，
  否则 `fetch` 的 sha256 校验会失败。
- aji 运行时布局是扁平的：`trt/` 里必须同时有 `nvinfer_11.dll` 与 `cudart64_13.dll`，
  `trtrtx/` 三件套齐全；后端 DLL 不能挪子目录，否则 error 126。
- `docs/mpv-playkit-config-manifest.md` 与 2026-11-2x 的 release / benchmark 文档是历史记录，
  仍会出现 vs-mlrt，不做改写。

## 后续改动（2026-11-28，用户追加）

1. **删除六个 vsmlrt 旧预设**：`rife_dml`（@）、`drba_dml`（SHARP）、`rife_nv`（$）、
   `drba_nv`（%）、`uai_dml`（^）、`uai_nv_trt`（&）从 `manifests/config.yml` 移除。
   vs-aji 删档后它们已不被任何包启用，vpy 又依赖包内不再提供的 `vsmlrt`，留着只是死配置。
   现存 9 个预设：`mvt_lq`、`dlssg`、`xessfg`、`vfg`、`fsr4`、`aji_rife`、`aji_upscale`、
   `aji_tfix`、`aji_stack`。
2. **mpv.conf 峰值 profile**：在 `portable_config/mpv.conf` 末尾新增
   ```
   [hdr-peak]
   profile-cond=p["video-params/gamma"] == "pq" or p["video-params/gamma"] == "hlg"
   profile-restore=copy
   target-peak=1000

   [sdr-peak]
   profile-cond=p["video-params/gamma"] ~= "pq" and p["video-params/gamma"] ~= "hlg"
   profile-restore=copy
   target-peak=203
   ```
   `target-peak` 在该 mpv 构建里是合法选项（`--list-options`：10–10000，默认 auto）。

验证：整份 mpv.conf 用 `.work\mpv-4d3uwzvb\mpv.exe --config-dir=portable_config --list-options`
加载无解析错误；`config.apply` + `config.check` 对 vs-aji / vsdlssg 通过
（vs-aji 6 个预设、vsdlssg 5 个，菜单里不再出现 DX12/RTX 六项）。

决策记录：`mpv-playkit/docs/DECISIONS.md` 新增 #42（删预设）、#43（峰值 profile）。

提交：mpv-playkit `ab2626a feat(config): 删除 vsmlrt 旧预设，mpv.conf 按源 gamma 切 target-peak`。

## 2026.11.28 发布（pre-2026.11.28-1062f1d）

- 版本串 `2026.11.28-1062f1d`；k7sfunc 从 `40d1a115`（无 MIX_AJI.vpy）重钉到 `060962b`。
- 产物（repos\dist）：基础包 167,801,214 B / vsdlssg 347,459,618 B / vs-aji 453,257,516 B，均已通过 `build verify --pack`。
- sha256：`b515f321...`、`c55e87d4...`、`3ebfb8e5...`。
- release：https://github.com/o5-null/mpv-playkit-pre/releases/tag/pre-2026.11.28-1062f1d（3x7z + 3x .sha256）。
- mpv-playkit main 已推送到 1062f1d。
