#include "AllScreens.h"
#include "../MyMesh.h"
#include <math.h>

/*
 * Map pins (#25 phase 2).
 *
 *   LIST         every pin, nearest first when we know our position (else newest
 *                first), with distance and compass direction
 *   ACTIONS      Show on map / Edit / Set as my position / Share to channel / Delete
 *   EDIT         name + type; used for new pins (dropped on a map) and for edits
 *   CHANNEL      pick a channel to share the pin to
 *   CONFIRM_*    delete, and "set my position" while location sharing is on
 *
 * Every mode paints the whole screen (no map underneath). When the screen was
 * opened for one pin (dropped or long-pressed on a map), leaving that pin's
 * actions or editor goes straight back to the map.
 */

#define PL_TOP    (STATUS_H + 4)
#define PL_RH     24
#define PL_FOOT   14

#define PA_TOP    (STATUS_H + 58)
#define PA_RH     24

#define PE_NAME_Y (STATUS_H + 34)
#define PE_CHIP_Y (STATUS_H + 76)
#define PE_CHIP_H 38
#define PE_CHIP_GAP 6
#define PE_CHIP_W ((SCREEN_W - 16 - 3 * PE_CHIP_GAP) / 4)
#define PE_BTN_Y  (SCREEN_H - PL_FOOT - 34)
#define PE_BTN_H  26
#define PE_BTN_W  120
#define PE_SAVE_X 8
#define PE_CAN_X  (SCREEN_W - 8 - PE_BTN_W)

#define PC_TOP    (STATUS_H + 44)
#define PC_RH     22

static const char* const ACTION_LABELS[] = {
  "Show on map", "Edit name / type", "Set as my position", "Share to channel",
  "SOS at this pin...", "Delete"
};
enum { ACT_SHOW = 0, ACT_EDIT, ACT_MYPOS, ACT_SHARE, ACT_SOS, ACT_DEL, N_ACTIONS };

static bool isBackKey(uint8_t k) { return k == 0x1B || k == 0x08 || k == 0x7F || k == '`'; }

