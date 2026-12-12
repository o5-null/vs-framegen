// The 4x4 matrix helpers shared by the camera-matrix fit and the SR camera builder: also present
// twice (fg_io.cpp and ngx_session.cpp) before this was pulled out.
#pragma once

namespace vdlssg {
// 4x4 row-major inverse by Gauss-Jordan elimination. Fails on a collapsed pivot instead of
// returning garbage, so a bad camera matrix can fall back to the identity.
inline bool invert4(const float in[16], float out[16]) {
  double a[4][8] = {};
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) a[r][c] = double(in[r * 4 + c]);
    a[r][4 + r] = 1.0;
  }
  for (int col = 0; col < 4; ++col) {
    int pivot = col;
    for (int r = col + 1; r < 4; ++r) {
      if (std::fabs(a[r][col]) > std::fabs(a[pivot][col])) pivot = r;
    }
    if (std::fabs(a[pivot][col]) < 1e-12) return false;
    if (pivot != col) {
      for (int c = 0; c < 8; ++c) std::swap(a[col][c], a[pivot][c]);
    }
    const double inv = 1.0 / a[col][col];
    for (int c = 0; c < 8; ++c) a[col][c] *= inv;
    for (int r = 0; r < 4; ++r) {
      if (r == col) continue;
      const double f = a[r][col];
      if (f == 0.0) continue;
      for (int c = 0; c < 8; ++c) a[r][c] -= f * a[col][c];
    }
  }
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) out[r * 4 + c] = float(a[r][4 + c]);
  }
  return true;
}

inline void mul4(const float a[16], const float b[16], float out[16]) {
  float t[16];
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) {
      double sum = 0.0;
      for (int k = 0; k < 4; ++k) sum += double(a[r * 4 + k]) * double(b[k * 4 + c]);
      t[r * 4 + c] = float(sum);
    }
  }
  std::memcpy(out, t, sizeof(t));
}

// Row-major, Direct3D convention (right-handed view space, depth mapped to [0,1]).
inline void perspectiveRH(float fovY, float aspect, float nearZ, float farZ, float out[16]) {
  std::memset(out, 0, 16 * sizeof(float));
  const float y = 1.0f / std::tan(fovY * 0.5f);
  const float x = y / aspect;
  out[0] = x;
  out[5] = y;
  out[10] = farZ / (nearZ - farZ);
  out[11] = -1.0f;
  out[14] = nearZ * farZ / (nearZ - farZ);
}
}  // namespace vdlssg
