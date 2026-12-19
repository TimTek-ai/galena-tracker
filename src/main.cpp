// Galena firmware - step 3: Wi-Fi setup + ISS tracker
//
// What it does:
//  1. First boot: makes a Wi-Fi hotspot called "Galena-Setup". Connect to it
//     with your phone, pick your home Wi-Fi, type the password and your
//     latitude/longitude. It remembers these.
//  2. Gets the time from the internet and downloads the ISS orbit data
//     (CelesTrak) once a day, just after midnight UK time. Wi-Fi is switched
//     off the rest of the time. If a download fails it retries every 30 min.
//  3. Shows a countdown to the next ISS pass, then live tracking during it.
//
//  4. Once a night it also downloads every active satellite (~15,000) and, on the
//     ESP32's second core, keeps working out which are above you and what they do.
//
// Short press BOOT: next screen (next pass -> upcoming passes -> world map ->
// satellites above you -> planets and stars).
// Hold BOOT 5 seconds: forget Wi-Fi and run setup again.
// Knob: turn to change screen, press to mute / unmute the chimes.
// Buzzer: chimes 5 minutes before a pass you can see, and again when it appears.

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>
#include <SPI.h>
#include <GxEPD2_BW.h>
#include <Fonts/FreeSans9pt7b.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include <Fonts/FreeSansBold12pt7b.h>
#include <Fonts/FreeSansBold24pt7b.h>
#include <math.h>
#include "orbit.h"
#include "worldmap.h"
#include "sky.h"
#include "sky_stars.h"
#include "satsweep.h"

// ---------------- settings ----------------
const char* SETUP_AP_NAME = "Galena-Setup";
const char* TZ_UK = "GMT0BST,M3.5.0/1,M10.5.0";          // UK time incl. summer time
const char* TLE_URL = "https://celestrak.org/NORAD/elements/gp.php?CATNR=25544&FORMAT=TLE";
const char* GP_URL = "https://celestrak.org/NORAD/elements/gp.php?FORMAT=csv&GROUP=";
const int MAX_SATS = 30000;               // ~15,500 active in late 2026; 96 bytes each in PSRAM
const unsigned long CELESTRAK_MIN_GAP = 2UL * 3600UL + 300UL;   // CelesTrak: once per 2-hour update
const double MIN_PASS_ELEVATION = 10.0;   // ignore passes lower than this (degrees)
const double DEFAULT_LAT = 51.652, DEFAULT_LON = -0.081, DEFAULT_ALT_M = 30;

// Screen wiring (same as the screen test)
const int PIN_CS = 10, PIN_DC = 9, PIN_RST = 8, PIN_BUSY = 7;
const int PIN_SCK = 12, PIN_MOSI = 11;
const int PIN_BOOT_BUTTON = 0;
const int PIN_ENC_CLK = 4, PIN_ENC_DT = 5, PIN_ENC_SW = 6;   // KY-040 knob
const int PIN_BUZZER = 15;                                    // passive buzzer module (I/O pin)

// Knob settings - change these if it feels wrong:
const int ENC_STEPS_PER_CLICK = 1;   // one click jumps 2 screens? set 2
const bool ENC_REVERSE = false;      // turning clockwise goes backwards? set true
// No chimes at night (24-hour clock): from QUIET_FROM:00 until QUIET_TO:00
const int QUIET_FROM = 23, QUIET_TO = 6;

GxEPD2_BW<GxEPD2_420_GDEY042T81, GxEPD2_420_GDEY042T81::HEIGHT>
    display(GxEPD2_420_GDEY042T81(PIN_CS, PIN_DC, PIN_RST, PIN_BUSY));

// ---------------- state ----------------
Preferences prefs;
Sgp4 sat;
double homeLat = DEFAULT_LAT, homeLon = DEFAULT_LON;
char tleName[32] = "ISS (ZARYA)";
char tle1[130] = "";
char tle2[130] = "";
bool haveTle = false;
unsigned long tleDownloadedAt = 0;      // Unix time of last good download
unsigned long nextUpdateAt = 0;         // Unix time of next planned download
Pass pass;                              // current or next pass
Pass vpass;                             // next pass you can actually see
unsigned long lastDraw = 0;
uint32_t lastScreenPress = 0;      // millis() of the last screen change
bool muted = false;                // chimes off (knob press toggles, saved)
bool fastSwitch = false;           // knob turn: quick partial refresh instead of a full flash
int partialCount = 0;
enum Mode { MODE_NONE, MODE_COUNTDOWN, MODE_LIVE, MODE_PASSES, MODE_MAP, MODE_SATS, MODE_SKY } lastMode = MODE_NONE;
// Screens you can switch between with a short press of BOOT
enum Screen { SCR_NEXT = 0, SCR_PASSES, SCR_MAP, SCR_SATS, SCR_SKY, SCR_COUNT };
Screen screen = SCR_NEXT;
// all-satellites data (screen 4)
sats::Store satStore;
sats::CsvReader satCsv;
sats::Summary satSummary;                // written by the background task
portMUX_TYPE satMux = portMUX_INITIALIZER_UNLOCKED;
SemaphoreHandle_t satLock = nullptr;     // held while downloading or sweeping
volatile bool satReady = false;
unsigned long satDownloadedAt = 0;       // Unix time of last good download (saved)
unsigned long nextSatTry = 0;            // Unix time of next planned download
char satStatus[64] = "Satellite list not downloaded yet";
int lastTleHttp = 0;                     // last HTTP code from CelesTrak for the ISS
Pass upcoming[5];
int nUpcoming = 0;
unsigned long upcomingAt = 0;      // when the list was last worked out

// ---------------- small helpers ----------------
unsigned long nowUnix() { return (unsigned long)time(nullptr); }
bool timeIsSet() { return time(nullptr) > 1700000000; }   // after Nov 2023

String localHHMM(unsigned long t) {
  time_t tt = (time_t)t;
  struct tm lt;
  localtime_r(&tt, &lt);
  char buf[8];
  snprintf(buf, sizeof(buf), "%02d:%02d", lt.tm_hour, lt.tm_min);
  return String(buf);
}

String countdownText(long secs) {
  if (secs < 0) secs = 0;
  long h = secs / 3600, m = (secs % 3600) / 60, s = secs % 60;
  char buf[16];
  if (h > 0) snprintf(buf, sizeof(buf), "%ldh %02ldm", h, m);
  else snprintf(buf, sizeof(buf), "%02ld:%02ld", m, s);
  return String(buf);
}

// Next local midnight plus a random 0-10 minutes (so lots of trackers don't
// all ask CelesTrak at exactly the same second).
unsigned long nextMidnightUpdate(unsigned long from) {
  time_t tt = (time_t)from;
  struct tm lt;
  localtime_r(&tt, &lt);
  lt.tm_hour = 0; lt.tm_min = 0; lt.tm_sec = 0;
  lt.tm_mday += 1;
  lt.tm_isdst = -1;
  return (unsigned long)mktime(&lt) + (unsigned long)random(0, 600);
}

void centerText(const char* s, int y) {
  int16_t x1, y1; uint16_t w, h;
  display.getTextBounds(s, 0, y, &x1, &y1, &w, &h);
  display.setCursor((400 - (int)w) / 2 - x1, y);
  display.print(s);
}

// ---------------- saved settings ----------------
void loadSaved() {
  prefs.begin("galena", true);
  homeLat = prefs.getDouble("lat", DEFAULT_LAT);
  homeLon = prefs.getDouble("lon", DEFAULT_LON);
  String n = prefs.getString("name", "ISS (ZARYA)");
  String a = prefs.getString("l1", "");
  String b = prefs.getString("l2", "");
  tleDownloadedAt = prefs.getULong("tleAt", 0);
  satDownloadedAt = prefs.getULong("satAt", 0);
  muted = prefs.getBool("mute", false);
  prefs.end();
  strlcpy(tleName, n.c_str(), sizeof(tleName));
  strlcpy(tle1, a.c_str(), sizeof(tle1));
  strlcpy(tle2, b.c_str(), sizeof(tle2));
  haveTle = strlen(tle1) >= 69 && strlen(tle2) >= 69;
}

