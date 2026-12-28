# vs-fg FlyHigh：卡在初始化与崩溃检查（2026-12-28）

状态：崩溃根因已定位并修复（`vflyhigh.dll` 已重编并同步到 `dev\mpv\vs-plugins\`）；
“卡在初始化”确认为 mpv `--hr-seek=default` 行为，非引擎初始化问题，无需改引擎。

## 1. 现象一：“卡在初始化”

结论：FlyHigh 引擎初始化本身正常（4K 冷启动约 1.0–3.5 s，热缓存更快），
长时间看不到画面是 mpv 精确 seek（hr-seek）把目标时间前的全部帧都送进 VF 滤镜链造成的。

- 复现场景：4K 30fps 片源 `--start=299.28`（默认 `--hr-seek=default`），
  最近关键帧在 291.667 s，引擎需从关键帧起生成约 7.6 s × 30 × 2 ≈ 458 个输出帧，
  mpv `video.c` 在 `STATUS_SYNCING` 且 `hrseek_active` 时把 `pts < hrseek_pts-0.005` 的帧存入
  `saved_frame` 并静默丢弃，直到目标帧才创建 VO（显示首帧）。
- 证据（同一 4K 片源，`--no-audio --vo=null --untimed --frames=6`）：
  - 无滤镜 + `--start=299.28`：首帧 1.14 s，结束 1.27 s；
  - FlyHigh 最小脚本 + `--start=299.28`：首帧 18.9 s（期间引擎已输出 ~140 帧）；
  - FlyHigh 最小脚本 + `--start=299.28 --hr-seek=no`：首帧 1.95 s（从关键帧 291.667 开始）；
  - FlyHigh 最小脚本 + `--start=0`：首帧 2.05 s；
  - VFG 4K 首帧 9.7 s、ANR 4K >26 s：同样只与各引擎单帧耗时成正比，非 FlyHigh 独有。
- 规避：播放器/用户侧使用 `--hr-seek=no`（落关键帧，不精确）或避免大跨度精确 seek；
  属于 mpv 行为，未在引擎/插件侧改动。

## 2. 现象二：崩溃（0xc000041d / 0xc0000005 @ flyhigh.dll+0x380b60）

根因：`FlyHighSession::Impl::shutdown()` 在 `fh_engine_destroy()` 之后立即
`FreeLibrary(flyhigh.dll)`；而 flyhigh 使用的 wgpu-hal GL/WGL 后端有一个隐藏窗口和
名为 `wgpu-hal WGL Instance Thread` 的后台线程，该线程在 `fh_engine_destroy()` 返回后才被
drop 信号唤醒，在 flyhigh.dll 内执行 `DestroyWindow → wnd_proc → DefWindowProcA`
（`flyhigh.dll+0x380b60` 即 wnd_proc 对 `DefWindowProcA` 的 IAT thunk）。主线程先卸载模块
使该回调地址不可执行，产生执行违例（DEP 0xc0000005，随后回调异常 0xc000041d）。

触发路径：`acquire()` 遇到会话 shape/proxyDir/adapter 变化且 `g_refs==0` 时
`delete g_session`（会话重建，例如换了不同分辨率的片源）；或 `VSFG_KEEP=0` 时 `release()`
销毁会话。修复前在 640x360 → 320x180 的 `vspipe` 会话重建测试中稳定复现，调试器抓到：

```
EXCEPTION code=0xc0000005 (执行违例 info[0]=0x8) addr=flyhigh.dll+0x380b60
rcx=0x2611ca(HWND) rdx=0x82(WM_NCDESTROY)
栈顶 USER32+0x152e6 ← nvoglv64+0xa30472 ← USER32+0x195fa ← USER32+0x19b3d
随后 0xc000041d，进程退出（与 CrashDumps\mpv.exe.45420.dmp / (1).13592.dmp 签名一致）
引擎销毁后加 1 s 等待再 FreeLibrary，退出码即恢复正常 → 竞态坐实。
```

对照：`vs-fg\src\engines\anr\anr_vk_session.cpp:1036-1040` 已有同类先例
（ANR Vulkan 包故意不 `FreeLibrary`，注释说明避免在野线程仍访问模块时卸载）。

## 3. 修复

文件：`vs-fg\src\engines\flyhigh\flyhigh_session.cpp`（`Impl::shutdown()`）
- 销毁 `engine` 后不再调用 `api.unload()` / `FreeLibrary`，模块保留到进程退出由系统回收；
- `Api::load()` 的入口点缺失失败路径仍在引擎/WGL 线程创建前卸载（安全）；
- 注释说明原因与崩溃签名。

构建：`vs-fg\src\build.bat vflyhigh` → `vs-fg\bin\vflyhigh.dll`（195,584 B）；
已同步到 `dev\mpv\vs-plugins\vflyhigh.dll`（md5 `bbe0d1e972cc7d77d033b07860ee23fb`）。
备份旧 DLL：`.scratch\flyhigh-repro\vflyhigh_old.dll`。

## 4. 验证

| 场景 | 旧 DLL | 新 DLL |
| --- | --- | --- |
| `VSFG_KEEP=0` vspipe（640x360，4 源帧 multi=2） | 3/3 异常退出（-1；调试器确认与用户转储同签名） | 3/3 rc=0 |
| 会话重建：640x360 → 320x180（默认 keep） | 2/2 异常退出（-1） | 2/2 rc=0，两个 session 正常创建 |
| `dev/mpv` k7 `MEMC_FLYHIGH.vpy` + `测试数据\test.mp4`（1080p，`--frames=12`，`VSFG_KEEP=0`） | rc=0（该 CLI 路径旧 DLL 未触发） | rc=0（3.1 s） |

测试脚本保留在 `.scratch\flyhigh-repro\`（`release_real.vpy`、`mismatch_old/new.vpy`、
`runkeep.py`、`runmis.py`、`dbg_child.py` 等）。
