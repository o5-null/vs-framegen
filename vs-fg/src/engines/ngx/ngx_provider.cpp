// Provider registry: maps the script-facing kind name to a concrete NgxProvider, and dispatches the
// factory entry points declared in ngx_provider.h. The Sm86 provider lives in ngx_provider_sm86.cpp;
// the MFG-Unlocker skeleton lives in ngx_provider_mfg.cpp.

#include "engines/ngx/ngx_provider.h"

#include <cctype>

namespace vdlssg {

const char* providerKindName(NgxProviderKind kind) {
  switch (kind) {
    case NgxProviderKind::Sm86:
      return "sm86";
    case NgxProviderKind::MfgUnlocker:
      return "mfg";
  }
  return "unknown";
}

bool parseProviderKind(const std::string& text, NgxProviderKind& out) {
  std::string lower;
  lower.reserve(text.size());
  for (char c : text) {
    lower.push_back(char(std::tolower(static_cast<unsigned char>(c))));
  }
  if (lower.empty() || lower == "sm86") {
    out = NgxProviderKind::Sm86;
    return true;
  }
  if (lower == "mfg" || lower == "mfgunlocker" || lower == "mfg-unlocker") {
    out = NgxProviderKind::MfgUnlocker;
    return true;
  }
  return false;
}

std::unique_ptr<NgxProvider> createNgxProvider(NgxProviderKind kind) {
  switch (kind) {
    case NgxProviderKind::Sm86:
      return createSm86Provider();
    case NgxProviderKind::MfgUnlocker:
      return createMfgProvider();
  }
  return nullptr;
}

}  // namespace vdlssg
