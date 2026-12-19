#include "AllScreens.h"
#include "Emoji.h"
#include "../MyMesh.h"
#include <helpers/AdvertDataHelpers.h>
#include <helpers/TxtDataHelpers.h>
#include <math.h>

// ============================================================ Last heard

// 22 at Normal; at Large / Huge the name gets a line of its own (see draw)
static int lhRowH() { return txtList() == 1 ? 22 : 8 + 16 + 8 * txtSub(); }
#define LH_ROW_H (lhRowH())
#define LH_TOP   (STATUS_H + 14)
#define LH_VIS   ((SCREEN_H - LH_TOP) / LH_ROW_H)
static double distKm(double lat1, double lon1, double lat2, double lon2) {
  double dlat = (lat2 - lat1) * 0.0174533;
  double dlon = (lon2 - lon1) * 0.0174533;
  double a = sin(dlat / 2) * sin(dlat / 2) +
             cos(lat1 * 0.0174533) * cos(lat2 * 0.0174533) *
             sin(dlon / 2) * sin(dlon / 2);
  return 6371.0 * 2 * atan2(sqrt(a), sqrt(1 - a));
}
void LastHeardScreen::draw() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Last heard");

  c.setTextSize(1);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, STATUS_H + 4);
  const int ls = txtList(), ss = txtSub();
  if (ls == 1) c.print("station              age   snr  rssi  hops  dist");
  else c.print("station / type age snr rssi hops dist");

  int n = ui.heardCount();
  if (n == 0) {
    c.setTextColor(C_FG_FAINT);
    c.setCursor(66, 110);
    c.print("Nothing heard yet - stay tuned");
    return;
  }

  // keep selection in range
  if (_sel < 0) _sel = 0;
  if (_sel >= n) _sel = n - 1;
  if (_sel < _top) _top = _sel;
  if (_sel >= _top + LH_VIS) _top = _sel - LH_VIS + 1;

  double slat, slon;
  bool have_pos = ui.ownPos(slat, slon);

  for (int i = _top; i < n && i - _top < LH_VIS; i++) {
    const HeardEntry* e = ui.heardAt(i);
    if (!e) continue;
    int y = LH_TOP + (i - _top) * LH_ROW_H;

    bool selected = (i == _sel);
    c.fillRoundRect(2, y, SCREEN_W - 4, LH_ROW_H - 2, 4,
                    selected ? C_ACCENT_DK : C_BG_ALT);

    uint16_t tc = e->type == ADV_TYPE_REPEATER ? C_ORANGE :
                  e->type == ADV_TYPE_ROOM     ? C_PURPLE : C_CYAN;
    c.fillRect(2, y, 3, LH_ROW_H - 2, tc);

    char nm[56];
    // UTF-8: emoji names draw; a line of their own at Large / Huge
    Emo::fit(nm, sizeof(nm), e->name, ls == 1 ? 18 * 6 : SCREEN_W - 10 - 18, ls);
    c.setTextColor(selected ? C_FG : C_FG);
    c.setCursor(10, y + 3);
    c.setTextSize(ls);
    c.print(nm);
    c.setTextSize(1);

    char ago[8];
    ui.fmtAgo(ago, sizeof(ago), e->at);
    char line[64];
    char dist[12] = "-";
    if (have_pos && (e->lat || e->lon)) {
      double d = distKm(slat, slon, e->lat / 1000000.0, e->lon / 1000000.0);
      if (d < 1) snprintf(dist, sizeof(dist), "%dm", (int)(d * 1000));
      else snprintf(dist, sizeof(dist), "%.1fkm", d);
    }
    char hops[8];
    if (e->hops == 0xFF || e->hops == 0) strcpy(hops, "direct");
    else snprintf(hops, sizeof(hops), "%d", e->hops);
    const char* kind = e->type == ADV_TYPE_REPEATER ? "repeater" :
                       e->type == ADV_TYPE_ROOM     ? "room" : "companion";
    float snr = e->snr4 / 4.0f;
    uint16_t qc = snr > 2 ? C_GREEN : snr > -8 ? C_YELLOW : C_RED;
    c.fillCircle(SCREEN_W - 10, y + LH_ROW_H / 2 - 1, 3, qc);

    if (ls == 1) {
      snprintf(line, sizeof(line), "%-5s %-5s %-5d %-5s %s",
               ago, StrHelper::ftoa(e->snr4 / 4.0f), e->rssi, hops, dist);
      c.setTextColor(C_FG_DIM);
      c.setCursor(124, y + 3);
      c.print(line);

      c.setTextColor(C_FG_FAINT);
      c.setCursor(10, y + 12);
      c.print(kind);
    } else {
      // Large / Huge: everything else on one line under the name
      char l2[64];
      snprintf(line, sizeof(line), "%s %s %sdB %d %s %s", kind, ago,
               StrHelper::ftoa(e->snr4 / 4.0f), e->rssi, hops, dist);
      ellipsize(l2, (SCREEN_W - 10 - 18) / (6 * ss) + 1, line);
      c.setTextColor(C_FG_DIM);
      c.setCursor(10, y + 3 + 8 * ls + 2);
      c.setTextSize(ss);
      c.print(l2);
      c.setTextSize(1);
    }
  }

  // hint
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, SCREEN_H - 10);
  c.print("Enter/Select = save as contact");
}