void saveLocation(double lat, double lon) {
  prefs.begin("galena", false);
  prefs.putDouble("lat", lat);
  prefs.putDouble("lon", lon);
  prefs.end();
}

void saveTle() {
  prefs.begin("galena", false);
  prefs.putString("name", tleName);
  prefs.putString("l1", tle1);
  prefs.putString("l2", tle2);
  prefs.putULong("tleAt", tleDownloadedAt);
  prefs.end();
}

// ---------------- screens ----------------
void drawSetupScreen() {
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);
    display.setFont(&FreeSansBold12pt7b);
    display.setCursor(20, 40);  display.print("Set up Wi-Fi");
    display.drawLine(20, 52, 380, 52, GxEPD_BLACK);
    display.setFont(&FreeSans9pt7b);
    display.setCursor(20, 90);  display.print("1. On your phone, join the Wi-Fi:");
    display.setFont(&FreeSansBold12pt7b);
    display.setCursor(40, 122); display.print(SETUP_AP_NAME);
    display.setFont(&FreeSans9pt7b);
    display.setCursor(20, 162); display.print("2. A setup page opens (or go to");
    display.setCursor(40, 184); display.print("192.168.4.1 in your browser)");
    display.setCursor(20, 220); display.print("3. Pick your Wi-Fi, type the password");
    display.setCursor(40, 242); display.print("and your location, then Save");
    display.setCursor(20, 284); display.print("GALENA");
  } while (display.nextPage());
}

void drawMessage(const char* title, const char* line) {
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);
    display.setFont(&FreeSansBold12pt7b);
    centerText(title, 140);
    display.setFont(&FreeSans9pt7b);
    centerText(line, 175);
    display.setCursor(20, 284); display.print("GALENA");
  } while (display.nextPage());
}

void drawStatusLine(unsigned long now) {
  display.setFont(&FreeSans9pt7b);
  display.drawLine(16, 262, 384, 262, GxEPD_BLACK);
  char buf[64];
  snprintf(buf, sizeof(buf), "%.2f%c %.2f%c", fabs(homeLat), homeLat >= 0 ? 'N' : 'S',
           fabs(homeLon), homeLon >= 0 ? 'E' : 'W');
  display.setCursor(16, 286); display.print(buf);
  long ageH = haveTle && tleDownloadedAt ? (long)(now - tleDownloadedAt) / 3600 : -1;
  if (ageH > 72) snprintf(buf, sizeof(buf), "data %ldd old", ageH / 24);
  else if (ageH >= 0) snprintf(buf, sizeof(buf), "data %ldh old", ageH);
  else snprintf(buf, sizeof(buf), "no data yet");
  int16_t x1, y1; uint16_t w, h;
  display.getTextBounds(buf, 0, 286, &x1, &y1, &w, &h);
  display.setCursor(384 - (int)w - x1, 286); display.print(buf);
  if (muted) {                      // small speaker with a cross = chimes are off
    display.fillRect(142, 277, 4, 8, GxEPD_BLACK);
    display.fillTriangle(145, 281, 152, 274, 152, 288, GxEPD_BLACK);
    display.drawLine(155, 277, 162, 285, GxEPD_BLACK);
    display.drawLine(155, 285, 162, 277, GxEPD_BLACK);
  }
  // which screen you're on: small dots in the middle, current one filled
  for (int i = 0; i < SCR_COUNT; i++) {
    int x = 200 - (SCR_COUNT - 1) * 6 + i * 12;
    if (i == (int)screen) display.fillCircle(x, 281, 4, GxEPD_BLACK);
    else display.drawCircle(x, 281, 4, GxEPD_BLACK);
  }
}

void drawCountdown(unsigned long now) {
  // Count down to the next pass you can SEE. If there isn't one in the next
  // ~10 days, fall back to the next pass of any kind.
  bool vis = vpass.valid;
  const Pass& p = vis ? vpass : pass;
  long secs = (long)(vis ? p.visFrom : p.start) - (long)now;
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);
    display.setFont(&FreeSansBold9pt7b);
    display.setCursor(16, 26);
    display.print(vis ? "NEXT VISIBLE PASS  -  " : "NEXT PASS  -  "); display.print(tleName);
    display.drawLine(16, 36, 384, 36, GxEPD_BLACK);

    display.setFont(&FreeSans9pt7b);
    centerText(vis ? "YOU CAN SEE IT IN" : "OVERHEAD IN (TOO LIGHT TO SEE)", 66);
    display.setFont(&FreeSansBold24pt7b);
    String c = countdownText(secs);
    centerText(c.c_str(), 118);
    display.drawLine(16, 140, 384, 140, GxEPD_BLACK);

    display.setFont(&FreeSans9pt7b);
    char buf[64];
    if (vis) {
      snprintf(buf, sizeof(buf), "Look    %s   %s%s", localHHMM(p.visFrom).c_str(), compass16(p.azVisFrom),
               p.appearsFromShadow ? "   (out of shadow)" : "");
      display.setCursor(24, 172); display.print(buf);
      snprintf(buf, sizeof(buf), "Highest %s   %.0f deg up", localHHMM(p.visPeak).c_str(), p.visMaxEl);
      display.setCursor(24, 202); display.print(buf);
      snprintf(buf, sizeof(buf), "Gone    %s   %s%s", localHHMM(p.visTo).c_str(), compass16(p.azVisTo),
               p.fadesIntoShadow ? "   (into shadow)" : "");
      display.setCursor(24, 232); display.print(buf);
    } else {
      snprintf(buf, sizeof(buf), "Rises   %s   %s", localHHMM(p.start).c_str(), compass16(p.azStart));
      display.setCursor(24, 172); display.print(buf);
      snprintf(buf, sizeof(buf), "Highest %s   %.0f deg up", localHHMM(p.peak).c_str(), p.maxEl);
      display.setCursor(24, 202); display.print(buf);
      snprintf(buf, sizeof(buf), "Sets    %s   %s", localHHMM(p.end).c_str(), compass16(p.azEnd));
      display.setCursor(24, 232); display.print(buf);
    }
    drawStatusLine(now);
  } while (display.nextPage());
}

// sky map: centre (cx,cy), radius r; elevation 90 = centre, 0 = edge
void skyXY(double az, double el, int cx, int cy, int r, int& x, int& y) {
  double rr = r * (90.0 - el) / 90.0;
  x = cx + (int)(rr * sin(az * DEG_TO_RAD));
  y = cy - (int)(rr * cos(az * DEG_TO_RAD));
}

