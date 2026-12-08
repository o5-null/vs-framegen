# CUDA × Vulkan 官方文档本地副本（2026-12-08）

为 vf_vsgpu / CUDA→Vulkan 零拷贝开发下载的官方文档，统一放在
`work/vk-interop/docs/`（`work/` 被 `.gitignore` 忽略，约 81 MB，不进仓库）。
索引与检索说明见 `work/vk-interop/docs/README.md`。

## 版本

| 文档 | 版本 | 本机对应 |
|---|---|---|
| Vulkan 规范（HTML 41M / PDF 29M） | 1.4.370 | vulkan headers 1.4.363 |
| CUDA Driver API（PDF 2.6M）+ External Resource Interoperability（HTML 114K） | 13.5 | CUDA Toolkit 13.2 |
| CUDA C++ Programming Guide（PDF 4.5M） | 13.5 | — |
| CUDA Runtime API（PDF 2.3M）/ Best Practices（PDF 2.3M） | 13.5 | — |
| Vulkan Guide（84 页 HTML，含 memory_allocation / synchronization / image_copies） | latest | — |
| Vulkan Tutorial（16 页 HTML + mapping.txt） | latest | 章节不全 |

## 与本项目直接相关的检索入口

- CUDA 导入 Vk 共享内存：`cuda-extres-interop.html` 搜 `cuImportExternalMemory`、
  `cuExternalMemoryGetMappedMipmappedArray`、`CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32`。
- 跨 API 时间线信号量：同上搜 `CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_WIN32`、
  `cuSignalExternalSemaphoresAsync` / `cuWaitExternalSemaphoresAsync`。
- Vulkan 侧导出与导入约束：`vkspec.html` 搜 `vkGetMemoryWin32HandleKHR`、
  `VkExportMemoryAllocateInfo`、`VkImportMemoryWin32HandleInfoKHR`，
  章节 *External Memory Handle Types*（`#memory-external-handle-types`）。
- 图像/缓冲拷贝的 texel 对齐（`VkBufferImageCopy.bufferRowLength` 单位）：
  `vulkan-guide/image_copies.html`。
- 同步可见性依据：`vkspec.html` 的 *Synchronization and Cache Control* 与
  *Appendix B: Memory Model*（`#memory-model`）。

## 缺口

- Khronos 只提供 `specs/latest` 与 `specs/1.3-extensions`，没有 1.4 的固定版本目录，
  因此 1.4.370 与本机 1.4.363 的差异只能靠 latest 对齐（用到的接口早已稳定）。

## 纯文本转换（可 grep）

本机没有 `pdftotext`，改用 Python 3.12（`C:\software\Python312\python.exe`）已安装的
**PyMuPDF** 转换，脚本 `work/vk-interop/55-pdf-to-text.py`：

| 输出 | 页数 | 大小 |
|---|---|---|
| `docs/vkspec.txt`（Vulkan 规范全文） | 7885 | 18.3 M |
| `docs/cuda-driver-api.txt` | 754 | 1.8 M |
| `docs/cuda-runtime-api.txt` | 662 | 1.6 M |
| `docs/cuda-c-programming-guide.txt` | 598 | 1.5 M |
| `docs/cuda-best-practices.txt` | 120 | 0.2 M |

用法：`python 55-pdf-to-text.py [--force] [文件名...]`；已有同名 `.txt` 会跳过。
已知限制：PDF 排版会把长标识符换行拆断（`cuExternalMemoryGetMapped-` + `Buffer`），
搜不到时改用 HTML 副本（`cuda-extres-interop.html`、`vkspec.html`）。

## 采集脚本

`work/vk-interop/50-fetch-docs.sh`、`51-probe-docs.sh`、`52-fetch-docs2.sh`、
`53-fetch-tutorial.sh`、`54-fetch-tutorial2.sh`（可重跑补齐/更新）。

## 写法规范（2026-12-08 追加）

除 API 规范外，写代码/写文档的风格规范也已收录到 `work/vk-interop/docs/style/`，索引 `style/00-README.md`：

- **mpv**：`DOCS/contribute.md` §Code formatting（C11/K&R、4 空格、80–100 列）与全文摘录；
- **FFmpeg**：`doc/developer.texi` 编码规范章节（`indent -i4 -kr -nut`）转为 `ffmpeg-coding-rules.md`；
- **Vulkan**：Khronos `Vulkan-Docs` 官方 `styleguide.adoc` + `style/{writing,naming,markup,vuid,...}.adoc`；
- **NVIDIA CUDA**：`cuda-samples` 官方 `.clang-format`（4 空格 / 120 列 / 指针右对齐）与 `CONTRIBUTING.md`；
- **C++**：isocpp C++ Core Guidelines 单页。

代理入口规则写在 `work/vk-interop/AGENTS.md`（`agent.md` 为指针），规定「编程前必须查阅对应规范」，
并列出实测硬性约束：CUDA 互操作图像必须 LINEAR tiling、导出内存须 dedicated、跨 API 信号量须用
`CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_WIN32`、`AVVkFrame` 的 sem/layout 契约等。

采集脚本：`work/vk-interop/56-fetch-style.sh`、`58-fetch-style2.sh`、`59-ffmpeg-style-md.py`。

