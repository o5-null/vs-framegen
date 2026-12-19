// NGX/DLSS-G session. The call order mirrors spike/main.cpp, which is proven against the
// dlssg_for_sm86 proxy on an sm_86 card:
//   Init -> GetCapabilityParameters -> AllocateParameters -> CREATE_DLSSG -> two Eval passes.
// Never switch to the static nvsdk_ngx_s.lib: the dynamic loader is what brings the real
// _nvngx.dll in from the DriverStore so the proxy can hook Feature creation.

#include "engines/ngx/ngx_session.h"
#include "engines/ngx/ngx_internal.h"

#include "gpu/d3d12/d3d12_ctx.h"
#include "common/fg_debug_log.h"
#include "common/fg_props.h"
#include "common/color_pack.h"
#include "common/mat4.h"
#include "engines/ngx/ngx_lease.h"
#if defined(FG_PLUGIN_VDLSSG)
#include "engines/ngx/sr_session.h"
#endif
#include "gpu/d3d12/nvof_motion.h"
#include "common/yuv.h"
#include "common/fg_log.h"

using fg::fromLinear;
using fg::toLinear;
using fg::transferIsHdr;
using fg::YuvCoefficients;
using fg::YuvQuant;
using fg::YuvRowWriter;
using fg::yuvCoefficients;
using fg::yuvQuant;
using fg::yuvRowToRgb;
using fg::yuvStoreSample;
using fg::yuvWriteClamp;

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <emmintrin.h>
#include <wrl/client.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers_dlssg.h>
#include <nvsdk_ngx_helpers_dlssg_d3d.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <thread>
#include <vector>

// Proxy loading, the pack's preset line, and picking the adapter NGX runs on. Split out of
// ngx_session.cpp; declarations in ngx_internal.h.
namespace vdlssg {

using Microsoft::WRL::ComPtr;
// The proxy is a normal DLL proxy for version.dll; it must be pulled in explicitly before NGX
// initialises, otherwise nothing intercepts the real runtime.
bool loadProxy(const std::wstring& proxyDir, HMODULE& module, std::string& error) {
  const std::wstring dll = proxyDir + L"\\version.dll";
  if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) {
    error = "proxy version.dll not found in the plugin directory";
    return false;
  }
  // The proxy writes its log next to itself; make sure the folder exists before it starts.
  CreateDirectoryW((proxyDir + L"\\dlssg_sm86").c_str(), nullptr);
  CreateDirectoryW((proxyDir + L"\\dlssg_sm86\\logs").c_str(), nullptr);

  // The proxy forwards everything it does not intercept to the real version.dll and resolves that
  // one through its own module name. A host that already imports version.dll (mpv does) gives it the
  // system copy to chain to; a host that does not (the interop build imports neither) would make the
  // forwarder find itself and jump into its own data. Pulling the system copy in first makes both
  // hosts look the same.
  //
  // Off by default: the preload changes what the proxy finds on its own, and the MPV host that works
  // today already has the system copy. A host without the import opts in with VDLSSG_VERSION_PRELOAD=1.
  const bool preloadSystemVersion =
      std::getenv("VDLSSG_VERSION_PRELOAD") && std::string(std::getenv("VDLSSG_VERSION_PRELOAD")) != "0";
  if (!GetModuleHandleW(L"version.dll") && preloadSystemVersion) {
    HMODULE systemVersion = LoadLibraryExW(L"version.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!systemVersion) {
      error = "could not load the system version.dll that the proxy forwards to";
      return false;
    }
  }

  module = LoadLibraryW(dll.c_str());
  if (!module) {
    char buf[256];
    std::snprintf(buf, sizeof(buf), "LoadLibraryW(version.dll) failed (error %lu)",
                  static_cast<unsigned long>(GetLastError()));
    error = buf;
    return false;
  }
  if (g_logEnabled.load(std::memory_order_relaxed)) {
    // The pack's proxy only installs its hooks in some hosts; knowing whether the module even made
    // it into the process is the first split when it stays silent.
    FGLOG_I("vdlssg", "proxy version.dll loaded at %p (GetFileVersionInfoSizeW=%p)",
                 static_cast<void*>(module),
                 reinterpret_cast<void*>(GetProcAddress(module, "GetFileVersionInfoSizeW")));
  }
  return true;
}