void drawLive(unsigned long now) {
  // current position
  sat.findsat(now);
  double az = sat.satAz, el = sat.satEl, altKm = sat.satAlt;
  int visNow = sat.satVis;   // -2 below horizon, -1 sky too bright, <500 in shadow, else lit
  // pass path points (computed before drawing; findsat changes sat's state)
  const int N = 24;
  int px[N], py[N];
  const int cx = 290, cy = 150, r = 96;
  for (int i = 0; i < N; i++) {
    unsigned long t = pass.start + (pass.end - pass.start) * (unsigned long)i / (N - 1);
    sat.findsat(t);
    skyXY(sat.satAz, sat.satEl < 0 ? 0 : sat.satEl, cx, cy, r, px[i], py[i]);
  }
  int sx, sy;
  skyXY(az, el < 0 ? 0 : el, cx, cy, r, sx, sy);

  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);
    display.setFont(&FreeSansBold9pt7b);
    display.setCursor(16, 26); display.print(tleName);
    display.fillRect(318, 10, 66, 22, GxEPD_BLACK);
    display.setTextColor(GxEPD_WHITE);
    display.setCursor(330, 26); display.print("LIVE");
    display.setTextColor(GxEPD_BLACK);
    display.drawLine(16, 36, 384, 36, GxEPD_BLACK);

    char buf[40];
    display.setFont(&FreeSans9pt7b);
    display.setCursor(16, 62); display.print("DIRECTION");
    display.setFont(&FreeSansBold24pt7b);
    snprintf(buf, sizeof(buf), "%.0f", az);
    display.setCursor(16, 104); display.print(buf);
    display.setFont(&FreeSansBold12pt7b);
    display.setCursor(16, 132); display.print(compass16(az));

    display.setFont(&FreeSans9pt7b);
    display.setCursor(16, 164); display.print("HEIGHT IN SKY");
    display.setFont(&FreeSansBold24pt7b);
    snprintf(buf, sizeof(buf), "%.0f", el);
    display.setCursor(16, 206); display.print(buf);
    display.setFont(&FreeSans9pt7b);
    snprintf(buf, sizeof(buf), "deg  -  %.0f km up", altKm);
    display.setCursor(16, 234); display.print(buf);

    // sky map
    display.drawCircle(cx, cy, r, GxEPD_BLACK);
    display.drawCircle(cx, cy, r * 2 / 3, GxEPD_BLACK);
    display.drawCircle(cx, cy, r / 3, GxEPD_BLACK);
    display.drawLine(cx - r, cy, cx + r, cy, GxEPD_BLACK);
    display.drawLine(cx, cy - r, cx, cy + r, GxEPD_BLACK);
    display.setCursor(cx - 5, cy - r - 4); display.print("N");
    for (int i = 0; i < N - 1; i += 2) display.drawLine(px[i], py[i], px[i + 1], py[i + 1], GxEPD_BLACK);
    display.fillCircle(sx, sy, 7, GxEPD_BLACK);
    display.drawCircle(sx, sy, 11, GxEPD_BLACK);

    long left = (long)pass.end - (long)now;
    display.drawLine(16, 262, 384, 262, GxEPD_BLACK);
    display.setCursor(16, 286);
    display.print("Pass ends in "); display.print(countdownText(left));
    // can you see it right now? (and why not)
    const char* why;
    if (el < VIS_MIN_EL) why = "low - near horizon";
    else if (visNow == -1) why = "sky too bright";
    else if (visNow < 500) why = "in Earth's shadow";
    else why = "LOOK UP - visible";
    int16_t x1, y1; uint16_t w, h;
    display.getTextBounds(why, 0, 286, &x1, &y1, &w, &h);
    display.setCursor(384 - (int)w - x1, 286); display.print(why);
  } while (display.nextPage());
}


// ---- screen 2: the next 5 passes ----
void updateUpcoming(unsigned long now) {
  nUpcoming = 0;
  unsigned long t = now;
  for (int i = 0; i < 5; i++) {
    Pass p = findPass(sat, t, MIN_PASS_ELEVATION);
    if (!p.valid) break;
    upcoming[nUpcoming++] = p;
    t = p.end + 60;
  }
  upcomingAt = now;
}

void drawPasses(unsigned long now) {
  if (now - upcomingAt > 600 || nUpcoming == 0) updateUpcoming(now);
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);
    display.setFont(&FreeSansBold9pt7b);
    display.setCursor(16, 26); display.print("UPCOMING PASSES");
    display.setFont(&FreeSans9pt7b);
    display.fillRect(228, 14, 18, 14, GxEPD_BLACK);               // legend
    display.setCursor(252, 26); display.print("= you can see it");
    display.drawLine(16, 36, 384, 36, GxEPD_BLACK);
    display.setCursor(16, 60);  display.print("Day");
    display.setCursor(100, 60); display.print("Rises");
    display.setCursor(180, 60); display.print("Highest");
    display.setCursor(276, 60); display.print("Direction");
    display.drawLine(16, 68, 384, 68, GxEPD_BLACK);
    for (int i = 0; i < nUpcoming; i++) {
      const Pass& p = upcoming[i];
      int y = 96 + i * 34;
      time_t tt = (time_t)p.start; struct tm lt; localtime_r(&tt, &lt);
      char day[8]; strftime(day, sizeof(day), "%a %d", &lt);
      char buf[24];
      if (p.visible()) {                                            // white on black
        display.fillRect(12, y - 20, 376, 29, GxEPD_BLACK);
        display.setTextColor(GxEPD_WHITE);
      }
      display.setFont(i == 0 ? &FreeSansBold9pt7b : &FreeSans9pt7b);
      display.setCursor(16, y);  display.print(day);
      display.setCursor(100, y); display.print(localHHMM(p.start));
      snprintf(buf, sizeof(buf), "%.0f deg", p.maxEl);
      display.setCursor(180, y); display.print(buf);
      snprintf(buf, sizeof(buf), "%s > %s", compass16(p.azStart), compass16(p.azEnd));
      display.setCursor(276, y); display.print(buf);
      display.setTextColor(GxEPD_BLACK);
    }
    if (nUpcoming == 0) { display.setCursor(16, 110); display.print("No passes found yet"); }
    drawStatusLine(now);
  } while (display.nextPage());
}

// ---- screen 3: where the ISS is over the Earth right now ----
void mapXY(double lat, double lon, int& x, int& y) {
  const int top = 40;
  x = (int)((lon + 180.0) / 360.0 * WORLDMAP_W);
  y = top + (int)((WORLDMAP_LAT_TOP - lat) / (WORLDMAP_LAT_TOP - WORLDMAP_LAT_BOTTOM) * WORLDMAP_H);
}

void drawMap(unsigned long now) {
  // ground track: 45 min back (solid) and 90 min ahead (dotted), every 2 minutes
  const int N = 68;
  int tx[N], ty[N]; bool ok[N];
  for (int i = 0; i < N; i++) {
    unsigned long t = now - 45UL * 60UL + (unsigned long)i * 120UL;
    sat.findsat(t);
    ok[i] = sat.satLat <= WORLDMAP_LAT_TOP && sat.satLat >= WORLDMAP_LAT_BOTTOM;
    mapXY(sat.satLat, sat.satLon, tx[i], ty[i]);
  }
  sat.findsat(now);
  double lat = sat.satLat, lon = sat.satLon, altKm = sat.satAlt;
  double kmh = sqrt(398600.0 / (6371.0 + altKm)) * 3600.0;   // circular-orbit speed
  int ix, iy; mapXY(lat, lon, ix, iy);
  int hx, hy; mapXY(homeLat, homeLon, hx, hy);

  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);
    display.setFont(&FreeSansBold9pt7b);
    display.setCursor(16, 26); display.print(tleName); display.print("  -  WORLD VIEW");
    display.drawBitmap(0, 40, worldmap, WORLDMAP_W, WORLDMAP_H, GxEPD_BLACK);
    display.drawRect(0, 40, WORLDMAP_W, WORLDMAP_H, GxEPD_BLACK);
    for (int i = 0; i < N - 1; i++) {
      if (!ok[i] || !ok[i + 1] || abs(tx[i + 1] - tx[i]) > 100) continue;   // skip the wrap-around
      bool past = i < 22;
      if (past || (i % 2 == 0)) {
        display.drawLine(tx[i], ty[i], tx[i + 1], ty[i + 1], GxEPD_BLACK);
        if (past) display.drawLine(tx[i], ty[i] + 1, tx[i + 1], ty[i + 1] + 1, GxEPD_BLACK);
      }
    }
    display.fillRect(hx - 5, hy - 5, 11, 11, GxEPD_WHITE);            // home: a bold box
    display.drawRect(hx - 5, hy - 5, 11, 11, GxEPD_BLACK);
    display.drawRect(hx - 4, hy - 4, 9, 9, GxEPD_BLACK);
    display.fillRect(hx - 1, hy - 1, 3, 3, GxEPD_BLACK);
    display.fillCircle(ix, iy, 6, GxEPD_WHITE);
    display.drawCircle(ix, iy, 6, GxEPD_BLACK);
    display.fillCircle(ix, iy, 3, GxEPD_BLACK);
    display.drawCircle(ix, iy, 10, GxEPD_BLACK);

    char buf[48];
    display.setFont(&FreeSansBold12pt7b);
    snprintf(buf, sizeof(buf), "%.1f%c  %.1f%c", fabs(lat), lat >= 0 ? 'N' : 'S', fabs(lon), lon >= 0 ? 'E' : 'W');
    display.setCursor(16, 220); display.print(buf);
    display.setFont(&FreeSans9pt7b);
    snprintf(buf, sizeof(buf), "%.0f km up  -  %.0f km/h", altKm, kmh);
    display.setCursor(16, 246); display.print(buf);
    display.setCursor(250, 220); display.print("solid = last 45 min");
    display.setCursor(250, 246); display.print("dots = next 90 min");
    drawStatusLine(now);
  } while (display.nextPage());
}


