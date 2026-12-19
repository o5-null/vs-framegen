# talloc/ta 堆崩溃定位手册（mpv / Windows）

> 2026-12-15 更新：本机已装 WinDbg，`cdb.exe` 实际路径见 `docs\windbg-debug-tools-2026-12-15.md`
> （`C:\Program Files\WindowsApps\Microsoft.WinDbg_1.2612.1001.0_x64__8wekyb3d8bbwe\amd64\cdb.exe`）。
> 下文旧路径 `C:\Program Files (x86)\Windows Kits\10\Debuggers\x64\` 在本机不存在，用新路径替换。

适用症状：`Assertion failed! File: ../ta/ta.c Line: 291 Expression: h->canary == CANARY`，MSYS2/clang64 构建的 mpv.exe，D3D11/D3D12 硬解滤镜场景。行号均指 `mpv-src/`。

## 1. canary 机制与故障判定

- mpv 不用 Samba talloc，用自研 `ta`（`ta/ta.c`）；`mpv_talloc.h` 只是 `talloc_* → ta_*` 宏映射。
- 每个分配前面有 80 字节 `struct ta_header`（x86-64），用户指针 = header + 80。
- header 布局：`size +0` / `prev +8` / `next +16` / `child +24` / `parent +32` / `destructor +40` / **`canary +48`** / `leak_next +56` / `leak_prev +64` / `name +72`。
- `CANARY = 0xD3ADB3EF`（`ta/ta.c:50`）。**canary 在数据之前，不在尾部**，即 `ptr[-32..-29]`。
- 只在 `TA_MEMORY_DEBUGGING`（默认 `!NDEBUG`，`ta/ta.c:25-31`）存在；`-Db_ndebug=false` 的 debugoptimized 构建就有。
- 校验在 `ta_dbg_check_header()`（`ta/ta.c:288-297`）：`assert(h->canary == CANARY)`，随后还断言 `!h->prev` 与 `h->parent->child == h`。
- 校验**延迟触发**：`get_header()` 在每次 `ta_*`/`talloc_*` API 调用时才检查，所以断言常爆在"几秒后另一个不相干 free"处，不是写坏那一行。
- `ta_dbg_remove()`（`ta/ta.c:299-310`）free 前先 `h->canary = 0`。

| 现象 | 机制 | canary 值 |
|---|---|---|
| use-after-free / double free | 已释放块被再次 API 触碰（最可能） | `0` 或复用垃圾 |
| 向下越界写 | 写了 `ptr[-32..-29]` | 任意 |
| 大幅越界/野指针 | 跨 40+ 字节踩到相邻块 header | 任意 |
| 父子链被写坏 | 同一函数的下一条 assert | 可能仍正常 |

关键推论：**+1~+8 字节的尾部溢出踩不到 canary**，而是踩相邻 header 的 size/prev/next（表现为 `ta_free` 算出离谱 size 或 `STATUS_HEAP_CORRUPTION`）。看到 canary 断言优先怀疑"释放后仍在使用"。

## 2. priv 所有权约定

- `f->priv` 是 filter `f` 的 **talloc 子对象**（独立堆块、已清零），不是内嵌结构体：
  `filters/filter.c:804-805` → `.priv = priv_size ? talloc_zero_size(f, priv_size) : NULL`。
- 定义处：`filters/filter_internal.h:63` `size_t priv_size;`，`:71` `void (*destroy)(struct mp_filter *f);`。
- `filters/filter.c:760-796` `filter_destructor()`：先 `info->destroy(f)`，再 `mp_filter_free_children()`，最后 talloc 释放 `f` 及其子对象 → **priv 自动随 f 释放**。
- 因此 `.destroy` 只释放非 talloc 资源（ID3D11*、AVBuffer、talloc 子对象）；**禁止** `talloc_free(f)` 或 `talloc_free(f->priv)`，那是 double free。
- 现代 mpv 没有 `struct vf_priv_s` / `vf_alloc`（旧 vf 框架已删除），不要照抄旧资料。
- 上游模板 `video/filter/vf_d3d11vpp.c:691-736`：`uninit()` 里 `struct priv *p = vf->priv;` 只 `talloc_free(p->queue)`、`av_buffer_unref`、`SAFE_RELEASE`；`create()` 里 `mp_filter_create()` 后 `p->opts = talloc_steal(p, options)`；info 里 `.destroy = uninit, .priv_size = sizeof(struct priv)`。
- 本仓库 `video/filter/vf_playkit.c:450-466` 遵循同一约定（私有滤镜，非上游）。

priv_size 不符（结构体比分配大）的表现：priv 是独立堆块，紧邻对象多为另一块 `ta_header`，越界写先破坏邻居的 size/prev/next（偏移 0~40），只有写到 ≥48 才轮到 canary。常见诱因是**增量构建混入旧目标文件**（`sizeof` 取自旧 TU）或同名 `struct priv` 两处定义不一致 → 先干净重编排除。

## 3. page heap + cdb 抓写入栈

```bat
:: cmd，管理员；full 模式给每次分配尾部放 guard page，越界写当场 AV
set GFLAGS="C:\Program Files (x86)\Windows Kits\10\Debuggers\x64\gflags.exe"
%GFLAGS% /p /enable mpv.exe /full     :: 必须在 mpv.exe 启动前
%GFLAGS% /p                           :: 校验，应显示 "full traces"
:: ...复现崩溃后务必关闭（写注册表、持久化）...
%GFLAGS% /p /disable mpv.exe
```

```bat
set CDB="C:\Program Files (x86)\Windows Kits\10\Debuggers\x64\cdb.exe"
set _NO_DEBUG_HEAP=0
%CDB% -o -g -G -c "sxe av; g; !analyze -v; .ecxr; kb; !heap -p -a @rcx; q" ^
  -- "E:\code\dlssg-vfi\mpv-src\build-msys\mpv.exe" --no-config --log-file=E:\work\mpv-ph.log "test.mkv"
