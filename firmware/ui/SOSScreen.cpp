#include "AllScreens.h"
#include "../MyMesh.h"
#include "SosAlerts.h"

/*
 * SOS beacon screen.
 *
 *   Idle    a short form: Where (my position, or any map pin), Send to (any
 *           channel; public ones are marked), the exact message, and a Start
 *           button. Only the Start button starts a beacon.
 *   Active  the whole screen is red; any press stops the beacon.
 *
 * Both kinds of SOS use the same beacon in UITask: it repeats every 2 minutes
 * on the chosen channel until stopped. "SOS at this pin..." in the Pins screen
 * opens this screen with Where already set to that pin. (#25 phase 3)
 *
 * "Received" lists the SOS alerts that came in from others (SosAlerts.h).
 */

#define SO_ROW_X    8
#define SO_ROW_W    (SCREEN_W - 16)
#define SO_ROW_H    26
#define SO_WHERE_Y  (STATUS_H + 44)
#define SO_CHAN_Y   (SO_WHERE_Y + SO_ROW_H + 4)
#define SO_ALERT_Y  (SO_CHAN_Y + SO_ROW_H + 30)
#define SO_BTN_H    32
#define SO_BTN_Y    (SCREEN_H - 14 - SO_BTN_H - 4)
#define SO_LIST_TOP (STATUS_H + 24)
#define SO_LIST_RH  22
#define SO_FOOT     14

enum { F_WHERE = 0, F_CHAN, F_ALERTS, F_START, F_N };

static bool isBackKey(uint8_t k) { return k == 0x1B || k == 0x08 || k == 0x7F || k == '`'; }

static bool inRow(int x, int y, int ry, int rh) {
  return x >= SO_ROW_X && x < SO_ROW_X + SO_ROW_W && y >= ry && y < ry + rh;
}

static int listRows() { return (SCREEN_H - SO_LIST_TOP - SO_FOOT) / SO_LIST_RH; }

// ---------------------------------------------------------------- state

void SOSScreen::enter() {
  _mode = FORM;
  if (_has_req) {                           // opened from a pin: Where = that pin
    _has_req = false;
    _where = _req_pin;
    _sel = F_START;
  }
  if (_where >= ui.pins.count()) _where = -1;   // that pin was deleted
  char nm[32];
  if (!ui.channelNameAt(_chan, nm, sizeof(nm))) _chan = ui.channelSlotAt(0);
  if (_chan < 0) _chan = 0;
}

bool SOSScreen::target(double& lat, double& lon, const char*& pin_name) const {
  pin_name = nullptr;
  if (const Waypoint* w = ui.pins.at(_where)) {
    lat = w->lat / 1000000.0;
    lon = w->lon / 1000000.0;
    pin_name = w->name;
    return true;
  }
  return ui.ownPos(lat, lon);
}

void SOSScreen::start() {
  double lat, lon;
  const char* pin;
  if (!target(lat, lon, pin)) {
    ui.toast("No position - pick a pin, or set GPS / manual", C_YELLOW);
    return;
  }
  if (pin) ui.startSOSAt(lat, lon, pin, _chan);
  else ui.startSOSHere(_chan);
}

void SOSScreen::activate(int field) {
  if (field == F_WHERE) {
    _mode = PICK_WHERE;
    _lsel = _where + 1;                     // row 0 = my position
  } else if (field == F_CHAN) {
    _mode = PICK_CHAN;
    _lsel = 0;
    for (int i = 0; i < ui.channelCount(); i++) if (ui.channelSlotAt(i) == _chan) _lsel = i;
  } else if (field == F_ALERTS) {
    Sos::openList(ui);
    return;
  } else {
    start();
  }
  _top = 0;
  _drag_acc = 0;
}

int SOSScreen::listCount() const {
  return _mode == PICK_WHERE ? ui.pins.count() + 1 : ui.channelCount();
}

void SOSScreen::pick(int li) {
  if (li < 0 || li >= listCount()) return;
  if (_mode == PICK_WHERE) _where = li - 1;
  else _chan = ui.channelSlotAt(li);
  _mode = FORM;
  _sel = F_START;                           // next step is the Start button
}

// ---------------------------------------------------------------- drawing

void SOSScreen::draw() {
  if (ui.sosActive()) { drawActive(); return; }
  if (_mode == FORM) drawForm();
  else drawList();
}

