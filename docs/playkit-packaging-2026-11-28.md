# PlayKit 打包产物的引擎布局与裸跑查找（2026-11-28）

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
`vs-plugins\`，不在 `mpv.exe` 同级，而旧的默认解析只认 cwd / exe 目录。

## 结论与方案取舍

- **曾做过**包根镜像（把 `vdlssg.dll` + `vs-plugins\dl45` 四件套平铺到包根，`work/pack_dev.ps1 -MirrorEngine`）。
  实测可用，但代价是 +45.8 MB、包根多一个 `version.dll`（应用目录优先级会盖过
  system32，包根所有程序启动都加载它），且与"插件资产集中在 `vs-plugins\`"的组织方式相悖。
- **最终采用**：滤镜侧改 `pk_bridge` 的默认查找，在 `vs-plugins` 子树里找引擎与 proxy。
  用户原则原话：「为了以后对其他 vs 方便迁移到原生，在 vs-plugin 下面查找，会查询子文件夹」。
  这样发布链不用改、包不再有第二份引擎，`vs-plugins\` 成为唯一引擎来源。
- 镜像段落保留为 `-MirrorEngine` 开关（默认关），仅用于对照实验；关闭时脚本会
  **反向断言**包根没有 `vdlssg.dll` / `version.dll` / `dlssg_sm86.ini` / `dlssg_sm86`，
  防止镜像被悄悄加回来让冒烟因"碰巧命中 cwd"而假通过。

## 目标查找顺序（本轮脚本与断言按此编写）

`mpv-src/video/filter/pk_bridge.c`：

1. **DLL**：`dll=` 给了就按给的解析（绝对路径直接用，相对路径先 cwd 再 exe 目录）；
   没给时默认 `vdlssg.dll`，顺序为 **cwd → exe 目录 → `exe\vs-plugins` 子树**
   （有界递归，深度 ≤ 3）。
2. **proxy 目录**：`proxy_dir=` 给了就按给的解析；没给时顺序为
   **DLL 所在目录 → `<dll_dir>\dlss45` → `exe\vs-plugins` 子树里含
   `version.dll` + `dlssg_sm86\runtime` 的目录**。
   `<dll_dir>\dlss45` 排在子树扫描之前；`vs-plugins\dlss45` 相对 exe 深度 2，
   在 ≤3 的递归上限内，所以引擎在 `vs-plugins\vdlssg.dll` 时单靠这条就能命中 proxy。

命中后日志打两行来源标记（info 级，半角冒号，路径与括号之间一个空格）：

```
playkit: dll <完整路径> (option|cwd|exe|vs-plugins)
playkit: proxy <完整路径> (option|dll-dir|dlss45|vs-plugins)
```

括号里是命中方式：`option` 表示显式 `dll=`/`proxy_dir=`；`cwd`/`exe` 是旧的相对回退；
`vs-plugins` 表示子树查找；proxy 的 `dll-dir` 是 DLL 同目录、`dlss45` 是
`<dll_dir>\dlss45`（候选里排在子树扫描之前）。冒烟用这两行证明"走的是查找"而不是
"cwd 里碰巧有一份"——这是新增的反假通过手段。

引擎侧约束不变（`vs-dlssg/src/ngx_session.cpp`）：proxy 目录必须有 `version.dll`
（`:99-107`，缺失即 `proxy version.dll not found in the plugin directory` 硬失败），
NGX 运行时在 `<proxyDir>\dlssg_sm86\runtime`（`:1486-1488`），预设读
`<proxyDir>\dlssg_sm86.ini`（`:1425`）。

## 最终布局（无根级镜像）

打包产物（`work/dist/mpv-playkit-2026.11.28`，由 `work/pack_dev.ps1` 生成）：

```
包根\
  mpv.exe  mpv.com  libmpv-2.dll  python*  av*.dll  ...
  vs-plugins\
    vdlssg.dll          ← 唯一引擎副本（裸跑靠 exe\vs-plugins 查找命中）
    dlss45\             ← 引擎的 proxy 目录
      version.dll  dlssg_sm86.ini  dlssg2f.exe  dlssg_sm86\  README.md
    fsr4\  vfg\  xessfg\  ...
