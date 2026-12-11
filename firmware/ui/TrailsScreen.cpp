#include "AllScreens.h"
#include <esp_heap_caps.h>

/*
 * Trails list (roadmap 14).
 *
 *   LIST         every .gpx in /meshdeck/trails, newest first: date, distance,
 *                duration, climb; the one recording now and the one on the map
 *                are marked
 *   ACTIONS      Show on map / Hide from map, Delete (Stop recording for the
 *                live one), plus where the file is on the card
 *   CONFIRM_DEL  delete, with confirmation
 *
 * The list is read from the card each time the screen opens (the summary sits
 * in the last bytes of each file, see Trails.h) and freed when it closes.
 */

#define TL_TOP   (STATUS_H + 4)
#define TL_RH    26
#define TL_FOOT  14
#define TA_TOP   (STATUS_H + 92)
#define TA_RH    26
#define TC_BTN_Y (SCREEN_H - TL_FOOT - 34)
#define TC_BTN_H 26
#define TC_BTN_W 120
#define TC_OK_X  8
#define TC_CAN_X (SCREEN_W - 8 - TC_BTN_W)

static bool isBackKey(uint8_t k) { return k == 0x1B || k == 0x08 || k == 0x7F || k == '`'; }

static bool inRect(int x, int y, int rx, int ry, int rw, int rh) {
  return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

// ---------------------------------------------------------------- data

void TrailsScreen::enter() {
  _act = 0;
  _drag_acc = 0;
  _mode = LIST;
  reload();
}

void TrailsScreen::leave() {
  if (_list) { heap_caps_free(_list); _list = nullptr; }
  _n = 0;
}

void TrailsScreen::reload() {
  if (!_list) {
    const size_t sz = sizeof(TrailInfo) * MAX;
    _list = (TrailInfo*)heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!_list) _list = (TrailInfo*)heap_caps_malloc(sz, MALLOC_CAP_8BIT);
  }
  _n = 0;
  _sd = true;
  if (_list) {
    const int n = ui.trails.scan(ui.hw, _list, MAX);
    _sd = n >= 0;
    _n = n > 0 ? n : 0;
  }
  if (_sel >= _n) _sel = _n > 0 ? _n - 1 : 0;
  if (_sel < 0) _sel = 0;
}

bool TrailsScreen::isLive(const TrailInfo* t) const {
  return t && ui.trails.recording() && strcmp(t->name, ui.trails.recName()) == 0;
}

bool TrailsScreen::isShown(const TrailInfo* t) const {
  return t && ui.trails.shown() && strcmp(t->name, ui.trails.shownName()) == 0;
}

int TrailsScreen::listRows() const { return (SCREEN_H - TL_TOP - TL_FOOT) / TL_RH; }

const char* TrailsScreen::actionLabel(int i) const {
  const TrailInfo* t = cur();
  if (i == 0) return isShown(t) ? "Hide from map" : "Show on map";
  return isLive(t) ? "Stop recording" : "Delete";
}

void TrailsScreen::runAction(int i) {
  const TrailInfo* t = cur();
  if (!t) { _mode = LIST; return; }
  if (i == 0) {
    if (isLive(t)) {                     // already drawn live: go to where we are
      double lat, lon;
      _mode = LIST;
      if (ui.ownPos(lat, lon)) ui.openMapAt(lat, lon);
      else ui.openMap(UITask::MAPREQ_NONE);
      return;
    }
    if (isShown(t)) {
      ui.trails.hide();
      ui.toast("Trail hidden", C_FG_DIM);
      return;
    }
    if (!ui.trails.showFile(ui.hw, t->name)) {
      ui.toast("Can't read that trail", C_RED);
      return;
    }
    double lat, lon;
    _mode = LIST;
    if (ui.trails.shownCentre(lat, lon)) ui.openMapAt(lat, lon);
    return;
  }
  if (isLive(t)) {                       // Stop recording
    ui.trails.stop(ui);
    reload();
    _mode = LIST;
    return;
  }
  _mode = CONFIRM_DEL;
}