```

- `-c` 内命令顺序执行：`sxe av` 首次访问违例即中断 → `g` 运行 → 命中后依次执行分析命令。
- `!analyze -v` 看异常码与 faulting 指令；`.ecxr` 切异常上下文（`kb` 前必做）；`kb` 即**写入处栈**；`!heap -p -a <addr>` 给该块的**分配栈**（需 page heap 启用）。
- `@rcx` 只是常见情形，按 Faulting address 替换。`lm` 判断是否落进 d3d11.dll / 驱动模块。

| 异常码 | 含义 |
|---|---|
| `0xC0000005`（Arg1=1 写），faulting 指令是那条 store/memcpy | full page heap 命中越界写，这就是要找的帧 |
| `0xC0000374` STATUS_HEAP_CORRUPTION，栈在 RtlpHeapFailureInfo/free | standard 模式在 free 时报，或 double free，往前翻归属 |
| `!analyze` 桶名 INVALID_POINTER_WRITE / APPLICATION_VERIFIER_HEAPS_* | 名称随调试器版本变化，以异常码为准 |

坑：① 不要设 `_NO_DEBUG_HEAP=1`（会改用 debug heap，改变堆行为）；② clang64 产物是 DWARF，cdb 符号化有限，用 `llvm-symbolizer --obj=mpv.exe 0x...` 补；③ page heap 只覆盖进程堆，驱动内部/显存映射区看不见；④ standard 模式在 free 才报，full 模式开销大几十倍。

## 4. ASan（clang64）

必须用 **CLANG64** 环境（mingw64/ucrt64 的 GCC 无 libasan），独立 build 目录，直接跑 `mpv.exe`（`mpv.com` 包装器在 `meson.build:1909-1915` 强制 `b_sanitize=none`，未被插桩）。

```bash
# MSYS2 CLANG64 shell
pacman -S --needed mingw-w64-clang-x86_64-compiler-rt mingw-w64-clang-x86_64-llvm
cd /e/code/dlssg-vfi/mpv-src
meson setup build-asan --buildtype=debugoptimized -Db_sanitize=address -Db_ndebug=false
ninja -C build-asan
```

```powershell
# PowerShell 运行（ASan 是动态运行时，DLL 在 clang64\bin）
$env:PATH = "C:\msys64\clang64\bin;" + $env:PATH
$env:ASAN_OPTIONS = "detect_leaks=0:halt_on_error=1:abort_on_error=1:print_stacktrace=1:handle_segv=1"
$env:ASAN_SYMBOLIZER_PATH = "C:\msys64\clang64\bin\llvm-symbolizer.exe"
& "E:\code\dlssg-vfi\mpv-src\build-asan\mpv.exe" --no-config --log-file=E:\work\mpv-asan.log "test.mkv"
```

- `detect_leaks=0`：LSan 在 Windows 不支持（Clang 官方文档明确），开了也无效。
- 启动报错/无报告：`objdump -p build-asan\mpv.exe | findstr -i asan` 看是否 import `libclang_rt.asan_dynamic-x86_64.dll`，若是则把 `clang64\bin` 放进 PATH。
- **与 page heap 互斥**（都接管堆分配器）→ 用 ASan 前先 `gflags /p /disable mpv.exe`。
- 局限：只插桩本仓代码 + mpv + libav*，驱动 DLL 与 GPU 映射内存完全不可见。

## 5. minidump 与日志

```powershell
# PowerShell：拉起即抓 dump，-e 1 连首次异常（page heap 的 AV 属首次异常）
& "C:\Tools\procdump64.exe" -accepteula -ma -e 1 -x E:\work\dumps `
  "E:\code\dlssg-vfi\mpv-src\build-msys\mpv.exe" --no-config --log-file=E:\work\mpv.log "test.mkv"
```

