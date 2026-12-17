#include "AllScreens.h"
#include "BatteryLog.h"
#include "Notify.h"
#include "../MyMesh.h"

/*
 * Quick panel (#19): the settings people change most, on one screen.
 * Eight tiles (WiFi, Bluetooth, GPS, Sounds, Keyboard light, Advert, Power
 * saver, Settings) and Brightness / Volume sliders. Every control is the same
 * setting as in Settings and is saved the same way, so nothing new is stored
 * here (Bluetooth, which Settings doesn't have, lives in /bluetooth.cfg).
 *
 * Trackball: roll to move, click to toggle, left/right on a slider to adjust.
 * Touch: tap a tile, tap or drag a slider, swipe up to close.
 * Open it from its tile (Home / All apps), a swipe down from the top edge of
 * the screen, or QUICK_PANEL_KEY (see UITask::dispatchInput).
 */

enum QTile : int {
  QT_WIFI = 0, QT_BT, QT_GPS, QT_SOUND,
  QT_KBL, QT_ADVERT, QT_SAVER, QT_SETTINGS,
  QT_COUNT
};
#define QS_BRIGHT 8              // _sel values for the two sliders
#define QS_VOL    9

static const char* const TILE_LABEL[QT_COUNT] = {
  "WiFi", "Bluetooth", "GPS", "Sounds", "Kbd light", "Advert", "Saver", "Settings"
};

// tiles: 4 columns x 2 rows
#define QT_COLS  4
#define QT_X0    4
#define QT_Y0    (STATUS_H + 6)
#define QT_GAP   4
#define QT_W     ((SCREEN_W - 2 * QT_X0 - (QT_COLS - 1) * QT_GAP) / QT_COLS)   // 75
#define QT_H     40

// sliders
#define QS_Y_BRIGHT 126          // centre line of each slider row
#define QS_Y_VOL    152
#define QS_ROW_H    24           // touch band per row
#define QS_BAR_X0   82
#define QS_BAR_W    190
#define QS_STATUS_Y 180

static int tileX(int i) { return QT_X0 + (i % QT_COLS) * (QT_W + QT_GAP); }
static int tileY(int i) { return QT_Y0 + (i / QT_COLS) * (QT_H + QT_GAP); }

static int tileAt(int x, int y) {
  for (int i = 0; i < QT_COUNT; i++)
    if (x >= tileX(i) && x < tileX(i) + QT_W && y >= tileY(i) && y < tileY(i) + QT_H) return i;
  return -1;
}

static int sliderAt(int y) {
  if (abs(y - QS_Y_BRIGHT) < QS_ROW_H / 2) return QS_BRIGHT;
  if (abs(y - QS_Y_VOL) < QS_ROW_H / 2) return QS_VOL;
  return -1;
}

// slider steps: brightness 1..10 (tenths, 10% = the 30 minimum), volume 0..10
static int sliderMin(int which) { return which == QS_BRIGHT ? 1 : 0; }

static int valueAtX(int which, int x) {
  int lo = sliderMin(which), span = 10 - lo;
  int v = lo + ((x - QS_BAR_X0) * span + QS_BAR_W / 2) / QS_BAR_W;
  return constrain(v, lo, 10);
}

int QuickScreen::sliderValue(int which) const {
  if (which == QS_BRIGHT) return (ui.set.brightness * 10 + 127) / 255;   // same steps as Settings
  return ui.set.volume;
}

void QuickScreen::enter() {
  _drag = -1;
  _save_at = 0;
  if (_sel < 0 || _sel > QS_VOL) _sel = 0;
}

void QuickScreen::leave() {
  _drag = -1;
  flushSave();
}

void QuickScreen::tick1s() {
  if (_save_at && (int32_t)(millis() - _save_at) >= 0) flushSave();
  ui.requestDraw();              // WiFi / GPS / Bluetooth states change on their own
}

void QuickScreen::flushSave() {
  if (!_save_at) return;
  _save_at = 0;
  ui.saveSettings();
}

// Apply now; save now (touch release, tap) or a moment after the last step
// (trackball), so rolling across the slider doesn't write the file every step.
void QuickScreen::setSlider(int which, int value, bool save_now) {
  value = constrain(value, sliderMin(which), 10);
  if (which == QS_BRIGHT) {
    uint8_t b = value == 1 ? 30 : (value * 255 + 5) / 10;
    if (b != ui.set.brightness) {
      ui.set.brightness = b;
      ui.hw.setBacklight(b);
      _save_at = millis() + 1500;
    }
  } else {
    if (value != ui.set.volume) {
      ui.set.volume = (uint8_t)value;
      ui.hw.setSound(ui.set.sounds != 0, ui.set.volume);
      _save_at = millis() + 1500;
    }
  }
  if (save_now) flushSave();
}

