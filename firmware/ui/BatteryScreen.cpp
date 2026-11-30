#include "AllScreens.h"
#include "BatteryLog.h"
#include "../Battery.h"

/*
 * Battery (Settings > Battery): level, voltage, estimated time left, drain
 * rate, time on battery, screen-on share, Power saver, and a 6 h / 24 h /
 * 7 day graph of the level with time on USB power marked underneath.
 */

#define BG_X0 32
#define BG_X1 (SCREEN_W - 8)
#define BG_Y0 120
#define BG_Y1 200

static const int   RANGE_SAMPLES[3] = { 6 * 12, 24 * 12, 7 * 24 * 12 };   // 5-min samples
static const char* RANGE_LEFT[3]    = { "-6h", "-24h", "-7d" };
static const char* RANGE_MID[3]     = { "-3h", "-12h", "-3.5d" };
static const char* RANGE_NAME[3]    = { "6 h", "24 h", "7 days" };

static uint16_t levelColor(int pct) {
  return pct > 30 ? C_GREEN : pct > 15 ? C_YELLOW : C_RED;
}

void BatteryScreen::enter() { }

void BatteryScreen::tick1s() { ui.requestDraw(); }

static void card(GFXcanvas16& c, int x, int y, int w, const char* title, const char* value, uint16_t vcol) {
  c.fillRoundRect(x, y, w, 30, 4, C_BG_ALT);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(x + (w - (int)strlen(title) * 6) / 2, y + 4);
  c.print(title);
  c.setTextColor(vcol);
  c.setCursor(x + (w - (int)strlen(value) * 6) / 2, y + 17);
  c.print(value);
}