void SOSScreen::drawActive() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_RED);
  ui.drawStatusBar("SOS Beacon");
  c.setTextSize(3);
  c.setTextColor(0xFFFF);
  c.setCursor(120, 50);
  c.print("SOS");
  c.setTextSize(1);
  c.setCursor(40, 96);
  c.print("ACTIVE - broadcasting every 2 min");

  double lat, lon;
  char line[64], ch[32] = "";
  if (ui.sosAtPin()) {
    ui.sosPinPos(lat, lon);
    snprintf(line, sizeof(line), "pin %s", ui.sosLabel());
    c.setCursor(40, 120);
    c.print(line);
    snprintf(line, sizeof(line), "%.5f, %.5f", lat, lon);
  } else if (ui.ownPos(lat, lon)) {
    c.setCursor(40, 120);
    c.print("my position");
    snprintf(line, sizeof(line), "%.5f, %.5f", lat, lon);
  } else {
    snprintf(line, sizeof(line), "my position (lost)");
  }
  c.setCursor(40, 134);
  c.print(line);
  ui.channelNameAt(ui.sosChannel(), ch, sizeof(ch));
  snprintf(line, sizeof(line), "to: %s", ch);
  c.setCursor(40, 148);
  c.print(line);

  c.setTextSize(2);
  c.setCursor(76, 186);
  c.print("Press to STOP");
  c.setTextSize(1);
}

void SOSScreen::drawForm() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("SOS Beacon");

  c.setTextSize(3);
  c.setTextColor(C_RED);
  c.setCursor(12, STATUS_H + 8);
  c.print("SOS");
  c.setTextSize(1);
  c.setTextColor(C_FG);
  c.setCursor(80, STATUS_H + 10);
  c.print("Emergency beacon");
  c.setTextColor(C_FG_FAINT);
  c.setCursor(80, STATUS_H + 22);
  c.print("repeats every 2 min until stopped");

  double lat = 0, lon = 0;
  const char* pin;
  const bool have = target(lat, lon, pin);

  // Where
  const bool on_w = _sel == F_WHERE;
  c.fillRoundRect(SO_ROW_X, SO_WHERE_Y, SO_ROW_W, SO_ROW_H - 2, 4, on_w ? C_BG_RAISED : C_BG_ALT);
  if (on_w) c.drawRoundRect(SO_ROW_X, SO_WHERE_Y, SO_ROW_W, SO_ROW_H - 2, 4, C_ACCENT);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(SO_ROW_X + 8, SO_WHERE_Y + 8);
  c.print("Where");
  char v[48];
  if (pin) snprintf(v, sizeof(v), "Pin: %s", pin);
  else snprintf(v, sizeof(v), have ? "My position" : "My position (not set)");
  c.setTextColor(have ? C_FG : C_YELLOW);
  c.setCursor(SO_ROW_X + 64, SO_WHERE_Y + 8);
  c.print(v);
  c.setTextColor(C_FG_DIM);
  c.setCursor(SO_ROW_X + SO_ROW_W - 12, SO_WHERE_Y + 8);
  c.print(">");

  // Send to
  const bool on_c = _sel == F_CHAN;
  c.fillRoundRect(SO_ROW_X, SO_CHAN_Y, SO_ROW_W, SO_ROW_H - 2, 4, on_c ? C_BG_RAISED : C_BG_ALT);
  if (on_c) c.drawRoundRect(SO_ROW_X, SO_CHAN_Y, SO_ROW_W, SO_ROW_H - 2, 4, C_ACCENT);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(SO_ROW_X + 8, SO_CHAN_Y + 8);
  c.print("Send to");
  char ch[32] = "", chs[22];
  ui.channelNameAt(_chan, ch, sizeof(ch));
  ellipsize(chs, sizeof(chs), ch);
  c.setTextColor(C_FG);
  c.setCursor(SO_ROW_X + 64, SO_CHAN_Y + 8);
  c.print(chs);
  if (ui.channelIsPublic(_chan)) {          // everyone on the mesh will see it
    c.setTextColor(C_YELLOW);
    c.setCursor(SO_ROW_X + SO_ROW_W - 12 - 7 * 6, SO_CHAN_Y + 8);
    c.print("public");
  }
  c.setTextColor(C_FG_DIM);
  c.setCursor(SO_ROW_X + SO_ROW_W - 12, SO_CHAN_Y + 8);
  c.print(">");

  // exactly what gets sent
  char msg[96], shown[(SCREEN_W - 16) / 6 + 1];
  if (pin) ui.fmtPinSOS(msg, sizeof(msg), pin, lat, lon);
  else if (have) ui.fmtOwnSOS(msg, sizeof(msg), lat, lon);
  else snprintf(msg, sizeof(msg), "No position: pick a pin, or set GPS / manual");
  ellipsize(shown, sizeof(shown), msg);
  c.setTextColor(have ? C_FG_DIM : C_YELLOW);
  c.setCursor(SO_ROW_X, SO_CHAN_Y + SO_ROW_H + 10);
  c.print(shown);

  // Received SOS alerts
  const bool on_a = _sel == F_ALERTS;
  c.fillRoundRect(SO_ROW_X, SO_ALERT_Y, SO_ROW_W, SO_ROW_H - 2, 4, on_a ? C_BG_RAISED : C_BG_ALT);
  if (on_a) c.drawRoundRect(SO_ROW_X, SO_ALERT_Y, SO_ROW_W, SO_ROW_H - 2, 4, C_ACCENT);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(SO_ROW_X + 8, SO_ALERT_Y + 8);
  c.print("Received");
  {
    char rv[64], age[16];
    bool open = false;
    for (int i = 0; i < Sos::count(); i++) if (Sos::at(i)->status == Sos::ST_ACTIVE) open = true;
    if (const Sos::Alert* a = Sos::at(0)) {
      Sos::fmtAge(age, sizeof(age), a->last_ms);
      snprintf(rv, sizeof(rv), "%d - last: %s, %s", Sos::count(), a->from, age);
    } else {
      snprintf(rv, sizeof(rv), "none yet");
    }
    ellipsize(shown, (SO_ROW_W - 64 - 20) / 6 + 1, rv);
    c.setTextColor(open ? C_RED : C_FG);
    c.setCursor(SO_ROW_X + 64, SO_ALERT_Y + 8);
    c.print(shown);
  }
  c.setTextColor(C_FG_DIM);
  c.setCursor(SO_ROW_X + SO_ROW_W - 12, SO_ALERT_Y + 8);
  c.print(">");

  // Start
  const bool on_s = _sel == F_START;
  c.fillRoundRect(SO_ROW_X, SO_BTN_Y, SO_ROW_W, SO_BTN_H, 6, have ? C_RED : C_BG_ALT);
  if (on_s) {
    c.drawRoundRect(SO_ROW_X, SO_BTN_Y, SO_ROW_W, SO_BTN_H, 6, 0xFFFF);
    c.drawRoundRect(SO_ROW_X + 1, SO_BTN_Y + 1, SO_ROW_W - 2, SO_BTN_H - 2, 5, 0xFFFF);
  }
  c.setTextSize(2);
  c.setTextColor(have ? 0xFFFF : C_FG_FAINT);
  c.setCursor((SCREEN_W - 9 * 12) / 2, SO_BTN_Y + 9);
  c.print("Start SOS");
  c.setTextSize(1);

  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print("up/down  enter=choose  back=close");
}

