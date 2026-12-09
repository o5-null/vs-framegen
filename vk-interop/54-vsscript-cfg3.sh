#!/usr/bin/env bash
set -u
CFG=/c/Users/benben/AppData/Roaming/vapoursynth/vapoursynth.toml
VALUE='["C:/msys64/clang64/bin/python.exe","C:\\msys64\\clang64\\bin\\libpython3.14.dll","1794750005"]'
# 配置查找用的是 GetModuleFileNameW 的原样路径（反斜杠、已小写），所以要补反斜杠键
add() {
  if ! grep -Fq "$1" "$CFG"; then
    printf '"%s" = %s\n' "$1" "$VALUE" >> "$CFG"
  fi
}
add 'c:\\msys64\\clang64\\lib\\python3.14\\site-packages\\vapoursynth\\libvsscript.dll'
add 'c:\\msys64\\clang64\\lib\\python3.14\\site-packages\\vapoursynth\\vsscript.dll'
cat "$CFG"
echo "== vspipe version"
/clang64/lib/python3.14/site-packages/vapoursynth/vspipe.exe --version 2>&1 | head -3
