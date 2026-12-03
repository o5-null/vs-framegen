/*
 * pk_abi.h - ABI 5 的 canonical 契约（mpv 滤镜 playkit <-> vdlssg.dll / vvfg.dll）
 *
 * 本文件是 ABI 5 的唯一定义来源。存在两份逐字节完全相同的副本：
 *   canonical: E:\code\dlssg-vfi\vs-dlssg\src\pk_abi.h
 *   copy     : E:\code\dlssg-vfi\mpv-src\video\filter\pk_abi.h
 * 两份内容必须逐字节一致（含本注释、空行与换行风格）。修改流程：两侧同时改，
 * 然后在两侧各跑一次编译。只改一侧会导致结构体布局在进程两侧不一致 —— 那是
 * 未定义行为（写越界 / 读到错误字段 / DEVICE_REMOVED），不是"可能有问题"。
 *
 * 设计约束（与 docs/playkit-rewrite-design-2026-11-28.md §3.2 一致）：
 *   - C 布局、自然对齐、无 #pragma pack、只含定宽整数与指针；
 *   - 每个结构体首字段为 struct_size，调用方必须在调用前填好；
 *   - 所有 reserved 字段必须为 0，引擎不得依赖其内容；
 *   - 布局断言在 x64 下按 doc §3.2 的偏移与 sizeof 逐项检查。
 *
 * 本文件只含类型与常量声明，不含任何函数实现。
 */

#ifndef VDLSSG_PK_ABI_H
#define VDLSSG_PK_ABI_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 兼容 C11 与 C++11 的静态断言 */
#if defined(__cplusplus)
#  define VDLSSG_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#  define VDLSSG_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#if defined(__cplusplus)
#  define VDLSSG_ALIGNOF(type) alignof(type)
#else
#  define VDLSSG_ALIGNOF(type) _Alignof(type)
#endif

#define VDLSSG_BRIDGE_ABI 5

/* caps.flags 能力位 */
#define VDLSSG_CAP_ASYNC             0x0001u  /* submit/wait/poll/result 可用（bridge dispatch 线程） */
#define VDLSSG_CAP_YUV_OUT           0x0002u  /* 引擎可直写 NV12/P010 */
#define VDLSSG_CAP_SCENE_CUT         0x0004u  /* result.scene_cut 有效 */
#define VDLSSG_CAP_RECONFIGURE       0x0008u  /* 尺寸/格式可原地重配 */
#define VDLSSG_CAP_MULTI_OUTSTANDING 0x0010u  /* bridge 队列可容纳 >1 个未完成 ticket（引擎仍串行） */
#define VDLSSG_CAP_LUID              0x0020u  /* 按 LUID 选卡 */
#define VDLSSG_CAP_RESET             0x0040u  /* reset 会清历史 */
#define VDLSSG_CAP_FENCE             0x0080u  /* 接受 VDLSSG_IN_FENCE（共享 fence 排序）；ABI 5 必置 */
#define VDLSSG_CAP_SETTINGS          0x0100u  /* desc 的 scene/duplicate/mode 会生效（ABI 5 起） */

/* desc.flags 位：调用方要求引擎静默（不打印调试行）。只影响日志，不影响结果。 */
#define VDLSSG_DESC_QUIET            0x00000100u

/* 可选导出 vdlssg_bridge_set_wakeup 的回调类型：ticket 完成时在 dispatch 线程调用。
 * 它是可选符号，旧 DLL 没有时滤镜退回阻塞 wait（能力位不宣告）。 */
typedef void (*vdlssg_wakeup_fn)(void* user);

/* input.flags 位 */
#define VDLSSG_IN_FENCE  0x0001u              /* input->fence_handle/fence_value 有效；ABI 4 必置 */

/* caps.out_format_mask 位 */
#define VDLSSG_OUT_NV12  0x01u
#define VDLSSG_OUT_P010  0x02u
#define VDLSSG_OUT_RGBA8 0x04u

/* 所有 int 返回值的取值（result.status 与各导出函数的 int 返回） */
enum vdlssg_status {
    VDLSSG_OK = 0,
    VDLSSG_E_INVALID_ARG   = 1,
    VDLSSG_E_ABI           = 2,
    VDLSSG_E_FORMAT        = 3,      /* 共享纹理 desc 与声明不符 */
    VDLSSG_E_ADAPTER       = 4,
    VDLSSG_E_DEVICE_REMOVED = 5,
    VDLSSG_E_ENGINE        = 6,
    VDLSSG_E_TIMEOUT       = 7,
    VDLSSG_E_UNSUPPORTED   = 8,
    VDLSSG_E_BUSY          = 9,
    VDLSSG_E_OOM           = 10,
    VDLSSG_E_CANCELLED     = 11
};

