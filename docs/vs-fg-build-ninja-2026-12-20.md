# vs-fg 构建改为 CMake + Ninja（2026-12-20）

## 结论

`vs-fg\src\build.bat` 默认改为 CMake + Ninja 多线程/增量构建，对外接口不变（无参一次编全部、
环境变量覆盖路径、`build_dev.py` / `mpv_playkit_build.py x` 无需改动），并新增
`build.bat <目标...>` 只编指定目标。

- 全量 9 目标（8 DLL + sront）+ 2 个 cubin：21.6s（24 逻辑核，原 cl 单命令串行约 2 分钟级）
- 无改动二次构建：2.3s（`ninja: no work to do`）
- 9 个 DLL 均通过 R82 核心 `LoadPlugin` 冒烟
- 提交：`be6a6fa build(vs-fg): switch build.bat to CMake+Ninja parallel incremental build`

## 改了哪些文件

- `vs-fg\src\CMakeLists.txt`（新增）：9 个 target（vdlssg / vxessfg / vvfg / vfsr4 / vanr /
  vanrvk / vflyhigh / vlsfg / sront）及 CPU/GPU 分支源清单、编译/链接选项、nvcc cubin 自定义命令；
  路径参数 `NGX_SDK`/`VS_INCLUDE`/`VS_R82_INCLUDE`/`VULKAN_SDK`/`CUDA_PATH` 由 build.bat 以 `-D` 传入。
- `vs-fg\src\build.bat`：改为薄壳（`vcvars64` → `cmake -G Ninja` → `cmake --build --parallel`），
  构建树在 `vs-fg\obj\ninja`（已忽略），产物仍落 `vs-fg\bin`。
- `vs-fg\AGENTS.md`、`docs\architecture.md`、根 `AGENT.md`：同步构建说明与新增 TU 的维护位置。

## 关键点 / 坑

- GPU 驻留分支判定与原脚本一致：`VS_R82_INCLUDE\VSVulkan4.h` + `CUDA_PATH` 的 `cuda.h`/`nvcc.exe`
  都在才启用 `FG_RESIDENT_BUILD`；`vxessfg` 复用 `dlssg_kernels.cubin`。
- `vxessfg` 的 CPU 分支源清单比 GPU 分支少 `ngx_lease.cpp`/`sr_session.cpp`/`sr_ini.cpp`，按原脚本保留。
- CMake 的 `RUNTIME_OUTPUT_DIRECTORY` 与 `ARCHIVE_OUTPUT_DIRECTORY` 都设到 `vs-fg\bin`，保持
  DLL/.lib/.exp 同目录。
- bat 必须保持 CRLF（cmd 解析 LF 会出问题）。

## 未决

- 前序阶段 3（统一 CPU/GPU 滤镜调度框架）未开始，仍是后续工作。
