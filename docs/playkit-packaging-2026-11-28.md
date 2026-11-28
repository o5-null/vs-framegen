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

- **曾做过**包根镜像（把 `vdlssg.dll` + `vs-plugins\dlss45` 四件套平铺到包根，`work/pack_dev.ps1 -MirrorEngine`）。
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

### 产物二进制与体积（2026-11-28 复核）

`work/pack_dev.ps1` 把这三条哈希钉在脚本里（`$EXPECTED`），出包时先校验暂存文件
（`[3d]`），再用 `Expand-Archive` 把 zip 解到 `work\pack_verify` 校验**压缩包内**
的真实内容（`[4b]`），两边都必须一致；换构建时要改表，不要放宽检查。

| 包内路径 | 字节 | SHA256 |
| --- | --- | --- |
| `mpv.exe` | 16953856 | `1606857859E085F7ED6D18F3AF5300205A23CB6E242ED74E7041FC1CB2B32240` |
| `libmpv-2.dll` | 16936448 | `FDB753C2A04E512173B235632D725AA57474612B325813BB97027E2DC6F3DD40` |
| `vs-plugins\vdlssg.dll` | 284160 | `7ECD10B35827FF8DCB1AA307E363CCCCE989F8FE6A1006B40F65123CD08D975E` |

体积：产物目录 **962721149** 字节 / 877 文件；`mpv-playkit-2026.11.28.zip`
**519868410** 字节。作为对照，曾经加过包根镜像的那版 zip 是 542289957 字节，
目录里多一份 45.8 MB 引擎副本。

`libmpv-2.dll` 于 2026-11-28 23:01 随 `mpv.exe` 同批重建；早先包里的
`4DB60115B2D3BBCC…`（16529920 字节，11-25）已废弃，混装时启动虽然正常，但
ABI 与本次 `mpv.exe` 不同批，这条哈希检查就是为了不再出现混装。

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

## proxy 放在 `vs-plugins\dlss45`（而非包根）是否正常

正常，两种用法都实测过（包根都没有 `version.dll`）：

- 显式 `proxy_dir=vs-plugins/dlss45`：`playkit: bridge ABI 4`、
  `frames out source=6 generated=3`、exit 0；
- 不给 `proxy_dir=`（新查找）：DLL 解析到 `vs-plugins\vdlssg.dll` 后，
  `<dll_dir>\dlss45` 直接命中，日志 `proxy …\vs-plugins\dlss45 (dlss45)`，出帧正常。

