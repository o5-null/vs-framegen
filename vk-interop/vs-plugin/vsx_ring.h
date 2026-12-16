/*
 * vsx_ring.h — VS 导出帧的记录结构，插件（生产者）与宿主（消费者）共用。
 *
 * 插件在工作进程里与 VS 同住一个进程，宿主通过 LoadLibrary 加载同一个 DLL，
 * 因此静态全局变量天然共享；用互斥量保护的环形队列做无锁外的最小同步。
 *
 * 句柄所有权（Windows NT handle）：内存/信号量句柄每次导出都是新句柄，
 * 消费者 import 成功后必须 CloseHandle；本模块不代为关闭。
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VSX_MAX_PLANES 4
#define VSX_RING_CAP 16
#define VSX_ABI_VERSION 1

/* 一个平面的导出信息 */
typedef struct VsxPlane {
    int32_t  plane;         /* 平面索引 */
    int32_t  apiFormat;     /* VSVulkanPlaneInfo 对应的 VkFormat（仅日志） */
    uint32_t bufferSize;    /* 该平面线性字节数 */
    uint32_t width;         /* 平面宽（texel） */
    uint32_t height;        /* 平面高 */
    uint64_t memoryId;      /* VS 侧分配标识，可作 import 缓存键 */
    uint64_t offset;        /* 在该句柄内存中的偏移 */
    uint64_t size;          /* 导出句柄覆盖的字节数 */
    uint64_t allocSize;     /* 整个分配的大小（导入 OPAQUE_WIN32 必须给） */
    int64_t  handle;        /* NT HANDLE（内存） */
    int32_t  handleType;    /* VkExternalMemoryHandleTypeFlagBits */
    int32_t  _pad;
    uint32_t memTypeIndex;  /* VS 导出分配的内存类型，导入时必须一致 */
} VsxPlane;

/* 一帧的导出信息 */
typedef struct VsxFrame {
    uint64_t seq;           /* 生产者递增序号（也用作 done 值） */
    int32_t  n;             /* VS 帧号 */
    int32_t  nplanes;
    int32_t  width, height;
    int32_t  colorFamily;   /* VSColorFamily */
    int32_t  bitsPerSample; /* 8/10/12/16 */

    /* 读取前必须等 (readyHandle, readyValue)；句柄为 0 表示已就绪 */
    int64_t  readyHandle;
    int32_t  readyHandleType;
    int32_t  _pad2;
    uint64_t readyValue;

    /* 读完（拷贝提交）后必须在该时间线上 signal doneValue */
    int64_t  doneHandle;
    int32_t  doneHandleType;
    int32_t  _pad3;
    uint64_t doneValue;

    VsxPlane planes[VSX_MAX_PLANES];
} VsxFrame;

/* 消费者接口：返回 1 表示环形队列可用（插件已初始化） */
int  vsx_ring_ready(void);
/* 返回 1 取到一帧；0 超时；-1 插件未初始化 */
int  vsx_ring_pop(VsxFrame *out, int timeout_ms);
/* 消费者放弃一帧（例如 VO 关闭），插件侧仍会 signal done，避免核心一直等 */
int  vsx_ring_drop(uint64_t seq);
/* 软复位（保留 VS 图）时：关掉队列里尚未被 pop 的记录句柄并清空队列，返回被丢弃的条数。
 * 调用者必须保证此刻没有在飞回调（即所有已请求帧的回调已返回）。 */
int  vsx_ring_flush(void);
void vsx_ring_stats(uint64_t *pushed, uint64_t *popped, uint64_t *dropped);

#ifdef __cplusplus
}
#endif