```bat
:: cmd 离线看栈
%CDB% -z "E:\work\dumps\mpv.exe_XXXX.dmp" -c "!analyze -v; .ecxr; kb; ~*kb; lm; q"
```

- `~*kb` 打全部线程栈：UAF/竞态类必须看"谁在并发 free"。
- `MPV_LEAK_REPORT=1`（`player/main.c:274-276`）**只在正常退出时**打印 talloc 泄漏树；被 assert/abort 杀掉的进程看不到，只能用于修完后的回归验证。
- mpv 没有 `--crashreport` 选项，别照旧博客写；`--log-file` + `--msg-level=vd=v,vo/gpu-next=v` 对齐崩前最后调用。

## 6. 决策树

1. **干净重编**（新 build 目录或 `ninja -C build-msys clean`）→ 复现。排除 priv_size/ODR 的旧对象假象，成本最低。
2. 仍崩 → **page heap `/full` + cdb `sxe av`**：
   - 当场 `0xC0000005` 写违例 → 越界写，`kb` 即凶手；用 `!heap -p -a` 找块归属，判断是哪个 buffer/API。
   - 在 free 处 `0xC0000374` 或 canary 已为 0 → UAF/double free，用分配栈 + `--log-file` 找释放点；检查 `.destroy` 是否误 free `f`/`f->priv`、是否跨线程释放。
3. 写坏了但 page heap 抓不到（栈/跨模块/驱动区）→ 换 **ASan**（独立 build-asan，先关 page heap）。两套证据互补。
4. 仍无线索 → **全线程栈 `~*kb`** + 审查并发：D3D11/12 硬解滤镜天然多线程（解码/渲染/宿主），canary 断言的高发区就是跨线程生命周期（可参考 mpv #7644 的线程误用型根因）。
5. 只在大负载/长时间后崩 → standard page heap 或 Application Verifier，配合 procdump 长跑留 dump。

## 来源

- mpv 源码：`mpv-src/ta/ta.c`、`filters/filter.c`、`filters/filter_internal.h`、`video/filter/vf_d3d11vpp.c`
- GFlags 与 PageHeap（官方）：https://learn.microsoft.com/en-us/windows-hardware/drivers/debugger/gflags-and-pageheap
- Clang AddressSanitizer（官方）：https://clang.llvm.org/docs/AddressSanitizer.html
- Windows 上 clang ASan 用动态运行时：https://kdab.com/cpp-projects-asan-windows
- canary 断言的多个真实案例：https://github.com/mpv-player/mpv/issues/7644
