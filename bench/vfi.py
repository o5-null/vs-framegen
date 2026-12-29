#!/usr/bin/env python3
"""vfi-bench 统一测试框架入口。

用法示例：
    python bench/vfi.py inventory
    python bench/vfi.py throughput --mode both --tag smoke
    python bench/vfi.py quality --mode synth --synth-engines vvfg
    python bench/vfi.py accuracy --mode determinism --engine vvfg
    python bench/vfi.py analysis --action gpu-sample -- <command>
    python bench/vfi.py benchmark --what status
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from vfi_bench.cli import main  # noqa: E402

if __name__ == "__main__":
    sys.exit(main())
