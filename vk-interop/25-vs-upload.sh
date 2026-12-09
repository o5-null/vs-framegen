#!/usr/bin/env bash
set -u
echo "== Upload refs in vsscript82"
grep -in 'Upload\|sgf' /tmp/vss4r82.h | head -20
echo "== Upload refs in core header"
grep -in 'Upload\|GPUDownload\|import' /tmp/vs4r82.h | head -20
echo "== upload/import refs in vulkan header"
grep -in 'import\|Upload' /tmp/vsvk82.h | head -25
