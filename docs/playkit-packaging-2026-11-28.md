# PlayKit 打包产物的引擎布局（2026-11-28）

## 症状

从打包产物根目录裸跑滤镜（不给 `dll=` / `proxy_dir=`）：

```powershell
.\mpv.com --no-config --vf=playkit --frames=10 clip.mp4
```

日志只有一行

```
[playkit] playkit: cannot load <包根>\vdlssg.dll; bridge unavailable
```

之后**没有任何提示**地按原帧率播放（`vf_playkit` 的失败策略就是降级直通，
`mpv-src/video/filter/vf_playkit.c:8`）。原因：包里 `vdlssg.dll` 只放在
`vs-plugins\`，不在 `mpv.exe` 同级。

## 根因（源码级查找顺序）

`mpv-src/video/filter/pk_bridge.c`：

- `pk_resolve_path(in, ...)`：`in == NULL` 时默认 DLL 名是 `vdlssg.dll`；
  绝对路径直接用；否则先按**工作目录** `GetFullPathNameW` 判存在，再拼
  **exe 目录 + 相对串**判存在，最后退回原相对串（`pk_bridge.c:120-190`，日志字符串
  `cannot resolve bridge paths` 已不再出现，改为直接回退）。
- `proxy_dir`（`version.dll` 所在目录）未给时，取 **DLL 所在目录**：
  `pk_proxy_dir(dll_path, dir, ...)`（`pk_bridge.c:222-225`→`adesc.proxy_dir`，`pk_bridge.c:285`）。
- 引擎侧 `vs-dlssg/src/ngx_session.cpp:99-107` 硬要求 `<proxyDir>\version.dll` 存在，
  NGX 运行时目录是 `<proxyDir>\dlssg_sm86\runtime`（`ngx_session.cpp:1486-1488`），
  预设读 `<proxyDir>\dlssg_sm86.ini`（`:1425`）。`proxyDir` 为空**没有**自动回退
  （vpy 路径那条 `moduleDir\dlss45` 回退只属于 `frame_gen.cpp`）。

结论：裸跑要成功，必须同时满足

1. `vdlssg.dll` 在**工作目录或 exe 目录**（默认名）；
2. **该 DLL 所在目录**本身就有 `version.dll` + `dlssg_sm86\` + `dlssg_sm86.ini`。

只补 `dll=` 配置解决不了裸跑：`proxy_dir` 仍会落在 `vs-plugins\`，那里没有 `version.dll`。

## 最终布局

打包产物（`work/dist/mpv-playkit-2026.11.28`，由 `work/pack_dev.ps1` 生成）：

```
包根\
  mpv.exe  mpv.com  libmpv-2.dll  python*  av*.dll  ...
  vdlssg.dll            ← 新增：与 mpv.exe 同级（裸跑默认名）
  version.dll           ← 新增：DLSS-G proxy（引擎要求的 proxyDir 内容）
  dlssg_sm86.ini        ← 新增
  dlssg2f.exe           ← 新增
  dlssg_sm86\           ← 新增（backend/ kernels/ runtime/ ...，约 37 MB）
  vs-plugins\
    vdlssg.dll          ← 保留：VS（vpy）预设按模块目录找引擎
    dlss45\             ← 保留：显式 proxy_dir= 与 VS 预设的自动回退目标
      version.dll  dlssg_sm86.ini  dlssg2f.exe  dlssg_sm86\  README.md
    fsr4\  vfg\  xessfg\  ...
