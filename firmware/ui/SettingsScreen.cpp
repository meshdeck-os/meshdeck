#include "AllScreens.h"
#include "../MyMesh.h"
#include "TimeZones.h"
#include "BatteryLog.h"
#include "GpsPower.h"
#include "LockScreen.h"
#include "SosAlerts.h"
#include "Notify.h"
#include "Display.h"
#include "Find.h"
#include <helpers/TxtDataHelpers.h>
#include <string.h>

enum SetItem : int {
  SI_NAME = 0, SI_FREQ, SI_SF, SI_BW, SI_CR, SI_PATHMODE, SI_POWER, SI_PRESET,
  SI_DISPLAY,
  SI_BRIGHT, SI_KBLIGHT, SI_TIMEOUT, SI_TZ, SI_ALWAYS, SI_LOCK, SI_LOCKPIN, SI_SOUND, SI_VOL, SI_QUIET, SI_NOTIFY,
  SI_FLIP, SI_TOUCHMAP, SI_TBSPEED, SI_ADVINT, SI_ADVMOVE, SI_SOSEN, SI_SOSFMT, SI_SOSSTOP, SI_SOSALERT, SI_FINDCODE, SI_PWRSAVE, SI_BATTERY, SI_BIGTEXT,
  SI_GPS, SI_GPSINFO, SI_WIFISSID, SI_WIFIPASS, SI_WIFI, SI_LOCPOL, SI_MANLAT, SI_MANLON, SI_AUTOADD, SI_CTCLEAN,
  SI_TELBASE, SI_TELLOC, SI_TELENV,
  SI_DMRETRY, SI_ROOMTRIES,
  SI_ADVERT, SI_ADVERTF, SI_CLEARMSG, SI_CLEARCONTACTS, SI_DLMAP, SI_SDPREP, SI_SDMAPS, SI_BACKUP, SI_RESTORE, SI_SDUPDATE, SI_ABOUT,
  SI_COUNT
};

static const char* LABELS[SI_COUNT] = {
  "Node name", "Frequency (MHz)", "Spreading factor", "Bandwidth (kHz)", "Coding rate", "Path mode", "TX power (dBm)", "Radio preset setup",
  "Display (theme, text size)",
  "Brightness", "Keyboard light", "Screen timeout (s)", "Time zone", "Always-on clock", "Lock screen", "Lock PIN", "Sounds", "Volume", "Quiet now", "Notifications",
  "Flip display", "Touch mapping", "Trackball speed", "Auto-advert (min)", "Advert on move (m)", "SOS beacon", "SOS format", "SOS auto-stop", "SOS alerts", "Find code word", "Power saver", "Battery", "Large chat text",
  "GPS module", "GPS info", "WiFi network (SSID)", "WiFi password", "WiFi connect", "Share location in advert", "Manual latitude", "Manual longitude", "Auto-add contacts", "Remove contacts not heard",
  "Share battery with", "Share position with", "Share sensors with",
  "DM retries", "Room auto-login tries",
  "Send advert (0-hop)", "Send advert (flood)", "Clear message history", "Delete all contacts", "Download maps (WiFi)", "Prepare SD (maps folder)", "Reload SD map packs", "Back up to SD card", "Restore from SD card", "Update firmware", "About"
};

// Row height follows the text size (Settings > Display). At Large / Huge the
// label gets its own line and the value goes on a second line under it.
static int sRowH() { return txtList() == 1 ? 18 : 10 + 16 + 8 * txtSub(); }   // 18 / 34 / 42
#define S_ROW_H (sRowH())
#define S_FILT_H 18
#define S_TOP (STATUS_H + 1 + S_FILT_H)
#define S_VIS ((SCREEN_H - S_TOP - 14) / S_ROW_H)
// value column on the right of each row (same width as the text edit box);
// on a highlighted row, a tap on its left third steps down, right third up
#define S_VAL_X (SCREEN_W - 130)
#define S_VAL_THIRD ((SCREEN_W - S_VAL_X) / 3)

// case-insensitive substring match (same idea as Contacts)
static bool labelMatches(const char* name, const char* filt) {
  if (!filt || !filt[0]) return true;
  if (!name) return false;
  for (const char* p = name; *p; p++) {
    const char* a = p;
    const char* b = filt;
    while (*a && *b) {
      char ca = *a, cb = *b;
      if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
      if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
      if (ca != cb) break;
      a++; b++;
    }
    if (!*b) return true;
  }
  return false;
}

void SettingsScreen::rebuildFilter() {
  _fn = 0;
  if (_flen < 0) _flen = 0;
  if (_flen >= (int)sizeof(_filter)) _flen = (int)sizeof(_filter) - 1;
  _filter[_flen] = 0;
  const char* filt = (_flen > 0) ? _filter : "";
  for (int i = 0; i < SI_COUNT && _fn < FMAP_MAX; i++) {
    if (labelMatches(LABELS[i], filt))
      _fmap[_fn++] = i;
  }
  if (_sel >= _fn) _sel = _fn ? _fn - 1 : 0;
  if (_sel < 0) _sel = 0;
  if (_top > _sel) _top = _sel;
  if (_top < 0) _top = 0;
}

int SettingsScreen::realItem() const {
  if (_sel < 0 || _sel >= _fn) return -1;
  return _fmap[_sel];
}

void SettingsScreen::enter() {
  _editing = false;
  if (_flen <= 0) {
    _flen = 0;
    memset(_filter, 0, sizeof(_filter));
  } else {
    _filter[_flen] = 0;
  }
  _sel = 0;
  _top = 0;
  _armed = false;
  _touch_hint = false;
  _dragged = false;
  _drag_acc = 0;
  rebuildFilter();
}

