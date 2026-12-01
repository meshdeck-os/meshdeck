/*
 * GPS power saving (roadmap #30) - see GpsPower.h.
 *
 * The T-Deck Plus has no GPS power or enable pin (the module hangs off the
 * shared peripheral power rail), so the module is put to sleep with its own
 * serial commands instead:
 *   - u-blox (M8/M10): UBX-RXM-PMREQ backup mode, woken by the timer or by
 *     any byte on its serial input.
 *   - other NMEA modules (Quectel L76K and other CASIC-based chips):
 *     $PCAS12,<seconds> timed standby.
 * Which one is fitted is found once per boot by asking for the u-blox version
 * message (UBX-MON-VER) and watching for a reply.
 *
 * MeshCore's sensor manager stays "on" the whole time (so telemetry keeps
 * reporting the last position); this file only decides when the module itself
 * sleeps, clears the NMEA parser on each wake so only a fresh fix counts, and
 * copies that fix into the node position.
 */
#include "GpsPower.h"
#include "UITask.h"
#include "../MyMesh.h"
#include <string.h>

bool gpsCycleMode(const NodePrefs* p) {
  return p && p->gps_enabled && p->gps_interval >= GPS_CYCLE_MIN_SECS;
}

#if ENV_INCLUDE_GPS == 1

#define SEARCH_TIMEOUT_MS   (3UL * 60UL * 1000UL)   // give up on a fix after 3 min
#define VALID_FALLBACK_S    10   // accept a fix after 10 s even if the clock sync flag never clears
#define SLEEP_CHECK_CLEAR_MS 3000  // after the sleep command: clear the parser at +3 s ...
#define SLEEP_CHECK_MS       6000  // ... and from +6 s a new fix means the module is still awake

enum : uint8_t { MOD_UNKNOWN = 0, MOD_UBLOX, MOD_OTHER };

static uint8_t  s_state = GPSC_OFF;
static uint32_t s_t0 = 0;            // millis when the current state started
static uint32_t s_cycle_start = 0;   // millis when the current wake began (wake-to-wake period)
static uint32_t s_period = 0;        // seconds, the interval this cycle was started with
static uint8_t  s_valid_secs = 0;    // consecutive seconds with a valid fix while searching
static bool     s_last_failed = false;
static bool     s_no_sleep = false;  // module kept sending fixes after the sleep command
static bool     s_cleared = false;
static uint32_t s_mod_secs = 0;      // how long the module was told to sleep
static uint8_t  s_module = MOD_UNKNOWN;

static const char* modName() {
  return s_module == MOD_UBLOX ? "u-blox" : s_module == MOD_OTHER ? "NMEA/CASIC" : "unknown";
}

static bool gpsDetected() {
  int n = ::sensors.getNumSettings();
  for (int i = 0; i < n; i++) {
    const char* name = ::sensors.getSettingName(i);
    if (name && strcmp(name, "gps") == 0) return true;
  }
  return false;
}

static void ubxSend(uint8_t cls, uint8_t id, const uint8_t* payload, uint16_t len) {
  uint8_t hdr[6] = { 0xB5, 0x62, cls, id, (uint8_t)(len & 0xFF), (uint8_t)(len >> 8) };
  uint8_t a = 0, b = 0;
  for (int i = 2; i < 6; i++) { a += hdr[i]; b += a; }
  for (uint16_t i = 0; i < len; i++) { a += payload[i]; b += a; }
  Serial1.write(hdr, sizeof(hdr));
  if (len) Serial1.write(payload, len);
  Serial1.write(a);
  Serial1.write(b);
}

// Ask for UBX-MON-VER and watch the serial line for up to 600 ms. Blocks the
// UI loop briefly, but only runs until the module type is known (normally once
// per boot). NMEA bytes read here are simply lost to the parser (one sentence).
static uint8_t detectModule() {
  ubxSend(0x0A, 0x04, nullptr, 0);
  static const uint8_t want[4] = { 0xB5, 0x62, 0x0A, 0x04 };
  uint8_t m = 0;
  uint32_t seen = 0;
  uint32_t t0 = millis();
  while (millis() - t0 < 600) {
    while (Serial1.available()) {
      uint8_t c = (uint8_t)Serial1.read();
      seen++;
      if (c == want[m]) { if (++m == sizeof(want)) return MOD_UBLOX; }
      else m = (c == want[0]) ? 1 : 0;
    }
    delay(5);
  }
  return seen ? MOD_OTHER : MOD_UNKNOWN;
}