void QuickScreen::activate(int t) {
  NodePrefs* p = ui.prefs;
  switch (t) {
    case QT_WIFI:
      if (!ui.wifiSsid()[0]) { ui.go(SCR_WIFI); break; }      // nothing to connect to yet
      if (ui.wifiState() == 0) ui.wifiConnect(); else ui.wifiOff();   // both save /wifi.cfg
      break;
    case QT_BT:
      ui.setBluetooth(!ui.bluetoothOn());
      break;
    case QT_GPS:                 // same as Settings > GPS module
      if (!p || !ui.mesh) break;
      p->gps_enabled = p->gps_enabled ? 0 : 1;
      if (p->gps_enabled && p->gps_interval == 0) p->gps_interval = 5;
      ui.mesh->applyGpsPrefs();
      ui.mesh->savePrefs();
      ui.toast(p->gps_enabled ? "GPS on" : "GPS off", p->gps_enabled ? C_GREEN : C_YELLOW);
      break;
    case QT_SOUND:
      ui.set.sounds = !ui.set.sounds;
      ui.hw.setSound(ui.set.sounds != 0, ui.set.volume);
      _save_at = 0;
      ui.saveSettings();
      if (ui.set.sounds) ui.hw.beep(1319, 50);
      break;
    case QT_KBL:                 // cycles off, 25, 50, 75, 100 %
      ui.set.kb_light = (ui.set.kb_light + 1) % KBL_LEVELS;
      ui.hw.setKbLight(kbLightDuty(ui.set.kb_light));
      _save_at = 0;
      ui.saveSettings();
      break;
    case QT_ADVERT:
      if (!ui.mesh) break;
      if (ui.mesh->advert()) {
        ui.toast("Advert sent (nearby, zero-hop)", C_CYAN);
        ui.termLog(C_TERM_TX, "advert (zero-hop) from Quick panel");
      } else {
        ui.toast("Advert not sent", C_RED);
      }
      break;
    case QT_SAVER:
      ui.set.ui_flags ^= UIF_PWRSAVE;
      _save_at = 0;
      ui.saveSettings();
      ui.toast((ui.set.ui_flags & UIF_PWRSAVE) ? "Power saver on" : "Power saver off",
               (ui.set.ui_flags & UIF_PWRSAVE) ? C_CYAN : C_FG_DIM);
      break;
    case QT_SETTINGS:
      ui.go(SCR_SETTINGS);
      break;
  }
  ui.requestDraw();
}

// what a tile shows under its name; on = draw it "lit"
static void tileState(UITask& ui, int t, char* v, size_t n, uint16_t& col, bool& on) {
  on = false;
  col = C_FG_DIM;
  switch (t) {
    case QT_WIFI: {
      int ws = ui.wifiState();
      if (!ui.wifiSsid()[0])  { snprintf(v, n, "set up >"); }
      else if (ws == 2)       { ellipsize(v, n < 13 ? n : 13, ui.wifiSsid())   /* 12 chars fit a tile */; col = C_GREEN; on = true; }
      else if (ws == 1)       { snprintf(v, n, "connecting"); col = C_YELLOW; on = true; }
      else                    { snprintf(v, n, "Off"); }
      break;
    }
    case QT_BT:
      if (!ui.bluetoothOn())         snprintf(v, n, "Off");
      else if (ui.bluetoothLinked()) { snprintf(v, n, "App linked"); col = C_GREEN; on = true; }
      else                           { snprintf(v, n, "On"); col = C_GREEN; on = true; }
      break;
    case QT_GPS:
      switch (ui.gpsState()) {
        case UITask::GPS_FIX:       snprintf(v, n, "Fix"); col = C_GREEN; on = true; break;
        case UITask::GPS_SEARCHING: snprintf(v, n, "Searching"); col = C_YELLOW; on = true; break;
        case UITask::GPS_LOST:      snprintf(v, n, "Fix lost"); col = C_YELLOW; on = true; break;
        case UITask::GPS_NO_MODULE: snprintf(v, n, "No module"); col = C_YELLOW; on = true; break;
        default:                    snprintf(v, n, "Off"); break;
      }
      break;
    case QT_SOUND:
      if (!ui.set.sounds)         snprintf(v, n, "Off");
      else if (!ui.set.volume)    { snprintf(v, n, "On, vol 0"); col = C_YELLOW; on = true; }
      else if (Notify::quietActive(ui)) { snprintf(v, n, "On, quiet"); col = C_PURPLE; on = true; }
      else                        { snprintf(v, n, "On"); col = C_GREEN; on = true; }
      break;
    case QT_KBL:
      if (ui.set.kb_light) { snprintf(v, n, "%d%%", ui.set.kb_light * 25); col = C_YELLOW; on = true; }
      else snprintf(v, n, "Off");
      break;
    case QT_ADVERT:   snprintf(v, n, "send"); col = C_ACCENT; break;
    case QT_SAVER:
      if (ui.set.ui_flags & UIF_PWRSAVE) { snprintf(v, n, "On"); col = C_CYAN; on = true; }
      else snprintf(v, n, "Off");
      break;
    case QT_SETTINGS: snprintf(v, n, "all >"); col = C_ACCENT; break;
    default: v[0] = 0; break;
  }
}

