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
// To redo Wi-Fi setup: hold the BOOT button for 5 seconds while it's running.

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
unsigned long lastDraw = 0;
int partialCount = 0;
enum Mode { MODE_NONE, MODE_COUNTDOWN, MODE_LIVE } lastMode = MODE_NONE;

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
}

void drawCountdown(unsigned long now) {
  long secs = (long)pass.start - (long)now;
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);
    display.setFont(&FreeSansBold9pt7b);
    display.setCursor(16, 26);
    display.print("NEXT PASS  -  "); display.print(tleName);
    display.drawLine(16, 36, 384, 36, GxEPD_BLACK);

    display.setFont(&FreeSans9pt7b);
    centerText("OVERHEAD IN", 66);
    display.setFont(&FreeSansBold24pt7b);
    String c = countdownText(secs);
    centerText(c.c_str(), 118);
    display.drawLine(16, 140, 384, 140, GxEPD_BLACK);

    display.setFont(&FreeSans9pt7b);
    char buf[48];
    snprintf(buf, sizeof(buf), "Rises   %s   %s", localHHMM(pass.start).c_str(), compass16(pass.azStart));
    display.setCursor(24, 172); display.print(buf);
    snprintf(buf, sizeof(buf), "Highest %s   %.0f deg up", localHHMM(pass.peak).c_str(), pass.maxEl);
    display.setCursor(24, 202); display.print(buf);
    snprintf(buf, sizeof(buf), "Sets    %s   %s", localHHMM(pass.end).c_str(), compass16(pass.azEnd));
    display.setCursor(24, 232); display.print(buf);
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
  // hold BOOT for 5 s to forget Wi-Fi and run setup again
  if (digitalRead(PIN_BOOT_BUTTON) == LOW) {
    uint32_t t0 = millis();
    while (digitalRead(PIN_BOOT_BUTTON) == LOW && millis() - t0 < 5000) delay(20);
    if (millis() - t0 >= 5000) {
      drawMessage("Resetting Wi-Fi", "Restarting into setup...");
      WiFiManager wm; wm.resetSettings();
      delay(500); ESP.restart();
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

  Mode mode = (now >= pass.start && now <= pass.end) ? MODE_LIVE : MODE_COUNTDOWN;
  long toStart = (long)pass.start - (long)now;

  // how often to redraw (e-ink is slow, so not every second)
  unsigned long every;
  if (mode == MODE_LIVE) every = 5;
  else if (toStart > 600) every = 60;
  else if (toStart > 60) every = 10;
  else every = 1;

  bool full = (mode != lastMode) || partialCount >= 40;
  if (full || now - lastDraw >= every) {
    if (full) { display.setFullWindow(); partialCount = 0; }
    else { display.setPartialWindow(0, 0, 400, 300); partialCount++; }
    display.firstPage();
    if (mode == MODE_LIVE) drawLive(now); else drawCountdown(now);
    lastDraw = now;
    lastMode = mode;
  }
  delay(100);
}