void TrailsScreen::doDelete() {
  const TrailInfo* t = cur();
  _mode = LIST;
  if (!t) return;
  if (!ui.trails.remove(ui.hw, t->name)) { ui.toast("Delete failed", C_RED); return; }
  ui.toast("Trail deleted", C_FG_DIM);
  for (int i = _sel; i < _n - 1; i++) _list[i] = _list[i + 1];
  _n--;
  if (_sel >= _n && _sel > 0) _sel--;
}

// ---------------------------------------------------------------- drawing

void TrailsScreen::draw() {
  switch (_mode) {
    case ACTIONS:     drawActions(); break;
    case CONFIRM_DEL: drawConfirm(); break;
    default:          drawList(); break;
  }
}

static void fmtStats(char* out, size_t n, const TrailStats& st) {
  char d[16], t[16];
  wpFmtDist(d, sizeof(d), st.dist_m);
  Trails::fmtDur(t, sizeof(t), st.dur_s);
  snprintf(out, n, "%s  %s  +%d m climb", d, t, (int)(st.climb_m + 0.5f));
}

void TrailsScreen::drawList() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  char title[24];
  if (_n > 0) snprintf(title, sizeof(title), "Trails %d", _n);
  else snprintf(title, sizeof(title), "Trails");
  ui.drawStatusBar(title);
  c.setTextSize(1);

  if (_n == 0) {
    c.setTextColor(C_FG);
    c.setCursor(20, 60);
    c.print(!_sd ? "No SD card." : !_list ? "Not enough memory." : "No trails yet.");
    c.setTextColor(C_FG_DIM);
    c.setCursor(20, 82);
    c.print("On a map: press m, then Start trail.");
    c.setCursor(20, 96);
    c.print("Trails are saved as GPX files in");
    c.setCursor(20, 110);
    c.print(TRK_DIR " on the SD card.");
    c.setTextColor(C_FG_FAINT);
    c.setCursor(8, SCREEN_H - 11);
    c.print("back=close");
    return;
  }

  const int rows = listRows();
  if (_sel < _top) _top = _sel;
  if (_sel >= _top + rows) _top = _sel - rows + 1;
  if (_top > _n - rows) _top = _n - rows > 0 ? _n - rows : 0;
  for (int r = 0; r < rows && _top + r < _n; r++) {
    const int li = _top + r;
    const TrailInfo& t = _list[li];
    const int ry = TL_TOP + r * TL_RH;
    const bool on = li == _sel;
    if (on) {
      c.fillRoundRect(4, ry, SCREEN_W - 8, TL_RH - 2, 4, C_BG_RAISED);
      c.drawRoundRect(4, ry, SCREEN_W - 8, TL_RH - 2, 4, C_ACCENT);
    }
    char nm[32];
    Trails::fmtName(nm, sizeof(nm), t.name);
    char shown[27];
    ellipsize(shown, sizeof(shown), nm);
    c.setTextColor(on ? C_FG : C_FG_DIM);
    c.setCursor(12, ry + 4);
    c.print(shown);

    const char* tag = isLive(&t) ? "REC" : isShown(&t) ? "on map" : nullptr;
    if (tag) {
      c.setTextColor(isLive(&t) ? C_RED : C_PURPLE);
      c.setCursor(SCREEN_W - 12 - (int)strlen(tag) * 6, ry + 4);
      c.print(tag);
    }
    char line[48];
    if (t.st.known) fmtStats(line, sizeof(line), t.st);
    else snprintf(line, sizeof(line), "GPX, %lu KB", (unsigned long)((t.size + 1023) / 1024));
    c.setTextColor(C_FG_FAINT);
    c.setCursor(12, ry + 14);
    c.print(line);
  }
  if (_n > rows) {                       // scroll position
    int th = (SCREEN_H - TL_TOP - TL_FOOT) * rows / _n;
    int ty = TL_TOP + (SCREEN_H - TL_TOP - TL_FOOT - th) * _top / (_n - rows);
    c.fillRect(SCREEN_W - 3, ty, 2, th, C_FG_FAINT);
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print("up/down  enter=open  back=close");
}

