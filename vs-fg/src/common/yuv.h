#pragma once
// Planar YUV <-> float RGB, shared by every engine session.
//
// Why this exists: the filter used to take and return VapourSynth RGBS only, so a YUV source paid
// two extra full-frame conversions (YUV -> RGBS before the filter, RGBS -> YUV after it) that cost
// about 12 ms per source frame at 1080p with multi=3. Every session already walks every pixel once
// to pack or unpack its own upload buffer, so the colour conversion rides along in those loops for
// the price of a few multiplies and saves both extra passes.
//
// The conventions match what VapourSynth hands us: samples are unsigned integers of `bits` bits
// (8-bit in bytes, wider in little-endian uint16), chroma is subsampled by subW/subH, and range and
// matrix come from the frame's _Range/_Matrix properties.
//
// The implementation is split by responsibility so no single header carries all of it:
//   - common/yuv_matrix.h: matrix/quant primitives, half-float helpers, YUV -> float RGB kernels;
//   - common/yuv_pack420.h: RGBA16F -> planar YUV packing and the YuvRowWriter.
// This umbrella keeps existing `#include "common/yuv.h"` call sites unchanged.

#include "common/yuv_matrix.h"
#include "common/yuv_pack420.h"