// Who may read this device's telemetry (MeshCore NodePrefs telemetry_mode_*).
// "picked" = only contacts whose permission bit is set (Contacts -> Telemetry, b/p/s).
static bool isTelemItem(int i) { return i == SI_TELBASE || i == SI_TELLOC || i == SI_TELENV; }
static uint8_t* telemMode(NodePrefs* p, int i) {
  return i == SI_TELBASE ? &p->telemetry_mode_base :
         i == SI_TELLOC  ? &p->telemetry_mode_loc  : &p->telemetry_mode_env;
}
static const char* telemModeName(uint8_t m) {
  if (m == TELEM_MODE_ALLOW_ALL) return "everyone";
  if (m == TELEM_MODE_ALLOW_FLAGS) return "picked contacts";
  return "no one";
}

// Rows that open a screen of their own get a cyan label, so it's clear there
// is more behind them (values on the right still show "  >" too).
static bool isSubMenuItem(int i) {
  switch (i) {
    case SI_PRESET: case SI_TZ: case SI_BATTERY: case SI_GPSINFO: case SI_LOCKPIN:
    case SI_DLMAP: case SI_BACKUP: case SI_RESTORE: case SI_NOTIFY: case SI_DISPLAY:
      return true;
    default:
      return false;
  }
}

static bool isTextItem(int i) {
  return i == SI_NAME || i == SI_FREQ || i == SI_MANLAT || i == SI_MANLON ||
         i == SI_WIFISSID || i == SI_WIFIPASS || i == SI_FINDCODE;
}

// rows whose value steps up/down with left/right (not plain on/off toggles)
static bool isStepItem(int i) {
  switch (i) {
    case SI_SF: case SI_BW: case SI_CR: case SI_PATHMODE: case SI_POWER:
    case SI_BRIGHT: case SI_KBLIGHT: case SI_TIMEOUT: case SI_TZ: case SI_VOL: case SI_TOUCHMAP:
    case SI_TBSPEED: case SI_ADVINT: case SI_ADVMOVE: case SI_ROOMTRIES: case SI_DMRETRY: case SI_SOSSTOP:
    case SI_CTCLEAN:
      return true;
    default:
      return false;
  }
}