// DLSS-G's model preset is not an NGX parameter: the sm86 proxy reads it from the engine pack's own
// dlssg_sm86.ini while it installs and pins it for the rest of the process, so the only moment to
// choose one is before version.dll is loaded. Two are offered (see Config::preset); B is refused in
// frame_gen.cpp because it needs inputs this plugin cannot supply.
//
// 0.4.3-bugfix2 is the version this plugin is built against: its INI moved the preset onto the same
// [DLSSG] Preset key this code rewrites, and added [DLSSG] Mode / [XeSSFG] Mode. Only the preset is
// ours to touch - a Mode=Performance is deliberately left in place, so writing Preset must not
// reset the INI to a canned template.
constexpr int kPresetA = 1;
constexpr int kPresetC = 3;

std::string narrowPath(const std::wstring& wide) {
  const int need = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), int(wide.size()), nullptr, 0,
                                       nullptr, nullptr);
  std::string out(size_t(need > 0 ? need : 0), '\0');
  if (need > 0) {
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), int(wide.size()), &out[0], need, nullptr, nullptr);
  }
  return out;
}

const char* presetName(int preset) {
  return preset == kPresetA ? "a" : preset == kPresetC ? "c" : preset == 2 ? "b" : "unknown";
}

bool equalsIgnoreCase(const std::string& text, size_t begin, size_t end, const char* word) {
  const size_t len = std::strlen(word);
  if (end - begin != len) return false;
  for (size_t i = 0; i < len; ++i) {
    const char c = char(std::tolower(static_cast<unsigned char>(text[begin + i])));
    const char w = char(std::tolower(static_cast<unsigned char>(word[i])));
    if (c != w) return false;
  }
  return true;
}

// Finds the Preset value inside the INI's [DLSSG] section, at byte level, so every other byte of the
// file is preserved. Returns a/b/c as 1/2/3, 0 for anything this build does not know; `found` says
// whether the key exists at all and the value bytes are reported for the rewrite.
int readPresetValue(const std::string& text, bool* found, size_t* valueBegin, size_t* valueEnd) {
  if (found) *found = false;
  bool inDlssg = false;
  size_t lineStart = 0;
  while (lineStart < text.size()) {
    size_t lineEnd = text.find('\n', lineStart);
    if (lineEnd == std::string::npos) lineEnd = text.size();
    size_t bodyEnd = lineEnd;
    if (bodyEnd > lineStart && text[bodyEnd - 1] == '\r') --bodyEnd;
    size_t first = lineStart;
    while (first < bodyEnd && (text[first] == ' ' || text[first] == '\t')) ++first;

    if (first < bodyEnd && text[first] == '[') {
      const size_t close = text.find(']', first);
      const size_t headerEnd = close == std::string::npos || close >= bodyEnd ? bodyEnd : close + 1;
      inDlssg = equalsIgnoreCase(text, first, headerEnd, "[DLSSG]");
    } else if (inDlssg && first < bodyEnd) {
      const size_t eq = text.find('=', first);
      if (eq != std::string::npos && eq < bodyEnd) {
        size_t keyEnd = eq;
        while (keyEnd > first && (text[keyEnd - 1] == ' ' || text[keyEnd - 1] == '\t')) --keyEnd;
        if (equalsIgnoreCase(text, first, keyEnd, "Preset")) {
          size_t valueAt = eq + 1;
          while (valueAt < bodyEnd && (text[valueAt] == ' ' || text[valueAt] == '\t')) ++valueAt;
          size_t valueTo = bodyEnd;
          while (valueTo > valueAt && (text[valueTo - 1] == ' ' || text[valueTo - 1] == '\t')) --valueTo;
          if (found) *found = true;
          if (valueBegin) *valueBegin = valueAt;
          if (valueEnd) *valueEnd = valueTo;
          if (valueTo - valueAt != 1) return 0;
          const char letter = char(std::tolower(static_cast<unsigned char>(text[valueAt])));
          return letter == 'a' ? kPresetA : letter == 'b' ? 2 : letter == 'c' ? kPresetC : 0;
        }
      }
    }
    if (lineEnd == text.size()) break;
    lineStart = lineEnd + 1;
  }
  return 0;
}

