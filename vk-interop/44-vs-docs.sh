#!/usr/bin/env bash
set -u
D=/e/code/dlssg-vfi/vk-interop
for f in gpufilters.rst functions/video/gpuupload_gpudownload.rst functions/video/gpuboxblur.rst; do
  name=$(echo "$f" | tr '/' '_')
  curl -sL "https://raw.githubusercontent.com/vapoursynth/vapoursynth/R82/doc/$f" -o "$D/vsdoc-$name"
  echo "== $f ($(wc -c < "$D/vsdoc-$name") bytes)"
done