static bool inRect(int x, int y, int rx, int ry, int rw, int rh) {
  return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static void pinLatLon(const Waypoint* w, double& lat, double& lon) {
  lat = w->lat / 1000000.0;
  lon = w->lon / 1000000.0;
}

// "1.2 km NE" from our own position, or "" when we have none
static void fmtFromMe(UITask& ui, char* out, size_t n, double lat, double lon) {
  double mlat, mlon;
  out[0] = 0;
  if (!ui.ownPos(mlat, mlon)) return;
  double d = wpDistanceM(mlat, mlon, lat, lon);
  char ds[16];
  wpFmtDist(ds, sizeof(ds), d);
  if (d < 15) snprintf(out, n, "here");
  else snprintf(out, n, "%s %s", ds, wpCompass8(wpBearingDeg(mlat, mlon, lat, lon)));
}

// ---------------------------------------------------------------- entry

void PinsScreen::requestNew(double lat, double lon) {
  _req = REQ_NEW;
  _new_lat = lat;
  _new_lon = lon;
}

void PinsScreen::requestPin(int idx) {
  _req = REQ_PIN;
  _req_idx = idx;
}

void PinsScreen::enter() {
  _swallow_release = _req != REQ_NONE;      // the lift of the long-press that opened us
  sortList();
  Req r = _req;
  _req = REQ_NONE;
  _direct = r != REQ_NONE;
  if (r == REQ_NEW) {
    startEdit(-1);
  } else if (r == REQ_PIN && ui.pins.at(_req_idx)) {
    openActions(_req_idx);
  } else {
    _mode = LIST;                           // opened from the map menu: start at the list
  }
  if (_sel >= ui.pins.count()) _sel = ui.pins.count() > 0 ? ui.pins.count() - 1 : 0;
}

void PinsScreen::sortList() {
  const int n = ui.pins.count();
  double mlat, mlon;
  bool have = ui.ownPos(mlat, mlon);
  static float dist[WP_MAX];
  for (int i = 0; i < n; i++) {
    _ord[i] = have ? i : n - 1 - i;         // no position: newest first
    if (have) {
      double lat, lon;
      pinLatLon(ui.pins.at(i), lat, lon);
      dist[i] = (float)wpDistanceM(mlat, mlon, lat, lon);
    }
  }
  if (!have) return;
  for (int i = 1; i < n; i++) {             // insertion sort: n <= 50
    int v = _ord[i], j = i - 1;
    while (j >= 0 && dist[_ord[j]] > dist[v]) { _ord[j + 1] = _ord[j]; j--; }
    _ord[j + 1] = v;
  }
}

int PinsScreen::cur() const {
  return (_sel >= 0 && _sel < ui.pins.count()) ? _ord[_sel] : -1;
}

int PinsScreen::listRows() const { return (SCREEN_H - PL_TOP - PL_FOOT) / PL_RH; }

// ---------------------------------------------------------------- actions

void PinsScreen::openActions(int idx) {
  _pin = idx;
  _act = 0;
  _mode = ACTIONS;
}

void PinsScreen::closeSub() {
  if (_direct) { ui.back(); return; }       // came for this pin: back to the map
  _mode = LIST;
}

void PinsScreen::runAction(int a) {
  const Waypoint* w = ui.pins.at(_pin);
  if (!w) { _mode = LIST; return; }
  double lat, lon;
  pinLatLon(w, lat, lon);
  switch (a) {
    case ACT_SHOW:
      _mode = LIST;
      ui.openMapAt(lat, lon);
      break;
    case ACT_EDIT:
      startEdit(_pin);
      break;
    case ACT_MYPOS:
      if (ui.prefs && ui.prefs->advert_loc_policy) _mode = CONFIRM_POS;   // it goes out in adverts
      else setMyPos();
      break;
    case ACT_SHARE:
      if (ui.channelCount() == 0) { ui.toast("No channels - add one in Channels", C_YELLOW); break; }
      _act = 0;
      _top = 0;
      _mode = CHANNEL;
      break;
    case ACT_SOS:                           // the SOS screen, with Where = this pin (#25 phase 3)
      if (ui.sosActive()) { ui.toast("An SOS is already active", C_YELLOW); break; }
      ui.openSOSFor(_pin);
      break;
    case ACT_DEL:
      _mode = CONFIRM_DEL;
      break;
  }
}

void PinsScreen::setMyPos() {
  const Waypoint* w = ui.pins.at(_pin);
  if (!w) return;
  double lat, lon;
  pinLatLon(w, lat, lon);
  ui.setManualPos(lat, lon);
  ui.toast(ui.gpsFix() ? "Saved as backup (GPS fix on)" : "Position set to this pin");
  _mode = ACTIONS;
}

void PinsScreen::shareTo(int mesh_idx) {
  const Waypoint* w = ui.pins.at(_pin);
  if (!w || mesh_idx < 0) return;
  char msg[96];
  snprintf(msg, sizeof(msg), "Pin: %s (%s) %.5f,%.5f", w->name, Waypoints::typeName(w->type),
           w->lat / 1000000.0, w->lon / 1000000.0);
  char ch[32] = "";
  ui.channelNameAt(mesh_idx, ch, sizeof(ch));
  char t[64];
  if (ui.sendChannel((uint8_t)mesh_idx, msg)) {
    snprintf(t, sizeof(t), "Shared to %s", ch);
    ui.toast(t, C_GREEN);
  } else {
    ui.toast("Send failed", C_RED);
  }
  _mode = ACTIONS;
}

// ---------------------------------------------------------------- editor

void PinsScreen::startEdit(int idx) {
  _pin = idx;
  if (const Waypoint* w = ui.pins.at(idx)) {
    _type = w->type;
    snprintf(_name, sizeof(_name), "%s", w->name);
    _fresh = false;
  } else {
    _pin = -1;
    _type = WP_PIN;
    ui.pins.defaultName(_name, sizeof(_name), _type);
    _fresh = true;                          // typing replaces "Pin 3"
  }
  _mode = EDIT;
}

void PinsScreen::setType(uint8_t t) {
  _type = t % WP_NTYPES;
  if (_fresh) ui.pins.defaultName(_name, sizeof(_name), _type);   // "Pin 3" -> "Camp 1"
}

void PinsScreen::saveEdit() {
  bool is_new = _pin < 0;
  int idx = _pin;
  if (is_new) {
    idx = ui.pins.add(_new_lat, _new_lon, _type, _name, ui.epochNow());
    if (idx < 0) { ui.toast("Pin list full (50)", C_YELLOW); closeSub(); return; }
  } else {
    ui.pins.update(idx, _name, _type);
  }
  bool ok = ui.pins.save(ui.hw);
  if (!ok) ui.toast("Pin kept until reboot: save failed", C_YELLOW);
  else ui.toast(is_new ? "Pin dropped" : "Pin saved", C_GREEN);
  sortList();
  for (int i = 0; i < ui.pins.count(); i++) if (_ord[i] == idx) _sel = i;
  if (is_new) { closeSub(); return; }       // new pins come from a map: go back to it
  openActions(idx);
}

void PinsScreen::cancelEdit() {
  if (_pin < 0) { closeSub(); return; }
  openActions(_pin);
}

// ---------------------------------------------------------------- drawing

void PinsScreen::draw() {
  switch (_mode) {
    case ACTIONS: drawActions(); break;
    case EDIT:    drawEdit(); break;
    case CHANNEL: drawChannels(); break;
    case CONFIRM_DEL: {
      const Waypoint* w = ui.pins.at(_pin);
      char l1[40];
      snprintf(l1, sizeof(l1), "%s", w ? w->name : "");
      drawConfirm("Delete this pin?", l1, "This can't be undone.", "Delete");
      break;
    }
    case CONFIRM_POS:
      drawConfirm("Set my position here?", "Location sharing is on, so this spot",
                  "goes out in your adverts.", "Set");
      break;
    default: drawList(); break;
  }
}

void PinsScreen::drawList() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  char title[24];
  snprintf(title, sizeof(title), "Pins %d/%d", ui.pins.count(), WP_MAX);
  ui.drawStatusBar(title);
  c.setTextSize(1);

  const int n = ui.pins.count();
  if (n == 0) {
    c.setTextColor(C_FG);
    c.setCursor(20, 70);
    c.print("No pins yet.");
    c.setTextColor(C_FG_DIM);
    c.setCursor(20, 92);
    c.print("On a map: press m, then Drop pin here,");
    c.setCursor(20, 106);
    c.print("or long-press the spot.");
    c.setTextColor(C_FG_FAINT);
    c.setCursor(8, SCREEN_H - 11);
    c.print("back=close");
    return;
  }

  const int rows = listRows();
  if (_sel < _top) _top = _sel;
  if (_sel >= _top + rows) _top = _sel - rows + 1;
  if (_top > n - rows) _top = n - rows > 0 ? n - rows : 0;
  for (int r = 0; r < rows && _top + r < n; r++) {
    const int li = _top + r;
    const Waypoint* w = ui.pins.at(_ord[li]);
    const int ry = PL_TOP + r * PL_RH;
    const bool on = li == _sel;
    if (on) {
      c.fillRoundRect(4, ry, SCREEN_W - 8, PL_RH - 2, 4, C_BG_RAISED);
      c.drawRoundRect(4, ry, SCREEN_W - 8, PL_RH - 2, 4, C_ACCENT);
    }
    MapOverlay::drawPinIcon(c, 16, ry + 19, w->type, on ? C_BG_RAISED : C_BG);
    c.setTextColor(on ? C_FG : C_FG_DIM);
    c.setCursor(30, ry + 3);
    c.print(w->name);
    double lat, lon;
    pinLatLon(w, lat, lon);
    char ll[40];
    MapOverlay::fmtLatLon(ll, sizeof(ll), lat, lon);
    c.setTextColor(C_FG_FAINT);
    c.setCursor(30, ry + 13);
    c.print(Waypoints::typeName(w->type));
    c.setCursor(30 + 60, ry + 13);
    c.print(ll);
    char d[20];
    fmtFromMe(ui, d, sizeof(d), lat, lon);
    if (d[0]) {
      c.setTextColor(on ? C_ACCENT : C_FG_DIM);
      c.setCursor(SCREEN_W - 10 - (int)strlen(d) * 6, ry + 3);
      c.print(d);
    }
  }
  if (n > rows) {                           // scroll position
    int th = (SCREEN_H - PL_TOP - PL_FOOT) * rows / n;
    int ty = PL_TOP + (SCREEN_H - PL_TOP - PL_FOOT - th) * _top / (n - rows);
    c.fillRect(SCREEN_W - 3, ty, 2, th, C_FG_FAINT);
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print("up/down  enter=open  back=close");
}

void PinsScreen::drawActions() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Pin");
  const Waypoint* w = ui.pins.at(_pin);
  if (!w) return;
  double lat, lon;
  pinLatLon(w, lat, lon);

  MapOverlay::drawPinIcon(c, 18, STATUS_H + 24, w->type, C_BG);
  c.setTextSize(2);
  c.setTextColor(C_FG);
  c.setCursor(32, STATUS_H + 8);
  c.print(w->name);
  c.setTextSize(1);
  char ll[40], line[64], d[20];
  MapOverlay::fmtLatLon(ll, sizeof(ll), lat, lon);
  c.setTextColor(MapOverlay::pinColor(w->type));
  c.setCursor(10, STATUS_H + 30);
  c.print(Waypoints::typeName(w->type));
  c.setTextColor(C_FG_DIM);
  c.setCursor(10 + 66, STATUS_H + 30);
  c.print(ll);
  fmtFromMe(ui, d, sizeof(d), lat, lon);
  if (d[0]) {
    snprintf(line, sizeof(line), strcmp(d, "here") ? "%s from you" : "You are %s", d);
    c.setTextColor(C_FG_FAINT);
    c.setCursor(10, STATUS_H + 42);
    c.print(line);
  }

  for (int i = 0; i < N_ACTIONS; i++) {
    const int ry = PA_TOP + i * PA_RH;
    const bool on = i == _act;
    c.fillRoundRect(8, ry, SCREEN_W - 16, PA_RH - 3, 4, on ? C_BG_RAISED : C_BG_ALT);
    if (on) c.drawRoundRect(8, ry, SCREEN_W - 16, PA_RH - 3, 4, C_ACCENT);
    c.setTextColor(on ? C_ACCENT : C_FG_FAINT);
    c.setCursor(16, ry + 7);
    c.print(i + 1);
    c.setTextColor(i == ACT_DEL || i == ACT_SOS ? C_RED : (on ? C_FG : C_FG_DIM));
    c.setCursor(30, ry + 7);
    c.print(ACTION_LABELS[i]);
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print("up/down  enter=ok  back=close");
}

void PinsScreen::drawEdit() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar(_pin < 0 ? "New pin" : "Edit pin");
  c.setTextSize(1);

  double lat = _new_lat, lon = _new_lon;
  if (const Waypoint* w = ui.pins.at(_pin)) pinLatLon(w, lat, lon);
  char ll[40];
  MapOverlay::fmtLatLon(ll, sizeof(ll), lat, lon);
  c.setTextColor(C_FG_DIM);
  c.setCursor(10, STATUS_H + 8);
  c.print(ll);

  c.setTextColor(C_FG_FAINT);
  c.setCursor(10, PE_NAME_Y - 12);
  c.print("Name");
  c.fillRect(8, PE_NAME_Y, SCREEN_W - 16, 20, C_BG_ALT);
  c.drawRect(8, PE_NAME_Y, SCREEN_W - 16, 20, C_ACCENT);
  const int nl = (int)strlen(_name);
  if (_fresh && nl) c.fillRect(13, PE_NAME_Y + 4, nl * 6 + 2, 12, C_ACCENT_DK);   // "selected"
  c.setTextColor(C_YELLOW);
  c.setCursor(14, PE_NAME_Y + 6);
  c.print(_name);
  if (!_fresh) c.fillRect(14 + nl * 6 + 1, PE_NAME_Y + 5, 2, 11, C_ACCENT);       // cursor
  if (ui.symShift()) {
    c.setTextColor(C_CYAN);
    c.setCursor(SCREEN_W - 32, PE_NAME_Y + 6);
    c.print("123");
  }

  c.setTextColor(C_FG_FAINT);
  c.setCursor(10, PE_CHIP_Y - 12);
  c.print("Type");
  for (int t = 0; t < WP_NTYPES; t++) {
    const int x = 8 + t * (PE_CHIP_W + PE_CHIP_GAP);
    const bool on = t == _type;
    c.fillRoundRect(x, PE_CHIP_Y, PE_CHIP_W, PE_CHIP_H, 5, on ? C_BG_RAISED : C_BG_ALT);
    c.drawRoundRect(x, PE_CHIP_Y, PE_CHIP_W, PE_CHIP_H, 5, on ? MapOverlay::pinColor(t) : C_FG_FAINT);
    MapOverlay::drawPinIcon(c, x + PE_CHIP_W / 2, PE_CHIP_Y + 19, t, on ? C_BG_RAISED : C_BG_ALT);
    const char* nm = Waypoints::typeName(t);
    c.setTextColor(on ? C_FG : C_FG_DIM);
    c.setCursor(x + (PE_CHIP_W - (int)strlen(nm) * 6) / 2, PE_CHIP_Y + 26);
    c.print(nm);
  }

  c.fillRoundRect(PE_SAVE_X, PE_BTN_Y, PE_BTN_W, PE_BTN_H, 5, C_ACCENT);
  c.setTextColor(C_BG);
  c.setCursor(PE_SAVE_X + (PE_BTN_W - 4 * 6) / 2, PE_BTN_Y + 9);
  c.print("Save");
  c.drawRoundRect(PE_CAN_X, PE_BTN_Y, PE_BTN_W, PE_BTN_H, 5, C_FG_DIM);
  c.setTextColor(C_FG_DIM);
  c.setCursor(PE_CAN_X + (PE_BTN_W - 6 * 6) / 2, PE_BTN_Y + 9);
  c.print("Cancel");

  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print("type a name  ball L/R=type  enter=save");
}

