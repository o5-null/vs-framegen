/* 逐步定位：先 preload libvapoursynth，再单独 import zlib 看错误。 */
#include <Python.h>
#include <windows.h>
#include <stdio.h>

static void try_import(const char *name) {
    PyObject *m = PyImport_ImportModule(name);
    if (!m) {
        printf("[%s] FAILED:\n", name);
        PyErr_Print();
    } else {
        printf("[%s] ok\n", name);
    }
}

int main(void) {
    printf("preload libvapoursynth -> %p\n", (void *)LoadLibraryA("libvapoursynth.dll"));
    Py_Initialize();
    try_import("zlib");
    try_import("vapoursynth");
    Py_Finalize();
    return 0;
}
