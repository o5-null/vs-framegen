// The engine pack's dlssg_sm86.ini: the [SuperResolution] Mode has to be raised while the proxy
// loads and put back exactly, and a crash in between must not leave the pack on the raised value
// for every other user of the folder. Split out of sr_session.cpp, which only needs to call it.
#pragma once

#include <string>

namespace vdlssg {

// The [SuperResolution] Mode value this run asks for. Default "Mode=K-INT8"; srSetPreset() (fed by
// the vpy option sr_preset=K|M|L) names another preset, and VDLSSG_SR_MODE (e.g. M-FP16) overrides
// both for A/B comparisons. The preset is per session, so changing it needs a filter rebuild but not
// a restart: the ini is raised again before the next srLoadProxy().
std::string srIniMode();

// Names the preset the next srRaiseIniMode()/srIniMode() should use: 'K', 'M' or 'L'
// (case-insensitive). 0 clears it back to the default (K). Called before srLoadProxy().
void srSetPreset(char letter);

// Sidecar that parks the original file while the mode is raised: <ini>.vdlssg-orig.
std::wstring srIniBackupPath(const std::wstring& iniPath);

// Rewrites the [SuperResolution] Mode line and returns the line it replaced, so the caller can put
// the file back with srRestoreIniMode(). Empty when the ini has no such section or it already holds
// the wanted value.
std::string srRaiseIniMode(const std::wstring& iniPath);
void srRestoreIniMode(const std::wstring& iniPath, const std::string& previous);

// Undoes srRaiseIniMode() when a previous run died between the raise and the restore.
void srRecoverIniMode(const std::wstring& iniPath, bool log);

}  // namespace vdlssg