// The engine pack's dlssg_sm86.ini: the [SuperResolution] Mode has to be raised while the proxy
// loads and put back exactly, and a crash in between must not leave the pack on the raised value
// for every other user of the folder. Split out of sr_session.cpp, which only needs to call it.
#pragma once

#include <string>

namespace vdlssg {

// "Mode=M-INT8" (this project's sm86 INT8 kernels, the default) or "Mode=M-FP16" when
// VDLSSG_SR_MODE names another family -- used only for A/B timing/quality comparison.
std::string srIniMode();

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