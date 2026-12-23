// lsfg4_vk_signature.cpp - LSFG 4.0 pipeline graph (port of lsfg-vk lsfg-vk-pipeline/src/
// pipelines/v4_0.cpp + signature.hpp). The graph is fixed; building it at run time keeps the
// code close to upstream and avoids hand-maintained binding tables.
#include "engines/lsfg/lsfg4_vk_signature.h"

#include <algorithm>
#include <numeric>
#include <utility>

namespace lsfg {

Lsfg4VkDim lsfg4VkApply(const Lsfg4VkDim& base, const Lsfg4VkDim& flow, const Lsfg4VkExtentOp& op,
                        bool doubleWidth) {
  Lsfg4VkDim r = op.flow ? flow : base;
  for (const auto& step : op.ops) {
    r.w = (r.w + step.first) >> step.second;
    r.h = (r.h + step.first) >> step.second;
  }
  if (doubleWidth) r.w = (r.w + 1u) >> 1;
  return r;
}

namespace {

constexpr size_t kInvalid = 0;  // image 0 is the external input; INVALID bindings use it as dummy

class Builder {
 public:
  size_t addImage(VkFormat format, uint32_t flags, const Lsfg4VkExtentOp& extent,
                  uint32_t count = 1) {
    Lsfg4VkImageSig img;
    img.format = format;
    img.flags = flags;
    img.extent = extent;
    img.count = count;
    sig_.images.push_back(std::move(img));
    return sig_.images.size() - 1;
  }

  void addPass(const char* shader, uint32_t flags, std::vector<size_t> inputs,
               std::vector<size_t> outputs, const Lsfg4VkExtentOp& dispatch) {
    Lsfg4VkPassSig p;
    p.shader = shader;
    p.flags = flags;
    p.inputs = std::move(inputs);
    p.outputs = std::move(outputs);
    p.dispatch = dispatch;
    sig_.passes.push_back(std::move(p));
  }

  void split() { splitPasses_.push_back(sig_.passes.size()); }