void LastHeardScreen::addSelected() {
  int n = ui.heardCount();
  if (_sel < 0 || _sel >= n) return;

  const HeardEntry* e = ui.heardAt(_sel);
  if (!e) return;

  if (!ui.mesh) return;

  // Already in the mesh contacts table?
  ContactInfo* live = ui.mesh->lookupContactByPubKey(e->prefix, 6);
  if (live) {
    ui.mesh->saveContacts();  // ensure disk matches RAM
    ui.toast("Already in contacts", C_YELLOW);
    return;
  }

  // Need a full ContactInfo from the recent-advert cache (auto-add may be off)
  ContactInfo* recent = ui.findRecentContact(e->prefix);
  if (!recent) {
    ui.toast("Full advert not in memory - wait for another advert", C_YELLOW);
    return;
  }

  if (ui.mesh->addContact(*recent)) {
    ui.mesh->saveContacts();  // was RAM-only before - vanished on reboot
    ui.toast("Contact saved", C_GREEN);
  } else {
    ui.toast("Contact list full", C_RED);
  }
}

bool LastHeardScreen::nav(NavEvent e) {
  int n = ui.heardCount();
  if (n == 0) return false;

  switch (e) {
    case NAV_UP:
      if (_sel > 0) _sel--;
      return true;
    case NAV_DOWN:
      if (_sel < n - 1) _sel++;
      return true;
    case NAV_SELECT:
      addSelected();
      return true;
    default:
      return false;
  }
}

bool LastHeardScreen::key(uint8_t k) {
  if (k == 0x0D) {          // Enter
    addSelected();
    return true;
  }
  return false;
}

bool LastHeardScreen::touch(const TouchEvent& e) {
  if (_ts.touch(e, _top, _sel, ui.heardCount(), LH_VIS, LH_ROW_H)) return true;   // drag scrolls
  if (e.kind != TouchEvent::TAP) return false;
  if (e.y < LH_TOP) return false;

  int row = (e.y - LH_TOP) / LH_ROW_H;
  int idx = _top + row;
  if (idx < 0 || idx >= ui.heardCount()) return false;

  if (idx == _sel) {
    // second tap on the already-selected row -> save
    addSelected();
  } else {
    _sel = idx;
  }
  return true;
}

// ============================================================ Noise floor
//
// Three views, switched with left/right, keys 1/2/3 or a tap:
//   80s  live noise floor trace (4 samples/sec), as before
//   10m  per-minute channel activity for the last 10 minutes
//   1h   the same for the last hour
// Enter, a trackball click or a tap on the "Traffic" chip opens the Traffic log.
// Channel activity comes from UITask's per-minute buckets: estimated airtime
// of every packet we received, our own measured transmit time, packet count
// and the average noise floor.

