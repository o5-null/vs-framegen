"""全局配置：路径探测（Python / ffmpeg / nsys / 测试数据 / 测试包）。

只依赖标准库，避免每次启动 CLI 都导入 numpy/cv2。
环境变量可覆盖：VFI_DATA_DIR / VFI_PY_VS / VFI_PY_BENCH / VFI_FFMPEG /
VFI_FFMPEG_VS / VFI_NSYS / VFI_NVIDIA_SMI / VFI_OUT_DIR。
"""
from __future__ import annotations

import functools
import os
import shutil
import subprocess
from dataclasses import dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

NOTES = {
    "python_vs": "带 VapourSynth R82 的 Python（.venv）",
    "python_bench": "带 numpy / cv2 / matplotlib 的 Python（跑 bench 既有脚本）",
    "ffmpeg": "带 libvmaf 滤镜的 ffmpeg（vmaf / ssim / psnr）",
    "ffmpeg_vs": "vk-interop/prefix 的 ffmpeg（perf_ab / perf_fmt 解码）",
    "nsys": "Nsight Systems",
    "nvidia_smi": "NVIDIA 驱动自带的 nvidia-smi",
}


def _probe_python(exe, modules) -> bool:
    """用 -c 探测某个 python 是否装了全部模块。"""
    try:
        code = "import importlib.util as u,sys;sys.exit(0 if all(u.find_spec(m) for m in sys.argv[1:]) else 1)"
        r = subprocess.run([str(exe), "-c", code, *modules], capture_output=True, timeout=15)
        return r.returncode == 0
    except Exception:
        return False


def _probe_ffmpeg(exe, filter_name) -> bool:
    try:
        r = subprocess.run([str(exe), "-hide_banner", "-filters"], capture_output=True, text=True, errors="replace", timeout=15)
        return f" {filter_name} " in r.stdout
    except Exception:
        return False


def _first_valid(candidates, checker):
    for cand in candidates:
        if cand and Path(cand).exists() and checker(cand):
            return str(Path(cand))
    return None


def _find_ffmpeg(prefix_dir: Path, need_vmaf: bool):
    cands = [os.environ.get("VFI_FFMPEG_VS" if not need_vmaf else "VFI_FFMPEG"),
             str(prefix_dir / "bin" / "ffmpeg.exe"),
             shutil.which("ffmpeg")]
    return _first_valid(cands, (lambda e: _probe_ffmpeg(e, "libvmaf")) if need_vmaf else (lambda e: Path(e).exists()))


def _find_nsys():
    if os.environ.get("VFI_NSYS"):
        return os.environ["VFI_NSYS"]
    w = shutil.which("nsys")
    if w:
        return w
    for base in (Path(r"C:\Program Files\NVIDIA Corporation"), Path(r"C:\Program Files\NVIDIA Corporation\Nsight Systems")):
        if base.exists():
            hits = sorted(base.glob("Nsight Systems*/nsys.exe")) + sorted(base.glob("nsys.exe"))
            if hits:
                return str(hits[-1])
    return None


@dataclass
class Settings:
    root: Path
    data_dir: Path
    python_vs: str | None
    python_bench: str | None
    ffmpeg: str | None
    ffmpeg_vs: str | None
    nsys: str | None
    nvidia_smi: str | None
    plugins_dir: Path
    prefix: Path
    out_dir: Path
    clips: dict = field(default_factory=dict)
    packages: dict = field(default_factory=dict)

    def clip(self, name: str) -> Path:
        if name in self.clips:
            return self.clips[name]
        p = Path(name)
        if p.exists():
            return p
        raise FileNotFoundError(f"未知测试片 {name}（可选：{', '.join(self.clips)}）")

    def package(self, name: str = "dev") -> Path:
        if name not in self.packages:
            raise KeyError(f"未知测试包 {name}（可选：{', '.join(self.packages)}）")
        p = self.packages[name]
        if not p.exists():
            raise FileNotFoundError(f"测试包不存在：{p}")
        return p

    def env_report(self) -> dict:
        def mark(v):
            return v if v else "missing"
        return {
            "python_vs": mark(self.python_vs), "python_bench": mark(self.python_bench),
            "ffmpeg": mark(self.ffmpeg), "ffmpeg_vs": mark(self.ffmpeg_vs),
            "nsys": mark(self.nsys), "nvidia_smi": mark(self.nvidia_smi),
            "plugins_dir": str(self.plugins_dir), "plugins_dir_exists": self.plugins_dir.exists(),
            "data_dir": str(self.data_dir), "data_dir_exists": self.data_dir.exists(),
        }


@functools.lru_cache(maxsize=1)
def get_settings() -> Settings:
    data_dir = Path(os.environ.get("VFI_DATA_DIR", str(ROOT / "测试数据")))
    prefix = ROOT / "vk-interop" / "prefix"

    py_vs = _first_valid(
        [os.environ.get("VFI_PY_VS"), ROOT / ".venv" / "Scripts" / "python.exe",
         r"C:\software\Python312\python.exe"],
        lambda e: _probe_python(e, ["vapoursynth"]),
    )
    py_bench = _first_valid(
        [os.environ.get("VFI_PY_BENCH"), r"E:\code\VFI\.venv\Scripts\python.exe",
         r"C:\software\Python312\python.exe", ROOT / ".venv" / "Scripts" / "python.exe"],
        lambda e: _probe_python(e, ["numpy", "cv2", "matplotlib"]),
    )
    ffmpeg = _find_ffmpeg(prefix, need_vmaf=True)
    ffmpeg_vs = _find_ffmpeg(prefix, need_vmaf=False)
    nsys = _find_nsys()
    smi = _first_valid([os.environ.get("VFI_NVIDIA_SMI"), r"C:\Windows\System32\nvidia-smi.exe", shutil.which("nvidia-smi")],
                       lambda e: Path(e).exists())

    clips = {}
    for key, fname in {
        "720p": "阿哈角色PV 720p.mkv",
        "1080p": "阿哈角色PV 1080p.mkv",
        "2k": "阿哈角色PV 2k.mkv",
        "4k": "阿哈角色PV 4k.mkv",
    }.items():
        p = data_dir / fname
        if p.exists():
            clips[key] = p
    codec_dir = data_dir / "media" / "codec"
    default_ab = codec_dir / "1080p_h264_yuv420p_8bit_sdr_6s_mtx_h264_1080p.mkv"
    if default_ab.exists():
        clips["perf_ab"] = default_ab
    elif codec_dir.exists():
        mkvs = sorted(codec_dir.glob("*.mkv"))
        if mkvs:
            clips["perf_ab"] = mkvs[0]

    packages = {
        "dev": ROOT / "dev" / "mpv",
        "resident": ROOT / "vk-interop" / "dev" / "mpv-playkit-resident",
    }
    out_dir = Path(os.environ.get("VFI_OUT_DIR", str(ROOT / "bench" / "out")))
    return Settings(
        root=ROOT, data_dir=data_dir,
        python_vs=py_vs, python_bench=py_bench, ffmpeg=ffmpeg, ffmpeg_vs=ffmpeg_vs,
        nsys=nsys, nvidia_smi=smi,
        plugins_dir=ROOT / "vs-fg" / "bin", prefix=prefix, out_dir=out_dir,
        clips=clips, packages=packages,
    )
