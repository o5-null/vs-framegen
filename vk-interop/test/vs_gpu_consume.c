#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#define VS_USE_LATEST_API
#define VSSCRIPT_USE_LATEST_API
#include "VSScript4.h"
#include "VapourSynth4.h"

/* 没有导入库，全部按符号名装载；头文件打开最新 API 才有 GPU 驻留相关接口 */
#define PKG "C:\\msys64\\clang64\\lib\\python3.14\\site-packages\\vapoursynth\\"

typedef const VSAPI *(VS_CC *GetVSAPIFn)(int);
typedef const VSSCRIPTAPI *(VS_CC *GetVSSAPIFn)(int);
typedef const char *(VS_CC *LastErrFn)(void);
typedef int (VS_CC *InitFn)(void);
typedef void (VS_CC *FinalizeFn)(void);

static HANDLE gEv;
static const VSFrame *gFrame = NULL;
static char gErr[512];

static void VS_CC frameDone(void *ud, const VSFrame *f, int n, VSNode *node, const char *errorMsg) {
    (void)ud; (void)node; (void)n;
    gFrame = f;
    if (errorMsg) snprintf(gErr, sizeof gErr, "%s", errorMsg);
    SetEvent(gEv);
}

/* 串行取 count 帧，返回总毫秒 */
static double fetchFrames(const VSAPI *vsapi, VSNode *node, int count, int *outResidency) {
    gEv = CreateEvent(NULL, FALSE, FALSE, NULL);
    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    for (int n = 0; n < count; n++) {
        gFrame = NULL;
        gErr[0] = 0;
        vsapi->getFrameAsync(n, node, frameDone, NULL);
        if (WaitForSingleObject(gEv, 60000) != WAIT_OBJECT_0 || !gFrame) {
            printf("frame %d failed: %s\n", n, gErr[0] ? gErr : "(no frame)");
            CloseHandle(gEv);
            return -1;
        }
        if (n == 0 && outResidency) *outResidency = vsapi->getFrameResidency(gFrame);
        vsapi->freeFrame(gFrame);
    }
    QueryPerformanceCounter(&t1);
    CloseHandle(gEv);
    return (t1.QuadPart - t0.QuadPart) * 1000.0 / freq.QuadPart;
}

int main(int argc, char **argv) {
    if (argc < 2) { printf("usage: %s script.vpy [frames]\n", argv[0]); return 2; }
    int count = argc > 2 ? atoi(argv[2]) : 30;

    HMODULE hVS = LoadLibraryA(PKG "libvapoursynth.dll");
    HMODULE hSS = LoadLibraryA(PKG "libvsscript.dll");
    if (!hVS || !hSS) { printf("LoadLibrary failed: %lu\n", GetLastError()); return 1; }

    GetVSAPIFn pGetVS = (GetVSAPIFn)GetProcAddress(hVS, "getVapourSynthAPI");
    GetVSSAPIFn pGetSS = (GetVSSAPIFn)GetProcAddress(hSS, "getVSScriptAPI");
    LastErrFn pLastErr = (LastErrFn)GetProcAddress(hSS, "getVSScriptAPILastError");
    InitFn pInit = (InitFn)GetProcAddress(hSS, "vsscript_init");
    FinalizeFn pFin = (FinalizeFn)GetProcAddress(hSS, "vsscript_finalize");

    const VSAPI *vsapi = pGetVS(VAPOURSYNTH_API_VERSION);
    const VSSCRIPTAPI *sapi = pGetSS(VSSCRIPT_API_VERSION);
    printf("want VSScript API %x, lib reports %x\n", VSSCRIPT_API_VERSION, pGetSS ? 0 : 0);
    if (!sapi) {
        const char *why = pLastErr ? pLastErr() : NULL;
        printf("getVSScriptAPI(%x) NULL: %s\n", VSSCRIPT_API_VERSION, why ? why : "(no last error)");
        return 1;
    }
    printf("VSScript API %x, VS API %x\n", sapi->getAPIVersion(), vsapi->getAPIVersion());
    int rc = pInit ? pInit() : 0;
    if (rc != 0) { printf("vsscript_init=%d\n", rc); return 1; }

    VSScript *e = sapi->createScript(NULL);
    sapi->evaluateFile(e, argv[1]);
    if (sapi->getExitCode(e) != 0) { printf("script error: %s\n", sapi->getError(e)); return 1; }

    VSNode *node = sapi->getOutputNode(e, 0);
    int res = -1;
    printf("getOutputNode    node residency=%d\n", vsapi->getNodeResidency(node));
    double ms = fetchFrames(vsapi, node, count, &res);
    printf("default  : %d frames %8.1f ms  %6.2f ms/frame  frame residency=%d\n", count, ms, ms / count, res);
    vsapi->freeNode(node);

    VSNode *nodeG = sapi->getOutputNodeEx(e, 0, sgfAllowGPUResident);
    if (nodeG) {
        res = -1;
        printf("getOutputNodeEx  node residency=%d\n", vsapi->getNodeResidency(nodeG));
        ms = fetchFrames(vsapi, nodeG, count, &res);
        printf("gpuResid : %d frames %8.1f ms  %6.2f ms/frame  frame residency=%d\n", count, ms, ms / count, res);
        vsapi->freeNode(nodeG);
    } else {
        printf("getOutputNodeEx returned NULL\n");
    }

    sapi->freeScript(e);
    if (pFin) pFin();
    return 0;
}