反面对照（旧的、尚无子树查找的 `mpv.exe` 16923648）：只给 `dll=vs-plugins/vdlssg.dll`
而不给 `proxy_dir=` 时，proxy 目录落在 `vs-plugins\`（没有 `version.dll`）：

```
playkit: proxy ...\vs-plugins\version.dll not loaded (126)
playkit: engine open failed: proxy version.dll not found in the plugin directory; bridge unavailable
playkit: frames out source=6 generated=0 total=6
```

exit 仍是 0。这段历史说明：proxy 目录必须能多探一层 `dlss45`，也说明断言不能只看退出码。

## 脚本与 smoke

| 文件 | 职责 |
| --- | --- |
| `work/pack_dev.ps1` | 从 stage 出包；引擎只装 `vs-plugins\`；`-MirrorEngine` 打开才做根级镜像；`[3c]` 断言 `mpv.exe`、`vs-plugins\vdlssg.dll`、`vs-plugins\dlss45\{version.dll,dlssg_sm86.ini,dlssg2f.exe,dlssg_sm86\runtime}` 存在，开关关闭时反向断言包根干净；`[3d]`/`[4b]` 校验三条二进制哈希（暂存 + zip 解包回读） |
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

## 已验证（2026-11-28 最终一轮）

`mpv.exe` = `1606857…32240`（含 `vs-plugins` 子树查找与来源标记），
`libmpv-2.dll` = `FDB753C2…DD40`，重出包后实测：

| 验证 | 结果 |
| --- | --- |
| 出包哈希（`[3d]` 暂存 / `[4b]` zip 回读） | 三条全部 `ok`，包根无引擎文件 |
| `smoke_pack.ps1` 裸跑用例 | exit 0，generated=3，`dll … (vs-plugins)` / `proxy … (dlss45)` |
| `smoke_pack.ps1` 显式用例 | exit 0，generated=3，两行均 `(option)` |
| 异目录（cwd=`work`）绝对路径裸跑 | exit 0，`bridge ABI 4 engine=1`，`source=6 generated=5 total=11`，来源同上 |
| `work\mpvdev` stage 裸跑 | exit 0，`bridge ABI 4 engine=1`，`source=6 generated=5 total=11`，`(vs-plugins)`/`(dlss45)` |

体积与三条哈希见「产物二进制与体积」一节。

更早一轮（旧 `mpv.exe` 16923648，尚无子树查找）留下的对照记录：

- 显式相对 `dll=…:proxy_dir=…`：`bridge ABI 4`、`generated=3`、exit 0 —— proxy 放在
  `vs-plugins\dlss45` 本身是可用的。
- 只给 `dll=` 不给 `proxy_dir=`：引擎硬失败但 **exit 0**（`generated=0`），即缺口复现，
  也说明断言必须看 `generated`。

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


## 滤镜侧查找与回退（2026-11-28）

目的：包根不再镜像一份引擎（省 45.8 MB）。滤镜自己按固定顺序找 `vdlssg.dll` 与
proxy 目录（`version.dll` + `dlssg_sm86\runtime` 所在目录），顺序固定、可诊断。

### 查找顺序

- DLL：显式 `dll=` → 当前目录 → exe 目录 → `exe\vs-plugins` 子树（深度 ≤3、
  目录预算 200、跳过 reparse point；命中取最浅，同层按完整路径字典序）。
- proxy（未给 `proxy_dir=`）：DLL 所在目录 → `<dll_dir>\dlss45` →
  `<exe>\vs-plugins\dlss45` → `<exe>\vs-plugins` 子树里第一个满足条件的目录。
- 显式 `proxy_dir=` 仍按 绝对路径 → 当前目录 → exe 目录 解析，不回退到其它目录。

### 日志契约（打包冒烟按此断言）

```
playkit: dll <完整路径> (option|cwd|exe|vs-plugins)
playkit: proxy <完整路径> (option|dll-dir|dlss45|vs-plugins)
```

裸跑时 DLL 来源应为 `vs-plugins`，proxy 为 `dlss45` 或 `vs-plugins`。
找不到 proxy 时另打一行 warn `playkit: no proxy directory found …`，引擎打开失败
随后打 `playkit: engine open failed: …; bridge unavailable` 并旁路（exit 0，
`generated=0`，不再是静默降级）。

### 实现

- 新增 `mpv-src/video/filter/pk_find.{h,c}`（251 行）：路径工具（`pk_is_abs`/
  `pk_exe_dir`/`pk_norm_seps`/`pk_ensure_trailing_sep`/`pk_dir_of`/`pk_join`/
  `pk_file_exists`）、有界 BFS 查找（`pk_find_file`/`pk_find_dir`）、
  `pk_find_proxy_ok`、`pk_load_proxy`（从 pk_bridge.c 迁入）。
- `pk_bridge.c` 改为 `pk_resolve_dll`/`pk_resolve_dir`/`pk_resolve_proxy` 三步并打印
  来源行；meson.build 增加 `pk_find.c`。
- 目录预算与深度上限保证最坏情况仍有界：3 层 × 200 目录。

### 验证（mpv.exe SHA256 1606857859E085F7ED6D18F3AF5300205A23CB6E242ED74E7041FC1CB2B32240）

| 场景 | 结果 |
| --- | --- |
| 包根裸跑 `--vf=playkit` | exit 0，`dll … (vs-plugins)` / `proxy … (dlss45)`，`bridge ABI 4 engine=1`，source=7 generated=6 |
| 另一 cwd 用绝对路径调 mpv.com | exit 0，同上两行来源与出帧数 |
| 显式 `dll=…:proxy_dir=…` | exit 0，两行均为 `(option)`，出帧 7/6 |
| 只有 DLL、无 proxy 的目录 | exit 0，warn + `engine open failed`，generated=0，无卡死（120 s 超时内结束） |
| `--vf=playkit=help` | exit 0，4 个选项 multi/dll/proxy_dir/pipe |
| pytest test_75 + test_76 | 12 passed, 1 skipped（缺 `vdlssg_old.dll` 的旧引擎模拟用例） |

打包效果：`vdlssg.dll` 只需放在 `vs-plugins\`（含 `dlss45\`），包根不再需要镜像；
若其它插件仍需要包根副本，与本滤镜无关。

### 已知项：pytest test_76 的旧引擎夹具（不是产品产物）

`test/suite/cases/test_76_playkit_abi4.py:202-207` 的用例
`test_bypass_when_engine_lacks_abi4_fence` 需要 `<bridge_dir>\vdlssg_old.dll`
（`playkit.bridge_dir(exe)` → 开发 stage 的 `vs-plugins\`），用来模拟"引擎不支持
ABI 4 fence"的旁路路径。文件缺失时该用例 `pytest.skip`，**跳过不等于通过**。

- 夹具来源：联调期保留的旧发布插件（三个导出），SHA256
  `F6732732B68C6F51728AFCB49EC3E7CB264BF7405F26785EE6B50B7BD36D9F7E`，232448 字节。
- 放置：`work/stage_dev_mpv.ps1` 会从 `work/abi4-mpv/vs-plugins/vdlssg_old.dll`
  拷到 `work\mpvdev\vs-plugins\`；没找到时打 warning 说明该用例会 skip。
- **不要进发布包**：`work/pack_dev.ps1` 不拷它，包内只有 `vdlssg.dll`。
  它与 `work/` 一样属本地夹具，不入库。
- 判定口径：本机 `12 passed, 1 skipped` 等于"旁路用例没跑"，要么补夹具重跑，
  要么在验收记录里明确标注未覆盖，不能当作通过。

本机复核（2026-11-28）：`work/stage_dev_mpv.ps1` 把夹具拷进 `work\mpvdev\vs-plugins\`
后，`.venv\Scripts\python.exe -m pytest test\suite\cases\test_76_playkit_abi4.py -k bypass -q`
→ `1 passed, 4 deselected`，旁路用例真实执行并通过（不再是 skip）。
全量 suite 本轮未重跑，12 passed / 1 skipped 那条记录仍是加夹具前的口径。

### 已知项：`libmpv-2.dll` 必须单独构建（已同步）

`ninja -C mpv-src/build-msys mpv.exe` **不会**重建 `libmpv-2.dll`；两者是独立目标，
只 build exe 会把旧 dll 留在发布包里（旧 dll 无 ABI4、且带 refqueue 二次释放崩溃，
2026-11-28 实测：`build-msys` 与包内那份都还是 11-25 23:12:02 的 16529920 B）。

构建方式（0 warning，exit 0）：

```powershell
ninja -C mpv-src/build-msys libmpv-2.dll
```

本次产物：16936448 B，mtime 2026-11-28 23:01:31，SHA256
`FDB753C2A04E512173B235632D725AA57474612B325813BB97027E2DC6F3DD40`，已同步到
`work/abi4-mpv/libmpv-2.dll`。与 `mpv.exe`（`16068578…B32240`，22:53:47）同为同一
次工作树构建，但 exe 是 22:53 链接、dll 是 23:01 链接，mtime 不同属正常。

内容核验：dll 内可检索到 `playkit: dll `、`no proxy directory found`、
`bridge ABI %d engine=%d` 与 `pk_find` 符号字符串。

加载核验（ctypes，`mpv_client_api_version()=131079`，`mpv_initialize`=0）：
`vf add nosuchfilter123` → -12，`vf add playkit=help` → -12（无 help 参数），
`vf add playkit=dll=nosuch.dll` → **0 success** —— 证明 dll 内已注册 playkit 滤镜且
能解析其选项。
