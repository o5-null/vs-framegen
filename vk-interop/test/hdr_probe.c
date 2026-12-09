#include <stdio.h>
#include "VapourSynth4.h"
int main(void) {
    printf("API macro %d.%d.%d\n", VAPOURSYNTH_API_MAJOR, VAPOURSYNTH_API_MINOR, VAPOURSYNTH_API_VERSION);
    printf("has residency member: %d\n", (int)(sizeof(((VSAPI*)0)->getFrameResidency) > 0));
    return 0;
}
