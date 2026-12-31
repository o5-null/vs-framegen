# k7sfunc：framegen 按引擎注册子函数（`k7f.framegen.<引擎>()`）

日期：2026-12-31
状态：完成，静态/导入检查通过；k7sfunc 仓库本地提交，**未 push**。

## 需求

原先 vpy 模板统一调 `k7f.FRAMEGEN_VPY(..., engine="vdlssg", ...)`，所有引擎共用一个扁平签名；
希望改成每个补帧引擎在 `k7f.framegen` 下注册一个专用子函数（`k7f.framegen.vfg()` 这样），
方便每个引擎只暴露自己的参数。

## 改动

### `k7sfunc/src/k7sfunc/mod_vpy_framegen.py`（新增）

- `_FramegenNamespace`：`register(name, engine)` 装饰器把子函数挂到 `framegen.<name>`，并按
  引擎命名空间记入 `_by_engine`；提供 `get(engine)` / `[]` / `in` / `iter` / `len` / `engines()`。
- 注册 8 个引擎子函数（签名 = 公共参数 + 该引擎 `FRAMEGEN_VPY_OPTIONS` 参数，内部转给
  `FRAMEGEN_VPY(engine=...)`）：

| 子函数 | 引擎命名空间 |
| --- | --- |
| `framegen.dlssg` | `vdlssg` |
| `framegen.xessfg` | `vxessfg` |
| `framegen.vfg` | `vvfg` |
| `framegen.fsr4` | `vfsr4` |
| `framegen.anr` | `vanr` |
| `framegen.flyhigh` | `vflyhigh` |
| `framegen.lsfg` | `vlsfg` |
| `framegen.aji` | `vaji` |

- 导入末尾校验 `FRAMEGEN_ENGINES` 全部已注册，漏注册直接 `RuntimeError`。
- `FRAMEGEN_VPY` 保留原样（仍可显式调用，但要求给 `engine=`）。

### 其它文件

- `src/k7sfunc/__init__.py`：导出 `framegen`（`from .mod_vpy_framegen import *`）。
- `src/k7sfunc/mod_vpy.py`：更新 `FRAMEGEN_VPY` docstring 示例为 `k7f.framegen.vfg(...)`。
- `mpv/portable_config/vs/MEMC_*.vpy`（9 个模板）：改为 `k7f.framegen.<引擎>(...)`，去掉 `engine=`。
- `mpv/portable_config/vs/MIX_AJI.vpy`：面板动态选引擎改为 `k7f.framegen.get(framegen)` 派发，
  按引擎只传其支持的参数；增加 `framegen not in k7f.framegen` 校验。
- `utils/gpu_resident_check.py`：改为 `k7f.framegen.vfg(...)` / `k7f.framegen.get(engine)(...)`。
- `AGENTS.md` / `FORK.md`：同步新命名空间与示例。

## 验证

- `.venv\Scripts\python.exe -m py_compile` 三个模块 → `PY_OK`；所有 `.vpy` AST 解析 → `VPY_AST_OK`。
- 导入 `k7sfunc`：`framegen.engines()` 为 8 个引擎，8 个子函数均可调用。
- 子函数签名与 `FRAMEGEN_VPY_OPTIONS[engine]` 逐项比对：仅 `fsr4` 多一个 `multi`（预期）。
- 所有模板 `k7f.framegen.<fn>(...)` 关键字与对应签名比对 → `TEMPLATE_KW_OK`。
