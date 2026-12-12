# playkit 稳定版修复清单（2026-12-12）

主线 = `mpv-playkit`（构建链）+ `k7sfunc`（预设层）+ `vs-dlssg`（引擎/插件）+ `vk-interop`（mpv 互操作分支与本地测试包）。

用户诉求（原文见会话 2026-12-12）：
1. `target-colorspace-hint = auto` 下 HDR 播放异常（已开 HDR 待复测）。
2. DLSS 超分暂不可用 → 禁用。**待确认范围：只藏右键「DLSS 超分」菜单段，还是连 dlss45 的 SR 内核也不加载。**
3. 切镜 + 节奏（GPU_SCENE / GPU_CADENCE）功能同步到 VFG（vvfg）。
4. DLSS 报 NGX 冲突（issue #10）要修。
5. VFG 播放约 5 分钟崩溃 —— `ucrtbase!abort` ← `libvapoursynth!getVapourSynthAPI` ← `vvfg!VapourSynthPluginInit`；
   dmp 里 `Subcode 0x7 FAST_FAIL_FATAL_APP_EXIT`。
6. 出新的 playkit-pre 稳定版（互操作版发布前）。
7. 用户反馈：VS / 原生插帧显示「已启用」但画面没变化。

## 进度（2026-12-12 14:06）

- [x] 崩溃根因：`vsgpu_cu.cpp` Imports 跨帧缓存 + 不完整键归还 → devPtr 失效后二次 cuMemFree。
      改「借用」模型（get 计数、finishImports 每出口归还、禁止调用方二次 CloseHandle）。
      复验：45 s + 起 seek，0 DOUBLE FREE / ILLEGAL_HOST / Disabling。
- [x] VFG 切镜/节奏：本地包 `MEMC_VFG_NV.vpy` 已与 k7sfunc 官方模板对齐（仅 Resident 不同）。
- [x] 超分禁用：`k7f_multi.lua` `sr_enabled=false`（sr 消息拒绝、不注入 sr（_order）），菜单三项标「稳定版不可用」。
- [x] dlss 误报 different GPUs：`dlssg_gpu.cpp` 补 `profiles.h` + 显式 cast。
- [x] 构建：build.bat 补 VS_R82_INC_ARG；toUtf8 char8_t；vvfg/vdlssg 重编并部署到本地包。
- [x] 发布文档：`docs/playkit-pre-2026.12.12.md`。
- [ ] NGX 冲突（upstream #10）：清空滤镜时显式销毁引擎，未做。
- [ ] colorspace-hint=auto：本机固定 no，HDR 冒烟未通（VSScript R4.4 不匹配时 vf 完全不初始化，需先修 VSScript）。
- [ ] VSScript R4.4 vs mpv 请求版本：`libvapoursynth/vsscript.dll` 21:35 版本把 vsscript VERSION 提到 4.4，mpv 用 VSScript4 头请求 4.3 → `The requested VSScript API version is not provided`；需重编 vsscript 或换回 R82 的 vsscript.dll。
- [ ] 插帧「显示已启用但画面没变」：已证实链路会改变画面（哈希逐帧不同）；UI 仍会在 init 失败（如不同 GPU、iptv）时只写日志。
- [ ] 真正打 tag/出包：`mpv-playkit-build.bat dev vsdlssg --no-archive` 未跑（用户未要求 ci）。