void SOSScreen::drawList() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  const bool where = _mode == PICK_WHERE;
  ui.drawStatusBar(where ? "SOS: where?" : "SOS: send to?");
  c.setTextSize(1);
  const int n = listCount(), rows = listRows();
  if (_lsel < _top) _top = _lsel;
  if (_lsel >= _top + rows) _top = _lsel - rows + 1;
  for (int r = 0; r < rows && _top + r < n; r++) {
    const int li = _top + r;
    const int ry = SO_LIST_TOP + r * SO_LIST_RH;
    const bool on = li == _lsel;
    c.fillRoundRect(SO_ROW_X, ry, SO_ROW_W, SO_LIST_RH - 3, 4, on ? C_BG_RAISED : C_BG_ALT);
    if (on) c.drawRoundRect(SO_ROW_X, ry, SO_ROW_W, SO_LIST_RH - 3, 4, C_ACCENT);
    c.setTextColor(on ? C_FG : C_FG_DIM);
    if (where && li == 0) {
      double lat, lon;
      bool have = ui.ownPos(lat, lon);
      c.setCursor(SO_ROW_X + 22, ry + 6);
      c.print(have ? "My position" : "My position (not set)");
    } else if (where) {
      const Waypoint* w = ui.pins.at(li - 1);
      MapOverlay::drawPinIcon(c, SO_ROW_X + 11, ry + 17, w->type, on ? C_BG_RAISED : C_BG_ALT);
      c.setCursor(SO_ROW_X + 22, ry + 6);
      c.print(w->name);
      c.setTextColor(C_FG_FAINT);
      c.setCursor(SO_ROW_X + SO_ROW_W - 8 - (int)strlen(Waypoints::typeName(w->type)) * 6, ry + 6);
      c.print(Waypoints::typeName(w->type));
    } else {
      const int slot = ui.channelSlotAt(li);
      char nm[32] = "", shown[30];
      ui.channelNameAt(slot, nm, sizeof(nm));
      ellipsize(shown, sizeof(shown), nm);
      c.setCursor(SO_ROW_X + 10, ry + 6);
      c.print(shown);
      if (ui.channelIsPublic(slot)) {
        c.setTextColor(C_YELLOW);
        c.setCursor(SO_ROW_X + SO_ROW_W - 8 - 6 * 6, ry + 6);
        c.print("public");
      }
    }
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print("up/down  enter=choose  back=cancel");
}

