#include "AllScreens.h"
#include "../MyMesh.h"
#include <helpers/AdvertDataHelpers.h>
#include <RTClib.h>
#include <math.h>
#include <string.h>

/*
 * Contacts -> Telemetry.
 *
 * Sends MeshCore's REQ_TYPE_GET_TELEMETRY_DATA to one contact and shows the
 * CayenneLPP reply (battery, position, temperature, ...). The other node only
 * answers with what its owner lets us read, and not at all if battery ("base")
 * telemetry is denied to us, so a missing reply ends in a timeout message.
 *
 * The bottom part shows who may read THIS device's telemetry (set in Settings)
 * and lets the user pick this contact for the "Picked" choice (b/p/s), which
 * is MeshCore's per-contact permission bits in ContactInfo.flags.
 */

#define TM_TIMEOUT_MS   20000UL     // give up waiting after this (or the mesh estimate, if longer)
#define TM_TIMEOUT_MAX  60000UL

// layout
#define TM_CARD_Y    53
#define TM_CARD_H    108
#define TM_ROW_Y0    72
#define TM_ROW_H     11
#define TM_ROWS_VIS  8
#define TM_VAL_X     110
#define TM_BTN_X     6
#define TM_BTN_Y     166
#define TM_BTN_W     104
#define TM_BTN_H     18
#define TM_PERM_Y    193            // "Who can read mine" header; rows follow at +11

struct TmRow {
  char label[16];
  char value[34];
  uint16_t color;
};
#define TM_MAX_ROWS 20

// ---------------------------------------------------------------- helpers

static int32_t lppInt(const uint8_t* p, int n, bool is_signed) {
  uint32_t v = 0;
  for (int i = 0; i < n; i++) v = (v << 8) | p[i];
  if (is_signed && n < 4) {
    uint32_t sign = 1UL << (n * 8 - 1);
    if (v & sign) v |= ~((sign << 1) - 1);   // sign-extend
  }
  return (int32_t)v;
}

// Data size of each CayenneLPP type MeshCore can send; -1 = unknown/variable.
static int lppSize(uint8_t type) {
  switch (type) {
    case LPP_DIGITAL_INPUT: case LPP_DIGITAL_OUTPUT: case LPP_PRESENCE:
    case LPP_RELATIVE_HUMIDITY: case LPP_PERCENTAGE: case LPP_SWITCH:
      return 1;
    case LPP_ANALOG_INPUT: case LPP_ANALOG_OUTPUT: case LPP_LUMINOSITY:
    case LPP_TEMPERATURE: case LPP_BAROMETRIC_PRESSURE: case LPP_VOLTAGE:
    case LPP_CURRENT: case LPP_ALTITUDE: case LPP_CONCENTRATION:
    case LPP_POWER: case LPP_DIRECTION:
      return 2;
    case LPP_COLOUR:
      return 3;
    case LPP_GENERIC_SENSOR: case LPP_FREQUENCY: case LPP_DISTANCE:
    case LPP_ENERGY: case LPP_UNIXTIME:
      return 4;
    case LPP_ACCELEROMETER: case LPP_GYROMETER:
      return 6;
    case LPP_GPS:
      return 9;
    default:
      return -1;
  }
}

static const char* modeName(uint8_t m) {
  if (m == TELEM_MODE_ALLOW_ALL) return "Everyone";
  if (m == TELEM_MODE_ALLOW_FLAGS) return "Picked";
  return "No one";                       // DENY (and any unknown value, as MyMesh treats it)
}

static void fmtDist(char* out, size_t n, double km) {
  if (km < 1.0) snprintf(out, n, "%d m", (int)(km * 1000.0 + 0.5));
  else if (km < 100.0) snprintf(out, n, "%.1f km", km);
  else snprintf(out, n, "%.0f km", km);
}

