/*
 * vsxexport — VapourSynth 滤镜插件：把 GPU 驻留帧的显存导出给外部 API（这里给 mpv）。
 *
 * 背景：VapourSynth 只允许在滤镜的 getframe 里用 getExportableFrameFilter() 取得
 * "可导出帧"，应用侧（VSScript 宿主）无法自行导出（实测 exportGPUPlane 报错
 * "Only a plane handed to the foreign API can be exported"）。因此必须有一个插件
 * 站在图里，把帧的显存句柄、就绪/完成时间线通过环形队列交给宿主。
 *
 * 契约：
 *   1. getframe 里 getExportableFrameFilter(n, src, frameCtx)
 *   2. 逐平面 getGPUPlane + exportGPUPlane
 *   3. 就绪信号量 exportGPUSemaphore（按 VkSemaphore 缓存句柄）
 *   4. 全部成功后 push 记录，再逐平面 setGPUPlaneProducer(frame, plane, doneTimeline, seq)
 *   5. 返回该帧；核心在宿主的 done 时间线到达 seq 前不会复用平面内存
 *   6. 宿主读完后在 done 时间线上 signal seq（NT 句柄见记录）
 *
 * 失败/超时：环形队列满会阻塞生产者（背压）；超过 10 s 视为宿主消失，
 * 该帧照常返回但记录丢弃（原型限制，见 vsx_ring.h）。
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#define VS_USE_LATEST_API
#include "VapourSynth4.h"
#include "VSVulkan4.h"

#include "vsx_ring.h"

#ifndef VS_EXTERNAL_API
#define VS_EXTERNAL_API(ret) __declspec(dllexport) ret
#endif

#define VSX_NS "vsxexport"
#define VSX_IDENTIFIER "com.vapoursynth.vsxexport"

/* 待归还 take 帧的 FIFO 深度：每次导出调用开头都会扫描。实测 fmParallel 下 VS 会
 * 抢跑到 ~8 帧（宿主侧 max_requests 之上），8 条会溢出——溢出即丢指针，那条帧只能
 * 留给 core teardown，也就钉住一块 128 MB 池分配（见 results/bisect-core-rebuild-crash.md）。
 * 32 条足以吸收突发；正常只积压 1-2 条。 */
#define VSX_PF_CAP 32

static const VSAPI *g_vs;
static const VSVULKANAPI *g_vk;

/* ---------------- 环形队列（进程内共享） ---------------- */

static SRWLOCK g_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_cond = CONDITION_VARIABLE_INIT;
static VsxFrame g_ring[VSX_RING_CAP];
// 每条记录对应的 take 帧（getExportableFrameFilter 取来、永不回 core）。
// 只有「还没被宿主 pop 走」的记录才留在这里；core 重建时按它逐个 freeFrame
// （I3/D9：不释放则每个 core 钉住一整块 128 MB）。
// 宿主最近一次 pop 走的 seq：vsxFree 用它判断 pending 帧的 done 对是否可能已推进
// （没被 pop 的帧宿主永远不会 signal，freeFrame 会无限阻塞）。
static int g_head, g_tail, g_count;
static uint64_t g_pushed, g_popped, g_dropped;
/* 宿主最近一次 pop 走的 seq。FIFO 顺序即 seq 顺序，所以 seq <= 它就意味着「宿主取过
 * 这一帧」。vsxFree 用它区分两种未确认帧：宿主从没取过（永远不会 signal，producer 对
 * 永远不推进）和取过但没确认（可能还有提交在路上）。 */
static uint64_t g_last_popped_seq;
static int g_inited;
static uint64_t g_seq;

// 只登记导出记录；take 帧的归还不在这里（见 pf FIFO 与 ring_discard_locked）。
static void ring_push(const VsxFrame *f)
{
    AcquireSRWLockExclusive(&g_lock);
    // 队列满：等消费者；10 秒后放弃记录（帧仍返回，原型阶段接受）
    ULONGLONG t0 = GetTickCount64();
    while (g_count >= VSX_RING_CAP) {
        ReleaseSRWLockExclusive(&g_lock);
        if (GetTickCount64() - t0 > 10000) {
            AcquireSRWLockExclusive(&g_lock);
            g_dropped++;
            ReleaseSRWLockExclusive(&g_lock);
            return;
        }
        Sleep(1);
        AcquireSRWLockExclusive(&g_lock);
    }
    g_ring[g_tail] = *f;
    // 记录与 take 帧同槽：core 重建时按这个指针归还（见 ring_discard_locked）。
    g_tail = (g_tail + 1) % VSX_RING_CAP;
    g_count++;
    g_pushed++;
    ReleaseSRWLockExclusive(&g_lock);
    WakeAllConditionVariable(&g_cond);
}

// I6/D15：core 重建（seek）时要丢掉队列里还没被消费的记录，必须先把每条记录
// 自己持有的 NT 句柄关掉——readyHandle/doneHandle/每平面内存句柄都是本模块
// DuplicateHandle/exportGPUPlane 出来的新句柄，宿主没来得及 import 就丢记录，
// 不关就是每次 seek 漏一批（实测 55 s / 11 次重建 +7489）。
// 只关本记录自己的导出句柄；VS 的平面内存本身由核心回收，这里不碰——重建瞬间
// 可能还有一帧在飞。调用者必须持有 g_lock。
// I3/D9：这里**不 freeFrame**。队列里剩下的记录都属于上一代 core：要么宿主根本
// 没 pop（done 永远不会 signal，freeFrame 会无限等），要么 core 已经在销毁、帧
// 内存随 allocator 一起回收——此时再 freeFrame 既是 use-after-free 风险，也是
// 我们上一轮第 4-5 次重建挂死的直接来源。真正的归还由实例的 pf FIFO 负责
// （按 done 时间线当前值判断，见 pf_scan）。
static void ring_discard_locked(const VSAPI *vsapi)
{
    (void)vsapi;
    for (int i = 0; i < g_count; i++) {
        int idx = (g_head + i) % VSX_RING_CAP;
        VsxFrame *f = &g_ring[idx];
        if (f->readyHandle)
            CloseHandle((HANDLE)(intptr_t)f->readyHandle);
        if (f->doneHandle)
            CloseHandle((HANDLE)(intptr_t)f->doneHandle);
        int np = f->nplanes;
        if (np < 0)
            np = 0;
        if (np > VSX_MAX_PLANES)
            np = VSX_MAX_PLANES;
        for (int p = 0; p < np; p++)
            if (f->planes[p].handle)
                CloseHandle((HANDLE)(intptr_t)f->planes[p].handle);
        memset(f, 0, sizeof(*f));
    }
    g_head = g_tail = g_count = 0;
}