// ---- screen 5: planets, Moon and bright stars ----
// Same layout as the live ISS sky map: N at the top, E on the right.
const int SKY_CX = 110, SKY_CY = 151, SKY_R = 104;

void skyMapXY(double az, double alt, int& x, int& y) {
  double rr = SKY_R * (90.0 - alt) / 90.0;
  x = SKY_CX + (int)lround(rr * sin(az * DEG_TO_RAD));
  y = SKY_CY - (int)lround(rr * cos(az * DEG_TO_RAD));
}

// Moon drawn with its phase: white = lit, black = dark side. The lit side faces the Sun.
void drawMoonPhase(int cx, int cy, int r, double lit, double sunDirX, double sunDirY) {
  double n = sqrt(sunDirX * sunDirX + sunDirY * sunDirY);
  if (n < 1e-6) { sunDirX = 1; sunDirY = 0; n = 1; }
  sunDirX /= n; sunDirY /= n;
  for (int dy = -r; dy <= r; dy++)
    for (int dx = -r; dx <= r; dx++) {
      if (dx * dx + dy * dy > r * r) continue;
      double along = dx * sunDirX + dy * sunDirY;      // towards the Sun
      double across = -dx * sunDirY + dy * sunDirX;
      double w = sqrt(fmax(0.0, (double)r * r - across * across));
      bool isLit = along >= -w * (2.0 * lit - 1.0);
      display.drawPixel(cx + dx, cy + dy, isLit ? GxEPD_WHITE : GxEPD_BLACK);
    }
  display.drawCircle(cx, cy, r, GxEPD_BLACK);
}

// If it's light now, show the sky for later tonight once it's properly dark
unsigned long skyTime(unsigned long now, bool& isNow) {
  isNow = sky::sunAltitude(now, homeLat, homeLon) < -6.0;
  if (isNow) return now;
  for (unsigned long t = now; t < now + 86400UL; t += 300UL)
    if (sky::sunAltitude(t, homeLat, homeLon) < -10.0) return t;
  for (unsigned long t = now; t < now + 86400UL; t += 300UL)   // short summer nights
    if (sky::sunAltitude(t, homeLat, homeLon) < -6.0) return t;
  return now;
}

void drawSky(unsigned long now) {
  bool isNow;
  unsigned long t = skyTime(now, isNow);
  double jd = sky::julianFromUnix(t), d = sky::dayNumber(jd);

  struct Body { const char* name; const char* tag; double alt, az; };
  Body planets[sky::NPLANETS];
  for (int p = 0; p < sky::NPLANETS; p++) {
    double ra, dec, dist;
    sky::planet(p, d, ra, dec, dist);
    planets[p].name = sky::PLANET_NAMES[p];
    sky::altAz(ra, dec, jd, homeLat, homeLon, planets[p].alt, planets[p].az);
  }
  const char* tags[sky::NPLANETS] = {"Me", "Ve", "Ma", "Ju", "Sa"};
  double mra, mdec, mdist, lit, moonAlt, moonAz; bool waxing;
  sky::moon(d, mra, mdec, mdist, lit, waxing);
  sky::altAz(mra, mdec, jd, homeLat, homeLon, moonAlt, moonAz);
  moonAlt = sky::moonTopoAlt(moonAlt, mdist);
  double sra, sdec, sls, srs, sunAlt, sunAz;
  sky::sun(d, sra, sdec, sls, srs);
  sky::altAz(sra, sdec, jd, homeLat, homeLon, sunAlt, sunAz);

  // star positions
  static int16_t sx[sky::NSTARS], sy[sky::NSTARS];
  static bool up[sky::NSTARS];
  int brightest = -1;
  for (int i = 0; i < sky::NSTARS; i++) {
    double alt, az, x, y;
    sky::altAz(sky::STARS[i].ra, sky::STARS[i].dec, jd, homeLat, homeLon, alt, az);
    up[i] = alt > 0;
    int ix, iy; skyMapXY(az, alt, ix, iy); sx[i] = ix; sy[i] = iy;
    if (up[i] && alt > 10 && brightest < 0) brightest = i;   // list is brightest first
    (void)x; (void)y;
  }

  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);
    display.setFont(&FreeSansBold9pt7b);
    display.setCursor(16, 26);
    if (isNow) display.print("THE SKY RIGHT NOW");
    else { display.print("THE SKY TONIGHT AT "); display.print(localHHMM(t)); }
    display.drawLine(16, 36, 384, 36, GxEPD_BLACK);

    // horizon, 30 and 60 degree rings (dotted), compass letters
    display.drawCircle(SKY_CX, SKY_CY, SKY_R, GxEPD_BLACK);
    for (int ring = 1; ring <= 2; ring++) {
      int rr = SKY_R * ring / 3;
      for (int a = 0; a < 360; a += 6)
        display.drawPixel(SKY_CX + (int)(rr * sin(a * DEG_TO_RAD)), SKY_CY - (int)(rr * cos(a * DEG_TO_RAD)), GxEPD_BLACK);
    }
    display.setFont(&FreeSans9pt7b);
    display.setCursor(SKY_CX - 6, SKY_CY - SKY_R + 15); display.print("N");
    display.setCursor(SKY_CX - 5, SKY_CY + SKY_R - 4);  display.print("S");
    display.setCursor(SKY_CX + SKY_R - 13, SKY_CY + 5); display.print("E");
    display.setCursor(SKY_CX - SKY_R + 4, SKY_CY + 5);  display.print("W");

    // constellation shapes
    for (int c = 0; c < sky::NCONST; c++) {
      const sky::Constellation& k = sky::CONSTELLATIONS[c];
      for (int l = 0; l < k.nLines; l++)
        if (up[k.a[l]] && up[k.b[l]])
          display.drawLine(sx[k.a[l]], sy[k.a[l]], sx[k.b[l]], sy[k.b[l]], GxEPD_BLACK);
    }
    // stars: bigger dot = brighter
    for (int i = 0; i < sky::NSTARS; i++) {
      if (!up[i]) continue;
      float m = sky::STARS[i].mag;
      if (m < 0.5f) display.fillCircle(sx[i], sy[i], 3, GxEPD_BLACK);
      else if (m < 1.5f) display.fillCircle(sx[i], sy[i], 2, GxEPD_BLACK);
      else display.fillRect(sx[i], sy[i], 2, 2, GxEPD_BLACK);
    }
    // the Moon (drawn first so a planet right next to it still shows on top)
    if (moonAlt > 0) {
      int x, y; skyMapXY(moonAz, moonAlt, x, y);
      int sxx, syy; skyMapXY(sunAz, sunAlt, sxx, syy);   // works below the horizon too
      display.fillCircle(x, y, 10, GxEPD_WHITE);
      drawMoonPhase(x, y, 8, lit, sxx - x, syy - y);
    }
    // planets: ringed dot with a 2-letter tag that dodges other tags
    int tagX[sky::NPLANETS], tagY[sky::NPLANETS], nTags = 0;
    for (int p = 0; p < sky::NPLANETS; p++) {
      if (planets[p].alt <= 0) continue;
      int x, y; skyMapXY(planets[p].az, planets[p].alt, x, y);
      display.fillCircle(x, y, 5, GxEPD_WHITE);
      display.drawCircle(x, y, 5, GxEPD_BLACK);
      display.fillCircle(x, y, 2, GxEPD_BLACK);
      // try right, left, below, above; never into the list on the right
      const int cand[4][2] = {{7, 4}, {-27, 4}, {-9, 20}, {-9, -9}};
      int tx = x + 7, ty = y + 4;
      for (int c = 0; c < 4; c++) {
        int cx = x + cand[c][0], cy = y + cand[c][1];
        if (cx + 22 > 226 || cx < 2) continue;
        bool clash = false;
        for (int k = 0; k < nTags; k++)
          if (abs(cx - tagX[k]) < 24 && abs(cy - tagY[k]) < 15) clash = true;
        if (!clash) { tx = cx; ty = cy; break; }
      }
      tagX[nTags] = tx; tagY[nTags] = ty; nTags++;
      display.setCursor(tx, ty); display.print(tags[p]);
    }

    // list on the right: Moon, planets that are up, brightest star
    int ly = 60;
    const int LX = 232, DX = 312, RX = 384;
    char buf[40];
    auto row = [&](const char* name, double az, double alt) {
      display.setCursor(LX, ly); display.print(name);
      int16_t nx, ny; uint16_t nw, nh;
      display.getTextBounds(name, LX, ly, &nx, &ny, &nw, &nh);
      if (nx + (int)nw > DX - 4) ly += 19;            // long name: numbers go underneath
      display.setCursor(DX, ly); display.print(compass16(az));
      snprintf(buf, sizeof(buf), "%.0f", alt);
      int16_t x1, y1; uint16_t w, h;
      display.getTextBounds(buf, 0, ly, &x1, &y1, &w, &h);
      display.setCursor(RX - (int)w - x1, ly); display.print(buf);
      ly += 21;
    };
    display.setFont(&FreeSans9pt7b);
    display.setCursor(LX, ly); display.print("Look");
    display.setCursor(DX, ly); display.print("Dir");
    display.setCursor(RX - 22, ly); display.print("Up");
    display.drawLine(LX, ly + 6, RX, ly + 6, GxEPD_BLACK);
    ly += 25;
    if (moonAlt > 0) {
      display.setFont(&FreeSansBold9pt7b); row("Moon", moonAz, moonAlt);
      display.setFont(&FreeSans9pt7b);
      snprintf(buf, sizeof(buf), "%.0f%% lit, %s", lit * 100.0, waxing ? "growing" : "shrinking");
      display.setCursor(LX + 8, ly - 4); display.print(buf);
      ly += 19;
    }
    const int order[sky::NPLANETS] = {sky::VENUS, sky::JUPITER, sky::MARS, sky::SATURN, sky::MERCURY};
    int shown = 0;
    display.setFont(&FreeSansBold9pt7b);
    for (int k = 0; k < sky::NPLANETS; k++) {
      const Body& b = planets[order[k]];
      if (b.alt <= 0) continue;
      row(b.name, b.az, b.alt); shown++;
    }
    display.setFont(&FreeSans9pt7b);
    if (shown == 0) { display.setCursor(LX, ly); display.print("No planets up"); ly += 21; }
    if (brightest >= 0 && ly < 232) {
      double alt, az;
      sky::altAz(sky::STARS[brightest].ra, sky::STARS[brightest].dec, jd, homeLat, homeLon, alt, az);
      ly += 4;
      display.setCursor(LX, ly); display.print("Brightest star:"); ly += 21;
      row(sky::STARS[brightest].name, az, alt);
    }
    drawStatusLine(now);
  } while (display.nextPage());
}