static void distBearing(double lat1, double lon1, double lat2, double lon2,
                        double& km, const char*& dir) {
  static const char* DIRS[8] = { "N", "NE", "E", "SE", "S", "SW", "W", "NW" };
  const double R = 0.0174532925;
  double p1 = lat1 * R, p2 = lat2 * R;
  double dlat = (lat2 - lat1) * R, dlon = (lon2 - lon1) * R;
  double a = sin(dlat / 2) * sin(dlat / 2) + cos(p1) * cos(p2) * sin(dlon / 2) * sin(dlon / 2);
  km = 6371.0 * 2 * atan2(sqrt(a), sqrt(1 - a));
  double b = atan2(sin(dlon) * cos(p2), cos(p1) * sin(p2) - sin(p1) * cos(p2) * cos(dlon)) / R;
  if (b < 0) b += 360.0;
  dir = DIRS[((int)((b + 22.5) / 45.0)) & 7];
}

static void fmtAgoMs(char* out, size_t n, uint32_t ms) {
  uint32_t s = ms / 1000;
  if (s < 60) snprintf(out, n, "%lus ago", (unsigned long)s);
  else if (s < 3600) snprintf(out, n, "%lum ago", (unsigned long)(s / 60));
  else snprintf(out, n, "%luh ago", (unsigned long)(s / 3600));
}

static int addRow(TmRow* rows, int n, const char* base, uint8_t ch, uint16_t color) {
  if (n >= TM_MAX_ROWS) return n;
  // channel 1 is the node itself; other channels are extra sensors
  if (ch == TELEM_CHANNEL_SELF) snprintf(rows[n].label, sizeof(rows[n].label), "%s", base);
  else snprintf(rows[n].label, sizeof(rows[n].label), "%s %u", base, (unsigned)ch);
  rows[n].value[0] = 0;
  rows[n].color = color;
  return n + 1;
}

