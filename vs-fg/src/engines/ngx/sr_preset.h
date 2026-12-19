// The [SuperResolution] preset letters, shared by the VS parameter parsing (fg_create.cpp) and the
// engine pack's ini handling (sr_ini.cpp). Keeping them in their own header means the filter core
// never has to include Windows or the ini code just to validate one character.
#pragma once

#include <cctype>
#include <string>

namespace vdlssg {

// The preset letters the engine pack offers for SR: K (DLSS 4.5 default), M (INT8 precision, this
// project's previous fixed choice) and L (INT8 performance). One letter is the whole user-facing
// spelling: sr_preset=K / M / L.
inline char srPresetLetter(const std::string& preset) {
  if (preset.size() != 1) return 0;
  const char c = char(std::toupper(static_cast<unsigned char>(preset[0])));
  return (c == 'K' || c == 'M' || c == 'L') ? c : 0;
}

}  // namespace vdlssg
