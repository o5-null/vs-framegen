# PlayKit 滤镜与引擎的 ABI 握手（2026-11-28）

## 现象

用户装上 `mpv-src` fork CI 出的 nightly 包后反馈：**「原生滤镜闪烁更严重了，原生帧那个好像会卡在同一帧」**。

复现（新 mpv + 旧 `vs-plugins\vdlssg.dll`，HDR 素材）：

```
playkit: generated frames come from the engine as YCbCr
[vdlssg] openSharedOutput handle=... flags=0x21                 <- P010 共享纹理
[vdlssg] convertOutput share=... local=0
playkit: vdlssg_bridge_process failed (2): Close failed (HRESULT 0x80070057)
playkit: vdlssg_bridge_process failed (2): OpenSharedHandle (input) failed (HRESULT 0x887a0005)
Disabling filter playkit.00 because it has failed.
```

`0x887a0005` 是 `DXGI_ERROR_DEVICE_REMOVED`：旧引擎只会往 **RGBA8** 共享纹理写 UAV，
而新滤镜按 `matrix==9||10` 把 `out_tex` 建成 **P010**，写入越界把 D3D12 设备打掉，
滤镜随即被停用 —— 表现就是画面闪烁加剧、源帧像卡在同一帧。

## 两个独立原因

1. **交付包缺引擎**。`mpv-src/scripts/package_windows.py` 只打包 mpv 本体与 MSYS2 DLL 闭包，
   CI 产物里没有 `vs-plugins\{vdlssg.dll, dlss45}`（141 个 entry / 199.8MB / 无 `vs-plugins\`）。
   完整包应由 `mpv-playkit` 打包链产出。
2. **滤镜没有版本校验**。新旧组合会硬失败，而不是降级。

## 修复：`vdlssg_bridge_abi()`

- `vs-dlssg/src/bridge.cpp`：

```c
// Bump when the shape of the shared output changes; the filter falls back to
// the video processor when it finds an older bridge.
#define VDLSSG_BRIDGE_ABI 2
__declspec(dllexport) int vdlssg_bridge_abi(void) { return VDLSSG_BRIDGE_ABI; }
```

- `mpv-src/video/filter/vf_playkit.c`：把解析/加载 DLL 的整段代码上移到 `out_tex` 创建之前
  （`out_tex` 格式由 `b->yuv_out` 决定），并探测能力：

```c
int (*bridge_abi)(void) = (void *)GetProcAddress(b->dll, "vdlssg_bridge_abi");
const int engine_abi = bridge_abi ? bridge_abi() : 1;   // ABI 1 = 老引擎
const bool engine_writes_yuv = engine_abi >= 2;
b->yuv_out = (matrix == 9 || matrix == 10) && !getenv("PLAYKIT_NOYUV") && engine_writes_yuv;
```

  引擎不支持时打印
  `playkit: <dll> is bridge ABI 1 and cannot write YCbCr; generated frames go through the video processor`，
  自动退回 VP 的 RGBA8 两段式路径（范围仍正确，色度受已知驱动缺陷影响）。

## 验证

| 组合 | 日志 | dst |
| --- | --- | --- |
| 新引擎 | `generated frames come from the engine as YCbCr` | `y=114.67 (17/213) cb=127.41 cr=127.85` |
| 旧引擎 | ABI 警告 + `generated frames go through the video processor as RGBA8` | `y=114.84 (17/214) cb=115.06 cr=114.78` |

两种情况都没有 `Disabling filter playkit`；`test/suite/cases/test_75_playkit.py` 6 passed。

## 交付包与坑

- `work/pack_dev.ps1`：stage 目录 + 新 `mpv.exe`/`mpv.com`/`libmpv-2.dll` + `vs-plugins\vdlssg.dll`
  → `work/dist/mpv-playkit-2026.11.28.zip`（519583317 字节）。
- `work/smoke_pack.ps1` 冒烟通过（同一目录内直接跑 `mpv.exe`）。
- **`--vf` 里的 `dll=` / `proxy_dir=` 必须用正斜杠**（`vs-plugins/vdlssg.dll`）；
  反斜杠会让 mpv 报 `Setting commandline option --vf=... failed.`
- `work/swap_engine.ps1` 只拷 stage 的旧引擎；要测新引擎得
  `Copy-Item vs-dlssg\bin\vdlssg.dll work\mpvdev\ -Force`。
- 引擎构建入口是 `vs-dlssg/src/build.bat`（`vs-dlssg` 根目录没有 bat）。
