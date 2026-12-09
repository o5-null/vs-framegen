#!/usr/bin/env python3
"""把 docs/ 下的 PDF 转成可 grep 的纯文本（用 PyMuPDF，本机 Python 3.12 已装）。

用法:
    python 55-pdf-to-text.py            # 转换全部未转换的 PDF
    python 55-pdf-to-text.py --force    # 全部重转
    python 55-pdf-to-text.py vkspec.pdf # 只转指定文件
"""
import sys
import time
from pathlib import Path

try:
    import fitz  # PyMuPDF
except ImportError:
    sys.exit("缺少 PyMuPDF：python -m pip install pymupdf")

DOCS = Path(__file__).resolve().parent / "docs"


def convert(pdf: Path, force: bool = False) -> None:
    out = pdf.with_suffix(".txt")
    if out.exists() and not force:
        print(f"[skip] {out.name} ({out.stat().st_size / 1e6:.1f} MB)")
        return

    t0 = time.time()
    parts: list[str] = []
    with fitz.open(pdf) as doc:
        pages = doc.page_count
        for page in doc:
            # sort=True 让文本按阅读顺序输出（多栏排版更可靠）
            parts.append(page.get_text("text", sort=True))
    text = "\n\f\n".join(parts)
    out.write_text(text, encoding="utf-8", newline="\n")
    dt = time.time() - t0
    print(f"[ok  ] {out.name}: {pages} 页, {len(text) / 1e6:.1f} M 字符, "
          f"{out.stat().st_size / 1e6:.1f} MB, {dt:.1f}s")


def main() -> None:
    args = [a for a in sys.argv[1:]
            if a not in ("--force", "-f") and not a.startswith("-")]
    force = any(a in ("--force", "-f") for a in sys.argv[1:])

    if args:
        targets = [DOCS / a for a in args]
    else:
        targets = sorted(DOCS.glob("*.pdf"))

    if not targets:
        sys.exit(f"{DOCS} 下没有 PDF")

    for pdf in targets:
        if not pdf.exists():
            print(f"[miss] {pdf}")
            continue
        convert(pdf, force)

    print("\n=== 结果 ===")
    for txt in sorted(DOCS.glob("*.txt")):
        print(f"{txt.stat().st_size / 1e6:7.1f} MB  {txt.name}")


if __name__ == "__main__":
    main()