VS_EXTERNAL_API(int) vsx_ring_ready(void)
{
    return g_inited;
}

VS_EXTERNAL_API(int) vsx_ring_pop(VsxFrame *out, int timeout_ms)
{
    if (!g_inited)
        return -1;
    AcquireSRWLockExclusive(&g_lock);
    ULONGLONG t0 = GetTickCount64();
    while (g_count == 0) {
        if (timeout_ms <= 0) {
            ReleaseSRWLockExclusive(&g_lock);
            return 0;
        }
        if (GetTickCount64() - t0 >= (ULONGLONG)timeout_ms) {
            ReleaseSRWLockExclusive(&g_lock);
            return 0;
        }
        ReleaseSRWLockExclusive(&g_lock);
        SleepConditionVariableSRW(&g_cond, &g_lock, 20, 0);
        AcquireSRWLockExclusive(&g_lock);
    }
    *out = g_ring[g_head];
    g_last_popped_seq = out->seq;
    // 记录已被宿主取走：take 帧的归还由实例的 pf FIFO 负责（按 done 时间线
    // 当前值非阻塞判断），这里只清槽位，绝不在这里 freeFrame。
    g_head = (g_head + 1) % VSX_RING_CAP;
    g_count--;
    g_popped++;
    ReleaseSRWLockExclusive(&g_lock);
    return 1;
}

VS_EXTERNAL_API(int) vsx_ring_drop(uint64_t seq)
{
    (void)seq;
    AcquireSRWLockExclusive(&g_lock);
    g_dropped++;
    ReleaseSRWLockExclusive(&g_lock);
    return 1;
}

VS_EXTERNAL_API(int) vsx_ring_flush(void)
{
    AcquireSRWLockExclusive(&g_lock);
    int n = g_count;
    ring_discard_locked(g_vs);
    ReleaseSRWLockExclusive(&g_lock);
    return n;
}

VS_EXTERNAL_API(void) vsx_ring_stats(uint64_t *pushed, uint64_t *popped, uint64_t *dropped)
{
    AcquireSRWLockExclusive(&g_lock);
    if (pushed) *pushed = g_pushed;
    if (popped) *popped = g_popped;
    if (dropped) *dropped = g_dropped;
    ReleaseSRWLockExclusive(&g_lock);
}

/* 宿主最近一次 pop 走的 seq（0 = 还没取过任何记录）。 */
static uint64_t ring_last_popped(void)
{
    AcquireSRWLockShared(&g_lock);
    uint64_t seq = g_last_popped_seq;
    ReleaseSRWLockShared(&g_lock);
    return seq;
}

/* ---------------- 滤镜实例 ---------------- */

struct VsxInstance {
    VSNode *src;
    VSVideoInfo vi;
    VSCore *core;
    VSGPUTimeline *done_tl;
    VkSemaphore done_sem;
    intptr_t done_handle;
    int done_type;

    /* 就绪信号量句柄缓存：按 VkSemaphore 指针复用，句柄随帧持有而有效 */
    struct {
        VkSemaphore sem;
        intptr_t handle;
        int type;
    } ready_cache[8];
    int nready;

    /* I3/D9（导出侧）：从图里 take 走的导出帧必须归还，否则每个 core 钉住一块
     * 128 MB 池分配，累计 ~35 块后驱动在下一次 core 初始化里段错误
     * （results/bisect-core-rebuild-crash.md）。
     * getframe 里只做「能还就还」（非阻塞，避免在请求路径上等 done）：
     *   published == 0：core 从不等待这一帧（还没发布 done 对就失败/丢弃），直接还；
     *   published == 1：只有 done 时间线当前值 >= seq 才还，否则留到下次扫描。
     * 剩下的在 vsxFree 里强制归还（见 pf_release_teardown）：core 销毁不回收仍被
     * take 的帧，而 vsxFree 时 core 还活着，是最后一个能安全 freeFrame 的点。
     * fmParallel 下多个 VS 工作线程会同时进出，FIFO 由 pf_lock 保护；
     * freeFrame 在锁外做。 */
    struct {
        const VSFrame *f;
        uint64_t seq;
        int published;
    } pf[VSX_PF_CAP];
    int npf;
    SRWLOCK pf_lock;
    /* done 时间线的本地导入副本，只为读当前值（I3/D9）。state：0 未尝试，
     * 1 可用，-1 导入失败（退化为「不释放 + 一条 WARN」，不阻塞）。 */
    VkDevice vkdev;
    VkSemaphore done_sem_vk;
    int done_sem_state;
    PFN_vkGetSemaphoreCounterValue get_sem_value;
    /* 只用于 vsxFree 的 500 ms 有界等待（pf_release_teardown）。 */
    PFN_vkWaitSemaphores wait_sems;
    /* 宿主从没取过的帧在 vsxFree 里补 signal，让 freeFrame 不会在 producer 对上无限等。 */
    PFN_vkSignalSemaphore signal_sem;
};