```

开发 stage（`work/stage_dev_mpv.ps1` → `work\mpvdev`）用同一套布局，方便本地裸跑复现。

### 为什么选"根目录镜像一份"而不是改源码

- 源码改动（`pk_bridge.c` 里给默认 proxy 目录加回退，比如 DLL 目录为空时试
  `vs-plugins\dlss45`）能省 45.8 MB，但属于**改滤镜行为**：任何"同名目录"猜测都可能
  在用户自装引擎时指错目录，且本轮任务明确不动 `mpv-src/video/filter` 逻辑。
- 镜像布局只动打包脚本，代价是包根多 45.8 MB（产物 963.5 MB → zip 542 MB，
  压缩后增量远小于 45 MB），换来"解压即用、裸跑即通"。
- **保留** `vs-plugins\vdlssg.dll` + `vs-plugins\dlss45\` 是必须的：
  - `menu.conf` 生成的命令是
    `set hwdec d3d11va; vf set playkit:multi=N:dll=vs-plugins/vdlssg.dll:proxy_dir=vs-plugins/dlss45`
    （`mpv-playkit/manifests/config.yml` 的 `native` 段），显式路径必须继续可解析；
  - VS（vpy）预设的引擎模块就在 `vs-plugins\vdlssg.dll`，`frame_gen.cpp` 的自动回退
    目标是 `<moduleDir>\dlss45`；
  - `installer/mpv-FilterBench.bat:21-22` 与 `mpv_filter_bench_report.ps1:95` 也写着
    `BENCH_DLL=vs-plugins/vdlssg.dll`、`BENCH_PROXY=vs-plugins/dlss45`。

### 查找顺序（实测）

| 场景 | `vdlssg.dll` | `proxy_dir` | 结果 |
| --- | --- | --- | --- |
| 包根裸跑 `--vf=playkit` | cwd 命中包根 `vdlssg.dll` | 未给 → DLL 目录 = 包根 | 通过 |
| 其它目录启动 `mpv.com --vf=playkit` | cwd 未命中 → exe 目录 + `vdlssg.dll` | 未给 → 同上 | 通过 |
| 其它目录 + 显式相对 `dll=vs-plugins/vdlssg.dll:proxy_dir=vs-plugins/dlss45` | cwd 未命中 → exe 目录拼接 | cwd 未命中 → exe 目录拼接 | 通过 |
| 包根 + 显式相对（菜单命令） | 命中 `vs-plugins\` | 命中 `vs-plugins\dlss45` | 通过 |

## 脚本改动

| 文件 | 改动 |
| --- | --- |
| `work/pack_dev.ps1` | `[3b]` 把 `vs-dlssg\bin\vdlssg.dll` 与 `vs-plugins\dlss45\` 的内容镜像到包根；`[3c]` 断言根级 `mpv.exe`/`vdlssg.dll`/`version.dll`/`dlssg_sm86.ini`/`dlssg_sm86\runtime` 存在且同级；`[5]` 清单打印根级与 `vs-plugins` 两份 DLL |
| `work/smoke_pack.ps1` | 重写为**带断言**的冒烟：先查根级布局，再跑两个用例（裸跑 + 显式相对），每个用例断言 exit 0、日志含 `playkit: bridge ABI 4`、`frames out … generated=N` 且 N>0、无 `cannot load …vdlssg.dll`、无 `bridge unavailable` |
| `work/stage_dev_mpv.ps1` | 开发 stage 从 `vs-dlssg\bin\vdlssg.dll`（权威二进制）取引擎、从 stage 的 `vs-plugins\dlss45` 取 proxy，扁平铺进 `work\mpvdev` 并做同样的存在性断言；顺带把 `mpv.com` 也拷进去 |

`work/` 下三个脚本是本地诊断脚本，未入库（见 `.gitignore`）；文档才是交付物。

## smoke 跑法

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File work\pack_dev.ps1   # 出包（含根级引擎）
powershell -NoProfile -ExecutionPolicy Bypass -File work\smoke_pack.ps1 # 两个用例 + 断言
```

`smoke_pack.ps1` 的日志落在 `work\pack_smoke\{bare,explicit}.{out,err,log}.txt`；
用 `--log-file` 才拿得到 `playkit:` 的 info 行（stdout 上默认也会打，但重定向时顺序会乱）。

