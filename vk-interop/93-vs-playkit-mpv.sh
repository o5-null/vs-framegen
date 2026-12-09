#!/usr/bin/env bash
# 对比：我们的 interop 分支 vs playkit-pre 实际使用的 mpv（o5-null/mpv master d3483006a）
cd /e/code/dlssg-vfi/vk-interop/mpv-src || exit 1

echo "===== playkit mpv 是否含三个 PR 的关键提交 ====="
for c in 01ffc5faf cdfa1a60a ce87c2ffa 72d912de0 4d171211a 229947492 2e72ab7ab; do
  if git merge-base --is-ancestor "$c" o5/master 2>/dev/null; then echo "$c IN playkit mpv"; else echo "$c NOT in playkit mpv"; fi
done

echo
echo "===== 我们的 interop 分支独有、playkit mpv 没有的提交 ====="
git log --oneline o5/master..HEAD --no-merges | cat

echo
echo "===== playkit mpv 独有、我们没有的提交（最近 40 条） ====="
git log --oneline HEAD..o5/master --no-merges | head -40

echo
echo "===== playkit mpv 是否含 VS GPU 相关文件改动 ====="
git diff --stat o5/master HEAD -- video/filter/vf_vapoursynth.c | tail -2
git log --oneline o5/master -3 -- video/filter/vf_vapoursynth.c | cat
