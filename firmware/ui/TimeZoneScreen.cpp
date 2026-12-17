#include "AllScreens.h"
#include "TimeZones.h"
#include <RTClib.h>

/*
 * Settings > Time zone: pick a named zone (daylight saving handled) or a
 * custom fixed offset. Each row shows the time there now; the line under the
 * list says what's in force and when it next changes.
 */

#define TZ_ROW_H 18
#define TZ_TOP   (STATUS_H + 4)
#define TZ_VIS   ((SCREEN_H - TZ_TOP - 34) / TZ_ROW_H)

static const char* const MON[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                   "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };

// rows: 0..count-1 = named zones, count = custom offset
int TimeZoneScreen::rows() const { return Tz::count() + 1; }

void TimeZoneScreen::enter() {
  _sel = ui.set.tz_zone ? ui.set.tz_zone - 1 : Tz::count();
  if (_sel >= rows()) _sel = Tz::count();
  _top = 0;
}

void TimeZoneScreen::tick1s() { ui.requestDraw(); }

void TimeZoneScreen::draw() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Time zone");
  c.setTextSize(1);

  const uint32_t now = ui.epochNow();
  const bool clock_ok = now >= 1000000000;
  const int n = rows(), custom = Tz::count();
  const int active = ui.set.tz_zone ? ui.set.tz_zone - 1 : custom;

  if (_sel < _top) _top = _sel;
  if (_sel >= _top + TZ_VIS) _top = _sel - TZ_VIS + 1;
  for (int r = _top; r < n && r < _top + TZ_VIS; r++) {
    int y = TZ_TOP + (r - _top) * TZ_ROW_H;
    bool sel = r == _sel;
    if (sel) c.drawRoundRect(2, y - 1, SCREEN_W - 4, TZ_ROW_H, 4, C_ACCENT);
    char label[40];
    if (r == custom) snprintf(label, sizeof(label), "Custom offset (UTC%+d)", ui.set.tz_offset);
    else snprintf(label, sizeof(label), "%s", Tz::name(r));
    c.setTextColor(r == active ? C_GREEN : sel ? C_FG : C_FG_DIM);
    c.setCursor(10, y + 4);
    c.print(label);
    if (r == active) { c.setCursor(SCREEN_W - 58, y + 4); c.print("*"); }
    char t[8] = "--:--";
    if (clock_ok) {
      DateTime dt(now + Tz::offsetSec(r == custom ? -1 : r, ui.set.tz_offset, now));
      snprintf(t, sizeof(t), "%02d:%02d", dt.hour(), dt.minute());
    }
    c.setTextColor(sel ? C_FG : C_FG_FAINT);
    c.setCursor(SCREEN_W - 40, y + 4);
    c.print(t);
  }

  // what's in force for the highlighted zone, and when it changes
  char info[64];
  int z = _sel == custom ? -1 : _sel;
  if (!clock_ok) {
    snprintf(info, sizeof(info), "Clock not set yet (GPS, WiFi or the phone app)");
  } else if (z < 0) {
    snprintf(info, sizeof(info), "Fixed UTC%+d all year. L/R changes it.", ui.set.tz_offset);
  } else if (!Tz::hasDst(z)) {
    int32_t off = Tz::offsetSec(z, 0, now) / 60;
    if (off % 60) snprintf(info, sizeof(info), "UTC%+d:%02d all year, no daylight saving", (int)(off / 60), abs((int)(off % 60)));
    else snprintf(info, sizeof(info), "UTC%+d all year, no daylight saving", (int)(off / 60));
  } else {
    uint32_t ch = Tz::nextChange(z, now);
    DateTime d(ch + Tz::offsetSec(z, 0, ch));          // local date after the change
    snprintf(info, sizeof(info), "%s now; %s from %d %s %d", Tz::abbr(z, now), Tz::abbr(z, ch),
             d.day(), MON[d.month() - 1], d.year());
  }
  c.setTextColor(C_GREEN);
  c.setCursor(10, SCREEN_H - 30);
  c.print(info);

  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, SCREEN_H - 12);
  c.print(_sel == custom ? "enter=set  L/R=offset  back" : "up/down  enter=set  back");
}

void TimeZoneScreen::choose() {
  const int custom = Tz::count();
  ui.set.tz_zone = _sel == custom ? 0 : (uint8_t)(_sel + 1);
  ui.saveSettings();
  char msg[48];
  snprintf(msg, sizeof(msg), "Time zone: %s", _sel == custom ? "custom offset" : Tz::name(_sel));
  ui.toast(msg, C_GREEN);
  ui.back();
}

bool TimeZoneScreen::nav(NavEvent e) {
  const int custom = Tz::count();
  switch (e) {
    case NAV_UP:     if (_sel > 0) _sel--; return true;
    case NAV_DOWN:   if (_sel < rows() - 1) _sel++; return true;
    case NAV_SELECT: choose(); return true;
    case NAV_LEFT: case NAV_RIGHT:
      if (_sel != custom) return true;
      ui.set.tz_offset = constrain(ui.set.tz_offset + (e == NAV_RIGHT ? 1 : -1), -12, 14);
      if (ui.set.tz_zone == 0) ui.saveSettings();      // custom is in use: apply now
      return true;
    default: return false;
  }
}

bool TimeZoneScreen::key(uint8_t k) {
  if (k == 0x0D || k == ' ') { choose(); return true; }
  return false;
}

bool TimeZoneScreen::touch(const TouchEvent& e) {
  if (_ts.touch(e, _top, _sel, rows(), TZ_VIS, TZ_ROW_H)) return true;   // drag scrolls
  if (e.kind != TouchEvent::TAP || e.y < TZ_TOP || e.y >= TZ_TOP + TZ_VIS * TZ_ROW_H) return false;
  int r = _top + (e.y - TZ_TOP) / TZ_ROW_H;
  if (r < 0 || r >= rows()) return false;
  _sel = r;
  choose();                                            // one tap sets it
  return true;
}
