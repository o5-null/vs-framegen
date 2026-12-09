/*
 * xfer_matrix.c —— FFmpeg PR #24316 硬件帧传输矩阵实测（Vulkan <-> D3D11 / CUDA）
 *
 * 本程序只使用 libav* 公开 API，不依赖 ffmpeg 源码内部结构：
 *   1. 建 Vulkan 设备（可选 disable_multiplane=1），再由它派生 D3D11 / CUDA 设备；
 *   2. 用 Vulkan hwaccel 解码一个文件取第 idx 帧；或合成一帧软件帧上传到 Vulkan；
 *   3. 对该 Vulkan 帧做两条往返：
 *        A) Vulkan -> D3D11 -> Vulkan -> 下载
 *        B) Vulkan -> CUDA  -> Vulkan -> 下载
 *      与“直接下载的 Vulkan 帧”逐字节比较（传输是否无损）；
 *   4. 解码模式下再与软件解码参考帧比较（归一化格式后）。
 *
 * 注意：PR #24316 的跨 API 传输实现在 av_hwframe_transfer_data() 的
 * transfer_data_to/from 里，不是 av_hwframe_map()。因此这里用 transfer_data
 * 完成“映射往返”，语义与 map 往返一致。
 *
 * 构建见 9x-xfer-build.sh；运行见 9x-xfer-run.sh。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/hwcontext_vulkan.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libavutil/opt.h>
#include <libavutil/time.h>
#include <libswscale/swscale.h>

/* ------------------------------------------------------------------ */
/* 错误日志捕获：把 av_log 的 ERROR 原文存下来，报告里要完整错误串。   */
/* ------------------------------------------------------------------ */
static char g_last_log[1024];

static void log_cb(void *avcl, int level, const char *fmt, va_list vl)
{
    if (level <= AV_LOG_ERROR) {
        vsnprintf(g_last_log, sizeof(g_last_log), fmt, vl);
        fprintf(stderr, "[ffmpeg] %s", g_last_log);
        if (g_last_log[0] && g_last_log[strlen(g_last_log) - 1] != '\n')
            fprintf(stderr, "\n");
    } else if (getenv("XFER_DEBUG") && level <= AV_LOG_TRACE) {
        char tmp[1024];
        vsnprintf(tmp, sizeof(tmp), fmt, vl);
        fprintf(stderr, "[dbg] %s", tmp);
        if (tmp[0] && tmp[strlen(tmp) - 1] != '\n')
            fprintf(stderr, "\n");
    }
}

static const char *errstr(int ret)
{
    static char buf[AV_ERROR_MAX_STRING_SIZE];
    buf[0] = '\0';
    if (ret < 0)
        av_strerror(ret, buf, sizeof(buf));
    return buf;
}

static const char *last_log(void)
{
    return g_last_log[0] ? g_last_log : "";
}

/* ------------------------------------------------------------------ */
/* 格式表                                                              */
/* ------------------------------------------------------------------ */
typedef struct FmtEntry {
    const char *name;
    enum AVPixelFormat fmt;
} FmtEntry;

static const FmtEntry fmt_table[] = {
    { "nv12",     AV_PIX_FMT_NV12     },
    { "p010",     AV_PIX_FMT_P010     },
    { "yuv444p",  AV_PIX_FMT_YUV444P  },
    { "yuv444p10",AV_PIX_FMT_YUV444P10},
    { "gbrp",     AV_PIX_FMT_GBRP     },
    { "gbrp10",   AV_PIX_FMT_GBRP10   },
    { "bgra",     AV_PIX_FMT_BGRA     },
    { "rgba",     AV_PIX_FMT_RGBA     },
    { "x2bgr10",  AV_PIX_FMT_X2BGR10  },
    { "nv24",     AV_PIX_FMT_NV24     },
    { "p410",     AV_PIX_FMT_P410     },
    { NULL,       AV_PIX_FMT_NONE     },
};

static enum AVPixelFormat fmt_by_name(const char *name)
{
    for (int i = 0; fmt_table[i].name; i++)
        if (!strcmp(fmt_table[i].name, name))
            return fmt_table[i].fmt;
    return AV_PIX_FMT_NONE;
}

/* 归一化到可比较的 planar 格式（解码模式参考帧用） */
static enum AVPixelFormat norm_fmt(enum AVPixelFormat f)
{
    switch (f) {
    case AV_PIX_FMT_NV12:  return AV_PIX_FMT_YUV420P;
    case AV_PIX_FMT_P010:  return AV_PIX_FMT_YUV420P10;
    case AV_PIX_FMT_NV24:  return AV_PIX_FMT_YUV444P;
    case AV_PIX_FMT_NV42:  return AV_PIX_FMT_YUV444P;
    case AV_PIX_FMT_P410:  return AV_PIX_FMT_YUV444P10;
    case AV_PIX_FMT_P016:  return AV_PIX_FMT_YUV420P16;
    case AV_PIX_FMT_X2BGR10: return AV_PIX_FMT_GBRP10;
    default:               return f;
    }
}

/* ------------------------------------------------------------------ */
/* 帧比较                                                              */
/* ------------------------------------------------------------------ */
static int plane_height(enum AVPixelFormat fmt, int plane, int h)
{
    const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(fmt);
    if (plane && !(d->flags & AV_PIX_FMT_FLAG_RGB) &&
        (d->comp[plane].plane == plane))
        return AV_CEIL_RSHIFT(h, d->log2_chroma_h);
    return h;
}

