# playkit 退出期 talloc 崩溃：定位与修复（2026-11-28）

## 1. 摘要

| 项目 | 结论 |
| --- | --- |
| 症状 | 进程在 `Exiting... (End of file)` 之后返回 `-1073741819`（0xC0000005），或弹出 `../ta/ta.c:291 Assertion failed: h->canary == CANARY` |
| 崩溃点 | `video/filter/refqueue.c:62`（原第 62 行 `talloc_free(q->conv->f);`） |
| 根因 | 二次释放：`q->conv` 是宿主 filter 的子 filter，宿主销毁时已由 `mp_filter_free_children()` 释放；`refqueue_dtor` 再取 `q->conv->f` 已属 use-after-free，其后的 `talloc_free()` 写入垃圾指针 |
| 假设判定 | A 越界写：**排除**；B 错误释放：**确认**；C priv_size 不符：**排除** |
| 修复 | 删除 `refqueue.c` 中该行，保留中文注释（`refqueue.c:59-66` 处，见 §5） |
| 归属 | mpv 自身的既有 latent bug（上游 master 同代码），由本滤镜首次稳定复现，非 playkit ABI4 改动引入 |
| 验证 | 复现命令 20/20 exit 0；`--vf=playkit=help` 正常；真引擎 multi=2/4/6 全 exit 0；seek 3/3 exit 0；600 帧 exit 0；ASan 全链路 0 报告 |

## 2. 复现与前后对比

复现命令（`--vo=null` 走 autoconvert 失败→filter 被禁用→销毁路径，最容易触发）：

```
mpv.com --no-config --vf=playkit --vo=null --frames=30 测试数据\test_60fps.mp4
```

| 构建 | 结果 |
| --- | --- |
| 删除该行（修复版） | 0/10 崩溃（10 次全 exit=0），后续扩到 20/20 exit=0 |
| 临时还原该行 | 8/10 崩溃：`1,-1073741819,-1073741819,-1073741819,3,-1073741819,3,-1073741819,-1073741819,-1073741819` |

崩溃日志尾部固定为：

```
[autoconvert] can't find video conversion for yuv420p10
Disabling filter playkit.00 because it has failed.
[playkit] playkit: frames out source=0 generated=0 total=0
```

说明崩溃发生在 filter 被禁用后的**拆除阶段**，而非出帧阶段。

## 3. 崩溃点符号化

WER（Application 日志 Id=1000）显示故障模块为 `mpv.exe`、偏移 `+0xcb233`。

```
llvm-nm mpv.exe | grep refqueue_dtor      -> 0x1400cb1d0
llvm-symbolizer --obj=mpv.exe 0x1400cb233 -> refqueue_dtor video/filter/refqueue.c:62:26
```

即崩溃 PC 就落在 `talloc_free(q->conv->f);` 那一行。

## 4. 三条假设的取证

### 4.1 假设 C：priv_size 与 talloc 分配不符 —— 排除

临时插桩打印（已移除）：

```
PKDBG priv sizeof=1800 talloc_get_size=1800 opts_size=32 opts_talloc=32
```

- `filter.c:804-805` 用 `.priv_size` 调 `talloc_zero_size()` 分配 `f->priv`；
- `vf_playkit.c:451` 的 `.priv_size = sizeof(struct priv)`（1800）与之完全一致；
- `vf_playkit.c:497` 的 `.priv_size = sizeof(OPT_BASE_STRUCT)`（32）是 **mp_user_filter 的选项块**大小，与 priv 无关，写法与 `f_lavfi.c:1156` 等一致。

两者语义不同，无越界。

### 4.2 假设 A：越界写破坏 talloc 头部 —— 排除

代码边界审查：

- `pk_ring.c:65` 拒绝 `multi > PK_MAX_OUT + 1`（即 >6），`n_out = multi-1 <= 5`，与 `void *handles[PK_MAX_OUT]` 一致；
- `slot = pair % d->depth`，`depth <= 4`，`d->in[4][2]` / `d->out[4][5]` 第一维固定 4；
- `pk_out.c:23` 先判 `o->n >= 数组长度` 再写；
- `pk_diag.c:328-332` 循环条件为 `k < out_count && k < PK_MAX_OUT`。

ASan 证据：

- 修复版（无越界可能被掩盖）跑复现命令 3/3 exit=0，**无任何 ASan 报告**；
- ASan + 真引擎全链路（`multi=6:pipe=4`，127 帧，含 slot 复用与深度 4 全开）exit=0，**无 ASan 报告**（`work\log\asan-hw.log`）。

### 4.3 假设 B：错误释放 / 二次释放 —— 确认

ASan 在还原该行的构建上给出决定性报告（`work\log\asan-revert-1.log`，3/3 次 exit=1、`AddressSanitizer: ABORTING`）：

```
==40220==ERROR: AddressSanitizer: heap-use-after-free on address 0x120a9f0abc48
READ of size 8 at 0x120a9f0abc48 thread T0
    #0 refqueue_dtor  video/filter/refqueue.c:62:26      <- 读 q->conv->f
    #1 ta_free ta/ta.c:242
    #2 ta_free_children ta/ta.c:231
    ...
```

释放栈（`freed by thread T0`）：

```
ta_free ta/ta.c:246
ta_free_children ta/ta.c:231
ta_free ta/ta.c:243
mp_filter_free_children filters/filter.c:752
filter_destructor filters/filter.c:764
ta_free
mp_filter_free_children filters/filter.c:752
user_wrapper_destroy filters/f_output_chain.c:246
filter_destructor filters/filter.c:761
...
vo_chain_uninit player/video.c:158
play_current_file player/loadfile.c:2137
```