void SettingsScreen::draw() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  rebuildFilter();

  char title[36];
  if (_flen)
    snprintf(title, sizeof(title), "Settings (%d match)", _fn);
  else
    snprintf(title, sizeof(title), "Settings");
  ui.drawStatusBar(title);
  c.setTextSize(1);

  // ---- filter field (like Contacts) ----
  c.fillRect(0, STATUS_H + 1, SCREEN_W, S_FILT_H, C_BG_ALT);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, STATUS_H + 6);
  c.print("Filter:");
  c.setTextColor(C_FG);
  c.setCursor(50, STATUS_H + 6);
  if (_flen == 0) {
    c.setTextColor(C_FG_FAINT);
    c.print(_editing ? "" : "(type to search)");
  } else {
    c.print(_filter);
    int cx = 50 + _flen * 6;
    c.fillRect(cx + 1, STATUS_H + 5, 2, 10, C_ACCENT);
  }
  c.drawFastHLine(0, S_TOP - 1, SCREEN_W, C_FG_FAINT);

  if (_fn == 0) {
    c.setTextColor(C_FG_FAINT);
    c.setCursor(40, 120);
    c.print("No matches for filter");
    return;
  }

  if (_sel < _top) _top = _sel;
  if (_sel >= _top + S_VIS) _top = _sel - S_VIS + 1;

  NodePrefs* p = ui.prefs;
  const int ls = txtList();
  const bool two = ls > 1;                 // label line + value line
  const int vs = two ? txtSub() : 1;       // value text size
  for (int fi = _top; fi < _fn && fi < _top + S_VIS; fi++) {
    int i = _fmap[fi];
    int y = S_TOP + (fi - _top) * S_ROW_H;
    bool sel = fi == _sel;
    if (sel) c.fillRoundRect(2, y - 1, SCREEN_W - 4, S_ROW_H - 1, 4, C_BG_RAISED);
    c.setTextColor(isSubMenuItem(i) ? C_CYAN : (sel ? C_FG : C_FG_DIM));
    c.setCursor(8, y + 4);
    c.setTextSize(ls);
    c.print(LABELS[i]);
    c.setTextSize(1);
    const int vy = two ? y + 4 + 8 * ls + 2 : y + 4;   // value text top

    char v[40] = "";
    switch (i) {
      case SI_NAME:    ellipsize(v, 18, p->node_name); break;
      case SI_FREQ:    snprintf(v, sizeof(v), "%s", StrHelper::ftoa3(p->freq)); break;
      case SI_SF:      snprintf(v, sizeof(v), "%d", p->sf); break;
      case SI_BW:      snprintf(v, sizeof(v), "%s", StrHelper::ftoa(p->bw)); break;
      case SI_CR:      snprintf(v, sizeof(v), "%d", p->cr); break;
      case SI_PATHMODE: {
        // the bytes of each repeater's ID kept in a message's path (path_hash_mode 0..2)
        static const char* const PM[] = { "1 byte/hop (default)", "2 bytes/hop", "3 bytes/hop" };
        strcpy(v, PM[p->path_hash_mode <= 2 ? p->path_hash_mode : 0]);
        break;
      }
      case SI_POWER:   snprintf(v, sizeof(v), "%d", p->tx_power_dbm); break;
      case SI_BRIGHT:  snprintf(v, sizeof(v), "%d%%", (ui.set.brightness * 10 + 127) / 255 * 10); break;
      case SI_KBLIGHT: if (ui.set.kb_light) snprintf(v, sizeof(v), "%d%%", ui.set.kb_light * 25); else strcpy(v, "off"); break;
      case SI_TIMEOUT: if (ui.set.timeout_s) snprintf(v, sizeof(v), "%d", ui.set.timeout_s); else strcpy(v, "never"); break;
      case SI_TZ:
        if (ui.set.tz_zone) snprintf(v, sizeof(v), "%s  >", Tz::name(ui.set.tz_zone - 1));
        else snprintf(v, sizeof(v), "UTC%+d  >", ui.set.tz_offset);
        break;
      case SI_SOSEN:   strcpy(v, ui.set.sos_disabled ? "off" : "on"); break;
      case SI_SOSALERT: strcpy(v, Sos::cfg.alerts ? "on" : "off"); break;
      case SI_SOSFMT:  strcpy(v, Sos::cfg.format == Sos::FMT_MECP ? "MECP + text" : "MeshDeck"); break;
      case SI_SOSSTOP: if (Sos::cfg.auto_stop) snprintf(v, sizeof(v), "after %d sends", Sos::cfg.auto_stop); else strcpy(v, "never"); break;
      case SI_ADVMOVE: if (ui.set.adv_move_10m) snprintf(v, sizeof(v), "%dm", ui.set.adv_move_10m * 10); else strcpy(v, "off"); break;
      case SI_PWRSAVE: strcpy(v, (ui.set.ui_flags & UIF_PWRSAVE) ? "on" : "off"); break;
      case SI_BATTERY: {
        int h10 = BattLog::hoursLeftX10(), bp = ui.batteryPercent();
        if (ui.batteryCharging()) strcpy(v, "USB  >");
        else if (h10 >= 0 && h10 < 999) snprintf(v, sizeof(v), "%d%%  ~%dh left  >", bp, (h10 + 5) / 10);
        else if (bp >= 0) snprintf(v, sizeof(v), "%d%%  >", bp);
        else strcpy(v, ">");
        break;
      }
      case SI_BIGTEXT: strcpy(v, (ui.set.ui_flags & UIF_BIGTEXT) ? "on" : "off"); break;
      case SI_CLEARMSG: strcpy(v, ">"); break;
      case SI_CLEARCONTACTS: strcpy(v, ">"); break;
      case SI_ALWAYS:  strcpy(v, ui.set.always_on ? "on" : "off"); break;
      case SI_LOCK: {
        uint8_t m = ui.lock() ? ui.lock()->mode() : LOCK_OFF;
        strcpy(v, m == LOCK_PIN ? "on with PIN" : m == LOCK_ON ? "on, no PIN" : "off");
        break;
      }
      case SI_LOCKPIN: strcpy(v, ui.lock() && ui.lock()->hasPin() ? "set  >" : "not set  >"); break;
      case SI_SOUND:   strcpy(v, ui.set.sounds ? "on" : "off"); break;
      case SI_VOL:     snprintf(v, sizeof(v), "%d/10", ui.set.volume); break;
      case SI_QUIET:   strcpy(v, Notify::cfg.quiet_now ? "on" : Notify::inQuietHours(ui) ? "off (quiet hours)" : "off"); break;
      case SI_NOTIFY:  strcpy(v, ">"); break;
      case SI_DISPLAY: snprintf(v, sizeof(v), "%s, %s  >", Theme::name(Display::cfg.theme), Display::sizeName(Display::cfg.txt)); break;
      case SI_FLIP:    strcpy(v, ui.set.flip ? "yes" : "no"); break;
      case SI_TOUCHMAP: snprintf(v, sizeof(v), "%c", 'A' + ui.set.touch_map); break;
      case SI_TBSPEED:  snprintf(v, sizeof(v), "%d/5", ui.set.tb_speed); break;
      case SI_ADVINT:   if (ui.set.adv_interval_min) snprintf(v, sizeof(v), "%d", ui.set.adv_interval_min); else strcpy(v, "off"); break;
      case SI_PRESET:   strcpy(v, ">"); break;
      case SI_GPS:
        if (gpsCycleMode(p)) snprintf(v, sizeof(v), "every %lu min", (unsigned long)(p->gps_interval / 60));
        else strcpy(v, p->gps_enabled ? "on" : "off");
        break;
      case SI_GPSINFO: strcpy(v, ">"); break;
      case SI_WIFISSID: ellipsize(v, 18, ui.wifiSsid()[0] ? ui.wifiSsid() : "(not set)"); break;
      case SI_WIFIPASS: strcpy(v, ui.wifiPass()[0] ? "****" : "(none)"); break;
      case SI_FINDCODE: strcpy(v, Find::cfg.code[0] ? "****" : "off"); break;
      case SI_WIFI: { int ws = ui.wifiState(); strcpy(v, ws == 2 ? "connected" : ws == 1 ? "connecting" : "off"); break; }
      case SI_DLMAP:   strcpy(v, ">"); break;
      case SI_SDPREP:  strcpy(v, ">"); break;
      case SI_LOCPOL:  strcpy(v, p->advert_loc_policy ? "yes" : "no"); break;
      case SI_MANLAT:  snprintf(v, sizeof(v), "%.5f", ui.set.man_lat / 1000000.0); break;
      case SI_MANLON:  snprintf(v, sizeof(v), "%.5f", ui.set.man_lon / 1000000.0); break;
      case SI_AUTOADD: strcpy(v, (p->manual_add_contacts & 1) ? "manual" : "auto"); break;
      case SI_CTCLEAN: if (ui.cprefs.cleanDays()) snprintf(v, sizeof(v), "%u days", (unsigned)ui.cprefs.cleanDays()); else strcpy(v, "off"); break;
      case SI_TELBASE: case SI_TELLOC: case SI_TELENV: strcpy(v, telemModeName(*telemMode(p, i))); break;
      case SI_DMRETRY: if (ui.dmRetries()) snprintf(v, sizeof(v), "%u", (unsigned)ui.dmRetries()); else strcpy(v, "off"); break;
      case SI_ROOMTRIES: snprintf(v, sizeof(v), "%d", ui.autoLoginMaxTries()); break;
      case SI_SDMAPS:  snprintf(v, sizeof(v), "%d loaded  >", ui.sdmaps.count()); break;
      case SI_ADVERT: case SI_ADVERTF: case SI_SDUPDATE: case SI_BACKUP: case SI_RESTORE: strcpy(v, ">"); break;
      case SI_ABOUT:   snprintf(v, sizeof(v), "v%s", MESHDECK_VERSION); break;
    }

    if (_editing && fi == _sel) {
      _edit[_elen] = 0;
      const int ey = vy - 4;               // edit box (1x text) on the value line
      c.fillRect(SCREEN_W - 130, ey, 126, 16, C_BG);
      c.drawRect(SCREEN_W - 130, ey, 126, 16, C_ACCENT);
      c.setTextColor(C_YELLOW);
      c.setCursor(SCREEN_W - 124, ey + 4);
      c.print(_edit);
      c.fillRect(SCREEN_W - 124 + _elen * 6 + 1, ey + 3, 2, 10, C_ACCENT);
      if (ui.symShift()) {          // number/symbol layer active
        c.setTextColor(C_CYAN);
        c.setCursor(SCREEN_W - 26, ey + 4);
        c.print("123");
      }
    } else {
      c.setTextSize(vs);
      const int cw = 6 * vs;
      int vx = SCREEN_W - 8 - strlen(v) * cw;
      if (sel && isStepItem(i)) {
        // "<" and ">" mark the tap zones; drawn only if they clear the label
        // and the (shifted) value text
        const int lx = S_VAL_X + 4, rx = SCREEN_W - 8 - cw;
        int svx = rx - cw - strlen(v) * cw;
        if ((two || 8 + (int)strlen(LABELS[i]) * 6 + 4 <= lx) && svx >= lx + 2 * cw) {
          c.setTextColor(C_FG_DIM);
          c.setCursor(lx, vy);
          c.print("<");
          c.setCursor(rx, vy);
          c.print(">");
          vx = svx;
        }
      }
      c.setTextColor(sel ? C_ACCENT : C_FG_FAINT);
      c.setCursor(vx, vy);
      c.print(v);
      c.setTextSize(1);
    }
  }

  // hint bar
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, SCREEN_H - 10);
  int item = realItem();
  if (_editing) {
    c.setTextColor(ui.symShift() ? C_CYAN : C_FG_FAINT);
    c.print(ui.symShift() ? "123 mode (ball=letters)  enter=apply"
                          : "roll ball for 123/symbols  enter=apply");
  }
  else if (item == SI_TBSPEED) {
    // live input test: roll the ball, click it, press keys - watch this update
    bool btn, touch; int px, py; uint8_t key;
    ui.hw.inputDebug(btn, px, py, key, touch);
    c.setTextColor(btn ? C_GREEN : C_FG_FAINT);
    char dbg[64];
    snprintf(dbg, sizeof(dbg), "click:%s ball:%d,%d key:%d(%c) kb:%s touch:%s",
             btn ? "DOWN" : "up", px, py, key, (key >= 32 && key < 127) ? key : '.',
             ui.hw.hasKeyboard() ? "Y" : "N", touch ? "Y" : "N");
    c.print(dbg);
  }
  else if (item == SI_PATHMODE) c.print("L/R=change  must match your local mesh");
  else if (item == SI_TZ) c.print(ui.set.tz_zone ? "enter=choose a zone" : "enter=choose a zone  L/R=offset");
  else if (item == SI_LOCK) c.print("L/R=off / no PIN / with PIN  0 on Home locks");
  else if (item == SI_LOCKPIN) c.print("enter=set a 4-digit PIN (turns PIN lock on)");
  else if (item >= 0 && isTelemItem(item)) {
    // MeshCore only answers when battery may be read, so the others depend on it
    if (item != SI_TELBASE && ui.prefs && ui.prefs->telemetry_mode_base == TELEM_MODE_DENY)
      c.print("Battery is 'no one', so nothing is sent");
    else
      c.print("picked = Contacts > Telemetry, b/p/s keys");
  }
  else if (item == SI_DMRETRY) c.print("L/R=change  resend a DM that gets no ACK");
  else if (item == SI_CTCLEAN) c.print("checks every 6 h; keeps favourites, nicknames");
  else if (item == SI_QUIET) c.print("no message sounds/wake until off; SOS sounds");
  else if (item == SI_NOTIFY) c.print("mentions, tones, wake, quiet hours");
  else if (item == SI_DISPLAY) c.print("Sunlight / Night theme, Large / Huge text");
  else if (item == SI_SOSALERT) c.print("alarm + full screen for an incoming SOS");
  else if (item == SI_FINDCODE) c.print("DM this word to sound an alarm; blank=off");
  else if (item == SI_SOSFMT) c.print("MECP: codes MECP apps read, then the text");
  else if (item == SI_SOSSTOP) c.print("L/R=change  beacon sends every 2 min");
  else if (_touch_hint) {
    if (item >= 0 && isTextItem(item)) c.print("tap again=edit  drag=scroll");
    else if (item >= 0 && isStepItem(item)) c.print("tap < or > to change  drag=scroll");
    else c.print("tap again=select  drag=scroll");
  }
  else if (item >= 0 && isTextItem(item)) c.print("type=filter  enter=edit");
  else c.print("type=filter  L/R=change  enter=action");
}