```

开发 stage（`work/stage_dev_mpv.ps1` → `work\mpvdev`）用同一形状，`vs-plugins\{vdlssg.dll,dlss45}`，
不再把引擎平铺到 play 根，便于本地复现发布布局。

## 发布链复核：不需要改

- `mpv-playkit/manifests/components.yml` 的 `vs-framegen-dlls`（`install_to: .`）把
  `vs-plugins/vdlssg.dll` 装进基础包；`manifests/packs/vsdlssg.yml` 的 `engine-framegen`
  （`install_to: .`，include `vs-plugins/dlss45|dlss45|vfg|fsr4`）把 proxy 装到
  `vs-plugins/dlss45/`。两者正好是新查找的目标位置。
- `mpv-playkit/build/assemble.py:26-46` 的 `REQUIRED_ROOT` 不含引擎项，
  `build/verify.py:17-21` 的 `FORBIDDEN_PARTS/SUFFIXES/ROOT_NAMES` 也无根级引擎规则，
  所以既不用加"根级镜像"步骤，也不用为布局改校验。
- `manifests/config.yml` 的 `native` 段生成的菜单命令
  `vf set playkit:multi=N:dll=vs-plugins/vdlssg.dll:proxy_dir=vs-plugins/dlss45`
  继续有效（显式路径优先），无需同步。
- `installer/mpv-FilterBench.bat:21-22`、`mpv_filter_bench_report.ps1:95` 的
  `BENCH_DLL` / `BENCH_PROXY` 同样依旧是合法路径。

即：**没有"发布链未同步"的遗留项**，发布包与 `work/` 诊断链布局一致。

## proxy 放在 `vs-plugins\dl45`（而非包根）是否正常

正常。实测（显式 `proxy_dir=vs-plugins/dl45`，包根无 `version.dll`）：
`playkit: bridge ABI 4`、`frames out source=6 generated=3`、exit 0。
反过来只给 `dll=vs-plugins/vdlssg.dll`、不给 `proxy_dir=`（proxy 目录因此落在
`vs-plugins\`，那里没有 `version.dll`）时：

```
playkit: proxy ...\vs-plugins\version.dll not loaded (126)
playkit: engine open failed: proxy version.dll not found in the plugin directory; bridge unavailable
playkit: frames out source=6 generated=0 total=6
```

exit 仍是 0——这正是新查找要补的缺口（proxy 目录要多探一层 `dl45`）。

## 脚本与 smoke

| 文件 | 职责 |
| --- | --- |
| `work/pack_dev.ps1` | 从 stage 出包；引擎只装 `vs-plugins\`；`-MirrorEngine` 打开才做根级镜像；`[3c]` 断言 `mpv.exe`、`vs-plugins\vdlssg.dll`、`vs-plugins\dl45\{version.dll,dlssg_sm86.ini,dlssg2f.exe,dlssg_sm86\runtime}` 存在，开关关闭时反向断言包根干净 |
| `work/stage_dev_mpv.ps1` | 建 `work\mpvdev`，引擎放 `vs-plugins\`，同样的正/反向断言；`-MirrorEngine` 可选 |
| `work/smoke_pack.ps1` | 前置布局检查 + 两个用例（裸跑 / 显式相对），逐项断言 |

`smoke_pack.ps1` 的断言清单（每个用例都要过）：

1. `exit == 0`
2. 日志含 `playkit: bridge ABI 4`
3. `playkit: frames out source=… generated=N total=…` 且 `N > 0`
4. 无 `cannot load …vdlssg.dll`、无 `bridge unavailable`
5. 两行来源标记都存在，且来源符合用例：
   - 裸跑：`dll` 标记括号内必须是 `vs-plugins`（防止 cwd 里有一份就假通过），
     proxy 标记括号内是 `dlss45` 或 `vs-plugins`；
   - 显式：两行都必须标 `option`（证明显式路径优先、没有悄悄回退）。

反面案例（写进说明，解释为什么第 3 条不能省）：只给 `dll=vs-plugins/vdlssg.dll`
而不给 `proxy_dir=` 时，proxy 目录落到 `vs-plugins\`（那里没有 `version.dll`），
旧实现 **exit 0 但 `generated=0`**，帧率照旧。只看退出码会把这种失败当成功。

跑法：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File work\pack_dev.ps1    # 出包（默认不镜像）
powershell -NoProfile -ExecutionPolicy Bypass -File work\smoke_pack.ps1  # 两用例 + 断言
```

日志落在 `work\pack_smoke\{bare,explicit}.{out,err,log}.txt`；必须用 `--log-file`
才拿到带标签的 `playkit:` info 行（stdout 重定向后顺序会乱）。
`--frames=5` + 180 秒超时，不做常驻循环。

## 已验证 / 待验证

旧二进制（尚未含 `vs-plugins` 查找，mpv.exe 16923648）下的实测：

- 显式相对 `dll=vs-plugins/vdlssg.dll:proxy_dir=vs-plugins/dlss45`：`bridge ABI 4`、
  `generated=3`、exit 0 —— proxy 在 `dlss45` 可正常加载（上一节）。
- 其它目录（cwd=`work`）用绝对路径调包内 `mpv.com`：显式相对路径版本 exit 0、`generated=3`。
- 只给 `dll=` 不给 `proxy_dir=`：硬失败但 exit 0（上一节日志），即缺口复现。

待新 `mpv.exe`（含 `vdlssg` 子树查找与来源标记）同步进 stage 后跑最终四条：

1. 包根裸跑 `mpv.com --no-config --vf=playkit --frames=10` → `bridge ABI 4`、
   `generated>0`、`dll … (vs-plugins)`、`proxy … (dlss45|vs-plugins)`、exit 0；
2. 从其它目录用绝对路径调 `mpv.com` 裸跑 → 同上（证明不依赖 cwd）；
3. 显式 `dll=vs-plugins/vdlssg.dll:proxy_dir=vs-plugins/dlss45` → 同上，但两行来源标记
   都应是 `(option)`（不回退）；
4. `work\mpvdev` stage 裸跑 → 同上。

## 坑

- **静默旁路**：默认名找不到 DLL 时只有一行 `cannot load`（info 级），播放照常；
  很容易被当成"滤镜没效果"。
- **失败不一定非零退出**：缺 proxy 时引擎开着开着就降级，`generated=0` 但 exit 0。
  断言必须看 `generated`，不能只看退出码。
- **早期缺 proxy 的镜像实验会卡帧**：只把 `vdlssg.dll` 拷到包根而不给 proxy 时，
  实测会停在 `cannot load <包根>/version.dll (error 126)` 且进程不退出，需要外部超时；
  这也是镜像方案要求四件套齐全的原因。
- **盘符进不了 `vf` 子选项**：`--vf=playkit:dll=E:\...` 会被 `:` 切断，报
  `Error parsing option vf`；`\:` 与 `E\:\\` 同样不行（2026-11-28 实测）。
  "别的目录调用"要靠 exe 目录/`vs-plugins` 回退或裸跑，与本条改动的查找是同一套机制。
- **`$args` 是 PowerShell 自动变量**：在函数里当参数数组用会被覆盖，改叫 `$mpvArgs`；
  另外 `Start-Process -PassThru` 后立刻读 `.ExitCode` 可能是空串，先 `[void]$p.Handle`。
