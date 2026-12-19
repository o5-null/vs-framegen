// Frame properties: reading the ones that decide a pair, and writing the ones the caller of this
// filter sees on an output frame. See fg_props.h.

#include "common/fg_props.h"

#include <cstddef>
#include <cstring>
#include <memory>

namespace fg {

// Nearest-neighbour copy of a whole frame, changing only its size. It is what an upscaled hold and
// an upscaled repeat of a source frame need: the picture is a repeat, so there is nothing to
// reconstruct, and the runtime has already seen it. Only the geometry differs, so the source
// format is kept as it is.
VSFrame* copyScaled(const VSAPI* vsapi, const VSFrame* src, int width, int height, VSCore* core) {
  const VSVideoFormat* vfmt = vsapi->getVideoFrameFormat(src);
  VSFrame* dst = vsapi->newVideoFrame(vfmt, width, height, src, core);
  if (!dst) return nullptr;
  const int bytesPerSample =
      (vfmt->sampleType == stFloat && vfmt->bitsPerSample == 32) ? 4 : (vfmt->bitsPerSample > 8 ? 2 : 1);
  for (int plane = 0; plane < 3; ++plane) {
    const int srcWidth = vsapi->getFrameWidth(src, plane);
    const int srcHeight = vsapi->getFrameHeight(src, plane);
    const int dstWidth = vsapi->getFrameWidth(dst, plane);
    const int dstHeight = vsapi->getFrameHeight(dst, plane);
    // Precomputed nearest-neighbour tables keep the copy a table read per pixel.
    std::unique_ptr<int[]> xmap(new int[size_t(dstWidth)]);
    for (int x = 0; x < dstWidth; ++x) xmap[x] = int(int64_t(x) * srcWidth / dstWidth);
    std::unique_ptr<int[]> ymap(new int[size_t(dstHeight)]);
    for (int y = 0; y < dstHeight; ++y) ymap[y] = int(int64_t(y) * srcHeight / dstHeight);
    const uint8_t* s = vsapi->getReadPtr(src, plane);
    const ptrdiff_t ss = vsapi->getStride(src, plane);
    uint8_t* d = vsapi->getWritePtr(dst, plane);
    const ptrdiff_t ds = vsapi->getStride(dst, plane);
    for (int y = 0; y < dstHeight; ++y) {
      const uint8_t* row = s + ymap[y] * ss;
      uint8_t* outRow = d + y * ds;
      for (int x = 0; x < dstWidth; ++x) {
        std::memcpy(outRow + size_t(x) * bytesPerSample, row + size_t(xmap[x]) * bytesPerSample,
                    size_t(bytesPerSample));
      }
    }
  }
  return dst;
}

bool framePropInt(const VSAPI* vsapi, const VSFrame* frame, const char* key, int64_t& value) {
  int err = 0;
  value = vsapi->mapGetInt(vsapi->getFramePropertiesRO(frame), key, 0, &err);
  return err == 0;
}

void applyTimelineProps(const VSAPI* vsapi, VSFrame* frame, const VSFrame* src,
                        const Timeline& timeline) {
  VSMap* props = vsapi->getFramePropertiesRW(frame);
  /* 2026-12-12：输出帧从空白属性表起步，色彩元数据不会自己跟过来。逐帧源帧的颜色键显式
     复制，帧生成插出来的画面才能和源一起被 VO 当成同一个 HDR/SDR 信号；mpv 的
     vf_vapoursynth 靠 _Transfer/_Primaries 判断源是 PQ/HLG 并把它写进 GPU 帧，缺了这些
     键 HDR 直通（target-colorspace-hint）就在滤镜后面断掉。只复制源里确实存在的键。 */
  static const char* const kColorKeys[] = {
      "_Matrix",        "_ColorSpace",   "_Primaries", "_ColorPrimaries",
      "_Transfer",      "_TransferCharacteristics", "_Range", "_ColorRange",
      "_ChromaLocation", "_DolbyVision",
  };
  const VSMap* srcProps = vsapi->getFramePropertiesRO(src);
  for (const char* key : kColorKeys) {
    int err = 0;
    const int64_t v = vsapi->mapGetInt(srcProps, key, 0, &err);
    if (err == 0) vsapi->mapSetInt(props, key, v, maReplace);
  }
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
  // mpv/vf_vapoursynth marks Dolby Vision sources; the filter passes them through instead of
  // guessing at IPTPQc2 or dropping the RPU/enhancement layer on generated frames.
  int64_t value = 0;
  if (framePropInt(vsapi, src, "_DolbyVision", value)) format.dolbyVision = value != 0;
  if (!format.isYuv()) return format;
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
  // The transfer decides whether the RGB the session hands over is linear light; primaries ride
  // along so a session can tell BT.2020 apart from BT.709 HDR. Both are metadata-only for the
  // matrix maths, so a missing property just keeps "unspecified" (code-value blending).
  if (framePropInt(vsapi, src, "_Transfer", value)) format.transfer = int(value);
  else if (framePropInt(vsapi, src, "_TransferCharacteristics", value))
    format.transfer = int(value);
  if (framePropInt(vsapi, src, "_Primaries", value)) format.primaries = int(value);
  else if (framePropInt(vsapi, src, "_ColorPrimaries", value)) format.primaries = int(value);
  return format;
}

}  // namespace fg
