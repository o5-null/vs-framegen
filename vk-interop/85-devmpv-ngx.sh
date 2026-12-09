#!/usr/bin/env bash
# NGX creation in the mainline dev/mpv (portable PlayKit build) - the reference where DLSS-G works.
# Runs MEMC_DLSSG_NV.vpy over a short clip N times and records per run: exit code, whether the
# filter chain was built (k7sfunc prints "就绪"), whether playback finished, and any crash trace.
#
# Usage: 85-devmpv-ngx.sh [runs] [frames]
set -u
here_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" 2>/dev/null || echo .)"
[ -d "$here_dir" ] || here_dir="."
export PATH="/usr/bin:/clang64/bin:$PATH"
cd "$here_dir"
RUNS="${1:-5}"
FRAMES="${2:-8}"
MPV="E:/code/dlssg-vfi/dev/mpv/mpv.exe"
CLIP="${CLIP:-$here_dir/matrix/fmt/nv12_bt709_tv.mkv}"
LOG="results/devmpv-ngx"
mkdir -p results

for i in $(seq 1 "$RUNS"); do
  # VSScript resolves its Python from PATH; with the MSYS toolchain first it finds two candidates and
  # refuses to run, so the child gets a PATH with only the system directories.
  /usr/bin/env PATH="/c/Windows/System32:/c/Windows" FG_TRACE_CRASH=1 "$MPV" \
      --no-audio --keep-open=no --idle=no --frames="$FRAMES" --vo=null --hwdec=no \
      --vf='vapoursynth=~~/vs/MEMC_DLSSG_NV.vpy' "$CLIP" \
      --log-file="$LOG-$i.log" 2>"$LOG-$i.err"
  rc=$?
  ready=$(grep -ac "就绪" "$LOG-$i.err" 2>/dev/null || true)
  crash=$(grep -a "crash\]" "$LOG-$i.err" 2>/dev/null | head -1)
  err=$(grep -a "error:\|Error:" "$LOG-$i.err" 2>/dev/null | head -1)
  fin=$(grep -ac "finished playback" "$LOG-$i.log" 2>/dev/null || true)
  printf 'run%d rc=%-11s ready=%-2s finished=%-2s %s %s\n' "$i" "$rc" "$ready" "$fin" "$crash" "$err"
done
