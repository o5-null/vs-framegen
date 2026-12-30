// Layout shared by the CUDA scene-measure kernel and its host side.
//
// The kernel samples the same luma grid the CPU detector walks in fg_scene.cpp (every 4 pixels,
// clamped at the last row/column) and fills the two 9-bin unsigned orientation histograms, the
// coverage counts and the luma sums used for corr/mae. The host then turns them into
// hog/blockMax/corr/mae with the identical arithmetic, so the GPU path decides a cut or a duplicate
// pair exactly like the CPU path does.
#pragma once

struct VfgGpuMeasure {
  float blockMax;       // largest |lumaA - lumaB| over one 32x32 block, luma in [0,1]
  float histA[9];       // magnitude-weighted orientation bins, 0..pi
  float histB[9];
  unsigned int coverA;  // samples whose gradient cleared the magnitude gate
  unsigned int coverB;
  unsigned int samples; // (cols-1)*(rows-1), filled by the host
  // Global luma statistics over all cols*rows samples, for the corr/mae cut fallback.
  float sumA, sumB;
  float sumA2, sumB2;
  float sumAB, sumAbsDiff;
};
