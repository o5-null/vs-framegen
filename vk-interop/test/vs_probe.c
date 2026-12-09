/* 直接 dlopen VSScript 库，调用 vsscript_init / getVSScriptAPI，打印真实错误。
 * 编译: clang -O1 -o vs_probe.exe vs_probe.c
 */
#include <stdio.h>
#include <windows.h>

typedef int (*init_fn)(void);
typedef int (*apiver_fn)(void);
typedef const void *(*getapi_fn)(int);
typedef const char *(*geterr_fn)(void *);

int main(void) {
    HMODULE lib = LoadLibraryA("VSScript.dll");
    if (!lib) {
        printf("LoadLibrary failed: %lu\n", GetLastError());
        return 1;
    }
    init_fn init = (init_fn)GetProcAddress(lib, "vsscript_init");
    apiver_fn apiver = (apiver_fn)GetProcAddress(lib, "vsscript_getApiVersion");
    getapi_fn getapi = (getapi_fn)GetProcAddress(lib, "getVSScriptAPI");
    geterr_fn geterr = (geterr_fn)GetProcAddress(lib, "vsscript_getError");
    printf("syms init=%p apiver=%p getapi=%p\n", (void *)init, (void *)apiver, (void *)getapi);
    if (apiver) printf("api version = %d\n", apiver());
    if (init) {
        int rc = init();
        printf("vsscript_init -> %d\n", rc);
        if (!rc && geterr) printf("error: %s\n", geterr(NULL));
    }
    const void *api = getapi ? getapi(0x40001) : NULL; /* VSSCRIPT_API_VERSION(4,1) */
    printf("getVSScriptAPI(4.1) -> %p\n", api);
    if (!api && geterr) printf("api error: %s\n", geterr(NULL));
    return 0;
}
