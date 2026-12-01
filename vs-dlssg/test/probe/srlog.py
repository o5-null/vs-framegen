"""打印 dlssg_sm86.log 里匹配给定子串的原始行（用于看 sr_* 记录的完整字段）。"""
import os
import sys

LOG = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                   "..", "..", "bin", "dlss45", "dlssg_sm86", "logs", "dlssg_sm86.log")


def main():
    keys = sys.argv[1:] or ["sr_family"]
    path = LOG
    lines = open(path, encoding="utf-8", errors="replace").read().splitlines()
    hit = [l for l in lines if any(k in l for k in keys)]
    tail = int(os.environ.get("TAIL", "6"))
    for line in hit[-tail:]:
        print(line[:700])
    print(f"-- {len(hit)} matching lines")


if __name__ == "__main__":
    main()