// ---------------------------------------------------------------- input

bool SOSScreen::key(uint8_t k) {
  if (ui.sosActive()) {
    if (k == 0x0D) { ui.toggleSOS(); return true; }
    return false;                           // back keys leave the screen; the beacon keeps going
  }
  if (_mode == FORM) {
    if (k == 0x0D) { activate(_sel); return true; }
    return false;                           // i/k nav fallback, back keys leave
  }
  if (k == 0x0D) { pick(_lsel); return true; }
  if (isBackKey(k)) { _mode = FORM; return true; }
  return false;
}

bool SOSScreen::nav(NavEvent e) {
  if (ui.sosActive()) {
    if (e == NAV_SELECT) { ui.toggleSOS(); return true; }
    return false;
  }
  if (_mode == FORM) {
    if (e == NAV_UP)   { if (_sel > 0) _sel--; return true; }
    if (e == NAV_DOWN) { if (_sel < F_N - 1) _sel++; return true; }
    if (e == NAV_SELECT || e == NAV_RIGHT) { activate(_sel); return true; }
    return false;                           // BACK leaves the screen
  }
  if (e == NAV_UP)   { if (_lsel > 0) _lsel--; return true; }
  if (e == NAV_DOWN) { if (_lsel < listCount() - 1) _lsel++; return true; }
  if (e == NAV_SELECT || e == NAV_RIGHT) { pick(_lsel); return true; }
  if (e == NAV_BACK || e == NAV_LEFT) { _mode = FORM; return true; }
  return true;
}

bool SOSScreen::touch(const TouchEvent& e) {
  if (ui.sosActive()) {
    if (e.kind == TouchEvent::TAP) { ui.toggleSOS(); return true; }
    return false;
  }
  if (_mode == FORM) {
    if (e.kind != TouchEvent::TAP) return false;   // swipe right = back still works
    if (inRow(e.x, e.y, SO_WHERE_Y, SO_ROW_H)) { _sel = F_WHERE; activate(F_WHERE); return true; }
    if (inRow(e.x, e.y, SO_CHAN_Y, SO_ROW_H))  { _sel = F_CHAN; activate(F_CHAN); return true; }
    if (inRow(e.x, e.y, SO_ALERT_Y, SO_ROW_H)) { _sel = F_ALERTS; activate(F_ALERTS); return true; }
    if (inRow(e.x, e.y, SO_BTN_Y, SO_BTN_H))   { _sel = F_START; start(); return true; }
    return true;                            // a stray tap elsewhere does nothing
  }
  const int n = listCount();
  if (e.kind == TouchEvent::DRAG) {
    _drag_acc += e.dy;
    while (_drag_acc <= -SO_LIST_RH && _top < n - listRows()) { _top++; _drag_acc += SO_LIST_RH; }
    while (_drag_acc >= SO_LIST_RH && _top > 0) { _top--; _drag_acc -= SO_LIST_RH; }
    if (_lsel < _top) _lsel = _top;
    if (_lsel >= _top + listRows()) _lsel = _top + listRows() - 1;
    return true;
  }
  if (e.kind == TouchEvent::RELEASE) {
    _drag_acc = 0;
    if (e.dx > 90 && abs(e.dy) < 60) _mode = FORM;   // swipe right = cancel the picker
    return true;
  }
  if (e.kind == TouchEvent::TAP && e.y >= SO_LIST_TOP) {
    int li = _top + (e.y - SO_LIST_TOP) / SO_LIST_RH;
    if (li >= 0 && li < n) pick(li);
  }
  return true;
}