#define NZ_TAB_Y   (STATUS_H + 3)
#define NZ_TAB_H   13
#define NZ_TAB_X   8
#define NZ_TAB_W   38
#define NZ_TAB_GAP 6

static const char* const NZ_TABS[3] = { "80s", "10m", "1h" };
// "Traffic" chip right of the tabs (tap: open the Traffic log; Enter / click
// do the same on every view)
#define NZ_LOG_X   (NZ_TAB_X + 3 * (NZ_TAB_W + NZ_TAB_GAP))
#define NZ_LOG_W   50

void NoiseScreen::draw() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Noise floor");
  c.setTextSize(1);

  // window tabs
  for (int i = 0; i < 3; i++) {
    int x = NZ_TAB_X + i * (NZ_TAB_W + NZ_TAB_GAP);
    bool sel = i == _view;
    if (sel) {
      c.fillRoundRect(x, NZ_TAB_Y, NZ_TAB_W, NZ_TAB_H, 5, C_ACCENT_DK);
      c.drawRoundRect(x, NZ_TAB_Y, NZ_TAB_W, NZ_TAB_H, 5, C_ACCENT);
    }
    c.setTextColor(sel ? C_FG : C_FG_DIM);
    int tw = strlen(NZ_TABS[i]) * 6;
    c.setCursor(x + (NZ_TAB_W - tw) / 2, NZ_TAB_Y + 3);
    c.print(NZ_TABS[i]);
  }
  c.drawRoundRect(NZ_LOG_X, NZ_TAB_Y, NZ_LOG_W, NZ_TAB_H, 5, C_ACCENT);
  c.setTextColor(C_ACCENT);
  c.setCursor(NZ_LOG_X + (NZ_LOG_W - 7 * 6) / 2, NZ_TAB_Y + 3);
  c.print("Traffic");

  if (_view == 0) drawLive();
  else drawStats(_view == 1 ? 10 : 60);
}

void NoiseScreen::drawLive() {
  GFXcanvas16& c = ui.cv();
  const int GX = 34, GY = STATUS_H + 22, GW = SCREEN_W - GX - 8, GH = 136;
  const int DB_TOP = -60, DB_BOT = -130;   // y-axis range

  c.drawRect(GX, GY, GW, GH, C_FG_FAINT);
  for (int db = DB_TOP; db >= DB_BOT; db -= 10) {
    int y = GY + (DB_TOP - db) * GH / (DB_TOP - DB_BOT);
    c.drawFastHLine(GX, y, GW, C_MAP_GRID);
    char lbl[8];
    snprintf(lbl, sizeof(lbl), "%d", db);
    c.setTextColor(C_FG_FAINT);
    c.setCursor(4, y - 3);
    c.print(lbl);
  }

  int head;
  const int8_t* ring = ui.noiseRing(head);
  int px = -1, py = -1;
  int mn = 0, mx = -200;
  long sum = 0;
  int cnt = 0;
  for (int i = 0; i < NOISE_SAMPLES; i++) {
    int8_t v = ring[(head + i) % NOISE_SAMPLES];
    if (v == -128) continue;
    int x = GX + i * GW / NOISE_SAMPLES;
    int y = GY + (DB_TOP - v) * GH / (DB_TOP - DB_BOT);
    if (y < GY) y = GY;
    if (y > GY + GH) y = GY + GH;
    if (px >= 0) c.drawLine(px, py, x, y, C_ACCENT);
    px = x; py = y;
    if (v < mn) mn = v;
    if (v > mx) mx = v;
    sum += v;
    cnt++;
  }

  // stats footer
  c.setTextColor(C_FG);
  c.setCursor(8, GY + GH + 10);
  char s[80];
  if (cnt) {
    snprintf(s, sizeof(s), "now %d dBm   min %d   max %d   avg %d", ui.lastNoise(), mn, mx, (int)(sum / cnt));
  } else {
    snprintf(s, sizeof(s), "sampling...");
  }
  c.print(s);

  c.setTextColor(C_FG_DIM);
  c.setCursor(8, GY + GH + 24);
  if (ui.lastRxMillis()) {
    snprintf(s, sizeof(s), "last rx: rssi %d dBm  snr %s dB  (%us ago)",
             (int)ui.lastRxRssi(), StrHelper::ftoa(ui.lastRxSnr()),
             (unsigned)((millis() - ui.lastRxMillis()) / 1000));
  } else {
    snprintf(s, sizeof(s), "last rx: none yet");
  }
  c.print(s);

  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, GY + GH + 38);
  c.print("80 s, 4/s. Left/right: 10m, 1h");
  c.setTextColor(C_ACCENT);
  c.setCursor(SCREEN_W - 8 - 18 * 6, GY + GH + 38);
  c.print("Enter: traffic log");
}

