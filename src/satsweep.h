// satsweep.h - every active satellite: where it is right now, and what its job is.
//
// Data: CelesTrak "GP" orbit data in CSV format (FORMAT=csv). CSV rather than
// the old TLE format because satellites launched since July 2026 have 6-digit
// catalogue numbers, which TLE can't hold - CelesTrak only offers them as CSV.
//
// No Wi-Fi or screen code here, so it can be tested on a computer.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <sgp4unit.h>
#include <sgp4coord.h>
#include <visible.h>

namespace sats {

// What each satellite is for
enum Job : uint8_t { J_INTERNET, J_COMMS, J_NAV, J_IMAGING, J_WEATHER, J_SCIENCE,
                     J_AMATEUR, J_MILITARY, J_STATION, J_OTHER, NJOBS };
const char* const JOB_NAMES[NJOBS] = {"Internet", "Phones & TV", "Navigation", "Earth photos",
                                       "Weather", "Science", "Radio hams", "Military",
                                       "Space station", "Other"};
const uint8_t BY_NAME = 0xFF;   // "work out the job from the satellite's name"

// The groups we download, in order. A satellite keeps the job of the first group
// it appears in, so the small, specific groups come first and "active" (all of
// them) last.
struct Group { const char* name; uint8_t job; };
const Group GROUPS[] = {
  {"stations", J_STATION}, {"gnss", J_NAV},        {"weather", J_WEATHER},
  {"resource", J_IMAGING}, {"science", J_SCIENCE}, {"amateur", J_AMATEUR},
  {"military", J_MILITARY}, {"active", BY_NAME},
};
const int NGROUPS = sizeof(GROUPS) / sizeof(GROUPS[0]);

inline bool startsWith(const char* s, const char* p) { return strncmp(s, p, strlen(p)) == 0; }

// For satellites only in the big "active" list
inline uint8_t jobFromName(const char* n) {
  static const char* const internet[] = {"STARLINK", "ONEWEB", "KUIPER", "QIANFAN", "HULIANWANG", "GUOWANG", "SATNET"};
  static const char* const comms[] = {"IRIDIUM", "ORBCOMM", "GLOBALSTAR", "INTELSAT", "SES", "EUTELSAT", "ASTRA",
                                      "INMARSAT", "VIASAT", "TELESAT", "BLUEBIRD", "LYNK", "O3B", "TDRS", "DIRECTV", "ECHOSTAR"};
  static const char* const imaging[] = {"FLOCK", "SKYSAT", "PELICAN", "LEMUR", "SENTINEL", "LANDSAT", "WORLDVIEW", "ICEYE",
                                        "CAPELLA", "JILIN", "SUPERVIEW", "GAOFEN", "UMBRA", "SPOT", "PLEIADES"};
  static const char* const weather[] = {"NOAA", "METEOR", "METOP", "GOES", "FENGYUN", "HIMAWARI", "METEOSAT"};
  static const char* const station[] = {"ISS", "CSS", "TIANHE", "TIANGONG"};
  for (auto p : internet) if (startsWith(n, p)) return J_INTERNET;
  for (auto p : comms) if (startsWith(n, p)) return J_COMMS;
  for (auto p : imaging) if (startsWith(n, p)) return J_IMAGING;
  for (auto p : weather) if (startsWith(n, p)) return J_WEATHER;
  for (auto p : station) if (startsWith(n, p)) return J_STATION;
  return J_OTHER;
}

// One satellite's orbit, as small as we can keep it (~96 bytes; 20,000 of them
// fit easily in the ESP32's 8 MB PSRAM)
struct Sat {
  char name[25];
  uint8_t job;
  uint32_t num;                         // NORAD catalogue number
  double epochJd, no, ecco, inclo, nodeo, argpo, mo, bstar;   // radians, rad/min
};

const double DEG = 3.14159265358979323846 / 180.0;
const double XPDOTP = 1440.0 / (2.0 * 3.14159265358979323846);   // rev/day -> rad/min

// "2026-12-15T09:16:25.641696" -> Julian date. Valid 1901-2099.
inline double isoToJd(const char* s) {
  int Y, M, D, h, m; double sec;
  if (sscanf(s, "%d-%d-%dT%d:%d:%lf", &Y, &M, &D, &h, &m, &sec) != 6) return 0;
  double jd = 367.0 * Y - floor(7.0 * (Y + floor((M + 9) / 12.0)) / 4.0) + floor(275.0 * M / 9.0) + D + 1721013.5;
  return jd + (h + m / 60.0 + sec / 3600.0) / 24.0;
}

// The store: an array plus a little hash table so each satellite is only kept once
class Store {
public:
  Sat* sat = nullptr;
  int n = 0, cap = 0;
  int bad = 0;                      // rows we couldn't read
  int dropped = 0;                  // satellites that didn't fit (store full)

