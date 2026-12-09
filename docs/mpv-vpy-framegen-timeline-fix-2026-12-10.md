# mpv vpy 插帧：时间轴按源帧速推进（显示帧率没翻倍）的根因与修复

日期：2026-12-10
范围：`vk-interop/mpv-src`（interop 分支）、`vk-interop/dev/mpv-playkit-resident`

## 现象

居住式（`Resident = 2`）调用 `MEMC_VFG_NV.vpy`（multi=2）或 `MEMC_DLSSG_NV.vpy`（multi=3）插帧时，
播放速度正常，但 **显示帧率没有随插帧翻倍**：`estimated-vf-fps` 停在源帧率（例：30 fps 源用
DLSS-G ×3，仍报 30.2）。VFG / DLSS-G 都复现，说明问题在两个脚本共享的那一段（mpv 侧）。

## 根因链条

1. mpv 给 VS 输入节点声明的 `VSVideoInfo` 没有帧率：
   `mpv-src/video/filter/vf_vapoursynth.c:861-893` `VSVideoInfo vi_in = { .width = ..., .height = ...,
   .numFrames = INT_MAX / 16 }` —— `fpsNum/fpsDen` 保持 0（VFR 兼容设计）。
2. 因此 `k7sfunc/mod_vpy.py:1262-1263` 只能拿 `container_fps`，而插件侧的时间轴
   （`vs-dlssg/src/fg_create.cpp`、`fg_props.cpp:54-70 applyTimelineProps`）只在
   `vi->fpsNum > 0 && fpsDen > 0` 时才把 fps 乘 multi、才写 `_DurationNum/_DurationDen`
   与 `_AbsoluteTime`。
3. k7sfunc 最后有兜底：`mod_vpy.py:1394-1400` 发现输出节点没帧率就
   `core.std.AssumeFPS(out, fpsnum=round(fps*multi*1e6), fpsden=1e6)`。
   这使**输出节点确实声明了 30×3 = 90 fps**（`simplefilters.cpp:1797-1813` 还会逐帧写
   `_DurationNum = fpsDen` / `_DurationDen = fpsNum`），但 mpv 从来不读它：
   - `vf_vapoursynth.c` 的 GPU 分支（`vs_frame_done` 里 `if (p->gpu)`）一律
     `gimg->pkt_duration = p->last_in_dur`（= 上一个**输入**帧的时长，1/30），
     `gimg->nominal_fps = 1 / gdur`。
   - 属性也拿不到：`vs-plugin/vsxexport.c:777-780` 导出新帧时传 `propSrc = NULL`
     （注释写着要保留 `_DurationNum/_DurationDen`，代码却没传），属性表是空的。
4. 输出端的 `vf_vapoursynth_process` 再按 `out->pkt_duration` 累加 pts
   （`vf_vapoursynth.c:537-542`）：`p->out_pts += 0.0333`。于是**每 3 个插帧各占一个源帧
   的时间**，pts 时间轴按源帧速推进，内容速度只有 1/3；VO 按这个时长把它们全部摊开，
   实际显示帧率仍等于源帧率。`--frames=180` 的 A/B 实测：旧版 180 帧耗时约 6 s
   （30 帧/秒），新版约 2 s（90 帧/秒）。

结论：**与 audio-sync / `--video-sync` 无关**。mpv 的同步逻辑本身没问题，
问题在滤镜给输出帧盖的时长/pts 用的是输入帧的节奏。

## 修改

### 1. `mpv-src/video/filter/vf_vapoursynth.c`（时间轴）

- `struct priv` 增加 `out_dur`（一个输出帧的时长）、`out_multi`（每个输入帧产生几个输出帧），
  以及输入帧 pts 环 `in_pts/in_pts_frameno/in_pts_size`。
- `reinit_vs`：从 `getVideoInfo(p->out_node)` 取输出帧率 →
  `out_dur = fpsDen/fpsNum`，`out_multi = round(out_fps / container_fps)`；
  输出节点没帧率时用 `out.numFrames / in.numFrames` 兜底（插帧节点把 mpv 给的
  `INT_MAX/16` 乘上 multi）。打一行 `output timing: fps=... dur=... multi=...`。
