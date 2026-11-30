// Frame properties: reading the ones that decide a pair, and writing the ones the caller of this
// filter sees on an output frame. See fg_props.h.

#include "fg_props.h"

#include <cstddef>
#include <cstring>

namespace fg {

bool framePropInt(const VSAPI* vsapi, const VSFrame* frame, const char* key, int64_t& value) {
  int err = 0;
  value = vsapi->mapGetInt(vsapi->getFramePropertiesRO(frame), key, 0, &err);
  return err == 0;
}

void applyTimelineProps(const VSAPI* vsapi, VSFrame* frame, const VSFrame* src,
                        const Timeline& timeline) {
  VSMap* props = vsapi->getFramePropertiesRW(frame);
  if (timeline.fpsNum > 0 && timeline.fpsDen > 0) {
    // One output frame lasts fpsDen/fpsNum seconds; the rate itself lives in the node's VSVideoInfo.
    vsapi->mapSetInt(props, "_DurationNum", timeline.fpsDen, maReplace);
    vsapi->mapSetInt(props, "_DurationDen", timeline.fpsNum, maReplace);
    int err = 0;
    const double start =
        vsapi->mapGetFloat(vsapi->getFramePropertiesRO(src), "_AbsoluteTime", 0, &err);
    if (err == 0) {
      // The source stamped the group's first frame; the rest follow at one output frame each.
      const double offset =
          double(timeline.slot) * double(timeline.fpsDen) / double(timeline.fpsNum);
      vsapi->mapSetFloat(props, "_AbsoluteTime", start + offset, maReplace);
    }
  }
  int64_t prev = 0;
  int64_t next = 0;
  const bool havePrev = framePropInt(vsapi, src, "_SceneChangePrev", prev);
  const bool haveNext = framePropInt(vsapi, src, "_SceneChangeNext", next);
  if (havePrev || haveNext) {
    vsapi->mapSetInt(props, "_SceneChangePrev",
                     (timeline.slot == 0 && havePrev && prev != 0) ? 1 : 0, maReplace);
    vsapi->mapSetInt(props, "_SceneChangeNext",
                     (timeline.slot == timeline.slots - 1 && haveNext && next != 0) ? 1 : 0,
                     maReplace);
  }
}

VSFrame* copyFrameWithProps(const VSAPI* vsapi, const VSFrame* src, const VSFrame* propSrc,
                            VSCore* core) {
  const VSVideoFormat* fmt = vsapi->getVideoFrameFormat(src);
  VSFrame* dst = vsapi->newVideoFrame(fmt, vsapi->getFrameWidth(src, 0),
                                      vsapi->getFrameHeight(src, 0), propSrc, core);
  const int bytesPerSample = (fmt->sampleType == stFloat && fmt->bitsPerSample == 32)
                                 ? 4
                                 : (fmt->bitsPerSample > 8 ? 2 : 1);
  for (int plane = 0; plane < 3; ++plane) {
    const uint8_t* s = vsapi->getReadPtr(src, plane);
    const ptrdiff_t ss = vsapi->getStride(src, plane);
    uint8_t* d = vsapi->getWritePtr(dst, plane);
    const ptrdiff_t ds = vsapi->getStride(dst, plane);
    // Float RGB is four bytes a sample; planar YUV is one or two, and the chroma planes are
    // narrower and shorter than the luma plane.
    const size_t bytes = size_t(vsapi->getFrameWidth(dst, plane)) * size_t(bytesPerSample);
    const int rows = vsapi->getFrameHeight(dst, plane);
    for (int y = 0; y < rows; ++y) std::memcpy(d + y * ds, s + y * ss, bytes);
  }
  return dst;
}

void markFrame(VSFrame* frame, const VSAPI* vsapi, int generated, int fallback, int sceneCut,
               int slot) {
  VSMap* props = vsapi->getFramePropertiesRW(frame);
  vsapi->mapSetInt(props, "_DLSSGGenerated", generated, maReplace);
  vsapi->mapSetInt(props, "_DLSSGFallback", fallback, maReplace);
  vsapi->mapSetInt(props, "_DLSSGSceneCut", sceneCut, maReplace);
  vsapi->mapSetInt(props, "_DLSSGMultiFrameIndex", slot, maReplace);
  // A duplicate pair is held for a reason of its own: the source frames match, so the engine would
  // only reproduce one of them. FB_DUPLICATE is the code that means exactly that.
  vsapi->mapSetInt(props, "_DLSSGDuplicate", fallback == FB_DUPLICATE ? 1 : 0, maReplace);
}

ColorFormat applySourceColor(const VSAPI* vsapi, const VSFrame* src, const ColorFormat& base) {
  ColorFormat format = base;
  if (!format.isYuv()) return format;
  int64_t value = 0;
  // mpv's vf_vapoursynth tags the matrix as _ColorSpace (libavcodec values, which are the same
  // H.273 numbers as _Matrix), so honour whichever the caller set.
  const bool haveMatrix = framePropInt(vsapi, src, "_Matrix", value);
  if (haveMatrix) format.matrix = int(value);
  else if (framePropInt(vsapi, src, "_ColorSpace", value)) format.matrix = int(value);
  const bool haveRange = framePropInt(vsapi, src, "_Range", value);
  if (haveRange) format.fullRange = value == 1;
  // mpv writes no _Range at all, only _ColorRange, and that one is the mpv/libavcodec enum:
  // 1 = limited, 0 = full, i.e. the opposite of _Range. Alias it only on that exact signature
  // (no _Matrix beside it), so a filter that happens to use the VapourSynth meaning for the same
  // key cannot silently flip the range.
  else if (!haveMatrix) {
    int64_t colorRange = 0;
    if (framePropInt(vsapi, src, "_ColorRange", colorRange)) format.fullRange = colorRange == 0;
  }
  if (framePropInt(vsapi, src, "_ChromaLocation", value)) format.chromaLocation = int(value);
  return format;
}

}  // namespace fg
