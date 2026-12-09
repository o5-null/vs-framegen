#!/usr/bin/env bash
cd /e/code/dlssg-vfi/vk-interop || exit 1
echo "===== mpv: 我们 fork 相对 master 的提交 ====="
git -C mpv-src log --oneline origin/master..HEAD | cat
echo
echo "===== mpv 分支列表 ====="
git -C mpv-src branch -vv | head -5
