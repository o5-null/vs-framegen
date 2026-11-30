# frame_gen.cpp 拆分（2026-11-30）

## 背景

`vs-dlssg/src/frame_gen.cpp` 原本是 1038 行 / 49 KB 的单一文件，五个引擎（vdlssg / vxessfg /
vvfg / vfsr4 / vanr）共用它，参数解析、滤镜生命周期、帧循环、切镜检测、属性读写全挤在一个匿名
namespace 里。改动任何一处都要在千行文件里定位，维护成本高。

本次做的是**纯机械拆分**：行为不变、公开的 VapourSynth 接口不变（参数串、属性名、`Fallback`
枚举数值都不动），只按"触面"把代码分到几个文件里。

## 拆分结果

| 文件 | 行数 | 职责 |
| --- | --- | --- |
| `frame_gen.cpp` | 79 | 薄入口：模块注释、`fgModuleDirectory()`、`VapourSynthPluginInit2()`（PIN 自身、`configPlugin`、`registerFunction`） |
| `fg_create.cpp` | 381 | 构造期：`frameGenCreate()` 参数解析与校验、proxy 目录探测、`Session::acquire`、`createVideoFilter2` |
| `fg_filter.cpp` | 437 | 运行期：`FilterData`、`PairFrames`/`fetchPair`/`releasePair`、`decidePair`、`buildViews`、`getFrame`、`freeFilter` |
| `fg_props.cpp` | 104 | 帧属性：`framePropInt`、`applyTimelineProps`、`copyFrameWithProps`、`markFrame`、`applySourceColor` |
| `fg_scene.cpp` | 157 | 切镜检测：`SceneMeasure` + `measureScene` |
| `fg_filter.h` | 81 | `FilterData` 与三者共享的声明（文件图写在文件头） |
| `fg_props.h` / `fg_scene.h` | 52 / 45 | 对应 cpp 的接口 |
| `fg_types.h` | 201 | 既有；本次新增 `enum Fallback : int`（数值即公开契约） |

命名统一用 `fg_` 前缀，与既有的 `fg_types.h` / `fg_io.h` 对齐；也避开 MSVC 里 `FilterData`、
`FILTER_*` 之类会撞的宏与类型名。

`build.bat` 里每个 profile 的源列表改成共用核心 + 该引擎的 session 源：

```
frame_gen.cpp fg_create.cpp fg_filter.cpp fg_props.cpp fg_scene.cpp <engine>_session.cpp
```

## 旧行号 → 新位置

| 旧 `frame_gen.cpp` | 内容 | 新位置 |
| --- | --- | --- |
| 70-74 | `kFeedAhead` | `fg_filter.cpp:45-49` |
| 76-113 | `FilterData` | `fg_filter.h` |
| 136-271 | `SceneMeasure` / `measureScene` | `fg_scene.cpp:26-155` |
| 275-279 | `framePropInt` | `fg_props.cpp:11` |
| 288-314 | `applyTimelineProps` | `fg_props.cpp:17-45` |
| 317-336 | `copyFrameWithProps` | `fg_props.cpp` |
| 339-349 | `markFrame` | `fg_props.cpp:69-79` |
| 351-703 | `getFrame` | `fg_filter.cpp:217` 起 |
| 705-711 | `freeFilter` | `fg_filter.cpp:430-437` |
| 714-727 | `moduleDirectory` | `frame_gen.cpp` `fgModuleDirectory()` |
| 729-737 | `isProxyDir` | `fg_create.cpp:44-52` |
| 740-1008 | `frameGenCreate` | `fg_create.cpp` |
| 1012-1038 | `VapourSynthPluginInit2` | `frame_gen.cpp:53-79` |

`getFrame` 里读源帧色彩属性的那段（`_Matrix` / `_ColorSpace` / `_Range` / `_ColorRange` /
`_ChromaLocation`）单独抽成 `fg::applySourceColor()`（`fg_props.cpp:81-102`），方便和
`markFrame` 一起看"进什么属性、出什么属性"。

## 遇到的编译问题

1. **C7510：类型 从属名称的使用必须以 typename 为前缀**

   `fg_filter.h` 里 `using Session = FG_SESSION_NS::FG_SESSION_CLASS;` 报错。根因是
   `profiles.h` 只定义 `FG_SESSION_HEADER` / `FG_SESSION_NS` 宏，**并不 include** 会话头
   （原来由 `frame_gen.cpp` 自己 include），所以 `vdlssg` 命名空间在 `fg_filter.h` 里还没被
   声明，MSVC 把 `FG_SESSION_NS::FG_SESSION_CLASS` 当成了从属名称。

   修复：在 `fg_filter.h` 的 `#include "profiles.h"` 之后补 `#include FG_SESSION_HEADER`。

   定位手段：`cl /P` 预处理输出（`vg_filter.i`）里搜 `#line` 标记，确认 `ngx_session.h` 根本
   没进过编译单元。这类头文件顺序问题，看预处理结果比看报错快得多。

2. `buildViews` 的 `out` 参数原本是 `const VSFrame*`，而 `makeHold` 传的是 `VSFrame*`、
   `getWritePtr` 要求非常量，改成 `VSFrame*` 即可。

3. 残留的 C4996（`getenv`）/ C4244 是既有告警，与本次无关。

## 文档同步

`docs/` 下约 62 处 `frame_gen.cpp:NNN` 形式的行号引用，连同 `vs-dlssg/README.md`、
`vs-dlssg/docs/engines.md`、`vs-dlssg/docs/hsr6x-measure.md`、`vs-dlssg/docs/vdlssg45-engine.md`
一起改成了新的文件 + 行号。只有 3 处仍然指向 `frame_gen.cpp`，因为它们指的正是留在薄入口里的
`configPlugin` / `registerFunction` 那几行：

- `docs/vs-fg-vulkan-feasibility.md:31`（`:73-78`，参数串）
- `docs/vs-fg-vulkan-feasibility.md:35`（`:66-72`，apiVersion 协商）
- `docs/vsdlssg-vs-vdlssg.md:19`（`:71-78`）

顺带修正了几处描述：`engines.md` 里"四个插件共用同一份 frame_gen.cpp"改为五个插件共用
`frame_gen.cpp` + `fg_*`；用 `fmUnordered` 注册的地方应指向 `fg_create.cpp`。

## 验证

- 编译：`vs-dlssg\src\build.bat` 五个 profile 全部通过（vdlssg / vxessfg / vvfg / vfsr4 / vanr），
  无 error，只有既有的 C4996 / C4244 告警。
- 运行：`vspipe -p test\mf6.vpy NUL` 成功，`Output 288 frames in 1.62 seconds (177.56 fps)`。
  48 源帧 × multi=6 = 288 帧，日志 `[vdlssg] frame N from X/X+1 slot k/5` 依次输出。
  NGX 的 `failed to load NGXCore: 126`、`snippet is using newer GPU arch 190 > 170`
  是既有现象（sm86 走代理运行时），不影响输出。

## 后续

- 五个 cpp 都在 400 行以内，`frame_gen.cpp` 只剩 79 行入口。若以后继续涨，优先从
  `fg_create.cpp` 的参数校验（可拆 `fg_params`）或 `fg_filter.cpp` 的 `getFrame` 分支继续切。
- 新增引擎只需写一个 session 类 + 在 `profiles.h` 加一组宏 + `build.bat` 加一个 profile。
