# vs-fg 全引擎统一性能基准（2026-12-20）

RTX 3080 10GB（sm_86），R74 `.venv`（VapourSynth R4.2），1080p `media/sintel_trailer_1080p.mp4` Trim 90..113
（24 源帧 → `24*multi` 输出帧）。每引擎独立子进程，先用前 `min(multi*2, 8)` 帧预热（装载/建会话不计入），
再顺序拉完整序列；墙钟每输出帧，同一时段连跑 3 次取最快。脚本 `vs-fg/test/bench_all_engines.py`。

```bat
set PYTHONIOENCODING=utf-8
E:\code\VFI\.venv\Scripts\python.exe vs-fg\test\bench_all_engines.py --multi 2,3,4,6 --best 3 --json vs-fg\obj\bench_all.json
```

环境：运行前把 `dev\mpv\vs-plugins\<engine>\` 的引擎包复制到 `vs-fg\bin\<engine>\`（`vs-fg\bin` 不入库）；
`vlsfg` 的 `lsfg-vk.dll` 取 `dev\mpv\vs-plugins\lsfg`。

## 结果（ms/输出帧）

| 引擎 | multi=2 | multi=3 | multi=4 | multi=6 |
|---|---:|---:|---:|---:|
| `vdlssg` | 7.14 | 5.62 | 4.72 | 4.40 |
| `vxessfg` | 6.34 | 4.94 | 4.45 | — (multi 上限 4) |
| `vvfg` | 5.42 | 4.37 | 3.98 | 3.71 |
| `vanr` | 6.30 | 6.10 | 6.93 | 6.47 |
| `vlsfg` | 7.59 | 5.89 | 5.20 | 4.43 |
| `vfsr4` | 7.51 | — (固定 2) | — | — |
| `vflyhigh` | 21.82 | 17.48 | 16.68 | 14.30 |

注：运行时有机器负载噪声（桌面/mpv 等占 GPU 时偏高，同一配置不同时段可差 ~10–20%）；本表是
`docs` 记录那次连续 3 次运行取最快的结果，JSON 在 `vs-fg/obj/bench_all.json`（未入库）。

## 口径

- 与 `vs-fg/test/engine_bench.py` 的区别：后者是单引擎、固定 1080p 24 源帧、不输出 JSON、且没有 `vlsfg`/`vanr`/`vflyhigh`；
  `bench_all_engines.py` 把七引擎（`vdlssg`/`vxessfg`/`vvfg`/`vfsr4`/`vanr`/`vlsfg`/`vflyhigh`）统一成同一源、同一预热、
  同一墙钟口径，每个引擎独立子进程（NGX 系一个进程一种 Engine=），并可选输出 JSON。
- 未包含 `vanrvk`（Vulkan 后端，与 `vanr` 同引擎；只有 D3D12 版在其包里）、未包含 GPU 驻留分支
  （`Resident=1/2`，需要 R82 核宿主）。
- 比较时注意「multi 越大每输出帧越低」是因为每对只准备一次源帧（打包/上传/建 pair 分摊到 multi 帧上），
  不代表单帧生成更便宜。