void PinsScreen::drawChannels() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Share pin");
  c.setTextSize(1);
  const Waypoint* w = ui.pins.at(_pin);
  c.setTextColor(C_FG);
  c.setCursor(10, STATUS_H + 8);
  c.print("Send to which channel?");
  if (w) {
    char msg[80], shown[(SCREEN_W - 20) / 6 + 1];   // fits the screen width
    snprintf(msg, sizeof(msg), "Pin: %s (%s) %.5f,%.5f", w->name, Waypoints::typeName(w->type),
             w->lat / 1000000.0, w->lon / 1000000.0);
    ellipsize(shown, sizeof(shown), msg);
    c.setTextColor(C_FG_FAINT);
    c.setCursor(10, STATUS_H + 22);
    c.print(shown);
  }

  const int n = ui.channelCount();
  const int rows = (SCREEN_H - PC_TOP - PL_FOOT) / PC_RH;
  if (_act < _top) _top = _act;
  if (_act >= _top + rows) _top = _act - rows + 1;
  for (int r = 0; r < rows && _top + r < n; r++) {
    const int li = _top + r;
    const int slot = ui.channelSlotAt(li);
    const int ry = PC_TOP + r * PC_RH;
    const bool on = li == _act;
    c.fillRoundRect(8, ry, SCREEN_W - 16, PC_RH - 3, 4, on ? C_BG_RAISED : C_BG_ALT);
    if (on) c.drawRoundRect(8, ry, SCREEN_W - 16, PC_RH - 3, 4, C_ACCENT);
    char nm[32] = "", shown[30];
    ui.channelNameAt(slot, nm, sizeof(nm));
    ellipsize(shown, sizeof(shown), nm);
    c.setTextColor(on ? C_FG : C_FG_DIM);
    c.setCursor(18, ry + 6);
    c.print(shown);
    if (ui.channelIsPublic(slot)) {         // everyone on the mesh can read it
      c.setTextColor(C_YELLOW);
      c.setCursor(SCREEN_W - 16 - 8 * 6, ry + 6);
      c.print("public");
    }
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print("up/down  enter=send  back=cancel");
}