  bool begin(int capacity, void* (*alloc)(size_t)) {
    cap = capacity;
    sat = (Sat*)alloc(sizeof(Sat) * (size_t)cap);
    hsize = 1; while (hsize < cap * 2) hsize <<= 1;
    hkey = (uint32_t*)alloc(sizeof(uint32_t) * hsize);
    hval = (int32_t*)alloc(sizeof(int32_t) * hsize);
    if (!sat || !hkey || !hval) return false;
    clear();
    return true;
  }
  void clear() { n = 0; bad = 0; dropped = 0; for (int i = 0; i < hsize; i++) hval[i] = -1; }
  int find(uint32_t num) const {
    for (uint32_t h = hash(num);; h = (h + 1) & (hsize - 1)) {
      if (hval[h] < 0) return -1;
      if (hkey[h] == num) return hval[h];
    }
  }
  // returns false only when full
  bool add(const Sat& s) {
    if (find(s.num) >= 0) return true;     // already have it (from a more specific group)
    if (n >= cap) { dropped++; return false; }
    uint32_t h = hash(s.num);
    while (hval[h] >= 0) h = (h + 1) & (hsize - 1);
    hkey[h] = s.num; hval[h] = n;
    sat[n++] = s;
    return true;
  }
private:
  uint32_t* hkey = nullptr; int32_t* hval = nullptr; int hsize = 0;
  uint32_t hash(uint32_t x) const { x *= 2654435761u; return x & (hsize - 1); }
};

// Reads CelesTrak CSV one line at a time. Finds the columns by their header
// names, so it doesn't break if CelesTrak changes the column order.
class CsvReader {
public:
  enum { NAME, EPOCH, MM, ECC, INC, RAAN, ARGP, MA, NUM, BSTAR, NCOL };
  bool haveHeader = false;
  bool missingColumn = false;

  void start() { haveHeader = false; missingColumn = false; }