/* 比较两帧同一格式的 active 区域，返回不同字节数 */
static long compare_frames(const AVFrame *a, const AVFrame *b,
                           enum AVPixelFormat fmt, int w, int h)
{
    int linesize[4] = { 0 };
    long diffs = 0;
    int planes = av_pix_fmt_count_planes(fmt);

    if (av_image_fill_linesizes(linesize, fmt, w) < 0)
        return -1;

    for (int p = 0; p < planes && p < 4; p++) {
        int ph = plane_height(fmt, p, h);
        if (!a->data[p] || !b->data[p])
            continue;
        for (int y = 0; y < ph; y++) {
            const uint8_t *ra = a->data[p] + (ptrdiff_t)y * a->linesize[p];
            const uint8_t *rb = b->data[p] + (ptrdiff_t)y * b->linesize[p];
            for (int x = 0; x < linesize[p]; x++)
                if (ra[x] != rb[x])
                    diffs++;
        }
    }
    return diffs;
}

/* ------------------------------------------------------------------ */
/* 合成测试帧                                                          */
/* ------------------------------------------------------------------ */
static int make_pattern_frame(AVFrame **out, enum AVPixelFormat fmt, int w, int h)
{
    AVFrame *f = av_frame_alloc();
    if (!f)
        return AVERROR(ENOMEM);
    f->format = fmt;
    f->width  = w;
    f->height = h;
    int ret = av_frame_get_buffer(f, 0);
    if (ret < 0) {
        av_frame_free(&f);
        return ret;
    }
    int linesize[4] = { 0 };
    av_image_fill_linesizes(linesize, fmt, w);
    int planes = av_pix_fmt_count_planes(fmt);
    for (int p = 0; p < planes && p < 4; p++) {
        int ph = plane_height(fmt, p, h);
        for (int y = 0; y < ph; y++) {
            uint8_t *row = f->data[p] + (ptrdiff_t)y * f->linesize[p];
            for (int x = 0; x < linesize[p]; x++)
                row[x] = (uint8_t)(x * 7 + y * 13 + p * 31 + (x * y >> 3));
        }
    }
    *out = f;
    return 0;
}

/* ------------------------------------------------------------------ */
/* 设备 / 帧上下文                                                     */
/* ------------------------------------------------------------------ */
typedef struct Env {
    AVBufferRef *vk_dev;
    AVBufferRef *d3d_dev;
    AVBufferRef *cuda_dev;
    enum AVPixelFormat swfmt;
    int w, h;
} Env;

static AVBufferRef *make_frames(AVBufferRef *dev, enum AVPixelFormat hwfmt,
                                enum AVPixelFormat swfmt, int w, int h,
                                int pool, int vk_flags)
{
    AVBufferRef *ref = av_hwframe_ctx_alloc(dev);
    if (!ref)
        return NULL;
    AVHWFramesContext *fc = (AVHWFramesContext *)ref->data;
    fc->format = hwfmt;
    fc->sw_format = swfmt;
    fc->width = w;
    fc->height = h;
    fc->initial_pool_size = pool;
    if (hwfmt == AV_PIX_FMT_VULKAN)
        ((AVVulkanFramesContext *)fc->hwctx)->flags |= vk_flags;
    if (av_hwframe_ctx_init(ref) < 0) {
        av_buffer_unref(&ref);
        return NULL;
    }
    return ref;
}

/* 下载一个 hw frame 到指定软件格式（新分配） */
static int download_frame(AVFrame **out, const AVFrame *hw)
{
    AVFrame *sw = av_frame_alloc();
    if (!sw)
        return AVERROR(ENOMEM);
    int ret = av_hwframe_transfer_data(sw, hw, 0);
    if (ret < 0) {
        av_frame_free(&sw);
        return ret;
    }
    *out = sw;
    return 0;
}

/* swscale 转换到归一化格式 */
static int convert_frame(AVFrame **out, const AVFrame *src,
                         enum AVPixelFormat dstfmt)
{
    AVFrame *dst = av_frame_alloc();
    if (!dst)
        return AVERROR(ENOMEM);
    dst->format = dstfmt;
    dst->width  = src->width;
    dst->height = src->height;
    int ret = av_frame_get_buffer(dst, 0);
    if (ret < 0)
        goto fail;

    struct SwsContext *sws = sws_getContext(src->width, src->height,
                                            src->format,
                                            dst->width, dst->height, dstfmt,
                                            SWS_POINT, NULL, NULL, NULL);
    if (!sws) {
        ret = AVERROR(EINVAL);
        goto fail;
    }
    sws_scale(sws, (const uint8_t *const *)src->data, src->linesize,
              0, src->height, dst->data, dst->linesize);
    sws_freeContext(sws);
    *out = dst;
    return 0;
fail:
    av_frame_free(&dst);
    return ret;
}

/* ------------------------------------------------------------------ */
/* Vulkan 解码                                                         */
/* ------------------------------------------------------------------ */
static enum AVPixelFormat get_vk_format(AVCodecContext *ctx,
                                        const enum AVPixelFormat *fmts)
{
    for (const enum AVPixelFormat *p = fmts; *p != AV_PIX_FMT_NONE; p++)
        if (*p == AV_PIX_FMT_VULKAN)
            return *p;
    return AV_PIX_FMT_NONE;
}