void PinsScreen::drawConfirm(const char* title, const char* line1, const char* line2, const char* ok) {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Pin");
  c.setTextSize(1);
  c.setTextColor(C_FG);
  c.setCursor(16, 60);
  c.print(title);
  c.setTextColor(C_FG_DIM);
  c.setCursor(16, 82);
  c.print(line1);
  c.setCursor(16, 96);
  c.print(line2);
  const bool del = _mode == CONFIRM_DEL;
  c.fillRoundRect(PE_SAVE_X, PE_BTN_Y, PE_BTN_W, PE_BTN_H, 5, del ? C_RED : C_ACCENT);
  c.setTextColor(C_BG);
  c.setCursor(PE_SAVE_X + (PE_BTN_W - (int)strlen(ok) * 6) / 2, PE_BTN_Y + 9);
  c.print(ok);
  c.drawRoundRect(PE_CAN_X, PE_BTN_Y, PE_BTN_W, PE_BTN_H, 5, C_FG_DIM);
  c.setTextColor(C_FG_DIM);
  c.setCursor(PE_CAN_X + (PE_BTN_W - 6 * 6) / 2, PE_BTN_Y + 9);
  c.print("Cancel");
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print("enter=ok  back=cancel");
}

// ---------------------------------------------------------------- input

bool PinsScreen::key(uint8_t k) {
  switch (_mode) {
    case LIST:
      if (k == 0x0D && cur() >= 0) { openActions(cur()); return true; }
      return false;                         // i/k nav fallback, backspace = leave

    case ACTIONS:
      if (k == 0x0D) { runAction(_act); return true; }
      if (k >= '1' && k < '1' + N_ACTIONS) { _act = k - '1'; runAction(_act); return true; }
      if (isBackKey(k)) { closeSub(); return true; }
      return false;

    case CHANNEL:
      if (k == 0x0D) { shareTo(ui.channelSlotAt(_act)); return true; }
      if (isBackKey(k)) { _mode = ACTIONS; return true; }
      return false;

    case CONFIRM_DEL:
    case CONFIRM_POS:
      if (k == 0x0D || k == 'y' || k == 'Y') {
        if (_mode == CONFIRM_POS) { setMyPos(); return true; }
        ui.pins.remove(_pin);
        if (!ui.pins.save(ui.hw)) ui.toast("Deleted until reboot: save failed", C_YELLOW);
        else ui.toast("Pin deleted", C_FG_DIM);
        sortList();
        if (_sel >= ui.pins.count() && _sel > 0) _sel--;
        _pin = -1;
        closeSub();
        return true;
      }
      if (isBackKey(k) || k == 'n' || k == 'N') { _mode = ACTIONS; return true; }
      return true;

    case EDIT: {
      if (k == 0x0D) { saveEdit(); return true; }
      if (k == 0x1B || k == '`') { cancelEdit(); return true; }
      int nl = (int)strlen(_name);
      if (k == 0x08 || k == 0x7F) {
        if (_fresh) { _name[0] = 0; _fresh = false; }
        else if (nl > 0) _name[nl - 1] = 0;
        return true;
      }
      if (k >= 32 && k < 127) {
        if (_fresh) { _name[0] = 0; nl = 0; _fresh = false; }
        if (nl < WP_NAME_MAX && !(nl == 0 && k == ' ')) { _name[nl] = (char)k; _name[nl + 1] = 0; }
        return true;
      }
      return true;                          // text field: swallow everything else
    }
  }
  return false;
}

