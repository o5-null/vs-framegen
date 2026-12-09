/*
 * probe_d3d11_flags.c —— 找出 D3D11 共享纹理合法的 BindFlags/MiscFlags 组合
 * 对 derived(从 vulkan 派生) 与 standalone 两种设备，逐个组合尝试
 * av_hwframe_get_buffer()，打印每一组的结果。
 */
#include <stdio.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>

#define SHARED        0x2
#define NTHANDLE      0x100
#define KEYEDMUTEX    0x4
#define RENDER_TARGET 0x20
#define SHADER_RES    0x40
#define UAV           0x80
#define DECODER       0x1

static void try_combo(AVBufferRef *dev, const char *devname,
                      UINT bind, UINT misc, const char *label)
{
    AVBufferRef *frames = av_hwframe_ctx_alloc(dev);
    if (!frames) { printf("%-8s %-46s alloc fail\n", devname, label); return; }
    AVHWFramesContext *fc = (AVHWFramesContext *)frames->data;
    fc->format = AV_PIX_FMT_D3D11;
    fc->sw_format = AV_PIX_FMT_X2BGR10;
    fc->width = 1920;
    fc->height = 1080;
    fc->initial_pool_size = 0;
    AVD3D11VAFramesContext *d3d = fc->hwctx;
    d3d->BindFlags = bind;
    d3d->MiscFlags = misc;
    int ret = av_hwframe_ctx_init(frames);
    if (ret < 0) {
        char err[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(ret, err, sizeof(err));
        printf("%-8s %-46s frames_init: %s\n", devname, label, err);
        av_buffer_unref(&frames);
        return;
    }
    AVFrame *f = av_frame_alloc();
    ret = av_hwframe_get_buffer(frames, f, 0);
    if (ret < 0) {
        char err[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(ret, err, sizeof(err));
        printf("%-8s %-46s get_buffer: %s\n", devname, label, err);
    } else {
        printf("%-8s %-46s OK\n", devname, label);
    }
    av_frame_free(&f);
    av_buffer_unref(&frames);
}

static void run_device(AVBufferRef *dev, const char *devname)
{
    AVD3D11VADeviceContext *dh = ((AVHWDeviceContext *)dev->data)->hwctx;
    printf("[%s] device BindFlags=0x%x MiscFlags=0x%x\n",
           devname, dh->BindFlags, dh->MiscFlags);
    try_combo(dev, devname, 0,                   0,                        "plain");
    try_combo(dev, devname, 0,                   SHARED,                   "SHARED");
    try_combo(dev, devname, 0,                   SHARED|NTHANDLE,          "SHARED|NTHANDLE");
    try_combo(dev, devname, RENDER_TARGET|SHADER_RES, SHARED,              "RT|SR SHARED");
    try_combo(dev, devname, SHADER_RES, SHARED,                        "SR SHARED");
    try_combo(dev, devname, RENDER_TARGET, SHARED,                     "RT SHARED");
    try_combo(dev, devname, RENDER_TARGET|SHADER_RES, SHARED|NTHANDLE,     "RT|SR SHARED|NTHANDLE");
    try_combo(dev, devname, RENDER_TARGET|SHADER_RES|UAV, SHARED,          "RT|SR|UAV SHARED");
    try_combo(dev, devname, RENDER_TARGET|SHADER_RES|UAV, SHARED|NTHANDLE, "RT|SR|UAV SHARED|NTH");
    try_combo(dev, devname, RENDER_TARGET|SHADER_RES, SHARED|KEYEDMUTEX,   "RT|SR SHARED|KEYED");
    try_combo(dev, devname, DECODER|RENDER_TARGET|SHADER_RES, SHARED,      "DEC|RT|SR SHARED");
}

int main(void)
{
    AVBufferRef *vk = NULL, *derived = NULL, *alone = NULL;
    int ret = av_hwdevice_ctx_create(&vk, AV_HWDEVICE_TYPE_VULKAN, NULL, NULL, 0);
    if (ret < 0) { printf("vulkan device failed\n"); return 1; }
    ret = av_hwdevice_ctx_create_derived(&derived, AV_HWDEVICE_TYPE_D3D11VA, vk, 0);
    if (ret < 0) { printf("derive failed\n"); av_buffer_unref(&vk); return 1; }
    ret = av_hwdevice_ctx_create(&alone, AV_HWDEVICE_TYPE_D3D11VA, NULL, NULL, 0);
    run_device(derived, "derived");
    if (ret >= 0) run_device(alone, "alone");
    av_buffer_unref(&alone);
    av_buffer_unref(&derived);
    av_buffer_unref(&vk);
    return 0;
}