分配栈（`previously allocated by`）：

```
ta_zalloc_size ta/ta.c:156
mp_filter_create_with_params filters/filter.c:805
mp_filter_create filters/filter.c:858
mp_autoconvert_create filters/f_autoconvert.c:567
mp_refqueue_alloc video/filter/refqueue.c:71
vf_playkit_create video/filter/vf_playkit.c:484
```

完整时序：

1. `mp_refqueue_alloc(f)` 里 `q->conv = mp_autoconvert_create(f)`，conv 是宿主 filter `f` 的**子 filter**（`filter.c:831-833` 登记进 `parent->children`）；
2. 拆除时 `filter_destructor` 先跑 `info->destroy(f)`（我们只关设备），再 `mp_filter_free_children(f)` —— **conv 在这里被释放**；
3. 之后 talloc 释放 `f` 的其余子分配轮到 `q`，`refqueue_dtor` 再读已释放的 `q->conv` → UAF；
4. 用这个垃圾指针调 `talloc_free()` → 要么撞 `ta.c:291` 的 canary 断言，要么直接 0xC0000005。

**删除该行不会泄漏**：ASan 的释放栈本身就是证据——conv 已由 `filter.c:752` 回收。

## 5. 修复

`mpv-src/video/filter/refqueue.c`（`refqueue_dtor`）：

```c
 static void refqueue_dtor(void *p)
 {
     struct mp_refqueue *q = p;
     mp_refqueue_flush(q);
     mp_image_unrefp(&q->in_format);
-    talloc_free(q->conv->f);
+    /* 注意：q->conv 是宿主 filter 的子 filter，会在宿主销毁时由
+     * mp_filter_free_children() 先释放；此处若再 talloc_free(q->conv->f)
+     * 就是对已释放 talloc 块的二次释放（ta.c canary 断言 / 访问违例）。
+     * conv 随宿主 filter 一起回收，这里不再显式释放。 */
 }
```

只改这一处；`q` 始终是 `f` 的 talloc 子分配，没有单独 `talloc_free(q)` 的调用点，因此不会出现"conv 不释放、q 先释放"的反向遗漏。

上游对照：mpv master 的 `video/filter/refqueue.c`（dtor 内同样有 `talloc_free(q->conv->f)`）与 `filters/filter.c`（同样父子销毁顺序）都存在，故这是上游 latent bug；任何自建 filter 使用 `mp_refqueue_alloc()` 并在 `destroy` 里不手动接管 conv 的场景都会踩到。本仓库该行 git blame 落在 `09cf7a1`（2026-11-13）附近。

## 6. 修复后验证矩阵

均使用 `E:\code\dlssg-vfi\mpv-src\build-msys\mpv.exe`
（SHA256 `67DB09C25C6F28BE4045D47706D286000D69C13A68FCA973856DD9C036BBDB01`）：

| 项目 | 命令要点 | 结果 |
| --- | --- | --- |
| 复现回归 | `--vf=playkit --vo=null --frames=30 test_60fps.mp4` ×20 | 20/20 exit=0 |
| 选项面 | `--vf=playkit=help` | exit=0，仅 multi(2)/dll/proxy_dir/pipe(2) |
| 真引擎 multi=2 | `multi=2:pipe=2`，816p ×5 片 100 帧 | exit=0，`bridge ABI 4 engine=1 max_multi=2`，source=52 generated=51 |
| 真引擎 multi=4 | `multi=4:pipe=3` | exit=0，`max_multi=4`，source=27 generated=78 |
| 真引擎 multi=6 | `multi=6:pipe=4` | exit=0，`max_multi=6`，source=18 generated=85 |
| seek ×3 | `--start=2 --frames=100` | 0,0,0 |
| 长跑 | `--frames=600` | exit=0，source=300 generated=299 total=599 |
| ASan 复现 | build-asan ×3 | 0,0,0，无报告 |
| ASan 全链路 | `multi=6:pipe=4` 120 帧 | exit=0，127 帧，无报告 |

真引擎路径：`dll=../../vs-dlssg/bin/vdlssg.dll:proxy_dir=../../vs-dlssg/bin/dlss45`
（相对路径，避免 `--vf=` 内冒号被当作选项分隔符）。
均未触碰 `work/abi4-mpv`，二进制同步由验收线统一执行。

## 7. 环境限制与替代手段

- 本机非管理员，无 gflags / cdb / windbg / procdump：page heap 与调试器路线不可用；
  （**2026-12-15 已过时**：WinDbg 已装好，`cdb.exe` 可用，见 `docs\windbg-debug-tools-2026-12-15.md`。）
- `winget install Microsoft.WinDbg` 下载 403；`HKLM\...\LocalDumps` 需管理员被拒；
- 替代：WER 事件日志（Application Id=1000）拿到"模块+偏移"→ `llvm-symbolizer` 符号化 → 建 `build-asan` 用 ASan 拿到精确 UAF 与分配/释放栈；
- ASan 构建注意：`meson setup` 时 PATH 必须去掉 `C:\msys64\usr\bin`（否则 meson 命中 GNU `link.exe`）；产物只有 `mpv.exe`，从 `build-msys` 拷 `mpv.com` 才能接 stdout。

## 8. 遗留（不在本任务范围）

- `sm86_backend.dll +0x2b027/+0x2b042` 的退出期崩溃属于引擎/代理侧，旧 ABI3 构建同样触发；此现象在本轮验证中未再出现（新引擎 DLL）。
- 诊断行 `hash` 带 tag、`pair=0` 标记等见 `docs/playkit-rewrite-design-2026-11-28.md` §8/§9 与上一轮交付说明。