static int export_ready(struct VsxInstance *ins, VkSemaphore sem, int64_t *out_handle,
                        int *out_type)
{
    if (!sem) {
        *out_handle = 0;
        *out_type = 0;
        return 1;
    }
    for (int i = 0; i < ins->nready; i++) {
        if (ins->ready_cache[i].sem == sem) {
            // 每次都给一个新句柄：消费者 import 后会 CloseHandle
            HANDLE dup = NULL;
            if (!DuplicateHandle(GetCurrentProcess(),
                                 (HANDLE)(intptr_t)ins->ready_cache[i].handle,
                                 GetCurrentProcess(), &dup, 0, FALSE,
                                 DUPLICATE_SAME_ACCESS))
                return 0;
            *out_handle = (int64_t)(intptr_t)dup;
            *out_type = ins->ready_cache[i].type;
            return 1;
        }
    }
    if (ins->nready >= 8)
        return 0;
    VSVulkanExportedSemaphore es = { 0 };
    char msg[256] = { 0 };
    if (g_vk->exportGPUSemaphore(ins->core, sem, &es, msg, sizeof msg))
        return 0;
    ins->ready_cache[ins->nready].sem = sem;
    ins->ready_cache[ins->nready].handle = es.handle;
    ins->ready_cache[ins->nready].type = es.handleType;
    ins->nready++;
    // 记录里必须是独立副本：缓存里的原始句柄归实例所有，由 vsxFree 关闭（I6/D15）。
    // 直接把 es.handle 交出去会让宿主和实例同时拥有它，宿主 close 后实例再关一次
    // 就是双重关闭（句柄值可能已被别人复用）。
    HANDLE dup = NULL;
    if (!DuplicateHandle(GetCurrentProcess(), (HANDLE)(intptr_t)es.handle,
                         GetCurrentProcess(), &dup, 0, FALSE,
                         DUPLICATE_SAME_ACCESS))
        return 0;
    *out_handle = (int64_t)(intptr_t)dup;
    *out_type = es.handleType;
    return 1;
}

static int g_debug = -1;
#define DBG(...) do { if (g_debug < 0) g_debug = getenv("VSX_DEBUG") != NULL; \
                      if (g_debug) { fprintf(stderr, "[vsx] " __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* ---------------- 诊断开关（全部默认关 = 改动前行为） ----------------
 * 仅用于把「core 重建时 nvoglv64.dll+0xb89019 SIGSEGV」二分到具体环节。
 * 一次只开一个；不设置时行为与改动前完全一致。 */
static int vsx_env_on(const char *name)
{
    const char *v = getenv(name);
    return v && v[0] && v[0] != '0';
}

struct VsxFlags {
    int no_free;        /* VSX_NO_FREE=1      ：永不 freeFrame */
    int free_now;       /* VSX_FREE_NOW=1     ：take 后立刻归还，不等 done（不安全） */
    int no_producer;    /* VSX_NO_PRODUCER=1  ：不导 done 句柄、不发布 producer 对 */
    int no_handle_dup;  /* VSX_NO_HANDLE_DUP=1：pf_ensure_sem 不复制/不导入时间线 */
    int plain_frame;    /* VSX_PLAIN_FRAME=1  ：完全不导出，返回普通帧 */
    int host_done;      /* VSX_HOST_DONE=1    ：不发布 producer 对（host ready），读完成走 waitGPUFrame */
};

static const struct VsxFlags *vsx_flags(void)
{
    static struct VsxFlags f;
    static int inited;
    if (!inited) {
        inited = 1;
        f.no_free       = vsx_env_on("VSX_NO_FREE");
        f.free_now      = vsx_env_on("VSX_FREE_NOW");
        f.no_producer   = vsx_env_on("VSX_NO_PRODUCER");
        f.no_handle_dup = vsx_env_on("VSX_NO_HANDLE_DUP");
        f.plain_frame   = vsx_env_on("VSX_PLAIN_FRAME");
        f.host_done     = vsx_env_on("VSX_HOST_DONE");
    }
    return &f;
}

/* I3/D9：把实例的 done 时间线导入成本地 VkSemaphore，只为读当前值。一次即可；
 * 失败只降级（state=-1），调用方据此退化为「不释放」，绝不回退到阻塞式 freeFrame。
 * 导入用的是 VS 导出的 done 句柄的**副本**：VS 那一份仍归实例，vsxFree 关它。 */
static int pf_ensure_sem(struct VsxInstance *ins)
{
    /* 诊断：VSX_NO_HANDLE_DUP —— 不复制 done 句柄、不 vkCreateSemaphore/导入，
     * 直接走「查询不可用」分支（pf_scan 因此保留已发布帧，不归还）。 */
    if (vsx_flags()->no_handle_dup) {
        ins->done_sem_state = -1;
        return 0;
    }
    if (ins->done_sem_state)
        return ins->done_sem_state > 0;
    ins->done_sem_state = -1;
    if (!ins->done_handle || !ins->done_tl || !g_vk)
        return 0;
    VSVulkanCoreHandles h;
    memset(&h, 0, sizeof h);
    char msg[256] = { 0 };
    if (g_vk->getVulkanHandles(ins->core, &h, msg, sizeof msg) || !h.device)
        return 0;
    ins->vkdev = h.device;
    ins->get_sem_value = (PFN_vkGetSemaphoreCounterValue)
        h.getInstanceProcAddr(h.instance, "vkGetSemaphoreCounterValue");
    if (!ins->get_sem_value)
        return 0;
    /* 只给 vsxFree 的 500 ms 有界等待用；缺了也能跑，退化为「不等待直接还 + WARN」。 */
    ins->wait_sems = (PFN_vkWaitSemaphores)
        h.getInstanceProcAddr(h.instance, "vkWaitSemaphores");
    ins->signal_sem = (PFN_vkSignalSemaphore)
        h.getInstanceProcAddr(h.instance, "vkSignalSemaphore");
    PFN_vkImportSemaphoreWin32HandleKHR imp = (PFN_vkImportSemaphoreWin32HandleKHR)
        h.getInstanceProcAddr(h.instance, "vkImportSemaphoreWin32HandleKHR");
    if (!imp)
        return 0;
    VkSemaphoreTypeCreateInfo tci = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = 0,
    };
    VkSemaphoreCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &tci,
    };
    VkSemaphore sem = VK_NULL_HANDLE;
    if (vkCreateSemaphore(ins->vkdev, &sci, NULL, &sem) != VK_SUCCESS)
        return 0;
    HANDLE dup = NULL;
    if (!DuplicateHandle(GetCurrentProcess(), (HANDLE)(intptr_t)ins->done_handle,
                         GetCurrentProcess(), &dup, 0, FALSE,
                         DUPLICATE_SAME_ACCESS)) {
        vkDestroySemaphore(ins->vkdev, sem, NULL);
        return 0;
    }
    VkImportSemaphoreWin32HandleInfoKHR isi = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR,
        .semaphore = sem,
        .handleType = (VkExternalSemaphoreHandleTypeFlagBits)ins->done_type,
        .handle = dup,
    };
    VkResult rc = imp(ins->vkdev, &isi);
    CloseHandle(dup);
    if (rc != VK_SUCCESS) {
        vkDestroySemaphore(ins->vkdev, sem, NULL);
        return 0;
    }
    ins->done_sem_vk = sem;
    ins->done_sem_state = 1;
    return 1;
}