## 实跑结果（2026-11-28）

1. **产物同级**：`[3c]` 断言通过；清单 `mpv.exe 16923648 17:38:41`、
   `vdlssg.dll 284160 17:11:49`（SHA256 `7ECD10B3…975E`，与
   `vs-dlssg\bin\vdlssg.dll` 一致）、`version.dll 815240`，均在包根。
   zip 542289957 字节。
2. **包根裸跑** `mpv.com --no-config --vf=playkit --frames=10`：
   `playkit: bridge ABI 4 engine=1 max_multi=2 outstanding=2`、
   `playkit: frames out source=6 generated=5 total=11`、exit 0。
3. **其它目录**（cwd=`E:\code\dlssg-vfi\work`，绝对路径调用包内 `mpv.com`）：
   - 裸跑 → `bridge ABI 4`、`generated=3`、exit 0（exe 目录回退命中）；
   - 显式相对 `dll=vs-plugins/vdlssg.dll:proxy_dir=vs-plugins/dlss45` → 同上。
4. **显式相对路径仍工作**（包根 cwd）：`[explicit] exit=0 generated=3`。
5. 开发 stage（`work\mpvdev`）裸跑：`bridge ABI 4`、`generated=3`、exit 0。

## 坑与残留问题

- **静默旁路**：缺 `vdlssg.dll` 时只有一行 `cannot load`（info 级），播放照常；
  脚本/用户很容易当成"滤镜没效果"而不是"没加载"。
- **缺 proxy 不是静默失败**：包根只有 `vdlssg.dll` 而没有 `version.dll` 时，实测是
  `playkit: cannot load <包根>/version.dll (error 126)` 之后**进程卡在第 0 帧不退出**
  （`--frames=5` 也要外部超时杀掉）。所以根级镜像必须四件套齐全，不能只拷 DLL。
- **只给 `dll=` 不给 `proxy_dir=`**：proxy 目录 = DLL 目录。`dll=vs-plugins/vdlssg.dll`
  单独用时 proxy 会落在 `vs-plugins\`，那里没有 `version.dll`，引擎按
  `proxy version.dll not found` 硬失败。写命令必须同时给 `proxy_dir=vs-plugins/dlss45`
  （菜单生成的命令已经这样做了）；或者用裸跑。
- **盘符进不了 `vf` 子选项**：`--vf=playkit:dll=E:\...` 会被 `:` 切断，
  `Error parsing option vf`。试过 `\:` 与 `dll=E\:\\...`，都不能解析（2026-11-28 实测）。
  "别的目录绝对路径调用"的可行做法是**相对包根的路径 + exe 目录回退**，或干脆裸跑；
  这条与 AGENTS.md 里 `vf=vapoursynth` 的盘符坑同源。
- **包根多了一个 `version.dll`**：应用目录优先级会盖过 system32，包根所有程序
  （`python.exe`、`yt-dlp.exe`）启动时都会加载这个 proxy。实测 `python.exe -c "import sys"`
  与 `mpv --version` 正常；这是 DLSS-G proxy 的标准用法，但属新增暴露面，写入包说明。
- **发布链尚未同步**：`mpv-playkit/build/assemble.py`（真正的 release 打包）仍只把引擎装到
  `vs-plugins\`，`REQUIRED_ROOT` 也没有根级引擎项。要修发布包需要在那条链里加一个
  "根级镜像" 步骤（装配完 `install_to: vs-plugins` 的组件后，把
  `vs-plugins/vdlssg.dll` 与 `vs-plugins/dlss45/{version.dll,dlssg_sm86.ini,dlssg2f.exe,dlssg_sm86}`
  再拷一份到 stage 根），并把 `vdlssg.dll`/`version.dll` 加进 `REQUIRED_ROOT`；
  该仓库有自己的 CI 与 7z 产物体积约束，需单独评审，本轮只改 `work/` 诊断链。
