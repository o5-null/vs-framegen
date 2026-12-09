/* 检查 pyd 直接加载是否失败（区分 python 内嵌环境问题 vs 依赖缺失）。 */
#include <stdio.h>
#include <windows.h>

int main(void) {
    const char *pyd = "C:/msys64/clang64/lib/python3.14/site-packages/vapoursynth.cp314-mingw_x86_64_ucrt_llvm.pyd";
    HMODULE h = LoadLibraryA(pyd);
    printf("LoadLibrary(pyd) -> %p err=%lu\n", (void *)h, h ? 0 : GetLastError());
    HMODULE v = LoadLibraryA("libvapoursynth.dll");
    printf("LoadLibrary(libvapoursynth) -> %p err=%lu\n", (void *)v, v ? 0 : GetLastError());
    HMODULE py = LoadLibraryA("libpython3.14.dll");
    printf("LoadLibrary(libpython3.14) -> %p err=%lu\n", (void *)py, py ? 0 : GetLastError());
    HMODULE s = LoadLibraryA("VSScript.dll");
    printf("LoadLibrary(VSScript) -> %p err=%lu\n", (void *)s, s ? 0 : GetLastError());
    return 0;
}