  Lsfg4VkSignature finalize() {
    Lsfg4VkSignature out;
    const auto& passes = sig_.passes;
    const auto& images = sig_.images;

    // 1. Shader infos: first occurrence creates the entry; every pass appends its inputs/outputs.
    struct ShaderBuild {
      std::string name;
      bool hasHbdVariant = false;
      std::vector<std::vector<size_t>> sampled;
      std::vector<std::vector<size_t>> storage;
      std::vector<uint32_t> storageDescriptors;
    };
    std::vector<ShaderBuild> shaders;
    for (const auto& pass : passes) {
      auto it = std::find_if(shaders.begin(), shaders.end(),
                             [&](const ShaderBuild& s) { return s.name == pass.shader; });
      if (it == shaders.end()) {
        ShaderBuild sb;
        sb.name = pass.shader;
        sb.hasHbdVariant = (pass.flags & kL4PassHbdVariant) != 0;
        sb.sampled.resize(pass.inputs.size());
        sb.storage.resize(pass.outputs.size());
        shaders.push_back(std::move(sb));
        it = std::prev(shaders.end());
      }
      if (it->sampled.size() != pass.inputs.size() || it->storage.size() != pass.outputs.size()) {
        // Fixed graph invariant; a mismatch would mean a broken port.
        continue;
      }
      for (size_t i = 0; i < pass.inputs.size(); i++) it->sampled[i].push_back(pass.inputs[i]);
      for (size_t i = 0; i < pass.outputs.size(); i++) it->storage[i].push_back(pass.outputs[i]);
    }

    // 2. Descriptors: external inputs first, then storage + sampled descriptors per shader.
    for (size_t i = 0; i < images.size(); i++) {
      if (images[i].flags & kL4ImgExternalInput) {
        Lsfg4VkBindingSig b;
        b.storage = false;
        b.resources = {i};
        out.descriptors.push_back(std::move(b));
      }
    }
    for (auto& sh : shaders) {
      for (const auto& resources : sh.storage) {
        Lsfg4VkBindingSig st;
        st.storage = true;
        st.resources = resources;
        out.descriptors.push_back(std::move(st));
        sh.storageDescriptors.push_back(uint32_t(4 + out.descriptors.size() - 1));
        if (!resources.empty() && (images[resources.front()].flags & kL4ImgExternalOutput))
          continue;
        Lsfg4VkBindingSig sm;
        sm.storage = false;
        sm.resources = resources;
        out.descriptors.push_back(std::move(sm));
      }
    }

    // 3. Per-shader binding map: sampled inputs first, then storage outputs.
    for (const auto& sh : shaders) {
      Lsfg4VkShaderInfo info;
      info.name = sh.name;
      info.hasHbdVariant = sh.hasHbdVariant;
      for (const auto& res : sh.sampled) {
        size_t found = SIZE_MAX;
        for (size_t d = 0; d < out.descriptors.size(); d++) {
          const auto& desc = out.descriptors[d];
          bool ok = true;
          for (size_t idx : res) {
            if (idx == kInvalid) continue;
            if (std::find(desc.resources.begin(), desc.resources.end(), idx) ==
                desc.resources.end()) {
              ok = false;
              break;
            }
          }
          if (ok && !desc.storage) {
            found = d;
            break;
          }
        }
        info.descriptorMap.push_back(uint32_t(4 + (found == SIZE_MAX ? 0 : found)));
      }
      for (uint32_t b : sh.storageDescriptors) info.descriptorMap.push_back(b);
      out.shaders.push_back(std::move(info));
    }

    // 4. Stages: greedily group ready passes, sorted by shader name; split boundaries force the
    // next group of passes into a later stage.
    std::vector<size_t> written;
    for (size_t i = 0; i < images.size(); i++)
      if (images[i].flags & (kL4ImgExternalInput | kL4ImgReadBeforeWrite)) written.push_back(i);
    std::vector<size_t> remaining(passes.size());
    std::iota(remaining.begin(), remaining.end(), 0);
    size_t splitIdx = 0;
    std::pair<size_t, size_t> bounds{0, splitPasses_.empty() ? passes.size() : splitPasses_.front()};
    while (!remaining.empty()) {
      out.stages.emplace_back();
      std::vector<size_t> valid;
      for (size_t p : remaining) {
        if (p < bounds.first || p >= bounds.second) continue;
        bool ok = true;
        for (size_t in : passes[p].inputs) {
          if (std::find(written.begin(), written.end(), in) == written.end()) {
            ok = false;
            break;
          }
        }
        if (ok) valid.push_back(p);
      }
      if (valid.empty() && splitIdx < splitPasses_.size()) {
        ++splitIdx;
        bounds = {bounds.second, splitIdx < splitPasses_.size() ? splitPasses_[splitIdx]
                                                                : passes.size()};
        out.stages.pop_back();
        out.splitIndices.push_back(out.stages.size());
        continue;
      }
      if (valid.empty()) break;  // unreachable for the fixed graph
      std::stable_sort(valid.begin(), valid.end(),
                       [&](size_t a, size_t b) { return passes[a].shader < passes[b].shader; });
      for (size_t p : valid) {
        for (size_t o : passes[p].outputs) written.push_back(o);
        out.stages.back().passes.push_back(p);
        remaining.erase(std::find(remaining.begin(), remaining.end(), p));
      }
    }
    out.passes = passes;
    out.images = images;
    return out;
  }

