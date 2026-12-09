/* 探测 VSScript 库支持的 API 版本，并用可用版本真正执行一段脚本。
 * 目的：区分“版本不匹配导致 mpv 初始化失败”和“库本身不可用”。
 */
#include <stdio.h>
#include <windows.h>

typedef const void *(*getapi_fn)(int);
typedef const char *(*geterr_fn)(void *);

/* VSScript API 3.x 结构体前缀（只用到 create/getCore/evaluate/getError/freeScript） */
typedef struct VSScript VSScript;
typedef struct VSAPI3 VSAPI3;
typedef struct {
    int (*getAPIVersion)(void);
    const VSAPI3 *(*getVSAPI)(int);
    VSScript *(*createScript)(void *core);
    void *(*getCore)(VSScript *);
    int (*evaluateFile)(VSScript *, const char *);
    int (*evaluateBuffer)(VSScript *, const char *, const char *);
    const char *(*getError)(VSScript *);
    int (*getExitCode)(VSScript *);
    int (*getVariable)(VSScript *, const char *, void **);
    int (*setVariable)(VSScript *, const char *, const void *);
    int (*getOutput)(VSScript *, int);
    int (*freeScript)(VSScript *);
} VSSCRIPTAPI3;

int main(void) {
    HMODULE lib = LoadLibraryA("VSScript.dll");
    if (!lib) { printf("load failed %lu\n", GetLastError()); return 1; }
    getapi_fn getapi = (getapi_fn)GetProcAddress(lib, "getVSScriptAPI");
    unsigned versions[] = {0x30002u, 0x30003u, 0x40000u, 0x40001u};
    for (int i = 0; i < 4; i++) {
        const VSSCRIPTAPI3 *api = (const VSSCRIPTAPI3 *)getapi(versions[i]);
        printf("getVSScriptAPI(0x%x) -> %p\n", versions[i], (void *)api);
    }
    const VSSCRIPTAPI3 *api = (const VSSCRIPTAPI3 *)getapi(0x30002);
    if (api && api->createScript) {
        VSScript *s = api->createScript(NULL);
        printf("createScript -> %p\n", (void *)s);
        if (s) {
            int rc = api->evaluateBuffer(s, "import vapoursynth as vs\nc=vs.core.std.BlankClip(format=0,length=2)\nc.set_output()\n", "probe.vpy");
            printf("evaluate -> %d err=%s\n", rc, api->getError(s) ? api->getError(s) : "(none)");
            if (!rc) printf("getCore -> %p\n", api->getCore(s));
            api->freeScript(s);
        }
    }
    return 0;
}
