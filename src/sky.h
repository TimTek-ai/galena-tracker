// sky.h - where the Sun, Moon, planets and bright stars are in your sky.
//
// Uses Paul Schlyter's "How to compute planetary positions" method
// (stjarnhimlen.se/comp/ppcomp.html). Good to a few arcminutes, which is far
// finer than one pixel on the sky map. No screen or Wi-Fi code here, so it can
// be tested on a computer.
#pragma once
#include <math.h>

namespace sky {

const double PI_ = 3.14159265358979323846;
const double RAD = PI_ / 180.0;

inline double rev(double x) { x = fmod(x, 360.0); return x < 0 ? x + 360.0 : x; }
inline double sind(double x) { return sin(x * RAD); }
inline double cosd(double x) { return cos(x * RAD); }
inline double atan2d(double y, double x) { return atan2(y, x) / RAD; }

inline double julianFromUnix(unsigned long t) { return t / 86400.0 + 2440587.5; }
// Schlyter's day number: days since 2000 Jan 0.0 UT
inline double dayNumber(double jd) { return jd - 2451543.5; }
inline double obliquity(double d) { return 23.4393 - 3.563e-7 * d; }

// Solve Kepler's equation, returns eccentric anomaly E (degrees)
inline double kepler(double M, double e) {
  double E = M + (e / RAD) * sind(M) * (1.0 + e * cosd(M));
  for (int i = 0; i < 8; i++) {
    double dE = (E - (e / RAD) * sind(E) - M) / (1.0 - e * cosd(E));
    E -= dE;
    if (fabs(dE) < 1e-6) break;
  }
  return E;
}

// Ecliptic (x,y,z) -> RA/Dec (degrees)
inline void eclToRaDec(double x, double y, double z, double d, double& ra, double& dec) {
  double ecl = obliquity(d);
  double xe = x, ye = y * cosd(ecl) - z * sind(ecl), ze = y * sind(ecl) + z * cosd(ecl);
  ra = rev(atan2d(ye, xe));
  dec = atan2d(ze, sqrt(xe * xe + ye * ye));
}

// The Sun: also gives its ecliptic longitude and distance (AU), used by the planets
inline void sun(double d, double& ra, double& dec, double& lonSun, double& rSun) {
  double w = 282.9404 + 4.70935e-5 * d;
  double e = 0.016709 - 1.151e-9 * d;
  double M = rev(356.0470 + 0.9856002585 * d);
  double E = kepler(M, e);
  double xv = cosd(E) - e, yv = sqrt(1.0 - e * e) * sind(E);
  double v = atan2d(yv, xv);
  rSun = sqrt(xv * xv + yv * yv);
  lonSun = rev(v + w);
  eclToRaDec(rSun * cosd(lonSun), rSun * sind(lonSun), 0, d, ra, dec);
}

enum Planet { MERCURY, VENUS, MARS, JUPITER, SATURN, NPLANETS };
const char* const PLANET_NAMES[NPLANETS] = {"Mercury", "Venus", "Mars", "Jupiter", "Saturn"};

struct Elements { double N, i, w, a, e, M; };

inline Elements planetElements(int p, double d) {
  switch (p) {
    case MERCURY: return {48.3313 + 3.24587e-5 * d, 7.0047 + 5.00e-8 * d, 29.1241 + 1.01444e-5 * d,
                          0.387098, 0.205635 + 5.59e-10 * d, 168.6562 + 4.0923344368 * d};
    case VENUS:   return {76.6799 + 2.46590e-5 * d, 3.3946 + 2.75e-8 * d, 54.8910 + 1.38374e-5 * d,
                          0.723330, 0.006773 - 1.302e-9 * d, 48.0052 + 1.6021302244 * d};
    case MARS:    return {49.5574 + 2.11081e-5 * d, 1.8497 - 1.78e-8 * d, 286.5016 + 2.92961e-5 * d,
                          1.523688, 0.093405 + 2.516e-9 * d, 18.6021 + 0.5240207766 * d};
    case JUPITER: return {100.4542 + 2.76854e-5 * d, 1.3030 - 1.557e-7 * d, 273.8777 + 1.64505e-5 * d,
                          5.20256, 0.048498 + 4.469e-9 * d, 19.8950 + 0.0830853001 * d};
    default:      return {113.6634 + 2.38980e-5 * d, 2.4886 - 1.081e-7 * d, 339.3939 + 2.97661e-5 * d,
                          9.55475, 0.055546 - 9.499e-9 * d, 316.9670 + 0.0334442282 * d};
  }
}

// A planet's geocentric RA/Dec (degrees) and distance from Earth (AU)
inline void planet(int p, double d, double& ra, double& dec, double& dist) {
  Elements el = planetElements(p, d);
  double M = rev(el.M);
  double E = kepler(M, el.e);
  double xv = el.a * (cosd(E) - el.e), yv = el.a * sqrt(1.0 - el.e * el.e) * sind(E);
  double v = atan2d(yv, xv), r = sqrt(xv * xv + yv * yv);
  double xh = r * (cosd(el.N) * cosd(v + el.w) - sind(el.N) * sind(v + el.w) * cosd(el.i));
  double yh = r * (sind(el.N) * cosd(v + el.w) + cosd(el.N) * sind(v + el.w) * cosd(el.i));
  double zh = r * (sind(v + el.w) * sind(el.i));

  if (p == JUPITER || p == SATURN) {   // Jupiter and Saturn tug on each other
    double Mj = rev(19.8950 + 0.0830853001 * d), Ms = rev(316.9670 + 0.0334442282 * d);
    double lon = atan2d(yh, xh), lat = atan2d(zh, sqrt(xh * xh + yh * yh));
    if (p == JUPITER) {
      lon += -0.332 * sind(2 * Mj - 5 * Ms - 67.6) - 0.056 * sind(2 * Mj - 2 * Ms + 21)
             + 0.042 * sind(3 * Mj - 5 * Ms + 21) - 0.036 * sind(Mj - 2 * Ms)
             + 0.022 * cosd(Mj - Ms) + 0.023 * sind(2 * Mj - 3 * Ms + 52)
             - 0.016 * sind(Mj - 5 * Ms - 69);
    } else {
      lon += 0.812 * sind(2 * Mj - 5 * Ms - 67.6) - 0.229 * cosd(2 * Mj - 4 * Ms - 2)
             + 0.119 * sind(Mj - 2 * Ms - 3) + 0.046 * sind(2 * Mj - 6 * Ms - 69)
             + 0.014 * sind(Mj - 3 * Ms + 32);
      lat += -0.020 * cosd(2 * Mj - 4 * Ms - 2) + 0.018 * sind(2 * Mj - 6 * Ms - 49);
    }
    xh = r * cosd(lon) * cosd(lat); yh = r * sind(lon) * cosd(lat); zh = r * sind(lat);
  }

  double sra, sdec, lonSun, rSun;
  sun(d, sra, sdec, lonSun, rSun);
  double xg = xh + rSun * cosd(lonSun), yg = yh + rSun * sind(lonSun), zg = zh;
  dist = sqrt(xg * xg + yg * yg + zg * zg);
  eclToRaDec(xg, yg, zg, d, ra, dec);
}

// The Moon: geocentric RA/Dec (degrees), distance (Earth radii),
// how much of it is lit (0..1) and whether it's growing (waxing).
inline void moon(double d, double& ra, double& dec, double& distER, double& lit, bool& waxing) {
  double N = 125.1228 - 0.0529538083 * d, i = 5.1454, w = 318.0634 + 0.1643573223 * d;
  double a = 60.2666, e = 0.054900, M = rev(115.3654 + 13.0649929509 * d);
  double E = kepler(M, e);
  double xv = a * (cosd(E) - e), yv = a * sqrt(1.0 - e * e) * sind(E);
  double v = atan2d(yv, xv), r = sqrt(xv * xv + yv * yv);
  double xh = r * (cosd(N) * cosd(v + w) - sind(N) * sind(v + w) * cosd(i));
  double yh = r * (sind(N) * cosd(v + w) + cosd(N) * sind(v + w) * cosd(i));
  double zh = r * (sind(v + w) * sind(i));
  double lon = atan2d(yh, xh), lat = atan2d(zh, sqrt(xh * xh + yh * yh));

  // the Sun pulls the Moon around: the biggest corrections
  double Ms = rev(356.0470 + 0.9856002585 * d), ws = 282.9404 + 4.70935e-5 * d;
  double Ls = rev(Ms + ws), Lm = rev(N + w + M);
  double D = rev(Lm - Ls), F = rev(Lm - N), Mm = M;
  lon += -1.274 * sind(Mm - 2 * D) + 0.658 * sind(2 * D) - 0.186 * sind(Ms)
         - 0.059 * sind(2 * Mm - 2 * D) - 0.057 * sind(Mm - 2 * D + Ms)
         + 0.053 * sind(Mm + 2 * D) + 0.046 * sind(2 * D - Ms) + 0.041 * sind(Mm - Ms)
         - 0.035 * sind(D) - 0.031 * sind(Mm + Ms) - 0.015 * sind(2 * F - 2 * D)
         + 0.011 * sind(Mm - 4 * D);
  lat += -0.173 * sind(F - 2 * D) - 0.055 * sind(Mm - F - 2 * D) - 0.046 * sind(Mm + F - 2 * D)
         + 0.033 * sind(F + 2 * D) + 0.017 * sind(2 * Mm + F);
  r += -0.58 * cosd(Mm - 2 * D) - 0.46 * cosd(2 * D);
  distER = r;

  eclToRaDec(r * cosd(lon) * cosd(lat), r * sind(lon) * cosd(lat), r * sind(lat), d, ra, dec);

  // phase from the angle between the Sun and Moon
  double sra, sdec, lonSun, rSun;
  sun(d, sra, sdec, lonSun, rSun);
  double elong = acos(cosd(lon - lonSun) * cosd(lat)) / RAD;   // 0 = new, 180 = full
  lit = (1.0 - cosd(elong)) / 2.0;
  waxing = rev(lon - lonSun) < 180.0;
}

// RA/Dec -> height above the horizon and compass direction (degrees) for a
// place on Earth. lat/lon in degrees (east positive).
inline void altAz(double ra, double dec, double jd, double lat, double lon, double& alt, double& az) {
  double gmst = rev(280.46061837 + 360.98564736629 * (jd - 2451545.0));
  double ha = rev(gmst + lon - ra);
  double x = cosd(ha) * cosd(dec), y = sind(ha) * cosd(dec), z = sind(dec);
  double xhor = x * sind(lat) - z * cosd(lat);
  double zhor = x * cosd(lat) + z * sind(lat);
  az = rev(atan2d(y, xhor) + 180.0);
  alt = atan2d(zhor, sqrt(xhor * xhor + y * y));
}

// The Moon is close enough that where you stand shifts it by up to ~1 degree
inline double moonTopoAlt(double alt, double distER) {
  return alt - asin(1.0 / distER) / RAD * cosd(alt);
}

// How high the Sun is (degrees) - below -6 the sky is dark enough to see stars
inline double sunAltitude(unsigned long t, double lat, double lon) {
  double jd = julianFromUnix(t), d = dayNumber(jd), ra, dec, ls, rs, alt, az;
  sun(d, ra, dec, ls, rs);
  altAz(ra, dec, jd, lat, lon, alt, az);
  return alt;
}

}  // namespace sky