void SettingsScreen::adjust(int dir) {
  int item = realItem();
  if (item < 0) return;
  NodePrefs* p = ui.prefs;
  bool radio = false;
  switch (item) {
    case SI_SF:    p->sf = constrain(p->sf + dir, 7, 12); radio = true; break;
    case SI_CR:    p->cr = constrain(p->cr + dir, 5, 8); radio = true; break;
    case SI_PATHMODE: p->path_hash_mode = constrain(p->path_hash_mode + dir, 0, 2); break;
    case SI_POWER: p->tx_power_dbm = constrain(p->tx_power_dbm + dir, 1, 22); radio = true; break;
    case SI_BW: {
      static const float BWS[] = { 62.5f, 125.0f, 250.0f, 500.0f };
      int bi = 0;
      for (int i = 0; i < 4; i++) if (fabsf(p->bw - BWS[i]) < 0.1f) bi = i;
      bi = constrain(bi + dir, 0, 3);
      p->bw = BWS[bi];
      radio = true;
      break;
    }
    case SI_BRIGHT: {
      // Step in clean 10% steps (10% is the 30 minimum). The old +25 steps
      // from 30 showed as 11%, 21%, 31%, 41%, 50%... because of rounding.
      int tenth = (ui.set.brightness * 10 + 127) / 255 + dir;
      tenth = constrain(tenth, 1, 10);
      ui.set.brightness = tenth == 1 ? 30 : (tenth * 255 + 5) / 10;
      ui.hw.setBacklight(ui.set.brightness);
      break;
    }
    case SI_KBLIGHT:
      ui.set.kb_light = constrain(ui.set.kb_light + dir, 0, KBL_LEVELS - 1);
      ui.hw.setKbLight(kbLightDuty(ui.set.kb_light));
      break;
    case SI_TIMEOUT: {
      static const uint16_t TOS[] = { 0, 15, 30, 60, 120, 300 };
      int ti = 0;
      for (int i = 0; i < 6; i++) if (ui.set.timeout_s == TOS[i]) ti = i;
      ti = constrain(ti + dir, 0, 5);
      ui.set.timeout_s = TOS[ti];
      break;
    }
    case SI_TZ:     // L/R still steps a custom offset; named zones are picked with Enter
      if (ui.set.tz_zone == 0) ui.set.tz_offset = constrain(ui.set.tz_offset + dir, -12, 14);
      break;
    case SI_SOSEN:  ui.set.sos_disabled = !ui.set.sos_disabled; break;
    case SI_SOSALERT:               // own file (/sos.cfg), not DeckSettings / prefs
      Sos::cfg.alerts = !Sos::cfg.alerts;
      Sos::saveCfg();
      return;
    case SI_SOSFMT:                 // next beacon started uses it
      Sos::cfg.format = Sos::cfg.format == Sos::FMT_MECP ? Sos::FMT_MESHDECK : Sos::FMT_MECP;
      Sos::saveCfg();
      return;
    case SI_SOSSTOP: {
      static const uint8_t ST[] = { 0, 5, 10, 20 };
      int si = 0;
      for (int i = 0; i < 4; i++) if (Sos::cfg.auto_stop == ST[i]) si = i;
      si = constrain(si + dir, 0, 3);
      Sos::cfg.auto_stop = ST[si];
      Sos::saveCfg();
      return;
    }
    case SI_ADVMOVE: {
      static const uint8_t MVS[] = { 0, 3, 5, 10, 15, 25 };   // units of 10 m
      int ii = 0;
      for (int i = 0; i < 6; i++) if (ui.set.adv_move_10m == MVS[i]) ii = i;
      ii = constrain(ii + dir, 0, 5);
      ui.set.adv_move_10m = MVS[ii];
      break;
    }
    case SI_PWRSAVE: ui.set.ui_flags ^= UIF_PWRSAVE; break;
    case SI_BIGTEXT: ui.set.ui_flags ^= UIF_BIGTEXT; break;
    case SI_ALWAYS: ui.set.always_on = !ui.set.always_on; break;
    case SI_LOCK:   // own file (/lock.cfg): nothing in DeckSettings/NodePrefs to save
      if (LockScreen* lk = ui.lock()) {
        const uint8_t before = lk->mode();
        lk->setMode((uint8_t)((before + (dir > 0 ? 1 : 2)) % 3));
        // say what the choice means: "on" alone is easy to read as "PIN on"
        // (a PIN still to be set opens its keypad instead, so no toast then)
        if (lk->mode() != before)
          ui.toast(lk->mode() == LOCK_PIN ? "Lock on: the PIN is needed to unlock"
                   : lk->mode() == LOCK_ON ? "Lock on, no PIN: a click unlocks"
                                           : "Lock screen off", C_CYAN);
      }
      return;
    case SI_QUIET:                  // own file (/notify.cfg), not DeckSettings
      Notify::cfg.quiet_now = !Notify::cfg.quiet_now;
      Notify::saveCfg();
      ui.toast(Notify::cfg.quiet_now ? "Quiet: no message sounds until turned off" : "Quiet now off",
               Notify::cfg.quiet_now ? C_PURPLE : C_FG_DIM);
      return;
    case SI_SOUND:  ui.set.sounds = !ui.set.sounds; ui.hw.setSound(ui.set.sounds, ui.set.volume); break;
    case SI_VOL:
      ui.set.volume = constrain(ui.set.volume + dir, 0, 10);
      ui.hw.setSound(ui.set.sounds, ui.set.volume);
      if (dir > 0) ui.hw.beep(1319, 50);
      break;
    case SI_FLIP:
      ui.set.flip = !ui.set.flip;
      ui.hw.setRotationFlip(ui.set.flip);
      break;
    case SI_TOUCHMAP:
      ui.set.touch_map = (ui.set.touch_map + (dir > 0 ? 1 : 3)) & 3;
      ui.hw.setTouchMap(ui.set.touch_map);
      ui.toast("Tap the screen to test");
      break;
    case SI_TBSPEED:
      ui.set.tb_speed = constrain(ui.set.tb_speed + dir, 1, 5);
      ui.hw.setTrackballStep(6 - ui.set.tb_speed);
      break;
    case SI_ADVINT: {
      static const uint8_t IVS[] = { 0, 5, 15, 30, 60 };
      int ii = 0;
      for (int i = 0; i < 5; i++) if (ui.set.adv_interval_min == IVS[i]) ii = i;
      ii = constrain(ii + dir, 0, 4);
      ui.set.adv_interval_min = IVS[ii];
      break;
    }
    case SI_GPS: {
      // off -> on (always) -> every 5 / 15 / 30 / 60 min -> off (power saving #30)
      static const uint8_t GMS[] = { 0, 0, 5, 15, 30, 60 };   // [0]=off, [1]=on
      int gi = 0;
      if (p->gps_enabled) {
        gi = 1;
        if (gpsCycleMode(p))
          for (int i = 2; i < 6; i++) if (p->gps_interval >= (uint32_t)GMS[i] * 60) gi = i;
      }
      gi = (gi + (dir > 0 ? 1 : 5)) % 6;
      if (gi == 0) {
        p->gps_enabled = 0;
      } else {
        p->gps_enabled = 1;
        if (gi == 1) {
          if (p->gps_interval == 0 || p->gps_interval >= GPS_CYCLE_MIN_SECS) p->gps_interval = 5;
        } else {
          p->gps_interval = (uint32_t)GMS[gi] * 60;
        }
      }
      ui.mesh->applyGpsPrefs();
      ui.mesh->savePrefs();
      if (gi >= 2) {
        char t[48];
        snprintf(t, sizeof(t), "GPS fix every %d min, sleeps between", GMS[gi]);
        ui.toast(t);
      } else {
        ui.toast(gi ? "GPS on - needs a connected module" : "GPS off");
      }
      break;
    }
    case SI_LOCPOL: p->advert_loc_policy = p->advert_loc_policy ? 0 : 1; break;
    case SI_AUTOADD: p->manual_add_contacts ^= 1; break;
    case SI_TELBASE: case SI_TELLOC: case SI_TELENV: {
      // no one -> picked contacts -> everyone, wrapping (Enter steps forward)
      uint8_t* m = telemMode(p, item);
      int v = (*m <= TELEM_MODE_ALLOW_ALL) ? *m : TELEM_MODE_DENY;
      *m = (uint8_t)((v + (dir > 0 ? 1 : 2)) % 3);
      break;
    }
    case SI_CTCLEAN: {      // off / 30 / 60 / 90 days, wraps; saved in /ctprefs.cfg
      static const uint8_t DAYS[] = { 0, 30, 60, 90 };
      int i = 0;
      while (i < 4 && DAYS[i] != ui.cprefs.cleanDays()) i++;
      if (i >= 4) i = 0;
      i = (i + 4 + dir) % 4;
      ui.cprefs.setCleanDays(DAYS[i]);
      if (DAYS[i]) {
        const uint32_t now = ui.epochNow();
        char t[56];
        if (!ContactPrefs::clockOk(now)) snprintf(t, sizeof(t), "Waits until the clock is set");
        else {
          int n = ui.cprefs.staleCount(ui.mesh, now, DAYS[i]);
          snprintf(t, sizeof(t), "%d older now; first check in 10 min", n);
        }
        ui.toast(t, C_YELLOW);
      }
      return;
    }
    case SI_DMRETRY: {      // off / 1 / 2 / 3, wraps so Enter cycles; own file, not DeckSettings
      int n = ((int)ui.dmRetries() + dir + UITask::DM_RETRIES_MAX + 1) % (UITask::DM_RETRIES_MAX + 1);
      ui.setDmRetries((uint8_t)n);
      return;
    }
    case SI_ROOMTRIES: {
      int t = (int)ui.set.room_login_tries + dir;
      if (t < 1) t = 1;
      if (t > (int)UITask::AUTO_LOGIN_TRIES_MAX) t = UITask::AUTO_LOGIN_TRIES_MAX;
      ui.set.room_login_tries = (uint8_t)t;
      break;
    }
    default: return;
  }
  if (radio) ui.mesh->applyRadioPrefs();
  ui.mesh->savePrefs();
  ui.saveSettings();
}

