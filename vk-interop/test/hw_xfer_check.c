/*
 * hw_xfer_check.c —— D3D11 <-> Vulkan / CUDA 直传互操作自检（只用 libavutil 公开 API）
 *
 * 1. 建 Vulkan/CUDA 设备，再从中派生 D3D11 设备
 * 2. 两侧各建 AVHWFramesContext（D3D11 侧带 SHARED 标志）
 * 3. 软件帧上传一侧 -> av_hwframe_transfer_data 直传到另一侧 -> 下载逐字节比对
 * 4. 双向都跑，覆盖 bgra / x2bgr10 / nv12 / p010
 *
 * 构建：cc hw_xfer_check.c -o hw_xfer_check $(pkg-config --cflags --libs libavutil)
 * 用法：./hw_xfer_check [vulkan|cuda]
 */
#include <stdio.h>
#include <string.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>

static int failures;

static void fail(const char *what, int ret)
{
    char err[AV_ERROR_MAX_STRING_SIZE] = {0};
    if (ret < 0)
        av_strerror(ret, err, sizeof(err));
    printf("[FAIL] %s%s%s\n", what, ret < 0 ? ": " : "", ret < 0 ? err : "");
    failures++;
}

/* 每像素字节数（按平面） */
static int plane_bytes(enum AVPixelFormat fmt, int plane)
{
    int tenbit = fmt == AV_PIX_FMT_X2BGR10 || fmt == AV_PIX_FMT_P010;
    if (fmt == AV_PIX_FMT_BGRA || fmt == AV_PIX_FMT_X2BGR10)
        return 4;
    /* nv12/p010：p0 是单通道，p1 是交织两通道 */
    if (plane == 0)
        return tenbit ? 2 : 1;
    return tenbit ? 4 : 2;
}

static int plane_w(enum AVPixelFormat fmt, int plane, int w)
{
    return plane ? (w + 1) / 2 : w;
}

static int plane_h(enum AVPixelFormat fmt, int plane, int h)
{
    return plane ? (h + 1) / 2 : h;
}

static void fill_pattern(uint8_t *data, int linesize, int w, int h,
                         int bytes_pp, int plane)
{
    for (int y = 0; y < h; y++) {
        uint8_t *row = data + y * (ptrdiff_t)linesize;
        for (int x = 0; x < w; x++) {
            unsigned v = (unsigned)(x * 7 + y * 13 + plane * 31 + x * y);
            for (int b = 0; b < bytes_pp; b++)
                row[x * bytes_pp + b] = (uint8_t)(v >> (b * 3));
        }
    }
}

/* 比较 active 区域，按 stride 逐行；P010 的未定义高位（高 6 位）不计 */
static int compare_frames(const AVFrame *a, const AVFrame *b, int w, int h)
{
    int diffs = 0;
    for (int p = 0; p < 3 && a->data[p]; p++) {
        int pw = plane_w(a->format, p, w);
        int ph = plane_h(a->format, p, h);
        int bpp = plane_bytes(a->format, p);
        for (int y = 0; y < ph; y++) {
            const uint8_t *ra = a->data[p] + y * (ptrdiff_t)a->linesize[p];
            const uint8_t *rb = b->data[p] + y * (ptrdiff_t)b->linesize[p];
            for (int x = 0; x < pw * bpp; x++) {
                uint8_t mask = 0xff;
                if (a->format == AV_PIX_FMT_P010 && p < 2 && (x & 1))
                    mask = 0x03; /* 高字节只有最低 2 位有效 */
                if ((ra[x] ^ rb[x]) & mask)
                    diffs++;
            }
        }
    }
    return diffs;
}

static AVBufferRef *make_frames(AVBufferRef *dev, enum AVPixelFormat hwfmt,
                                enum AVPixelFormat swfmt, int w, int h)
{
    AVBufferRef *frames = av_hwframe_ctx_alloc(dev);
    if (!frames)
        return NULL;
    AVHWFramesContext *fc = (AVHWFramesContext *)frames->data;
    fc->format = hwfmt;
    fc->sw_format = swfmt;
    fc->width = w;
    fc->height = h;
    /* 逐帧纹理（非数组）：共享标志与纹理数组不能同时用 SHARED */
    fc->initial_pool_size = 0;
    if (hwfmt == AV_PIX_FMT_D3D11) {
        AVD3D11VAFramesContext *d3d = fc->hwctx;
        d3d->MiscFlags |= 0x2;   /* D3D11_RESOURCE_MISC_SHARED */
        /* D3D11_BIND_RENDER_TARGET(0x20) | D3D11_BIND_SHADER_RESOURCE(0x8)；
         * 0x40 是 DEPTH_STENCIL，Ng/MPv 初版探针曾误用，NV12 上会 E_INVALIDARG */
        d3d->BindFlags |= 0x20 | 0x8;
    }
    if (av_hwframe_ctx_init(frames) < 0) {
        av_buffer_unref(&frames);
        return NULL;
    }
    return frames;
}

static int one_direction(AVBufferRef *src_frames, AVBufferRef *dst_frames,
                         enum AVPixelFormat swfmt, int w, int h, const char *name)
{
    AVFrame *sw = av_frame_alloc(), *hw_src = av_frame_alloc();
    AVFrame *hw_dst = av_frame_alloc(), *sw2 = av_frame_alloc();
    int before = failures;
    int ret;