/* 非阻塞扫描 FIFO，归还已经安全的 take 帧。返回仍留在队列里的条数。
 * 「安全」的定义见 struct VsxInstance 里 pf 的注释：未发布 done 的帧 core 从不等，
 * 已发布的帧要求时间线当前值 >= seq（消费者已 signal，core 不会再等）。
 * 查询失败时已发布的一律留下——宁可让 core 销毁时回收，也不阻塞。 */
static int pf_scan(struct VsxInstance *ins, const VSAPI *vsapi)
{
    /* 诊断：VSX_NO_FREE —— 永不归还 take 帧（core 销毁时回收，跨 core 不累积）。 */
    if (vsx_flags()->no_free)
        return ins->npf;

    const VSFrame *free_list[VSX_PF_CAP];
    int nfree = 0, keep = 0, query_ok = 0;
    uint64_t cur = 0;

    AcquireSRWLockExclusive(&ins->pf_lock);
    if (ins->npf > 0 && pf_ensure_sem(ins) &&
        ins->get_sem_value(ins->vkdev, ins->done_sem_vk, &cur) == VK_SUCCESS)
        query_ok = 1;
    for (int i = 0; i < ins->npf; i++) {
        if (!ins->pf[i].published || (query_ok && cur >= ins->pf[i].seq)) {
            free_list[nfree++] = ins->pf[i].f;
        } else {
            ins->pf[keep].f = ins->pf[i].f;
            ins->pf[keep].seq = ins->pf[i].seq;
            ins->pf[keep].published = ins->pf[i].published;
            keep++;
        }
    }
    ins->npf = keep;
    ReleaseSRWLockExclusive(&ins->pf_lock);

    // 锁外释放：freeFrame 上面的判据已经保证不会无限等，但仍不在锁里做。
    for (int i = 0; i < nfree; i++)
        vsapi->freeFrame(free_list[i]);
    if (keep > 0 && !query_ok)
        DBG("pf_scan: done timeline query unavailable, %d frame(s) kept", keep);
    return keep;
}

/* 登记一个 take 帧等待归还。返回 0 表示 FIFO 满（调用方必须自己 freeFrame，
 * 此时帧一定未发布 done，不会阻塞）。 */
static int pf_push(struct VsxInstance *ins, const VSFrame *f, uint64_t seq,
                   int published)
{
    int ok = 0;
    AcquireSRWLockExclusive(&ins->pf_lock);
    if (ins->npf < VSX_PF_CAP) {
        ins->pf[ins->npf].f = f;
        ins->pf[ins->npf].seq = seq;
        ins->pf[ins->npf].published = published;
        ins->npf++;
        ok = 1;
    }
    ReleaseSRWLockExclusive(&ins->pf_lock);
    return ok;
}

/* 累计统计：导入表饱和时用来判断是「出货快」还是「回收慢」。 */
static int g_imp_miss;
static int g_imp_hit;
static int g_pf_overflow;

/* vsxFree 专用：core 销毁前把 FIFO 里剩下的 take 帧**强制归还**。
 *
 * 为什么必须在这里还：二分（results/bisect-core-rebuild-crash.md）证明 core teardown
 * 不回收仍被 take 的帧——每个 core 因此钉住一块 128 MB 池分配，累计 ~35 块后驱动在
 * 下一次 core 的 Vulkan 初始化里段错误（nvoglv64.dll+0xb89019）。vsxFree 在
 * vf_vapoursynth.c:760（vfgpu_destroy）里执行，此时 core 还活着、宿主侧提交也已
 * vkDeviceWaitIdle，是最后一个能安全 freeFrame 的点。
 *
 * 判据：
 *   1. published == 0：core 从不等待这一帧（还没发布 producer 对），直接还；
 *   2. published == 1 且 done 时间线当前值 >= seq：宿主已确认，直接还；
 *   3. published == 1 但还没推进：宿主的 done 是异步 vkQueueSubmit，最多等 500 ms
 *      （时间线单调，只等最大的那个 seq，等到它就覆盖全部），**超时也还**，并打一条
 *      WARN 说明宿主未确认即回收、core 正在销毁。
 */