void SettingsScreen::select() {
  int item = realItem();
  if (item < 0) return;
  // Temporarily use item as selection for the switch body
  NodePrefs* p = ui.prefs;
  switch (item) {
    case SI_NAME:
      _editing = true;
      StrHelper::strncpy(_edit, p->node_name, sizeof(_edit));
      _elen = strlen(_edit);
      break;
    case SI_FREQ:
      _editing = true;
      snprintf(_edit, sizeof(_edit), "%s", StrHelper::ftoa3(p->freq));
      _elen = strlen(_edit);
      break;
    case SI_MANLAT:
      _editing = true;
      snprintf(_edit, sizeof(_edit), "%.5f", ui.set.man_lat / 1000000.0);
      _elen = strlen(_edit);
      break;
    case SI_MANLON:
      _editing = true;
      snprintf(_edit, sizeof(_edit), "%.5f", ui.set.man_lon / 1000000.0);
      _elen = strlen(_edit);
      break;
    case SI_PRESET:
      ui.go(SCR_ONBOARD);
      break;
    case SI_CLEARMSG: {
      // wipes every chat tab: ask by needing a second press within 4 s
      static uint32_t armed = 0;
      if (!armed || millis() - armed > 4000) {
        armed = millis() ? millis() : 1;
        ui.toast("Deletes ALL chats - press again to confirm", C_YELLOW);
        break;
      }
      armed = 0;
      ui.store.clearAll();
      ui.reacts.clearAll();
      ui.toast("Message history cleared", C_YELLOW);
      break;
    }
    case SI_CLEARCONTACTS: {
      if (!ui.mesh) break;
      int n = ui.mesh->getNumContacts();
      int removed = 0;
      // Walk backwards so indices stay valid while deleting
      for (int i = n - 1; i >= 0; i--) {
        ContactInfo ct;
        if (ui.mesh->getContactByIdx(i, ct)) {
          if (ui.mesh->removeContact(ct)) removed++;
        }
      }
      ui.mesh->saveContacts();
      char buf[40];
      snprintf(buf, sizeof(buf), "Deleted %d contacts", removed);
      ui.toast(buf, C_YELLOW);
      break;
    }
    case SI_WIFISSID:
      _editing = true;
      StrHelper::strncpy(_edit, ui.wifiSsid(), sizeof(_edit));
      _elen = strlen(_edit);
      break;
    case SI_WIFIPASS:
      _editing = true;
      StrHelper::strncpy(_edit, ui.wifiPass(), sizeof(_edit));
      _elen = strlen(_edit);
      break;
    case SI_FINDCODE:
      _editing = true;
      StrHelper::strncpy(_edit, Find::cfg.code, sizeof(_edit));
      _elen = strlen(_edit);
      break;
    case SI_WIFI:
      if (ui.wifiState() == 0) ui.wifiConnect(); else ui.wifiOff();
      break;
    case SI_GPSINFO:
      ui.go(SCR_GPS);
      break;
    case SI_TZ:
      ui.go(SCR_TZ);
      break;
    case SI_NOTIFY:
      ui.go(SCR_NOTIFY);
      break;
    case SI_DISPLAY:
      ui.go(SCR_DISPLAY);
      break;
    case SI_BATTERY:
      ui.go(SCR_BATTERY);
      break;
    case SI_LOCKPIN:
      if (ui.lock()) ui.lock()->startSetPin();
      break;
    case SI_DLMAP:
      ui.go(SCR_MAPDL);      // opens the region picker (fetches list over WiFi)
      break;
    case SI_SDPREP: {
      const char* err = ui.prepareSD();
      ui.toast(err ? err : "SD ready (/meshdeck-maps)", err ? C_RED : C_GREEN);
      break;
    }
    case SI_ADVERT:
      ui.mesh->advert();
      ui.toast("Zero-hop advert sent");
      break;
    case SI_ADVERTF:
      ui.mesh->advertFlood();
      ui.toast("Flood advert sent");
      break;
    case SI_SDMAPS:
      ui.reloadSDMaps();
      break;
    case SI_BACKUP:
      ui.go(SCR_BACKUP);     // asks first: the backup holds the private key
      break;
    case SI_RESTORE:
      ui.go(SCR_RESTORE);    // lists the backups; restoring asks twice
      break;
    case SI_SDUPDATE:
      ui.go(SCR_UPDATE);     // from a browser (WiFi) or the SD card
      break;
    case SI_ABOUT:
      ui.termLog(C_TERM_SYS, "MeshDeck v%s | MeshCore %s | built " FIRMWARE_BUILD_DATE, MESHDECK_VERSION, FIRMWARE_VERSION);
      ui.termLog(C_TERM_SYS, "License: MIT (MeshDeck) - see LICENSE / THIRD_PARTY.md");
#ifdef MESHDECK_BETA
      ui.termLog(C_TERM_SYS,
                 "Voice: Codec2 (LGPL-2.1) - firmware/codec2/COPYING");
#endif
      ui.toast("MeshDeck v" MESHDECK_VERSION " - see terminal");
      break;
    default:
      adjust(1);
      break;
  }
}