// ---------------- Wi-Fi, time and data ----------------

// ---------------- every satellite (screen 4) ----------------
static void* psAlloc(size_t n) { return ps_malloc(n); }   // big arrays go in the 8 MB PSRAM

// Receives a download a few bytes at a time and hands whole lines to the CSV reader
class CsvSink : public Stream {
public:
  uint8_t job = sats::BY_NAME;
  size_t write(uint8_t c) override {
    if (c == '\n') { buf[len] = 0; satCsv.line(buf, job, satStore); len = 0; }
    else if (len < (int)sizeof(buf) - 1) buf[len++] = (char)c;
    return 1;
  }
  size_t write(const uint8_t* b, size_t n) override { for (size_t i = 0; i < n; i++) write(b[i]); return n; }
  void finish() { if (len) { buf[len] = 0; satCsv.line(buf, job, satStore); len = 0; } }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
private:
  char buf[400];
  int len = 0;
};

void saveSatTime() {
  prefs.begin("galena", false); prefs.putULong("satAt", satDownloadedAt); prefs.end();
}

// Downloads all the groups (Wi-Fi must be on). Returns true if everything arrived.
bool downloadSats() {
  if (!satStore.sat) {
    strlcpy(satStatus, "No PSRAM found - can't hold the list", sizeof(satStatus));
    nextSatTry = 0;                                 // don't keep trying
    return false;
  }
  drawMessage("Downloading satellites", "About a minute, once a night");
  xSemaphoreTake(satLock, portMAX_DELAY);           // stop the background sweep
  satReady = false;
  satStore.clear();
  portENTER_CRITICAL(&satMux); satSummary.valid = false; portEXIT_CRITICAL(&satMux);   // never show old counts
  bool ok = true, askedServer = false;
  int httpCode = 0;
  for (int g = 0; g < sats::NGROUPS && ok; g++) {
    String url = String(GP_URL) + sats::GROUPS[g].name;
    WiFiClientSecure client;
    client.setInsecure();                           // public data; skips certificate checking
    HTTPClient http;
    http.setTimeout(20000);
    http.useHTTP10(true);                           // plain stream, no chunks
    if (!http.begin(client, url)) { ok = false; break; }
    http.addHeader("User-Agent", "galena-tracker");
    httpCode = http.GET();
    if (httpCode > 0) askedServer = true;
    Serial.printf("CelesTrak %s: HTTP %d\n", sats::GROUPS[g].name, httpCode);
    if (httpCode != 200) {
      snprintf(satStatus, sizeof(satStatus), "CelesTrak said %d (%s)", httpCode, sats::GROUPS[g].name);
      http.end(); ok = false; break;
    }
    CsvSink sink;
    sink.job = sats::GROUPS[g].job;
    satCsv.start();
    int got = http.writeToStream(&sink);
    sink.finish();
    http.end();
    if (got < 0 || satCsv.missingColumn) {
      snprintf(satStatus, sizeof(satStatus), "Download broke off (%s, %d)", sats::GROUPS[g].name, got);
      ok = false; httpCode = 0; break;
    }
    Serial.printf("  now %d satellites (%d unreadable rows)\n", satStore.n, satStore.bad);
    delay(1000);                                    // be gentle between requests
  }
  unsigned long now = nowUnix();
  if (askedServer) { satDownloadedAt = now; saveSatTime(); }   // CelesTrak was asked: start its 2-hour clock
  if (ok && satStore.n > 1000) {
    satReady = true;
    snprintf(satStatus, sizeof(satStatus), "%d satellites loaded", satStore.n);
    if (satStore.dropped) Serial.printf("List full: %d satellites didn't fit\n", satStore.dropped);
    nextSatTry = nextMidnightUpdate(now) + 15UL * 60UL;       // tomorrow, after the ISS update
  } else {
    if (ok) strlcpy(satStatus, "List looked too short - not trusted", sizeof(satStatus));
    // CelesTrak said no: wait until tomorrow night. Just no Wi-Fi: try in 30 min.
    nextSatTry = httpCode > 0 ? nextMidnightUpdate(now) + 15UL * 60UL : now + 30UL * 60UL;
  }
  xSemaphoreGive(satLock);
  lastMode = MODE_NONE;                             // redraw whatever screen was showing
  return satReady;
}

// Only download if CelesTrak's 2-hour rule allows it (matters after a restart)
void downloadSatsIfAllowed() {
  unsigned long now = nowUnix();
  if (satDownloadedAt && now - satDownloadedAt < CELESTRAK_MIN_GAP) {
    nextSatTry = satDownloadedAt + CELESTRAK_MIN_GAP;
    snprintf(satStatus, sizeof(satStatus), "Satellite list downloads at %s", localHHMM(nextSatTry).c_str());
    return;
  }
  downloadSats();
}

