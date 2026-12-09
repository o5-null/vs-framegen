#!/usr/bin/env bash
set -u
SP=/clang64/lib/python3.14/site-packages/vapoursynth
cd /e/code/dlssg-vfi/vk-interop/test
cat > hdr_probe.c <<'EOF'
#include <stdio.h>
#include "VapourSynth4.h"
int main(void) {
    printf("API macro %d.%d.%d\n", VAPOURSYNTH_API_MAJOR, VAPOURSYNTH_API_MINOR, VAPOURSYNTH_API_VERSION);
    printf("has residency member: %d\n", (int)(sizeof(((VSAPI*)0)->getFrameResidency) > 0));
    return 0;
}
EOF
clang -I"$SP/include" -E hdr_probe.c > /dev/null 2>&1 && echo "preprocess ok"
clang -I"$SP/include" -o hdr_probe.exe hdr_probe.c && ./hdr_probe.exe
echo "== search dirs"
clang -I"$SP/include" -E -v -x c /dev/null 2>&1 | sed -n '/search starts here/,/End of search list/p'
