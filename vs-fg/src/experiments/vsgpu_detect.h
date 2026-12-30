// Async GPU scene/cadence measurement with two reusable ping-pong slots.
//
// Each slot has its own 88-byte device block, page-locked host buffer and CUDA event.
// A filter call can enqueue the next pair while the previous pair is still in flight;
// the event is waited on only when that pair's result is actually needed.
#pragma once

#include <cuda.h>
#include <map>
#include <string>
#include "VapourSynth4.h"
#include "VSVulkan4.h"
#include "gpu/vsgpu_cu.h"
#include "common/vfg_measure.h"

namespace vsgpu {

struct DetectOutcome {
  bool cut = false;
  bool cutByFallback = false;
  float mae = 0.0f;
  float blockMax = 0.0f;
};

class DetectAsync {
 public:
  DetectAsync() = default;
  ~DetectAsync() = default;
  DetectAsync(const DetectAsync&) = delete;
  DetectAsync& operator=(const DetectAsync&) = delete;

  // Creates the two reusable device/host/event slots. The CUDA context must be current.
  bool init(Cu& cu, Imports& imports, Semaphores& sems, Kernels& kernels, CUstream stream,
            const VSAPI* vsapi, const VSVULKANAPI* vk, VSCore* core, const VSVideoInfo& srcVi,
            float sceneThreshold, float cadenceThreshold, std::string& error);

  // Waits all in-flight events, releases imports/frame references and frees both slots.
  void destroy(Cu& cu, Imports& imports, const VSAPI* vsapi);

  // Launches one measurement asynchronously into a free slot. If both slots are occupied,
  // the oldest pending slot is completed into outcomes_ first. Duplicate indices are a no-op.
  bool launch(int index, const VSFrame* a, const VSFrame* b, std::string& error);

  // Waits for the pending slot matching this index, if any, and records its outcome.
  bool finishIndex(int index, std::string& error);

  // Waits for the oldest pending slot and records its outcome.
  bool finishPending(std::string& error);

  bool hasPending() const;
  int pendingIndex() const;
  bool hasPendingFor(int index) const;
  bool getOutcome(int index, DetectOutcome& out) const;
  bool hasOutcome(int index) const;
  void pruneBefore(int index);

 private:
  static constexpr int kSlots = 2;
  // Cap the completed-outcome map so a caller that never prunes (or jumps around) cannot grow it
  // without bound; the oldest (smallest index) entries are dropped first.
  static constexpr size_t kMaxOutcomes = 32;

  struct PlaneRef {
    CUdeviceptr base = 0;
    int pitch = 0;
    uint64_t memoryId = 0;
    uint64_t importOffset = 0;
    uint64_t importSize = 0;
  };

  struct Pending {
    bool valid = false;
    int index = -1;
    const VSFrame* fa = nullptr;
    const VSFrame* fb = nullptr;
    PlaneRef pa{}, pb{};
    int cols = 0;
    int rows = 0;
  };

  struct Slot {
    CUdeviceptr dev = 0;
    VfgGpuMeasure* host = nullptr;
    CUevent event = nullptr;
    Pending pending{};
  };

  bool importPlane(const VSVulkanExportedMemory& e, int planeHeight, PlaneRef& out,
                   std::string& error);
  bool waitInput(const VSFrame* in, int planes, std::string& error);
  void releasePlaneNoSync(PlaneRef& p);
  void cleanupPending(int slot);
  int findPendingSlot(int index) const;
  int oldestPendingSlot() const;
  bool completeSlot(int slot, std::string& error);
  bool acquireFreeSlot(int requestIndex, int& slot, std::string& error);
  DetectOutcome reduce(const VfgGpuMeasure& m, int cols, int rows) const;

  Cu* cu_ = nullptr;
  Imports* imports_ = nullptr;
  Semaphores* sems_ = nullptr;
  Kernels* kernels_ = nullptr;
  CUstream stream_ = nullptr;
  const VSAPI* vsapi_ = nullptr;
  const VSVULKANAPI* vk_ = nullptr;
  VSCore* core_ = nullptr;
  VSVideoInfo vi_{};
  float sceneThreshold_ = 0.12f;
  float cadenceThreshold_ = 0.005f;
  bool ready_ = false;

  Slot slots_[kSlots];
  std::map<int, DetectOutcome> outcomes_;
};

}  // namespace vsgpu