// Sets [DLSSG] Preset to `requested` (kPresetA or kPresetC) in <proxyDir>\dlssg_sm86.ini, rewriting
// only that value. `requested` == 0 leaves the file alone and just reports what it holds. Returns the
// preset the file ends up with (0 when unset), and sets `error` only when a requested preset cannot
// be honoured.
int applyPreset(const std::wstring& proxyDir, int requested, std::string& error) {
  const std::wstring path = proxyDir + L"\\dlssg_sm86.ini";
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    // No pack at all: loadProxy() has the better message for that, so stay quiet unless asked.
    if (requested != 0) {
      error = std::string("preset ") + presetName(requested) + ": no dlssg_sm86.ini in " +
              narrowPath(proxyDir);
    }
    return 0;
  }
  std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  file.close();

  bool found = false;
  size_t valueBegin = 0;
  size_t valueEnd = 0;
  const int current = readPresetValue(text, &found, &valueBegin, &valueEnd);
  if (!found) {
    if (requested != 0) {
      error = std::string("preset ") + presetName(requested) + ": " + narrowPath(path) +
              " has no [DLSSG] Preset key (only the DLSS 4.5 engine pack has one)";
    }
    return 0;
  }
  if (requested == 0 || requested == current) return current;

  // Write beside the file and swap it in, so a crash mid-write cannot leave a truncated pack INI.
  text.replace(valueBegin, valueEnd - valueBegin, 1, requested == kPresetA ? 'A' : 'C');
  const std::wstring temp = path + L".tmp";
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (out) out.write(text.data(), std::streamsize(text.size()));
    out.close();
    if (!out) {
      const unsigned long code = static_cast<unsigned long>(GetLastError());
      DeleteFileW(temp.c_str());
      error = std::string("preset ") + presetName(requested) + ": cannot write " + narrowPath(path) +
              " (error " + std::to_string(code) + ")";
      return current;
    }
  }
  if (!MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    const unsigned long code = static_cast<unsigned long>(GetLastError());
    DeleteFileW(temp.c_str());
    error = std::string("preset ") + presetName(requested) + ": cannot replace " + narrowPath(path) +
            " (error " + std::to_string(code) + ")";
    return current;
  }
  return requested;
}

bool pickAdapter(int index, ComPtr<IDXGIAdapter1>& adapter, std::string& error) {
  ComPtr<IDXGIFactory2> factory;
  const HRESULT r = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
  if (FAILED(r)) {
    error = "CreateDXGIFactory2 failed";
    return false;
  }
  if (FAILED(factory->EnumAdapters1(UINT(index), &adapter))) {
    error = "no DXGI adapter with index " + std::to_string(index);
    return false;
  }
  return true;
}

// The sm86 proxy hooks CUDA module creation and swaps in its sm_86 kernel pack for ONE device: at
// install it routes to a single physical GPU and records that choice as "selected_luid" in its own
// log. NGX initialises once per process and cannot be retried, so choosing an index that misses
// that card fails in CreateDlssgFeature with 0xbad00002 - the runtime's own sm_89 cubin reaches
// CreateCuModule on a device the proxy never patched (nvapi status -1). Follow the proxy instead of
// guessing.
//
// The proxy writes its log through a buffer that only reaches the disk when the process exits, so
// this session's own record is not there to read. What is there is every earlier session on the
// same boot, and the LUID it routes to depends on the adapter set, not on the caller: on this
// machine 23 consecutive installs all named the same card. So the newest record is the hint; the
// pid match is kept first in case a build ever flushes line by line.
bool proxyInstallLuid(const std::wstring& proxyDir, LUID& luid, bool* ownRecord) {
  const std::wstring path = proxyDir + L"\\dlssg_sm86\\logs\\dlssg_sm86.log";
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0) {
    CloseHandle(file);
    return false;
  }
  // Only the tail matters: the newest install record is at the end of the file.
  const long long window = 512 * 1024;
  LARGE_INTEGER at{};
  at.QuadPart = size.QuadPart > window ? size.QuadPart - window : 0;
  if (!SetFilePointerEx(file, at, nullptr, FILE_BEGIN)) {
    CloseHandle(file);
    return false;
  }
  std::string text(size_t(size.QuadPart - at.QuadPart), '\0');
  DWORD got = 0;
  const bool ok = ReadFile(file, &text[0], DWORD(text.size()), &got, nullptr) != 0;
  CloseHandle(file);
  if (!ok) return false;
  text.resize(got);

  // The proxy writes "2026-11-19 13:31:21.889  pid 44680  vspipe.exe  I  {json}", so the pid lives in
  // the text prefix, not in the record itself. Match it inside the prefix only, spaces included, so
  // that pid 4468 cannot match 44680.
  const std::string pidTag = " pid " + std::to_string(GetCurrentProcessId()) + " ";
  const std::string key = "\"selected_luid\":\"0x";
  bool found = false;
  bool ours = false;
  size_t pos = 0;
  while ((pos = text.find("\"event\":\"install\"", pos)) != std::string::npos) {
    const size_t lineBegin = text.rfind('\n', pos);
    const size_t begin = lineBegin == std::string::npos ? 0 : lineBegin + 1;
    const size_t lineEnd = text.find('\n', pos);
    const size_t end = lineEnd == std::string::npos ? text.size() : lineEnd;
    const size_t value = text.find(key, pos);
    pos = end;
    if (value == std::string::npos || value > end) continue;
    // The record holds LUID::LowPart (it is what identifies a device here); the log prints %x.
    luid.LowPart = std::strtoul(text.c_str() + value + key.size(), nullptr, 16);
    luid.HighPart = 0;
    found = true;
    ours = text.substr(begin, end - begin).find(pidTag) != std::string::npos;
  }
  if (ownRecord) *ownRecord = ours;
  return found;
}

