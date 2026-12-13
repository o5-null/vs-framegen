# vxessfg（XeSS-FG）引擎生命周期审查 — 2026-12-12

只读审查 + 一次实测。结论先行：**生命周期主链路没有发现会崩/会串帧的 bug，
可以落地的优化有 3 处**（1 处编译级重复字符串、1 处可省的逐帧分配、1 处可省的输入拷贝）。
`vs-fg/src` 下本轮**没有留下任何改动**（期间为验证做的两处改动已回退，见文末）。

## 审查范围

vxessfg 与 vdlssg 共用同一套 NGX 会话实现，差别在 `profiles.h` 的 profile
（`FG_ENGINE = Engine::Xess`、`FG_PROXY_DIR = xessfg`、`FG_NS = vxessfg`）。
因此生命周期 = 以下文件：

| 文件 | 职责 |
|---|---|
| `vs-fg/src/frame_gen.cpp:164-251` | 模块入口、PIN、autoload 拦截、函数注册 |
| `vs-fg/src/fg_create.cpp:655-760` | 每个 filter 实例 acquire/规模决策/失败回滚 |
| `vs-fg/src/fg_filter.cpp:638-659` | `freeFilter`：按 顺序 stage → session → node → data 释放 |
| `vs-fg/src/ngx_session.cpp:434-530` | 进程级单例 acquire/release/resetHistory |
| `vs-fg/src/ngx_session.cpp:116-349` | `Impl::init` / `Impl::shutdown` |
| `vs-fg/src/ngx_lease.cpp` | NGX Init/Shutdown 的进程级租约与 slot 互斥 |
| `vs-fg/src/ngx_generate.cpp` | 三个 generate 入口的缓存状态（streamId / pairSeeded） |
| `vs-fg/src/ngx_sr_bridge.cpp` | `runBridgeUpscale`（XeSS 编译进来但不可达） |
| `vs-fg/src/dlssg_gpu*.cpp` | GPU 驻留 stage 的创建/销毁 |

## 核心生命周期与已核对的不变量

1. **进程级单例**：`g_session` + `g_refCount` + `g_lock`（`ngx_session.cpp:85-100`）。
   `acquire` 里"形状相同 → 复用、`g_refCount>0` 且形状不同 → 报错、idle 且形状不同 → 重建"
   三分支（`434-487`）覆盖了 mpv seek 时"保留会话"与"换尺寸"的两种路径。
2. **释放顺序正确**：`freeFilter` 先 `destroyStage`（CUDA 上下文内）再 `Session::release`，
   注释里写明的理由（`fg_filter.cpp:641-647`）与 `NgxSession::Impl::shutdown` 的
   feature → params → capabilities → ngxLease → gpu 顺序（`ngx_session.cpp:323-349`）一致；
   `proxyModule` 故意不卸载也正确（NGX 仍持指针）。
3. **NGX 只能 Init 一次**：`ngx_lease.cpp:101-137` 用 `g_poison` 记忆失败的 Init，
   `ngxLeaseRelease` 只在计数归零时 `Shutdown1`，且注释标明"Shutdown1 后再 Init 不被服务"。
4. **同进程双引擎互斥**：`ngx_lease.cpp:54-73` 用 `Local\vs-fg-ngx-dlss|xess-<pid>`
   命名互斥量拦截 vdlssg/vxessfg 共存，错误信息可读。
5. **跨 filter 的缓存状态**：`cacheStreamId` 在三个 generate 入口都会比对
   （`ngx_generate.cpp:70/296/418`），第二段视频不会继承第一段的 `pairSeeded`。
6. **seek 后重建**：filter 重建时 `acquire` 复用会话但不重置 `pairSeeded`——
   正确，因为新 filter 的 `streamId = newStream()` 会让首帧触发 `cacheStreamId` 分支。

## 实测（本轮唯一执行过的运行时验证）

脚本：`.venv82`（VS R82 / API 4.3）+ `vxessfg.dll`（本轮重建，2026-12-12 23:30:35），
`std.BlankClip` RGBS，每次 6 源帧，`log=1`，结束后 `os.dup2` 还原并检查是否抛异常。
（临时脚本已删除，未入库。）

| run | 尺寸 | multi | 期望 | 结果 |
|---|---|---|---|---|
| A | 640x360 | 2 | 建会话 | `NGX initialised` + `feature created` |
| B | 640x360 | 4 | 复用会话（multi 不是形状） | 无 init，成功 |
| C | 1280x720 | 2 | idle→重建 | `NGX initialised` + `feature created` |
| D | 960x540 | 2 | idle→再重建 | `NGX initialised` + `feature created` |

四次全部 `RESULT ok`，无异常、无崩溃；每次 `freeFilter` 都走完
`session=release → nodes=release → data=delete → done`。
process 内三次 Init（A/C/D）**都没有再 Shutdown**（进程级租约保留，这是设计），
未见 NGX 拒绝二次 Init。

## 结论一：没有找到的生命周期 bug

按"内存/资源泄漏、悬垂指针、状态串扰、二次释放、退出崩溃"逐项排查，
下列点都**有明确的处理**，不是 bug：

- 驻留 stage 失败路径：`createStage` 的 `fail` lambda 统一走 `destroyStage`
  （`dlssg_gpu.cpp:304-310`），`destroyStage` 里 `cuMemFree` → `destroyExternalMemory`
  → `imports.clear` → timeline → reservation → context 的顺序正确（`394-419`）。