static void pf_release_teardown(struct VsxInstance *ins, const VSAPI *vsapi)
{
    const VSFrame *frames[VSX_PF_CAP];
    uint64_t seqs[VSX_PF_CAP];
    int pubs[VSX_PF_CAP];
    int n = 0;

    AcquireSRWLockExclusive(&ins->pf_lock);
    for (int i = 0; i < ins->npf; i++) {
        frames[n] = ins->pf[i].f;
        seqs[n] = ins->pf[i].seq;
        pubs[n] = ins->pf[i].published;
        n++;
    }
    ins->npf = 0;
    ReleaseSRWLockExclusive(&ins->pf_lock);
    if (n == 0)
        return;

    uint64_t cur = 0;
    int query_ok = 0;
    if (pf_ensure_sem(ins) &&
        ins->get_sem_value(ins->vkdev, ins->done_sem_vk, &cur) == VK_SUCCESS)
        query_ok = 1;
    uint64_t last_popped = ring_last_popped();

    /* 只等「宿主取过但还没确认」的帧：宿主的 done 是异步 vkQueueSubmit，最多等 500 ms
     * （时间线单调，等到最大的那个 seq 就覆盖全部）。宿主从没取过的 seq 永远不会有
     * 提交，等它只是白等——那些走下面的补 signal 路径。 */
    uint64_t maxseq = 0;
    int pending = 0;
    for (int i = 0; i < n; i++) {
        if (pubs[i] && (!query_ok || cur < seqs[i]) && seqs[i] <= last_popped) {
            pending++;
            if (seqs[i] > maxseq)
                maxseq = seqs[i];
        }
    }

    int waited = 0, reached = 0;
    if (pending > 0 && ins->wait_sems && ins->done_sem_vk) {
        VkSemaphoreWaitInfo wi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = 1,
            .pSemaphores = &ins->done_sem_vk,
            .pValues = &maxseq,
        };
        VkResult rc = ins->wait_sems(ins->vkdev, &wi, 500000000ull); /* 500 ms */
        waited = 1;
        reached = (rc == VK_SUCCESS);
        if (query_ok)
            ins->get_sem_value(ins->vkdev, ins->done_sem_vk, &cur);
    }
    /* 宿主要么从没取走这一帧（seq > 最近一次 pop），要么取走了却在 500 ms 里没确认
     * （它的 done 提交丢了或永远不来）：两种情况的 producer 对都不会推进，而 freeFrame
     * 会在 VSPlaneData 析构里按 UINT64_MAX 等这个对——不补一条 host signal 就是挂死
     * （实测「take frame seq=N not confirmed → reclaiming」之后 mpv 永久冻结）。
     * 安全前提：本函数只有 vsxFree（core 销毁）一个调用点，而 interop 宿主在那个点
     * 之前已经 vkDeviceWaitIdle，队列里不可能还有本代的 done 提交在飞，所以补 signal
     * 不会撞值；vkSignalSemaphore 的「不得与在飞队列 signal 撞值」由此成立。
     * VSX_NO_RECLAIM_SIGNAL=1 保留旧行为，供 A/B 与排查用。 */
    uint64_t signal_to = 0;
    if (!vsx_env_on("VSX_NO_RECLAIM_SIGNAL")) {
        for (int i = 0; i < n; i++) {
            int done = !pubs[i] || (query_ok && cur >= seqs[i]) || reached;
            if (!done && seqs[i] > signal_to)
                signal_to = seqs[i];
        }
    }
    uint64_t cur_before = cur;
    int signalled = 0;
    if (signal_to > cur && ins->signal_sem && ins->done_sem_vk) {
        VkSemaphoreSignalInfo si = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
            .semaphore = ins->done_sem_vk,
            .value = signal_to,
        };
        if (ins->signal_sem(ins->vkdev, &si) == VK_SUCCESS) {
            signalled = 1;
            cur = signal_to;
        }
    }
    if (signalled)
        fprintf(stderr, "[vsx] WARN: vsxFree: take frame seq=%llu unconfirmed "
                "(done counter=%llu, host_taken=%d), host-signalled and reclaiming during "
                "core teardown\n",
                (unsigned long long)signal_to, (unsigned long long)cur_before,
                signal_to <= last_popped);

    int freed = 0, unconfirmed = 0;
    for (int i = 0; i < n; i++) {
        int done = !pubs[i];
        if (!done && query_ok && cur >= seqs[i])
            done = 1;
        if (!done && reached)   /* 等到最大 seq，覆盖全部 pending 条目 */
            done = 1;
        if (!done) {
            unconfirmed++;
            fprintf(stderr, "[vsx] WARN: vsxFree: take frame seq=%llu not confirmed "
                    "(done counter=%llu, wait=%s, host_taken=%d), reclaiming during "
                    "core teardown\n",
                    (unsigned long long)seqs[i], (unsigned long long)cur,
                    !waited ? "unavailable" : "timeout",
                    seqs[i] <= last_popped);
        }
        vsapi->freeFrame(frames[i]);
        freed++;
    }
    if (vsx_env_on("VSX_PF_LOG"))
        fprintf(stderr, "[vsx] vsxFree: npf=%d freed=%d unconfirmed=%d cur=%llu "
                "query=%d waited=%d reached=%d signalled=%d overflow_total=%d\n",
                n, freed, unconfirmed, (unsigned long long)cur, query_ok, waited,
                reached, signalled, g_pf_overflow);
}

