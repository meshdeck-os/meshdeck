#include "MapOverlay.h"
#include "SosAlerts.h"
#include "../MyMesh.h"
#include <math.h>

// ---- layout (draw and hit-testing must agree) ----
static const char* const ITEMS[] = { "GPS info", "Center on me", "Set my position here",
                                     "Drop pin here", "Pins...", "Start trail", "Trails..." };
static const int N_ITEMS = sizeof(ITEMS) / sizeof(ITEMS[0]);
#define ITEM_TRAIL 5                     // "Start trail" / "Stop trail" (roadmap 14)

#define MENU_RH  22
#define MENU_W   240
#define MENU_X   ((SCREEN_W - MENU_W) / 2)
#define MENU_Y   (STATUS_H + 14)
#define MENU_H   (N_ITEMS * MENU_RH + 16)

#define CHIP_W   42
#define CHIP_H   16
#define CHIP_X   (SCREEN_W - CHIP_W - 6)
#define CHIP_Y   (STATUS_H + 4)

#define BAN_X    6
#define BAN_W    (SCREEN_W - 12)
#define BAN_H    62
#define BAN_Y    (SCREEN_H - BAN_H - 6)
#define BTN_W    54
#define BTN_H    24
#define BTN_Y    (BAN_Y + 19)
#define SET_X    (BAN_X + BAN_W - 2 * BTN_W - 12)
#define CAN_X    (BAN_X + BAN_W - BTN_W - 6)

static bool inRect(int x, int y, int rx, int ry, int rw, int rh, int pad = 0) {
  return x >= rx - pad && x < rx + rw + pad && y >= ry - pad && y < ry + rh + pad;
}

void MapOverlay::fmtLatLon(char* out, size_t n, double lat, double lon) {
  snprintf(out, n, "%.5f %c  %.5f %c", fabs(lat), lat >= 0 ? 'N' : 'S',
           fabs(lon), lon >= 0 ? 'E' : 'W');
}

// ---------------------------------------------------------------- drawing

void MapOverlay::drawMenu(UITask& ui) {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);                 // opaque: never leave map pixels underneath
  ui.drawStatusBar("Map menu");
  c.fillRoundRect(MENU_X, MENU_Y, MENU_W, MENU_H, 8, C_BG_RAISED);
  c.drawRoundRect(MENU_X, MENU_Y, MENU_W, MENU_H, 8, C_ACCENT);
  c.setTextSize(1);
  for (int i = 0; i < N_ITEMS; i++) {
    int ry = MENU_Y + 8 + i * MENU_RH;
    bool on = (i == _sel);
    if (on) c.fillRoundRect(MENU_X + 4, ry, MENU_W - 8, MENU_RH - 4, 4, C_BG_ALT);
    c.setTextColor(on ? C_ACCENT : C_FG_FAINT);
    c.setCursor(MENU_X + 12, ry + 5);
    c.print(i + 1);
    const bool stop = i == ITEM_TRAIL && ui.trails.recording();
    c.setTextColor(stop ? C_RED : (on ? C_FG : C_FG_DIM));
    c.setCursor(MENU_X + 28, ry + 5);
    c.print(stop ? "Stop trail" : ITEMS[i]);
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 12);
  c.print("up/down  enter=ok  back=close");
}

