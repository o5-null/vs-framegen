# vpy 显式控制 GPU 上传/回读（MEMC_VFG_NV / MEMC_DLSSG_NV）

日期：2026-12-10 · 范围：`vk-interop/dev/mpv-playkit-resident/portable_config/vs/`

## 背景

此前 GPU 驻留由 `k7f.FRAMEGEN_VPY(..., resident=N)` 内部经 `VPY_GPU_CHAIN` 插入
`core.std.GPU` + `Upload` / `GPUDownload`。用户要求：**上传/回读节点由终端 vpy 显式写**，
k7sfunc 不再替脚本决定链头链尾；脚本正文保持可读，不要塞一堆能力探测。

## 改法

两个模板（`MEMC_VFG_NV.vpy`、`MEMC_DLSSG_NV.vpy`）的正文只剩三条语句：

```python
core = vs.core          # mpv 的 VS 上下文不注入 core

clip = core.std.GPUUpload(video_in) if Resident else video_in

out = k7f.FRAMEGEN_VPY(clip, __file__, engine=…, resident=Resident, stack=bool(Resident), …)

out = core.std.GPUDownload(out) if Resident == 1 else out
out.set_output()
```

- `stack=True` 是 `FRAMEGEN_VPY` 已有参数（`k7sfunc/src/k7sfunc/mod_vpy.py:1181-1182`）：
  表示头尾已由脚本处理，模块只往里传 `resident=2`，**不再**调 `chain.head/tail`
  （`mod_vpy.py:1258-1260`、`1393-1395` 都在 `not stack` 分支内）。
- `resident=Resident` 让 sidecar / 日志反映真实驻留状态，并让模块走
  `args["resident"] = 2`（`mod_vpy.py:1333-1338`）与旧 DLL 的降级逻辑（`1370-1376`）。
- 不再做 `hasattr` 能力探测：resident 包是 R82，缺函数时 `getattr` 直接抛
  `AttributeError`（比静默退回 CPU 好排查）。`resident` 只认脚本字面量，
  不要再从 `user-data` / `VVFG_RESIDENT` 覆盖，否则插件状态会和真实链错位。
- k7sfunc 源码没有为这次改动动一行（`k7sfunc/` 是独立上游仓库）。

## 踩坑

| 现象 | 根因 |
|---|---|
| `NameError: name 'core' is not defined` | mpv 的 VS 上下文不注入 `core`，要写 `vs.core`（脚本里 `core = vs.core`） |
| `hasattr(core.std,"GPUUpLoad")` 为 False、`output node residency = 0`，无任何报错 | 函数名是 `GPU` + `Upload`（小写 l），不是 `GPUUpLoad`；拼错时 `hasattr` 静默为假 → 退回 CPU 路径 |
| `OSError: [Errno 22] Invalid argument` 在建节点时抛出 | `mpv.exe`（GUI 子系统）里 `sys.stdout.flush()` 失败——k7sfunc 的 `_warn()` 直写 `print`，`Resident=2` 的首条 warning 就会炸。已修（见下） |

## k7sfunc 附带修复（本地 patch，未提交）

`mod_vpy._warn()` 改为经 `_console_stream()` 写并吞掉 `OSError`：

```python
stream = _console_stream()
if stream is None :
	return
try :
	print(f"[vpy] {message}", file = stream, flush = True)
except OSError :
	pass
```

已同步：`k7sfunc/src/k7sfunc/mod_vpy.py`（源）与
`dev/mpv-playkit-resident/Lib/site-packages/k7sfunc/mod_vpy.py`（部署副本）。
未修前，`mpv.exe` 下任何 k7 warning 都会把整个 VS 脚本打断。

## 验证（resident playkit，`--vo=gpu-next --gpu-api=vulkan`）

| 用例 | 结果 |
|---|---|
| `MEMC_VFG_NV.vpy`（Resident=2，1080p） | `output node residency = 1`、`GPU path enabled: 1920x816 8-bit`、`out=1920x816 @ 60 fps · ×2` |
| `MEMC_DLSSG_NV.vpy`（Resident=2，720p） | `output node residency = 1`、`GPU path enabled: 1280x544 8-bit` |
| `Resident=1`（临时副本） | `output node residency = 0`，VO 收到 `yuv420p` CPU 帧，链尾回读生效 |

日志：`vk-interop/results/resident-slim-vfg.log`、`resident-slim-dlssg.log`、
`resident-explicit-vfg3.log`、`resident-explicit-vfg4.log`、`_dbg_res1.log`。

## 注意（mpv 进程不退出）

`--frames=N` 到数后 mpv 会退出，但带上 `--focus-on=never --geometry=4000:3000` 的 Vulkan VO
在本机偶尔卡在 teardown 不退出（日志停在 libplacebo slab 释放）。验证脚本用
`Start-Process` + 定时 `Stop-Process`，不要守着进程等 `EXIT`。
