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

#include "engines/vfg/vfg_gpu_stage.h"

#include "common/fg_filter.h"
#include "common/fg_props.h"
#include "common/fg_scene.h"
#include "common/fg_log.h"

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
using fg::SceneMeasure;

// One step of the cadence search either side of the current frame.
constexpr int kCadenceSpan = 2;
struct Decision {
  bool sceneCut = false;
  bool duplicate = false;
  bool external = false;
  bool duplicateAll = false;
  SceneMeasure measure;
};

// The duplicate/cut decision, decided from the GPU measurement instead of fg::measureScene. The
// order of the checks and the meaning of every value match decidePair() in fg_filter.cpp; only the
// measurement's origin differs. The imports are the caller's: a failed measurement fails the frame
// rather than quietly holding it, because it means the device path itself is broken.
bool decide(Stage& stage, FilterData* data, const VSFrame* a, const VSFrame* b,
            const ImportedFrame& ia, const ImportedFrame& ib, const ColorFormat& format,
            Decision& decision, const SceneMeasure* premeasured, std::string& error) {
  const VSAPI* vsapi = stage.vsapi;
  int64_t cutNext = 0, cutPrev = 0;
  const bool haveCutNext = fg::framePropInt(vsapi, a, "_SceneChangeNext", cutNext);
  const bool haveCutPrev = fg::framePropInt(vsapi, b, "_SceneChangePrev", cutPrev);
  if (haveCutNext || haveCutPrev) data->sceneMode.store(1);
  decision.external = data->sceneMode.load() == 1;

  const bool runBuiltin = !decision.external && data->sceneThreshold > 0.0;
  const bool checkDuplicate = data->duplicateThreshold > 0.0;
  decision.duplicateAll = checkDuplicate && data->duplicateThreshold >= 1.0;
  const bool measure = runBuiltin || (checkDuplicate && !decision.duplicateAll);
  if (measure && premeasured) {
    decision.measure = *premeasured;
  } else if (measure && !measurePair(stage, ia, ib, format, decision.measure, error)) {
    return false;
  }

  if (decision.external) {
    decision.sceneCut = (haveCutNext && cutNext != 0) || (haveCutPrev && cutPrev != 0);
  } else if (runBuiltin) {
    if (data->sceneMode.exchange(2) == 0) {
      vsapi->logMessage(mtWarning,
                        FG_NS ": source frames carry no _SceneChangePrev/_SceneChangeNext; "
                               "falling back to the built-in scene detector (scene_threshold)",
                        stage.core);
    }
    decision.sceneCut = decision.measure.hog >= data->sceneThreshold;
  }
  decision.duplicate = decision.duplicateAll ||
                       (checkDuplicate && decision.measure.blockMax < data->duplicateThreshold);
  return true;
}

// The GPU twin of makeSourceFrame: same picture at the node's size, properties of its own. Sharing
// the source planes costs nothing and is legal because this frame was taken with getFrameFilter, not
// handed to the foreign side.
VSFrame* repeatSource(const VSAPI* vsapi, VSCore* core, FilterData* data, const VSFrame* a,
                      VSFrameContext* frameCtx) {
  const VSFrame* planes[3] = {a, a, a};
  const int indices[3] = {0, 1, 2};
  VSFrame* out = vsapi->newVideoFrame2(vsapi->getVideoFrameFormat(a), vsapi->getFrameWidth(a, 0),
                                       vsapi->getFrameHeight(a, 0), planes, indices, a, core);
  if (!out) {
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to allocate the source frame");
    return nullptr;
  }
  fg::Timeline timeline = data->timeline;
  timeline.slot = 0;
  fg::applyTimelineProps(vsapi, out, a, timeline);
  fg::markFrame(out, vsapi, 0, FB_NONE, 0, 0);
  return out;
}

// The GPU twin of makeHold for the last slot of the clip, where no frame follows to interpolate
// against. This source frame was taken with getFrameFilter and never handed to the foreign side, so
// its planes can be shared into the returned frame instead of copied; that is what newVideoFrame2
// does with several planes pointing at one frame. (fg::copyFrameWithProps cannot be used here: it
// reads the planes on the host, and these planes have no host mapping.)
VSFrame* holdSource(const VSAPI* vsapi, VSCore* core, FilterData* data, const VSFrame* a, int slot,
                    VSFrameContext* frameCtx) {
  const VSFrame* planes[3] = {a, a, a};
  const int indices[3] = {0, 1, 2};
  VSFrame* out = vsapi->newVideoFrame2(vsapi->getVideoFrameFormat(a), vsapi->getFrameWidth(a, 0),
                                       vsapi->getFrameHeight(a, 0), planes, indices, a, core);
  if (!out) {
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to allocate the held frame");
    return nullptr;
  }
  fg::Timeline timeline = data->timeline;
  timeline.slot = slot;
  fg::applyTimelineProps(vsapi, out, a, timeline);
  return out;
}