// Runs forever on core 0 (the core the Wi-Fi uses), so the screen and button on
// core 1 stay quick. One sweep of ~15,000 satellites, then a short rest.
static void satPause() { vTaskDelay(1); }
void satTask(void*) {
  for (;;) {
    if (satReady && timeIsSet() && xSemaphoreTake(satLock, 0) == pdTRUE) {
      sats::Summary s;
      uint32_t t0 = millis();
      sats::sweep(satStore, nowUnix(), homeLat, homeLon, DEFAULT_ALT_M / 1000.0, s, satPause);
      s.ms = millis() - t0;
      xSemaphoreGive(satLock);
      portENTER_CRITICAL(&satMux); satSummary = s; portEXIT_CRITICAL(&satMux);
      Serial.printf("Sweep: %d above you (%d sunlit) in %lu ms\n", s.total, s.sunlit, (unsigned long)s.ms);
    }
    vTaskDelay(pdMS_TO_TICKS(15000));
  }
}

// cut a string so it fits in maxW pixels (current font)
void printFit(const char* s, int x, int y, int maxW) {
  char buf[32]; strlcpy(buf, s, sizeof(buf));
  int16_t x1, y1; uint16_t w, h;
  for (int n = strlen(buf); n > 0; n--) {
    buf[n] = 0;
    display.getTextBounds(buf, x, y, &x1, &y1, &w, &h);
    if ((int)w <= maxW) break;
  }
  display.setCursor(x, y); display.print(buf);
}

void drawSats(unsigned long now) {
  sats::Summary s;
  portENTER_CRITICAL(&satMux); s = satSummary; portEXIT_CRITICAL(&satMux);
  bool dark = sky::sunAltitude(now, homeLat, homeLon) < -6.0;
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);
    display.setFont(&FreeSansBold9pt7b);
    display.setCursor(16, 26); display.print("ABOVE YOU RIGHT NOW");
    if (satStore.dropped) { display.setCursor(290, 26); display.print("LIST FULL"); }   // fail loud
    display.drawLine(16, 36, 384, 36, GxEPD_BLACK);
    char buf[48];
    if (!s.valid || (long)(now - s.at) > 600) {     // no data, or too old to call "right now"
      display.setFont(&FreeSans9pt7b);
      centerText(satReady ? "Working out where they all are..." : satStatus, 140);
      centerText("(the ISS screens work without it)", 170);
      drawStatusLine(now);
      continue;
    }
    // the big number
    display.setFont(&FreeSansBold24pt7b);
    snprintf(buf, sizeof(buf), "%d", s.total);
    display.setCursor(16, 80); display.print(buf);
    int16_t x1, y1; uint16_t w, h;
    display.getTextBounds(buf, 16, 80, &x1, &y1, &w, &h);
    int tx = x1 + w + 12;
    display.setFont(&FreeSans9pt7b);
    display.setCursor(tx, 62); display.print("satellites above");
    display.setCursor(tx, 80); display.print("your horizon");
    display.drawLine(16, 92, 384, 92, GxEPD_BLACK);

    // left: how many of each job, biggest first (max 8 rows, rest go in "Other")
    int order[sats::NJOBS], cnt[sats::NJOBS];
    for (int j = 0; j < sats::NJOBS; j++) { order[j] = j; cnt[j] = s.byJob[j]; }
    for (int a = 0; a < sats::NJOBS; a++)
      for (int b = a + 1; b < sats::NJOBS; b++)
        if (cnt[order[b]] > cnt[order[a]]) { int t = order[a]; order[a] = order[b]; order[b] = t; }
    int rows = 0, other = 0, maxc = 1;
    for (int k = 0; k < sats::NJOBS; k++) if (cnt[order[k]] > maxc) maxc = cnt[order[k]];
    int y = 112;
    for (int k = 0; k < sats::NJOBS; k++) {
      int j = order[k];
      if (cnt[j] == 0) continue;
      if (j == sats::J_OTHER || rows >= 7) { other += cnt[j]; continue; }   // max 7 + Other
      display.setCursor(16, y); display.print(sats::JOB_NAMES[j]);
      snprintf(buf, sizeof(buf), "%d", cnt[j]);
      display.getTextBounds(buf, 0, y, &x1, &y1, &w, &h);
      display.setCursor(160 - (int)w - x1, y); display.print(buf);
      int bw = (int)(32.0 * cnt[j] / maxc + 0.5); if (bw < 1) bw = 1;
      display.fillRect(166, y - 10, bw, 10, GxEPD_BLACK);
      y += 18; rows++;
    }
    if (other) {
      display.setCursor(16, y); display.print("Other");
      snprintf(buf, sizeof(buf), "%d", other);
      display.getTextBounds(buf, 0, y, &x1, &y1, &w, &h);
      display.setCursor(160 - (int)w - x1, y); display.print(buf);
      int bw = (int)(32.0 * other / maxc + 0.5); if (bw < 1) bw = 1;
      display.drawRect(166, y - 10, bw, 10, GxEPD_BLACK);
    }

    // right: the highest one of each kind
    display.drawLine(206, 98, 206, 254, GxEPD_BLACK);
    display.setCursor(216, 112); display.print("Highest right now:");
    int hy = 134;
    for (int k = 0; k < s.nHi && k < 3; k++) {
      const sats::Highlight& hl = s.hi[k];
      display.setFont(&FreeSansBold9pt7b);
      printFit(hl.name, 216, hy, 168);
      display.setFont(&FreeSans9pt7b);
      snprintf(buf, sizeof(buf), "%s  %s %.0f", sats::JOB_NAMES[hl.job], compass16(hl.az), hl.el);
      printFit(buf, 216, hy + 16, 168);
      hy += 34;
    }
    // how many are lit by the Sun (only those can be seen, and only from a dark sky)
    display.setFont(dark ? &FreeSansBold9pt7b : &FreeSans9pt7b);
    snprintf(buf, sizeof(buf), dark ? "%d sunlit: look up!" : "%d in sunlight", s.sunlit);
    printFit(buf, 216, 246, 168);
    drawStatusLine(now);
  } while (display.nextPage());
}


bool connectWifi(uint32_t timeoutMs) {
  WiFi.mode(WIFI_STA);
  WiFi.begin();   // uses the network saved during setup
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < timeoutMs) delay(250);
  bool ok = WiFi.status() == WL_CONNECTED;
  Serial.printf("Wi-Fi %s\n", ok ? "connected" : "FAILED");
  return ok;
}

void wifiOff() {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  Serial.println("Wi-Fi off");
}

bool syncTime() {
  configTzTime(TZ_UK, "pool.ntp.org", "time.google.com");
  uint32_t t0 = millis();
  while (!timeIsSet() && millis() - t0 < 15000) delay(250);
  Serial.printf("Time %s\n", timeIsSet() ? "synced" : "NOT synced");
  return timeIsSet();
}

bool downloadTle() {
  WiFiClientSecure client;
  client.setInsecure();   // public data; skips certificate checking
  HTTPClient http;
  http.setTimeout(15000);
  if (!http.begin(client, TLE_URL)) return false;
  http.addHeader("User-Agent", "galena-tracker");
  int code = http.GET();
  lastTleHttp = code;
  Serial.printf("CelesTrak HTTP %d\n", code);
  if (code != 200) { http.end(); return false; }
  String body = http.getString();
  http.end();

  // expect 3 lines: name, line 1, line 2
  String lines[3]; int n = 0, from = 0;
  while (n < 3 && from < (int)body.length()) {
    int nl = body.indexOf('\n', from);
    if (nl < 0) nl = body.length();
    String s = body.substring(from, nl); s.trim();
    if (s.length() > 0) lines[n++] = s;
    from = nl + 1;
  }
  if (n < 3 || !lines[1].startsWith("1 ") || !lines[2].startsWith("2 ") ||
      lines[1].length() < 69 || lines[2].length() < 69) {
    Serial.println("Bad data from CelesTrak");
    return false;
  }
  strlcpy(tleName, lines[0].c_str(), sizeof(tleName));
  strlcpy(tle1, lines[1].c_str(), sizeof(tle1));
  strlcpy(tle2, lines[2].c_str(), sizeof(tle2));
  haveTle = true;
  tleDownloadedAt = nowUnix();
  saveTle();
  Serial.printf("Got orbit data for %s\n", tleName);
  return true;
}