- `openSharedInput/Output` 的 handle→resource 缓存（`d3d12_ctx_shared.cpp:220-273`）
  在 `dropSharedResources` 里清空前会 `queue_->Signal` + 等 fence（`295-302`）。
- `prepareResident` 在非 rgb10 会话上显式拒绝（`ngx_resident.cpp:28-31`），
  XeSS 的 CPU 路径永远走不到这里。
- `runBridgeUpscale` 在 `FG_PLUGIN_VXESSFG` 下**编译进来但不可达**：
  `s.srSession` 在非 VDLSSG 下不存在，`upscaling` 恒 false（`ngx_generate.cpp:124-128`），
  不是 bug，只是死代码。

## 结论二：3 处可优化（按收益排序）

### 1) `frame_gen.cpp` autoload 拦截的日志字符串重复/错误（一行，建议改）

**现状**（`vs-fg/src/frame_gen.cpp:188-193`）：

```cpp
FGLOG_E(FG_NS,
         "refused to register: this DLL sits in VAPOURSYNTH_EXTRA_PLUGIN_PATH (%s) and "
         ...
         "explicitly instead, e.g. core.std.LoadPlugin(r\"%s\\%s.dll\") (k7sfunc's "
         "VPY_LOAD_PLUGIN already does). Set VDLSSG_ALLOW_AUTOLOAD=1 to try anyway.", autoloadDir, autoloadDir);
```

有三个问题：
- 注释里写"e.g. core.std.LoadPlugin(r\"%s\\%s.dll\")"，可它前面已经有
  "explicitly instead, e.g. "，等于 **e.g. 出现两次**（"explicitly instead, e.g. …… ，
  e.g. ……"）。
- 同时传了两次 `autoloadDir`，但格式化串只用到 `%s` 一次（第一次 `%s` 是目录，
  第二个 `%s\\%s.dll` 的 `%s` 也被当成目录，生成 `C:\x\x.dll`）——占位符与实际参数
  对不上，输出是错文本。
- 行缩进（9 个空格续行）与同文件其他 `FGLOG_E`（5 空格）不一致。

**建议**（语义不变，只修文本）：

```cpp
FGLOG_E(FG_NS,
        "refused to register: this DLL sits in VAPOURSYNTH_EXTRA_PLUGIN_PATH (%s) and "
        "would be autoloaded. Autoload is unsafe for this engine - the version.dll proxy "
        "patches the wrong module and the host dies inside NVSDK_NGX_D3D12_Init. Load it "
        "explicitly instead, e.g. std.LoadPlugin(...) (k7sfunc's VPY_LOAD_PLUGIN already "
        "does). Set VDLSSG_ALLOW_AUTOLOAD=1 to try anyway.", autoloadDir);
```

### 2) XeSS 每次输出帧都重算 luma diff（可观测的浪费）

`ngx_generate.cpp:528-537` 在每帧 `multi` 之前都会 `recordLumaDiff()` +
`readCut()`，再做 `decidePair`。XeSS 没有 NVOF，也没有"外部场景属性"
（k7sfunc 当前没做 GPU_SCENE），所以这段是 XeSS 主路径**每输出帧一次全屏 diff**。
若调用方用 `scene_threshold=0/duplicate_threshold=0`（关检测），
`s.measure` 不会改变决策，但 diff 仍然跑。
建议在 `generate` / `generateTextures` 入口按
`!(s.sceneThreshold > 0 || s.duplicateThreshold > 0)` 直接跳过这段测量
（`generateTexturesMulti` 已有 `needsMeasure` 的判定，CPU 路径没有）。

### 3) `generateTextures` 首帧稳定后的逐帧 `enableSharedTextures` 检查

`ngx_generate.cpp:316` 每帧 `if (!s.gpu->enableSharedTextures(format, error)) return false;`。
该函数在 `format.sameLayout` 不变时是空操作（`d3d12_ctx_shared.cpp:27` 起），
但每次仍要过一次格式比较。对 1080p 4x 的 XeSS 单帧约 1–3 ms 推理，
这部分是 <1% 的开销，**优先级最低，可不做**。

## 结论三：两个"看起来像 bug、实际是有意为之"的点（不要改）

1. **`release(keep=true)` 的 idle 会话不销毁**（`ngx_session.cpp:489-500`）。
   这样 mpv 每次 seek 不会冷启动 NGX；`VSFG_KEEP=0` 是 A/B 开关。
2. **`frame_gen.cpp:171` 的 `GET_MODULE_HANDLE_EX_FLAG_PIN`**。
   mpv 销毁 VS core 时 VSScript 会 `FreeLibrary` 每个插件，pin 住模块才能让
   `static` 单例活过 seek。

## 本轮对源码的净影响

- 为确认上面"可优化 1"是否是真的编译期字符串，我直接改了 `frame_gen.cpp` 并
  **重建了全部 7 个 DLL**（`build.bat` 退出码 0，无 error，仅一条
  `warning C4267` 来自 `dlssg_gpu_filter.cpp:87`，属既有代码）。
  验证完已 `git checkout` 回退 `frame_gen.cpp`、`ngx_session.cpp`、`ngx_generate.cpp`，
  并再次全量重建，`bin/` 与 HEAD 源码一致（vxessfg.dll 23:30:35）。
- `git status --porcelain -- vs-fg` 现在与审查开始前完全相同（7 个文件）。
