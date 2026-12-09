/*
 * bench_hw_xfer.c —— 测 d3d11<->vulkan / d3d11<->cuda 单帧直传耗时
 * 1080p nv12，各 200 次，报告平均毫秒。CPU 往返在 1080p nv12 上通常是
 * 5-15ms，GPU 直传应在 ~1ms 量级。
 */
#define COBJMACROS
#include <stdio.h>
#include <windows.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/time.h>

#define SHARED 0x2
#define RT_SR  0x28   /* RENDER_TARGET | SHADER_RESOURCE */

static AVBufferRef *make_frames(AVBufferRef *dev, enum AVPixelFormat hwfmt,
                                enum AVPixelFormat swfmt, int w, int h)
{
    AVBufferRef *frames = av_hwframe_ctx_alloc(dev);
    AVHWFramesContext *fc = (AVHWFramesContext *)frames->data;
    fc->format = hwfmt; fc->sw_format = swfmt;
    fc->width = w; fc->height = h;
    fc->initial_pool_size = 0;
    if (hwfmt == AV_PIX_FMT_D3D11) {
        AVD3D11VAFramesContext *d = fc->hwctx;
        d->MiscFlags |= SHARED;
        d->BindFlags |= RT_SR;
    }
    if (av_hwframe_ctx_init(frames) < 0) { av_buffer_unref(&frames); return NULL; }
    return frames;
}

static void bench(AVBufferRef *src_frames, AVBufferRef *dst_frames,
                  enum AVPixelFormat swfmt, int w, int h, const char *name)
{
    const int N = 200;
    AVFrame *sw = av_frame_alloc(), *a = av_frame_alloc(), *b = av_frame_alloc();
    sw->format = swfmt; sw->width = w; sw->height = h;
    av_frame_get_buffer(sw, 0);
    for (int y = 0; y < h && sw->data[0]; y++)
        memset(sw->data[0] + y * sw->linesize[0], y * 37, w);
    if (av_hwframe_get_buffer(src_frames, a, 0) < 0 ||
        av_hwframe_transfer_data(a, sw, 0) < 0) {
        printf("%s: setup failed\n", name);
        goto out;
    }
    int64_t t0 = av_gettime_relative();
    for (int i = 0; i < N; i++) {
        if (av_hwframe_get_buffer(dst_frames, b, 0) < 0 ||
            av_hwframe_transfer_data(b, a, 0) < 0) {
            printf("%s: transfer failed at %d\n", name, i);
            goto out;
        }
        av_frame_unref(b);
    }
    int64_t dt = av_gettime_relative() - t0;
    printf("%-28s %3d frames: %.3f ms/frame\n", name, N, dt / 1000.0 / N);
out:
    av_frame_free(&sw); av_frame_free(&a); av_frame_free(&b);
}

int main(void)
{
    const int w = 1920, h = 1080;
    AVBufferRef *vk = NULL, *cu = NULL, *d3d = NULL;
    if (av_hwdevice_ctx_create(&vk, AV_HWDEVICE_TYPE_VULKAN, NULL, NULL, 0) < 0 ||
        av_hwdevice_ctx_create(&cu, AV_HWDEVICE_TYPE_CUDA, NULL, NULL, 0) < 0) {
        printf("device create failed\n"); return 1;
    }
    if (av_hwdevice_ctx_create_derived(&d3d, AV_HWDEVICE_TYPE_D3D11VA, vk, 0) < 0) {
        printf("derive failed\n"); return 1;
    }
    AVBufferRef *d3d_fr = make_frames(d3d, AV_PIX_FMT_D3D11, AV_PIX_FMT_NV12, w, h);
    AVBufferRef *vk_fr  = make_frames(vk,  AV_PIX_FMT_VULKAN, AV_PIX_FMT_NV12, w, h);
    AVBufferRef *cu_fr  = make_frames(cu,  AV_PIX_FMT_CUDA,   AV_PIX_FMT_NV12, w, h);
    bench(d3d_fr, vk_fr, AV_PIX_FMT_NV12, w, h, "d3d11 -> vulkan");
    bench(vk_fr, d3d_fr, AV_PIX_FMT_NV12, w, h, "vulkan -> d3d11");
    bench(d3d_fr, cu_fr, AV_PIX_FMT_NV12, w, h, "d3d11 -> cuda");
    bench(cu_fr, d3d_fr, AV_PIX_FMT_NV12, w, h, "cuda -> d3d11");
    av_buffer_unref(&d3d_fr); av_buffer_unref(&vk_fr); av_buffer_unref(&cu_fr);
    av_buffer_unref(&d3d); av_buffer_unref(&vk); av_buffer_unref(&cu);
    return 0;
}