// one stat cell: dim label on top, value below
static void nzCell(GFXcanvas16& c, int i, const char* label, const char* value, uint16_t col) {
  const int CY = STATUS_H + 20, CW = 75, CH = 27;
  int x = 4 + i * 79;
  c.fillRoundRect(x, CY, CW, CH, 4, C_BG_ALT);
  c.setTextColor(C_FG_DIM);
  c.setCursor(x + (CW - (int)strlen(label) * 6) / 2, CY + 4);
  c.print(label);
  c.setTextColor(col);
  c.setCursor(x + (CW - (int)strlen(value) * 6) / 2, CY + 16);
  c.print(value);
}

void NoiseScreen::drawStats(int minutes) {
  GFXcanvas16& c = ui.cv();
  int cur, count;
  uint32_t cur_ms;
  const ChanMinute* ring = ui.chanRing(cur, count, cur_ms);
  if (cur_ms > 60000UL) cur_ms = 60000UL;
  int k = count < minutes ? count : minutes;   // buckets with data (incl. running minute)

  // ---- totals over the window
  uint64_t rx = 0, tx = 0, pk = 0;
  int64_t nsum = 0;
  uint32_t ncnt = 0;
  for (int j = 0; j < k; j++) {
    const ChanMinute& b = ring[(cur - j + CHAN_MINUTES) % CHAN_MINUTES];
    rx += b.rx_ms; tx += b.tx_ms; pk += b.pkts;
    nsum += b.nsum; ncnt += b.ncnt;
  }
  uint32_t elapsed = k ? (uint32_t)(k - 1) * 60000UL + cur_ms : 0;
  bool enough = elapsed >= 15000UL;

  char v[16];
  if (ncnt) snprintf(v, sizeof(v), "%d dBm", (int)(nsum / (int64_t)ncnt));
  else snprintf(v, sizeof(v), "--");
  nzCell(c, 0, "FLOOR", v, C_FG);

  uint16_t busy_col = C_FG;
  if (enough) {
    uint32_t pm = (uint32_t)((rx + tx) * 1000ULL / elapsed);
    if (pm > 1000) pm = 1000;
    snprintf(v, sizeof(v), "%u.%u%%", (unsigned)(pm / 10), (unsigned)(pm % 10));
    busy_col = pm < 100 ? C_GREEN : pm < 250 ? C_YELLOW : pm < 500 ? C_ORANGE : C_RED;
  } else {
    snprintf(v, sizeof(v), "--");
  }
  nzCell(c, 1, "BUSY", v, busy_col);

  if (enough) {
    uint32_t t = (uint32_t)(pk * 600000ULL / elapsed);   // tenths of packets/min
    snprintf(v, sizeof(v), "%u.%u", (unsigned)(t / 10), (unsigned)(t % 10));
  } else {
    snprintf(v, sizeof(v), "--");
  }
  nzCell(c, 2, "PKT/MIN", v, C_FG);

  if (enough) {
    uint32_t pm = (uint32_t)(tx * 1000ULL / elapsed);
    if (pm > 1000) pm = 1000;
    snprintf(v, sizeof(v), "%u.%u%%", (unsigned)(pm / 10), (unsigned)(pm % 10));
  } else {
    snprintf(v, sizeof(v), "--");
  }
  nzCell(c, 3, "OUR TX", v, C_ORANGE);

  // how much of the window we have so far
  char s[48];
  if (k < minutes) {
    unsigned have = (unsigned)(elapsed / 60000UL);
    snprintf(s, sizeof(s), "%u of %d min so far", have, minutes);
  } else {
    snprintf(s, sizeof(s), "last %d min", minutes);
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(SCREEN_W - 8 - (int)strlen(s) * 6, NZ_TAB_Y + 3);
  c.print(s);

  // ---- per-minute busy bars (heard airtime + our tx stacked)
  const int GX = 34, GY = STATUS_H + 54, GW = SCREEN_W - GX - 8, GH = 104;
  int max_pm = 0;
  uint16_t bar_rx[CHAN_MINUTES], bar_tx[CHAN_MINUTES];   // per mille, slot order
  for (int slot = 0; slot < minutes; slot++) {
    bar_rx[slot] = bar_tx[slot] = 0;
    int j = minutes - 1 - slot;            // minutes ago
    if (j >= k) continue;
    const ChanMinute& b = ring[(cur - j + CHAN_MINUTES) % CHAN_MINUTES];
    uint32_t den = j == 0 ? (cur_ms < 15000UL ? 15000UL : cur_ms) : 60000UL;
    uint32_t r = (uint32_t)((uint64_t)b.rx_ms * 1000ULL / den);
    uint32_t t = (uint32_t)((uint64_t)b.tx_ms * 1000ULL / den);
    if (r > 1000) r = 1000;
    if (t > 1000 - r) t = 1000 - r;
    bar_rx[slot] = r; bar_tx[slot] = t;
    if ((int)(r + t) > max_pm) max_pm = r + t;
  }
  static const int SCALES[] = { 5, 10, 25, 50, 100 };   // percent
  int scale = 100;
  for (int i = 0; i < 5; i++) if (SCALES[i] * 10 >= max_pm) { scale = SCALES[i]; break; }

  c.drawRect(GX, GY, GW, GH, C_FG_FAINT);
  c.drawFastHLine(GX + 1, GY + GH / 2, GW - 2, C_MAP_GRID);
  c.setTextColor(C_FG_FAINT);
  snprintf(s, sizeof(s), "%d%%", scale);
  c.setCursor(4, GY);
  c.print(s);
  if (scale % 2 == 0) snprintf(s, sizeof(s), "%d%%", scale / 2);
  else snprintf(s, sizeof(s), "%d.5", scale / 2);
  c.setCursor(4, GY + GH / 2 - 3);
  c.print(s);
  c.setCursor(4, GY + GH - 8);
  c.print("0");

  int inner_h = GH - 2;
  for (int slot = 0; slot < minutes; slot++) {
    int x0 = GX + 1 + slot * (GW - 2) / minutes;
    int x1 = GX + 1 + (slot + 1) * (GW - 2) / minutes;
    int w = x1 - x0 - 1;
    if (w < 1) w = 1;
    int hr = (int)((uint32_t)bar_rx[slot] * inner_h / (scale * 10));
    int ht = (int)((uint32_t)(bar_rx[slot] + bar_tx[slot]) * inner_h / (scale * 10)) - hr;
    if (hr > inner_h) hr = inner_h;
    if (hr + ht > inner_h) ht = inner_h - hr;
    if (hr == 0 && bar_rx[slot]) hr = 1;   // show that something was heard
    if (hr > 0) c.fillRect(x0, GY + 1 + inner_h - hr, w, hr, C_CYAN);
    if (ht > 0) c.fillRect(x0, GY + 1 + inner_h - hr - ht, w, ht, C_ORANGE);
  }

  // ---- per-minute average noise floor strip
  const int FY = GY + GH + 6, FH = 22;
  int fmin = 0, fmax = -200;
  int favg[CHAN_MINUTES];
  for (int slot = 0; slot < minutes; slot++) {
    favg[slot] = 1;                       // 1 = no data
    int j = minutes - 1 - slot;
    if (j >= k) continue;
    const ChanMinute& b = ring[(cur - j + CHAN_MINUTES) % CHAN_MINUTES];
    if (!b.ncnt) continue;
    int a = (int)(b.nsum / (int32_t)b.ncnt);
    favg[slot] = a;
    if (a < fmin) fmin = a;
    if (a > fmax) fmax = a;
  }
  c.drawRect(GX, FY, GW, FH, C_FG_FAINT);
  if (fmax >= fmin) {
    if (fmax - fmin < 6) { int mid = (fmax + fmin) / 2; fmax = mid + 3; fmin = mid - 3; }
    c.setTextColor(C_FG_FAINT);
    snprintf(s, sizeof(s), "%d", fmax);
    c.setCursor(4, FY);
    c.print(s);
    snprintf(s, sizeof(s), "%d", fmin);
    c.setCursor(4, FY + FH - 8);
    c.print(s);
    int ih = FH - 4;
    for (int slot = 0; slot < minutes; slot++) {
      if (favg[slot] > 0) continue;
      int x0 = GX + 1 + slot * (GW - 2) / minutes;
      int x1 = GX + 1 + (slot + 1) * (GW - 2) / minutes;
      int w = x1 - x0 - 1;
      if (w < 1) w = 1;
      int y = FY + 2 + (fmax - favg[slot]) * ih / (fmax - fmin);
      c.fillRect(x0, y - 1, w, 2, C_PURPLE);
    }
  }

  // ---- x axis, legend, hint
  int ay = FY + FH + 3;
  c.setTextColor(C_FG_FAINT);
  snprintf(s, sizeof(s), "-%dm", minutes);
  c.setCursor(GX, ay);
  c.print(s);
  snprintf(s, sizeof(s), "-%dm", minutes / 2);
  c.setCursor(GX + GW / 2 - (int)strlen(s) * 3, ay);
  c.print(s);
  c.setCursor(GX + GW - 18, ay);
  c.print("now");

  int ly = ay + 12;
  c.fillRect(8, ly, 6, 6, C_CYAN);
  c.setTextColor(C_FG_DIM);
  c.setCursor(17, ly - 1);
  c.print("heard (est.)");
  c.fillRect(98, ly, 6, 6, C_ORANGE);
  c.setCursor(107, ly - 1);
  c.print("our tx");
  c.fillRect(152, ly + 2, 6, 2, C_PURPLE);
  c.setCursor(161, ly - 1);
  c.print("floor/min");
  c.setTextColor(C_FG_FAINT);
  c.setCursor(230, ly - 1);
  c.print("1/2/3, </>");
}

bool NoiseScreen::key(uint8_t k) {
  if (k == 0x0D) { ui.go(SCR_TRAFFIC); return true; }   // Enter: Traffic log
  if (k >= '1' && k <= '3') {
    _view = k - '1';
    return true;
  }
  return false;   // backspace etc. -> global back
}

bool NoiseScreen::nav(NavEvent e) {
  if (e == NAV_SELECT) { ui.go(SCR_TRAFFIC); return true; }   // click: Traffic log
  // clamp instead of wrapping so an over-eager trackball cannot skip around
  if (e == NAV_LEFT)  { if (_view > 0) _view--; return true; }
  if (e == NAV_RIGHT) { if (_view < 2) _view++; return true; }
  return false;
}

bool NoiseScreen::touch(const TouchEvent& e) {
  if (e.kind != TouchEvent::TAP) return false;
  if (e.y >= NZ_TAB_Y - 2 && e.y < NZ_TAB_Y + NZ_TAB_H + 2) {
    for (int i = 0; i < 3; i++) {
      int x = NZ_TAB_X + i * (NZ_TAB_W + NZ_TAB_GAP);
      if (e.x >= x && e.x < x + NZ_TAB_W) { _view = i; return true; }
    }
    // "Traffic" chip right of the tabs: open the Traffic log
    if (e.x >= NZ_LOG_X - 3 && e.x < NZ_LOG_X + NZ_LOG_W + 3) { ui.go(SCR_TRAFFIC); return true; }
  }
  if (e.y < STATUS_H) return false;
  _view = (_view + 1) % 3;   // tap elsewhere: next window
  return true;
}

// ============================================================ Trace route

#define TRC_TOP   (STATUS_H + 20)
#define TRC_ROW_H 17
#define TRC_VIS   12

void TraceScreen::enter() {
  rebuild();
  _picking = ui.trace.tag == 0;
}

void TraceScreen::rebuild() {
  _n = 0;
  int n = ui.mesh->getNumContacts();
  for (int i = 0; i < n && _n < 24; i++) {
    ContactInfo ct;
    if (!ui.mesh->getContactByIdx(i, ct)) continue;
    uint8_t route[MAX_PATH_SIZE], enc = 0;
    if (!ui.mesh->getRouteTo(ct, route, enc)) continue;     // need a known route
    const bool relays = ct.type == ADV_TYPE_REPEATER || ct.type == ADV_TYPE_ROOM;
    if (!relays && (enc & 63) == 0) continue;   // chat node in direct range: nothing answers
    memcpy(_prefixes[_n], ct.id.pub_key, 6);
    StrHelper::strncpy(_names[_n], ct.name, sizeof(_names[_n]));
    _hops[_n] = enc & 63;
    _n++;
  }
  if (_sel >= _n) _sel = _n ? _n - 1 : 0;
}

void TraceScreen::draw() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Trace route");
  c.setTextSize(1);

  if (_picking) {
    c.setTextColor(C_FG_DIM);
    c.setCursor(6, STATUS_H + 6);
    c.print("Pick a target (repeaters, or nodes beyond one):");
    if (_n == 0) {
      c.setTextColor(C_FG_FAINT);
      c.setCursor(40, 110);
      c.print("No contacts with a known route yet.");
      c.setCursor(40, 124);
      c.print("Wait for adverts, or message someone.");
      return;
    }
    // up to 24 targets, 12 on screen: scroll to keep the selection in view
    if (_sel < _top) _top = _sel;
    if (_sel >= _top + TRC_VIS) _top = _sel - TRC_VIS + 1;
    if (_top > _n - TRC_VIS) _top = _n > TRC_VIS ? _n - TRC_VIS : 0;
    if (_top < 0) _top = 0;
    for (int i = _top; i < _n && i < _top + TRC_VIS; i++) {
      int y = TRC_TOP + (i - _top) * TRC_ROW_H;
      bool sel = i == _sel;
      if (sel) c.fillRoundRect(4, y - 2, SCREEN_W - 8, 16, 4, C_BG_RAISED);
      c.setTextColor(sel ? C_FG : C_FG_DIM);
      c.setCursor(10, y);
      c.print(_names[i]);
      char h[16];
      snprintf(h, sizeof(h), "%d hops", _hops[i]);
      c.setCursor(SCREEN_W - 70, y);
      c.print(h);
    }
    return;
  }

  // waiting / result view
  TraceResult& tr = ui.trace;
  c.setTextColor(C_FG);
  c.setCursor(6, STATUS_H + 8);
  char hd[48];
  snprintf(hd, sizeof(hd), "Target: %s", tr.target);
  c.print(hd);

  if (!tr.valid) {
    uint32_t waited = (millis() - tr.sent_millis) / 1000;
    c.setTextColor(waited > 30 ? C_RED : C_YELLOW);
    c.setCursor(6, STATUS_H + 26);
    char w[48];
    snprintf(w, sizeof(w), waited > 30 ? "No response (%us). r = retry" : "Waiting for response... %us", (unsigned)waited);
    c.print(w);
    return;
  }

  c.setTextColor(C_GREEN);
  c.setCursor(6, STATUS_H + 26);
  char rt[48];
  snprintf(rt, sizeof(rt), "Round trip complete - %d hop%s", tr.hops, tr.hops == 1 ? "" : "s");
  c.print(rt);
  if (tr.to_last_repeater) {
    c.setTextColor(C_FG_FAINT);
    c.setCursor(6, STATUS_H + 38);
    c.print("(chat nodes don't relay: turned at the last repeater)");
  }

  // per-hop SNR: the signal each repeater heard, out and back
  int y = STATUS_H + 52;
  const int row = tr.hops > 9 ? 12 : 16;
  const int fit = (SCREEN_H - 32 - y) / row;
  const int shown = tr.hops > fit ? fit - 1 : tr.hops;
  for (int i = 0; i < shown; i++) {
    float snr = tr.snrs[i] / 4.0f;
    c.setTextColor(C_FG_DIM);
    c.setCursor(10, y);
    char hop[40];
    if (tr.names[i][0]) snprintf(hop, sizeof(hop), "%2d %.11s", i + 1, tr.names[i]);
    else                snprintf(hop, sizeof(hop), "%2d [%02X]", i + 1, tr.hashes[i]);
    c.print(hop);

    int bw = (int)((snr + 20) * 4);   // -20..+10 dB -> 0..120px
    if (bw < 2) bw = 2;
    if (bw > 120) bw = 120;
    uint16_t bc = snr > 2 ? C_GREEN : snr > -8 ? C_YELLOW : C_RED;
    c.fillRoundRect(120, y - 1, bw, 9, 3, bc);
    char sv[16];
    snprintf(sv, sizeof(sv), "%s dB", StrHelper::ftoa(snr));
    c.setTextColor(C_FG);
    c.setCursor(126 + bw, y);
    c.print(sv);
    y += row;
  }
  if (shown < tr.hops) {
    c.setTextColor(C_FG_FAINT);
    c.setCursor(10, y);
    char more[24];
    snprintf(more, sizeof(more), "+%d more hops", tr.hops - shown);
    c.print(more);
    y += row;
  }
  c.setTextColor(C_FG_DIM);
  c.setCursor(10, y + 4);
  char fs[40];
  snprintf(fs, sizeof(fs), "final leg to us: %s dB", StrHelper::ftoa(tr.final_snr));
  c.print(fs);

  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, SCREEN_H - 12);
  c.print("r = trace again   n = new target");
}

