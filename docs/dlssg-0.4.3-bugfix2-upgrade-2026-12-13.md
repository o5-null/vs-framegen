# 0.4.3-bugfix2 升级踩坑记 — 2026-12-13

## 结论

- `vs-fg\bin\dlss45` 已从 `dlssg_for_sm86` 0.4.2 换到 **0.4.3-bugfix2**（10 个文件，SHA-256 全部对上发布包）。
- `vs-fg\bin\xessfg` 已刻意**删除**：XeSS 走 `Engine=XeSS` 的 INI 键，该键由代理在进程内处理，
  0.4.3 的代理本身就是那份 XeSS-FG（`dlssg_sm86\xefg\xefg_kernels.dll`），所以只需一份包。
  `vxessfg.dll` 仍可用 `proxy_dir=...\bin\dlss45`（这份 INI 写 `Engine=DLSS`），
  要跑 XeSS 引擎则配一份 `Engine=XeSS` 的 INI 目录。
- 代码侧只需确认 `applyPreset()` 兼容 0.4.3 的 INI 键位；实测兼容，只补了一行注释
  （`vs-fg/src/ngx_engine.cpp` 的 preset 常量上方）。

## 升级前后的关键事实

| 项 | 0.4.2 | 0.4.3-bugfix2 |
|---|---|---|
| `version.dll` | 815,240 B, sha `8363e972…` | 881,952 B, sha `898190fe…`（内嵌版本串 `0.4.3-bugfix2`） |
| `[DLSSG] Preset` 键位 | 存在（A/B/C） | 存在，位置不变（`applyPreset()` 按行定位，兼容） |
| `[DLSSG] Mode` / `[XeSSFG] Mode` | 无 | **新增**（Quality/Performance）。`applyPreset` 只改 `Preset` 的值字节，不会把 `Mode=Performance` 冲掉 |
| `xefg\xefg_kernels.dll` | 17.3 MB | 23.2 MB（升内核） |
| `kernel_pack` | `fg-kernels 310.9.16` | 以后端日志为准（`kernel_pack` 事件） |

## 实测记录

- 测试宿主：`E:\code\dlssg-vfi\.venv82\Scripts\python.exe`（VapourSynth R82 / API 4.3），
  源用 `core.std.BlankClip(RGBS)`（本机没有 ffms2/bs）。
- `vdlssg` 640×360 `multi=6`：`preset a` 正常写入（证明 `applyPreset` 兼容新 INI），
  `NGX initialised`、`feature created`，36 帧全部输出，无功能错误。
- **进程退出时崩一次**：`sm86_backend.dll+0x30382`，栈 `#5..#15` 全在 `nvngx_dlssg.dll` 里（NGX Shutdown 1 路径）；
  同样的崩法在 0.4.2 就有，偏移是 `+0x2B042`，且在 `vs-dlssg\bin` 时代（12-09）就记录过多次。
  所以这是上游退出路径的既有问题，不是 0.4.3 引入的，也不是本插件造成的。
- 因为代理日志 `Level` 默认 1 只记错误，看不到 `configuration`/`install`/`xefg_*`；
  **调试时临时把 `[Logging] Level` 改成 2**，验完已经还原成 1。
- `vxessfg` 640×360 `multi=4`：`feature created`、正常出帧、退出无崩溃记录。

## 多卡问题（用户关心的重点）

0.4.3-bugfix 修的是"双同架构 NVIDIA 卡上部分适配器 `GetFeatureRequirements` 未桥接导致
`0xBAD00002`"，以及代理/后端统一挂 `kernelbase!LoadLibrary*`。
发布说明里**没有**说"代理会给所有卡都准备 sm_86 CUDA 桩"——"只补一张卡"的机制大概率没变。

所以 `docs/vdlssg-adapter.md` 里那套"跟随代理 `selected_luid`"的 `gpu=` 缺省策略**必须保留**；
升级后日志仍是：

```
[vdlssg] adapter 0 follows the proxy (last install record): LUID 0x158b0, NVIDIA GeForce RTX 3080
```

## 后续可做

1. 双卡机器上把显示接到另一张卡，重跑 `vdlssg` 640×360 multi=6，确认是否仍需 `gpu=` 或代理是否已能跟随；
2. 若确认代理仍只补一张卡，`claimSlot()` 里硬编码的 `fg::Engine::Dlss`（`vs-fg/src/ngx_lease.cpp:111`）
   可以改成传 `engine`，让互斥量名字与真实引擎一致；
3. 退出崩溃是上游问题，若要消除，只能在本插件 release 路径里跳过 NGX `Shutdown1`（现有设计已用进程级租约），
   与本仓库无关。