// ---------------- knob and buzzer ----------------
// The knob has two signal pins, CLK and DT. Turning one click takes them
// through four on/off combinations in a fixed order; the order tells us the
// direction. This "state machine" only counts a click once all four steps have
// happened in a valid order, so contact bounce (a switch flickering on/off for a
// few milliseconds) can't add or cancel clicks. An interrupt on both pins
// catches every change, even while the screen is redrawing.
// (Full-step table after Ben Buxton's rotary encoder decoder.)
volatile int32_t encCount = 0;
volatile uint8_t encState = 0;
void IRAM_ATTR encISR() {
  enum : uint8_t { S0, CW_FINAL, CW_BEGIN, CW_NEXT, CCW_BEGIN, CCW_FINAL, CCW_NEXT, CW = 0x10, CCW = 0x20 };
  static const uint8_t table[7][4] = {
    {S0,       CW_BEGIN,  CCW_BEGIN, S0},
    {CW_NEXT,  S0,        CW_FINAL,  S0 | CW},
    {CW_NEXT,  CW_BEGIN,  S0,        S0},
    {CW_NEXT,  CW_BEGIN,  CW_FINAL,  S0},
    {CCW_NEXT, S0,        CCW_BEGIN, S0},
    {CCW_NEXT, CCW_FINAL, S0,        S0 | CCW},
    {CCW_NEXT, CCW_FINAL, CCW_BEGIN, S0},
  };
  uint8_t pins = (digitalRead(PIN_ENC_CLK) << 1) | digitalRead(PIN_ENC_DT);
  encState = table[encState & 0x0F][pins];
  if ((encState & 0x30) == CW) encCount++;
  else if ((encState & 0x30) == CCW) encCount--;
}

// whole clicks turned since last time (+ clockwise, - anticlockwise)
int takeKnobClicks() {
  static int32_t used = 0;
  int32_t c = encCount;
  int clicks = (c - used) / ENC_STEPS_PER_CLICK;
  used += clicks * ENC_STEPS_PER_CLICK;
  return ENC_REVERSE ? -clicks : clicks;
}

void setupKnob() {
  pinMode(PIN_ENC_CLK, INPUT_PULLUP);
  pinMode(PIN_ENC_DT, INPUT_PULLUP);
  pinMode(PIN_ENC_SW, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(PIN_ENC_CLK), encISR, CHANGE);
  attachInterrupt(digitalPinToInterrupt(PIN_ENC_DT), encISR, CHANGE);
}

// Buzzer. When silent the pin is left floating (INPUT): that switches the
// module's little transistor off whichever way round it's built, so no current
// flows through the buzzer while it's quiet.
void buzzerOff() { noTone(PIN_BUZZER); pinMode(PIN_BUZZER, INPUT); }
void beep(int freq, int ms) { tone(PIN_BUZZER, freq); delay(ms); noTone(PIN_BUZZER); delay(25); }

bool quietHours(unsigned long t) {
  time_t tt = t; struct tm lt; localtime_r(&tt, &lt);
  return QUIET_FROM > QUIET_TO ? (lt.tm_hour >= QUIET_FROM || lt.tm_hour < QUIET_TO)
                               : (lt.tm_hour >= QUIET_FROM && lt.tm_hour < QUIET_TO);
}

void chimeSoon()   { beep(1319, 120); beep(1760, 180); delay(250); beep(1319, 120); beep(1760, 180); buzzerOff(); }
void chimeLookUp() { beep(1319, 110); beep(1568, 110); beep(2093, 300); buzzerOff(); }
void chimeHello()  { beep(1568, 60); beep(2093, 90); buzzerOff(); }

// press the knob: mute / unmute (remembered after a restart)
void toggleMute() {
  if (!muted) { beep(880, 120); buzzerOff(); }     // a low blip as it goes quiet
  muted = !muted;
  if (!muted) chimeHello();
  prefs.begin("galena", false); prefs.putBool("mute", muted); prefs.end();
  Serial.printf("Chimes %s\n", muted ? "muted" : "on");
  lastDraw = 0;                                    // redraw soon to show/hide the mute icon
}

// called every loop: chime 5 minutes before a visible pass, and as it appears
void checkChimes(unsigned long now) {
  static unsigned long chimedSoon = 0, chimedNow = 0;
  if (!vpass.valid || muted || quietHours(now)) return;
  long toVis = (long)vpass.visFrom - (long)now;
  if (toVis <= 300 && toVis > 200 && chimedSoon != vpass.visFrom) { chimedSoon = vpass.visFrom; chimeSoon(); }
  if (toVis <= 0 && toVis > -90 && chimedNow != vpass.visFrom) { chimedNow = vpass.visFrom; chimeLookUp(); }
}

void setupOrbit() {
  if (!haveTle) return;
  sat.site(homeLat, homeLon, DEFAULT_ALT_M);
  sat.init(tleName, tle1, tle2);
  pass = findPass(sat, nowUnix(), MIN_PASS_ELEVATION);
  if (pass.valid)
    Serial.printf("Next pass: rises %s, max %.0f deg, sets %s\n",
                  localHHMM(pass.start).c_str(), pass.maxEl, localHHMM(pass.end).c_str());
  else
    Serial.println("No pass found in the search window");
  vpass = Pass();
  if (pass.valid) {
    uint32_t t0 = millis();
    vpass = findPass(sat, nowUnix(), MIN_PASS_ELEVATION, true, 70);   // ~10 days ahead
    if (vpass.valid)
      Serial.printf("Next VISIBLE pass: %s %s, %.0f deg, gone %s (search took %lu ms)\n",
                    localHHMM(vpass.visFrom).c_str(), compass16(vpass.azVisFrom), vpass.visMaxEl,
                    localHHMM(vpass.visTo).c_str(), (unsigned long)(millis() - t0));
    else
      Serial.printf("No visible pass in the next 10 days (search took %lu ms)\n",
                    (unsigned long)(millis() - t0));
  }
  nUpcoming = 0;          // upcoming-passes list needs working out again
  lastMode = MODE_NONE;   // force a full redraw
}

// Daily update: Wi-Fi on, time + orbit data, Wi-Fi off.
void runUpdate() {
  Serial.println("Daily update...");
  lastTleHttp = 0;
  bool ok = connectWifi(20000) && syncTime() && downloadTle();
  wifiOff();
  unsigned long now = nowUnix();
  // No Wi-Fi: try again in 30 min. CelesTrak answered with an error (e.g. 403):
  // their rules say stop, so wait until tomorrow night.
  nextUpdateAt = (ok || lastTleHttp > 0) ? nextMidnightUpdate(now) : now + 30UL * 60UL;
  Serial.printf("Update %s. Next try at %s\n", ok ? "OK" : "FAILED", localHHMM(nextUpdateAt).c_str());
  if (ok) setupOrbit();
}