void TrailsScreen::drawActions() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Trail");
  const TrailInfo* t = cur();
  if (!t) return;
  const bool live = isLive(t);
  const TrailStats& st = live ? ui.trails.recStats() : t->st;

  char nm[32];
  Trails::fmtName(nm, sizeof(nm), t->name);
  char big[26];
  ellipsize(big, sizeof(big), nm);
  c.setTextSize(2);
  c.setTextColor(live ? C_RED : C_FG);
  c.setCursor(10, STATUS_H + 8);
  c.print(big);
  c.setTextSize(1);

  char line[64];
  int y = STATUS_H + 32;
  if (st.known) {
    fmtStats(line, sizeof(line), st);
    c.setTextColor(C_FG);
    c.setCursor(10, y);
    c.print(line);
    y += 12;
    snprintf(line, sizeof(line), "%lu points, %lu KB%s", (unsigned long)st.points,
             (unsigned long)((t->size + 1023) / 1024), live ? ", recording" : "");
  } else {
    snprintf(line, sizeof(line), "GPX from elsewhere, %lu KB", (unsigned long)((t->size + 1023) / 1024));
  }
  c.setTextColor(C_FG_DIM);
  c.setCursor(10, y);
  c.print(line);
  y += 16;
  char path[64], shown[52];
  snprintf(path, sizeof(path), "SD: %s/%s", TRK_DIR, t->name);
  ellipsize(shown, sizeof(shown), path);
  c.setTextColor(C_FG_DIM);
  c.setCursor(10, y);
  c.print(shown);
  y += 12;
  c.setTextColor(C_FG_FAINT);
  c.setCursor(10, y);
  c.print("GPX: opens in most mapping apps");

  for (int i = 0; i < nActions(); i++) {
    const int ry = TA_TOP + i * TA_RH;
    const bool on = i == _act;
    c.fillRoundRect(8, ry, SCREEN_W - 16, TA_RH - 3, 4, on ? C_BG_RAISED : C_BG_ALT);
    if (on) c.drawRoundRect(8, ry, SCREEN_W - 16, TA_RH - 3, 4, C_ACCENT);
    c.setTextColor(on ? C_ACCENT : C_FG_FAINT);
    c.setCursor(16, ry + 8);
    c.print(i + 1);
    c.setTextColor(i == 1 ? C_RED : (on ? C_FG : C_FG_DIM));
    c.setCursor(30, ry + 8);
    c.print(actionLabel(i));
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print("up/down  enter=ok  back=close");
}

void TrailsScreen::drawConfirm() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Trail");
  const TrailInfo* t = cur();
  c.setTextSize(1);
  c.setTextColor(C_FG);
  c.setCursor(16, 60);
  c.print("Delete this trail?");
  char nm[32];
  Trails::fmtName(nm, sizeof(nm), t ? t->name : "");
  c.setTextColor(C_FG_DIM);
  c.setCursor(16, 82);
  c.print(nm);
  c.setCursor(16, 96);
  c.print("The GPX file is removed from the card.");
  c.fillRoundRect(TC_OK_X, TC_BTN_Y, TC_BTN_W, TC_BTN_H, 5, C_RED);
  c.setTextColor(C_BG);
  c.setCursor(TC_OK_X + (TC_BTN_W - 6 * 6) / 2, TC_BTN_Y + 9);
  c.print("Delete");
  c.drawRoundRect(TC_CAN_X, TC_BTN_Y, TC_BTN_W, TC_BTN_H, 5, C_FG_DIM);
  c.setTextColor(C_FG_DIM);
  c.setCursor(TC_CAN_X + (TC_BTN_W - 6 * 6) / 2, TC_BTN_Y + 9);
  c.print("Cancel");
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print("enter=delete  back=cancel");
}