bool PinsScreen::nav(NavEvent e) {
  switch (_mode) {
    case LIST: {
      const int n = ui.pins.count();
      if (e == NAV_UP)   { if (_sel > 0) _sel--; return true; }
      if (e == NAV_DOWN) { if (_sel < n - 1) _sel++; return true; }
      if ((e == NAV_SELECT || e == NAV_RIGHT) && cur() >= 0) { openActions(cur()); return true; }
      return false;                         // BACK / LEFT: leave the screen
    }
    case ACTIONS:
      if (e == NAV_UP)   { if (_act > 0) _act--; return true; }
      if (e == NAV_DOWN) { if (_act < N_ACTIONS - 1) _act++; return true; }
      if (e == NAV_SELECT || e == NAV_RIGHT) { runAction(_act); return true; }
      if (e == NAV_BACK || e == NAV_LEFT) { closeSub(); return true; }
      return true;
    case CHANNEL:
      if (e == NAV_UP)   { if (_act > 0) _act--; return true; }
      if (e == NAV_DOWN) { if (_act < ui.channelCount() - 1) _act++; return true; }
      if (e == NAV_SELECT || e == NAV_RIGHT) { shareTo(ui.channelSlotAt(_act)); return true; }
      if (e == NAV_BACK || e == NAV_LEFT) { _mode = ACTIONS; return true; }
      return true;
    case CONFIRM_DEL:
    case CONFIRM_POS:
      if (e == NAV_SELECT) return key(0x0D);
      if (e == NAV_BACK || e == NAV_LEFT) { _mode = ACTIONS; return true; }
      return true;
    case EDIT:
      if (e == NAV_LEFT)   { setType(_type == 0 ? WP_NTYPES - 1 : _type - 1); return true; }
      if (e == NAV_RIGHT)  { setType(_type + 1); return true; }
      if (e == NAV_SELECT) { saveEdit(); return true; }
      if (e == NAV_BACK)   { cancelEdit(); return true; }
      return true;
  }
  return false;
}

