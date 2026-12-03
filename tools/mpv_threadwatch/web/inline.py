"""把 web/ 下的分模块前端拼成一份可内联的源码。

为什么不用 ES module：导出的 HTML 要能 `file://` 双击打开，而 file:// 下
`import` 会被同源策略拦掉。所以每个模块都是 IIFE、挂在 `window.TW` 上，
这里只负责按 MANIFEST 的顺序把它们拼起来 —— 行为等价于一个 `<script>`。
"""

import os

HERE = os.path.dirname(os.path.abspath(__file__))
MANIFEST = os.path.join(HERE, "MANIFEST")


def files():
    """拼接顺序：MANIFEST 每行一个文件，允许 # 注释与空行。"""
    if not os.path.exists(MANIFEST):
        raise RuntimeError("找不到渲染模块清单 %s" % MANIFEST)
    out = []
    with open(MANIFEST, "r", encoding="utf-8") as f:
        for line in f:
            name = line.strip()
            if not name or name.startswith("#"):
                continue
            out.append(os.path.join(HERE, name))
    return out


def scripts():
    """所有模块的源码，拼成一段可直接放进 <script> 的文本。

    模块之间补 `;`：IIFE 结尾漏分号时不会把下一个模块的 `(function...`
    接成调用表达式。
    """
    parts = []
    for path in files():
        try:
            with open(path, "r", encoding="utf-8") as f:
                parts.append(f.read())
        except OSError as e:
            # 缺模块必须立刻失败：静默跳过会导出一个少了画法模块的页面
            raise RuntimeError("读不到渲染模块 %s：%s" % (path, e))
    return "\n;\n".join(parts)