static void centerText(GFXcanvas16& c, int x, int w, int y, const char* s) {
  c.setCursor(x + (w - (int)strlen(s) * 6) / 2, y);
  c.print(s);
}

void QuickScreen::draw() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Quick panel");
  c.setTextSize(1);

  // ---- tiles ----
  for (int t = 0; t < QT_COUNT; t++) {
    int x = tileX(t), y = tileY(t);
    char v[16];
    uint16_t col;
    bool on;
    tileState(ui, t, v, sizeof(v), col, on);
    bool sel = _sel == t;
    c.fillRoundRect(x, y, QT_W, QT_H, 5, on ? C_ACCENT_DK : C_BG_ALT);
    if (sel) {
      c.drawRoundRect(x, y, QT_W, QT_H, 5, C_ACCENT);
      c.drawRoundRect(x + 1, y + 1, QT_W - 2, QT_H - 2, 4, C_ACCENT);
    }
    c.setTextColor(sel || on ? C_FG : C_FG_DIM);
    centerText(c, x, QT_W, y + 9, TILE_LABEL[t]);
    c.setTextColor(col);
    centerText(c, x, QT_W, y + 24, v);
  }

  // ---- sliders ----
  static const char* const SL_LABEL[2] = { "Brightness", "Volume" };
  for (int s = 0; s < 2; s++) {
    int which = s == 0 ? QS_BRIGHT : QS_VOL;
    int cy = s == 0 ? QS_Y_BRIGHT : QS_Y_VOL;
    bool sel = _sel == which;
    if (sel) c.fillRoundRect(2, cy - QS_ROW_H / 2 + 1, SCREEN_W - 4, QS_ROW_H - 2, 4, C_BG_RAISED);
    c.setTextColor(sel ? C_FG : C_FG_DIM);
    c.setCursor(8, cy - 4);
    c.print(SL_LABEL[s]);

    int val = sliderValue(which), lo = sliderMin(which);
    int fill = (val - lo) * QS_BAR_W / (10 - lo);
    c.fillRoundRect(QS_BAR_X0, cy - 2, QS_BAR_W, 5, 2, C_FG_FAINT);
    if (fill > 0) c.fillRoundRect(QS_BAR_X0, cy - 2, fill, 5, 2, C_ACCENT);
    c.fillCircle(QS_BAR_X0 + fill, cy, 6, sel ? C_FG : C_FG_DIM);
    if (sel) c.drawCircle(QS_BAR_X0 + fill, cy, 6, C_ACCENT);

    char pv[8];
    bool muted = which == QS_VOL && !ui.set.sounds;
    if (muted) snprintf(pv, sizeof(pv), "muted");
    else snprintf(pv, sizeof(pv), "%d%%", val * 10);
    c.setTextColor(muted ? C_FG_FAINT : (sel ? C_ACCENT : C_FG_DIM));
    c.setCursor(SCREEN_W - 6 - (int)strlen(pv) * 6, cy - 4);
    c.print(pv);
  }

  // ---- one status line: battery, contacts, noise ----
  {
    char bat[24] = "";
    if (ui.batteryCharging()) snprintf(bat, sizeof(bat), "USB power");
    else {
      int pct = ui.batteryPercent();
      int h10 = BattLog::hoursLeftX10();
      if (pct >= 0 && h10 >= 0 && h10 < 999) snprintf(bat, sizeof(bat), "%d%% ~%dh left", pct, (h10 + 5) / 10);
      else if (pct >= 0) snprintf(bat, sizeof(bat), "%d%%", pct);
      else snprintf(bat, sizeof(bat), "battery --");
    }
    int nc = ui.mesh ? ui.mesh->getNumContacts() : 0;
    char line[64];
    snprintf(line, sizeof(line), "%s - %d contacts - noise %d dBm", bat, nc, ui.lastNoise());
    c.setTextColor(C_FG_DIM);
    c.setCursor(8, QS_STATUS_Y);
    c.print(line);
  }

  // ---- hint ----
  const char* hint;
  if (_sel == QS_BRIGHT || _sel == QS_VOL) hint = "left/right=adjust  up/down=move  back";
  else if (_sel == QT_ADVERT)   hint = "enter=send a zero-hop advert  back";
  else if (_sel == QT_SETTINGS) hint = "enter=open Settings  back";
  else if (_sel == QT_KBL)      hint = "enter=next level  back";
  else                          hint = "arrows=move  enter=toggle  back";
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, SCREEN_H - 11);
  c.print(hint);
}

