/*
 * probe4_d3d11_from_avutil.c —— 用 avutil 派生设备指针直接调 D3D11 建纹理，
 * 判断是设备拒绝还是 avutil 的 desc/参数差异。
 */
#define COBJMACROS
#include <stdio.h>
#include <windows.h>
#include <d3d11.h>
#include <libavutil/avutil.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>

static void raw_tex(ID3D11Device *dev, const char *label, DXGI_FORMAT fmt,
                    UINT bind, UINT misc, UINT w, UINT h)
{
    D3D11_TEXTURE2D_DESC d = {
        .Width = w, .Height = h, .MipLevels = 1, .Format = fmt,
        .SampleDesc = { 1, 0 }, .ArraySize = 1,
        .Usage = D3D11_USAGE_DEFAULT, .BindFlags = bind, .MiscFlags = misc,
    };
    ID3D11Texture2D *tex = NULL;
    HRESULT hr = ID3D11Device_CreateTexture2D(dev, &d, NULL, &tex);
    printf("raw %-28s %ux%u bind=0x%-4x misc=0x%-4x -> %s (0x%lx)\n",
           label, w, h, bind, misc, SUCCEEDED(hr) ? "OK" : "FAIL",
           (unsigned long)hr);
    if (tex) ID3D11Texture2D_Release(tex);
}

static void avail_tex(struct AVBufferRef *frames_ref, const char *label)
{
    AVFrame *f = av_frame_alloc();
    int ret = av_hwframe_get_buffer(frames_ref, f, 0);
    printf("avutil %-25s -> %s\n", label, ret < 0 ? "FAIL" : "OK");
    av_frame_free(&f);
}

static void make_and_try(AVBufferRef *dev, const char *devname,
                         enum AVPixelFormat sw, UINT bind, UINT misc,
                         const char *label, int w, int h)
{
    AVBufferRef *frames = av_hwframe_ctx_alloc(dev);
    AVHWFramesContext *fc = (AVHWFramesContext *)frames->data;
    fc->format = AV_PIX_FMT_D3D11;
    fc->sw_format = sw;
    fc->width = w; fc->height = h;
    fc->initial_pool_size = 0;
    AVD3D11VAFramesContext *d3d = fc->hwctx;
    d3d->BindFlags = bind; d3d->MiscFlags = misc;
    int ret = av_hwframe_ctx_init(frames);
    printf("%s init %-24s -> %s ; hwctx bind=0x%x misc=0x%x\n", devname, label,
           ret < 0 ? "FAIL" : "OK", d3d->BindFlags, d3d->MiscFlags);
    if (ret >= 0) avail_tex(frames, label);
    av_buffer_unref(&frames);
}

int main(void)
{
    AVBufferRef *vk = NULL, *derived = NULL;
    if (av_hwdevice_ctx_create(&vk, AV_HWDEVICE_TYPE_VULKAN, NULL, NULL, 0) < 0) {
        printf("vulkan create failed\n"); return 1;
    }
    if (av_hwdevice_ctx_create_derived(&derived, AV_HWDEVICE_TYPE_D3D11VA, vk, 0) < 0) {
        printf("derive failed\n"); return 1;
    }
    AVD3D11VADeviceContext *dh = ((AVHWDeviceContext *)derived->data)->hwctx;
    printf("derived device %p bind=0x%x misc=0x%x\n", (void *)dh->device,
           dh->BindFlags, dh->MiscFlags);
    ID3D11Device *dev = (ID3D11Device *)dh->device;
    for (int wh = 0; wh < 2; wh++) {
        int w = 1920, h = wh ? 816 : 1080;
        printf("--- %dx%d ---\n", w, h);
        raw_tex(dev, "NV12 RT|SR|SHARED", DXGI_FORMAT_NV12, 0x28, 0x2, w, h);
        raw_tex(dev, "NV12 RT|SR", DXGI_FORMAT_NV12, 0x28, 0, w, h);
        make_and_try(derived, "derived", AV_PIX_FMT_NV12, 0x28, 0x2, "nv12 RT|SR|SHARED", w, h);
        make_and_try(derived, "derived", AV_PIX_FMT_NV12, 0x28, 0,   "nv12 RT|SR", w, h);
        make_and_try(derived, "derived", AV_PIX_FMT_BGRA, 0x28, 0x2, "bgra RT|SR|SHARED", w, h);
    }
    av_buffer_unref(&derived);
    av_buffer_unref(&vk);
    return 0;
}