// Decode a CayenneLPP buffer into display rows. Bounds-checked: stops at the
// end of the data, at channel 0 (MeshCore's end marker) or at an unknown type.
static int decodeLpp(UITask& ui, const uint8_t* b, int len, TmRow* rows) {
  int n = 0;
  int pos = 0;
  while (pos + 2 <= len && n < TM_MAX_ROWS) {
    uint8_t ch = b[pos], type = b[pos + 1];
    if (ch == 0) break;
    int sz = lppSize(type);
    if (sz < 0) {
      n = addRow(rows, n, "Other data", TELEM_CHANNEL_SELF, C_FG_FAINT);
      snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "type %u (not shown)", (unsigned)type);
      break;
    }
    if (pos + 2 + sz > len) break;          // truncated
    const uint8_t* d = &b[pos + 2];
    pos += 2 + sz;

    switch (type) {
      case LPP_VOLTAGE: {
        float v = lppInt(d, 2, false) / 100.0f;
        uint16_t col = C_FG;
        if (ch == TELEM_CHANNEL_SELF) col = v >= 3.7f ? C_GREEN : v >= 3.5f ? C_YELLOW : C_RED;
        n = addRow(rows, n, ch == TELEM_CHANNEL_SELF ? "Battery" : "Voltage", ch, col);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%.2f V", v);
        break;
      }
      case LPP_TEMPERATURE:
        n = addRow(rows, n, "Temperature", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%.1f C", lppInt(d, 2, true) / 10.0f);
        break;
      case LPP_RELATIVE_HUMIDITY:
        n = addRow(rows, n, "Humidity", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%.1f %%", lppInt(d, 1, false) / 2.0f);
        break;
      case LPP_BAROMETRIC_PRESSURE:
        n = addRow(rows, n, "Pressure", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%.1f hPa", lppInt(d, 2, false) / 10.0f);
        break;
      case LPP_GPS: {
        double lat = lppInt(d, 3, true) / 10000.0;
        double lon = lppInt(d + 3, 3, true) / 10000.0;
        double alt = lppInt(d + 6, 3, true) / 100.0;
        n = addRow(rows, n, "Position", ch, C_FG);
        if (lat == 0 && lon == 0) {
          snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "no fix");
          rows[n - 1].color = C_FG_FAINT;
          break;
        }
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%.4f, %.4f", lat, lon);
        double mlat, mlon;
        if (ui.ownPos(mlat, mlon)) {
          double km; const char* dir;
          distBearing(mlat, mlon, lat, lon, km, dir);
          char ds[16];
          fmtDist(ds, sizeof(ds), km);
          n = addRow(rows, n, "Distance", ch, C_CYAN);
          snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%s %s of you", ds, dir);
        }
        if (alt != 0) {
          n = addRow(rows, n, "Altitude", ch, C_FG);
          snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%.0f m", alt);
        }
        break;
      }
      case LPP_ALTITUDE:
        n = addRow(rows, n, "Altitude", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%ld m", (long)lppInt(d, 2, true));
        break;
      case LPP_CURRENT:
        n = addRow(rows, n, "Current", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%.3f A", lppInt(d, 2, true) / 1000.0f);
        break;
      case LPP_POWER:
        n = addRow(rows, n, "Power", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%ld W", (long)lppInt(d, 2, false));
        break;
      case LPP_PERCENTAGE:
        n = addRow(rows, n, "Percent", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%ld %%", (long)lppInt(d, 1, false));
        break;
      case LPP_LUMINOSITY:
        n = addRow(rows, n, "Light", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%ld lux", (long)lppInt(d, 2, false));
        break;
      case LPP_CONCENTRATION:
        n = addRow(rows, n, "Concentration", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%ld ppm", (long)lppInt(d, 2, false));
        break;
      case LPP_DIRECTION:
        n = addRow(rows, n, "Direction", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%ld deg", (long)lppInt(d, 2, false));
        break;
      case LPP_ANALOG_INPUT: case LPP_ANALOG_OUTPUT:
        n = addRow(rows, n, type == LPP_ANALOG_INPUT ? "Analog in" : "Analog out", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%.2f", lppInt(d, 2, true) / 100.0f);
        break;
      case LPP_DIGITAL_INPUT: case LPP_DIGITAL_OUTPUT:
        n = addRow(rows, n, type == LPP_DIGITAL_INPUT ? "Digital in" : "Digital out", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%u", (unsigned)d[0]);
        break;
      case LPP_PRESENCE:
        n = addRow(rows, n, "Presence", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%s", d[0] ? "yes" : "no");
        break;
      case LPP_SWITCH:
        n = addRow(rows, n, "Switch", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%s", d[0] ? "on" : "off");
        break;
      case LPP_GENERIC_SENSOR:
        n = addRow(rows, n, "Sensor", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%lu", (unsigned long)(uint32_t)lppInt(d, 4, false));
        break;
      case LPP_FREQUENCY:
        n = addRow(rows, n, "Frequency", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%lu Hz", (unsigned long)(uint32_t)lppInt(d, 4, false));
        break;
      case LPP_DISTANCE:
        n = addRow(rows, n, "Distance", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%.3f m", (uint32_t)lppInt(d, 4, false) / 1000.0);
        break;
      case LPP_ENERGY:
        n = addRow(rows, n, "Energy", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%.3f kWh", (uint32_t)lppInt(d, 4, false) / 1000.0);
        break;
      case LPP_UNIXTIME: {
        uint32_t t = (uint32_t)lppInt(d, 4, false);
        n = addRow(rows, n, "Time", ch, C_FG);
        if (t >= 1000000000UL) {
          DateTime dt(ui.toLocal(t));             // named zone + daylight saving (#49)
          snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%04d-%02d-%02d %02d:%02d",
                   dt.year(), dt.month(), dt.day(), dt.hour(), dt.minute());
        } else {
          snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%lu", (unsigned long)t);
        }
        break;
      }
      case LPP_COLOUR:
        n = addRow(rows, n, "Colour", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "#%02X%02X%02X", d[0], d[1], d[2]);
        break;
      case LPP_ACCELEROMETER:
        n = addRow(rows, n, "Accel (g)", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%.2f %.2f %.2f",
                 lppInt(d, 2, true) / 1000.0f, lppInt(d + 2, 2, true) / 1000.0f, lppInt(d + 4, 2, true) / 1000.0f);
        break;
      case LPP_GYROMETER:
        n = addRow(rows, n, "Gyro (deg/s)", ch, C_FG);
        snprintf(rows[n - 1].value, sizeof(rows[n - 1].value), "%.1f %.1f %.1f",
                 lppInt(d, 2, true) / 100.0f, lppInt(d + 2, 2, true) / 100.0f, lppInt(d + 4, 2, true) / 100.0f);
        break;
    }
  }
  return n;
}

// ---------------------------------------------------------------- UITask glue

void UITask::openTelemetry(const ContactInfo& c) {
  TelemetryScreen* ts = static_cast<TelemetryScreen*>(_screens[SCR_TELEMETRY]);
  if (!ts) return;
  ts->open(c);
  go(SCR_TELEMETRY);
}

void UITask::onTelemetryResponse(const ContactInfo& from, const uint8_t* lpp, uint8_t len) {
  termLog(C_TERM_RX, "telemetry <- %s (%u bytes)", from.name, (unsigned)len);
  TelemetryScreen* ts = static_cast<TelemetryScreen*>(_screens[SCR_TELEMETRY]);
  if (!ts) return;
  ts->onResponse(from, lpp, len);
}

// ---------------------------------------------------------------- screen

void TelemetryScreen::open(const ContactInfo& c) {
  if (!_has_target || memcmp(_prefix, c.id.pub_key, 6) != 0) {
    // different contact: forget the previous one's readings
    _have_data = false;
    _lpp_len = 0;
    _got_ms = 0;
    _got_epoch = 0;
  }
  memcpy(_prefix, c.id.pub_key, 6);
  ellipsize(_name, sizeof(_name), c.name[0] ? c.name : "?");
  _has_target = true;
  _scroll = 0;
  request();
}

void TelemetryScreen::request() {
  _err[0] = 0;
  if (!_has_target) return;
  if (!ui.mesh) {
    _state = ST_FAIL;
    snprintf(_err, sizeof(_err), "Mesh not ready");
    return;
  }
  ContactInfo* live = ui.mesh->lookupContactByPubKey(_prefix, 6);
  if (!live) {
    _state = ST_FAIL;
    snprintf(_err, sizeof(_err), "Contact not found");
    return;
  }
  if (!ui.allowSendToContact(*live, true)) {     // room backlog still arriving
    _state = ST_FAIL;
    snprintf(_err, sizeof(_err), "Room is syncing - try again soon");
    return;
  }
  uint32_t est = 0;
  bool flood = false;
  uint32_t tag = ui.mesh->sendTelemetryRequest(*live, est, flood);
  if (!tag) {
    _state = ST_FAIL;
    snprintf(_err, sizeof(_err), "Could not send the request");
    return;
  }
  _flood = flood;
  _sent_ms = millis();
  _timeout_ms = est > TM_TIMEOUT_MS ? est : TM_TIMEOUT_MS;
  if (_timeout_ms > TM_TIMEOUT_MAX) _timeout_ms = TM_TIMEOUT_MAX;
  _state = ST_WAIT;
  ui.termLog(C_TERM_TX, "telemetry req -> %s (%s)", live->name, flood ? "flood" : "direct");
  ui.requestDraw();
}

void TelemetryScreen::checkTimeout() {
  if (_state == ST_WAIT && (uint32_t)(millis() - _sent_ms) >= _timeout_ms) {
    _state = ST_TIMEOUT;
    ui.termLog(C_TERM_ERR, "telemetry: no reply from %s", _name);
    ui.requestDraw();
  }
}

void TelemetryScreen::onResponse(const ContactInfo& from, const uint8_t* lpp, uint8_t len) {
  if (!_has_target || memcmp(from.id.pub_key, _prefix, 6) != 0) return;
  if (len > sizeof(_lpp)) len = sizeof(_lpp);
  memcpy(_lpp, lpp, len);
  _lpp_len = len;
  _have_data = true;
  _state = ST_GOT;
  _got_ms = millis();
  uint32_t e = ui.localEpoch();
  _got_epoch = e >= 1000000000UL ? e : 0;
  _scroll = 0;
  ui.requestDraw();
}

void TelemetryScreen::tick1s() {
  checkTimeout();
  if (_state == ST_WAIT || _have_data) ui.requestDraw();   // countdown / "x ago"
}

void TelemetryScreen::togglePick(uint8_t perm) {
  if (!_has_target || !ui.mesh) return;
  ContactInfo* live = ui.mesh->lookupContactByPubKey(_prefix, 6);
  if (!live) { ui.toast("Contact not found", C_RED); return; }
  // MeshCore keeps the per-contact telemetry permissions above the favourite bit
  live->flags ^= (uint8_t)(perm << 1);
  ui.mesh->saveContacts();
  bool on = ((live->flags >> 1) & perm) != 0;
  const char* what = perm == TELEM_PERM_BASE ? "battery" :
                     perm == TELEM_PERM_LOCATION ? "position" : "sensors";
  uint8_t mode = TELEM_MODE_DENY;
  if (ui.prefs) {
    mode = perm == TELEM_PERM_BASE ? ui.prefs->telemetry_mode_base :
           perm == TELEM_PERM_LOCATION ? ui.prefs->telemetry_mode_loc : ui.prefs->telemetry_mode_env;
  }
  char nm[11];
  ellipsize(nm, sizeof(nm), live->name);
  char msg[56];
  if (mode == TELEM_MODE_ALLOW_FLAGS)
    snprintf(msg, sizeof(msg), "%s can %s read your %s", nm, on ? "now" : "no longer", what);
  else
    snprintf(msg, sizeof(msg), "%s %s - used when %s is Picked", nm, on ? "picked" : "unpicked", what);
  ui.toast(msg, on ? C_GREEN : C_YELLOW);
}

void TelemetryScreen::draw() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Telemetry");
  checkTimeout();

  if (!_has_target) {
    c.setTextSize(1);
    c.setTextColor(C_FG_FAINT);
    c.setCursor(20, 110);
    c.print("Open a contact in Contacts first");
    return;
  }

  ContactInfo* live = ui.mesh ? ui.mesh->lookupContactByPubKey(_prefix, 6) : nullptr;

  // ---- name + who / how far ----
  char nm[25];
  ellipsize(nm, sizeof(nm), live ? live->name : _name);
  c.setTextSize(2);
  c.setTextColor(C_CYAN);
  c.setCursor(8, 22);
  c.print(nm);
  c.setTextSize(1);

  if (live) {
    const char* kind = live->type == ADV_TYPE_REPEATER ? "Repeater" :
                       live->type == ADV_TYPE_ROOM     ? "Room server" :
                       live->type == ADV_TYPE_SENSOR   ? "Sensor" : "Companion";
    char path[20];
    if (live->out_path_len == 0xFF) snprintf(path, sizeof(path), "no path (flood)");
    else {
      unsigned hops = live->out_path_len & 63;
      if (hops == 0) snprintf(path, sizeof(path), "direct");
      else snprintf(path, sizeof(path), "%u hop%s", hops, hops == 1 ? "" : "s");
    }
    char ago[8];
    ui.fmtAgo(ago, sizeof(ago), live->lastmod);
    char sub[56];
    if (strcmp(ago, "-") != 0) snprintf(sub, sizeof(sub), "%s - %s - heard %s ago", kind, path, ago);
    else snprintf(sub, sizeof(sub), "%s - %s", kind, path);
    c.setTextColor(C_FG_DIM);
    c.setCursor(8, 41);
    c.print(sub);
  } else {
    c.setTextColor(C_RED);
    c.setCursor(8, 41);
    c.print("No longer in your contacts");
  }

  // ---- telemetry card ----
  c.fillRoundRect(6, TM_CARD_Y, SCREEN_W - 12, TM_CARD_H, 6, C_BG_ALT);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(14, TM_CARD_Y + 5);
  c.print("TELEMETRY");

  char hdr[40] = "";
  uint16_t hdr_col = C_FG_FAINT;
  if (_state == ST_WAIT) {
    snprintf(hdr, sizeof(hdr), "Requesting... %lus",
             (unsigned long)((millis() - _sent_ms) / 1000));
    hdr_col = C_YELLOW;
  } else if (_have_data) {
    char ago[16];
    fmtAgoMs(ago, sizeof(ago), millis() - _got_ms);
    if (_got_epoch) {
      DateTime dt(_got_epoch);
      snprintf(hdr, sizeof(hdr), "%02d:%02d (%s)", dt.hour(), dt.minute(), ago);
    } else {
      snprintf(hdr, sizeof(hdr), "%s", ago);
    }
    if (_state == ST_TIMEOUT) { snprintf(hdr, sizeof(hdr), "no new reply"); hdr_col = C_ORANGE; }
    else if (_state == ST_FAIL) { snprintf(hdr, 37, "%s", _err); hdr_col = C_RED; }   // old data stays
  }
  if (hdr[0]) {
    c.setTextColor(hdr_col);
    c.setCursor(SCREEN_W - 14 - (int)strlen(hdr) * 6, TM_CARD_Y + 5);
    c.print(hdr);
  }

  if (_have_data) {
    static TmRow rows[TM_MAX_ROWS];      // static: keep ~1 KB off the loop stack
    int n = decodeLpp(ui, _lpp, _lpp_len, rows);
    _nrows = n;
    if (n == 0) {
      c.setTextColor(C_FG_DIM);
      c.setCursor(14, TM_ROW_Y0);
      c.print("Reply had no readings.");
    }
    if (_scroll > n - TM_ROWS_VIS) _scroll = n - TM_ROWS_VIS;
    if (_scroll < 0) _scroll = 0;
    for (int i = 0; i < TM_ROWS_VIS && _scroll + i < n; i++) {
      const TmRow& r = rows[_scroll + i];
      int y = TM_ROW_Y0 + i * TM_ROW_H;
      c.setTextColor(C_FG_DIM);
      c.setCursor(14, y);
      c.print(r.label);
      c.setTextColor(r.color);
      c.setCursor(TM_VAL_X, y);
      c.print(r.value);
    }
    if (n > TM_ROWS_VIS) {               // scrollbar
      int track = TM_ROWS_VIS * TM_ROW_H;
      int bar_h = track * TM_ROWS_VIS / n;
      if (bar_h < 6) bar_h = 6;
      int bar_y = TM_ROW_Y0 + (track - bar_h) * _scroll / (n - TM_ROWS_VIS);
      c.fillRect(SCREEN_W - 10, bar_y, 2, bar_h, C_FG_FAINT);
    }
  } else {
    int y = TM_ROW_Y0 + 4;
    if (_state == ST_WAIT) {
      c.setTextColor(C_YELLOW);
      c.setCursor(14, y);
      c.print("Requesting...");
      c.setTextColor(C_FG_DIM);
      c.setCursor(14, y + 16);
      c.print(_flood ? "Sent by flood (no known path)." : "Sent along the known path.");
      char w[40];
      snprintf(w, sizeof(w), "Waiting up to %lu s for a reply.", (unsigned long)(_timeout_ms / 1000));
      c.setCursor(14, y + 28);
      c.print(w);
    } else if (_state == ST_TIMEOUT) {
      char w[40];
      snprintf(w, sizeof(w), "No reply after %lu s.", (unsigned long)(_timeout_ms / 1000));
      c.setTextColor(C_RED);
      c.setCursor(14, y);
      c.print(w);
      c.setTextColor(C_FG_DIM);
      c.setCursor(14, y + 16);
      c.print("They may be out of range or offline,");
      c.setCursor(14, y + 28);
      c.print("or they do not share telemetry with you.");
      c.setCursor(14, y + 40);
      c.print("Repeaters/rooms may need a login first.");
    } else if (_state == ST_FAIL) {
      c.setTextColor(C_RED);
      c.setCursor(14, y);
      c.print(_err);
    }
  }

  // ---- request button + note ----
  bool waiting = _state == ST_WAIT;
  c.fillRoundRect(TM_BTN_X, TM_BTN_Y, TM_BTN_W, TM_BTN_H, 5, waiting ? C_BG_RAISED : C_ACCENT);
  const char* bl = waiting ? "Requesting..." : "Request again";
  c.setTextColor(waiting ? C_FG_DIM : C_BG);
  c.setCursor(TM_BTN_X + (TM_BTN_W - (int)strlen(bl) * 6) / 2, TM_BTN_Y + 5);
  c.print(bl);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(TM_BTN_X + TM_BTN_W + 8, TM_BTN_Y + 1);
  c.print("Only readings they share");
  c.setCursor(TM_BTN_X + TM_BTN_W + 8, TM_BTN_Y + 11);
  c.print("with you are shown.  (R)");

  // ---- who can read mine ----
  c.drawFastHLine(0, TM_PERM_Y - 4, SCREEN_W, C_FG_FAINT);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, TM_PERM_Y);
  c.print("Who can read mine");
  const char* hint = "b/p/s: pick this contact";
  c.setCursor(SCREEN_W - 6 - (int)strlen(hint) * 6, TM_PERM_Y);
  c.print(hint);

  static const char* LBL[3] = { "Battery:", "Position:", "Sensors:" };
  static const uint8_t PERM[3] = { TELEM_PERM_BASE, TELEM_PERM_LOCATION, TELEM_PERM_ENVIRONMENT };
  static const char KEY[3] = { 'b', 'p', 's' };
  uint8_t modes[3] = { 0, 0, 0 };
  if (ui.prefs) {
    modes[0] = ui.prefs->telemetry_mode_base;
    modes[1] = ui.prefs->telemetry_mode_loc;
    modes[2] = ui.prefs->telemetry_mode_env;
  }
  char pn[11];
  ellipsize(pn, sizeof(pn), live ? live->name : _name);
  for (int i = 0; i < 3; i++) {
    int y = TM_PERM_Y + 11 * (i + 1);
    c.setTextColor(C_FG_DIM);
    c.setCursor(6, y);
    c.print(LBL[i]);
    uint8_t m = modes[i];
    c.setTextColor(m == TELEM_MODE_ALLOW_ALL ? C_FG : m == TELEM_MODE_ALLOW_FLAGS ? C_CYAN : C_FG_FAINT);
    c.setCursor(66, y);
    c.print(modeName(m));

    if (live) {
      bool picked = ((live->flags >> 1) & PERM[i]) != 0;
      char pk[32];
      snprintf(pk, sizeof(pk), "%s: %s [%c]", pn, picked ? "picked" : "not picked", KEY[i]);
      // the per-contact pick only matters while this item is set to "Picked"
      uint16_t col = m != TELEM_MODE_ALLOW_FLAGS ? C_FG_FAINT : picked ? C_GREEN : C_FG_DIM;
      c.setTextColor(col);
      c.setCursor(SCREEN_W - 6 - (int)strlen(pk) * 6, y);
      c.print(pk);
    }
  }
}

bool TelemetryScreen::key(uint8_t k) {
  if (k == 0x0D || k == 'r' || k == 'R') {
    if (_state == ST_WAIT) ui.toast("Still waiting for a reply", C_YELLOW);
    else request();
    return true;
  }
  if (k == 'b' || k == 'B') { togglePick(TELEM_PERM_BASE); return true; }
  if (k == 'p' || k == 'P') { togglePick(TELEM_PERM_LOCATION); return true; }
  if (k == 's' || k == 'S') { togglePick(TELEM_PERM_ENVIRONMENT); return true; }
  return false;     // backspace etc. -> global back; i/k -> nav fallback
}

bool TelemetryScreen::nav(NavEvent e) {
  switch (e) {
    case NAV_UP:     if (_scroll > 0) _scroll--; return true;
    case NAV_DOWN:   if (_have_data && _scroll < TM_MAX_ROWS) _scroll++; return true;   // clamped in draw()
    case NAV_SELECT: return key(0x0D);
    default: return false;
  }
}

bool TelemetryScreen::touch(const TouchEvent& e) {
  // drag scrolls the readings (only with more than fit in the card)
  if (_ts.touch(e, _scroll, _have_data ? _nrows : 0, TM_ROWS_VIS, TM_ROW_H)) return true;
  if (e.kind != TouchEvent::TAP) return false;
  if (e.x >= TM_BTN_X && e.x < TM_BTN_X + TM_BTN_W &&
      e.y >= TM_BTN_Y - 4 && e.y < TM_BTN_Y + TM_BTN_H + 4) {
    return key(0x0D);
  }
  return false;
}