bool QuickScreen::key(uint8_t k) {
  if (k == 0x0D) {
    if (_sel < QT_COUNT) activate(_sel);
    return true;
  }
  return false;                  // i/j/k/l + space fall back to nav; backspace = back
}

bool QuickScreen::nav(NavEvent e) {
  if (_sel < QT_COUNT) {
    int row = _sel / QT_COLS, col = _sel % QT_COLS;
    switch (e) {
      case NAV_UP:     if (row > 0) _sel -= QT_COLS; return true;
      case NAV_DOWN:
        if (_sel + QT_COLS < QT_COUNT) _sel += QT_COLS;
        else { _col = col; _sel = QS_BRIGHT; }
        return true;
      case NAV_LEFT:   if (col > 0) _sel--; return true;
      case NAV_RIGHT:  if (col < QT_COLS - 1 && _sel + 1 < QT_COUNT) _sel++; return true;
      case NAV_SELECT: activate(_sel); return true;
      default:         return false;   // BACK
    }
  }
  switch (e) {
    case NAV_UP:
      if (_sel == QS_VOL) _sel = QS_BRIGHT;
      else {                     // back to the last tile row, same column
        _sel = ((QT_COUNT - 1) / QT_COLS) * QT_COLS + _col;
        if (_sel >= QT_COUNT) _sel = QT_COUNT - 1;
      }
      return true;
    case NAV_DOWN:   if (_sel == QS_BRIGHT) _sel = QS_VOL; return true;
    case NAV_LEFT:
    case NAV_RIGHT: {
      int before = sliderValue(_sel);
      setSlider(_sel, before + (e == NAV_RIGHT ? 1 : -1), false);
      if (_sel == QS_VOL && sliderValue(_sel) != before) ui.hw.beep(1319, 50);   // hear the level (honours Sounds)
      return true;
    }
    case NAV_SELECT: return true;
    default:         return false;   // BACK
  }
}

bool QuickScreen::touch(const TouchEvent& e) {
  if (e.kind == TouchEvent::DRAG) {
    // a drag that began on a slider row moves that slider
    if (_drag < 0) _drag = sliderAt(ui.hw.touchStartY());
    if (_drag < 0) return false;
    _sel = _drag;
    setSlider(_drag, valueAtX(_drag, e.x), false);
    return true;
  }
  if (e.kind == TouchEvent::RELEASE) {
    if (_drag >= 0) {
      int d = _drag;
      _drag = -1;
      setSlider(d, valueAtX(d, e.x), true);
      if (d == QS_VOL) ui.hw.beep(1319, 50);
      return true;
    }
    if (e.dy < -60 && abs(e.dx) < -e.dy) { ui.back(); return true; }   // swipe up closes
    return false;                // swipe right = back still works
  }
  if (e.kind == TouchEvent::TAP) {
    int t = tileAt(e.x, e.y);
    if (t >= 0) { _sel = t; activate(t); return true; }
    int s = sliderAt(e.y);
    if (s >= 0 && e.x >= QS_BAR_X0 - 12 && e.x <= QS_BAR_X0 + QS_BAR_W + 12) {
      _sel = s;
      setSlider(s, valueAtX(s, e.x), true);
      if (s == QS_VOL) ui.hw.beep(1319, 50);
      return true;
    }
    return true;
  }
  return false;
}
