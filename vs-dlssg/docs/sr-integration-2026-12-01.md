# vdlssg 超分（DLSS SR）接入记录 —— 2026-12-01

> 结论先行：**超分已经跑通**，`core.vdlssg.FrameGen(clip, sr="1280x720")` 在 640x360 源上
> 输出 16 帧 1280x720，补帧与超分在同一条 GPU 通路上完成。本文记录打通它花了什么、
> 三个必须知道的硬约束，以及还能继续做的部分。
>
> 铺路文档是 `sr-capability-2026-11-30.md`（引擎包能不能提供 SR、为什么会 `0xbad00005`）；
> 用户可见的参数说明在 `vdlssg-plugin.md` 的「超分 `sr` / `sr_order`」一节。

## 一、原状态与三个拦路点

接手时 `sr_session.{h,cpp}` 已经写完大半：独立会话、纹理族、jitter、相机矩阵、`sr_order` 两种
时序都在，但**一次 `EvaluateDlssSr` 都跑不过**。实测与 `srprobe.cpp`（同包、同卡、同 SDK 的
最小探针）一对比，问题分三层，每层都要单独定位：

### 1. 同一进程两个 D3D12 设备 → 内核链启动失败

症状是每次求值都打印

```
NGXCubinD3D12::Dispatch error: NvAPI_D3D12_LaunchCuKernelChain failed - nvapi status -1
EvaluateDlssSr failed (NGX 0xbad00002)
```

`sr_session` 原来自己建 `Gpu`（还用了 COMPUTE 队列）。NGX 的 CUDA 内核链是按设备绑定的：
`srprobe` 全程只有一个设备所以能跑，插件里补帧会话先建了设备，SR 再建第二个，内核链就起不来。

修法：补帧会话一建好设备就 `srPublishDevice()`（`sr_session.h`），SR 会话改用
`Gpu::initShared(device, ...)` 在同一设备上开自己的队列/分配器/围栏；`NgxSession::Impl::init`
把 `SrSession::acquire` 挪到设备发布之后，并要求 `srSession->sharesDevice()` 否则直接失败。
队列也从 COMPUTE 改成 DIRECT——这台机器上 COMPUTE 队列一样触发 `nvapi status -1`。

### 2. `NGX_D3D12_EVALUATE_DLSS_EXT` 走的是通用求值路径

这条是最后才发现的，也是最反直觉的。SDK 头文件里

`NGX_D3D12_EVALUATE_DLSS_EXT` → `NVSDK_NGX_D3D12_EvaluateFeature_C`（`nvsdk_ngx_helpers_d3d.h:360`），
即 C 回调那一版。而运行库真正记录执行的是 `EvaluateDlssSr`——只有走
`NVSDK_NGX_D3D12_EvaluateFeature`（引用回调版）才会进内核路径。

中途试过 `GetProcAddress(核心模块, "NVSDK_NGX_D3D12_EvaluateFeature")`：拿到的却是 NGX
核心自身导出的同名函数（`_nvngx.dll` 在 DriverStore 里，`nvngx.dll` 根本不存在于进程中），
语义不同，反而稳定返回 `0xbad00005`。**最终结论：就用 SDK helper，和 `srprobe` 完全一致。**
现在代码里有注释直接指向 `srprobe.cpp`，避免下一个人再往回改。

### 3. 源尺寸被当成目标尺寸 → 堆越界崩溃

`sr_order 0` 时补帧会话跑在目标分辨率（`fg_create.cpp` 把 `config.width/height` 抬到
`srWidth/srHeight`），但滤镜送进来的平面还是**源**尺寸。`UploadColorImpl` 拿 `width`（目标的
1280）去逐行读 640 宽的缓冲，`packRgba4` 的 4 像素一批循环直接读到 `b` 平面末尾之外：

```
fg_gate_crash  access_violation  read  target = b_plane_end + 1 float
```

修法是把两种尺寸显式分开：

- `fg::Config::srSrcWidth/srSrcHeight`：脚本交给滤镜的源尺寸（`fg_create.cpp`
  `readSuperResolution()` 里从 clip 尺寸填），`srWidth/srHeight` 仍然是目标。
- `gpu` 层：`UploadColorImpl(gpu, frame, srcWidth, srcHeight, width, height, ...)`
  ——按 `srcHeight/srcWidth` 读，按目标的 `pitch` 写。
- 公开入口 `uploadColor(..., sr, srcWidth, srcHeight)` 缺省为 0 表示"和目标一样"，
  老调用点不用改。

## 二、零拷贝：SR 输出就是补帧的输入

两个会话共设备之后，`sr_order 0` 的交接不再需要任何拷贝：

