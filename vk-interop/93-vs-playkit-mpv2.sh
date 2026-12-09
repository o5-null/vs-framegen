#!/usr/bin/env bash
cd /e/code/dlssg-vfi/vk-interop/mpv-src || exit 1
check() {
  if git merge-base --is-ancestor "$1" o5/master; then echo "$1 IN playkit"; else echo "$1 NOT"; fi
}
check 72d912de0
check 4d171211a
check 229947492
check 1333ae956
echo "--- our-only count ---"
git rev-list --count o5/master..HEAD
echo "--- playkit-only count ---"
git rev-list --count HEAD..o5/master