static const VSFrame *VS_CC vsxGetFrame(int n, int activationReason, void *instanceData,
                                       void **frameData, VSFrameContext *frameCtx,
                                       VSCore *core, const VSAPI *vsapi)
{
    struct VsxInstance *ins = instanceData;
    (void)frameData;

    if (activationReason == arInitial) {
        vsapi->requestFrameFilter(n, ins->src, frameCtx);
        return NULL;
    }
    if (activationReason != arAllFramesReady)
        return NULL;

    /* 诊断：VSX_PLAIN_FRAME —— 完全不导出（不 take、不 exportGPUPlane、不发布
     * producer 对），只返回普通帧。为让宿主（mpv 侧不改，按环里的记录走 GPU
     * 路径）不 5 s 超时，仍推一条空记录（nplanes=0、无句柄）：消费者据此走完
     * setup/submit，拿到一张空帧，核心重建节奏不受影响。 */
    if (vsx_flags()->plain_frame) {
        const VSFrame *pf = vsapi->getFrameFilter(n, ins->src, frameCtx);
        if (!pf)
            return NULL;
        VsxFrame rec;
        memset(&rec, 0, sizeof rec);
        rec.seq = ++g_seq;
        rec.n = n;
        rec.nplanes = 0;
        DBG("getframe n=%d: PLAIN_FRAME (no export), pushed empty record", n);
        ring_push(&rec);
        return pf;
    }

    // 归还已经安全的导出帧（I3/D9）：只还「未发布 done」或「时间线已推进到 seq」
    // 的帧，查询失败就留着，绝不在这里阻塞（见 pf 的注释与 pf_scan）。
    pf_scan(ins, vsapi);

    char msg[512] = { 0 };
    const VSFrame *f = NULL;
    DBG("getframe n=%d: before getExportableFrameFilter", n);
    f = g_vk->getExportableFrameFilter(n, ins->src, frameCtx, msg, sizeof msg);
    DBG("getframe n=%d: after getExportableFrameFilter f=%p msg=%s", n, (void *)f, msg);
    if (!f) {
        vsapi->setFilterError(msg[0] ? msg : "getExportableFrameFilter failed", frameCtx);
        return NULL;
    }
    /* 诊断：VSX_PF_LOG 时每帧打印 take 帧指针。mpv 侧 pop 的 seq 与这里 n 的对应关系
       只能靠指针身份核对（导出帧地址 = 导入/映射的那块池分配）。 */
    if (vsx_env_on("VSX_PF_LOG"))
        fprintf(stderr, "[vsx] take n=%d seq=%llu f=%p\n", n, (unsigned long long)(g_seq + 1),
                (const void *)f);

    const VSVideoFormat *fmt = vsapi->getVideoFrameFormat(f);
    int nplanes = fmt ? fmt->numPlanes : 0;
    int chromaW = fmt ? fmt->subSamplingW : 0;
    int chromaH = fmt ? fmt->subSamplingH : 0;

    VsxFrame rec;
    memset(&rec, 0, sizeof rec);
    rec.seq = ++g_seq;
    rec.n = n;
    rec.nplanes = nplanes;
    rec.width = ins->vi.width;
    rec.height = ins->vi.height;
    rec.colorFamily = fmt ? fmt->colorFamily : 0;
    rec.bitsPerSample = fmt ? fmt->bitsPerSample : 0;
    {
        HANDLE dup = NULL;
        rec.doneHandle = 0;
        rec.doneHandleType = ins->done_type;
        /* 诊断：VSX_NO_PRODUCER —— 不把 done 句柄交给宿主（宿主拿不到 done 对）。 */
        if (!vsx_flags()->no_producer && ins->done_handle &&
            DuplicateHandle(GetCurrentProcess(), (HANDLE)(intptr_t)ins->done_handle,
                            GetCurrentProcess(), &dup, 0, FALSE,
                            DUPLICATE_SAME_ACCESS))
            rec.doneHandle = (int64_t)(intptr_t)dup;
    }
    rec.doneValue = rec.seq;

    /* D16：同一帧各平面共用一个 ready 信号量/值（见下面第一遍里的注释），所以
     * 每帧只导出一次句柄。原实现把 export_ready 放在平面循环里：nplanes=3 时
     * DuplicateHandle 出 3 个副本，只有最后写进记录的那个随帧被宿主关闭，
     * 前 2 个永久泄漏——720p 实测 DxgkSharedSyncObject +2.0/帧。
     * 平面 0 的 PlaneInfo 提前取一次（纯查询），循环里 p==0 直接复用。 */
    VSVulkanPlaneInfo pi0;
    int have_pi0 = 0;
    if (nplanes > 0) {
        memset(&pi0, 0, sizeof pi0);
        if (g_vk->getGPUPlane(f, 0, &pi0)) {
            vsapi->setFilterError("getGPUPlane failed (frame not GPU resident?)", frameCtx);
            // 这一帧没有向 core 发布过 done 对，core 不会等，可以立即归还。
            if (!vsx_flags()->no_free)
                vsapi->freeFrame(f);
            return NULL;
        }
        have_pi0 = 1;
        int64_t rh = 0;
        int rt = 0;
        if (!export_ready(ins, pi0.readySemaphore, &rh, &rt)) {
            vsapi->setFilterError("export ready semaphore failed", frameCtx);
            if (!vsx_flags()->no_free)
                vsapi->freeFrame(f);
            return NULL;
        }
        // 覆盖前保险：记录刚 memset，这里正常是 0；将来若有人在这条路径上重写，
        // 先把旧句柄关掉，别再漏一个。
        if (rec.readyHandle)
            CloseHandle((HANDLE)(intptr_t)rec.readyHandle);
        rec.readyHandle = rh;
        rec.readyHandleType = rt;
        rec.readyValue = pi0.readyValue;
    }

    // 第一遍：全部导出，失败就整帧放弃（不留半发布的平面）
    for (int p = 0; p < nplanes && p < VSX_MAX_PLANES; p++) {
        VSVulkanPlaneInfo pi;
        memset(&pi, 0, sizeof pi);
        if (p == 0 && have_pi0) {
            pi = pi0;
        } else if (g_vk->getGPUPlane(f, p, &pi)) {
            vsapi->setFilterError("getGPUPlane failed (frame not GPU resident?)", frameCtx);
            // 这一帧没有向 core 发布过 done 对，core 不会等，可以立即归还。
            if (!vsx_flags()->no_free)
                vsapi->freeFrame(f);
            return NULL;
        }
        // 一致性断言：宿主只按一个 (sem, value) 等待，各平面必须一致。不一致时
        // 只等 plane 0 的：色度平面可能在其 producer 真正就绪前被读取（读到上一帧
        // 内容/撕裂），这里只告警一次、不静默改成「等最后一个」。
        if (p > 0 && (pi.readySemaphore != pi0.readySemaphore ||
                      pi.readyValue != pi0.readyValue)) {
            static int ready_mismatch_warned;
            if (!ready_mismatch_warned) {
                ready_mismatch_warned = 1;
                fprintf(stderr, "[vsx] WARN: n=%d plane %d ready=(%p,%llu) differs "
                        "from plane 0 (%p,%llu); host waits on plane 0 only — chroma "
                        "may be read before it is ready\n", n, p,
                        (void *)pi.readySemaphore, (unsigned long long)pi.readyValue,
                        (void *)pi0.readySemaphore, (unsigned long long)pi0.readyValue);
            }
        }
        VSVulkanExportedMemory em = { 0 };
        msg[0] = 0;
        if (g_vk->exportGPUPlane(f, p, &em, msg, sizeof msg)) {
            vsapi->setFilterError(msg[0] ? msg : "exportGPUPlane failed", frameCtx);
            // 同上：还没发布 done 对，立即归还（core 不会等这一帧），不进 FIFO。
            if (!vsx_flags()->no_free)
                vsapi->freeFrame(f);
            return NULL;
        }
        DBG("getframe n=%d plane %d: exportGPUPlane ok id=%llu off=%llu size=%llu alloc=%llu memType=%u htype=0x%x", n, p,
            (unsigned long long)em.memoryId, (unsigned long long)em.offset, (unsigned long long)em.size,
            (unsigned long long)em.memorySize, em.memoryTypeIndex, em.handleType);
        VsxPlane *op = &rec.planes[p];
        op->plane = p;
        op->bufferSize = (uint32_t)pi.bufferSize;
        // 平面 0 全尺寸，色度平面按 log2 下采样，alpha 平面（存在时）全尺寸
        int sub = (p == 1 || p == 2) && nplanes >= 3;
        op->width = ins->vi.width >> (sub ? chromaW : 0);
        op->height = ins->vi.height >> (sub ? chromaH : 0);
        op->memoryId = em.memoryId;
        op->offset = em.offset;
        op->size = em.size;
        op->allocSize = em.memorySize;
        op->handle = (int64_t)em.handle;
        op->handleType = em.handleType;
        op->memTypeIndex = em.memoryTypeIndex;
        // 同一帧各平面共用一个 ready 信号量/值：已在循环前导出并写入 rec，
        // 这里不再逐平面覆盖（D16：每平面一次就是每帧漏 nplanes-1 个句柄）。
    }

    // 第二遍：把宿主的读取完成发布在“已交出”的输入帧平面上（核心据此复用内存）
    static int no_done = -1;
    if (no_done < 0) no_done = getenv("VSX_NO_DONE") != NULL;
    const struct VsxFlags *fl = vsx_flags();
    /* VSX_HOST_DONE：按 VSVulkan4.h:626-643 的规则，producer 对必须是「信号已在路上」的
     * 值；用 done_tl 的话信号要等主机线程另起一次 submit 才到，而等它的地方正握着 core
     * 的锁，形成必须靠主机线程才能解开的等待。这里发布 NULL = 平面按 host ready 处理
     * （同 time-0 图像布局），读完成改由消费者在 take 帧上 waitGPUFrame 落地。 */
    /* 诊断：VSX_FREE_NOW 不发布 producer 对（否则立刻 freeFrame 会等 done 而死锁）；
     * VSX_NO_PRODUCER / VSX_HOST_DONE 也不发布。都让 core 从不等这一帧。 */
    int publish = !no_done && !fl->no_producer && !fl->free_now && !fl->host_done &&
                  !getenv("VSX_DEFAULT_PRODUCER");
    if (publish) {
        for (int p = 0; p < nplanes && p < VSX_MAX_PLANES; p++)
            g_vk->setGPUPlaneProducer(f, p, ins->done_tl, rec.seq);
    } else if (getenv("VSX_DEFAULT_PRODUCER")) {
        /* 诊断：VSX_DEFAULT_PRODUCER=1 —— 完全不碰 producer 对，保持 core 自己发布的
           默认 done 信号量（旧版本的行为），用来测「谁发布 producer 对」是否复位源。 */
        DBG("getframe n=%d: leaving core-default producer pairs (VSX_DEFAULT_PRODUCER)", n);
    } else if (fl->host_done) {
        for (int p = 0; p < nplanes && p < VSX_MAX_PLANES; p++)
            g_vk->setGPUPlaneProducer(f, p, NULL, 0);
        DBG("getframe n=%d: publishing host-ready producer pairs (VSX_HOST_DONE)", n);
    } else if (no_done) {
        DBG("getframe n=%d: skipping setGPUPlaneProducer (VSX_NO_DONE)", n);
    } else if (fl->no_producer) {
        DBG("getframe n=%d: skipping setGPUPlaneProducer (VSX_NO_PRODUCER)", n);
    } else {
        DBG("getframe n=%d: skipping setGPUPlaneProducer (VSX_FREE_NOW)", n);
    }

    DBG("getframe n=%d: pushing ring (planes=%d %ux%u seq=%llu readyValue=%llu doneValue=%llu stride0=%u)", n, nplanes,
        rec.planes[0].width, rec.planes[0].height, (unsigned long long)rec.seq,
        (unsigned long long)rec.readyValue, (unsigned long long)rec.doneValue,
        rec.planes[0].bufferSize / (rec.planes[0].height ? rec.planes[0].height : 1));
    ring_push(&rec);

    // getExportableFrameFilter 取到的帧永不再回到核心，必须返回一个新帧
    // 用输入帧做属性源，保留 _DurationNum/_DurationDen、_Matrix 等
    VSFrame *out = g_vk->newGPUVideoFrame(fmt, ins->vi.width, ins->vi.height,
                                          f, core);
    DBG("getframe n=%d: returning new frame %p", n, (void *)out);
    /* I3/D9：交出的这一帧登记到非阻塞 FIFO，下一次调用开头再按时间线判断能否还。
     * VSX_NO_DONE 是诊断开关：没发布 done 时 core 不知道我们何时读完，释放会
     * 读到被复用的内存，保持旧行为（不归还，仅调试用）。
     * VSX_DEFAULT_PRODUCER 时不登记：core 用的是自己的 done 信号量，我们的时间线永远
     * 不会推进，FIFO 会一路堆到上限再走溢出路径。 */
    if (getenv("VSX_DEFAULT_PRODUCER")) {
        DBG("getframe n=%d: take frame left to core (VSX_DEFAULT_PRODUCER)", n);
    } else if (fl->free_now) {
        /* 诊断：VSX_FREE_NOW —— take 后立刻归还，不等 done。未发布 producer 对
         * 时 core 不会等这一帧，freeFrame 立即返回。不安全：宿主可能读到已回收
         * 的内存；只为观察崩溃是否消失。 */
        if (!fl->no_free)
            vsapi->freeFrame(f);
    } else if (!no_done && !fl->no_producer) {
        // host_done 时 core 不等这一帧（发布的是 host ready 对），可以立即归还；
        // 正常路径仍按 done 时间线在 FIFO 里等宿主确认。
        if (!pf_push(ins, f, rec.seq, 1)) {
            uint64_t cur = 0;
            if (pf_ensure_sem(ins) &&
                ins->get_sem_value(ins->vkdev, ins->done_sem_vk, &cur) == VK_SUCCESS &&
                cur >= rec.seq) {
                g_imp_hit++;
                vsapi->freeFrame(f);
                DBG("getframe n=%d: pf FIFO full, frame already confirmed, freed", n);
            } else {
                g_pf_overflow++;
                DBG("getframe n=%d: pf FIFO full, take frame left to core", n);
            }
        }
    } else {
        DBG("getframe n=%d: take frame left to core (no producer)", n);
    }
    return out;
}