/* caps.engine 取值 */
enum vdlssg_engine {
    VDLSSG_ENGINE_DLSS = 1,
    VDLSSG_ENGINE_XESS = 2,
    VDLSSG_ENGINE_VFG  = 3,
    VDLSSG_ENGINE_FSR4 = 4
};

/* 48 bytes, align 4 */
struct vdlssg_bridge_caps {
    uint32_t struct_size;      /*  0 = sizeof(struct vdlssg_bridge_caps) */
    uint32_t abi;              /*  4 = 4 */
    uint32_t engine;           /*  8 enum vdlssg_engine */
    uint32_t max_multi;        /* 12 引擎单次能出的最大帧数（含源帧） */
    uint32_t max_outstanding;  /* 16 bridge 队列可容纳的未完成 ticket 数（>=1）；引擎仍一次执行一个 */
    uint32_t out_format_mask;  /* 20 VDLSSG_OUT_* 位图 */
    uint32_t flags;            /* 24 VDLSSG_CAP_* */
    uint32_t reserved[5];      /* 28..47 必须为 0 */
};

/* 56 bytes, align 4 */
struct vdlssg_bridge_format {
    uint32_t struct_size;      /*  0 = 56 */
    uint32_t width;            /*  4 */
    uint32_t height;           /*  8 */
    uint32_t dxgi_format;      /* 12 DXGI_FORMAT_NV12(103) / P010(104) */
    uint32_t bits;             /* 16 8 / 10 */
    uint32_t sub_w;            /* 20 2 */
    uint32_t sub_h;            /* 24 2 */
    uint32_t full_range;       /* 28 0 = studio, 1 = full */
    int32_t  matrix;           /* 32 VS 编号 1/5/6/7/9/10 */
    int32_t  primaries;        /* 36 元数据 */
    int32_t  transfer;         /* 40 元数据 */
    uint32_t chroma_location;  /* 44 0 = left */
    uint32_t reserved[2];      /* 48..55 必须为 0 */
};

/* 168 bytes, align 8（x64） */
struct vdlssg_bridge_desc {
    uint32_t struct_size;             /*   0 = 168 */
    uint32_t abi;                     /*   4 = 4 */
    const wchar_t *proxy_dir;         /*   8 可为 NULL；指向引擎 DLL 搜索目录 */
    uint32_t luid_low;                /*  16 */
    uint32_t luid_high;               /*  20 */
    uint32_t adapter_index;           /*  24 0xFFFFFFFF = 按 LUID 解析 */
    uint32_t flags;                   /*  28 bit8 = VDLSSG_DESC_QUIET；其余保留必须 0 */
    struct vdlssg_bridge_format in;   /*  32..87 */
    struct vdlssg_bridge_format out;  /*  88..143 */
    uint32_t max_multi;               /* 144 滤镜请求的上限，引擎按自身能力夹紧 */
    /* ABI 5 起 reserved[5] 的后半段改作设置；0 表示关闭该项判定。 */
    float scene_threshold;            /* 148 切镜阈值 0..1，0 关闭；滤镜默认 0.12 */
    float duplicate_threshold;        /* 152 去重阈值 0..1，0 关闭；滤镜默认 0.005 */
    uint32_t mode;                    /* 156 0 low / 1 medium / 2 high；无档位的引擎忽略 */
    uint32_t reserved[2];             /* 160..167 必须为 0 */
};

/* 80 bytes, align 8（x64） */
struct vdlssg_bridge_input {
    void *prev_handle;                /*  0 源帧 N-1 的 NT 共享句柄（NV12/P010） */
    void *cur_handle;                 /*  8 源帧 N */
    void *const *out_handles;         /* 16 out_count 个 NT 共享句柄 */
    uint32_t out_count;               /* 24 = multi - 1 */
    uint32_t multi;                   /* 28 该对的总输出帧数（含源帧） */
    int64_t  pair_index;              /* 32 单调递增；seek 后归 0 */
    uint64_t stream_id;               /* 40 来自 vdlssg_bridge_stream */
    uint32_t flags;                   /* 48 VDLSSG_IN_* 位；ABI 4 必须含 FENCE */
    uint32_t reserved0;               /* 52 必须为 0 */
    void *fence_handle;               /* 56 滤镜 ID3D11Fence 的 NT 共享句柄 */
    uint64_t fence_value;             /* 64 该对输入拷贝完成值（滤镜在 submit 前 Signal） */
    uint64_t reserved[1];             /* 72 必须为 0 */
};