- `vs_frame_done` GPU 分支：时长顺序改为 **脚本声明的输出帧率 → 帧属性 → 输入帧时长/multi → 1/25**。
  帧属性排在输出帧率之后，是因为 GPU 帧即便有属性也多半是从源帧继承来的（描述的是输入帧率）。
- 输出 pts 锚定到源帧：输出帧 `n` 属于输入帧 `g = n/multi` 的第 `slot = n%multi` 个插帧，
  `pts = in_pts[g] + slot*out_dur`；查不到记录时退回原来的逐帧累加。
  这样解码器丢源帧（见下）时时间轴跟着跳，不会越走越慢。
- `destroy_vs` 清空 pts 环并复位 `out_dur/out_multi`。

### 2. `vs-plugin/vsxexport.c`（属性传递）

导出帧原来传 `propSrc = NULL`，注释写着要保留 `_DurationNum/_DurationDen`/`_Matrix`，
代码却没传，导出帧属性表是空的。改为传 `f`（被导出这一帧本身，其属性里已有
`AssumeFPS` 写入的输出帧率），`vscore.cpp:301-340` 的构造会深拷贝属性并保持
`gpuResident = true`。mpv 侧目前优先用输出节点帧率，属性是第二手来源，
所以这条修复对当前行为是冗余但必要的：脚本不声明输出帧率时也能拿到正确时长。

### 3. `dev/mpv-playkit-resident/portable_config/mpv.conf`（来不及就丢）

```
 framedrop = decoder+vo
```

默认 `framedrop=vo` 只在 VO 丢已经算好的帧（插帧的算力白花，画面整体落后且追不回来）。
`decoder+vo` 让 mpv 在音画落后时按 `player/video.c:327-338 check_framedrop`
（`(last_av_difference - 0.010)/frame_time`，`last_av_difference = a_pos - video_pts`）
直接在解码器丢源帧：丢掉的源帧不再进插帧链，画面跳过而不是整体滞后。
有了上面的 pts 锚定，丢帧后时间轴仍然对准音频。

## 验证

构建：`ninja -C mpv-src/build-interop`（增量，只有 `vf_vapoursynth.c` 重编）。
> 注：`build-interop` / `build-main` 的 meson 配置记录的是旧路径
> `E:/code/dlssg-vfi/work/vk-interop/mpv-src`，仓库根下需要一个目录联接
> `work/vk-interop -> ../vk-interop` 才能增量构建（当前已建）。

> `build.ps1` 原来点不动，三处都修了：`Tee-Object -FilePath … -Variable` 跨参数集
> 直接报 "Parameter set cannot be resolved"；`$ErrorActionPreference = 'Stop'` 把
> clang 的 stderr 警告变成终止错误；产物同步按「仓库根」拼路径，`mpv-src/`、
> `vs-plugin/` 在 `vk-interop/` 下，于是全部「缺件，跳过」。现在
> `build.ps1 -Target mpv|vsxexport` 能一键编译 + 同步（`mpv → 包根`、
> `vsxexport → vs-plugins/ 与 Lib/site-packages/vapoursynth/plugins/`）。

单帧追踪（`VSI_TRACE_N=1`）：

```
[vapoursynth] output timing: fps=90000001/1000000 dur=0.011111 multi=3 (input fps 30.000)
[vapoursynth] out: pts=0.000000 dur=0.011111 gpu=1 multi=3 slot=0
[vapoursynth] out: pts=0.011111 dur=0.011111 gpu=1 multi=3 slot=1
[vapoursynth] out: pts=0.022222 dur=0.011111 gpu=1 multi=3 slot=2
[vapoursynth] out: pts=0.033000 dur=0.011111 gpu=1 multi=3 slot=0   ← 每组重新锚到源帧 pts
[vapoursynth] callback n=0 dur=1000000/90000001 gdur=0.011111 out_dur=0.011111 multi=3  ← 导出帧已带属性
```

