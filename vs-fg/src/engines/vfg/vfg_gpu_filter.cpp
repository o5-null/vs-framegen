// The frame half of the GPU-resident vvfg path: what a pair needs, and what the frame comes back as.
//
// This mirrors fg_filter.cpp's CPU pipeline step for step -- the same scene flags, the same
// thresholds, the same held slots -- but every picture stays on the device: slot 0 shares the source
// planes, a held slot is one GPU copy (its source frame was handed to the foreign side, so its planes
// cannot be shared), and an interpolated slot goes yuv -> packed RGBA -> the VFG session -> yuv.
//
// Cadence: when k7's GPU_CADENCE stage marked a repeat group [g, g+k-1] (on-two / on-three), the
// interpolation for the whole group runs against (g, g+k) instead of (srcA, srcA+1), so the motion
// is spread over the group's k*multi output frames. The engine is asked for the whole group once
// (FrameMultiplier = k*multi) and every output frame reads its own in-between.
//
// Scheduling (cadence groups, requests, held frames, trace markers) is fg_schedule's and
// gpu_filter's; this file keeps only the VFG-specific work: source-surface caching, the async
// session launch and reading the result slot back.

#include "engines/vfg/vfg_gpu_stage.h"

#include "common/fg_filter.h"
#include "common/fg_log.h"
#include "common/fg_pair.h"
#include "common/fg_props.h"
#include "common/fg_scene.h"
#include "common/fg_schedule.h"
#include "gpu/gpu_filter.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace vfg {
namespace gpu {

namespace {

using fg::ColorFormat;
using fg::FB_DUPLICATE;
using fg::FB_NONE;
using fg::FB_SCENE_CUT;
using fg::FB_SUPPRESSED;
using fg::FB_TAIL;
using fg::PairDecision;

// 把一帧源画面转进 VFG 的源面（0 = prev / 1 = cur），按「源帧号 + 槽」缓存。
// 一拍二/三：整组的 k*multi 个输出帧都拿同一对源帧去问引擎，转换却按输出帧走；命中就直接
// 跳过重传，像素不变（同一张槽、同一套量化参数、同一条流，未命中时才写）。
// 三个条件任一变化即视为未命中：源帧号（seek / 换组）、槽基址（lane 重建）、色彩编码（流中途
// 变化）。调用方仍要在两次转换之后 sync()，让引擎的上下文看见这两个内核写出结果。
// hit 返回这一次是否命中，只用于日志。
bool convertSourceCached(Stage& stage, const ImportedFrame& frame, int slot, int64_t frameNo,
                         const fg::ColorFormat& format, std::string& error, bool* hit = nullptr) {
  const CUdeviceptr target = static_cast<CUdeviceptr>(stage.session->deviceSrcSlot(slot));
  Stage::SourceSlot& cached = stage.srcSlots[slot];
  if (cached.valid && cached.frame == frameNo && cached.target == target &&
      cached.format.matches(format)) {
    if (hit) *hit = true;
    return true;
  }
  // 未命中：先作废旧记录，转换失败时这张槽的内容不可信。
  cached.valid = false;
  if (!toSourceSlot(stage, frame, slot, format, error)) return false;
  cached.frame = frameNo;
  cached.target = target;
  cached.format = format;
  cached.valid = true;
  if (hit) *hit = false;
  return true;
}

}  // namespace

const VSFrame* VS_CC getFrame(int n, int activationReason, void* instanceData, void** frameData,
                              VSFrameContext* frameCtx, VSCore* core, const VSAPI* vsapi) {
  auto* data = static_cast<FilterData*>(instanceData);
  auto* stage = static_cast<Stage*>(data->gpuStage);
  const int mult = data->multi;
  const int srcA = n / mult;
  const int slot = n % mult;

  if (activationReason == arInitial) {
    // Repeat groups need frames either side of srcA: the group head and the first frame after it.
    // The resident path reads the plain and the exportable copy of the cadence window.
    fg::gpu::requestResidentFrames(vsapi, data, frameCtx, srcA, mult, false);
    return nullptr;
  }
  if (activationReason != arAllFramesReady) return nullptr;
  if (!stage) {
    vsapi->setFilterError(FG_NS ": GPU-resident path has no state", frameCtx);
    return nullptr;
  }

  const auto t0 = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> guard(stage->lock);
  std::string error;

  // mult=1 is "no interpolation": every frame is itself.
  if (mult == 1) {
    const VSFrame* a = vsapi->getFrameFilter(srcA, data->node, frameCtx);
    if (!a) {
      fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the source frame");
      return nullptr;
    }
    VSFrame* out = fg::repeatSourceFrame(vsapi, core, data, a, frameCtx);
    vsapi->freeFrame(a);
    return out;
  }

  if (!bindContext(*stage, error)) {
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }

  // Cadence: read the repeat group this frame belongs to. Absent properties mean "no cadence
  // stage" and every frame is its own group (the old per-pair behaviour). A frame inside a group
  // that is not its head is an interpolated slot, even at slot 0.
  const VSFrame* plainA = vsapi->getFrameFilter(srcA, data->node, frameCtx);
  if (!plainA) {
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the source frame");
    return nullptr;
  }
  const fg::CadenceGroup group = fg::resolveCadence(vsapi, plainA, n, mult, srcA, data->numFrames);
  const bool haveCadence = group.fromProps;
  if (group.pos == 0) {
    // The group head, repeated for the first k output frames.
    VSFrame* out = fg::repeatSourceFrame(vsapi, core, data, plainA, frameCtx);
    vsapi->freeFrame(plainA);
    return out;
  }

  // The tail: there is no frame after this one to interpolate against, so the source frame is held.
  if (fg::isTailFrame(data, srcA, group)) {
    VSFrame* out = fg::holdSourceFrame(vsapi, core, data, plainA, slot, frameCtx);
    if (!out) {
      vsapi->freeFrame(plainA);
      return nullptr;
    }
    fg::finishOutputFrame(vsapi, data, out, plainA, slot, 1, FB_TAIL, 0);
    vsapi->freeFrame(plainA);
    return out;
  }

  // A cut at the end of the group must not be interpolated across: hold the group head instead.
  bool ok = true;
  const bool cutEnd = fg::cadenceCutEnd(vsapi, data, plainA, srcA, group, frameCtx, ok);
  vsapi->freeFrame(plainA);
  if (!ok) return nullptr;

  const int pairA = group.pairA;
  const int pairB = group.pairB;
  fg::PairFrames pair;
  if (!fg::gpu::fetchPairForExport(*stage, data, pairA, pairB, frameCtx, pair)) return nullptr;
  const VSFrame* a = pair.a;
  const VSFrame* b = pair.b;

  // The colour encoding is a frame property and may change mid-stream.
  const ColorFormat format = fg::applySourceColor(vsapi, a, data->format);

  // Both frames are imported once: the measurement reads the luma plane, the conversion reads all
  // three, and the held path copies them. One import covers every use.
  ImportedFrame ia, ib;
  // 每个借用只归还一次：finishImports 会清零 releases，重复调用原本无害，但两两成对的
  // 写法掩盖了「谁负责归还」—— 一旦它不再幂等就是双重释放。这里写明一次。
  auto releaseImports = [&] {
    finishImports(*stage, ia);
    finishImports(*stage, ib);
  };
  if (!importFrame(*stage, a, ia, error) || !importFrame(*stage, b, ib, error)) {
    releaseImports();
    fg::releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }

  // Dolby Vision: the RPU/enhancement layer is not in these planes; interpolating would invent
  // pictures the renderer cannot tone map. Hold the real frame, exactly like the CPU path.
  PairDecision decision;
  const bool holdOnly = format.dolbyVision || cutEnd;
  // With a cadence stage the cut flags are the only host-side decision left; the built-in
  // duplicate/cut measurement only runs when the properties are absent. On the GPU path it runs on
  // the device (gpu::measurePair): the host cannot read GPU frame planes.
  const bool needsMeasure =
      !holdOnly && !haveCadence && (data->sceneThreshold > 0.0 || data->duplicateThreshold > 0.0);
  fg::SceneMeasure measure;
  if (needsMeasure) {
    if (!fg::gpu::measurePair(*stage, stage->kernels.sceneMeasure, ia, ib, format, measure,
                              error)) {
      releaseImports();
      fg::releasePair(vsapi, pair);
      fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
      return nullptr;
    }
  }
  if (!holdOnly && !haveCadence) {
    decision = fg::decidePairFromMeasure(vsapi, data, a, b, stage->width, stage->height,
                                         needsMeasure ? &measure : nullptr, core);
  }
  if (cutEnd) decision.sceneCut = true;

  if (holdOnly || decision.sceneCut || decision.duplicate) {
    if (decision.sceneCut) {
      fg::traceCut("vfg", n, srcA, slot, decision);
    } else if (decision.duplicate) {
      fg::traceDuplicate("vfg", n, srcA, slot, decision);
    }
    VSFrame* out = nullptr;
    if (!fg::gpu::holdResidentFrame(*stage, data, ia, a, out, error)) {
      releaseImports();
      fg::releasePair(vsapi, pair);
      fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
      return nullptr;
    }
    // The held copy is a repeat of a; it is still a picture this filter produced, so the slot markers
    // name why.
    finishFrame(*stage, a, ia, stage->value);
    finishFrame(*stage, b, ib, stage->value);
    fg::finishOutputFrame(vsapi, data, out, a, slot, 1,
                          holdOnly ? FB_SUPPRESSED
                                   : (decision.sceneCut ? FB_SCENE_CUT : FB_DUPLICATE),
                          decision.sceneCut ? 1 : 0);
    releaseImports();
    fg::releasePair(vsapi, pair);
    return out;
  }

  VSFrame* out = stage->vk->newGPUVideoFrame(&data->vi.format, data->vi.width, data->vi.height, a,
                                             core);
  if (!out) {
    releaseImports();
    fg::releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to allocate the output frame");
    return nullptr;
  }

  // The real interpolation. A cadence group produces its `multi` positions once and every output
  // frame of the group reads the position it belongs to; a plain pair asks for the midpoint.
  // 源帧 -> 源面的转换按源帧号缓存：组内每个输出帧都要求同一对源帧，只有第一次真的转换。
  // 转换之后不再主机排空这条流：toSourceSlot 已在每次转换后记了「源面就绪」事件，session 的
  // lane 流会在 run 之前等它（GPU 侧排序，主机继续往下走）。
  bool hitA = false, hitB = false;
  bool prepared = convertSourceCached(*stage, ia, 0, pairA, format, error, &hitA) &&
                  convertSourceCached(*stage, ib, 1, pairB, format, error, &hitB);
  int dstSlot = 0;
  if (prepared && haveCadence) {
    if (stage->cadenceG != pairA || stage->cadenceK != int(group.run)) {
      // 提交即可：从 fromDstSlot 到 publishOutput 都在 stage.stream 上用事件排队，主机不再等整条
      // lane 流；重叠的是本帧的转换、拷贝与发布，输出仍按 publishOutput 的语义"发布即可读"。
      if (!data->session->generateDeviceAsync(
              uint32_t(mult - 1), stage->srcReadyKnown[0] ? stage->srcReady[0] : nullptr,
              stage->srcReadyKnown[1] ? stage->srcReady[1] : nullptr, error))
        prepared = false;
      else {
        stage->cadenceG = pairA;
        stage->cadenceK = int(group.run);
      }
    }
    dstSlot = group.pos - 1;
  } else if (prepared && !data->session->generateDeviceAsync(
                             1, stage->srcReadyKnown[0] ? stage->srcReady[0] : nullptr,
                             stage->srcReadyKnown[1] ? stage->srcReady[1] : nullptr, error)) {
    prepared = false;
  }
  if (prepared && (!bindContext(*stage, error) ||
                   !fromDstSlot(*stage, out, dstSlot, format, error) ||
                   !publishOutput(*stage, out, error)))
    prepared = false;
  if (prepared && !haveCadence) stage->cadenceG = -1;  // built-in path wrote dst[0]
  if (!prepared) {
    releaseImports();
    vsapi->freeFrame(out);
    fg::releasePair(vsapi, pair);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }
  finishFrame(*stage, a, ia, stage->value);
  finishFrame(*stage, b, ib, stage->value);
  fg::finishOutputFrame(vsapi, data, out, a, slot, 1, FB_NONE, 0);
  releaseImports();

  if (data->log || std::getenv("VFG_TIMING")) {
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    FGLOG_I("vvfg", "frame %d src %d/%d slot %d group %d/%d src %s/%s gpu-resident %.2f ms"
                    " pend %d wait %d",
                 n, srcA, srcA + 1, slot, int(group.start), int(group.run), hitA ? "hit" : "convert",
                 hitB ? "hit" : "convert", ms, stage->pendingCount, stage->pendingWaits);
  }
  fg::releasePair(vsapi, pair);
  return out;
}

}  // namespace gpu
}  // namespace vfg