bool PinsScreen::touch(const TouchEvent& e) {
  if (e.kind == TouchEvent::RELEASE && _swallow_release) {
    _swallow_release = false;               // the finger that long-pressed the map
    return true;
  }
  if (e.kind == TouchEvent::TAP) _swallow_release = false;

  switch (_mode) {
    case LIST: {
      const int n = ui.pins.count();
      if (e.kind == TouchEvent::DRAG) {
        _drag_acc += e.dy;
        while (_drag_acc <= -PL_RH && _top < n - listRows()) { _top++; _drag_acc += PL_RH; if (_sel < _top) _sel = _top; }
        while (_drag_acc >= PL_RH && _top > 0) { _top--; _drag_acc -= PL_RH; if (_sel >= _top + listRows()) _sel = _top + listRows() - 1; }
        return true;
      }
      if (e.kind == TouchEvent::RELEASE) { _drag_acc = 0; return false; }   // swipe right = back
      if (e.kind == TouchEvent::TAP && e.y >= PL_TOP) {
        int li = _top + (e.y - PL_TOP) / PL_RH;
        if (li >= 0 && li < n) { _sel = li; openActions(_ord[li]); return true; }
      }
      return false;
    }
    case ACTIONS:
      if (e.kind == TouchEvent::TAP && e.y >= PA_TOP) {
        int i = (e.y - PA_TOP) / PA_RH;
        if (i >= 0 && i < N_ACTIONS) { _act = i; runAction(i); }
      }
      if (e.kind == TouchEvent::RELEASE && e.dx > 90 && abs(e.dy) < 60) { closeSub(); }
      return true;
    case CHANNEL:
      if (e.kind == TouchEvent::TAP && e.y >= PC_TOP) {
        int li = _top + (e.y - PC_TOP) / PC_RH;
        if (li >= 0 && li < ui.channelCount()) { _act = li; shareTo(ui.channelSlotAt(li)); }
      }
      if (e.kind == TouchEvent::RELEASE && e.dx > 90 && abs(e.dy) < 60) _mode = ACTIONS;
      return true;
    case CONFIRM_DEL:
    case CONFIRM_POS:
      if (e.kind == TouchEvent::TAP) {
        if (inRect(e.x, e.y, PE_SAVE_X, PE_BTN_Y, PE_BTN_W, PE_BTN_H)) return key(0x0D);
        if (inRect(e.x, e.y, PE_CAN_X, PE_BTN_Y, PE_BTN_W, PE_BTN_H)) _mode = ACTIONS;
      }
      return true;
    case EDIT:
      if (e.kind == TouchEvent::TAP) {
        if (inRect(e.x, e.y, PE_SAVE_X, PE_BTN_Y, PE_BTN_W, PE_BTN_H)) { saveEdit(); return true; }
        if (inRect(e.x, e.y, PE_CAN_X, PE_BTN_Y, PE_BTN_W, PE_BTN_H)) { cancelEdit(); return true; }
        for (int t = 0; t < WP_NTYPES; t++) {
          if (inRect(e.x, e.y, 8 + t * (PE_CHIP_W + PE_CHIP_GAP), PE_CHIP_Y, PE_CHIP_W, PE_CHIP_H)) {
            setType(t);
            return true;
          }
        }
      }
      return true;                          // no swipe-back out of an unsaved edit
  }
  return false;
}
