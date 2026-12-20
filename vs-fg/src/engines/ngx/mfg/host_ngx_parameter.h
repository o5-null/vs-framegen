// NVSDK_NGX_Parameter implementation owned by the host (vs-fg).
//
// A replacement NGX provider DLL (MFG-Unlocker style, or ANR) exports the D3D12 provider entry
// points but not the NGX core's parameter allocator (NVSDK_NGX_D3D12_AllocateParameters /
// GetCapabilityParameters live in nvngx.dll on the stock path). The provider contract for such a
// host-owned object is: the host supplies the NVSDK_NGX_Parameter, the provider fills it through
// its NVSDK_NGX_D3D12_PopulateParameters_Impl export, and each call reads its inputs back out of
// it. This class is that object; the vtable order matches nvsdk_ngx_params.h (Set x8, Get x8,
// Reset). Values are stored with their type and converted on read, because providers in the wild
// query numeric keys with a different width than the one they were set with.
#pragma once

#include <nvsdk_ngx_params.h>

#include <map>
#include <string>

namespace vdlssg {

class HostNgxParameter final : public NVSDK_NGX_Parameter {
 public:
  void Set(const char* name, unsigned long long value) override { storeU64(name, value); }
  void Set(const char* name, float value) override { storeFloat(name, value); }
  void Set(const char* name, double value) override { storeDouble(name, value); }
  void Set(const char* name, unsigned int value) override { storeU64(name, value); }
  void Set(const char* name, int value) override { storeU64(name, static_cast<unsigned long long>(value)); }
  void Set(const char* name, ID3D11Resource* value) override { storePointer(name, value, Type::Resource11); }
  void Set(const char* name, ID3D12Resource* value) override { storePointer(name, value, Type::Resource12); }
  void Set(const char* name, void* value) override { storePointer(name, value, Type::Pointer); }

  NVSDK_NGX_Result Get(const char* name, unsigned long long* out) const override {
    Value value;
    if (!lookup(name, out != nullptr, value)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *out = integral(value);
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result Get(const char* name, float* out) const override {
    Value value;
    if (!lookup(name, out != nullptr, value)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *out = static_cast<float>(real(value));
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result Get(const char* name, double* out) const override {
    Value value;
    if (!lookup(name, out != nullptr, value)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *out = real(value);
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result Get(const char* name, unsigned int* out) const override {
    Value value;
    if (!lookup(name, out != nullptr, value)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *out = static_cast<unsigned int>(integral(value));
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result Get(const char* name, int* out) const override {
    Value value;
    if (!lookup(name, out != nullptr, value)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *out = static_cast<int>(static_cast<long long>(integral(value)));
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result Get(const char* name, ID3D11Resource** out) const override {
    Value value;
    if (!lookup(name, out != nullptr, value)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *out = static_cast<ID3D11Resource*>(value.pointer);
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result Get(const char* name, ID3D12Resource** out) const override {
    Value value;
    if (!lookup(name, out != nullptr, value)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *out = static_cast<ID3D12Resource*>(value.pointer);
    return NVSDK_NGX_Result_Success;
  }
  NVSDK_NGX_Result Get(const char* name, void** out) const override {
    Value value;
    if (!lookup(name, out != nullptr, value)) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *out = value.pointer;
    return NVSDK_NGX_Result_Success;
  }

  void Reset() override { values_.clear(); }

 private:
  enum class Type { None, U64, Float, Double, Resource11, Resource12, Pointer };
  struct Value {
    Type type = Type::None;
    unsigned long long bits = 0;
    double number = 0.0;
    void* pointer = nullptr;
  };

  void storeU64(const char* name, unsigned long long value) {
    if (!name) return;
    Value& slot = values_[name];
    slot.type = Type::U64;
    slot.bits = value;
    slot.number = static_cast<double>(value);
    slot.pointer = nullptr;
  }
  void storeFloat(const char* name, float value) {
    if (!name) return;
    Value& slot = values_[name];
    slot.type = Type::Float;
    slot.number = value;
    slot.pointer = nullptr;
  }
  void storeDouble(const char* name, double value) {
    if (!name) return;
    Value& slot = values_[name];
    slot.type = Type::Double;
    slot.number = value;
    slot.pointer = nullptr;
  }
  void storePointer(const char* name, void* value, Type type) {
    if (!name) return;
    Value& slot = values_[name];
    slot.type = type;
    slot.pointer = value;
  }

  bool lookup(const char* name, bool outputValid, Value& out) const {
    if (!name || !outputValid) return false;
    const auto found = values_.find(name);
    if (found == values_.end() || found->second.type == Type::None) return false;
    out = found->second;
    return true;
  }
  static unsigned long long integral(const Value& value) {
    switch (value.type) {
      case Type::U64: return value.bits;
      case Type::Float:
      case Type::Double: return static_cast<unsigned long long>(value.number < 0.0 ? 0.0 : value.number + 0.5);
      default: return 0;
    }
  }
  static double real(const Value& value) {
    switch (value.type) {
      case Type::U64: return static_cast<double>(value.bits);
      case Type::Float:
      case Type::Double: return value.number;
      default: return 0.0;
    }
  }

  mutable std::map<std::string, Value> values_;
};

}  // namespace vdlssg
