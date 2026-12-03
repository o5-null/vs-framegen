# ANR 预设接入 & 原生滤镜改倍率不重建（2026-12-03）

两条需求的实现与验证记录。改动分三个提交；`k7sfunc` 已于 2026-12-03 推送，
`mpv-playkit` 与 wiki 的提交仍未 push：

| 仓库 | 提交 | 内容 |
| --- | --- | --- |
| `k7sfunc` | `eb249c7` | ANR 引擎接入（mod_framegen / mod_vpy / mod_memc / MEMC_ANR.vpy / k7f_vpypar / k7f_multi）+ 原生滤镜 `tostring` 修复 + 文档 |
| `mpv-playkit` | `7816c17` / `9e38e12` | 预设 `anr`（key `[`）、VFG 标注 2-8×、原生倍数菜单扩到 8× |
| `k7sfunc-wiki` | `65c0fc9` | 五引擎口径、ANR 部署与许可 |

## 1. 原生滤镜 VFG 改倍率后不重载

### 根因

`k7f_multi.lua` 改写当前 `vf` 链时，给 playkit 滤镜的参数写的是 Lua **number**：

```lua
params.multi = value   -- number
params.log = log       -- number
```

mpv 的 `set_obj_settings_list`（`src/options/m_option.c`，`set_obj_settings_list` 内
`if (src_params->values[x].format != MPV_FORMAT_STRING) goto error;`）只接受
`MPV_FORMAT_STRING`。数值参数让整次 `mp.set_property_native('vf', chain)` 非法，
滤镜链没有被替换，于是「菜单显示改了倍数、画面/滤镜还是旧的」。
vapoursynth 分支写的是 `user-data` 字符串，所以 VS 预设换倍率一直正常。

### 修复

`k7f_multi.lua` 的 playkit 分支改为 `tostring(value)` / `tostring(log)`，并在注释里
写明原因。同时新增 `chain_cap()`：`set N` 时按当前链上所有滤镜的最小上限钳制
（vpy 走 `vpy_cap`，playkit 走 `PLAYKIT_CAP=8`），避免链上留 8、vpy 实际 6 的不一致。

### 验证

临时脚本 `k7vfg_probe.lua`：挂 native VFG（multi=2）→ 5s 后发 `set 4` → 再读 `vf`。
日志：

```text
[5.424] script-message-to k7f_multi set 4
[6.312] Set property: vf=[{"params":{"multi":"4", ...},"name":"playkit"}] -> 1
[playkit] open desc … max_multi=4
[8.865] bridge ABI 5 engine=3 max_multi=4 outstanding=2
2 slots x (3 out)
```

即滤镜重建、按 4× 重新开桥。（`multi` 已是字符串 `"4"`。）

## 2. ANR 预设

### 接线

- `mod_framegen.py`：`FRAMEGEN_ENGINES["vanr"] = {name: "ANR", multi: 2..6}`，
  新增 `ANR(input, multi, scene_threshold=0.12, camera, fps_in, gpu, proxy_dir, log)`；
- `mod_vpy.py`：`FRAMEGEN_VPY` 增加 `proxy_dir` 通道（插件参数名即 `proxy_dir`）；
- `mpv/portable_config/vs/MEMC_ANR.vpy`：用户选项 + 一次 `k7f.FRAMEGEN_VPY(... engine="vanr")`；
- `k7f_vpypar.lua`：引擎表/全局参数/前端选择加 ANR，全局倍数候选扩到 2..8；
- `k7f_multi.lua`：`CAPS['MEMC_ANR.vpy']=6`；
- `mpv-playkit`：预设 `anr`（key `[`），启用进 vsdlssg / vs-aji / dev 档；
- 文档：`doc/Windows.md`、`FORK.md`、wiki 3/4/5/Home。

### 验证

插件冒烟（vspipe，`core.vanr.FrameGen(multi=2, proxy_dir=…\anr, log=1)`）：
48 帧 / 0.63s，`[vanr] provider …\anr\nvngx_dlssg.dll`，`MultiFrameCountMax = 5`。

mpv 实播（`--vf=scale=640:360,vapoursynth=~~/vs/MEMC_ANR_LOG.vpy --hwdec=no`，
Sintel 14s）：`[vanr] frame` 313 行、约 720 输出帧，`avg 8.79ms / p50 2.88 / p90 24.04`。
此前的「挂载后立即销毁、进程不退出」是 `--ao=null`/`--frames` 引起的播放时钟竞速假象，
换真实音频输出即正常；mpv 退出时 VS 滤镜 uninit 卡顿是既有问题（DLSSG 同样）。

倍数钳制：ANR 上 `script-message-to k7f_multi set 8` → 状态与链均为 `multi=6`。

## 3. 遗留与后续

1. **发行缺件**：vs-framegen 0.2.2 的 zip 只有四个 DLL + 四棵引擎，**没有 `vanr.dll`、
   没有 `vs-plugins/anr`**。因此正式包要真正能跑 ANR，需要一次 0.3.0 发行
   （`build.bat` 已能编 vanr/vanrvk），再更新 mpv-playkit 的
   `sources.lock.json` 与 `engine-framegen`/`vs-framegen-dlls` 的 provides。
   当时未 push，发行留给发布者。
   **已解决（2026-12-03）**：`mpv-playkit` 已把 `sources.lock.json` 三处升到 0.3.0，
   两个档位包加入 `vs-plugins/anr` 与 `vanr.dll`/`vanrvk.dll`；k7sfunc pin 到
   `1.9.0+pre.14`，标准 `build pack` 与 `smoke` 通过。
2. **许可**：ANR 引擎包无 LICENSE/NOTICE。当时决定插件不打包、不镜像，只支持用户自备；
   发行时改为随 0.3.0 附件分发（见 `docs/install.md`），授权由发行者确认。
3. ANR 没有原生滤镜桥（`build.bat` 的 vanr 源列表不含 `bridge.cpp`），只能走 VS 预设。
4. `k7sync.py` 已登记 `Anr`（ns `vanr`，vpy `MEMC_ANR.vpy`）并移出 `SKIP_UPSTREAM`，
   再跑 `k7sync.py --root E:\code\dlssg-vfi` 报「干净」。