// Finishes a returned GPU frame: timeline properties, the slot markers, and the producer pair the
// core waits for before reading it.
void finishOutput(Stage& stage, FilterData* data, VSFrame* out, const VSFrame* a, int slot,
                  int generated, int fallback, int sceneCut) {
  fg::Timeline timeline = data->timeline;
  timeline.slot = slot;
  fg::applyTimelineProps(stage.vsapi, out, a, timeline);
  fg::markFrame(out, stage.vsapi, generated, fallback, sceneCut, slot);
}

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
  const int last = data->numFrames > 0 ? data->numFrames - 1 : -1;

  if (activationReason == arInitial) {
    if (mult == 1) {
      vsapi->requestFrameFilter(srcA, data->node, frameCtx);
      return nullptr;
    }
    // Repeat groups need frames either side of srcA: the group head and the first frame after it.
    // Request the plain and the exportable copy of the window; a frame outside it is not needed by
    // the group [srcA-2, srcA+3].
    for (int i = srcA - kCadenceSpan; i <= srcA + kCadenceSpan + 1; ++i) {
      if (i < 0) continue;
      if (last >= 0 && i > last) continue;
      vsapi->requestFrameFilter(i, data->node, frameCtx);  // plain: properties / group head
      vsapi->requestFrameFilter(i, data->node, frameCtx);  // exportable: engine pair
    }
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
    VSFrame* out = repeatSource(vsapi, core, data, a, frameCtx);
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
  int64_t groupStart = srcA;
  int64_t run = 1;
  const bool haveCadence = fg::framePropInt(vsapi, plainA, "_CadenceStart", groupStart) &&
                           fg::framePropInt(vsapi, plainA, "_CadenceRun", run);
  if (haveCadence) {
    if (groupStart < 0 || groupStart > srcA) groupStart = srcA;
    if (run < 1) run = 1;
    if (run > kCadenceSpan + 1) run = kCadenceSpan + 1;
    // No distinct frame after the group (end of clip, unknown length): keep the per-pair path.
    if (last >= 0 && groupStart + run > last) run = 1;
    if (run > 1 && groupStart + run > srcA + kCadenceSpan + 1) run = 1;
  } else {
    groupStart = srcA;
    run = 1;
  }

  // Position inside the group: the group's k source frames share one timeline of `multi`
  // positions (the engine's FrameMultiplier is multi), and every position is held for k output
  // frames. That is the "dedup then interpolate, then copy each frame k times" rule.
  const int64_t j = int64_t(n) - groupStart * mult;
  const int pos = int(j / run);
  if (pos == 0) {
    // The group head, repeated for the first k output frames.
    VSFrame* out = repeatSource(vsapi, core, data, plainA, frameCtx);
    vsapi->freeFrame(plainA);
    return out;
  }

  // The tail: there is no frame after this one to interpolate against, so the source frame is held.
  if (run <= 1 && !(data->numFrames < 0 || srcA + 1 < data->numFrames)) {
    VSFrame* out = holdSource(vsapi, core, data, plainA, slot, frameCtx);
    vsapi->freeFrame(plainA);
    if (!out) return nullptr;
    fg::markFrame(out, vsapi, 1, FB_TAIL, 0, slot);
    return out;
  }

  // A cut at the end of the group must not be interpolated across: hold the group head instead.
  // The flag sits on the group's last frame, which may be srcA itself.
  bool cutEnd = false;
  if (run > 1) {
    const VSFrame* endFrame = plainA;
    bool ownEnd = false;
    if (groupStart + run - 1 != srcA) {
      endFrame = vsapi->getFrameFilter(int(groupStart + run - 1), data->node, frameCtx);
      ownEnd = true;
    }
    if (!endFrame) {
      vsapi->freeFrame(plainA);
      fgFrameError(vsapi, frameCtx, FG_NS ": failed to get the group end frame");
      return nullptr;
    }
    int64_t cut = 0;
    cutEnd = fg::framePropInt(vsapi, endFrame, "_SceneChangeNext", cut) && cut != 0;
    if (ownEnd) vsapi->freeFrame(endFrame);
  }
  vsapi->freeFrame(plainA);

  const int pairA = int(run > 1 ? groupStart : srcA);
  const int pairB = int(run > 1 ? groupStart + run : srcA + 1);
  char msg[512] = {};
  const VSFrame* a = stage->vk->getExportableFrameFilter(pairA, data->node, frameCtx, msg, sizeof msg);
  if (!a) {
    fgFrameError(vsapi, frameCtx, msg[0] ? msg : FG_NS ": getExportableFrameFilter(a) failed");
    return nullptr;
  }
  const VSFrame* b = stage->vk->getExportableFrameFilter(pairB, data->node, frameCtx, msg, sizeof msg);
  if (!b) {
    vsapi->freeFrame(a);
    fgFrameError(vsapi, frameCtx, msg[0] ? msg : FG_NS ": getExportableFrameFilter(b) failed");
    return nullptr;
  }

  // The colour encoding is a frame property and may change mid-stream.
  const ColorFormat format = fg::applySourceColor(vsapi, a, data->format);

  // Both frames are imported once: the measurement reads the luma plane, the conversion reads all
  // three, and the held path copies them. One import covers every use.
  ImportedFrame ia, ib;
  if (!importFrame(*stage, a, ia, error) || !importFrame(*stage, b, ib, error)) {
    // 每个借用只归还一次：finishImports 会清零 releases，重复调用原本无害，但两两成对的
    // 写法掩盖了「谁负责归还」—— 一旦它不再幂等就是双重释放。这里写明一次。
    finishImports(*stage, ia);
    finishImports(*stage, ib);
    vsapi->freeFrame(a);
    vsapi->freeFrame(b);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }

  // Dolby Vision: the RPU/enhancement layer is not in these planes; interpolating would invent
  // pictures the renderer cannot tone map. Hold the real frame, exactly like the CPU path.
  Decision decision;
  const bool holdOnly = format.dolbyVision || cutEnd;
  // With a cadence stage the cut flags are the only host-side decision left; the built-in
  // duplicate/cut measurement only runs when the properties are absent.
  // 2026-12-11：这里原来走 GPU 侧 measurePair（回读一个小结构体），3 秒内必报
  // cuMemcpy2DAsync(measure) failed。测量本身只读两帧亮度平面的稀疏网格，直接复用
  // 引擎里那把已经在用的主机侧度量（fg::measureScene），不再经 CUDA 映射。
  const bool needsMeasure =
      !holdOnly && !haveCadence && (data->sceneThreshold > 0.0 || data->duplicateThreshold > 0.0);
  fg::SceneMeasure hostMeasure;
  if (needsMeasure) {
    hostMeasure = fg::measureScene(stage->vsapi, a, b, stage->width, stage->height, format);
  }
  if (!holdOnly && !haveCadence &&
      !decide(*stage, data, a, b, ia, ib, format, decision, needsMeasure ? &hostMeasure : nullptr,
              error)) {
    finishImports(*stage, ia);
    finishImports(*stage, ib);
    vsapi->freeFrame(a);
    vsapi->freeFrame(b);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }
  if (cutEnd) decision.sceneCut = true;

  VSFrame* out = stage->vk->newGPUVideoFrame(&data->vi.format, data->vi.width, data->vi.height, a,
                                             core);
  if (!out) {
    finishImports(*stage, ia);
    finishImports(*stage, ib);
    vsapi->freeFrame(a);
    vsapi->freeFrame(b);
    fgFrameError(vsapi, frameCtx, FG_NS ": failed to allocate the output frame");
    return nullptr;
  }

  if (holdOnly || decision.sceneCut || decision.duplicate) {
    if (!copyFrame(*stage, ia, out, error) || !publishOutput(*stage, out, error)) {
      vsapi->freeFrame(out);
      vsapi->freeFrame(a);
      vsapi->freeFrame(b);
      fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
      return nullptr;
    }
    // The held copy is a repeat of a; it is still a picture this filter produced, so the slot markers
    // name why.
    finishFrame(*stage, a, ia, stage->value);
    finishFrame(*stage, b, ib, stage->value);
    finishOutput(*stage, data, out, a, slot, 1,
                 holdOnly ? FB_SUPPRESSED
                          : (decision.sceneCut ? FB_SCENE_CUT : FB_DUPLICATE),
                 decision.sceneCut ? 1 : 0);
    finishImports(*stage, ia);
    finishImports(*stage, ib);
    vsapi->freeFrame(a);
    vsapi->freeFrame(b);
    return out;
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
    if (stage->cadenceG != pairA || stage->cadenceK != int(run)) {
      // 提交即可：从 fromDstSlot 到 publishOutput 都在 stage.stream 上用事件排队，主机不再等整条
      // lane 流；重叠的是本帧的转换、拷贝与发布，输出仍按 publishOutput 的语义"发布即可读"。
      if (!data->session->generateDeviceAsync(
              uint32_t(mult - 1), stage->srcReadyKnown[0] ? stage->srcReady[0] : nullptr,
              stage->srcReadyKnown[1] ? stage->srcReady[1] : nullptr, error))
        prepared = false;
      else {
        stage->cadenceG = pairA;
        stage->cadenceK = int(run);
      }
    }
    dstSlot = pos - 1;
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
    finishImports(*stage, ia);
    finishImports(*stage, ib);
    vsapi->freeFrame(out);
    vsapi->freeFrame(a);
    vsapi->freeFrame(b);
    fgFrameError(vsapi, frameCtx, (FG_NS ": " + error).c_str());
    return nullptr;
  }
  finishFrame(*stage, a, ia, stage->value);
  finishFrame(*stage, b, ib, stage->value);
  finishOutput(*stage, data, out, a, slot, 1, FB_NONE, 0);
  finishImports(*stage, ia);
  finishImports(*stage, ib);

  if (data->log || std::getenv("VFG_TIMING")) {
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    FGLOG_I("vvfg", "frame %d src %d/%d slot %d group %d/%d src %s/%s gpu-resident %.2f ms"
                    " pend %d wait %d",
                 n, srcA, srcA + 1, slot, int(groupStart), int(run), hitA ? "hit" : "convert",
                 hitB ? "hit" : "convert", ms, stage->pendingCount, stage->pendingWaits);
  }
  vsapi->freeFrame(a);
  vsapi->freeFrame(b);
  return out;
}

}  // namespace gpu
}  // namespace vfg