// A u-blox in backup mode wakes on activity on its serial input; the bytes
// themselves are discarded. Harmless noise for an awake module of any kind.
static void wakeModule() {
  static const uint8_t ff[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
  Serial1.write(ff, sizeof(ff));
}

static void sleepModule(LocationProvider* loc, uint32_t secs) {
  if (s_module != MOD_UBLOX) {
    // CASIC timed standby (L76K). Unknown sentences are ignored by u-blox.
    char s[24];
    snprintf(s, sizeof(s), "$PCAS12,%lu", (unsigned long)(secs > 65535 ? 65535 : secs));
    loc->sendSentence(s);
  }
  if (s_module != MOD_OTHER) {
    // UBX-RXM-PMREQ v0: duration (ms), flags = backup|force, wake on UART RX.
    uint32_t ms = secs * 1000UL;
    uint8_t p[16] = { 0 };
    p[4] = ms & 0xFF; p[5] = (ms >> 8) & 0xFF; p[6] = (ms >> 16) & 0xFF; p[7] = (ms >> 24) & 0xFF;
    p[8] = 0x06;          // flags: backup (bit1) | force (bit2)
    p[12] = 0x08;         // wakeupSources: uartrx (bit3)
    ubxSend(0x02, 0x41, p, sizeof(p));
  }
}

static void startSearch(UITask& ui, LocationProvider* loc, uint32_t now, uint32_t period) {
  wakeModule();
  loc->syncTime();        // clears the NMEA parser (old fix) and asks for a clock sync
  s_state = GPSC_SEARCH;
  s_t0 = s_cycle_start = now;
  s_period = period;
  s_valid_secs = 0;
  ui.termLog(C_TERM_SYS, "gps: awake, looking for a fix (every %lu min)", (unsigned long)(period / 60));
  ui.requestDraw();
}

static void goSleep(UITask& ui, LocationProvider* loc, uint32_t now) {
  if (s_module == MOD_UNKNOWN) s_module = detectModule();
  uint32_t used = (now - s_cycle_start) / 1000UL;
  uint32_t left = s_period > used ? s_period - used : 0;
  // let the module's own timer end a few seconds before we start listening
  uint32_t mod_secs = left > 20 ? left - 5 : 15;
  sleepModule(loc, mod_secs);
  s_mod_secs = mod_secs;
  s_state = GPSC_SLEEP;
  s_t0 = now;
  s_cleared = false;
  s_no_sleep = false;
  ui.termLog(C_TERM_SYS, "gps: %s, sleeping %lu s (%s)",
             s_last_failed ? "no fix in 3 min" : "fix + time", (unsigned long)left, modName());
  ui.requestDraw();
}

void gpsPowerTick(UITask& ui) {
  bool want = gpsCycleMode(ui.prefs) && gpsDetected();
  LocationProvider* loc = ::sensors.getLocationProvider();
  if (!want || !loc) {
    // leaving interval mode: hand the module back awake, so "on" and "off"
    // behave exactly as before
    if (s_state == GPSC_SLEEP) wakeModule();
    if (s_state != GPSC_OFF) ui.requestDraw();
    s_state = GPSC_OFF;
    return;
  }
  uint32_t now = millis();
  uint32_t period = ui.prefs->gps_interval;

  // first tick in interval mode, or the interval was changed: fix now
  if (s_state == GPSC_OFF || period != s_period) {
    startSearch(ui, loc, now, period);
    return;
  }

  if (s_state == GPSC_SEARCH) {
    if (loc->isValid()) { if (s_valid_secs < 255) s_valid_secs++; }
    else s_valid_secs = 0;
    if (s_valid_secs > 0 && (!loc->waitingTimeSync() || s_valid_secs >= VALID_FALLBACK_S)) {
      ::sensors.node_lat = ((double)loc->getLatitude()) / 1000000.0;
      ::sensors.node_lon = ((double)loc->getLongitude()) / 1000000.0;
      ::sensors.node_altitude = ((double)loc->getAltitude()) / 1000.0;
      s_last_failed = false;
      goSleep(ui, loc, now);
    } else if (now - s_t0 >= SEARCH_TIMEOUT_MS) {
      s_last_failed = true;
      goSleep(ui, loc, now);
    }
    return;
  }

  // GPSC_SLEEP: check the module really went quiet, then wait for the next wake
  uint32_t in_sleep = now - s_t0;
  if (!s_cleared && in_sleep >= SLEEP_CHECK_CLEAR_MS) {
    loc->syncTime();      // clear the parser; a sleeping module sends nothing more
    s_cleared = true;
  } else if (s_cleared && !s_no_sleep && in_sleep >= SLEEP_CHECK_MS &&
             in_sleep + 10000UL < s_mod_secs * 1000UL &&   // not once its own timer is near
             loc->isValid()) {
    s_no_sleep = true;
    ui.termLog(C_TERM_SYS, "gps: module did not sleep (%s)", modName());
  }
  if (now - s_cycle_start >= s_period * 1000UL) startSearch(ui, loc, now, period);
}

uint8_t gpsCycleState() { return s_state; }

bool gpsCycleStatus(char* out, size_t n, uint16_t& color) {
  if (s_state == GPSC_OFF) return false;
  uint32_t now = millis();
  if (s_state == GPSC_SEARCH) {
    uint32_t el = (now - s_t0) / 1000UL;
    uint32_t left = el < SEARCH_TIMEOUT_MS / 1000UL ? SEARCH_TIMEOUT_MS / 1000UL - el : 0;
    snprintf(out, n, "GPS searching %lu:%02lu", (unsigned long)(left / 60), (unsigned long)(left % 60));
    color = C_YELLOW;
    return true;
  }
  uint32_t el = now - s_cycle_start;
  uint32_t total = s_period * 1000UL;
  uint32_t mins = el < total ? ((total - el) / 1000UL + 59) / 60 : 0;
  if (s_no_sleep)         { snprintf(out, n, "GPS no sleep, next %lum", (unsigned long)mins); color = C_ORANGE; }
  else if (s_last_failed) { snprintf(out, n, "GPS no fix, retry %lum", (unsigned long)mins);  color = C_ORANGE; }
  else                    { snprintf(out, n, "GPS sleeping, next %lum", (unsigned long)mins); color = C_CYAN; }
  return true;
}

#else  // no GPS support compiled in

void    gpsPowerTick(UITask&) {}
uint8_t gpsCycleState() { return GPSC_OFF; }
bool    gpsCycleStatus(char*, size_t, uint16_t&) { return false; }

#endif