    if (!sw || !hw_src || !hw_dst || !sw2) {
        fail("alloc frames", AVERROR(ENOMEM));
        goto out;
    }
    sw->format = swfmt;
    sw->width = w;
    sw->height = h;
    ret = av_frame_get_buffer(sw, 0);
    if (ret < 0) { fail("sw buffer", ret); goto out; }
    for (int p = 0; p < 3 && sw->data[p]; p++)
        fill_pattern(sw->data[p], sw->linesize[p],
                     plane_w(swfmt, p, w), plane_h(swfmt, p, h),
                     plane_bytes(swfmt, p), p);

    ret = av_hwframe_get_buffer(src_frames, hw_src, 0);
    if (ret < 0) { fail("get src hw frame", ret); goto out; }
    ret = av_hwframe_transfer_data(hw_src, sw, 0);
    if (ret < 0) { fail("upload sw -> src hw", ret); goto out; }

    ret = av_hwframe_get_buffer(dst_frames, hw_dst, 0);
    if (ret < 0) { fail("get dst hw frame", ret); goto out; }
    ret = av_hwframe_transfer_data(hw_dst, hw_src, 0);
    if (ret < 0) { fail("hw -> hw transfer", ret); goto out; }

    ret = av_hwframe_transfer_data(sw2, hw_dst, 0);
    if (ret < 0) { fail("download dst hw -> sw", ret); goto out; }

    {
        int diffs = compare_frames(sw, sw2, w, h);
        if (diffs) {
            printf("[FAIL] %s: %d bytes differ\n", name, diffs);
            failures++;
        } else {
            printf("[ ok ] %s\n", name);
        }
    }
out:
    av_frame_free(&sw);
    av_frame_free(&hw_src);
    av_frame_free(&hw_dst);
    av_frame_free(&sw2);
    return failures == before;
}

static void test_backend(const char *backend, enum AVHWDeviceType other_type)
{
    AVBufferRef *other = NULL, *d3d = NULL;
    int ret;

    printf("\n=== %s <-> D3D11 ===\n", backend);
    ret = av_hwdevice_ctx_create(&other, other_type, NULL, NULL, 0);
    if (ret < 0) {
        char err[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(ret, err, sizeof(err));
        printf("[SKIP] create %s device: %s\n", backend, err);
        return;
    }
    ret = av_hwdevice_ctx_create_derived(&d3d, AV_HWDEVICE_TYPE_D3D11VA, other, 0);
    if (ret < 0) {
        char err[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(ret, err, sizeof(err));
        printf("[FAIL] derive D3D11 from %s: %s (continuing on standalone D3D11)\n",
               backend, err);
        failures++;
        ret = av_hwdevice_ctx_create(&d3d, AV_HWDEVICE_TYPE_D3D11VA, NULL, NULL, 0);
        if (ret < 0) { fail("standalone d3d11 device", ret); goto out; }
    } else {
        printf("[ ok ] derived D3D11 from %s\n", backend);
    }

    {
        const struct { enum AVPixelFormat sw; const char *name; } fmts[] = {
            { AV_PIX_FMT_BGRA,    "bgra" },
            { AV_PIX_FMT_X2BGR10, "x2bgr10" },
            { AV_PIX_FMT_NV12,    "nv12" },
            { AV_PIX_FMT_P010,    "p010" },
        };
        enum AVPixelFormat hw_other = other_type == AV_HWDEVICE_TYPE_VULKAN
                                      ? AV_PIX_FMT_VULKAN : AV_PIX_FMT_CUDA;
        const int w = 1920, h = 1080;

        for (int i = 0; i < (int)(sizeof(fmts) / sizeof(fmts[0])); i++) {
            AVBufferRef *d3d_frames = make_frames(d3d, AV_PIX_FMT_D3D11, fmts[i].sw, w, h);
            AVBufferRef *oth_frames = make_frames(other, hw_other, fmts[i].sw, w, h);
            char name[128];
            if (!d3d_frames || !oth_frames) {
                printf("[FAIL] frames ctx for %s\n", fmts[i].name);
                failures++;
                av_buffer_unref(&d3d_frames);
                av_buffer_unref(&oth_frames);
                continue;
            }
            snprintf(name, sizeof(name), "d3d11 -> %s %s", backend, fmts[i].name);
            one_direction(d3d_frames, oth_frames, fmts[i].sw, w, h, name);
            snprintf(name, sizeof(name), "%s -> d3d11 %s", backend, fmts[i].name);
            one_direction(oth_frames, d3d_frames, fmts[i].sw, w, h, name);
            av_buffer_unref(&d3d_frames);
            av_buffer_unref(&oth_frames);
        }
    }
out:
    av_buffer_unref(&d3d);
    av_buffer_unref(&other);
}

int main(int argc, char **argv)
{
    int do_vk = 1, do_cu = 1;
    if (argc > 1) {
        do_vk = !strcmp(argv[1], "vulkan");
        do_cu = !strcmp(argv[1], "cuda");
    }
    if (do_vk) test_backend("vulkan", AV_HWDEVICE_TYPE_VULKAN);
    if (do_cu) test_backend("cuda", AV_HWDEVICE_TYPE_CUDA);
    printf("\n%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}