void SettingsScreen::applyEdit() {
  _edit[_elen] = 0;
  int item = realItem();
  NodePrefs* p = ui.prefs;
  switch (item) {
    case SI_NAME:
      if (_elen > 0) {
        StrHelper::strncpy(p->node_name, _edit, sizeof(p->node_name));
        ui.mesh->savePrefs();
        ui.toast("Name saved - advert to announce");
      }
      break;
    case SI_FREQ: {
      float f = atof(_edit);
      if (f > 100 && f < 1000) {
        p->freq = f;
        ui.mesh->applyRadioPrefs();
        ui.mesh->savePrefs();
        ui.toast("Frequency updated");
      } else ui.toast("Invalid frequency", C_RED);
      break;
    }
    case SI_MANLAT:   // same path as "Set my position here", so it survives a reboot
      ui.setManualPos(atof(_edit), ui.set.man_lon / 1000000.0);
      break;
    case SI_MANLON: {
      ui.setManualPos(ui.set.man_lat / 1000000.0, atof(_edit));
      break;
    }
    case SI_WIFISSID:
      StrHelper::strncpy(ui.wifiSsid(), _edit, 33);
      ui.saveWifi();
      ui.toast("WiFi network saved");
      break;
    case SI_WIFIPASS:
      StrHelper::strncpy(ui.wifiPass(), _edit, 65);
      ui.saveWifi();
      ui.toast("WiFi password saved");
      break;
    case SI_FINDCODE: {
      // trim spaces; blank turns Find by DM off, short words are refused
      char* w = _edit;
      while (*w == ' ') w++;
      int n = strlen(w);
      while (n && w[n - 1] == ' ') w[--n] = 0;
      if (n == 0) {
        Find::cfg.code[0] = 0;
        Find::saveCfg();
        ui.toast("Find by DM off", C_YELLOW);
      } else if (n < FIND_CODE_MIN) {
        ui.toast("Use 4 or more letters", C_RED);
      } else if (n >= FIND_CODE_LEN) {
        ui.toast("Too long (max 23)", C_RED);
      } else {
        StrHelper::strncpy(Find::cfg.code, w, sizeof(Find::cfg.code));
        Find::saveCfg();
        ui.toast("Find code word saved", C_GREEN);
      }
      break;
    }
  }
  _editing = false;
}

