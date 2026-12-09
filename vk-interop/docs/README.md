# CUDA × Vulkan 互操作资料（本地离线副本）

下载时间：2026-12-08。全部在 `work/vk-interop/docs/`（`work/` 已被 `.gitignore` 忽略，不会进仓库）。

## 文件清单

| 文件 | 大小 | 内容 |
|---|---|---|
| `vkspec.html` | 41M | **Vulkan 1.4.370 规范**单页版（含 KHR/EXT 扩展章节、外部内存、外部同步、内存模型附录） |
| `vkspec.pdf` | 29M | 同上 PDF（适合打印/阅读） |
| `vulkan-guide/` | 84 页 | **Vulkan Guide**（Khronos 官方教程型指南：内存分配、同步、队列、图像拷贝、扩展用法等） |
| `vulkan-tutorial/` | 16 页 + `mapping.txt` | **Khronos Vulkan Tutorial**（绘图流程入门；`mapping.txt` 记录平铺文件名对应原 URL） |
| `cuda-c-programming-guide.pdf` | 4.5M | CUDA C++ Programming Guide |
| `cuda-driver-api.pdf` | 2.6M | CUDA Driver API（含 External Resource Interoperability 章节） |
| `cuda-runtime-api.pdf` | 2.3M | CUDA Runtime API |
| `cuda-best-practices.pdf` | 2.3M | CUDA C++ Best Practices Guide |
| `cuda-extres-interop.html` | 114K | **External Resource Interoperability 模块单页 HTML**（可直接 grep，最常用） |
| `cuda-c-programming-guide.html` / `cuda-driver-api.html` / `cuda-runtime-api.html` / `cuda-best-practices.html` | 9–424K | 官方文档落地页（正文在多页/PDF 里，作为入口保留） |
| `*.txt`（`vkspec.txt`、`cuda-driver-api.txt` 等 5 个） | 0.2–18.3M | **PDF 的纯文本版，可直接 grep**（PyMuPDF 转换，见 `55-pdf-to-text.py`） |
| `vulkan-guide-index.html` / `vulkan-tutorial-index.html` | 30K / 1.5K | 站点入口（tutorial 那页是重定向） |

> 已用本机 Python 3.12 的 **PyMuPDF** 把 5 个 PDF 全部转成 `.txt`，可直接 `grep`，无需 poppler。
> 注意：PDF 排版会把长标识符换行拆断（例如 `cuExternalMemoryGetMapped-` + 下一行 `Buffer`），
> 某个名字搜不到时改用 HTML 副本。重新转换：`C:\software\Python312\python.exe 55-pdf-to-text.py`。

## 与本项目（vf_vsgpu / CUDA→Vulkan 零拷贝）直接相关的章节

| 我们要解决的问题 | 文档 | 检索入口 |
|---|---|---|
| CUDA 导入 Vulkan 导出的共享内存 | `cuda-extres-interop.html` | `cuImportExternalMemory`、`CUDA_EXTERNAL_MEMORY_HANDLE_DESC` |
| 把导入内存映射成可 memcpy 的数组 | 同上 | `cuExternalMemoryGetMappedMipmappedArray`、`CUexternalMemoryGetMappedBuffer` |
| Windows 句柄类型 | 同上 | `CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32`、`CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_HEAP` |
| 跨 API 时间线信号量 | 同上 | `CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_TIMELINE_SEMAPHORE_WIN32`、`cuSignalExternalSemaphoresAsync`、`cuWaitExternalSemaphoresAsync` |
| Vulkan 侧导出内存/信号量 | `vkspec.html` | `VK_KHR_external_memory_win32`、`vkGetMemoryWin32HandleKHR`、`VkExportMemoryAllocateInfo`、`VkMemoryDedicatedAllocateInfo` |
| 导入条件、独占/并发、`VK_QUEUE_FAMILY_*` | `vkspec.html` | 章节 *External Memory Handle Types*（`#memory-external-handle-types`）、`VkImportMemoryWin32HandleInfoKHR` |
| 图像/缓冲区拷贝的布局与对齐 | `vulkan-guide/image_copies.html` | `VkBufferImageCopy`、`bufferRowLength`（单位是 texel，不是字节） |
| 同步与可见性（为什么必须有 barrier/semaphore） | `vkspec.html` | *Synchronization and Cache Control*、*Appendix B: Memory Model*（`#memory-model`） |

## 常用检索命令

```bash
cd E:/code/dlssg-vfi/work/vk-interop/docs

# 纯文本版（最快，5 个 PDF 已转换）
grep -n "cuImportExternalMemory" cuda-driver-api.txt | head
grep -n "TIMELINE_SEMAPHORE_WIN32" cuda-driver-api.txt | head
grep -n "vkGetMemoryWin32HandleKHR" vkspec.txt | head

# CUDA 侧 API 说明（HTML，标识符不会被换行拆断）
grep -n "cuImportExternalMemory" cuda-extres-interop.html | head
grep -n "TIMELINE_SEMAPHORE_WIN32" cuda-extres-interop.html | head

# Vulkan 侧外部内存/句柄
grep -n "VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT" vkspec.txt | head

# Vulkan Guide 章节（已平铺）
grep -n "timeline" vulkan-guide/synchronization.html | head
```

## 版本对照

| 文档 | 版本 | 本机实际 |
|---|---|---|
| Vulkan 规范 | **1.4.370** | vulkan headers 1.4.363（我们用到的 external memory / timeline semaphore 接口早已稳定） |
| CUDA Driver API 文档 | **13.5** | CUDA Toolkit 13.2（`cuImportExternalMemory` 等签名自 10.x 起未变） |

## 已知缺口

- Vulkan Tutorial 只抓到 16 页（站点侧栏链接在 JS/深层相对路径里），绘图流程章节不全；规范与 Guide 是完整的。
- CUDA HTML 单页只有 interop 模块；其余以 PDF + 转换后的 `.txt` 形式保存。
- PDF 转出的 `.txt` 里长标识符可能被换行拆断，搜不到时用 HTML 副本。
- 规范为 “latest”（1.4.370），本机头文件是 1.4.363；若要对齐可用固定版本 URL（`specs/1.4-extensions/...` 目前不存在，Khronos 只提供 latest 与 1.3）。

## 写法规范（`style/`）

代码风格与文档书写规范的官方原文单独收在 `style/`，索引见 **`style/00-README.md`**：

| 文件 | 来源 |
|---|---|
| `style/mpv-code-formatting.md`、`style/mpv-contribute.md` | mpv `DOCS/contribute.md`（§Code formatting 摘录 + 全文） |
| `style/ffmpeg-coding-rules.md`、`style/ffmpeg-developer.texi` | FFmpeg `doc/developer.texi`（编码章节转 md + 全文） |
| `style/vulkan-docs/*.adoc` | Khronos Vulkan-Docs `styleguide.adoc` 与 `style/{introduction,naming,writing,markup,misc,vuid,extensions,revisions,scid}.adoc` |
| `style/nvidia-cuda/.clang-format`、`CONTRIBUTING.md` | NVIDIA `cuda-samples` 官方 `.clang-format` 与贡献规范 |
| `style/cpp-core-guidelines.html` | isocpp C++ Core Guidelines 单页 |

配套：`../AGENTS.md` 规定「编程前必须查阅对应规范」，并记录实测得到的硬性约束（LINEAR tiling、
dedicated allocation、timeline semaphore 句柄类型等）。
