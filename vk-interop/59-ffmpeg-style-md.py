#!/usr/bin/env python3
"""从 ffmpeg doc/developer.texi 抽出编码规范章节，做轻量 texi 标记清理后存为 md。

用法: python 59-ffmpeg-style-md.py <developer.texi> <out.md>
只提取 Code formatting / Comments / Naming / Miscellaneous / Code behaviour 五节。
"""
import re
import sys

src, dst = sys.argv[1], sys.argv[2]
lines = open(src, encoding="utf-8", errors="replace").read().splitlines()

start = next(i for i, l in enumerate(lines) if l.startswith("@section Code formatting"))
end = next(i for i, l in enumerate(lines) if l.startswith("@section Patches"))
body = lines[start:end]

out = ["# FFmpeg 编码规范（摘自 doc/developer.texi，原文摘录）", ""]
for line in body:
    if line.startswith("@section"):
        out.append("\n## " + line[len("@section "):].strip())
        continue
    if line.startswith("@subsection"):
        out.append("\n### " + line[len("@subsection "):].strip())
        continue
    # 轻量清理：@code{} / @file{} / @option{} -> `x`，@item -> -，@* -> 换行
    line = re.sub(r"@(code|file|option|command|var|env)\{([^{}]*)\}", r"`\2`", line)
    line = re.sub(r"@(item|itemx)\s*", "- ", line)
    line = line.replace("@*", "")
    line = re.sub(r"@(section|subsection|chapter|anchor)\{[^}]*\}", "", line)
    line = re.sub(r"@[a-zA-Z]+(\{[^{}]*\})?", lambda m: m.group(0) if m.group(0).startswith("@{") else "", line)
    out.append(line.rstrip())

text = "\n".join(out)
text = re.sub(r"\n{3,}", "\n\n", text)
open(dst, "w", encoding="utf-8").write(text + "\n")
print(f"写入 {dst}: {len(text)} 字符, {text.count(chr(10))} 行")