/* 48 bytes, align 4 */
struct vdlssg_bridge_result {
    uint32_t struct_size;      /*  0 = 48 */
    int32_t  status;           /*  4 enum vdlssg_status */
    uint32_t frames_written;   /*  8 实际写入的帧数（成功时 == out_count） */
    uint32_t scene_cut;        /* 12 1 = 该对判定为切镜，滤镜必须丢弃生成帧 */
    float    cut_diff;         /* 16 切镜判定的差值（诊断/测试） */
    float    wall_ms;          /* 20 */
    float    gpu_ms;           /* 24 */
    float    evaluate_ms;      /* 28 */
    uint32_t reserved[4];      /* 32..47 必须为 0 */
};

/* ---- 布局断言：与 doc §3.2 的偏移表逐项对应 ---- */

VDLSSG_STATIC_ASSERT(sizeof(struct vdlssg_bridge_caps) == 48,
                     "vdlssg_bridge_caps must be 48 bytes");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_caps, struct_size) == 0,
                     "caps.struct_size must be at offset 0");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_caps, max_outstanding) == 16,
                     "caps.max_outstanding must be at offset 16");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_caps, reserved) == 28,
                     "caps.reserved must be at offset 28");

VDLSSG_STATIC_ASSERT(sizeof(struct vdlssg_bridge_format) == 56,
                     "vdlssg_bridge_format must be 56 bytes");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_format, struct_size) == 0,
                     "format.struct_size must be at offset 0");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_format, matrix) == 32,
                     "format.matrix must be at offset 32");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_format, reserved) == 48,
                     "format.reserved must be at offset 48");

VDLSSG_STATIC_ASSERT(sizeof(struct vdlssg_bridge_desc) == 168,
                     "vdlssg_bridge_desc must be 168 bytes");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_desc, struct_size) == 0,
                     "desc.struct_size must be at offset 0");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_desc, proxy_dir) == 8,
                     "desc.proxy_dir must be at offset 8");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_desc, in) == 32,
                     "desc.in must be at offset 32");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_desc, out) == 88,
                     "desc.out must be at offset 88");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_desc, max_multi) == 144,
                     "desc.max_multi must be at offset 144");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_desc, scene_threshold) == 148,
                     "desc.scene_threshold must be at offset 148");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_desc, duplicate_threshold) == 152,
                     "desc.duplicate_threshold must be at offset 152");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_desc, mode) == 156,
                     "desc.mode must be at offset 156");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_desc, reserved) == 160,
                     "desc.reserved must be at offset 160");

VDLSSG_STATIC_ASSERT(sizeof(struct vdlssg_bridge_input) == 80,
                     "vdlssg_bridge_input must be 80 bytes");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_input, out_handles) == 16,
                     "input.out_handles must be at offset 16");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_input, pair_index) == 32,
                     "input.pair_index must be at offset 32");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_input, flags) == 48,
                     "input.flags must be at offset 48");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_input, fence_handle) == 56,
                     "input.fence_handle must be at offset 56");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_input, fence_value) == 64,
                     "input.fence_value must be at offset 64");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_input, reserved) == 72,
                     "input.reserved must be at offset 72");

VDLSSG_STATIC_ASSERT(sizeof(struct vdlssg_bridge_result) == 48,
                     "vdlssg_bridge_result must be 48 bytes");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_result, struct_size) == 0,
                     "result.struct_size must be at offset 0");
VDLSSG_STATIC_ASSERT(offsetof(struct vdlssg_bridge_result, scene_cut) == 12,
                     "result.scene_cut must be at offset 12");

/* 对齐要求：不一致同样会让两侧偏移不同 */
VDLSSG_STATIC_ASSERT(VDLSSG_ALIGNOF(struct vdlssg_bridge_caps) == 4,
                     "caps must be 4-byte aligned");
VDLSSG_STATIC_ASSERT(VDLSSG_ALIGNOF(struct vdlssg_bridge_format) == 4,
                     "format must be 4-byte aligned");
VDLSSG_STATIC_ASSERT(VDLSSG_ALIGNOF(struct vdlssg_bridge_result) == 4,
                     "result must be 4-byte aligned");
VDLSSG_STATIC_ASSERT(VDLSSG_ALIGNOF(struct vdlssg_bridge_desc) == 8,
                     "desc must be 8-byte aligned");
VDLSSG_STATIC_ASSERT(VDLSSG_ALIGNOF(struct vdlssg_bridge_input) == 8,
                     "input must be 8-byte aligned");

/* 指针宽度的前提：两侧必须同为 64 位构建 */
VDLSSG_STATIC_ASSERT(sizeof(void *) == 8,
                     "pk_abi.h requires a 64-bit build on both sides");

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* VDLSSG_PK_ABI_H */
