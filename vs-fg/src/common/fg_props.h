// Frame properties: reading the ones that decide a pair, and writing the ones the caller of this
// filter sees on an output frame.
//
// VapourSynth keeps frame properties in a map that lives with the frame. Nothing here touches
// pixels except copyFrameWithProps, which produces a held (copied) frame.

#pragma once

#include "common/fg_types.h"

#include <VapourSynth4.h>

#include <cstdint>

namespace fg {

// Reads an int from a frame's properties. false means the key is absent, which is different from
// a key that is present and zero: only the absent case hands the decision back to us.
bool framePropInt(const VSAPI* vsapi, const VSFrame* frame, const char* key, int64_t& value);

// What the output timeline tells the rest of the graph, refreshed for one output frame.
struct Timeline {
  int slot = 0;        // position inside the group this output frame belongs to
  int slots = 1;       // output frames in the group
  int64_t fpsNum = 0;  // output rate, already multiplied by slots; 0 = the source declared none
  int64_t fpsDen = 1;
};

// The output timeline runs at `slots` times the source rate, so every output frame lasts a
// fraction of what the source frame did. _Duration* is what downstream filters time themselves
// with, and VapourSynth requires a filter that changes the rate to rewrite them.
//
// _SceneChangePrev/_SceneChangeNext still describe input neighbours, not output ones: a source
// frame's "the next frame starts a new shot" belongs to the last output frame of its group, and
// "this frame starts a new shot" to the first. The middle slots belong to no boundary.
void applyTimelineProps(const VSAPI* vsapi, VSFrame* frame, const VSFrame* src,
                        const Timeline& timeline);

// Copy a rendered frame into a fresh output frame, preserving the props of propSrc.
VSFrame* copyFrameWithProps(const VSAPI* vsapi, const VSFrame* src, const VSFrame* propSrc,
                            VSCore* core);

// Nearest-neighbour copy of a whole frame at another size, though a packed layout would misplace
// component order only inside a pixel: packed_ is out of scope because the plugins convert before
// reaching here. Used where a picture is a repeat -- the super-resolution hold and the sr_order 1
// hand-over -- so only the geometry changes and the source format is kept.
VSFrame* copyScaled(const VSAPI* vsapi, const VSFrame* src, int width, int height, VSCore* core);

// Which slot of a generated group this frame occupies, plus why it may not be generated.
void markFrame(VSFrame* frame, const VSAPI* vsapi, int generated, int fallback, int sceneCut,
               int slot);

// Refreshes a YUV layout's colour encoding (matrix, range, chroma siting) from the source frame's
// properties. The encoding is a frame property, so a clip may change it mid-stream and each pair
// has to be converted with the matrix and range its producer declared. RGBS needs nothing here.
ColorFormat applySourceColor(const VSAPI* vsapi, const VSFrame* src, const ColorFormat& base);

}  // namespace fg