void MapOverlay::drawOver(UITask& ui, double clat, double clon) {
  GFXcanvas16& c = ui.cv();
  c.setTextSize(1);
  if (_mode == OFF) {
    c.fillRoundRect(CHIP_X, CHIP_Y, CHIP_W, CHIP_H, 4, C_BG_RAISED);
    c.drawRoundRect(CHIP_X, CHIP_Y, CHIP_W, CHIP_H, 4, C_ACCENT);
    c.setTextColor(C_FG);
    c.setCursor(CHIP_X + 9, CHIP_Y + 4);
    c.print("MENU");
    return;
  }
  if (_mode != PICK) return;

  // prominent crosshair: this is the point that gets saved
  const int cx = SCREEN_W / 2, cy = SCREEN_H / 2;
  c.drawCircle(cx, cy, 7, C_ACCENT);
  c.drawCircle(cx, cy, 8, C_BG);
  c.drawFastHLine(cx - 14, cy, 9, C_ACCENT);
  c.drawFastHLine(cx + 6, cy, 9, C_ACCENT);
  c.drawFastVLine(cx, cy - 14, 9, C_ACCENT);
  c.drawFastVLine(cx, cy + 6, 9, C_ACCENT);

  c.fillRoundRect(BAN_X, BAN_Y, BAN_W, BAN_H, 6, C_BG_RAISED);
  c.drawRoundRect(BAN_X, BAN_Y, BAN_W, BAN_H, 6, C_ACCENT);
  c.setTextColor(C_ACCENT);
  c.setCursor(BAN_X + 8, BAN_Y + 6);
  c.print("Set my position");
  char ll[40];
  fmtLatLon(ll, sizeof(ll), clat, clon);
  c.setTextColor(C_FG);
  c.setCursor(BAN_X + 8, BAN_Y + 20);
  c.print(ll);
  // what saving this means
  c.setCursor(BAN_X + 8, BAN_Y + 34);
  if (ui.gpsFix()) {
    c.setTextColor(C_FG_DIM);
    c.print("GPS fix wins; saved as backup");
  } else if (ui.prefs && ui.prefs->advert_loc_policy) {
    c.setTextColor(C_YELLOW);
    c.print("Shared in your adverts");
  } else {
    c.setTextColor(C_FG_DIM);
    c.print("Pan or tap the map");
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(BAN_X + 8, BAN_Y + 48);
  c.print("click/enter=set  back=cancel");

  c.fillRoundRect(SET_X, BTN_Y, BTN_W, BTN_H, 4, C_ACCENT);
  c.setTextColor(C_BG);
  c.setCursor(SET_X + 18, BTN_Y + 8);
  c.print("Set");
  c.drawRoundRect(CAN_X, BTN_Y, BTN_W, BTN_H, 4, C_FG_DIM);
  c.setTextColor(C_FG_DIM);
  c.setCursor(CAN_X + 9, BTN_Y + 8);
  c.print("Cancel");
}

// ---------------------------------------------------------------- actions

void MapOverlay::run(UITask& ui, int item, double& clat, double& clon) {
  switch (item) {
    case 0:   // GPS info
      close();
      ui.go(SCR_GPS);
      break;
    case 1: { // Center on me
      double lat, lon;
      close();
      if (ui.ownPos(lat, lon)) { clat = lat; clon = lon; }
      else ui.toast("No position yet - see GPS info", C_YELLOW);
      break;
    }
    case 2:   // Set my position here
      openPick();
      break;
    case 3:   // Drop pin here (at the crosshair)
      close();
      ui.dropPin(clat, clon);
      break;
    case 4:   // Pins...
      close();
      ui.go(SCR_PINS);
      break;
    case ITEM_TRAIL:   // Start / Stop trail
      close();
      if (ui.trails.recording()) {
        ui.trails.stop(ui);
      } else if (const char* err = ui.trails.start(ui)) {
        ui.toast(err, C_RED);
      } else {
        ui.toast(ui.gpsFix() ? "Recording trail" : "Recording: waiting for GPS", C_GREEN);
      }
      break;
    case 6:   // Trails...
      close();
      ui.go(SCR_TRAILS);
      break;
  }
}

// ---------------------------------------------------------------- pins

#define PIN_HEAD_DY 10      // head centre above the tip
#define PIN_HIT_R   13

uint16_t MapOverlay::pinColor(uint8_t type) {
  switch (type) {
    case WP_CAMP:  return RGB565(70, 170, 70);
    case WP_TRAIL: return C_YELLOW;
    case WP_RPT:   return C_PURPLE;
    default:       return C_RED;
  }
}

void MapOverlay::drawPinIcon(GFXcanvas16& c, int x, int y, uint8_t type, uint16_t outline) {
  const uint16_t col = pinColor(type);
  const int hy = y - PIN_HEAD_DY;
  c.fillCircle(x, hy, 6, outline);                       // contrast ring first
  c.fillTriangle(x - 5, hy + 2, x + 5, hy + 2, x, y + 1, outline);
  c.fillTriangle(x - 4, hy + 2, x + 4, hy + 2, x, y - 1, col);
  c.fillCircle(x, hy, 5, col);
  c.fillCircle(x, hy, 1, outline);
}

static void pinXY(const Waypoint& w, double clat, double clon, float scale, int& x, int& y) {
  double ys = scale / cos(clat * 0.017453292519943295);
  x = (int)lround((w.lon / 1000000.0 - clon) * scale) + SCREEN_W / 2;
  y = SCREEN_H / 2 - (int)lround((w.lat / 1000000.0 - clat) * ys);
}

void MapOverlay::drawPins(UITask& ui, double clat, double clon, float scale, bool labels,
                          uint16_t outline, uint16_t halo) {
  GFXcanvas16& c = ui.cv();
  c.setTextSize(1);
  for (int i = 0; i < ui.pins.count(); i++) {
    const Waypoint* w = ui.pins.at(i);
    int x, y;
    pinXY(*w, clat, clon, scale, x, y);
    if (x < -20 || x > SCREEN_W + 20 || y < -10 || y > SCREEN_H + 20) continue;
    drawPinIcon(c, x, y, w->type, outline);
    if (labels) {
      c.setTextColor(halo);
      c.setCursor(x + 9, y - PIN_HEAD_DY - 2);
      c.print(w->name);
      c.setTextColor(pinColor(w->type));
      c.setCursor(x + 8, y - PIN_HEAD_DY - 3);
      c.print(w->name);
    }
  }
  Sos::drawOnMap(ui, clat, clon, scale);   // received SOS positions (red)
}

int MapOverlay::pinAt(UITask& ui, int px, int py, double clat, double clon, float scale) {
  int best = -1, best_d2 = PIN_HIT_R * PIN_HIT_R + 1;
  for (int i = 0; i < ui.pins.count(); i++) {
    int x, y;
    pinXY(*ui.pins.at(i), clat, clon, scale, x, y);
    int dx = px - x, dy = py - (y - PIN_HEAD_DY / 2);   // anywhere from tip to head
    int d2 = dx * dx + dy * dy;
    if (d2 < best_d2) { best_d2 = d2; best = i; }
  }
  return best;
}

void MapOverlay::confirmPick(UITask& ui, double clat, double clon) {
  ui.setManualPos(clat, clon);
  ui.toast(ui.gpsFix() ? "Saved as backup (GPS fix on)" : "Position set");
  close();
}

// ---------------------------------------------------------------- input

bool MapOverlay::key(UITask& ui, uint8_t k, double& clat, double& clon) {
  switch (_mode) {
    case OFF:
      if (k == 'm' || k == 'M' || k == 0x0D) { openMenu(); return true; }
      return false;
    case MENU:
      if (k == 0x0D) run(ui, _sel, clat, clon);
      else if (k >= '1' && k < '1' + N_ITEMS) run(ui, k - '1', clat, clon);
      else if (k == 0x1B || k == 0x08 || k == 0x7F || k == 'm' || k == 'M') close();
      return true;                      // menu swallows every key
    case PICK:
      if (k == 0x0D) { confirmPick(ui, clat, clon); return true; }
      if (k == 0x1B || k == 0x08 || k == 0x7F) { close(); ui.toast("Cancelled", C_FG_DIM); return true; }
      return false;                     // zoom keys etc. still go to the map
  }
  return false;
}

bool MapOverlay::nav(UITask& ui, NavEvent e, double& clat, double& clon) {
  switch (_mode) {
    case OFF:
      return false;
    case MENU:
      if (e == NAV_UP)   { if (_sel > 0) _sel--; }
      else if (e == NAV_DOWN) { if (_sel < N_ITEMS - 1) _sel++; }
      else if (e == NAV_SELECT || e == NAV_RIGHT) run(ui, _sel, clat, clon);
      else if (e == NAV_BACK || e == NAV_LEFT) close();
      return true;
    case PICK:
      if (e == NAV_SELECT) { confirmPick(ui, clat, clon); return true; }
      if (e == NAV_BACK)   { close(); ui.toast("Cancelled", C_FG_DIM); return true; }
      return false;                     // trackball pans the map under the crosshair
  }
  return false;
}

bool MapOverlay::touch(UITask& ui, const TouchEvent& e, double& clat, double& clon) {
  switch (_mode) {
    case OFF:
      if (e.kind == TouchEvent::TAP && inRect(e.x, e.y, CHIP_X, CHIP_Y, CHIP_W, CHIP_H, 6)) {
        openMenu();
        return true;
      }
      return false;
    case MENU:
      if (e.kind == TouchEvent::TAP) {
        if (inRect(e.x, e.y, MENU_X, MENU_Y + 8, MENU_W, N_ITEMS * MENU_RH)) {
          int i = (e.y - (MENU_Y + 8)) / MENU_RH;
          if (i >= 0 && i < N_ITEMS) { _sel = i; run(ui, i, clat, clon); }
        } else if (!inRect(e.x, e.y, MENU_X, MENU_Y, MENU_W, MENU_H)) {
          close();                      // tap outside the box
        }
      }
      return true;                      // swallow drags/lifts (no swipe-back)
    case PICK:
      if (e.kind == TouchEvent::LONG) return true;
      if (e.kind == TouchEvent::TAP) {
        if (inRect(e.x, e.y, SET_X, BTN_Y, BTN_W, BTN_H, 4)) { confirmPick(ui, clat, clon); return true; }
        if (inRect(e.x, e.y, CAN_X, BTN_Y, BTN_W, BTN_H, 4)) { close(); ui.toast("Cancelled", C_FG_DIM); return true; }
        if (inRect(e.x, e.y, BAN_X, BAN_Y, BAN_W, BAN_H)) return true;   // don't recentre under the banner
      }
      return false;                     // drag / tap-to-recentre still move the map
  }
  return false;
}