static void VS_CC vsxFree(void *instanceData, VSCore *core, const VSAPI *vsapi)
{
    struct VsxInstance *ins = instanceData;
    /* I3/D9（修订）：take 帧必须归还。core 销毁**不会**回收仍被 take 的帧（二分：
     * results/bisect-core-rebuild-crash.md），漏一个就钉住一整块 128 MB 池分配，
     * 累计 ~35 次重建后驱动段错误。此时 core 还活着、宿主已 vkDeviceWaitIdle，
     * 是最后一个能 freeFrame 的点，所以在这里强制归还（最多等 done 500 ms）。 */
    pf_release_teardown(ins, vsapi);
    if (ins->done_sem_vk)
        vkDestroySemaphore(ins->vkdev, ins->done_sem_vk, NULL);
    // exportGPUSemaphore 每次返回一个新 NT 句柄，所有权在本实例：不关则每次
    // core 重建都漏一套（done + ready_cache，I6/D15）。
    if (ins->done_handle)
        CloseHandle((HANDLE)(intptr_t)ins->done_handle);
    for (int i = 0; i < ins->nready; i++)
        if (ins->ready_cache[i].handle)
            CloseHandle((HANDLE)(intptr_t)ins->ready_cache[i].handle);
    if (ins->done_tl)
        g_vk->freeGPUTimeline(ins->done_tl);
    vsapi->freeNode(ins->src);
    free(ins);
}