 private:
  Lsfg4VkSignature sig_;
  std::vector<size_t> splitPasses_;  // pass indices at each split() call
};

Lsfg4VkSignature buildV4Graph() {
  Builder s;
  const uint32_t kAgg = kL4PassAggregate;
  const uint32_t kAggSkipTrail = kL4PassAggregate | kL4PassSkipTrailing;
  const uint32_t kGammaFlags = kL4PassAggregate | kL4PassTwiceAsWide | kL4PassSkipLeading;
  const uint32_t kEpsFlags = kL4PassAggregate | kL4PassTwiceAsWide;
  const uint32_t kDeltaFlags = kL4PassAggregate | kL4PassTwiceAsWide | kL4PassSkipLeading;
  const Lsfg4VkExtentOp frameExtent;  // flow=false, no ops

  const size_t source = s.addImage(VK_FORMAT_R8G8B8A8_UNORM,
                                   kL4ImgPinned | kL4ImgExternalInput | kL4ImgHbdVariant,
                                   frameExtent, 2);
  const size_t mip0 =
      s.addImage(VK_FORMAT_R8G8B8A8_UNORM, kL4ImgMipmaps | kL4ImgCeiled,
                 Lsfg4VkExtentOp(true), 7);
  s.addPass("lsfg4.0-mipmaps0", 0, {source}, {mip0}, Lsfg4VkExtentOp(63, 6));
  const size_t mip1 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, kL4ImgMipmaps | kL4ImgCeiled,
                                 Lsfg4VkExtentOp(127, 7), 3);
  s.addPass("lsfg4.0-mipmaps1", 0, {mip0}, {mip1}, Lsfg4VkExtentOp(511, 9));

  std::vector<size_t> alphaImageArray, gammaA, gammaB, epsA, epsB, deltaA, deltaB;
  std::vector<Lsfg4VkExtentOp> alphaImageExtents;
  size_t alphaImage2 = 0;
  Lsfg4VkExtentOp alphaImage2Extent;