/* 解码第 idx 帧；成功返回 0 并把帧放在 *out（调用者负责 unref） */
static int decode_vk(const char *path, AVBufferRef *vk_dev, int idx,
                     AVFrame **out, char *codec_name, size_t codec_sz,
                     char *why, size_t why_sz)
{
    AVFormatContext *fmt = NULL;
    AVCodecContext *dec = NULL;
    const AVCodec *codec;
    AVPacket *pkt = NULL;
    AVFrame *frame = NULL;
    int ret, vidx = -1, got = -1;

    ret = avformat_open_input(&fmt, path, NULL, NULL);
    if (ret < 0)
        return ret;
    ret = avformat_find_stream_info(fmt, NULL);
    if (ret < 0)
        goto end;

    vidx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    if (vidx < 0) {
        ret = vidx;
        goto end;
    }
    if (codec_name)
        snprintf(codec_name, codec_sz, "%s", codec->name);

    dec = avcodec_alloc_context3(codec);
    if (!dec) {
        ret = AVERROR(ENOMEM);
        goto end;
    }
    ret = avcodec_parameters_to_context(dec, fmt->streams[vidx]->codecpar);
    if (ret < 0)
        goto end;

    /* 只有支持 HW_DEVICE_CTX 的 Vulkan 解码器才继续 */
    {
        int found = 0;
        for (int i = 0;; i++) {
            const AVCodecHWConfig *cfg = avcodec_get_hw_config(codec, i);
            if (!cfg)
                break;
            if (cfg->device_type == AV_HWDEVICE_TYPE_VULKAN &&
                (cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) {
                dec->pix_fmt = cfg->pix_fmt;
                found = 1;
                break;
            }
        }
        if (!found) {
            snprintf(why, why_sz, "decoder %s has no vulkan hw config", codec->name);
            ret = AVERROR(ENOSYS);
            goto end;
        }
    }

    dec->hw_device_ctx = av_buffer_ref(vk_dev);
    dec->get_format = get_vk_format;
    dec->thread_count = 1;

    ret = avcodec_open2(dec, codec, NULL);
    if (ret < 0) {
        snprintf(why, why_sz, "avcodec_open2: %s", errstr(ret));
        goto end;
    }

    pkt = av_packet_alloc();
    frame = av_frame_alloc();
    if (!pkt || !frame) {
        ret = AVERROR(ENOMEM);
        goto end;
    }

    while (got < idx) {
        ret = av_read_frame(fmt, pkt);
        if (ret == AVERROR_EOF)
            break;
        if (ret < 0)
            goto end;
        if (pkt->stream_index != vidx) {
            av_packet_unref(pkt);
            continue;
        }
        ret = avcodec_send_packet(dec, pkt);
        av_packet_unref(pkt);
        if (ret < 0 && ret != AVERROR(EAGAIN)) {
            snprintf(why, why_sz, "send_packet: %s", errstr(ret));
            goto end;
        }
        while (1) {
            ret = avcodec_receive_frame(dec, frame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
                break;
            if (ret < 0) {
                snprintf(why, why_sz, "receive_frame: %s", errstr(ret));
                goto end;
            }
            got++;
            if (got == idx) {
                *out = frame;
                frame = NULL;
                ret = 0;
                goto end;
            }
            av_frame_unref(frame);
        }
    }

    snprintf(why, why_sz, "only %d frame(s) decoded, want #%d", got + 1, idx);
    ret = AVERROR_EOF;
end:
    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    avformat_close_input(&fmt);
    return ret;
}

/* 软件解码第 idx 帧（参考） */
static int decode_sw(const char *path, int idx, AVFrame **out,
                     enum AVPixelFormat *fmt_out)
{
    AVFormatContext *fmt = NULL;
    AVCodecContext *dec = NULL;
    const AVCodec *codec;
    AVPacket *pkt = NULL;
    AVFrame *frame = NULL;
    int ret, vidx, got = -1;

    ret = avformat_open_input(&fmt, path, NULL, NULL);
    if (ret < 0)
        return ret;
    ret = avformat_find_stream_info(fmt, NULL);
    if (ret < 0)
        goto end;
    vidx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    if (vidx < 0) { ret = vidx; goto end; }

    dec = avcodec_alloc_context3(codec);
    if (!dec) { ret = AVERROR(ENOMEM); goto end; }
    ret = avcodec_parameters_to_context(dec, fmt->streams[vidx]->codecpar);
    if (ret < 0)
        goto end;
    dec->thread_count = 1;
    ret = avcodec_open2(dec, codec, NULL);
    if (ret < 0)
        goto end;

    pkt = av_packet_alloc();
    frame = av_frame_alloc();
    if (!pkt || !frame) { ret = AVERROR(ENOMEM); goto end; }

    while (got < idx) {
        ret = av_read_frame(fmt, pkt);
        if (ret == AVERROR_EOF)
            break;
        if (ret < 0)
            goto end;
        if (pkt->stream_index != vidx) { av_packet_unref(pkt); continue; }
        ret = avcodec_send_packet(dec, pkt);
        av_packet_unref(pkt);
        if (ret < 0 && ret != AVERROR(EAGAIN))
            goto end;
        while (1) {
            ret = avcodec_receive_frame(dec, frame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
                break;
            if (ret < 0)
                goto end;
            got++;
            if (got == idx) {
                *out = frame;
                frame = NULL;
                if (fmt_out)
                    *fmt_out = dec->pix_fmt;
                ret = 0;
                goto end;
            }
            av_frame_unref(frame);
        }
    }
    ret = AVERROR_EOF;
end:
    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    avformat_close_input(&fmt);
    return ret;
}

/* ------------------------------------------------------------------ */
/* 单条往返路径                                                        */
/* ------------------------------------------------------------------ */
typedef struct PathResult {
    int ok;
    int ret;
    char err[512];
    long diff;
    double ms;
    int n_timed;
} PathResult;

/*
 * 对 src_vk 做一次往返：src_vk -> mid -> dst_vk -> 下载，和 direct_sw 比较。
 * mid_hwfmt 是中间设备的像素格式（D3D11/CUDA），dst_frames 是回程 Vulkan 帧池。
 */
static void run_path(PathResult *r, const AVFrame *src_vk,
                     AVBufferRef *mid_frames, enum AVPixelFormat mid_hwfmt,
                     AVBufferRef *dst_frames, enum AVPixelFormat swfmt,
                     const AVFrame *direct_sw, int iters)
{
    AVFrame *mid = NULL, *dst = NULL, *sw = NULL;
    int ret;

    memset(r, 0, sizeof(*r));
    r->diff = -1;

    mid = av_frame_alloc();
    dst = av_frame_alloc();
    if (!mid || !dst) {
        r->ret = AVERROR(ENOMEM);
        snprintf(r->err, sizeof(r->err), "alloc frames: %s", errstr(r->ret));
        goto out;
    }

    for (int i = 0; i < iters + 1; i++) {
        int64_t it0 = av_gettime_relative();
        av_frame_unref(mid);
        av_frame_unref(dst);

        ret = av_hwframe_get_buffer(mid_frames, mid, 0);
        if (ret < 0) {
            r->ret = ret;
            snprintf(r->err, sizeof(r->err), "get mid frame: %s", errstr(ret));
            goto out;
        }
        /* XFER_CUDA_ONLY：先上传一次到 CUDA 帧，再用该帧做回程。
         * 上游 bug：从解码帧直接导出到 CUDA 失败时会破坏解码帧的 AVVkFrame
         * 内部状态（cu_sem 已被销毁但 internal 未清），之后再访问会段错误。
         * 这条路径只验证 Vulkan -> CUDA 方向的可用性（配合 disable_multiplane=1）。 */
        if (getenv("XFER_CUDA_ONLY")) {
            AVFrame *tmp = av_frame_alloc();
            if (!tmp) { r->ret = AVERROR(ENOMEM); goto out; }
            ret = av_hwframe_transfer_data(tmp, src_vk, 0);
            if (ret < 0) {
                av_frame_free(&tmp);
                r->ret = ret;
                snprintf(r->err, sizeof(r->err), "vk->sw: %s", errstr(ret));
                goto out;
            }
            ret = av_hwframe_transfer_data(mid, tmp, 0);
            av_frame_free(&tmp);
            if (ret < 0) {
                r->ret = ret;
                snprintf(r->err, sizeof(r->err), "sw->mid: %s%s%s",
                         errstr(ret), last_log()[0] ? " | " : "", last_log());
                goto out;
            }
        } else {
            ret = av_hwframe_transfer_data(mid, src_vk, 0);
            if (ret < 0) {
                r->ret = ret;
                snprintf(r->err, sizeof(r->err), "vk->mid: %s%s%s",
                         errstr(ret), last_log()[0] ? " | " : "", last_log());
                goto out;
            }
        }
        ret = av_hwframe_get_buffer(dst_frames, dst, 0);
        if (ret < 0) {
            r->ret = ret;
            snprintf(r->err, sizeof(r->err), "get dst frame: %s", errstr(ret));
            goto out;
        }
        ret = av_hwframe_transfer_data(dst, mid, 0);
        if (ret < 0) {
            r->ret = ret;
            snprintf(r->err, sizeof(r->err), "mid->vk: %s%s%s",
                     errstr(ret), last_log()[0] ? " | " : "", last_log());
            goto out;
        }
        /* 第一轮包含共享纹理/导入的惰性初始化，计时跳过 */
        if (i > 0) {
            r->ms += (av_gettime_relative() - it0) / 1000.0;
            r->n_timed++;
        }
    }
    if (r->n_timed)
        r->ms /= r->n_timed;

    ret = download_frame(&sw, dst);
    if (ret < 0) {
        r->ret = ret;
        snprintf(r->err, sizeof(r->err), "vk->sw download: %s", errstr(ret));
        goto out;
    }
    r->diff = compare_frames(direct_sw, sw, swfmt, direct_sw->width,
                             direct_sw->height);
    r->ok = 1;
out:
    av_frame_free(&mid);
    av_frame_free(&dst);
    av_frame_free(&sw);
}

/* ------------------------------------------------------------------ */
/* D3D11 <-> CUDA 直传（PR 第三个提交）                                 */
/* ------------------------------------------------------------------ */
static void run_d3d_cuda(PathResult *r, const AVFrame *src_vk,
                         AVBufferRef *d3d_frames, AVBufferRef *cuda_frames,
                         enum AVPixelFormat swfmt, const AVFrame *direct_sw,
                         int iters)
{
    AVFrame *d3d = NULL, *cuda = NULL, *d3d2 = NULL, *sw = NULL;
    int ret;

    memset(r, 0, sizeof(*r));
    r->diff = -1;

    d3d  = av_frame_alloc();
    cuda = av_frame_alloc();
    d3d2 = av_frame_alloc();
    if (!d3d || !cuda || !d3d2) {
        r->ret = AVERROR(ENOMEM);
        snprintf(r->err, sizeof(r->err), "alloc frames: %s", errstr(r->ret));
        goto out;
    }

    for (int i = 0; i < iters + 1; i++) {
        int64_t it0 = av_gettime_relative();
        av_frame_unref(d3d);
        av_frame_unref(cuda);
        av_frame_unref(d3d2);

        /* 先 vk -> d3d 作为已知内容（D3D11 路径本身单独验证过） */
        ret = av_hwframe_get_buffer(d3d_frames, d3d, 0);
        if (ret < 0) { r->ret = ret; snprintf(r->err, sizeof(r->err),
                        "get d3d frame: %s", errstr(ret)); goto out; }
        if (getenv("XFER_DIAG") && d3d->hw_frames_ctx && src_vk->hw_frames_ctx) {
            AVHWFramesContext *dfc = (AVHWFramesContext *)d3d->hw_frames_ctx->data;
            AVHWFramesContext *sfc = (AVHWFramesContext *)src_vk->hw_frames_ctx->data;
            AVVkFrame *v = (AVVkFrame *)src_vk->data[0];
            int nbi = 0;
            for (int k = 0; k < AV_NUM_DATA_POINTERS; k++)
                if (v && v->img[k]) nbi++;
            D3D11_TEXTURE2D_DESC dd = { 0 };
            if (d3d->data[0])
                ((ID3D11Texture2D *)d3d->data[0])->lpVtbl->GetDesc(
                    (ID3D11Texture2D *)d3d->data[0], &dd);
            fprintf(stderr, "DIAG d3d_sw=%s vk_sw=%s planes=%d vk_nb_img=%d "
                    "d3d_data1=%ld desc.fmt=%u w=%u h=%u arr=%u mip=%u samp=%u misc=%x "
                    "hwfc_wh=%dx%d dfc_wh=%dx%d frame_wh=%dx%d\n",
                    av_get_pix_fmt_name(dfc->sw_format),
                    av_get_pix_fmt_name(sfc->sw_format),
                    av_pix_fmt_count_planes(sfc->sw_format), nbi,
                    (long)(intptr_t)d3d->data[1],
                    dd.Format, dd.Width, dd.Height, dd.ArraySize, dd.MipLevels,
                    dd.SampleDesc.Count, dd.MiscFlags,
                    sfc->width, sfc->height, dfc->width, dfc->height,
                    src_vk->width, src_vk->height);
        }
        ret = av_hwframe_transfer_data(d3d, src_vk, 0);
        if (ret < 0) { r->ret = ret; snprintf(r->err, sizeof(r->err),
                        "vk->d3d: %s%s%s", errstr(ret),
                        last_log()[0] ? " | " : "", last_log()); goto out; }

        ret = av_hwframe_get_buffer(cuda_frames, cuda, 0);
        if (ret < 0) { r->ret = ret; snprintf(r->err, sizeof(r->err),
                        "get cuda frame: %s", errstr(ret)); goto out; }
        ret = av_hwframe_transfer_data(cuda, d3d, 0);
        if (ret < 0) { r->ret = ret; snprintf(r->err, sizeof(r->err),
                        "d3d->cuda: %s%s%s", errstr(ret),
                        last_log()[0] ? " | " : "", last_log()); goto out; }

        ret = av_hwframe_get_buffer(d3d_frames, d3d2, 0);
        if (ret < 0) { r->ret = ret; snprintf(r->err, sizeof(r->err),
                        "get d3d2 frame: %s", errstr(ret)); goto out; }
        ret = av_hwframe_transfer_data(d3d2, cuda, 0);
        if (ret < 0) { r->ret = ret; snprintf(r->err, sizeof(r->err),
                        "cuda->d3d: %s%s%s", errstr(ret),
                        last_log()[0] ? " | " : "", last_log()); goto out; }

        if (i > 0) {
            r->ms += (av_gettime_relative() - it0) / 1000.0;
            r->n_timed++;
        }
    }
    if (r->n_timed)
        r->ms /= r->n_timed;

    ret = download_frame(&sw, d3d2);
    if (ret < 0) {
        r->ret = ret;
        snprintf(r->err, sizeof(r->err), "d3d->sw download: %s", errstr(ret));
        goto out;
    }
    r->diff = compare_frames(direct_sw, sw, swfmt, direct_sw->width,
                             direct_sw->height);
    r->ok = 1;
out:
    av_frame_free(&d3d);
    av_frame_free(&cuda);
    av_frame_free(&d3d2);
    av_frame_free(&sw);
}

/* ------------------------------------------------------------------ */
/* 一组格式的矩阵                                                      */
/* ------------------------------------------------------------------ */
static void print_result(const char *fmt, const char *mode, const char *codec,
                         const char *vkdec, const char *swfmt,
                         const PathResult *d3d, const PathResult *cuda,
                         const PathResult *d3dcuda, long ref_diff,
                         const char *note)
{
    printf("RESULT\tfmt=%s\tmode=%s\tcodec=%s\tvkdec=%s\tswfmt=%s\t"
           "d3d11=%s\tcuda=%s\td3dcuda=%s\td3d11_diff=%ld\tcuda_diff=%ld\t"
           "d3dcuda_diff=%ld\tref_diff=%ld\td3d11_ms=%.3f\tcuda_ms=%.3f\t"
           "d3dcuda_ms=%.3f\tnote=%s\n",
           fmt, mode, codec, vkdec, swfmt,
           d3d->ok ? "ok" : "FAIL", cuda->ok ? "ok" : "FAIL",
           d3dcuda->ok ? "ok" : "FAIL",
           d3d->diff, cuda->diff, d3dcuda->diff, ref_diff,
           d3d->ms, cuda->ms, d3dcuda->ms, note);
    if (!d3d->ok && d3d->err[0])
        printf("ERR\tfmt=%s\tmode=%s\tpath=d3d11\tret=%d\terr=%s\n",
               fmt, mode, d3d->ret, d3d->err);
    if (!cuda->ok && cuda->err[0])
        printf("ERR\tfmt=%s\tmode=%s\tpath=cuda\tret=%d\terr=%s\n",
               fmt, mode, cuda->ret, cuda->err);
    if (!d3dcuda->ok && d3dcuda->err[0])
        printf("ERR\tfmt=%s\tmode=%s\tpath=d3dcuda\tret=%d\terr=%s\n",
               fmt, mode, d3dcuda->ret, d3dcuda->err);
}

static void run_one(Env *env, const char *fmtname, enum AVPixelFormat swfmt,
                    const AVFrame *vk_frame, int disp_w, int disp_h,
                    const char *mode,
                    const char *codec, const char *vkdec,
                    const AVFrame *ref_sw, const char *note)
{
    AVBufferRef *vk_frames = NULL, *d3d_frames = NULL, *cuda_frames = NULL;
    AVFrame *direct_sw = NULL;
    PathResult d3d = { .diff = -1 }, cuda = { .diff = -1 };
    PathResult d3dcuda = { .diff = -1 };
    char vkflags_note[64] = "";
    long ref_diff = -1;

    /* 回程用的 Vulkan 帧池 */
    vk_frames = make_frames(env->vk_dev, AV_PIX_FMT_VULKAN, swfmt,
                            env->w, env->h, 0,
                            AV_VK_FRAME_FLAG_DISABLE_MULTIPLANE);
    if (!vk_frames) {
        snprintf(vkflags_note, sizeof(vkflags_note), "vk frames pool FAIL");
        goto report;
    }

    if (download_frame(&direct_sw, vk_frame) < 0) {
        snprintf(vkflags_note, sizeof(vkflags_note), "direct download FAIL");
        goto report;
    }

    /* 参考帧（解码模式）：归一化后比较；合成模式 ref_sw == 上传源 */
    if (ref_sw) {
        enum AVPixelFormat nf = norm_fmt(swfmt);
        AVFrame *a = NULL, *b = NULL;
        if (nf != swfmt) {
            if (convert_frame(&a, direct_sw, nf) == 0 &&
                convert_frame(&b, ref_sw, nf) == 0)
                ref_diff = compare_frames(a, b, nf, disp_w, disp_h);
        } else {
            ref_diff = compare_frames(direct_sw, ref_sw, swfmt, disp_w, disp_h);
        }
        av_frame_free(&a);
        av_frame_free(&b);
    }

    /* D3D11 */
    d3d_frames = make_frames(env->d3d_dev, AV_PIX_FMT_D3D11, swfmt,
                             env->w, env->h, 0, 0);
    if (!d3d_frames) {
        d3d.ok = 0;
        d3d.ret = AVERROR(EINVAL);
        snprintf(d3d.err, sizeof(d3d.err), "d3d11 frames ctx init: %s",
                 last_log());
    } else {
        run_path(&d3d, vk_frame, d3d_frames, AV_PIX_FMT_D3D11, vk_frames,
                 swfmt, direct_sw, 5);
    }

    /* CUDA 帧池（先建好，供 D3D11<->CUDA 直传用） */
    cuda_frames = make_frames(env->cuda_dev, AV_PIX_FMT_CUDA, swfmt,
                              env->w, env->h, 4, 0);

    /* D3D11 <-> CUDA 直传（两边都必须可用）。
     * 注意顺序：CUDA 路径（下面）在导出失败时会破坏 src_vk 的帧状态，
     * 之后再对同一帧做传输会段错误（上游 bug），所以它必须放到最后。 */
    if (d3d_frames && cuda_frames && !getenv("XFER_NO_D3DCUDA")) {
        run_d3d_cuda(&d3dcuda, vk_frame, d3d_frames, cuda_frames, swfmt,
                     direct_sw, 5);
    } else {
        d3dcuda.ok = 0;
        d3dcuda.ret = AVERROR(ENOSYS);
        snprintf(d3dcuda.err, sizeof(d3dcuda.err),
                 getenv("XFER_NO_D3DCUDA") ? "skipped (XFER_NO_D3DCUDA)" :
                 "needs both d3d11 and cuda frames ctx");
    }

    /* CUDA（放最后：失败会破坏 src_vk，后面不能再碰它） */
    if (getenv("XFER_NO_CUDA")) {
        cuda.ok = 0;
        cuda.ret = AVERROR(ENOSYS);
        snprintf(cuda.err, sizeof(cuda.err), "skipped (XFER_NO_CUDA)");
    } else if (!cuda_frames) {
        cuda.ok = 0;
        cuda.ret = AVERROR(EINVAL);
        snprintf(cuda.err, sizeof(cuda.err), "cuda frames ctx init: %s",
                 last_log());
    } else {
        run_path(&cuda, vk_frame, cuda_frames, AV_PIX_FMT_CUDA, vk_frames,
                 swfmt, direct_sw, 5);
    }

report:
    print_result(fmtname, mode, codec, vkdec,
                 av_get_pix_fmt_name(swfmt), &d3d, &cuda, &d3dcuda, ref_diff,
                 vkflags_note[0] ? vkflags_note : note);
    av_frame_free(&direct_sw);
    av_buffer_unref(&vk_frames);
    av_buffer_unref(&d3d_frames);
    av_buffer_unref(&cuda_frames);
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */
static void usage(const char *p)
{
    fprintf(stderr,
        "usage: %s --fmt <name> [--file <path>] [--idx N] [--w W] [--h H]\n"
        "       [--no-synth] [--no-multiplane]\n"
        "  --fmt        目标像素格式（nv12/p010/yuv444p/yuv444p10/gbrp/bgra/rgba/x2bgr10/nv24/p410）\n"
        "  --file       用 Vulkan hwaccel 解码该文件（解码模式）\n"
        "  --idx        取第几帧（默认 5）\n"
        "  --w/--h      合成帧尺寸（默认 1280x720）\n"
        "  --no-synth   只跑解码模式\n"
        "  --no-multiplane  不设置 disable_multiplane=1\n"
        "环境变量：\n"
        "  XFER_DEBUG=1      打印 ffmpeg 日志（TRACE 级）\n"
        "  XFER_DIAG=1       打印帧/纹理尺寸诊断\n"
        "  XFER_CUDA_ONLY=1  CUDA 往返改为 vk->sw->CUDA 再回程（绕开上游崩溃）\n"
        "  XFER_NO_CUDA=1    跳过 CUDA 路径\n"
        "  XFER_NO_D3DCUDA=1 跳过 D3D11<->CUDA 直传\n",
        p);
}

int main(int argc, char **argv)
{
    const char *fmtname = NULL, *file = NULL;
    int idx = 5, w = 1280, h = 720;
    int do_synth = 1, disable_multiplane = 1;
    Env env = { 0 };
    AVDictionary *opts = NULL;
    enum AVPixelFormat swfmt;
    int ret;

    av_log_set_callback(log_cb);
    if (getenv("XFER_DEBUG"))
        av_log_set_level(AV_LOG_TRACE);

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--fmt") && i + 1 < argc)        fmtname = argv[++i];
        else if (!strcmp(argv[i], "--file") && i + 1 < argc)  file = argv[++i];
        else if (!strcmp(argv[i], "--idx") && i + 1 < argc)   idx = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--w") && i + 1 < argc)     w = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--h") && i + 1 < argc)     h = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--no-synth"))              do_synth = 0;
        else if (!strcmp(argv[i], "--no-multiplane"))         disable_multiplane = 0;
        else { usage(argv[0]); return 2; }
    }
    if (!fmtname) { usage(argv[0]); return 2; }
    swfmt = fmt_by_name(fmtname);
    if (swfmt == AV_PIX_FMT_NONE) {
        fprintf(stderr, "unknown format: %s\n", fmtname);
        return 2;
    }
    env.swfmt = swfmt;
    env.w = w;
    env.h = h;

    /* Vulkan 设备：默认 index 0 */
    if (disable_multiplane)
        av_dict_set(&opts, "disable_multiplane", "1", 0);
    ret = av_hwdevice_ctx_create(&env.vk_dev, AV_HWDEVICE_TYPE_VULKAN,
                                 "0", opts, 0);
    av_dict_free(&opts);
    if (ret < 0) {
        printf("FATAL\tvk device: %d %s\n", ret, errstr(ret));
        return 1;
    }
    ret = av_hwdevice_ctx_create_derived(&env.d3d_dev,
                                         AV_HWDEVICE_TYPE_D3D11VA,
                                         env.vk_dev, 0);
    if (ret < 0) {
        printf("FATAL\td3d11 derive: %d %s | %s\n", ret, errstr(ret), last_log());
        return 1;
    }
    ret = av_hwdevice_ctx_create_derived(&env.cuda_dev,
                                         AV_HWDEVICE_TYPE_CUDA,
                                         env.vk_dev, 0);
    if (ret < 0) {
        printf("FATAL\tcuda derive: %d %s | %s\n", ret, errstr(ret), last_log());
        return 1;
    }

    /* 解码模式 */
    if (file) {
        AVFrame *vk_frame = NULL;
        char codec[64] = "?", why[512] = "";
        ret = decode_vk(file, env.vk_dev, idx, &vk_frame, codec, sizeof(codec),
                        why, sizeof(why));
        if (ret < 0) {
            /* 解码失败：仍然报告，然后用流自身像素格式做合成对照 */
            AVFrame *sw = NULL;
            enum AVPixelFormat sf = AV_PIX_FMT_NONE;
            char swf[64] = "?";
            int sret = decode_sw(file, idx, &sw, &sf);
            if (sret == 0) {
                snprintf(swf, sizeof(swf), "%s", av_get_pix_fmt_name(sw->format));
                if (sw->width) { w = sw->width; h = sw->height; }
            }
            printf("RESULT\tfmt=%s\tmode=decode\tcodec=%s\tvkdec=FAIL(%s)\t"
                   "swfmt=%s\td3d11=na\tcuda=na\td3dcuda=na\td3d11_diff=-1\tcuda_diff=-1\td3dcuda_diff=-1\t"
                   "ref_diff=-1\td3d11_ms=0\tcuda_ms=0\td3dcuda_ms=0\tnote=decode-failed\n",
                   fmtname, codec, why[0] ? why : errstr(ret), swf);
            av_frame_free(&sw);
        } else {
            AVHWFramesContext *fc = (AVHWFramesContext *)vk_frame->hw_frames_ctx->data;
            enum AVPixelFormat real = fc->sw_format;
            int disp_w = vk_frame->width, disp_h = vk_frame->height;
            AVFrame *ref = NULL;
            enum AVPixelFormat rfmt = AV_PIX_FMT_NONE;
            char swf[64] = "?";
            int sret;

            /* 中间帧池必须用解码器帧上下文的尺寸（coded 高度可能被 32 对齐，
             * 例如 720 视频的 Vulkan 帧是 736），否则 D3D11/CUDA 传输会因
             * desc.Height < hwfc->height 被拒（静默 ENOSYS）。 */
            env.w = w = fc->width;
            env.h = h = fc->height;

            sret = decode_sw(file, idx, &ref, &rfmt);
            if (sret < 0) {
                av_frame_free(&ref);
                ref = NULL;
            }
            snprintf(swf, sizeof(swf), "%s", av_get_pix_fmt_name(real));
            /* 若真实 sw_format 与请求格式不同（例如 444 解码成 nv24），
             * 以真实格式为准，并注明。 */
            char note[256] = "";
            if (real != swfmt)
                snprintf(note, sizeof(note), "decode-swsfmt-differs(req=%s)", fmtname);
            run_one(&env, fmtname, real, vk_frame, disp_w, disp_h, "decode",
                    codec, "ok", ref, note);
            av_frame_free(&ref);
        }
        av_frame_free(&vk_frame);
    }

    /* 合成模式 */
    if (do_synth) {
        AVFrame *sw = NULL, *vk = NULL;
        AVBufferRef *vk_frames = NULL;
        ret = make_pattern_frame(&sw, swfmt, w, h);
        if (ret < 0) {
            printf("RESULT\tfmt=%s\tmode=synth\tcodec=synth\tvkdec=na\t"
                   "swfmt=%s\td3d11=na\tcuda=na\td3dcuda=na\td3d11_diff=-1\tcuda_diff=-1\td3dcuda_diff=-1\t"
                   "ref_diff=-1\td3d11_ms=0\tcuda_ms=0\td3dcuda_ms=0\tnote=pattern-fail(%s)\n",
                   fmtname, fmtname, errstr(ret));
        } else {
            vk_frames = make_frames(env.vk_dev, AV_PIX_FMT_VULKAN, swfmt,
                                    w, h, 0, AV_VK_FRAME_FLAG_DISABLE_MULTIPLANE);
            if (!vk_frames) {
                printf("RESULT\tfmt=%s\tmode=synth\tcodec=synth\tvkdec=na\t"
                       "swfmt=%s\td3d11=na\tcuda=na\td3dcuda=na\td3d11_diff=-1\tcuda_diff=-1\td3dcuda_diff=-1\t"
                       "ref_diff=-1\td3d11_ms=0\tcuda_ms=0\td3dcuda_ms=0\t"
                       "note=vk-frames-pool-FAIL(%s)\n",
                       fmtname, fmtname, last_log());
            } else {
                vk = av_frame_alloc();
                if (!vk || av_hwframe_get_buffer(vk_frames, vk, 0) < 0 ||
                    av_hwframe_transfer_data(vk, sw, 0) < 0) {
                    printf("RESULT\tfmt=%s\tmode=synth\tcodec=synth\tvkdec=na\t"
                           "swfmt=%s\td3d11=na\tcuda=na\td3dcuda=na\td3d11_diff=-1\tcuda_diff=-1\td3dcuda_diff=-1\t"
                           "ref_diff=-1\td3d11_ms=0\tcuda_ms=0\td3dcuda_ms=0\t"
                           "note=vk-upload-FAIL(%s)\n",
                           fmtname, fmtname, last_log());
                } else {
                    run_one(&env, fmtname, swfmt, vk, w, h, "synth",
                            "synth", "n/a", sw, "");
                }
                av_frame_free(&vk);
            }
            av_buffer_unref(&vk_frames);
        }
        av_frame_free(&sw);
    }

    av_buffer_unref(&env.vk_dev);
    av_buffer_unref(&env.d3d_dev);
    av_buffer_unref(&env.cuda_dev);
    return 0;
}