A/B（`vp9_2160p.mkv` 30 fps 源，DLSS-G ×3，`--video-sync=audio --ao=null --frames=180`）：

| 版本 | `estimated-vf-fps` | 180 帧耗时 |
|------|--------------------|-----------|
| 旧（2026-12-09 22:11 构建） | 30.2 | ≈ 6 s（每帧占 1/30 s） |
| 新 | 90.000 | ≈ 2 s |

VFG ×2 同样：`dur=0.016667 multi=2`，pts 每帧 +1/60，slot 0/1 交替。

**回归归属**（同一份旧二进制 2026-12-09 22:11，只改 vpy 的 `Resident`）：

| 路径 | 输出驻留 | 旧版表现 |
|------|----------|----------|
| `Resident = 1`（链尾 GPUDownload，CPU 边界） | `residency = 0`，`gpu=0` | `dur=0.016667`（= 1/60，读 `AssumeFPS` 写的 `_Duration*`）**正确** |
| `Resident = 2`（GPU 驻留 + vsxexport） | `residency = 1`，`gpu=1` | `dur=0.033333`（输入帧时长）**错误** |

即：上游/CPU 分支一直是对的，问题只出在本分支新增的 GPU 驻留输出路径
（`vf_vapoursynth.c` 的 `p->gpu` 分支 + `vsxexport.c` 当时传的 `propSrc = NULL`，后者已修）。

## 已知限制

- 输出帧率靠 k7sfunc 的 `AssumeFPS` 兜底才存在；若某个 vpy 既不声明输出帧率、
  也不改变 `numFrames`，时长会退回输入帧时长（即旧行为）。
- `vsxexport` 的 `propSrc` 复制会顺带继承 `_MP_IMAGE`（指向 mpv 的 mp_image 的裸指针）。
  GPU 分支不读它，CPU 分支才是它的使用者，目前无影响；将来若在 GPU 分支读属性要注意这点。

## 附加修复：`frame order: requested 123, got 122`

现象（`--msg-level=vapoursynth=v` 可见）：

```
[vapoursynth] frame order: requested 123, got 122 (seq 123)
[vapoursynth] frame order: requested 122, got 123 (seq 124)
```

根因：`vsxexport` 的环形队列是**完成顺序**的 FIFO（`vsx_ring.h`，`vsx_ring_pop` 永远取队首），
而 VS 在 `fmParallel` 下评估帧是并行的，两帧的「push → 回调」交错后，回调顺序可能与
请求号顺序相反。`vfgpu_frame(n)` 拿到的是队首记录（可能是 n±1 帧），原代码只打一行
告警继续用——于是**第 k 帧的显存图像被贴到第 k±1 帧的时间槽上**（相邻两帧互换，
pts 还对不上）。

修复（`vf_vapoursynth_gpu.c`）：按帧号重排，而不是按队列顺序硬吃。

- `struct vfgpu` 增加暂存区 `held/held_valid/held_cap = 256`（索引 = 帧号 % cap）与 `hold_lock`；
- `vfgpu_frame(n)`：先查暂存区；没有就循环 `ring_pop`，拿到别的帧就先扣进暂存区再回查
  （两个线程各自扣下对方要的帧时，靠这个回查避免互相等死），超时前也先查一次暂存区；
- 不再丢帧（丢帧会在时间轴上留空洞），只交换回正确位置；每帧入队数与重排数在
  `vfgpu_destroy` 打一行 `gpu: N 帧入队，其中 M 因为完成顺序错位做过重排`；
- 销毁时把残留的暂存记录按 slot 0 发一次空提交（`release_record`），避免导出侧
  等 done 等死。

实测（`vp9_2160p` 4K、VFG ×2、90 帧）：`gpu: 116 帧入队，其中 1 因为完成顺序错位做过重排`，
不再出现 `frame order` 告警，`out: pts` 与 `vfgpu: req=N rec.n=N` 全程一一对应。