bool SettingsScreen::key(uint8_t k) {
  _touch_hint = false;
  if (_editing) {
    if (k == 0x0D) { applyEdit(); return true; }
    if (k == 0x08 || k == 0x7F) {   // backspace OR delete (T-Deck sends 0x7F)
      if (_elen > 0) _elen--;
      else _editing = false;
      return true;
    }
    if (k >= 32 && k < 127 && _elen < (int)sizeof(_edit) - 2) {
      _edit[_elen++] = k;
      return true;
    }
    return true;
  }
  if (k == 0x0D) { select(); return true; }
  // Backspace: trim filter, or leave screen if empty
  if (k == 0x08 || k == 0x7F) {
    if (_flen > 0) {
      _filter[--_flen] = 0;
      rebuildFilter();
      _armed = false;
      return true;
    }
    return false;  // empty filter -> back
  }
  if (k == 0x1B) {  // Esc clears filter
    if (_flen > 0) {
      _flen = 0;
      _filter[0] = 0;
      rebuildFilter();
      _armed = false;
      return true;
    }
    return false;
  }
  // Printable -> filter text (same as Contacts)
  if (k >= 32 && k < 127 && _flen < (int)sizeof(_filter) - 1) {
    _filter[_flen++] = (char)k;
    _filter[_flen] = 0;
    rebuildFilter();
    _armed = false;
    return true;
  }
  return false;
}