// ---------------------------------------------------------------- input

bool TrailsScreen::key(uint8_t k) {
  switch (_mode) {
    case LIST:
      if (k == 0x0D && cur()) { _act = 0; _mode = ACTIONS; return true; }
      return false;                      // i/k nav fallback, backspace = leave
    case ACTIONS:
      if (k == 0x0D) { runAction(_act); return true; }
      if (k >= '1' && k < '1' + nActions()) { _act = k - '1'; runAction(_act); return true; }
      if (isBackKey(k)) { _mode = LIST; return true; }
      return false;
    case CONFIRM_DEL:
      if (k == 0x0D || k == 'y' || k == 'Y') { doDelete(); return true; }
      if (isBackKey(k) || k == 'n' || k == 'N') { _mode = ACTIONS; return true; }
      return true;
  }
  return false;
}

bool TrailsScreen::nav(NavEvent e) {
  switch (_mode) {
    case LIST:
      if (e == NAV_UP)   { if (_sel > 0) _sel--; return true; }
      if (e == NAV_DOWN) { if (_sel < _n - 1) _sel++; return true; }
      if ((e == NAV_SELECT || e == NAV_RIGHT) && cur()) { _act = 0; _mode = ACTIONS; return true; }
      return false;                      // BACK / LEFT: leave the screen
    case ACTIONS:
      if (e == NAV_UP)   { if (_act > 0) _act--; return true; }
      if (e == NAV_DOWN) { if (_act < nActions() - 1) _act++; return true; }
      if (e == NAV_SELECT || e == NAV_RIGHT) { runAction(_act); return true; }
      if (e == NAV_BACK || e == NAV_LEFT) { _mode = LIST; return true; }
      return true;
    case CONFIRM_DEL:
      if (e == NAV_SELECT) { doDelete(); return true; }
      if (e == NAV_BACK || e == NAV_LEFT) { _mode = ACTIONS; return true; }
      return true;
  }
  return false;
}

bool TrailsScreen::touch(const TouchEvent& e) {
  switch (_mode) {
    case LIST: {
      if (e.kind == TouchEvent::DRAG) {
        _drag_acc += e.dy;
        while (_drag_acc <= -TL_RH && _top < _n - listRows()) { _top++; _drag_acc += TL_RH; if (_sel < _top) _sel = _top; }
        while (_drag_acc >= TL_RH && _top > 0) { _top--; _drag_acc -= TL_RH; if (_sel >= _top + listRows()) _sel = _top + listRows() - 1; }
        return true;
      }
      if (e.kind == TouchEvent::RELEASE) { _drag_acc = 0; return false; }   // swipe right = back
      if (e.kind == TouchEvent::TAP && e.y >= TL_TOP) {
        int li = _top + (e.y - TL_TOP) / TL_RH;
        if (li >= 0 && li < _n) { _sel = li; _act = 0; _mode = ACTIONS; return true; }
      }
      return false;
    }
    case ACTIONS:
      if (e.kind == TouchEvent::TAP && e.y >= TA_TOP) {
        int i = (e.y - TA_TOP) / TA_RH;
        if (i >= 0 && i < nActions()) { _act = i; runAction(i); }
      }
      if (e.kind == TouchEvent::RELEASE && e.dx > 90 && abs(e.dy) < 60) _mode = LIST;
      return true;
    case CONFIRM_DEL:
      if (e.kind == TouchEvent::TAP) {
        if (inRect(e.x, e.y, TC_OK_X, TC_BTN_Y, TC_BTN_W, TC_BTN_H)) { doDelete(); return true; }
        if (inRect(e.x, e.y, TC_CAN_X, TC_BTN_Y, TC_BTN_W, TC_BTN_H)) _mode = ACTIONS;
      }
      return true;
  }
  return false;
}