void BatteryScreen::draw() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Battery");
  c.setTextSize(1);

  const bool chg = Battery::charging();
  const int pct = Battery::percent();
  const int mv = Battery::milliVolts();

  // big level
  c.setTextSize(4);
  c.setCursor(10, STATUS_H + 10);
  if (chg) {
    c.setTextColor(C_YELLOW);
    c.print("USB");
  } else if (pct >= 0) {
    c.setTextColor(levelColor(pct));
    c.printf("%d%%", pct);
  } else {
    c.setTextColor(C_FG_FAINT);
    c.print("--%");
  }
  c.setTextSize(1);

  // voltage and time left
  const int tx = 122;
  char line[48];
  c.setTextColor(C_FG);
  c.setCursor(tx, STATUS_H + 8);
  snprintf(line, sizeof(line), "%d.%02d V - %s", mv / 1000, (mv % 1000) / 10, chg ? "on USB power" : "on battery");
  c.print(line);
  c.setCursor(tx, STATUS_H + 22);
  int h10 = BattLog::hoursLeftX10();
  if (chg) {
    c.setTextColor(C_YELLOW);
    c.print("Charging");
    c.setTextColor(C_FG_DIM);
    c.setCursor(tx, STATUS_H + 36);
    c.print("the level shows after unplugging");
  } else if (h10 >= 999) {
    c.setTextColor(C_GREEN);
    c.print("More than 99 h left");
    c.setTextColor(C_FG_DIM);
    c.setCursor(tx, STATUS_H + 36);
    c.print("at the last hour's use");
  } else if (h10 >= 0) {
    c.setTextColor(h10 >= 30 ? C_GREEN : h10 >= 10 ? C_YELLOW : C_RED);
    if (h10 >= 100) snprintf(line, sizeof(line), "About %d h left", (h10 + 5) / 10);
    else snprintf(line, sizeof(line), "About %d.%d h left", h10 / 10, h10 % 10);
    c.print(line);
    c.setTextColor(C_FG_DIM);
    c.setCursor(tx, STATUS_H + 36);
    c.print("at the last hour's use");
  } else {
    c.setTextColor(C_FG_DIM);
    c.print("Working out time left...");
    c.setCursor(tx, STATUS_H + 36);
    snprintf(line, sizeof(line), "needs 1 h on battery (%d min)", BattLog::estimateMinutes());
    c.print(line);
  }

  // cards
  char v[16];
  const int cy = STATUS_H + 54, cw = 74, gap = 4;
  int cx = 6;
  float d = BattLog::drainPerHour();
  if (d >= 0) snprintf(v, sizeof(v), "%d.%d%%/h", (int)d, (int)(d * 10) % 10); else strcpy(v, "--");
  card(c, cx, cy, cw, "DRAIN", v, C_FG); cx += cw + gap;
  int mob = BattLog::minutesOnBattery();
  if (mob >= 0) snprintf(v, sizeof(v), "%dh %02dm", mob / 60, mob % 60); else strcpy(v, "--");
  card(c, cx, cy, cw, "ON BATTERY", v, C_FG); cx += cw + gap;
  int so = BattLog::screenOnPct();
  if (so >= 0) snprintf(v, sizeof(v), "%d%%", so); else strcpy(v, "--");
  card(c, cx, cy, cw, "SCREEN ON", v, C_FG); cx += cw + gap;
  bool saver = ui.set.ui_flags & UIF_PWRSAVE;
  card(c, cx, cy, cw, "POWER SAVER", saver ? "On" : "Off", saver ? C_CYAN : C_FG_DIM);

  // graph frame, 25% grid lines (dotted), labels
  c.drawRect(BG_X0, BG_Y0, BG_X1 - BG_X0 + 1, BG_Y1 - BG_Y0 + 1, C_FG_FAINT);
  for (int q = 1; q < 4; q++) {
    int gy = BG_Y1 - (BG_Y1 - BG_Y0) * q / 4;
    for (int gx = BG_X0 + 2; gx < BG_X1; gx += 4) c.drawPixel(gx, gy, C_FG_FAINT);
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, BG_Y0);      c.print("100");
  c.setCursor(14, BG_Y1 - 7); c.print("0%");
  c.setCursor(BG_X0, BG_Y1 + 4);                                   c.print(RANGE_LEFT[_range]);
  c.setCursor((BG_X0 + BG_X1) / 2 - (int)strlen(RANGE_MID[_range]) * 3, BG_Y1 + 4); c.print(RANGE_MID[_range]);
  c.setCursor(BG_X1 - 18, BG_Y1 + 4);                              c.print("now");

  // plot: newest sample at the right edge
  const int n = RANGE_SAMPLES[_range];
  const int w = BG_X1 - BG_X0 - 2;
  int have = BattLog::historyCount();
  if (have > n) have = n;
  int px = -1, py = -1;
  for (int i = 0; i < have; i++) {
    uint8_t s = BattLog::historyAt(i);
    int x = BG_X1 - 1 - (int)((long)i * w / (n - 1));
    if (s & 0x80) {                              // on USB: yellow mark along the bottom
      c.drawFastVLine(x, BG_Y1 - 3, 3, C_YELLOW);
      px = -1;
      continue;
    }
    int p = s & 0x7F;
    if (p > 100) { px = -1; continue; }
    int y = BG_Y1 - 1 - p * (BG_Y1 - BG_Y0 - 2) / 100;
    if (px >= 0) c.drawLine(px, py, x, y, C_GREEN);
    else c.drawPixel(x, y, C_GREEN);
    px = x; py = y;
  }
  if (have <= 1) {
    c.setTextColor(C_FG_DIM);
    c.setCursor(BG_X0 + 40, (BG_Y0 + BG_Y1) / 2 - 4);
    c.print("The graph fills in every 5 minutes");
  }

  // footer
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, SCREEN_H - 12);
  snprintf(line, sizeof(line), "L/R range: %s   yellow = on USB", RANGE_NAME[_range]);
  c.print(line);
}

bool BatteryScreen::nav(NavEvent e) {
  if (e == NAV_LEFT)  { _range = (_range + 2) % 3; return true; }
  if (e == NAV_RIGHT || e == NAV_SELECT) { _range = (_range + 1) % 3; return true; }
  return false;
}

bool BatteryScreen::key(uint8_t k) {
  if (k == '1') { _range = 0; return true; }
  if (k == '2') { _range = 1; return true; }
  if (k == '3') { _range = 2; return true; }
  return false;
}

bool BatteryScreen::touch(const TouchEvent& e) {
  // tap the graph to switch range
  if (e.kind == TouchEvent::TAP && e.y >= BG_Y0 && e.y <= BG_Y1 + 12) { _range = (_range + 1) % 3; return true; }
  return false;
}
