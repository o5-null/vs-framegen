# mpv-playkit：vs-framegen 0.3.0 与 ANR 随包（2026-12-03）

## 结论

`mpv-playkit` 的 `vsdlssg` 与 `vs-aji` 两个档位包已改用 **vs-framegen 0.3.0**，
并把 ANR 运行时真正装进包：

- 六个帧生成 DLL：`vdlssg` / `vxessfg` / `vvfg` / `vfsr4` / `vanr` / `vanrvk`
- 五套引擎包：`dlss45` / `xessfg` / `vfg` / `fsr4` / `anr`
- ANR 的 `nr_fg.ini`、模型与 `pack.nrx` 都在 `vs-plugins/anr/`

版本策略仍是**钉死**而不是 `track: latest`：0.3.0 资产与 sha256 写进
`sources.lock.json`，构建可复现、可回滚。

## 改动

| 仓库 | 提交 | 内容 |
| --- | --- | --- |
| `mpv-playkit` | `fd91641` | lock 三处升 0.3.0；两个 pack 加 ANR include/provides；基础组件排除 ANR；DECISIONS 46 |
| `mpv-playkit` | `5e18223` | k7sfunc 钉到 `1.9.0+pre.14`（`01db7f1`），让包内有 ANR vpy |
| `mpv-playkit` | `e33bd8b` | DECISIONS 46 补标准打包与最小分辨率验证 |
| `mpv-playkit` | `f1d6b29` | README 改为六插件五引擎，更新包体积 |
| `k7sfunc` | `01db7f1` | 已推送到 origin；含 ANR 预设与显示名统一 |

关键文件：

- `mpv-playkit/sources.lock.json`
  - `vs-framegen-dlls`、`vsdlssg/engine-framegen`、`vs-aji/engine-framegen`
  - `0.3.0`，356,024,506 B，`sha256 6ca4b6eee74ea79823d2a7e0de78c37d6ef6ca51a2a3f88bf4fdb72d7648a47b`
  - `k7sfunc 1.9.0+pre.14`，570,991 B，
    `sha256 0d1ed5091d8261f510d2620f090235c1858eeadbdc1c9a20a4fe163cfa32f8a6`
- `mpv-playkit/manifests/components.yml`
  - 基础 `vs-framegen-dlls` 仍只装四个核心 DLL，`exclude` 掉
    `vs-plugins/anr`、`vanr.dll`、`vanrvk.dll`
- `mpv-playkit/manifests/packs/vsdlssg.yml`、`vs-aji.yml`
  - `engine-framegen` include/provides 加 ANR 的目录、DLL 与 `nr_fg.ini` 等
- `mpv-playkit/manifests/config.yml`
  - ANR `requires` 改为「随包」

## 验证

```text
python -m build pack --name vsdlssg --jobs 1
  -> repos/dist/mpv-playkit-pre-2026.12.03-anrcheck3-windows-x64-vsdlssg.7z
     399.1 MB, sha256 07445f235060d570c360778edcf45fa709df782a04ba86e3ad51d5bcf9fea308
     全量档包校验通过

python -m build pack --name vs-aji --jobs 1
  -> repos/dist/mpv-playkit-pre-2026.12.03-anrcheck4-windows-x64-vs-aji.7z
     498.1 MB, sha256 888d90b848f4a406175d0f1715ecf7d5204a572d1f0b310bcbebda837d1b2de6
     全量档包校验通过

python -m build smoke --stage dist\stage\mpv-playkit-pre-2026.12.03-anrcheck3-windows-x64-vsdlssg
  -> 冒烟测试通过

python -m build verify --stage dist\stage\mpv-playkit-pre-2026.12.03-anrcheck4-windows-x64-vs-aji --pack vs-aji
  -> exit 0
```

两个 stage 都确认存在：

```text
vs-plugins/vanr.dll
vs-plugins/vanrvk.dll
vs-plugins/anr/nr_fg.ini
vs-plugins/anr/{adapters,kernels,kernels-portable}/pack.nrx
portable_config/menu.conf: 预设 补帧 ANR 2-6× (DLC-vsFG)
```

ANR 实跑（stage 内 mpv，`vo=null`）：

```text
1280x720 30fps 5 帧 -> 构图成功，无异常
640x360 / 320x240    -> vanr: CreateFeature failed (NGX 0xbad00000)
```

`regress --only anr` 默认用 320×240，会把这条硬件/尺寸限制误报为失败；
需要 GPU 真跑时用 ≥1280×720 的源。

## 边界

- `build assemble --pack <name>` 只装配基础 stage，不装档位组件；完整档位包用
  `python -m build pack --name <name>`。
- 归档仍在本地 `repos/dist/`，未 push、未发 GitHub release。
- ANR 引擎包上游没有 LICENSE/NOTICE；随包分发与再分发需自行确认授权。
- k7sfunc 后续若再改 ANR，需要重新 push 并 `build.pin`，否则 lock 仍钉在本次提交。
