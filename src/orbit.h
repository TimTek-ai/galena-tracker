// orbit.h - small helpers around the Sgp4 library (no screen or Wi-Fi code here,
// so it can be tested on a computer).
#pragma once
#include <Sgp4.h>

// Julian date -> Unix time (seconds since 1970, UTC)
inline unsigned long jdToUnix(double jd) {
  return (unsigned long)((jd - 2440587.5) * 86400.0 + 0.5);
}

// 0..360 degrees -> "N", "NNE", ... "NW"
inline const char* compass16(double az) {
  static const char* d[] = {"N","NNE","NE","ENE","E","ESE","SE","SSE",
                            "S","SSW","SW","WSW","W","WNW","NW","NNW"};
  int i = (int)((az + 11.25) / 22.5) % 16;
  if (i < 0) i += 16;
  return d[i];
}
  
struct Pass {
  bool valid = false;
  unsigned long start = 0, peak = 0, end = 0;   // Unix times (UTC)
  double azStart = 0, azPeak = 0, azEnd = 0;     // degrees
  double maxEl = 0;                              // degrees
};

// Finds the pass that is happening now, or the next one that reaches at least
// minEl degrees. Starts searching 20 minutes back so a pass already in progress
// is found too.
inline Pass findPass(Sgp4& sat, unsigned long now, double minEl) {
  Pass p;
  sat.initpredpoint(now - 1200UL, 0.0);
  passinfo info;
  for (int tries = 0; tries < 30; ++tries) {
    if (!sat.nextpass(&info, 20)) return p;          // no pass found
    unsigned long end = jdToUnix(info.jdstop);
    if (end < now) continue;                         // already over
    if (info.maxelevation < minEl) continue;         // too low to bother with
    p.valid = true;
    p.start = jdToUnix(info.jdstart);
    p.peak = jdToUnix(info.jdmax);
    p.end = end;
    p.azStart = info.azstart;
    p.azPeak = info.azmax;
    p.azEnd = info.azstop;
    p.maxEl = info.maxelevation;
    return p;
  }
  return p;
}