bool SettingsScreen::nav(NavEvent e) {
  _touch_hint = false;
  if (_editing) {
    if (e == NAV_SELECT) { applyEdit(); return true; }
    if (e == NAV_BACK) { _editing = false; return true; }
    // roll the trackball up/down to switch the number/symbol layer (guaranteed
    // to work even if the keyboard's Alt key doesn't): up = 123, down = letters
    if (e == NAV_UP   && !ui.symShift()) ui.toggleSym();
    if (e == NAV_DOWN &&  ui.symShift()) ui.toggleSym();
    return true;
  }
  rebuildFilter();
  switch (e) {
    case NAV_UP:    if (_sel > 0) _sel--; _armed = false; return true;
    case NAV_DOWN:  if (_sel < _fn - 1) _sel++; _armed = false; return true;
    case NAV_LEFT:  adjust(-1); return true;
    case NAV_RIGHT: adjust(1); return true;
    case NAV_SELECT: select(); return true;
    case NAV_BACK:
      if (_flen > 0) {
        _flen = 0;
        _filter[0] = 0;
        rebuildFilter();
        _armed = false;
        return true;
      }
      return false;
    default: return false;
  }
}

// Touch: drag up/down scrolls; a tap highlights a row and a second tap on the
// highlighted row acts on it (same as Enter). On a highlighted row that steps
// a value, the left/right third of the value column steps down/up instead.
bool SettingsScreen::touch(const TouchEvent& e) {
  if (_editing) return true;          // keep the row being edited selected
  _touch_hint = true;
  rebuildFilter();

  if (e.kind == TouchEvent::DRAG) {
    _dragged = true;
    _armed = false;                   // the highlight may move under the finger
    int maxTop = _fn - S_VIS;
    if (maxTop < 0) maxTop = 0;
    if (_top > maxTop) _top = maxTop;
    _drag_acc += e.dy;
    // finger up (dy < 0) shows rows further down the list
    while (_drag_acc <= -S_ROW_H && _top < maxTop) { _top++; _drag_acc += S_ROW_H; }
    while (_drag_acc >= S_ROW_H && _top > 0)       { _top--; _drag_acc -= S_ROW_H; }
    // keep the highlight on screen, or draw() would scroll back to it
    if (_sel < _top) _sel = _top;
    if (_sel > _top + S_VIS - 1) _sel = _top + S_VIS - 1;
    if (_sel > _fn - 1) _sel = _fn > 0 ? _fn - 1 : 0;
    return true;
  }
  if (e.kind == TouchEvent::RELEASE) {
    _dragged = false;
    _drag_acc = 0;
    return false;                     // let a right swipe still go back
  }
  if (e.kind != TouchEvent::TAP) return true;   // LONG / PINCH: nothing

  if (_dragged) {                     // a short drag can still end as a TAP
    _dragged = false;
    _drag_acc = 0;
    return true;
  }
  _drag_acc = 0;

  // status bar, filter bar, hint bar and empty space below the list: nothing
  if (e.y < S_TOP || e.y >= S_TOP + S_VIS * S_ROW_H) return true;
  int fi = _top + (e.y - S_TOP) / S_ROW_H;
  if (fi < 0 || fi >= _fn) return true;

  if (fi != _sel || !_armed) {        // first tap: highlight only
    _sel = fi;
    _armed = true;
    return true;
  }
  int item = realItem();
  if (item >= 0 && isStepItem(item) && e.x >= S_VAL_X) {
    if (e.x < S_VAL_X + S_VAL_THIRD)           { adjust(-1); return true; }
    if (e.x >= SCREEN_W - S_VAL_THIRD)         { adjust(1);  return true; }
  }
  select();
  return true;
}