/* 函数入口：创建滤镜节点 */
static void VS_CC vsxCreate(const VSMap *in, VSMap *out, void *userData, VSCore *core,
                            const VSAPI *vsapi)
{
    (void)userData;
    int err = 0;

    // seek 后 VS core 会被重建，而本模块是常驻的（VapourSynthPluginInit2 里 PIN
    // 住，见文件末尾）。上一代 core 留在环里的记录指向已经销毁的 VkDeviceMemory
    // 和已关闭的句柄，宿主再 import 必然失败，所以每次重建都清空队列（I6/D8）；
    // 清之前先把记录自己持有的 NT 句柄关掉（I6/D15）。
    AcquireSRWLockExclusive(&g_lock);
    ring_discard_locked(vsapi);
    ReleaseSRWLockExclusive(&g_lock);

    VSNode *node = vsapi->mapGetNode(in, "clip", 0, &err);
    if (!node) {
        vsapi->mapSetError(out, "vsxexport: clip is required");
        return;
    }
    const VSVideoInfo *vi = vsapi->getVideoInfo(node);

    char msg[256] = { 0 };
    VSGPUTimeline *tl = g_vk->createGPUTimeline(core, msg, sizeof msg);
    if (!tl) {
        vsapi->freeNode(node);
        vsapi->mapSetError(out, msg[0] ? msg : "createGPUTimeline failed");
        return;
    }
    VkSemaphore sem = g_vk->getGPUTimelineSemaphore(tl);
    VSVulkanExportedSemaphore es = { 0 };
    if (!sem || g_vk->exportGPUSemaphore(core, sem, &es, msg, sizeof msg)) {
        g_vk->freeGPUTimeline(tl);
        vsapi->freeNode(node);
        vsapi->mapSetError(out, msg[0] ? msg : "export done semaphore failed");
        return;
    }

    struct VsxInstance *ins = calloc(1, sizeof *ins);
    if (!ins) {
        g_vk->freeGPUTimeline(tl);
        vsapi->freeNode(node);
        vsapi->mapSetError(out, "out of memory");
        return;
    }
    ins->src = node;
    ins->vi = *vi;
    ins->core = core;
    ins->done_tl = tl;
    ins->done_sem = sem;
    ins->done_handle = es.handle;
    ins->done_type = es.handleType;
    InitializeSRWLock(&ins->pf_lock);
    g_inited = 1;

    static const VSFilterDependency dep_static = { NULL, rpStrictSpatial };
    (void)dep_static;
    VSFilterDependency dep = { node, rpStrictSpatial };

    vsapi->createVideoFilterEx(out, "VsxExport", &ins->vi, vsxGetFrame, vsxFree,
        fmParallel, ffGPUOutput, &dep, 1, ins, core);
    if (vsapi->mapGetError(out)) {
        vsapi->freeNode(node);
        free(ins);
        return;
    }
}

VS_EXTERNAL_API(void) VapourSynthPluginInit2(VSPlugin *plugin, const VSPLUGINAPI *vspapi)
{
    // 常驻进程：mpv 每次 seek 会重建 core，插件被 FreeLibrary 会丢环形队列与时间线
    HMODULE self = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       (LPCWSTR)(void *)&VapourSynthPluginInit2, &self);

    g_vs = getVapourSynthAPI(VAPOURSYNTH_API_VERSION);
    g_vk = g_vs ? g_vs->getVulkanAPI() : NULL;

    int coreApi = vspapi->getAPIVersion();
    int apiVersion = coreApi < VAPOURSYNTH_API_VERSION ? coreApi : VAPOURSYNTH_API_VERSION;
    vspapi->configPlugin(VSX_IDENTIFIER, VSX_NS, "VapourSynth GPU frame exporter",
                         VS_MAKE_VERSION(0, 1), apiVersion, 0, plugin);
    vspapi->registerFunction("Export", "clip:vnode:gpu;", "clip:vnode:gpu;", vsxCreate, NULL, plugin);
}
