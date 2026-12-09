#!/usr/bin/env python3
"""把散落在各处的测试视频用统一命名硬链接到 测试数据/media/ 下。

命名规则：
    <高度>p_<编码>_<像素格式>_<位深>bit_<色彩>_<时长>s_<来源标签>.<扩展名>

- 只用硬链接（同卷 NTFS），不复制、不改动原文件，现有脚本路径继续有效。
- 只收"稳定"素材：测试数据/、vk-interop/matrix/。子代理正在写的
  results/codecs/media、results/xfer/ 等目录不碰（它们跑完再并入）。
- 生成 manifest.csv / manifest.md 便于检索。
"""
from __future__ import annotations

import csv
import json
import os
import subprocess
import sys

ROOT = r"E:\code\dlssg-vfi"
DEST = os.path.join(ROOT, "测试数据", "media")
FFPROBE = os.path.join(ROOT, r"vk-interop\prefix\bin\ffprobe.exe")
EXTS = {".mkv", ".mp4", ".webm", ".mov", ".avi", ".ts"}
MIN_SIZE = 1024  # 小于 1KB 视为空文件/残片；FATE 的 DV 样本本身只有几 KB，不能按 MB 量级卡

# (相对路径或目录, 目标子目录, 来源标签)
SOURCES = [
    (r"测试数据", "src", "src"),
    (r"测试数据\hdr", "hdr", "hdr"),
    (r"vk-interop\matrix\fmt", "fmt", "fmt"),
    (r"vk-interop\matrix", "codec", "mtx"),
]

# 测试脚本现场生成的素材：加 --with-gen 才收录（子代理写入期间不要收，
# 避免链接到写了一半的文件）。
GEN_SOURCES = [
    (r"vk-interop\results\codecs\media", "gen", "gen"),
    (r"vk-interop\results\codecs\dv", "gen", "dovi"),
    (r"vk-interop\results\xfer\media", "gen", "gen"),
]


def probe(path: str) -> dict:
    cmd = [
        FFPROBE, "-v", "error", "-select_streams", "v:0",
        "-show_entries",
        "stream=codec_name,pix_fmt,width,height,r_frame_rate:format=duration,size",
        "-of", "json", path,
    ]
    try:
        cp = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
        if cp.returncode != 0:
            return {"_error": f"ffprobe rc={cp.returncode}: {cp.stderr.strip()[:200]}"}
        meta = json.loads(cp.stdout or "{}")
        if not (meta.get("streams") or []):
            return {"_error": "ffprobe 未返回视频流"}
        return meta
    except Exception as exc:  # noqa: BLE001
        return {"_error": str(exc)}


def res_label(w: int, h: int) -> str:
    """按宽度归到标准档（letterbox 的 1920x816 也算 1080p），
    宽度不足标准档时退回真实高度。"""
    if w >= 3800:
        return "2160p"
    if w >= 2500:
        return "1440p"
    if w >= 1900:
        return "1080p"
    if w >= 1200:
        return "720p"
    if w >= 1000:
        return "576p"
    return f"{h}p"


def color_label(path: str) -> str:
    """用 ffprobe 再取一次颜色标签，PQ/HLG 与 SDR 分开。"""
    cmd = [
        FFPROBE, "-v", "error", "-select_streams", "v:0",
        "-show_entries", "stream=color_transfer,color_primaries",
        "-of", "json", path,
    ]
    try:
        info = json.loads(subprocess.run(cmd, capture_output=True, text=True,
                                         timeout=60).stdout or "{}")
        st = (info.get("streams") or [{}])[0]
        trc = (st.get("color_transfer") or "").lower()
        prim = (st.get("color_primaries") or "").lower()
        if "2084" in trc or "pq" in trc:
            return "pq"
        if "hlg" in trc or "67" in trc:
            return "hlg"
        if not trc or trc == "unknown":
            return "unknown"
        if "2020" in prim:
            return "bt2020"
        return "sdr"
    except Exception:  # noqa: BLE001
        return "unknown"


