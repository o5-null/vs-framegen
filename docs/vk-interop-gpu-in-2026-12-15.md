# vk-interop GPU 输入/输出零拷贝验收记录（2026-12-15）

## 结论

- **gpu-in 输入侧零拷贝可用**（NV12、P010）：8 槽环 + 可导出 `VkDeviceMemory` + 时间线信号量；
  导入帧只读，由 VS 侧 copyout 节点拷入 VS 池帧并用 `setGPUPlaneProducer` 发布完成值。
- **P010（10-bit）VO 截图常量/全零的根因**：VS 10-bit 样本存低位，P010 需要高 6 位；
  导出前缺左移。修复在 `video/filter/vf_vapoursynth_copyout.c` 新增 `copyout_shift` compute
  （`vs_import_shaders/copyout_shift.comp`，离线 SPIR-V 内嵌），逐平面左移 `16-bitsPerSample`。
  （早期把现象归为"纯灰/全零帧、导出没写进 VO"是不准确的：软件截图读的是 VS 帧所以她是对的，
  VO 读的是未移位的字面值。）
- **退片 rc=139 的根因**：官方 R82 的 `vsscript.dll` 脚本 API 只到 4.4，表里没有本 fork 追加的
  `clearOutputs` 字段；`drv_vss_unload()` 只判指针非空，越表尾读到垃圾后调用即崩。
  修复：`vf_vapoursynth.c` 改为 `getAPIVersion() >= 4.5` 才读/调用（fork=0x40005，官方=0x40004）。

## 验证（`bash 88-gpu-in-accept.sh`，官方 4.4 `vsscript.dll`）

| 项 | 结果 |
|---|---|
| SHOT nv12 | MATCH `83ca709d140aef1f7b3fdabbcc0fa995`（cpu==gpu） |
| SHOT p010 | MATCH `4a86b4508d4a6468adaf9a41e4079b93`（cpu==gpu） |
| EOF nv12 | rc=0，120 帧导入，0 failed，~1.0 ms/帧 |
| EOF p010 | rc=0，120 帧导入，0 failed，~0.99 ms/帧 |
| DEVICE_LOST / validation | 0 |

## 相关提交（`vk-interop/mpv-src`，分支 `main`）

- `1333ae956` copyout 默认；`1e7eb39f8` P010；`9ff78b163` planar 8/10/12bit + RGB；
  `be799eca7` 只在真正导入时收紧并发；`3b1feb36b` slot 所有权/信号量生命周期；
  `2a25ee395` 按帧号重排 fmParallel；`ee7cfb3a2` 输出按脚本声明帧率走时间轴；
  `6b89b839a` 输出帧沿用输入色彩元数据。
- `affc144fc` copyout 10-bit 左移。
- `1ee9abbf7` teardown/导入缓存诊断收尾 + clearOutputs 运行期版本门控。

## 注意

- `build-interop/VSScript.dll`、`prefix/bin/VSScript.dll` 是旧版（12-08），会遮蔽新版；
  验收脚本用 `VSSCRIPT_PATH` 指定。
- `dev/mpv-playkit-resident/VSScript.dll`（12-14 fork，4.5）不能直接配 site-packages 的
  `libvapoursynth.dll`/python 模块单独试（`89-gpu-in-fork45.sh` 实测会崩，且 `vsxexport ring not ready`
  回退 CPU）；fork 4.5 路径需用 resident 包整套环境验证。