bool TraceScreen::key(uint8_t k) {
  if (k == 'n') { _picking = true; rebuild(); return true; }
  if (k == 'r' && ui.trace.target[0]) {
    ContactInfo* c2 = ui.mesh->lookupContactByPubKey(_prefixes[_sel], 6);
    if (c2) ui.startTrace(*c2);
    return true;
  }
  if (k == 0x0D && _picking && _n) {
    ContactInfo* c2 = ui.mesh->lookupContactByPubKey(_prefixes[_sel], 6);
    if (c2 && ui.startTrace(*c2)) _picking = false;
    return true;
  }
  return false;
}

// Picker only: drag scrolls the targets (pick one with the trackball / Enter).
bool TraceScreen::touch(const TouchEvent& e) {
  if (_picking && _ts.touch(e, _top, _sel, _n, TRC_VIS, TRC_ROW_H)) return true;
  return false;
}

bool TraceScreen::nav(NavEvent e) {
  if (!_picking) {
    if (e == NAV_SELECT) { _picking = true; rebuild(); return true; }
    return false;
  }
  switch (e) {
    case NAV_UP:   if (_sel > 0) _sel--; return true;
    case NAV_DOWN: if (_sel < _n - 1) _sel++; return true;
    case NAV_SELECT: {
      if (_n) {
        ContactInfo* c2 = ui.mesh->lookupContactByPubKey(_prefixes[_sel], 6);
        if (c2 && ui.startTrace(*c2)) _picking = false;
      }
      return true;
    }
    default: return false;
  }
}