def head_hash(path: str) -> str:
    """取前 4MB + 文件大小做去重指纹（大文件全量哈希太慢）。"""
    import hashlib
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        h.update(fh.read(4 << 20))
    h.update(str(os.path.getsize(path)).encode())
    return h.hexdigest()[:16]


def mismatch_note(stem: str, pix: str) -> str:
    """原文件名里写的像素格式与实测不符时给出提示（考虑容器内等价表示）。"""
    equiv = {
        "p010": {"yuv420p10le"},
        "nv12": {"yuv420p", "yuvj420p"},
        "yuv444p": {"yuv444p"},
        "yuv422p": {"yuv422p"},
        "gbrp": {"gbrp", "gbrp10le"},
        "bgra": {"bgra"},
        "rgba": {"rgba"},
    }
    tokens = ["gbrp", "bgr0", "rgba", "bgra", "yuv444p", "yuv422p", "nv12", "p010"]
    low, pl = stem.lower(), pix.lower()
    for t in tokens:
        if t in low:
            ok = equiv.get(t, {t})
            if pl not in ok:
                return f"文件名标 {t}，实测 {pix}"
    if "pc" in low and "yuvj" in pl:
        return "全范围（yuvj420p），非 limited"
    return ""


def build_name(path: str, meta: dict, tag: str) -> str:
    st = (meta.get("streams") or [{}])[0]
    fmt = meta.get("format") or {}
    codec = st.get("codec_name") or "unk"
    pix = (st.get("pix_fmt") or "unk").replace("le", "").replace("be", "")
    w, h = int(st.get("width") or 0), int(st.get("height") or 0)
    bits = "10" if ("10" in pix or "p010" in pix) else ("12" if "12" in pix else "8")
    try:
        dur = float(fmt.get("duration") or 0)
    except ValueError:
        dur = 0
    dur_s = f"{dur:.0f}" if dur >= 1 else "0"
    color = color_label(path)
    # 源素材标签更具体：用文件名主干压缩成短标识
    stem = os.path.splitext(os.path.basename(path))[0]
    short = stem.replace(" ", "").replace("《", "").replace("》", "").replace("：", "")
    short = short.replace("「", "").replace("」", "").replace("，", "")
    if len(short) > 24:
        short = short[:24]
    parts = [res_label(w, h), codec, pix, f"{bits}bit", color,
             f"{dur_s}s", tag, short]
    name = "_".join(p for p in parts if p)
    name = name.replace("__", "_").strip("_")
    ext = os.path.splitext(path)[1].lower()
    return name + ext


def selected_gen() -> list:
    """--with-gen 收录全部生成目录；--gen=xfer,codecs 只收指定关键字。"""
    if "--with-gen" in sys.argv:
        return GEN_SOURCES
    for a in sys.argv:
        if a.startswith("--gen="):
            keys = [k.strip() for k in a.split("=", 1)[1].split(",") if k.strip()]
            return [g for g in GEN_SOURCES if any(k in g[0] for k in keys)]
    return []