```
recordConvertInput(0)            // 帧生成器的 colour 纹理 ← 本帧
recordSrInputToColor()           // colour 纹理 → SR 输入纹理
srSession->evaluate(空平面)      // 只跑运行库，输入已经在纹理里
gpu->borrowSrOutput(...)         // 补帧会话的 colour 槽直接指向 SR 的输出纹理
runPass(...)                     // 下一趟补帧读到的就是放大后的画面
```

`borrowSrOutput()` 只是把 `color_` 这个 `ComPtr` 指到 SR 的输出资源上，**不分配、不拷贝**；
下一次 `recordConvertInput` 会重新指向自己的纹理。SR 会话不是共享设备时（理论上只有先
`SrSession::acquire` 再建补帧会话才会发生）退回显式纹理拷贝。

## 三、顺手修掉的两个真 bug

定位过程里撞到两个与 SR 无关、但一直在的缺陷，都在 `RowPool`（`ngx_session.cpp` 与
`fg_io.cpp` 各有一份逐字相同的副本）：

1. **同一时刻只能有一个 job**。`run()` 直接把 `fn_` 换成当前的 `std::function`，而 worker
   线程可能还在消费上一次 job 的 band；它随后调用的就是**已经返回的栈帧**里的 lambda。
   修法：`run()` 全程持 `job_` 互斥锁。
2. **通知可能丢**。`done_.wait(lk, pred)` 是在 `m_` 以外先取锁再等，别处的 `notify_all()`
   可能落在两者之间。现在已经是在 `m_` 下判断并等待，不会漏。

第 1 个 bug 的崩溃栈正是 `uploadColor` 里那段 `vmovss`，所以它一开始被误判成 SR 的越界；
修掉之后调用方的崩溃点才稳定落在第 3 节的几何错配上。

## 四、当前能力与边界

- 只支持 RGBS 输入（SR 输出回写为平面，YUV 反向转换未实现，`isYuv()` 直接拒绝）。
- 不给运行库运动矢量：零场 + 可选相机矩阵，`camera>=2` 时按 `mv` 拟合 `clipToPrevClip`
  并做 Halton(2,3) jitter。
- 与纹理桥（`generateTextures*`）互斥，与 `sr_order 1` 的逐帧后置放大可以并存。
- 进程级单例：源/目标尺寸或像素布局一改就要重启进程。
- `sr_smoke.py` 的退化帧（`[1,3,5,7,9,11,13]`）出现在 `sr_order 1`：那是生成帧在低分辨率上
  插值后再放大，正是该模式的已知取舍，不是故障。
- 进程退出时 `sm86_backend.dll` 仍会在卸载阶段崩（`offset 0x2b042`, read `0x19`）。这与 SR
  无关，`sr_smoke.py` 因此用 `os._exit` 收尾，退出码不能当作判据。

## 五、复现与验证

```bat
cd /d E:\code\dlssg-vfi\vs-dlssg\src
build.bat                                  :: 六个 DLL 一次编完，EXIT=0 即可

cd /d E:\code\dlssg-vfi\vs-dlssg\test
python sr_smoke.py 640 360 1280 720 0      :: 期望 format RGBS size 1280x720 frames 16
```

脱离 VapourSynth 的单点复现（把插件问题和框架问题分开时用）：

```bat
cd /d E:\code\dlssg-vfi\vs-dlssg\test\probe
build_tt8.bat
tt8.exe            :: 补帧 + SR 全链路，期望 "pass ok: sr=... ms" 且 exit 0
tt8.exe --no-sr    :: 对照，不开超分
```

代理日志 `<bin>\dlss45\dlssg_sm86\logs\dlssg_sm86.log` 里的 `fg_gate_summary`
`evaluates` 计数与 `create_failures:0` 是链路健康的直接证据。

## 六、还能继续做的

1. **`sr_order 1` 的质量取舍**：现在生成帧在源尺寸插值、事后放大，糊是结构性的。
   若把 SR 历史按"源帧 + 插值帧"交错喂进去，可让上采样看到等间隔时间序列，
   但会改变 `srReset` 的判定与每对的求值次数，需要单独评估。
2. **真实运动矢量进 SR**：目前零场。`mv` 已经在手，只是 SR 的 `pInMotionVectors`
   纹理与补帧那份共用会引入生命周期问题，值得单独做。
3. **HDR 输入族**：引擎包的 SR 内核只覆盖 HDR 族（见 `sr-capability-2026-11-30.md`），
   SDR 走的是 NVIDIA 自己的内核；若后续要接本项目内核，需要先把 HDR 通路打通（ROADMAP #8）。
4. **YUV 输出**：把 SR 结果直接写 YUV 平面，省掉一次 RGBS 转换。
