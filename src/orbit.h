// orbit.h - small helpers around the Sgp4 library (no screen or Wi-Fi code here,
// so it can be tested on a computer).
#pragma once
#include <Arduino.h>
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

  // The part of the pass you can actually see with your eyes:
  // the sky is dark (sun more than 6 deg below the horizon), the ISS is still
  // lit by the sun (not in Earth's shadow), and it's at least 10 deg up.
  unsigned long visFrom = 0, visPeak = 0, visTo = 0;
  double azVisFrom = 0, azVisTo = 0, visMaxEl = 0;
  bool appearsFromShadow = false;    // pops into view part-way up the sky
  bool fadesIntoShadow = false;      // disappears before it sets
  bool visible() const { return visTo >= visFrom + 120; }  // at least 2 minutes
};

const double VIS_MIN_EL = 10.0;    // lower than this is lost behind houses and trees
const unsigned long VIS_STEP = 20; // seconds between visibility checks

// Works out the visible part of a pass. Changes sat's current position, so call
// sat.findsat(now) again afterwards if you need it.
inline void addVisibility(Sgp4& sat, Pass& p) {
  bool seen = false;
  for (unsigned long t = p.start; t <= p.end; t += VIS_STEP) {
    sat.findsat(t);
    // satVis: -2 below horizon, -1 sky too bright, 0..999 (partly) in shadow, 1000 lit
    bool lit = sat.satVis >= 500 && sat.satEl >= VIS_MIN_EL;
    if (lit) {
      if (!seen) { p.visFrom = t; p.azVisFrom = sat.satAz; seen = true; }
      p.visTo = t; p.azVisTo = sat.satAz;
      if (sat.satEl > p.visMaxEl) { p.visMaxEl = sat.satEl; p.visPeak = t; }
    }
    delay(0);   // let the ESP32 do its housekeeping during long searches
  }
  if (seen) {
    sat.findsat(p.visFrom - VIS_STEP);
    p.appearsFromShadow = sat.satEl >= VIS_MIN_EL && sat.satVis >= 0 && sat.satVis < 500;
    sat.findsat(p.visTo + VIS_STEP);
    p.fadesIntoShadow = sat.satEl >= VIS_MIN_EL && sat.satVis >= 0 && sat.satVis < 500;
  }
}

// Finds the pass that is happening now, or the next one that reaches at least
// minEl degrees. Starts searching 20 minutes back so a pass already in progress
// is found too. With needVisible, skips passes you can't see and looks further
// ahead (up to maxPasses passes, about 10 days).
inline Pass findPass(Sgp4& sat, unsigned long now, double minEl,
                     bool needVisible = false, int maxPasses = 30) {
  Pass p;
  sat.initpredpoint(now - 1200UL, 0.0);
  passinfo info;
  for (int tries = 0; tries < maxPasses; ++tries) {
    if (!sat.nextpass(&info, 20)) return Pass();     // no pass found
    unsigned long end = jdToUnix(info.jdstop);
    if (end < now) continue;                         // already over
    if (info.maxelevation < minEl) continue;         // too low to bother with
    p = Pass();
    p.start = jdToUnix(info.jdstart);
    p.peak = jdToUnix(info.jdmax);
    p.end = end;
    p.azStart = info.azstart;
    p.azPeak = info.azmax;
    p.azEnd = info.azstop;
    p.maxEl = info.maxelevation;
    // quick skip: bright sky at the start, middle and end means nothing to see
    bool allDaylight = info.visstart == daylight && info.vismax == daylight &&
                       info.visstop == daylight;
    if (!allDaylight) {
      double keep = sat.getpredpoint();   // addVisibility moves the search point
      addVisibility(sat, p);
      sat.setpredpoint(keep);
    }
    if (needVisible && !p.visible()) continue;
    p.valid = true;
    return p;
  }
  return Pass();
}