def main() -> int:
    os.makedirs(DEST, exist_ok=True)
    if "--clean" in sys.argv:
        # 只删上一次 manifest 里记录过的文件（都是本脚本建立的硬链接/副本），
        # 不用 nlink 判断：生成方重写源文件后，旧链接会变成 nlink=1 的孤立副本。
        removed = 0
        man = os.path.join(DEST, "manifest.csv")
        if os.path.isfile(man):
            with open(man, encoding="utf-8-sig") as fh:
                for row in csv.DictReader(fh):
                    p = os.path.join(DEST, row["name"])
                    if os.path.isfile(p):
                        os.remove(p)
                        removed += 1
        print(f"cleaned {removed} files from previous manifest")
    rows, skipped, empty = [], [], []
    seen = {}
    seen_hash = {}

    for rel, sub, tag in (SOURCES + selected_gen()):
        base = os.path.join(ROOT, rel)
        files = []
        if os.path.isdir(base):
            for f in sorted(os.listdir(base)):
                p = os.path.join(base, f)
                if os.path.isfile(p) and os.path.splitext(f)[1].lower() in EXTS:
                    files.append(p)
        for src in files:
            size = os.path.getsize(src)
            if size < MIN_SIZE:
                empty.append(src)
                continue
            meta = probe(src)
            if meta.get("_error"):
                skipped.append((src, meta["_error"]))
                continue
            name = build_name(src, meta, tag)
            if name in seen:
                stem, ext = os.path.splitext(name)
                n = 2
                while f"{stem}-{n}{ext}" in seen:
                    n += 1
                name = f"{stem}-{n}{ext}"
            seen[name] = src
            dst = os.path.join(DEST, sub, name)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            if os.path.exists(dst):
                if os.path.getsize(dst) == size:
                    state = "exists"
                else:
                    stem, ext = os.path.splitext(dst)
                    n = 2
                    while os.path.exists(f"{stem}-{n}{ext}"):
                        n += 1
                    dst = f"{stem}-{n}{ext}"
                    os.link(src, dst)
                    state = "linked"
            else:
                try:
                    os.link(src, dst)  # 同卷硬链接：不占空间、不改原文件
                    state = "linked"
                except OSError:
                    import shutil
                    shutil.copy2(src, dst)
                    state = "copied"
            st = (meta.get("streams") or [{}])[0]
            hh = head_hash(src)
            dup_of = seen_hash.get(hh, "")
            seen_hash.setdefault(hh, os.path.relpath(dst, DEST))
            rows.append({
                "name": os.path.relpath(dst, DEST),
                "state": state,
                "size_mb": round(size / 1048576, 1),
                "codec": st.get("codec_name", ""),
                "pix_fmt": st.get("pix_fmt", ""),
                "w": st.get("width", ""),
                "h": st.get("height", ""),
                "fps": st.get("r_frame_rate", ""),
                "duration_s": (meta.get("format") or {}).get("duration", ""),
                "color": color_label(src),
                "source": os.path.relpath(src, ROOT),
                "dup_of": dup_of,
                "note": mismatch_note(os.path.splitext(os.path.basename(src))[0],
                                      st.get("pix_fmt") or ""),
            })

    csv_path = os.path.join(DEST, "manifest.csv")
    with open(csv_path, "w", newline="", encoding="utf-8-sig") as fh:
        w = csv.DictWriter(fh, fieldnames=list(rows[0].keys()) if rows else ["name"])
        w.writeheader()
        w.writerows(rows)

    md_path = os.path.join(DEST, "manifest.md")
    with open(md_path, "w", encoding="utf-8") as fh:
        fh.write("# 测试素材索引\n\n")
        fh.write("统一命名：`<高度>p_<编码>_<像素格式>_<位深>bit_<色彩>_<时长>s_<来源>_<原名>.ext`\n\n")
        fh.write("硬链接到本目录，原路径仍可用。\n\n")
        fh.write("| 文件 | 大小MB | 编码 | 像素格式 | 分辨率 | fps | 时长s | 色彩 | 备注 | 来源 |\n")
        fh.write("|---|---|---|---|---|---|---|---|---|---|\n")
        for r in rows:
            note = r["note"] or ("与 `%s` 内容相同" % r["dup_of"] if r["dup_of"] else "")
            fh.write("| {name} | {size_mb} | {codec} | {pix_fmt} | {w}x{h} | {fps} | {duration_s} | "
                     "{color} | {note2} | {source} |\n".format(note2=note, **r))
        if empty:
            fh.write("\n## 空文件/残片（未链接）\n\n")
            for p in empty:
                fh.write(f"- `{os.path.relpath(p, ROOT)}`\n")

    print(f"linked={sum(1 for r in rows if r['state']=='linked')} "
          f"copied={sum(1 for r in rows if r['state']=='copied')} "
          f"exists={sum(1 for r in rows if r['state']=='exists')} "
          f"empty={len(empty)} failed={len(skipped)}")
    for src, err in skipped:
        print("FAIL", src, err)
    return 0


if __name__ == "__main__":
    sys.exit(main())
