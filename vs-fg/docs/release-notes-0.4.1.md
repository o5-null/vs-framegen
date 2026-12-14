# vs-framegen 0.4.1 (7cd3465)

2026-12-14

本版是 `v0.4.0` 之后的修复发行，源码提交范围 `v0.4.0..7cd3465`，`vs-fg` 内 20 个提交
（其余为文档与探针）。安装与用法见 <https://github.com/o5-null/vs-framegen/blob/main/docs/install.md>。

## 本次更新

### VFG 驻留路径：NT Section 句柄线性泄漏（`7cd3465`）

`vvfg` 的 GPU 驻留路径把每帧导入从"同步归还"改成"完成事件后归还"（`0edf19b`）与
"tween 提交事件化"（`a797fd7`）之后，同一块分配的重复导出成了常态，
而 `Imports::get()` 在命中已导入条目时复用了 devPtr 却没有关闭本次 `exportGPUPlane`
新建的 section 句柄，于是**每次命中漏一个 NT Section**。

- 实测（4K vp9 源、`multi=5`、`Resident=1`）：Section 对象 32 秒内 246 → 6787，
  约 +3.2 个输出帧、200+/s，播放结束也不回收；宿主工作集与显存不涨，
  所以症状是"句柄/内核对象线性增加"而非显存泄漏。
- 修复后同一测试预热进池即持平（150 → 292 → 292 → 290 …），`vdlssg`、`vxessfg`
  共用同一张导入表，同样受益。
- 备注：0.4.0 的同步归还是"命中路径几乎不触发"，同一个潜在缺陷被隐藏；
  A/B 测得 0.4.0 同一玩具测试不涨，不代表 0.4.0 无此缺陷。详见
  `vs-fg/docs/vsfg-resident-handle-leak-2026-12-14.md`。

### 驻留路径性能优化（0.4.0 已带，本版一并发布）

- 导入帧在围栏之后归还，不再每帧排空整条流（`0edf19b`）。
- tween 提交改为 per-run 完成事件 + 延迟回收，`fromDstSlot`/`toSourceSlot` 用流等待排序
  （`a797fd7`）。
- 源就绪改为等待 source-ready 事件，不再每帧排空 stage 流（`4b9b103`）。
- 每对源帧只转换一次到槽位（`4aa85d8`）；`measureScene` 并行化并去掉每采样 `atan2`
  （`04a1de9`）。
- `vdlssg` 4:2:0 packed 回读解包按行并行（`4fd7e31`）。

## 附件

| 资产 | 体积 | sha256 |
|---|---|---|
| `vs-framegen-0.4.1.zip` | 373,615,212 B（356.3 MB） | `c698bd1516ced39a86cf7203b35c34138c59b8af762e44ec3e99500dd3ef79dd` |

附件布局与 0.4.0 相同：`vs-plugins\` 下六个 DLL（`vdlssg` / `vxessfg` / `vvfg` / `vfsr4` /
`vanr` / `vanrvk`）与五个引擎包（`dlss45\`、`xessfg\`、`vfg\`、`fsr4\`、`anr\`）同级。

## 构建来源

`vs-fg\src\build.bat`（MSVC x64，`/DFG_RESIDENT_BUILD`），CUDA v13.2，sm_86 cubin；
`vdlssg` 配 `dlss45\dlssg_sm86.ini` 的 `MaxGeneratedFrames=5`（6× 上限），`xessfg` 为 3（4×）。

## 验证

- 四引擎冒烟（`pkg` 用 zip 内 DLL 解包运行，`--vo=gpu`，150 帧）：DLSS-G 2× / 6×、VFG 5×、
  XeSS-FG 4× 均 `initialized` 且无 `Disabling filter` / `ILLEGAL_ADDRESS` / `CreateDlssgFeature failed`。
- 句柄曲线：`vdlssg` 与 `vvfg` 驻留各 32 s 采样，Section 计数预热后持平（见上）。
- 未覆盖：FSR4、ANR 两后端本机未跑（无对应运行条件），仅重新编译。

## 已知问题

- 本机 GPU0 当时有 91% 外部负载，本版未做干净负载下的吞吐 A/B；驻留路径耗时数字
  以 0.4.0 的干净负载记录（`docs/vsfg-0.4.0-4k-perf-2026-12-14.md`）为准。