// A pack that has never run has an empty log, so its first session in a process cannot learn the
// proxy's card from its own record. The pack folders live side by side under bin\ and the proxy's
// choice is a machine constant, so a sibling pack's last install record answers just as well.
bool siblingInstallLuid(const std::wstring& proxyDir, LUID& luid, std::wstring* packName) {
  const size_t cut = proxyDir.find_last_of(L"\\/");
  if (cut == std::wstring::npos) return false;
  const std::wstring parent = proxyDir.substr(0, cut);
  WIN32_FIND_DATAW entry{};
  HANDLE search = FindFirstFileW((parent + L"\\*").c_str(), &entry);
  if (search == INVALID_HANDLE_VALUE) return false;
  bool found = false;
  do {
    if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
    if (entry.cFileName[0] == L'.') continue;
    const std::wstring sibling = parent + L"\\" + entry.cFileName;
    if (_wcsicmp(sibling.c_str(), proxyDir.c_str()) == 0) continue;
    LUID candidate{};
    bool ignored = false;
    if (proxyInstallLuid(sibling, candidate, &ignored)) {
      luid = candidate;
      found = true;
      if (packName) *packName = entry.cFileName;
    }
  } while (FindNextFileW(search, &entry));
  FindClose(search);
  return found;
}

// EnumOutputs succeeds on outputs that are attached but switched off (a card with no desktop), so
// ask the output itself: AttachedToDesktop is what separates the card the desktop runs on from one
// that merely has a connector.
bool hasDesktopOutput(IDXGIAdapter1* adapter) {
  ComPtr<IDXGIOutput> output;
  if (adapter->EnumOutputs(0, &output) != S_OK) return false;
  DXGI_OUTPUT_DESC desc{};
  return SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop;
}

std::string adapterName(IDXGIAdapter1* adapter) {
  DXGI_ADAPTER_DESC1 desc{};
  if (FAILED(adapter->GetDesc1(&desc))) return "unknown adapter";
  char narrow[256];
  std::snprintf(narrow, sizeof(narrow), "%ls", desc.Description);
  return narrow;
}