  // Alpha pyramid, 10 levels (i = 0..9).
  for (uint32_t i = 0; i < 10; i++) {
    const Lsfg4VkExtentOp dispatch(7, 3);
    Lsfg4VkExtentOp extent((1u << i) - 1u, i);
    extent += Lsfg4VkExtentOp(1, 1);
    const size_t ff0 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 2);
    s.addPass("lsfg4.0-alpha0", kAggSkipTrail, {mip0, mip1}, {ff0}, extent + dispatch);
    const size_t ff1 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 2);
    s.addPass("lsfg4.0-alpha1", kAggSkipTrail, {ff0}, {ff1}, extent + dispatch);
    const size_t ff2 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, kL4ImgPinned, extent, 4);
    s.addPass("lsfg4.0-alpha2", kAggSkipTrail, {ff0, ff1}, {ff2}, extent + dispatch);
    if (i == 0) {
      alphaImage2 = ff2;
      alphaImage2Extent = extent;
    }
    extent += Lsfg4VkExtentOp(1, 1);
    const size_t ff3 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 4);
    s.addPass("lsfg4.0-alpha3", kAggSkipTrail, {ff2}, {ff3}, extent + dispatch);
    const size_t ff4 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 4);
    s.addPass("lsfg4.0-alpha4", kAggSkipTrail, {ff2, ff3}, {ff4}, extent + dispatch);
    const size_t result = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, kL4ImgPinned, extent, 8);
    s.addPass("lsfg4.0-alpha5", kAggSkipTrail, {ff4}, {result}, extent + dispatch);
    alphaImageArray.push_back(result);
    alphaImageExtents.push_back(extent);
  }

  // Beta (UI mask) chain at the finest alpha extent.
  const size_t betaImage = [&]() {
    const Lsfg4VkExtentOp dispatch(7, 3);
    Lsfg4VkExtentOp extent = alphaImage2Extent;
    const size_t ff0 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 2);
    s.addPass("lsfg4.0-beta0", kAgg, {alphaImage2}, {ff0}, extent + dispatch);
    const size_t betaTemporal = s.addImage(VK_FORMAT_R16_SFLOAT,
                                           kL4ImgPinned | kL4ImgReadBeforeWrite, extent, 1);
    extent += Lsfg4VkExtentOp(1, 1);
    const size_t ff1 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 2);
    s.addPass("lsfg4.0-beta1", kAgg, {ff0, betaTemporal}, {ff1}, extent + dispatch);
    const size_t ff2 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 2);
    s.addPass("lsfg4.0-beta2", kAgg, {ff1}, {ff2}, extent + dispatch);
    const size_t ff3 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 2);
    s.addPass("lsfg4.0-beta3", kAgg, {ff2}, {ff3}, extent + dispatch);
    const size_t betaImg = s.addImage(VK_FORMAT_R8_UNORM, kL4ImgPinned, alphaImage2Extent, 1);
    s.addPass("lsfg4.0-beta4", kAgg, {ff3}, {betaImg, betaTemporal},
              alphaImage2Extent + dispatch);
    return betaImg;
  }();

  auto vr = [](const char* base, bool alt) {
    return std::string(base) + (alt ? ".bwd" : ".fwd");
  };

  for (uint32_t i = 0; i < 10; i++) {
    const Lsfg4VkExtentOp dispatch(3, 2);

    // Gamma: 7 stages per direction, skip leading iterations at large resolutions.
    for (int a = 0; a < 2; a++) {
      const bool alt = a == 1;
      auto& arr = alt ? gammaB : gammaA;
      Lsfg4VkExtentOp extent = alphaImageExtents.at(9 - i);
      const size_t prev = i == 0 ? kInvalid : arr.back();
      const size_t ff0 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 3);
      s.addPass(vr("lsfg4.0-gamma0", alt).c_str(),
                kGammaFlags | (alt ? kL4PassSpecial2 : 0),
                {alphaImageArray.at(9 - i), prev}, {ff0}, extent + dispatch);
      extent += Lsfg4VkExtentOp(1, 1);
      const size_t ff1 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 4);
      s.addPass(vr("lsfg4.0-gamma1", alt).c_str(), kGammaFlags, {ff0}, {ff1},
                extent + dispatch);
      const size_t ff2 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 4);
      s.addPass(vr("lsfg4.0-gamma2", alt).c_str(), kGammaFlags, {ff1}, {ff2},
                extent + dispatch);
      const size_t ff3 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 4);
      s.addPass(vr("lsfg4.0-gamma3", alt).c_str(), kGammaFlags, {ff2}, {ff3},
                extent + dispatch);
      const size_t ff4 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 4);
      s.addPass(vr("lsfg4.0-gamma4", alt).c_str(), kGammaFlags, {ff3}, {ff4},
                extent + dispatch);
      extent = alphaImageExtents.at(9 - i);
      const size_t ff5 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 4);
      s.addPass(vr("lsfg4.0-gamma5", alt).c_str(), kGammaFlags, {ff4}, {ff5},
                extent + dispatch);
      const size_t result = s.addImage(VK_FORMAT_R16G16_SFLOAT, kL4ImgPinned, extent, 1);
      s.addPass(vr("lsfg4.0-gamma6", alt).c_str(), kGammaFlags, {ff5, prev}, {result},
                extent + dispatch);
      arr.push_back(result);
    }

    // Epsilon: only the three coarsest levels (i = 7..9).
    if (i >= 7) {
      for (int a = 0; a < 2; a++) {
        const bool alt = a == 1;
        auto& arr = alt ? epsB : epsA;
        Lsfg4VkExtentOp extent = alphaImageExtents.at(9 - i);
        const uint32_t extra = (i == 7 ? kL4PassSpecial : 0) | (alt ? kL4PassSpecial2 : 0);
        const size_t prev = i == 7 ? kInvalid : arr.back();
        const size_t ff0 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 4);
        s.addPass(vr("lsfg4.0-epsilon0", alt).c_str(), kEpsFlags | extra,
                  {alphaImageArray.at(9 - i), prev}, {ff0}, extent + dispatch);
        extent += Lsfg4VkExtentOp(1, 1);
        const size_t ff1 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 4);
        s.addPass(vr("lsfg4.0-epsilon1", alt).c_str(), kEpsFlags, {ff0}, {ff1},
                  extent + dispatch);
        const size_t ff2 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 4);
        s.addPass(vr("lsfg4.0-epsilon2", alt).c_str(), kEpsFlags, {ff1}, {ff2},
                  extent + dispatch);
        const size_t ff3 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 4);
        s.addPass(vr("lsfg4.0-epsilon3", alt).c_str(), kEpsFlags, {ff2}, {ff3},
                  extent + dispatch);
        extent = alphaImageExtents.at(9 - i);
        const size_t ff4 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 4);
        s.addPass(vr("lsfg4.0-epsilon4", alt).c_str(), kEpsFlags, {ff3}, {ff4},
                  extent + dispatch);
        const size_t result = s.addImage(VK_FORMAT_R16G16_SFLOAT, 0, extent, 1);
        s.addPass(vr("lsfg4.0-epsilon5", alt).c_str(),
                  kEpsFlags | (i == 7 ? kL4PassSpecial : 0), {ff4, prev}, {result},
                  extent + dispatch);
        arr.push_back(result);
      }
    }

    // Delta: 6 stages per direction, temporal chaining across i.
    for (int a = 0; a < 2; a++) {
      const bool alt = a == 1;
      auto& arr = alt ? deltaB : deltaA;
      Lsfg4VkExtentOp extent = alphaImageExtents.at(9 - i);
      const size_t epsPrev = i <= 7 ? kInvalid : (alt ? epsB.back() : epsA.back());
      const size_t ff0 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 2);
      s.addPass(vr("lsfg4.0-delta0", alt).c_str(),
                kDeltaFlags | (alt ? kL4PassSpecial2 : 0),
                {alphaImageArray.at(9 - i), alt ? gammaB.back() : gammaA.back(), epsPrev}, {ff0},
                extent + dispatch);
      extent += Lsfg4VkExtentOp(1, 1);
      const size_t ff1 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 2);
      s.addPass(vr("lsfg4.0-delta1", alt).c_str(), kDeltaFlags, {ff0}, {ff1},
                extent + dispatch);
      const size_t ff2 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 2);
      s.addPass(vr("lsfg4.0-delta2", alt).c_str(), kDeltaFlags, {ff1}, {ff2},
                extent + dispatch);
      const size_t ff3 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 2);
      s.addPass(vr("lsfg4.0-delta3", alt).c_str(), kDeltaFlags, {ff2}, {ff3},
                extent + dispatch);
      extent = alphaImageExtents.at(9 - i);
      const size_t ff4 = s.addImage(VK_FORMAT_R8G8B8A8_UNORM, 0, extent, 2);
      s.addPass(vr("lsfg4.0-delta4", alt).c_str(), kDeltaFlags, {ff3}, {ff4},
                extent + dispatch);
      const size_t result = s.addImage(VK_FORMAT_R16_SFLOAT, 0, extent, 2);
      const size_t prev = i == 0 ? kInvalid : arr.back();
      s.addPass(vr("lsfg4.0-delta5", alt).c_str(), kDeltaFlags, {ff4, prev}, {result},
                extent + dispatch);
      arr.push_back(result);
    }
  }

  // Prepare: blends the motion fields into the intermediary image read by generate.
  const Lsfg4VkExtentOp prepareExtent = alphaImageExtents.front();
  const size_t intermediary = s.addImage(VK_FORMAT_R16_SFLOAT, 0, prepareExtent, 2);
  s.addPass("lsfg4.0-prepare", 0, {epsA.back(), epsB.back(), deltaA.back(), deltaB.back()},
            {intermediary}, prepareExtent + Lsfg4VkExtentOp(15, 4));
  s.split();

  // Generate: one pass per generated frame, reads the prepared intermediates.
  const size_t result = s.addImage(VK_FORMAT_R8G8B8A8_UNORM,
                                   kL4ImgPinned | kL4ImgExternalOutput | kL4ImgHbdVariant,
                                   frameExtent, 1);
  s.addPass("lsfg4.0-generate", kL4PassHbdVariant,
            {source, gammaA.back(), gammaB.back(), epsA.back(), epsB.back(), deltaA.back(),
             deltaB.back(), intermediary, betaImage},
            {result}, frameExtent + Lsfg4VkExtentOp(15, 4));
  return s.finalize();
}

}  // namespace

const Lsfg4VkSignature& lsfg4VkSignature() {
  static const Lsfg4VkSignature sig = buildV4Graph();
  return sig;
}

}  // namespace lsfg
