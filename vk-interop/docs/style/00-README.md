# 写法规范索引（work/vk-interop/docs/style）

本目录存放**写代码/写文档时必须对照的官方规范原文**。所有文件均为官方发布内容的本地副本，
只做了格式转换（texi→md、PDF→txt），规则本身未改。

## 一、按代码层选规范

| 你正在改的代码 | 先读 | 硬要点 |
|---|---|---|
| `work/vk-interop/mpv-src/video/filter/*.c` | `mpv-code-formatting.md`（摘自 `mpv-contribute.md` §Code formatting） | C11 + K&R；4 空格、禁 tab；80 列软限、100 列硬限；if/for 体超过 1 行必须加花括号；有 else 时两支都加 |
| `work/vk-interop/ffmpeg-src/**`（补丁） | `ffmpeg-coding-rules.md`（`ffmpeg-developer.texi` 摘录）、`ffmpeg-developer.texi` 全文 | `indent -i4 -kr -nut`；4 空格无 tab；不混入纯格式改动；公共 API 需 ABI 兼容 |
| Vulkan API 调用 / 结构体字段 / 扩展名 | `../vkspec.txt`（1.4.370 全文） | 字段与扩展名一律以规范为准；`VkPhysicalDeviceVulkan12Features` 等特性必须显式启用；`pNext` 链顺序有意义 |
| Vulkan 文档、注释、变更条目 | `vulkan-docs/styleguide.adoc` + `vulkan-docs/writing.adoc`、`naming.adoc`、`markup.adoc`、`vuid.adoc` | 术语首字母大小写、代码格式（`monospace`）、VUID 写法、扩展命名规则 |
| CUDA Driver / Runtime API | `../cuda-driver-api.txt`、`../cuda-runtime-api.txt`；interop 章节 = **External Resource Interoperability** | 句柄类型枚举、导入/映射的尺寸与 offset 语义、`cuMemcpy2D` 的 pitch 单位是字节 |
| CUDA / C++ 代码（vs-dlssg 插件、.cu） | `nvidia-cuda/.clang-format`（NVIDIA cuda-samples 官方格式配置） | 4 空格、禁 tab、120 列、`BreakBeforeBraces: Custom`、指针右对齐、include 分组排序 |
| C++ 语言级写法（RAII、所有权、接口） | `cpp-core-guidelines.html`（isocpp 官方单页） | 仅作语言层参考；与项目既有风格冲突时以项目为准 |

## 二、检索方式（不要整份通读）

规范体量：`vkspec.txt` 7885 页 / 18 MB，`cuda-driver-api.txt` 754 页。用 grep 定位到章节后只读局部：

```bash
cd work/vk-interop/docs
grep -n -C2 'cuImportExternalMemory' cuda-driver-api.txt
grep -n -C2 'CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC' cuda-driver-api.txt
grep -n 'VkExternalMemoryImageCreateInfo'       vkspec.txt | head
grep -n 'VkImageCreateInfo.*tiling\|VK_IMAGE_TILING_LINEAR' vkspec.txt | head
grep -n 'External Resource Interoperability'    cuda-driver-api.txt
```

- PDF 换行会把长标识符拆断（如 `cuExternalMemoryGetMapped-` + `Buffer`）；grep 不到时改用
  `../cuda-extres-interop.html` 或 `../vkspec.html`。
- 章节定位：Vulkan 用 “Chapter N.” 标题行；CUDA 用 “3.x External Resource Interoperability” 标题行。

## 三、当前 harness 的硬性约束（由实测得出，写代码时必须遵守）

这些不是风格偏好，是踩过的坑；出处见 `AGENTS.md` 第 3 节。

1. 导出给 CUDA 的 VkImage 必须是 `VK_IMAGE_TILING_LINEAR`：CUDA 把导入内存当**线性**数组，
   `OPTIMAL` 图直接 `cuMemcpy2D` 写入是错的（实测 `rc=208 resource already mapped` / 内容不可信）。
2. 导出内存必须 `VkMemoryDedicatedAllocateInfo` 独占分配，才能取到可被 CUDA map 的 NT 句柄。
3. 跨 API 时间线信号量在 CUDA 侧只认
   `CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_WIN32`（枚举值 10）；
   `OPAQUE_WIN32` 会返回 `CUDA_ERROR_INVALID_VALUE`。CUDA 13 的 signal 用 `params.fence.value`。
4. `AVVkFrame` 的 `sem[]`/`sem_value[]`/`layout[]`/`access[]` 是消费方契约：每次提交都要等待并递增；
   图像在被 VO 使用期间不得重写（先等 `sem_value + 1`）。
5. ffmpeg Vulkan 帧池的 `AV_VK_FRAME_FLAG_DISABLE_MULTIPLANE`
   （`hwcontext_vulkan.h:163`，注释 “required to export/import images from CUDA”）是 CUDA 互操作的前提之一；
   默认 NV12 会建成单张 multiplane 图。

## 四、文件清单

| 文件 | 来源 | 大小 |
|---|---|---|
| `mpv-contribute.md` | mpv `DOCS/contribute.md` 全文 | 14 KB |
| `mpv-code-formatting.md` | 上者 §Code formatting 摘录 | 2 KB |
| `ffmpeg-developer.texi` | FFmpeg `doc/developer.texi` 全文 | 45 KB |
| `ffmpeg-coding-rules.md` | 上者编码章节转 md | 9 KB |
| `vulkan-docs/styleguide.adoc` | Khronos Vulkan-Docs `styleguide.adoc` | 1.2 KB |
| `vulkan-docs/writing.adoc` | Khronos 写法规范（术语、代码格式、措辞） | 52 KB |
| `vulkan-docs/naming.adoc` | Vulkan 命名规则 | 21 KB |
| `vulkan-docs/markup.adoc` | asciidoc 标记规范 | 46 KB |
| `vulkan-docs/{introduction,misc,vuid,extensions,revisions,scid}.adoc` | 其余分册 | 合计 83 KB |
| `nvidia-cuda/.clang-format` | NVIDIA cuda-samples 官方格式配置 | 1.3 KB |
| `nvidia-cuda/CONTRIBUTING.md` | NVIDIA cuda-samples 贡献规范 | 3.8 KB |
| `cpp-core-guidelines.html` | isocpp C++ Core Guidelines 单页 | 1.2 MB |

采集脚本：`../../56-fetch-style.sh`、`../../58-fetch-style2.sh`（Vulkan/NVIDIA），
`../../59-ffmpeg-style-md.py`（texi→md）。全部位于 `work/`（已 gitignore），不入库。