  // returns true if the line was a satellite and it was added
  bool line(char* s, uint8_t job, Store& store) {
    int len = strlen(s);
    while (len && (s[len - 1] == '\r' || s[len - 1] == '\n')) s[--len] = 0;
    if (len == 0) return false;
    char* f[24]; int nf = split(s, f, 24);
    if (!haveHeader) {
      static const char* const want[NCOL] = {"OBJECT_NAME", "EPOCH", "MEAN_MOTION", "ECCENTRICITY", "INCLINATION",
                                             "RA_OF_ASC_NODE", "ARG_OF_PERICENTER", "MEAN_ANOMALY", "NORAD_CAT_ID", "BSTAR"};
      for (int c = 0; c < NCOL; c++) {
        col[c] = -1;
        for (int i = 0; i < nf; i++) if (strcmp(f[i], want[c]) == 0) col[c] = i;
        if (col[c] < 0) missingColumn = true;
      }
      haveHeader = true;
      return false;
    }
    if (missingColumn) return false;
    for (int c = 0; c < NCOL; c++) if (col[c] >= nf) { store.bad++; return false; }
    Sat x;
    memset(&x, 0, sizeof(x));
    strncpy(x.name, f[col[NAME]], sizeof(x.name) - 1);
    x.num = strtoul(f[col[NUM]], nullptr, 10);
    x.epochJd = isoToJd(f[col[EPOCH]]);
    x.no = atof(f[col[MM]]) / XPDOTP;
    x.ecco = atof(f[col[ECC]]);
    x.inclo = atof(f[col[INC]]) * DEG;
    x.nodeo = atof(f[col[RAAN]]) * DEG;
    x.argpo = atof(f[col[ARGP]]) * DEG;
    x.mo = atof(f[col[MA]]) * DEG;
    x.bstar = atof(f[col[BSTAR]]);
    if (x.num == 0 || x.epochJd < 2400000 || x.no <= 0 || x.ecco < 0 || x.ecco >= 1) { store.bad++; return false; }
    x.job = job == BY_NAME ? jobFromName(x.name) : job;
    return store.add(x);
  }
private:
  int col[NCOL];
  // splits on commas, handles "quoted, fields"
  static int split(char* s, char** f, int maxf) {
    int n = 0;
    while (*s && n < maxf) {
      if (*s == '"') {
        f[n++] = ++s;
        while (*s && *s != '"') s++;
        if (*s) *s++ = 0;
        if (*s == ',') s++;
      } else {
        f[n++] = s;
        while (*s && *s != ',') s++;
        if (*s) *s++ = 0;
      }
    }
    return n;
  }
};

// What the screen shows
struct Highlight { char name[25]; uint8_t job; float el, az; };
struct Summary {
  bool valid = false;
  unsigned long at = 0;             // Unix time the sweep was for
  uint32_t ms = 0;                  // how long the sweep took
  int total = 0, sunlit = 0, considered = 0;
  int byJob[NJOBS] = {0};
  int nHi = 0;
  Highlight hi[5];
};

inline double jdFromUnix(unsigned long t) { return t / 86400.0 + 2440587.5; }

// One pass over every satellite: which ones are above the horizon right now?
// pause() is called every so often so the ESP32 can do other work.
inline void sweep(const Store& st, unsigned long t, double latDeg, double lonDeg, double altKm,
                  Summary& out, void (*pause)() = nullptr) {
  Summary s;
  s.at = t;
  double jd = jdFromUnix(t);
  double rsun[3]; sun(jd, rsun);
  double sn = sqrt(rsun[0] * rsun[0] + rsun[1] * rsun[1] + rsun[2] * rsun[2]);
  for (int k = 0; k < 3; k++) rsun[k] /= sn;
  // best satellite per job, for the "look up for" list
  int bestIdx[NJOBS]; float bestEl[NJOBS], bestAz[NJOBS];
  for (int j = 0; j < NJOBS; j++) { bestIdx[j] = -1; bestEl[j] = 0; bestAz[j] = 0; }

  elsetrec rec;
  for (int i = 0; i < st.n; i++) {
    const Sat& x = st.sat[i];
    if ((i & 31) == 31 && pause) pause();
    if (!sgp4init(wgs84, 'i', (int)x.num, x.epochJd - 2433281.5, x.bstar, x.ecco, x.argpo,
                  x.inclo, x.mo, x.no, x.nodeo, rec)) continue;
    double r[3], v[3];
    if (!sgp4(wgs84, rec, (jd - x.epochJd) * 1440.0, r, v) || rec.error) continue;
    s.considered++;
    double razel[3];
    rv2azel(r, latDeg * DEG, lonDeg * DEG, altKm, jd, razel);
    double el = razel[2] / DEG;
    if (el <= 0) continue;
    s.total++;
    s.byJob[x.job]++;
    // in sunlight? (Earth's shadow as a simple cylinder)
    double along = r[0] * rsun[0] + r[1] * rsun[1] + r[2] * rsun[2];
    double px = r[0] - along * rsun[0], py = r[1] - along * rsun[1], pz = r[2] - along * rsun[2];
    if (along > 0 || sqrt(px * px + py * py + pz * pz) > 6378.0) s.sunlit++;
    if (x.job != J_OTHER && el > bestEl[x.job]) { bestEl[x.job] = el; bestAz[x.job] = razel[1] / DEG; bestIdx[x.job] = i; }
  }
  // highlights: the highest satellite of each job, highest first
  for (int k = 0; k < 5; k++) {
    int pick = -1;
    for (int j = 0; j < NJOBS; j++)
      if (bestIdx[j] >= 0 && (pick < 0 || bestEl[j] > bestEl[pick])) pick = j;
    if (pick < 0) break;
    Highlight& h = s.hi[s.nHi++];
    strncpy(h.name, st.sat[bestIdx[pick]].name, sizeof(h.name));
    h.job = pick; h.el = bestEl[pick];
    h.az = bestAz[pick] < 0 ? bestAz[pick] + 360 : bestAz[pick];
    bestIdx[pick] = -1;
  }
  s.valid = true;
  out = s;
}

}  // namespace sats
