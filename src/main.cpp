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
// Short press BOOT: next screen (next pass -> upcoming passes -> world map).
// Hold BOOT 5 seconds: forget Wi-Fi and run setup again.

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

// ---------------- settings ----------------
const char* SETUP_AP_NAME = "Galena-Setup";
const char* TZ_UK = "GMT0BST,M3.5.0/1,M10.5.0";          // UK time incl. summer time
const char* TLE_URL = "https://celestrak.org/NORAD/elements/gp.php?CATNR=25544&FORMAT=TLE";
const double MIN_PASS_ELEVATION = 10.0;   // ignore passes lower than this (degrees)
const double DEFAULT_LAT = 51.652, DEFAULT_LON = -0.081, DEFAULT_ALT_M = 30;

// Screen wiring (same as the screen test)
const int PIN_CS = 10, PIN_DC = 9, PIN_RST = 8, PIN_BUSY = 7;
const int PIN_SCK = 12, PIN_MOSI = 11;
const int PIN_BOOT_BUTTON = 0;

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
int partialCount = 0;
enum Mode { MODE_NONE, MODE_COUNTDOWN, MODE_LIVE, MODE_PASSES, MODE_MAP } lastMode = MODE_NONE;
// Screens you can switch between with a short press of BOOT
enum Screen { SCR_NEXT = 0, SCR_PASSES, SCR_MAP, SCR_COUNT };
Screen screen = SCR_NEXT;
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
  if (ageH > 72) snprintf(buf, sizeof(buf), "OFFLINE - data %ldd old", ageH / 24);
  else if (ageH >= 0) snprintf(buf, sizeof(buf), "data %ldh old", ageH);
  else snprintf(buf, sizeof(buf), "no data yet");
  int16_t x1, y1; uint16_t w, h;
  display.getTextBounds(buf, 0, 286, &x1, &y1, &w, &h);
  display.setCursor(384 - (int)w - x1, 286); display.print(buf);
  // which screen you're on: 3 small dots in the middle, current one filled
  for (int i = 0; i < SCR_COUNT; i++) {
    int x = 188 + i * 12;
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

// ---------------- Wi-Fi, time and data ----------------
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
  bool ok = connectWifi(20000) && syncTime() && downloadTle();
  wifiOff();
  unsigned long now = nowUnix();
  nextUpdateAt = ok ? nextMidnightUpdate(now) : now + 30UL * 60UL;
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

  SPI.begin(PIN_SCK, -1, PIN_MOSI, PIN_CS);
  display.init(115200, true, 2, false);
  display.setRotation(0);
  loadSaved();
  setenv("TZ", TZ_UK, 1); tzset();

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

  if (online) {
    syncTime();
    bool stale = !haveTle || nowUnix() - tleDownloadedAt > 24UL * 3600UL;
    bool ok = !stale || downloadTle();
    wifiOff();
    nextUpdateAt = ok ? nextMidnightUpdate(nowUnix()) : nowUnix() + 30UL * 60UL;
  } else {
    wifiOff();
    nextUpdateAt = 0;   // try again straight away in loop()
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

  if (!timeIsSet()) {
    static uint32_t lastTry = 0;
    if (millis() - lastTry > 30UL * 60UL * 1000UL || lastTry == 0) {
      lastTry = millis();
      if (connectWifi(20000)) { syncTime(); if (!haveTle) downloadTle(); }
      wifiOff();
      setupOrbit();
    }
    delay(200);
    return;
  }

  unsigned long now = nowUnix();
  if (now >= nextUpdateAt) runUpdate();
  if (!haveTle) { delay(500); return; }
  if (!pass.valid || now > pass.end) { setupOrbit(); if (!pass.valid) { delay(1000); return; } }

  long toStart = (long)pass.start - (long)now;
  bool passSoon = (toStart <= 60 && now <= pass.end);
  // jump back to the main screen just before a pass, or after 2 minutes on another screen
  if (screen != SCR_NEXT && (passSoon || millis() - lastScreenPress > 120000UL)) {
    screen = SCR_NEXT; lastMode = MODE_NONE;
  }

  Mode mode;
  if (screen == SCR_PASSES) mode = MODE_PASSES;
  else if (screen == SCR_MAP) mode = MODE_MAP;
  else mode = (now >= pass.start && now <= pass.end) ? MODE_LIVE : MODE_COUNTDOWN;

  // how often to redraw (e-ink is slow, so not every second)
  unsigned long every;
  if (mode == MODE_LIVE) every = 5;
  else if (mode == MODE_PASSES) every = 600;
  else if (mode == MODE_MAP) every = 60;
  else {
    // countdown: tick faster as the pass you're waiting for gets close
    long toTarget = vpass.valid ? (long)vpass.visFrom - (long)now : toStart;
    if (toTarget > 600) every = 60;
    else if (toTarget > 60) every = 10;
    else every = 1;
  }

  bool full = (mode != lastMode) || partialCount >= 40;
  if (full || now - lastDraw >= every) {
    if (full) { display.setFullWindow(); partialCount = 0; }
    else { display.setPartialWindow(0, 0, 400, 300); partialCount++; }
    display.firstPage();
    if (mode == MODE_LIVE) drawLive(now);
    else if (mode == MODE_PASSES) drawPasses(now);
    else if (mode == MODE_MAP) drawMap(now);
    else drawCountdown(now);
    lastDraw = now;
    lastMode = mode;
  }
  delay(100);
}