// One enumerator walk that both the LUID match and the fallback use. *indexOut receives the DXGI
// index of the adapter chosen, for the log line.
bool pickAdapterMatching(ComPtr<IDXGIAdapter1>& adapter, bool matchLowLuid, unsigned long lowLuid,
                         UINT* indexOut, std::string& error) {
  ComPtr<IDXGIFactory1> factory;
  const HRESULT r = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
  if (FAILED(r)) {
    error = "CreateDXGIFactory2 failed";
    return false;
  }
  // Fallback preference, in order: an NVIDIA adapter that drives a display (the card the proxy
  // routes to on a desktop machine), then any NVIDIA adapter, then adapter 0.
  ComPtr<IDXGIAdapter1> nvidiaWithOutput, nvidia, first;
  UINT nvidiaWithOutputIndex = 0, nvidiaIndex = 0, firstIndex = 0;
  for (UINT index = 0;; ++index) {
    ComPtr<IDXGIAdapter1> candidate;
    if (factory->EnumAdapters1(index, &candidate) == DXGI_ERROR_NOT_FOUND) break;
    DXGI_ADAPTER_DESC1 desc{};
    candidate->GetDesc1(&desc);
    if (matchLowLuid) {
      if (desc.AdapterLuid.LowPart == lowLuid) {
        adapter = candidate;
        *indexOut = index;
        return true;
      }
      continue;
    }
    if (!first) {
      first = candidate;
      firstIndex = index;
    }
    if (desc.VendorId == 0x10de) {
      if (!nvidia) {
        nvidia = candidate;
        nvidiaIndex = index;
      }
      if (!nvidiaWithOutput && hasDesktopOutput(candidate.Get())) {
        nvidiaWithOutput = candidate;
        nvidiaWithOutputIndex = index;
      }
    }
  }
  if (matchLowLuid) {
    error = "no DXGI adapter carries the proxy's selected LUID";
    return false;
  }
  if (nvidiaWithOutput) {
    adapter = nvidiaWithOutput;
    *indexOut = nvidiaWithOutputIndex;
  } else if (nvidia) {
    adapter = nvidia;
    *indexOut = nvidiaIndex;
  } else {
    adapter = first;
    *indexOut = firstIndex;
  }
  if (!adapter) {
    error = "no DXGI adapter found";
    return false;
  }
  return true;
}

// Which device the session runs on. gpu= names one; otherwise the certificate comes from the proxy
// itself, and only when it left no record does the session fall back to a preferred adapter.
bool resolveAdapterLocal(const Config& config, ComPtr<IDXGIAdapter1>& adapter,
                         std::string& error) {
  const char* tag = config.engine == Engine::Dlss ? "vdlssg" : "vxessfg";
  if (!config.adapterAuto) return pickAdapter(config.adapterIndex, adapter, error);

  UINT index = 0;
  LUID luid{};
  bool ownRecord = false;
  bool recorded = proxyInstallLuid(config.proxyDir, luid, &ownRecord);
  for (int attempt = 0; !recorded && attempt < 5; ++attempt) {
    Sleep(20);
    recorded = proxyInstallLuid(config.proxyDir, luid, &ownRecord);
  }
  std::wstring borrowedPack;
  if (!recorded) {
    recorded = siblingInstallLuid(config.proxyDir, luid, &borrowedPack);
  }
  if (recorded) {
    std::string luidError;
    if (pickAdapterMatching(adapter, true, luid.LowPart, &index, luidError)) {
      if (config.log) {
        std::string source;
        if (!borrowedPack.empty()) {
          char narrow[64];
          std::snprintf(narrow, sizeof(narrow), "%ls", borrowedPack.c_str());
          source = std::string("the ") + narrow + " pack's last install";
        } else {
          source = ownRecord ? "this session's" : "last install";
        }
        fglog::writef(fglog::Level::Info, tag, "adapter %u follows the proxy (%s record): LUID 0x%lx, %s",
                     index, source.c_str(), static_cast<unsigned long>(luid.LowPart),
                     adapterName(adapter.Get()).c_str());
      }
      return true;
    }
    if (config.log) {
      fglog::writef(fglog::Level::Info, tag, "%s; picking an adapter by preference instead",
                   luidError.c_str());
    }
  }
  if (!pickAdapterMatching(adapter, false, 0, &index, error)) return false;
  if (config.log) {
    fglog::writef(fglog::Level::Info, tag, "adapter %u by preference (no gpu= and no proxy record): %s",
                 index, adapterName(adapter.Get()).c_str());
  }
  return true;
}




// Solves the 3x3 system m * x = b with Cramer's rule.
// Van der Corput / Halton in base 2 and 3: the pair DLSS SR documents for jitter, in texels. The
// runtime subtracts the offset when it samples the history, so the host does not move the image.

bool resolveAdapter(const Config& config, IUnknown** adapterOut, std::string& error) {
  ComPtr<IDXGIAdapter1> adapter;
  if (!resolveAdapterLocal(config, adapter, error)) return false;
  *adapterOut = adapter.Detach();
  return true;
}
}  // namespace vdlssg
