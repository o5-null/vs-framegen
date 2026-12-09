/*
 * probe3_d3d11_raw.c —— 直接用 D3D11 API 验证 NV12/P010/R10G10A2/BGRA 纹理在
 * 各 BindFlags/MiscFlags 组合下能否创建（绕开 libavutil，确认驱动规则）。
 */
#include <windows.h>
#define COBJMACROS
#include <d3d11.h>
#include <stdio.h>

static const struct { const char *name; DXGI_FORMAT fmt; } fmts[] = {
    { "NV12", DXGI_FORMAT_NV12 },
    { "P010", DXGI_FORMAT_P010 },
    { "R10G10B10A2", DXGI_FORMAT_R10G10B10A2_UNORM },
    { "BGRA", DXGI_FORMAT_B8G8R8A8_UNORM },
};

static void try_tex(ID3D11Device *dev, const char *fn, DXGI_FORMAT fmt,
                    UINT bind, UINT misc, UINT w, UINT h)
{
    D3D11_TEXTURE2D_DESC d = {
        .Width = w, .Height = h, .MipLevels = 1, .Format = fmt,
        .SampleDesc = { 1, 0 }, .ArraySize = 1,
        .Usage = D3D11_USAGE_DEFAULT, .BindFlags = bind, .MiscFlags = misc,
    };
    ID3D11Texture2D *tex = NULL;
    HRESULT hr = ID3D11Device_CreateTexture2D(dev, &d, NULL, &tex);
    printf("  %-12s %ux%u bind=0x%-4x misc=0x%-4x -> %s (0x%lx)\n",
           fn, w, h, bind, misc, SUCCEEDED(hr) ? "OK" : "FAIL", (unsigned long)hr);
    if (tex) ID3D11Texture2D_Release(tex);
}

int main(void)
{
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
                                   NULL, 0, D3D11_SDK_VERSION,
                                   &dev, &fl, &ctx);
    if (FAILED(hr)) { printf("device failed 0x%lx\n", (unsigned long)hr); return 1; }
    printf("feature level 0x%x\n", fl);
    const UINT w = 1920, h = 816;
    const UINT SHARED = D3D11_RESOURCE_MISC_SHARED;
    const UINT SR = D3D11_BIND_SHADER_RESOURCE, RT = D3D11_BIND_RENDER_TARGET;
    for (int i = 0; i < 4; i++) {
        char label[64];
        snprintf(label, sizeof(label), "%s", fmts[i].name);
        printf("%s:\n", label);
        try_tex(dev, "plain", fmts[i].fmt, 0, 0, w, h);
        try_tex(dev, "SHARED", fmts[i].fmt, 0, SHARED, w, h);
        try_tex(dev, "RT|SR", fmts[i].fmt, RT|SR, 0, w, h);
        try_tex(dev, "RT|SR|SHARED", fmts[i].fmt, RT|SR, SHARED, w, h);
        try_tex(dev, "SR|SHARED", fmts[i].fmt, SR, SHARED, w, h);
        try_tex(dev, "RT|SHARED", fmts[i].fmt, RT, SHARED, w, h);
        try_tex(dev, "SR", fmts[i].fmt, SR, 0, w, h);
    }
    ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(dev);
    return 0;
}