// ---------------- setup & loop ----------------
void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("\nGalena: booting");
  randomSeed(esp_random());
  pinMode(PIN_BOOT_BUTTON, INPUT_PULLUP);
  buzzerOff();
  setupKnob();

  SPI.begin(PIN_SCK, -1, PIN_MOSI, PIN_CS);
  display.init(115200, true, 2, false);
  display.setRotation(0);
  loadSaved();
  setenv("TZ", TZ_UK, 1); tzset();
  if (!muted) chimeHello();          // a quick "hello" so you know the buzzer works

  // room for every active satellite in PSRAM, and a background task on core 0
  satLock = xSemaphoreCreateMutex();
  if (!satStore.begin(MAX_SATS, psAlloc)) {
    satStore.sat = nullptr;
    Serial.println("PSRAM allocation failed");
  }
  xTaskCreatePinnedToCore(satTask, "sats", 8192, nullptr, 1, nullptr, 0);

  // Wi-Fi setup portal (only shows if no saved Wi-Fi, or it can't connect)
  char latStr[16], lonStr[16];
  snprintf(latStr, sizeof(latStr), "%.4f", homeLat);
  snprintf(lonStr, sizeof(lonStr), "%.4f", homeLon);
  WiFiManager wm;
  WiFiManagerParameter pLat("lat", "Latitude (e.g. 51.652)", latStr, 15);
  WiFiManagerParameter pLon("lon", "Longitude (west is negative, e.g. -0.081)", lonStr, 15);
  wm.addParameter(&pLat);
  wm.addParameter(&pLon);
  wm.setConnectTimeout(20);
  wm.setConfigPortalTimeout(600);   // give up after 10 minutes, then retry later
  wm.setAPCallback([](WiFiManager*) { drawSetupScreen(); });
  wm.setSaveParamsCallback([&]() {
    double la = atof(pLat.getValue()), lo = atof(pLon.getValue());
    if (la >= -90 && la <= 90 && lo >= -180 && lo <= 180 && !(la == 0 && lo == 0)) {
      homeLat = la; homeLon = lo; saveLocation(la, lo);
      Serial.printf("Saved location %.4f, %.4f\n", la, lo);
    }
  });

  drawMessage("GALENA", "Connecting to Wi-Fi...");
  bool online = wm.autoConnect(SETUP_AP_NAME);
  // save location even if the save-callback didn't fire
  {
    double la = atof(pLat.getValue()), lo = atof(pLon.getValue());
    if (la >= -90 && la <= 90 && lo >= -180 && lo <= 180 && !(la == 0 && lo == 0) &&
        (fabs(la - homeLat) > 1e-6 || fabs(lo - homeLon) > 1e-6)) {
      homeLat = la; homeLon = lo; saveLocation(la, lo);
    }
  }

  if (online && !syncTime()) {      // connected, but no clock yet: don't download until it's set
    wifiOff();
    online = false;
    nextUpdateAt = 0;
    nextSatTry = 1;
  } else if (online) {
    bool stale = !haveTle || nowUnix() - tleDownloadedAt > 24UL * 3600UL;
    bool ok = !stale || downloadTle();
    downloadSatsIfAllowed();          // every satellite, for screen 4 (Wi-Fi is on anyway)
    wifiOff();
    nextUpdateAt = (ok || lastTleHttp > 0) ? nextMidnightUpdate(nowUnix()) : nowUnix() + 30UL * 60UL;
  } else {
    wifiOff();
    nextUpdateAt = 0;   // try again straight away in loop()
    nextSatTry = 1;     // and the satellite list as soon as the clock is set
  }

  if (!timeIsSet()) drawMessage("Waiting for the time", "Needs Wi-Fi once to set the clock");
  else if (!haveTle) drawMessage("No orbit data yet", "Will retry every 30 minutes");
  setupOrbit();
}

void loop() {
  // BOOT button: short press = next screen, hold 5 s = forget Wi-Fi and run setup again
  if (digitalRead(PIN_BOOT_BUTTON) == LOW) {
    uint32_t t0 = millis();
    while (digitalRead(PIN_BOOT_BUTTON) == LOW && millis() - t0 < 5000) delay(20);
    uint32_t held = millis() - t0;
    if (held >= 5000) {
      drawMessage("Resetting Wi-Fi", "Restarting into setup...");
      WiFiManager wm; wm.resetSettings();
      delay(500); ESP.restart();
    } else if (held >= 40) {                 // ignore tiny glitches
      screen = (Screen)((screen + 1) % SCR_COUNT);
      lastMode = MODE_NONE;                  // force a full redraw of the new screen
      lastScreenPress = millis();
      Serial.printf("Screen %d\n", (int)screen);
    }
  }

  // knob: turn = change screen (quick refresh), press = mute / unmute
  int clicks = takeKnobClicks();
  if (clicks) {
    if (!muted) { beep(2400, 8); buzzerOff(); }   // tiny tick: the ESP32 felt the click
    screen = (Screen)((((int)screen + clicks) % SCR_COUNT + SCR_COUNT) % SCR_COUNT);
    lastMode = MODE_NONE; fastSwitch = true;
    lastScreenPress = millis();
    Serial.printf("Knob %+d -> screen %d\n", clicks, (int)screen);
  }
  if (digitalRead(PIN_ENC_SW) == LOW) {
    delay(30);                                  // ignore contact bounce
    if (digitalRead(PIN_ENC_SW) == LOW) {
      toggleMute();
      while (digitalRead(PIN_ENC_SW) == LOW) delay(10);
    }
  }

  if (!timeIsSet()) {
    static uint32_t lastTry = 0;
    if (millis() - lastTry > 30UL * 60UL * 1000UL || lastTry == 0) {
      lastTry = millis();
      if (connectWifi(20000)) syncTime();    // downloads wait until the clock is set
      wifiOff();
      setupOrbit();
    }
    delay(200);
    return;
  }

  unsigned long now = nowUnix();
  if (tleDownloadedAt && tleDownloadedAt < 1700000000UL) { tleDownloadedAt = now; saveTle(); }
  if (satDownloadedAt && satDownloadedAt < 1700000000UL) { satDownloadedAt = now; saveSatTime(); }
  if (now >= nextUpdateAt) runUpdate();
  if (nextSatTry && now >= nextSatTry) {      // nightly list of every satellite
    if (satDownloadedAt && now - satDownloadedAt < CELESTRAK_MIN_GAP) {
      nextSatTry = satDownloadedAt + CELESTRAK_MIN_GAP;   // too soon for CelesTrak's rules
    } else {
      if (connectWifi(20000)) downloadSats();
      else nextSatTry = now + 30UL * 60UL;
      wifiOff();
    }
  }
  if (!haveTle) { delay(500); return; }
  if (!pass.valid || now > pass.end) { setupOrbit(); if (!pass.valid) { delay(1000); return; } }

  long toStart = (long)pass.start - (long)now;
  bool passSoon = (toStart <= 60 && now <= pass.end);
  // jump back to the main screen just before a pass, or after 2 minutes on another screen
  if (screen != SCR_NEXT && (passSoon || millis() - lastScreenPress > 120000UL)) {
    screen = SCR_NEXT; lastMode = MODE_NONE;
  }
  checkChimes(now);

  Mode mode;
  if (screen == SCR_PASSES) mode = MODE_PASSES;
  else if (screen == SCR_MAP) mode = MODE_MAP;
  else if (screen == SCR_SATS) mode = MODE_SATS;
  else if (screen == SCR_SKY) mode = MODE_SKY;
  else mode = (now >= pass.start && now <= pass.end) ? MODE_LIVE : MODE_COUNTDOWN;

  // how often to redraw (e-ink is slow, so not every second)
  unsigned long every;
  if (mode == MODE_LIVE) every = 5;
  else if (mode == MODE_PASSES) every = 600;
  else if (mode == MODE_MAP) every = 60;
  else if (mode == MODE_SATS) every = 30;
  else if (mode == MODE_SKY) every = 120;
  else {
    // countdown: tick faster as the pass you're waiting for gets close
    long toTarget = vpass.valid ? (long)vpass.visFrom - (long)now : toStart;
    if (toTarget > 600) every = 60;
    else if (toTarget > 60) every = 10;
    else every = 1;
  }

  // a new screen gets a full (flashing) refresh, except knob turns, which use the
  // quick refresh; a full one is still done every 40 quick ones to clear ghosting
  bool changed = (mode != lastMode);
  bool full = (changed && !fastSwitch) || partialCount >= 40;
  if (full || changed || now - lastDraw >= every) {   // a new screen always draws straight away
    if (full) { display.setFullWindow(); partialCount = 0; }
    else { display.setPartialWindow(0, 0, 400, 300); partialCount++; }
    display.firstPage();
    if (mode == MODE_LIVE) drawLive(now);
    else if (mode == MODE_PASSES) drawPasses(now);
    else if (mode == MODE_MAP) drawMap(now);
    else if (mode == MODE_SATS) drawSats(now);
    else if (mode == MODE_SKY) drawSky(now);
    else drawCountdown(now);
    lastDraw = now;
    lastMode = mode;
    fastSwitch = false;
  }
  delay(100);
}
