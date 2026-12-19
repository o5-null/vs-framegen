// The engine pack's ini handling: see sr_ini.h.
#include "engines/ngx/sr_ini.h"
#include "engines/ngx/sr_preset.h"
#include "common/fg_log.h"

#include <Windows.h>

#include <cstdio>
#include <cstdlib>
#include <string>

namespace vdlssg {

// The preset this run asks for, as the ini spells it ("Mode=K-INT8"). K is the DLSS 4.5 default;
// M is the INT8 precision tier this project always used; L is the INT8 performance tier. The preset
// is a per-session choice: srRaiseIniMode() writes it before the proxy loads, so a rebuilt filter
// picks up a new letter without restarting the process. The letter comes from the VS option
// sr_preset (Config::srPreset, which defaults to K); VDLSSG_SR_PRESET still overrides it for A/B runs.
static const char* g_srPresetMode = nullptr;

void srSetPreset(char letter) {
  static std::string mode;
  if (letter && srPresetLetter(std::string(1, letter))) {
    mode = std::string("Mode=") + char(std::toupper(static_cast<unsigned char>(letter))) + "-INT8";
    g_srPresetMode = mode.c_str();
  } else {
    g_srPresetMode = nullptr;
  }
}

std::string srIniMode() {
  // VDLSSG_SR_MODE stays the sharper override: it names a complete mode string (M-FP16, L-INT8),
  // which is what A/B comparisons and the srprobe use.
  const char* env = std::getenv("VDLSSG_SR_MODE");
  if (env && (env[0] == 'M' || env[0] == 'L' || env[0] == 'K')) return std::string("Mode=") + env;
  const char* envPreset = std::getenv("VDLSSG_SR_PRESET");
  if (envPreset && srPresetLetter(envPreset)) {
    return std::string("Mode=") + char(std::toupper(static_cast<unsigned char>(envPreset[0]))) +
           "-INT8";
  }
  if (g_srPresetMode) return g_srPresetMode;
  return "Mode=K-INT8";
}

// Moves the pack's `[SuperResolution] Mode` to the preset this run asks for and returns the line it
// replaced, so the file can be put back exactly. Off leaves SR alone (the runtime then picks
// NVIDIA's own family, which rejects an LDR frame on this GPU with 0xbad00005 --
// docs/sr-capability-2026-11-30.md); the INT8 modes run this project's kernels, which is the
// combination that starts.
// The section is located through its `[header]` so the earlier `Mode=` (the DLSS-G runtime source)
// is never touched.
// The backend reads its ini when the proxy loads, so the mode is raised for the duration of that
// call and put back immediately. A plugin crash in between would leave the pack on M-FP16 with SR
// interception on for every other user of the folder, so the original text is also parked next to
// the ini; srRecoverIniMode() restores it from there on the next session.
std::wstring srIniBackupPath(const std::wstring& iniPath) { return iniPath + L".vdlssg-orig"; }

std::string srRaiseIniMode(const std::wstring& iniPath) {
  FILE* f = nullptr;
  if (_wfopen_s(&f, iniPath.c_str(), L"rb") != 0 || !f) return {};
  std::string text;
  char buf[4096];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
  std::fclose(f);
  const size_t header = text.find("[SuperResolution]");
  if (header == std::string::npos) return {};
  const size_t modeAt = text.find("\nMode=", header);
  if (modeAt == std::string::npos) return {};
  const size_t valueAt = modeAt + 1;
  const size_t modeEnd = text.find('\n', valueAt);
  const std::string previous = text.substr(
      valueAt, modeEnd == std::string::npos ? std::string::npos : modeEnd - valueAt);
  if (previous == srIniMode()) return {};
  if (FILE* backup = nullptr; _wfopen_s(&backup, srIniBackupPath(iniPath).c_str(), L"wb") == 0 &&
                             backup) {
    std::fwrite(text.data(), 1, text.size(), backup);
    std::fclose(backup);
  }
  text.replace(valueAt, previous.size(), srIniMode());
  if (_wfopen_s(&f, iniPath.c_str(), L"wb") != 0 || !f) return {};
  std::fwrite(text.data(), 1, text.size(), f);
  std::fclose(f);
  return previous;
}

void srRestoreIniMode(const std::wstring& iniPath, const std::string& previous) {
  if (previous.empty()) return;
  FILE* f = nullptr;
  if (_wfopen_s(&f, iniPath.c_str(), L"rb") != 0 || !f) return;
  std::string text;
  char buf[4096];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
  std::fclose(f);
  const size_t header = text.find("[SuperResolution]");
  if (header == std::string::npos) return;
  // The value this run asks for: the same string srRaiseIniMode() wrote, so the file is put back
  // even though the preset (and so srIniMode()) may already name another one.
  const std::string current = srIniMode();
  const size_t at = text.find(current, header);
  if (at == std::string::npos) return;
  text.replace(at, current.size(), previous);
  if (_wfopen_s(&f, iniPath.c_str(), L"wb") != 0 || !f) return;
  std::fwrite(text.data(), 1, text.size(), f);
  std::fclose(f);
  DeleteFileW(srIniBackupPath(iniPath).c_str());
}

// Undoes srRaiseIniMode() when a previous run died between the raise and the restore: the backup
// holds the file exactly as it was, and it is only written while the raised mode is in the file.
void srRecoverIniMode(const std::wstring& iniPath, bool log) {
  const std::wstring backupPath = srIniBackupPath(iniPath);
  FILE* backup = nullptr;
  if (_wfopen_s(&backup, backupPath.c_str(), L"rb") != 0 || !backup) return;
  std::string original;
  char buf[4096];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof(buf), backup)) > 0) original.append(buf, n);
  std::fclose(backup);
  if (original.empty()) {
    DeleteFileW(backupPath.c_str());
    return;
  }
  FILE* out = nullptr;
  if (_wfopen_s(&out, iniPath.c_str(), L"wb") == 0 && out) {
    std::fwrite(original.data(), 1, original.size(), out);
    std::fclose(out);
    if (log) FGLOG_I("vdlssg sr", "restored %ls from an interrupted run", iniPath.c_str());
  }
  DeleteFileW(backupPath.c_str());
}

}  // namespace vdlssg