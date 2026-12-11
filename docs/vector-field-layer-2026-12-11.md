# 公用矢量场（运动矢量）计算层

日期：2026-12-11
源码：`vs-dlssg/src/vector_field.h` / `vector_field.cpp` / `vector_kernels.cu`

## 为什么要有这一层

DLSS-SR 这一类插件必须拿到逐像素的运动矢量才能工作。原先这条链埋在
`nvof_motion.cpp` 里，且只有 NVOF 一条路：非 NVIDIA 卡、或 `nvofapi64.dll`
装不上时，插件直接没了矢量输入。现在把「怎么算矢量」抽成公用 API，方法可换，
下游消费端不变。

## 对外接口

```cpp
#include "vector_field.h"
using namespace vdlssg;

VectorField field;
std::string error;
field.init(device, width, height, /*grid=*/4, vectorMethodFromEnv("VDLSSG_VECTOR_METHOD"),
           error);

// 每帧：
if (!field.execute(gpu, error)) { /* 首帧没有参考帧，返回 false 且不算错误 */ }
```

- `VectorMethod::Auto` 先试 NVOF，失败退 CUDA；`NvOf` / `Cuda` 强制某一方法（调试与对照）。
- `vectorMethodFromEnv("VDLSSG_VECTOR_METHOD")` 读 `nvof` / `cuda` / 其他=Auto。
- `field.execute()` 直接处理 `Gpu::mapMotion()` 那块缓冲（half，vx/vy 像素），与旧调用点一致。
- `field.reset()` 之后下一帧是基准帧（seek、换流）。
- `VectorField::writeFromField(...)` 是公共放大：外部已算好的工作场（测试、别的插件）也能直接写进
  `MotionSink`。

## 两条方法

| 方法 | 依赖 | 说明 |
|---|---|---|
| `NvOf` | `nvofapi64.dll` + NV 卡 | 驱动级光流，质量最好。直接用 `NvOfMotion`，只把 `execute` 拆成 `executeRaw(field,pitch)`，放大交给公共 `Upsampler`。 |
| `Cuda` | `nvcuda.dll` + `vector_kernels.cubin` | 金字塔块匹配（SAD），任何 CUDA 卡都能跑。核在 `vector_kernels.cu`，用 `nvcc -cubin` 编，和 cubin 一起部署到插件目录。 |

两者算出来的工作场格式统一：**S10.5 定点（1/32 像素）的 int16 vx/vy，网格尺寸 = ceil(w/grid) × ceil(h/grid)**，
与 NVOF 原生输出一样，所以第 3 段放大只有一份。

## 结构（为什么不再是一个 400 行文件）

```
vector_field.h      公共 API（方法枚举、MotionSink、VectorField）
vector_field.cpp    方法选择、放大（Upsampler）、NVOF/CUDA 两条执行路径
vector_kernels.cu   CUDA 块匹配核（coarse/refine/降采样）
nvof_motion.*       只留 NVOF 引擎：init/executeRaw/luma，放大已搬走
```

`nvof_motion.cpp` 从 418 行降到约 300 行，只剩读回；放大与 half 转换在
`vector_field.cpp` 一处维护（原 `floatToHalfFast` 的等价实现搬过去）。

## 构建

`src/build.bat` 里 `vdlssg` / `vxessfg` / `vanr` / `sront` 的源列表已加
`vector_field.cpp`，`vanr` 与 `sront` 加 `vsgpu_cu.cpp` 和 CUDA 头/lib 路径。
`vector_kernels.cu` 需要手动编一次：

```
nvcc -Xcompiler /utf-8 -cubin -arch=sm_86 -o ..\bin\vector_kernels.cubin vector_kernels.cu
```

## 已知边界

- CUDA 方法是「两层金字塔 + 块匹配」：半分辨率层大半径粗搜（±24 本层像素），整帧层以它为
  中心做 ±2 像素细化；输出 S10.5，与 NVOF 同一份放大。质量低于驱动的真光流，作为 NVOF
  缺失时的兜底。
- `buildLuma()` 从 `Gpu::mapColor()` 的 CPU 便签取 R 通道当亮度（RGBA8 与 R10G10B10A2 的
  R 都在第 0 字节）。这依赖 Gpu 自己把彩色帧回传到 upload 便签；没有可读彩色的场景要用
  别的亮度来源，届时改 `buildLuma()` 一处即可。
- CUDA 上下文按 0 号卡 retain（`Gpu` 没暴露 adapter LUID）。多卡机器上若源帧在另一张卡，
  会算错或报错，需要先给 `Gpu` 加 adapter 查询再按 LUID 选设备。
- 本仓工作区在 2026-12-11 还有一份未完成的 `vsgpu_cu` 导入缓存改造（`releaseOne`），
  与矢量层无关；干净树 + 本层已单独验证能编过（vdlssg/sront/vanr/vxessfg/vvfg/vfsr4）。

## 验证

- 编译：干净工作树（HEAD + 本层文件）跑完整 `build.bat`，exit 0，全部插件出包。
- 内核：`vftest.cpp`（离机自测，只走 CUDA driver API）用「每像素亮度唯一的锯齿斜坡、
  第二帧整体右移 8 像素」跑 `vectorSearchCoarse`，98% 格点落在 8 像素 ±1 之内，竖直分量
  全 0 —— 加 `median` 会误导（边界格点全是夹取结果），判定用「真值附近格点占比」。

