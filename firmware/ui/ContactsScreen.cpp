#include "AllScreens.h"
#include "Emoji.h"
#include "../MyMesh.h"
#include <helpers/AdvertDataHelpers.h>
#include <algorithm>
#include <math.h>
#include <string.h>

/*
 * Contacts list.
 *
 *  List:    type = filter, Enter = contact menu, '*' = favourite, trackball
 *           right (or a tap on the sort chip) = list menu: sort, show (type
 *           filter), select many, remove old, own QR. Long press = select.
 *  Select:  Enter / tap ticks a contact; a = all shown, n = none,
 *           d = remove the ticked ones (one confirm), Esc = done.
 *  Pages:   details, nickname editor, remove confirm (full screen).
 *
 * Favourites (MeshCore's flag) are listed first with a star. Nicknames,
 * the sort / show choice and the clean-up live in ui.cprefs (ContactPrefs).
 */

// Row: name line + path/age line, taller at Large / Huge text (24 at Normal)
static int rowH() { return 8 + 8 * txtList() + 8 * txtSub(); }
#define ROW_H     (rowH())
#define FILT_H    18
#define LIST_TOP  (STATUS_H + 1 + FILT_H)
#define VISIBLE   ((SCREEN_H - LIST_TOP - 11) / ROW_H)   // 8 rows at Normal; the 11 px under them hold the key hint
#define HINT_Y    (SCREEN_H - 9)
#define CHIP_X    (SCREEN_W - 92)   // filter row: the sort / show chip, a tap opens the list menu
#define MENU_ROW  16
#define MENU_VIS  12
#define MENU_W    180

// confirm page buttons
#define CB_Y   168
#define CB_W   120
#define CB_H   28
#define CB_CAN_X 30
#define CB_DEL_X (SCREEN_W - 30 - CB_W)
// nickname page buttons (same row)
#define NB_SAVE_X CB_DEL_X
#define NB_CAN_X  CB_CAN_X

// Menu entries. The contact menu keeps the old order at the top.
enum : uint8_t {
  A_MSG = 0, A_CALL, A_PATH, A_TRACE, A_TELEM, A_RESET, A_SHARE0, A_REMOVE, A_BLOCK,
  A_FAV, A_NICK, A_DETAILS, A_QR, A_SELECT, A_LISTMENU,
  L_SORT, L_SHOW, L_STALE, L_MYQR,                   // list menu (with A_SELECT)
  S_REMOVE, S_ALL, S_NONE, S_DONE,                   // select-mode menu
};

static const uint8_t STALE_DAYS[] = { 7, 14, 30, 60, 90 };
#define N_STALE ((int)sizeof(STALE_DAYS))

struct ContactsScreen::SortRow {
  int16_t  idx;         // contact index
  uint8_t  type;
  uint8_t  fav;
  uint8_t  pfx[6];      // key prefix: keeps the highlight / marks on the right contact
  uint32_t heard;       // lastmod (our clock)
  uint32_t dist;        // metres from us, UINT32_MAX = unknown
  char     key[16];     // lower-case shown name, for the name sort
};

// case-insensitive substring match
static bool nameMatches(const char* name, const char* filt) {
  if (!filt || !filt[0]) return true;
  if (!name) return false;
  for (const char* p = name; *p; p++) {
    const char* a = p;
    const char* b = filt;
    while (*a && *b) {
      char ca = *a, cb = *b;
      if (ca >= 'A' && ca <= 'Z') ca = ca - 'A' + 'a';
      if (cb >= 'A' && cb <= 'Z') cb = cb - 'A' + 'a';
      if (ca != cb) break;
      a++; b++;
    }
    if (!*b) return true;
  }
  return false;
}

static bool isBackKey(uint8_t k) { return k == 0x1B || k == 0x08 || k == 0x7F || k == '`'; }

static bool inRect(int x, int y, int rx, int ry, int rw, int rh) {
  return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static uint16_t typeColor(uint8_t t) {
  return t == ADV_TYPE_REPEATER ? C_ORANGE :
         t == ADV_TYPE_ROOM     ? C_PURPLE :
         t == ADV_TYPE_SENSOR   ? C_YELLOW : C_CYAN;
}

static const char* typeName(uint8_t t) {
  switch (t) {
    case ADV_TYPE_CHAT:     return "Chat node";
    case ADV_TYPE_REPEATER: return "Repeater";
    case ADV_TYPE_ROOM:     return "Room server";
    case ADV_TYPE_SENSOR:   return "Sensor";
    default:                return "Unknown";
  }
}

// short names for the chip in the filter row
static const char* sortShort(uint8_t s) {
  static const char* N[CS_COUNT] = { "added", "name", "heard", "dist", "type" };
  return s < CS_COUNT ? N[s] : "?";
}
static const char* showShort(uint8_t s) {
  static const char* N[CW_COUNT] = { "all", "chat", "rptr", "room", "sens", "fav" };
  return s < CW_COUNT ? N[s] : "?";
}

static uint32_t distM(double lat1, double lon1, double lat2, double lon2) {
  const double d2r = M_PI / 180.0;
  double dlon = lon2 - lon1;
  if (dlon > 180) dlon -= 360;
  if (dlon < -180) dlon += 360;
  double x = dlon * d2r * cos((lat1 + lat2) * 0.5 * d2r);
  double y = (lat2 - lat1) * d2r;
  double d = 6371000.0 * sqrt(x * x + y * y);
  return d > 4.0e9 ? 4000000000UL : (uint32_t)d;
}

static void fmtDist(char* out, size_t n, uint32_t m) {
  if (m < 1000)        snprintf(out, n, "%um", (unsigned)m);
  else if (m < 100000) snprintf(out, n, "%u.%ukm", (unsigned)(m / 1000), (unsigned)((m % 1000) / 100));
  else                 snprintf(out, n, "%ukm", (unsigned)(m / 1000));
}

// distance from us to a contact with a position, false if either is unknown
static bool contactDist(UITask& ui, const ContactInfo& ct, uint32_t& m) {
  double lat, lon;
  if ((!ct.gps_lat && !ct.gps_lon) || !ui.ownPos(lat, lon)) return false;
  m = distM(lat, lon, ct.gps_lat / 1000000.0, ct.gps_lon / 1000000.0);
  return true;
}

// 5-pointed star, centre (cx, cy), outer radius r
static void drawStar(GFXcanvas16& c, int cx, int cy, int r, uint16_t col) {
  static const float OX[5] = { 0.0f, 0.951f, 0.588f, -0.588f, -0.951f };
  static const float OY[5] = { -1.0f, -0.309f, 0.809f, 0.809f, -0.309f };
  static const float IX[5] = { 0.588f, 0.951f, 0.0f, -0.951f, -0.588f };
  static const float IY[5] = { -0.809f, 0.309f, 1.0f, 0.309f, -0.809f };
  const float ri = r * 0.45f;
  for (int k = 0; k < 5; k++) {
    int ox = cx + (int)lroundf(OX[k] * r), oy = cy + (int)lroundf(OY[k] * r);
    int ax = cx + (int)lroundf(IX[k] * ri), ay = cy + (int)lroundf(IY[k] * ri);
    int j = (k + 4) % 5;
    int bx = cx + (int)lroundf(IX[j] * ri), by = cy + (int)lroundf(IY[j] * ri);
    c.fillTriangle(cx, cy, ox, oy, ax, ay, col);
    c.fillTriangle(cx, cy, ox, oy, bx, by, col);
  }
}

// ---------------------------------------------------------------- list build

void ContactsScreen::rebuildFilter(bool keep_sel) {
  // remember the highlighted contact, so a re-sort doesn't move the highlight
  uint8_t keep[6];
  bool have_keep = keep_sel && _rows && _sel >= 0 && _sel < _fn;
  if (have_keep) memcpy(keep, _rows[_sel].pfx, 6);

  _fn = 0;
  _built_ms = millis();
  _built_n = ui.mesh ? ui.mesh->getNumContacts() : 0;
  if (!ui.mesh) return;
  if (!_rows)
    _rows = (SortRow*)heap_caps_calloc(FMAP_MAX, sizeof(SortRow), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  // Always keep filter NUL-terminated; only apply when user typed something
  if (_flen < 0) _flen = 0;
  if (_flen >= (int)sizeof(_filter)) _flen = (int)sizeof(_filter) - 1;
  _filter[_flen] = 0;

  const uint8_t sort = ui.cprefs.sort();
  const uint8_t show = ui.cprefs.show();
  double olat = 0, olon = 0;
  const bool own = sort == CS_DIST && ui.ownPos(olat, olon);
  int n = ui.mesh->getNumContacts();
  const char* filt = (_flen > 0) ? _filter : "";
  ContactInfo ct;
  for (int i = 0; i < n && _fn < FMAP_MAX; i++) {
    if (!ui.mesh->getContactByIdx(i, ct)) continue;
    // Skip transient/anon slots (not real saved contacts)
    if (ct.type == ADV_TYPE_NONE) continue;
    if (!ContactPrefs::showMatches(show, ct)) continue;
    const char* nk = ui.cprefs.nick(ct.id.pub_key);
    if (!nameMatches(ct.name[0] ? ct.name : "?", filt) && !(nk && nameMatches(nk, filt))) continue;
    if (_rows) {
      SortRow& r = _rows[_fn];
      r.idx = (int16_t)i;
      r.type = ct.type;
      r.fav = ContactPrefs::isFav(ct) ? 1 : 0;
      memcpy(r.pfx, ct.id.pub_key, 6);
      r.heard = ct.lastmod;
      r.dist = UINT32_MAX;
      if (own && (ct.gps_lat || ct.gps_lon))
        r.dist = distM(olat, olon, ct.gps_lat / 1000000.0, ct.gps_lon / 1000000.0);
      const char* shown = nk ? nk : ct.name;
      int k = 0;
      for (; shown[k] && k < (int)sizeof(r.key) - 1; k++) {
        char ch = shown[k];
        r.key[k] = (ch >= 'A' && ch <= 'Z') ? (char)(ch - 'A' + 'a') : ch;
      }
      r.key[k] = 0;
    }
    _fmap[_fn++] = i;
  }

  if (_rows && _fn > 1) {
    // favourites first, then the chosen order; ties keep the table order
    std::sort(_rows, _rows + _fn, [sort](const SortRow& a, const SortRow& b) {
      if (a.fav != b.fav) return a.fav > b.fav;
      int r = 0;
      switch (sort) {
        case CS_NAME:
          r = strcmp(a.key, b.key);
          if (r) return r < 0;
          break;
        case CS_HEARD:
          if (a.heard != b.heard) return a.heard > b.heard;
          break;
        case CS_DIST:
          if (a.dist != b.dist) return a.dist < b.dist;
          r = strcmp(a.key, b.key);
          if (r) return r < 0;
          break;
        case CS_TYPE:
          if (a.type != b.type) return a.type < b.type;
          r = strcmp(a.key, b.key);
          if (r) return r < 0;
          break;
        default: break;
      }
      return a.idx < b.idx;
    });
    for (int k = 0; k < _fn; k++) _fmap[k] = _rows[k].idx;
  }

  if (have_keep) {
    for (int k = 0; k < _fn; k++) {
      if (memcmp(_rows[k].pfx, keep, 6) == 0) { _sel = k; break; }
    }
  }
  if (_sel >= _fn) _sel = _fn ? _fn - 1 : 0;
  if (_sel < 0) _sel = 0;
  if (_top > _sel) _top = _sel;
  if (_top < 0) _top = 0;
}

int ContactsScreen::realIndex(int filtered_i) const {
  if (filtered_i < 0 || filtered_i >= _fn) return -1;
  return _fmap[filtered_i];
}

bool ContactsScreen::selContact(ContactInfo& ct) const {
  int ri = realIndex(_sel);
  return ri >= 0 && ui.mesh && ui.mesh->getContactByIdx(ri, ct);
}

bool ContactsScreen::rowPub(int fi, uint8_t* pub6) const {
  if (fi < 0 || fi >= _fn) return false;
  if (_rows) { memcpy(pub6, _rows[fi].pfx, 6); return true; }
  ContactInfo ct;
  if (!ui.mesh || !ui.mesh->getContactByIdx(_fmap[fi], ct)) return false;
  memcpy(pub6, ct.id.pub_key, 6);
  return true;
}

void ContactsScreen::resetFilter() {
  _flen = 0;
  _filter[0] = 0;
  _sel = 0;
  _top = 0;
  rebuildFilter(false);
}

void ContactsScreen::enter() {
  _menu = -1;
  if (_resume) {                     // back from the QR screen: same page, same contact
    _resume = false;
    rebuildFilter();
    return;
  }
  _mode = M_LIST;
  _nmark = 0;
  // Defensive: wipe filter state so we never ghost-filter on first open
  if (_flen <= 0) {
    _flen = 0;
    memset(_filter, 0, sizeof(_filter));
  } else {
    _filter[_flen] = 0;
  }
  _sel = 0;
  _top = 0;
  rebuildFilter(false);
}

// ---------------------------------------------------------------- select mode

bool ContactsScreen::isMarked(const uint8_t* pub) const {
  if (!_marks) return false;
  for (int i = 0; i < _nmark; i++)
    if (memcmp(_marks + i * 6, pub, 6) == 0) return true;
  return false;
}

void ContactsScreen::setMark(const uint8_t* pub, bool on) {
  if (!_marks) return;
  for (int i = 0; i < _nmark; i++) {
    if (memcmp(_marks + i * 6, pub, 6) != 0) continue;
    if (!on) {
      _nmark--;
      if (i != _nmark) memcpy(_marks + i * 6, _marks + _nmark * 6, 6);
    }
    return;
  }
  if (on && _nmark < FMAP_MAX) {
    memcpy(_marks + _nmark * 6, pub, 6);
    _nmark++;
  }
}

void ContactsScreen::markAllShown() {
  uint8_t p[6];
  for (int k = 0; k < _fn; k++)
    if (rowPub(k, p)) setMark(p, true);
}

void ContactsScreen::enterSelect() {
  if (!_marks)
    _marks = (uint8_t*)heap_caps_calloc(FMAP_MAX, 6, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!_marks) { ui.toast("Out of memory", C_RED); return; }
  _nmark = 0;
  _mode = M_SELECT;
}

// ---------------------------------------------------------------- draw

void ContactsScreen::drawRow(int fi, int y, bool sel) {
  GFXcanvas16& c = ui.cv();
  ContactInfo ct;
  if (!ui.mesh->getContactByIdx(realIndex(fi), ct)) return;
  if (sel) c.fillRoundRect(2, y, SCREEN_W - 4, ROW_H - 2, 5, C_BG_RAISED);

  const uint16_t tc = typeColor(ct.type);
  if (_mode == M_SELECT) {
    const int bx = 6, by = y + ROW_H / 2 - 7;
    if (isMarked(ct.id.pub_key)) {
      c.fillRoundRect(bx, by, 12, 12, 2, C_ACCENT);
      for (int d = 0; d < 2; d++) {            // a tick, 2 px thick
        c.drawLine(bx + 2, by + 6 + d, bx + 5, by + 9 + d, C_BG);
        c.drawLine(bx + 5, by + 9 + d, bx + 10, by + 3 + d, C_BG);
      }
    } else {
      c.drawRoundRect(bx, by, 12, 12, 2, tc);
    }
  } else {
    c.fillCircle(12, y + ROW_H / 2 - 1, 5, tc);
    c.setTextColor(C_BG);
    c.setCursor(10, y + ROW_H / 2 - 4);
    c.print(ct.type == ADV_TYPE_REPEATER ? "R" :
            ct.type == ADV_TYPE_ROOM     ? "O" :
            ct.type == ADV_TYPE_SENSOR   ? "S" : "");
  }

  const int ls = txtList(), ss = txtSub();      // name line, second line text size
  const int iy = y + 3 + 8 * ls + 2;            // second line (y + 13 at Normal)
  int nx = 24;
  const bool fav = ContactPrefs::isFav(ct);
  if (fav) {
    drawStar(c, 29, y + 2 + 4 * ls, 5, C_YELLOW);
    nx = 37;
  }
  c.setTextColor(sel ? C_FG : C_FG_DIM);
  char nm[72];
  // UTF-8: emoji names draw. Bigger text: the markers move to the second line.
  Emo::fit(nm, sizeof(nm), ui.cprefs.displayName(ct),
           ls == 1 ? (fav ? 23 : 25) * 6 : SCREEN_W - nx - 10, ls);
  c.setCursor(nx, y + 3);
  c.setTextSize(ls);
  c.print(nm);
  c.setTextSize(1);

  char info[56];
  char ago[8];
  char path[36];
  ui.fmtAgo(ago, sizeof(ago), ct.lastmod);
  ui.fmtContactPath(path, sizeof(path), ct);
  // Prefer hash path when short enough ("1a > 14"); else hop count
  if (ct.out_path_len != 0xFF && (ct.out_path_len & 63) > 0 &&
      strlen(path) > 0 && strlen(path) <= 22 &&
      strcmp(path, "flood (no path)") != 0 && strcmp(path, "direct") != 0) {
    snprintf(info, sizeof(info), "%s  %s", path, ago);
  } else if (ct.out_path_len == 0xFF) {
    snprintf(info, sizeof(info), "flood  %s", ago);
  } else {
    uint8_t hops = (uint8_t)(ct.out_path_len & 63);
    snprintf(info, sizeof(info), "%u hop%s  %s",
             (unsigned)hops, hops == 1 ? "" : "s", ago);
  }
  uint32_t dm;
  if (ui.cprefs.sort() == CS_DIST && contactDist(ui, ct, dm)) {
    char d[12];
    fmtDist(d, sizeof(d), dm);
    size_t l = strlen(info);
    snprintf(info + l, sizeof(info) - l, "  %s", d);
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(24, iy);
  c.setTextSize(ss);
  if (ss > 1) {                                  // keep clear of the markers
    char sh[56];
    ellipsize(sh, (SCREEN_W - 24 - 70) / (6 * ss) + 1, info);
    c.print(sh);
  } else {
    c.print(info);
  }
  c.setTextSize(1);

  // markers: mid-row at Normal, on the second line when the name is big
  const int my = ls == 1 ? y + 8 : iy + 4 * (ss - 1);
  if (ui.contactBlocked(ct.id.pub_key)) {   // #6
    c.setTextColor(C_RED);
    c.setCursor(SCREEN_W - 20 - 8 * 6, my);
    c.print("blocked");
  }

  if (ct.gps_lat || ct.gps_lon) {
    c.setTextColor(C_GREEN);
    c.setCursor(SCREEN_W - 20, my);
    c.print("*");
  }
}

void ContactsScreen::draw() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  c.setTextSize(1);
  switch (_mode) {                  // full-screen pages: nothing of the list underneath
    case M_DETAILS: drawDetails(); return;
    case M_NICK:    drawNick();    return;
    case M_CONFIRM: drawConfirm(); return;
    default: break;
  }

  // Rebuild the filtered list only when something can have changed: the
  // contact count, or every 2 s (renames from adverts). Copying ~350 contacts
  // on every frame was cheap in internal RAM but costly now the contacts table
  // lives in PSRAM. Typing, backspace, enter() and removals rebuild directly.
  {
    const int n = ui.mesh ? ui.mesh->getNumContacts() : 0;
    if (n != _built_n || millis() - _built_ms > 2000) rebuildFilter();
  }

  // Title count = listed (excludes anon slots), not raw table size
  char title[40];
  if (_mode == M_SELECT)
    snprintf(title, sizeof(title), "Select (%d marked)", _nmark);
  else if (_flen || ui.cprefs.show() != CW_ALL)
    snprintf(title, sizeof(title), "Contacts (%d match)", _fn);
  else
    snprintf(title, sizeof(title), "Contacts (%d)", _fn);
  ui.drawStatusBar(title);

  // ---- filter field + sort / show chip ----
  c.fillRect(0, STATUS_H + 1, SCREEN_W, FILT_H, C_BG_ALT);
  c.setTextSize(1);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, STATUS_H + 6);
  c.print("Filter:");
  c.setTextColor(C_FG);
  c.setCursor(50, STATUS_H + 6);
  if (_flen == 0) {
    c.setTextColor(C_FG_FAINT);
    c.print("(type to search)");
  } else {
    c.print(_filter);
    // cursor
    int cx = 50 + _flen * 6;
    c.fillRect(cx + 1, STATUS_H + 5, 2, 10, C_ACCENT);
  }
  {
    char chip[20];
    snprintf(chip, sizeof(chip), "%s/%s >", sortShort(ui.cprefs.sort()), showShort(ui.cprefs.show()));
    const int w = (int)strlen(chip) * 6 + 8;
    const int x = SCREEN_W - 4 - w;
    const bool on = ui.cprefs.sort() != CS_ADDED || ui.cprefs.show() != CW_ALL;
    c.drawRoundRect(x, STATUS_H + 3, w, FILT_H - 4, 4, on ? C_CYAN : C_FG_FAINT);
    c.setTextColor(on ? C_CYAN : C_FG_DIM);
    c.setCursor(x + 4, STATUS_H + 6);
    c.print(chip);
  }
  c.drawFastHLine(0, LIST_TOP - 1, SCREEN_W, C_FG_FAINT);

  if (_fn == 0) {
    c.setTextColor(C_FG_FAINT);
    c.setCursor(40, 110);
    if (_flen > 0) c.print("No matches for filter");
    else if (ui.cprefs.show() != CW_ALL) {
      char t[40];
      snprintf(t, sizeof(t), "No %s", ContactPrefs::showName(ui.cprefs.show()));
      c.print(t);
    } else c.print("No contacts yet");
    c.setCursor(40, 126);
    c.print("right / tap the chip = sort and show");
  } else {
    if (_sel < _top) _top = _sel;
    if (_sel >= _top + VISIBLE) _top = _sel - VISIBLE + 1;

    for (int fi = _top; fi < _fn && fi < _top + VISIBLE; ++fi)
      drawRow(fi, LIST_TOP + (fi - _top) * ROW_H, fi == _sel);

    if (_fn > VISIBLE) {
      int bar_h = (SCREEN_H - LIST_TOP) * VISIBLE / _fn;
      if (bar_h < 4) bar_h = 4;
      int bar_y = LIST_TOP + (SCREEN_H - LIST_TOP - bar_h) * _top / (_fn - VISIBLE);
      c.fillRect(SCREEN_W - 3, bar_y, 2, bar_h, C_FG_FAINT);
    }
  }

  // key hint in the strip under the rows
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, HINT_Y);
  if (_mode == M_SELECT) c.print("enter=tick  a=all  n=none  d=remove  esc=done");
  else c.print("enter=menu  *=favourite  right=sort/show");

  if (_menu >= 0) drawMenu();
}

// ---------------------------------------------------------------- menus

void ContactsScreen::openMenu(uint8_t kind) {
  _mn = 0;
  auto add = [this](uint8_t a) { if (_mn < MENU_MAX) _mact[_mn++] = a; };
  if (kind == MK_CONTACT && _fn == 0) kind = MK_LIST;
  switch (kind) {
    case MK_CONTACT:
      add(A_MSG);
#ifdef MESHDECK_BETA
      add(A_CALL);              // voice is beta-only
#endif
      add(A_PATH); add(A_TRACE); add(A_TELEM); add(A_RESET); add(A_SHARE0);
      add(A_REMOVE); add(A_BLOCK);
      add(A_FAV); add(A_NICK); add(A_DETAILS); add(A_QR); add(A_SELECT); add(A_LISTMENU);
      break;
    case MK_LIST:
      add(L_SORT); add(L_SHOW); add(A_SELECT); add(L_STALE); add(L_MYQR);
      break;
    case MK_SELECT:
      add(S_REMOVE); add(S_ALL); add(S_NONE); add(S_DONE);
      break;
  }
  _mkind = kind;
  _menu = 0;
  _mtop = 0;
  _mts.reset();
}

void ContactsScreen::menuLabel(int act, char* out, size_t n, bool fav, bool blocked) const {
  switch (act) {
    case A_MSG:      snprintf(out, n, "Message"); break;
    case A_CALL:     snprintf(out, n, "Call..."); break;
    case A_PATH:     snprintf(out, n, "Show path"); break;
    case A_TRACE:    snprintf(out, n, "Trace route"); break;
    case A_TELEM:    snprintf(out, n, "Telemetry"); break;
    case A_RESET:    snprintf(out, n, "Reset path"); break;
    case A_SHARE0:   snprintf(out, n, "Share (0-hop)"); break;
    case A_REMOVE:   snprintf(out, n, "Remove..."); break;
    case A_BLOCK:    snprintf(out, n, blocked ? "Unblock" : "Block"); break;
    case A_FAV:      snprintf(out, n, fav ? "Unfavourite" : "Favourite"); break;
    case A_NICK:     snprintf(out, n, "Nickname..."); break;
    case A_DETAILS:  snprintf(out, n, "Details"); break;
    case A_QR:       snprintf(out, n, "Share as QR code"); break;
    case A_SELECT:   snprintf(out, n, "Select many..."); break;
    case A_LISTMENU: snprintf(out, n, "Sort and show..."); break;
    case L_SORT:     snprintf(out, n, "Sort: %s", ContactPrefs::sortName(ui.cprefs.sort())); break;
    case L_SHOW:     snprintf(out, n, "Show: %s", ContactPrefs::showName(ui.cprefs.show())); break;
    case L_STALE:    snprintf(out, n, "Remove not heard %ud...", (unsigned)_stale_days); break;
    case L_MYQR:     snprintf(out, n, "My contact as QR"); break;
    case S_REMOVE:   snprintf(out, n, "Remove ticked (%d)...", _nmark); break;
    case S_ALL:      snprintf(out, n, "Tick all shown"); break;
    case S_NONE:     snprintf(out, n, "Clear ticks"); break;
    case S_DONE:     snprintf(out, n, "Done"); break;
    default:         out[0] = 0; break;
  }
}

static bool isValueRow(int act) { return act == L_SORT || act == L_SHOW || act == L_STALE; }

void ContactsScreen::menuRect(int& x, int& y, int& w, int& h, int& vis) const {
  vis = _mn < MENU_VIS ? _mn : MENU_VIS;
  w = MENU_W;
  h = vis * MENU_ROW + 10;
  x = SCREEN_W - w - 8;
  y = (SCREEN_H + STATUS_H - h) / 2;
}

void ContactsScreen::drawMenu() {
  GFXcanvas16& c = ui.cv();
  int mx, my, mw, mh, vis;
  menuRect(mx, my, mw, mh, vis);
  if (_menu >= _mn) _menu = _mn - 1;
  if (_menu < 0) _menu = 0;
  if (_menu < _mtop) _mtop = _menu;
  if (_menu >= _mtop + vis) _mtop = _menu - vis + 1;
  if (_mtop > _mn - vis) _mtop = _mn - vis;
  if (_mtop < 0) _mtop = 0;

  bool fav = false, blocked = false;
  if (_mkind == MK_CONTACT) {
    ContactInfo sc;
    if (selContact(sc)) {
      fav = ContactPrefs::isFav(sc);
      blocked = ui.contactBlocked(sc.id.pub_key);
    }
  }
  c.fillRoundRect(mx, my, mw, mh, 8, C_BG_RAISED);
  c.drawRoundRect(mx, my, mw, mh, 8, C_ACCENT);
  char lab[32];
  for (int i = 0; i < vis; ++i) {
    const int mi = _mtop + i;
    const int ry = my + 5 + i * MENU_ROW;
    const bool on = mi == _menu;
    if (on) c.fillRect(mx + 4, ry, mw - 8, MENU_ROW, C_BG_ALT);
    menuLabel(_mact[mi], lab, sizeof(lab), fav, blocked);
    c.setTextColor(on ? C_ACCENT : C_FG_DIM);
    c.setCursor(mx + 10, ry + 4);
    c.print(lab);
    if (on && isValueRow(_mact[mi])) {
      c.setCursor(mx + mw - 22, ry + 4);
      c.print("<>");
    }
  }
  // more entries above / below
  c.setTextColor(C_FG_FAINT);
  if (_mtop > 0) { c.setCursor(mx + mw - 12, my + 1); c.print("^"); }
  if (_mtop + vis < _mn) { c.setCursor(mx + mw - 12, my + mh - 9); c.print("v"); }
}

void ContactsScreen::menuStep(int act, int dir) {
  switch (act) {
    case L_SORT: {
      uint8_t s = (uint8_t)((ui.cprefs.sort() + CS_COUNT + dir) % CS_COUNT);
      ui.cprefs.setSort(s);
      double la, lo;
      if (s == CS_DIST && !ui.ownPos(la, lo)) ui.toast("No own position: GPS or manual", C_YELLOW);
      rebuildFilter();
      break;
    }
    case L_SHOW:
      ui.cprefs.setShow((uint8_t)((ui.cprefs.show() + CW_COUNT + dir) % CW_COUNT));
      rebuildFilter();
      break;
    case L_STALE: {
      int i = 0;
      while (i < N_STALE && STALE_DAYS[i] != _stale_days) i++;
      if (i >= N_STALE) i = 2;
      i = (i + N_STALE + dir) % N_STALE;
      _stale_days = STALE_DAYS[i];
      break;
    }
    default: break;
  }
}

// ---------------------------------------------------------------- actions

void ContactsScreen::toggleFav(const uint8_t* pub) {
  ContactInfo* live = ui.mesh ? ui.mesh->lookupContactByPubKey(pub, PUB_KEY_SIZE) : nullptr;
  if (!live) { ui.toast("Contact not found", C_RED); return; }
  live->flags ^= CT_FLAG_FAV;               // MeshCore's own favourite bit (saved with the contact)
  const bool on = (live->flags & CT_FLAG_FAV) != 0;
  ui.mesh->saveContacts();
  ui.toast(on ? "Added to favourites" : "Removed from favourites", on ? C_YELLOW : C_FG_DIM);
  rebuildFilter();
}

void ContactsScreen::startNick(const ContactInfo& ct) {
  memcpy(_pub, ct.id.pub_key, PUB_KEY_SIZE);
  const char* nk = ui.cprefs.nick(ct.id.pub_key);
  StrHelper::strncpy(_nick, nk ? nk : "", sizeof(_nick));
  _nlen = (int)strlen(_nick);
  _back = _mode == M_DETAILS ? M_DETAILS : M_LIST;
  _mode = M_NICK;
}

void ContactsScreen::saveNick() {
  _nick[_nlen] = 0;
  if (!ui.cprefs.setNick(_pub, _nick)) ui.toast("Nickname list is full", C_RED);
  else ui.toast(_nlen ? "Nickname saved" : "Nickname removed", C_GREEN);
  _mode = _back;
  rebuildFilter();
}

void ContactsScreen::showQR(const ContactInfo& ct) {
  char url[256];
  if (!ui.contactShareUrl(ct.id.pub_key, ct.name, ct.type, url, sizeof(url))) {
    ui.toast("Could not make the QR code", C_RED);
    return;
  }
  char nm[22], title[32];
  ellipsize(nm, sizeof(nm), ui.cprefs.displayName(ct));
  snprintf(title, sizeof(title), "QR: %s", nm);
  _resume = true;
  ui.openQR(url, title);
}

void ContactsScreen::showMyQR() {
  if (!ui.mesh || !ui.prefs) return;
  char url[256];
  if (!ui.contactShareUrl(ui.mesh->self_id.pub_key, ui.prefs->node_name, ADV_TYPE_CHAT, url, sizeof(url))) {
    ui.toast("Could not make the QR code", C_RED);
    return;
  }
  _resume = true;
  ui.openQR(url, "My contact");
}

void ContactsScreen::askRemove(uint8_t kind) {
  _cf_kind = kind;
  _cf_btn = 0;
  _cf_favs = 0;
  _back = _mode == M_DETAILS ? M_DETAILS : (_mode == M_SELECT ? M_SELECT : M_LIST);
  switch (kind) {
    case CF_ONE: {
      ContactInfo* live = ui.mesh->lookupContactByPubKey(_pub, PUB_KEY_SIZE);
      if (!live) { ui.toast("Contact not found", C_RED); return; }
      _cf_count = 1;
      _cf_favs = ContactPrefs::isFav(*live) ? 1 : 0;
      break;
    }
    case CF_MARKED: {
      if (_nmark == 0) { ui.toast("Nothing ticked", C_YELLOW); return; }
      _cf_count = _nmark;
      for (int i = 0; i < _nmark; i++) {
        ContactInfo* live = ui.mesh->lookupContactByPubKey(_marks + i * 6, 6);
        if (live && ContactPrefs::isFav(*live)) _cf_favs++;
      }
      break;
    }
    case CF_STALE: {
      const uint32_t now = ui.epochNow();
      if (!ContactPrefs::clockOk(now)) { ui.toast("Clock not set: can't tell how old", C_YELLOW); return; }
      _cf_count = ui.cprefs.staleCount(ui.mesh, now, _stale_days);
      if (_cf_count == 0) {
        char t[48];
        snprintf(t, sizeof(t), "None older than %u days", (unsigned)_stale_days);
        ui.toast(t, C_FG_DIM);
        return;
      }
      break;
    }
  }
  _cf_ms = millis();
  _mode = M_CONFIRM;
}

void ContactsScreen::doRemove() {
  if (!ui.mesh) return;
  int removed = 0;
  switch (_cf_kind) {
    case CF_ONE: {
      ContactInfo* live = ui.mesh->lookupContactByPubKey(_pub, PUB_KEY_SIZE);
      if (live && ui.mesh->removeContact(*live)) {
        removed = 1;
        ui.cprefs.forget(_pub);
        setMark(_pub, false);
      }
      break;
    }
    case CF_MARKED:
      for (int i = _nmark - 1; i >= 0; i--) {
        uint8_t p[6];
        memcpy(p, _marks + i * 6, 6);
        ContactInfo* live = ui.mesh->lookupContactByPubKey(p, 6);
        if (live && ui.mesh->removeContact(*live)) {
          removed++;
          ui.cprefs.forget(p);
        }
      }
      _nmark = 0;
      break;
    case CF_STALE:
      removed = ui.cprefs.removeStale(ui.mesh, ui.epochNow(), _stale_days);   // saves itself
      break;
  }
  if (removed && _cf_kind != CF_STALE) ui.mesh->saveContacts();   // persist removal
  char t[40];
  if (removed == 1) snprintf(t, sizeof(t), "Contact removed");
  else snprintf(t, sizeof(t), "Removed %d contacts", removed);
  ui.toast(t, C_YELLOW);
  if (removed) ui.termLog(C_TERM_SYS, "contacts: removed %d", removed);
  _mode = M_LIST;
  rebuildFilter(false);
}

void ContactsScreen::action(int act) {
  // entries that are about the list, not one contact
  switch (act) {
    case A_LISTMENU: openMenu(MK_LIST); return;
    case L_SORT: case L_SHOW: case L_STALE:
      if (act == L_STALE) { closeMenu(); askRemove(CF_STALE); }
      else menuStep(act, +1);             // Enter steps the value, the menu stays
      return;
    case L_MYQR: closeMenu(); showMyQR(); return;
    case A_SELECT: {
      const bool from_contact = _mkind == MK_CONTACT;
      closeMenu();
      enterSelect();
      uint8_t p[6];
      if (_mode == M_SELECT && from_contact && rowPub(_sel, p)) setMark(p, true);
      return;
    }
    case S_REMOVE: closeMenu(); askRemove(CF_MARKED); return;
    case S_ALL:    closeMenu(); markAllShown(); return;
    case S_NONE:   closeMenu(); _nmark = 0; return;
    case S_DONE:   closeMenu(); _nmark = 0; _mode = M_LIST; return;
    default: break;
  }

  ContactInfo ct;
  closeMenu();
  if (!selContact(ct)) return;

  switch (act) {
    case A_MSG: {
      DeckThread* t = ui.store.forContact(ct.id.pub_key, ct.name);
      if (t) ui.openThread(ui.store.indexOf(t));
      break;
    }
#ifdef MESHDECK_BETA
    case A_CALL: {  // Call... (beta: max 1 hop - direct or via one repeater)
      ContactInfo* live = ui.mesh->lookupContactByPubKey(ct.id.pub_key, 6);
      if (!live) {
        ui.toast("Contact not found", C_RED);
        break;
      }
      if (!ui.mesh->canVoiceCallContact(*live)) {
        uint8_t hops = MyMesh::voiceHopCount(live->out_path_len);
        char msg[48];
        snprintf(msg, sizeof(msg), "Need <=1 hop (path %u)", (unsigned)hops);
        ui.toast(msg, C_YELLOW);
        break;
      }
      (void)ui.startVoiceCall(*live);
      break;
    }
#endif
    case A_PATH: {
      ContactInfo* live = ui.mesh->lookupContactByPubKey(ct.id.pub_key, 6);
      const ContactInfo& use = live ? *live : ct;
      char path[64];
      ui.fmtContactPath(path, sizeof(path), use);
      char hops[16];
      if (use.out_path_len == 0xFF) strcpy(hops, "flood");
      else {
        uint8_t n = (uint8_t)(use.out_path_len & 63);
        snprintf(hops, sizeof(hops), "%u hop%s", (unsigned)n, n == 1 ? "" : "s");
      }
      char msg[72];
      snprintf(msg, sizeof(msg), "%s: %s", hops, path);
      ui.toast(msg, C_CYAN);
      ui.termLog(C_TERM_SYS, "path %s -> %s", use.name, path);
      break;
    }
    case A_TRACE: {
      ContactInfo* live = ui.mesh->lookupContactByPubKey(ct.id.pub_key, 6);
      if (live && ui.startTrace(*live)) ui.go(SCR_TRACE);
      break;
    }
    case A_TELEM: {
      ContactInfo* live = ui.mesh->lookupContactByPubKey(ct.id.pub_key, 6);
      ui.openTelemetry(live ? *live : ct);
      break;
    }
    case A_RESET: {
      ContactInfo* live = ui.mesh->lookupContactByPubKey(ct.id.pub_key, 6);
      if (live) {
        ui.mesh->resetPathTo(*live);
        ui.toast("Path reset - next send floods");
      }
      break;
    }
    case A_SHARE0:
      ui.mesh->shareContactZeroHop(ct);
      ui.toast("Contact shared 0-hop");
      break;
    case A_REMOVE:
      memcpy(_pub, ct.id.pub_key, PUB_KEY_SIZE);
      askRemove(CF_ONE);
      break;
    case A_BLOCK:   // Block / Unblock (#6): hide DMs + channel lines
      ui.setContactBlocked(ct, !ui.contactBlocked(ct.id.pub_key));
      break;
    case A_FAV:
      toggleFav(ct.id.pub_key);
      break;
    case A_NICK:
      startNick(ct);
      break;
    case A_DETAILS:
      memcpy(_pub, ct.id.pub_key, PUB_KEY_SIZE);
      _mode = M_DETAILS;
      break;
    case A_QR:
      showQR(ct);
      break;
    default: break;
  }
}

// ---------------------------------------------------------------- pages

void ContactsScreen::drawDetails() {
  GFXcanvas16& c = ui.cv();
  ui.drawStatusBar("Contact details");
  ContactInfo* ct = ui.mesh ? ui.mesh->lookupContactByPubKey(_pub, PUB_KEY_SIZE) : nullptr;
  if (!ct) {
    c.setTextColor(C_FG_FAINT);
    c.setCursor(40, 110);
    c.print("This contact is no longer saved");
    return;
  }
  const bool fav = ContactPrefs::isFav(*ct);
  int x = 8, y = STATUS_H + 8;
  if (fav) { drawStar(c, 15, y + 7, 7, C_YELLOW); x = 28; }
  char buf[72];
  c.setTextSize(2);
  c.setTextColor(C_FG);
  c.setCursor(x, y);
  Emo::fit(buf, sizeof(buf), ui.cprefs.displayName(*ct), SCREEN_W - 8 - x, 2);
  c.print(buf);
  c.setTextSize(1);
  y += 24;

  // values follow the text size (2x at Large / Huge, cut to the screen);
  // the public key stays 1x
  const int vx = 86, vs = txtList();
  auto line = [&](const char* label, const char* value, uint16_t col, bool small = false) {
    const int ts = small ? 1 : vs;
    c.setTextColor(C_FG_FAINT);
    c.setCursor(8, y + 4 * (ts - 1));
    c.print(label);
    c.setTextColor(col);
    c.setCursor(vx, y);
    c.setTextSize(ts);
    if (ts > 1) {
      char v[72];
      Emo::fit(v, sizeof(v), value, SCREEN_W - vx - 4, ts);
      c.print(v);
    } else {
      c.print(value);
    }
    c.setTextSize(1);
    y += 5 + 8 * ts;                            // 13 at Normal
  };

  Emo::fit(buf, sizeof(buf), ct->name[0] ? ct->name : "?", 37 * 6);
  line("Advertised", ct->name[0] ? (vs > 1 ? ct->name : buf) : "?", C_FG_DIM);
  const char* nk = ui.cprefs.nick(ct->id.pub_key);
  if (nk) line("Nickname", nk, C_FG);
  else    line("Nickname", "-", C_FG_FAINT);
  snprintf(buf, sizeof(buf), "%s%s", typeName(ct->type), fav ? ", favourite" : "");
  line("Type", buf, typeColor(ct->type));
  if (ct->lastmod) {
    char ago[12];
    ui.fmtAgo(ago, sizeof(ago), ct->lastmod);
    if (strcmp(ago, "-") == 0) snprintf(buf, sizeof(buf), "unknown");
    else snprintf(buf, sizeof(buf), "%s ago", ago);
    line("Last heard", buf, C_FG_DIM);
  } else {
    line("Last heard", "never", C_FG_FAINT);
  }
  char path[40];
  ui.fmtContactPath(path, sizeof(path), *ct);
  line("Path", path, C_FG_DIM);
  if (ct->gps_lat || ct->gps_lon) {
    snprintf(buf, sizeof(buf), "%.5f, %.5f", ct->gps_lat / 1000000.0, ct->gps_lon / 1000000.0);
    line("Position", buf, C_GREEN);
    uint32_t dm;
    if (contactDist(ui, *ct, dm)) {
      fmtDist(buf, sizeof(buf), dm);
      line("Distance", buf, C_FG_DIM);
    }
  } else {
    line("Position", "not shared", C_FG_FAINT);
  }
  if (ui.contactBlocked(ct->id.pub_key)) line("Blocked", "yes", C_RED);
  char hex[PUB_KEY_SIZE * 2 + 1];
  mesh::Utils::toHex(hex, ct->id.pub_key, PUB_KEY_SIZE);
  char half[PUB_KEY_SIZE + 1];
  memcpy(half, hex, PUB_KEY_SIZE);
  half[PUB_KEY_SIZE] = 0;
  line("Public key", half, C_FG_DIM, true);
  line("", hex + PUB_KEY_SIZE, C_FG_DIM, true);

  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print("*=favourite  n=nickname  q=QR  back=close");
}

void ContactsScreen::drawNick() {
  GFXcanvas16& c = ui.cv();
  ui.drawStatusBar("Nickname");
  ContactInfo* ct = ui.mesh ? ui.mesh->lookupContactByPubKey(_pub, PUB_KEY_SIZE) : nullptr;
  char nm[72];
  Emo::fit(nm, sizeof(nm), ct && ct->name[0] ? ct->name : "?", 39 * 6);
  c.setTextColor(C_FG_DIM);
  c.setCursor(12, STATUS_H + 12);
  c.print("Local name for:");
  c.setTextColor(C_FG);
  c.setCursor(110, STATUS_H + 12);
  c.print(nm);

  const int bx = 10, by = STATUS_H + 30, bw = SCREEN_W - 20, bh = 28;
  c.fillRoundRect(bx, by, bw, bh, 5, C_BG_ALT);
  c.drawRoundRect(bx, by, bw, bh, 5, C_ACCENT);
  c.setTextSize(2);
  c.setTextColor(C_FG);
  c.setCursor(bx + 8, by + 7);
  c.print(_nick);
  c.fillRect(bx + 9 + _nlen * 12, by + 5, 2, 18, C_ACCENT);
  c.setTextSize(1);

  c.setTextColor(C_FG_DIM);
  int y = by + bh + 12;
  c.setCursor(12, y);      c.print("Shown instead of the advertised name in");
  c.setCursor(12, y + 12); c.print("Contacts and Chat, on this device only.");
  c.setCursor(12, y + 24); c.print("Leave it empty to remove the nickname.");
  char cnt[16];
  snprintf(cnt, sizeof(cnt), "%d/%d", _nlen, CT_NICK_LEN);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(SCREEN_W - 12 - (int)strlen(cnt) * 6, y + 24);
  c.print(cnt);

  c.fillRoundRect(NB_SAVE_X, CB_Y, CB_W, CB_H, 5, C_ACCENT);
  c.setTextColor(C_BG);
  c.setCursor(NB_SAVE_X + (CB_W - 4 * 6) / 2, CB_Y + 10);
  c.print("Save");
  c.drawRoundRect(NB_CAN_X, CB_Y, CB_W, CB_H, 5, C_FG_DIM);
  c.setTextColor(C_FG_DIM);
  c.setCursor(NB_CAN_X + (CB_W - 6 * 6) / 2, CB_Y + 10);
  c.print("Cancel");

  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print("enter=save  esc=cancel");
}

void ContactsScreen::drawConfirm() {
  GFXcanvas16& c = ui.cv();
  ui.drawStatusBar("Remove contacts");
  char t[48];
  if (_cf_count == 1) snprintf(t, sizeof(t), "Remove 1 contact?");
  else snprintf(t, sizeof(t), "Remove %d contacts?", _cf_count);
  c.setTextSize(2);
  c.setTextColor(C_FG);
  c.setCursor(16, STATUS_H + 20);
  c.print(t);
  c.setTextSize(1);

  int y = STATUS_H + 50;
  auto line = [&](const char* s, uint16_t col) {
    c.setTextColor(col);
    c.setCursor(16, y);
    c.print(s);
    y += 14;
  };
  switch (_cf_kind) {
    case CF_ONE: {
      ContactInfo* ct = ui.mesh->lookupContactByPubKey(_pub, PUB_KEY_SIZE);
      char nm[72];
      Emo::fit(nm, sizeof(nm), ct ? ui.cprefs.displayName(*ct) : "?", 39 * 6);
      line(nm, C_FG);
      if (_cf_favs) line("It is one of your favourites.", C_YELLOW);
      break;
    }
    case CF_MARKED:
      line("The contacts you ticked.", C_FG_DIM);
      if (_cf_favs) {
        if (_cf_favs == 1) snprintf(t, sizeof(t), "1 of them is a favourite.");
        else snprintf(t, sizeof(t), "%d of them are favourites.", _cf_favs);
        line(t, C_YELLOW);
      }
      break;
    case CF_STALE:
      snprintf(t, sizeof(t), "Not heard for more than %u days.", (unsigned)_stale_days);
      line(t, C_FG_DIM);
      line("Favourites and contacts with a", C_FG_DIM);
      line("nickname are kept.", C_FG_DIM);
      break;
  }
  line("This can't be undone. Chats are kept.", C_FG_FAINT);

  const bool del = _cf_btn == 1;
  if (del) c.fillRoundRect(CB_DEL_X, CB_Y, CB_W, CB_H, 5, C_RED);
  else     c.drawRoundRect(CB_DEL_X, CB_Y, CB_W, CB_H, 5, C_RED);
  c.setTextColor(del ? C_BG : C_RED);
  c.setCursor(CB_DEL_X + (CB_W - 6 * 6) / 2, CB_Y + 10);
  c.print("Remove");
  if (!del) c.fillRoundRect(CB_CAN_X, CB_Y, CB_W, CB_H, 5, C_ACCENT);
  else      c.drawRoundRect(CB_CAN_X, CB_Y, CB_W, CB_H, 5, C_FG_DIM);
  c.setTextColor(!del ? C_BG : C_FG_DIM);
  c.setCursor(CB_CAN_X + (CB_W - 6 * 6) / 2, CB_Y + 10);
  c.print("Cancel");

  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print("left/right + enter, or y=remove  n=cancel");
}

// ---------------------------------------------------------------- input

bool ContactsScreen::key(uint8_t k) {
  switch (_mode) {
    case M_CONFIRM:
      if (millis() - _cf_ms < 300) return true;          // key repeat from the menu
      if (k == 'y' || k == 'Y' || (k == 0x0D && _cf_btn == 1)) { doRemove(); return true; }
      if (k == 0x0D || k == 'n' || k == 'N' || isBackKey(k)) { _mode = _back; return true; }
      return true;

    case M_NICK:
      if (k == 0x0D) { saveNick(); return true; }
      if (k == 0x1B || k == '`') { _mode = _back; return true; }
      if (k == 0x08 || k == 0x7F) {
        if (_nlen > 0) _nick[--_nlen] = 0;
        return true;
      }
      if (k >= 32 && k < 127 && _nlen < CT_NICK_LEN) {
        _nick[_nlen++] = (char)k;
        _nick[_nlen] = 0;
      }
      return true;

    case M_DETAILS: {
      ContactInfo* ct = ui.mesh ? ui.mesh->lookupContactByPubKey(_pub, PUB_KEY_SIZE) : nullptr;
      if (k == '*' && ct) { toggleFav(_pub); return true; }
      if ((k == 'n' || k == 'N') && ct) { startNick(*ct); return true; }
      if ((k == 'q' || k == 'Q') && ct) { showQR(*ct); return true; }
      if (k == 0x0D || isBackKey(k)) { _mode = M_LIST; return true; }
      return true;
    }

    default: break;
  }

  if (_menu >= 0) {
    if (k == 0x0D) { action(_mact[_menu]); return true; }
    if (isBackKey(k)) { closeMenu(); return true; }
    return false;                    // i/k/j/l fallback moves in the menu
  }

  if (_mode == M_SELECT) {
    uint8_t p[6];
    if (k == 0x0D || k == ' ') {
      if (rowPub(_sel, p)) setMark(p, !isMarked(p));
      return true;
    }
    if (k == 'a' || k == 'A') { markAllShown(); return true; }
    if (k == 'n' || k == 'N') { _nmark = 0; return true; }
    if (k == 'd' || k == 'D' || k == 'x' || k == 'X') { askRemove(CF_MARKED); return true; }
    if (isBackKey(k)) { _nmark = 0; _mode = M_LIST; return true; }
    return false;                    // i/k/l fallback
  }

  if (k == 0x0D) {                 // Enter -> action menu (list menu when empty)
    openMenu(MK_CONTACT);
    return true;
  }
  if (k == 0x08 || k == 0x7F) {    // Backspace
    if (_flen > 0) {
      _filter[--_flen] = 0;
      _sel = 0; _top = 0;
      rebuildFilter(false);
      return true;
    }
    return false;                  // empty filter -> back
  }
  if (k == 0x1B) {                 // Esc clears filter
    if (_flen) { resetFilter(); return true; }
    return false;
  }
  if (k == '*') {                  // favourite on / off
    ContactInfo ct;
    if (selContact(ct)) toggleFav(ct.id.pub_key);
    return true;
  }
  if (k == 'm' && _flen == 0) { action(A_MSG); return true; }    // Message
#ifdef MESHDECK_BETA
  if (k == 'c' && _flen == 0) { action(A_CALL); return true; }   // Call...
#endif
  if (k == 'p' && _flen == 0) { action(A_PATH); return true; }   // Show path
  if (k == 't' && _flen == 0) { action(A_TRACE); return true; }  // Trace

  // Printable -> filter text
  if (k >= 32 && k < 127 && _flen < (int)sizeof(_filter) - 1) {
    _filter[_flen++] = (char)k;
    _filter[_flen] = 0;
    _sel = 0; _top = 0;
    rebuildFilter(false);
    return true;
  }
  return false;
}

bool ContactsScreen::nav(NavEvent e) {
  switch (_mode) {
    case M_CONFIRM:
      if (millis() - _cf_ms < 300) return true;
      switch (e) {
        case NAV_LEFT:  _cf_btn = 0; return true;
        case NAV_RIGHT: _cf_btn = 1; return true;
        case NAV_UP: case NAV_DOWN: _cf_btn ^= 1; return true;
        case NAV_SELECT:
          if (_cf_btn == 1) doRemove(); else _mode = _back;
          return true;
        case NAV_BACK: _mode = _back; return true;
        default: return true;
      }
    case M_NICK:
      if (e == NAV_SELECT) saveNick();
      else if (e == NAV_BACK) _mode = _back;
      return true;
    case M_DETAILS:
      if (e == NAV_SELECT || e == NAV_BACK) _mode = M_LIST;
      return true;
    default: break;
  }

  if (_menu >= 0) {
    switch (e) {
      case NAV_UP:     if (_menu > 0) _menu--; return true;
      case NAV_DOWN:   if (_menu < _mn - 1) _menu++; return true;
      case NAV_LEFT:
      case NAV_RIGHT:
        if (isValueRow(_mact[_menu])) menuStep(_mact[_menu], e == NAV_RIGHT ? 1 : -1);
        return true;
      case NAV_SELECT: action(_mact[_menu]); return true;
      case NAV_BACK:   closeMenu(); return true;
      default: return true;
    }
  }
  switch (e) {
    case NAV_UP:     if (_sel > 0) _sel--; return true;
    case NAV_DOWN:   if (_sel < _fn - 1) _sel++; return true;
    case NAV_RIGHT:  openMenu(_mode == M_SELECT ? MK_SELECT : MK_LIST); return true;
    case NAV_SELECT:
      if (_mode == M_SELECT) {
        uint8_t p[6];
        if (rowPub(_sel, p)) setMark(p, !isMarked(p));
      } else {
        openMenu(MK_CONTACT);
      }
      return true;
    case NAV_BACK:
      if (_mode == M_SELECT) { _nmark = 0; _mode = M_LIST; return true; }
      if (_flen) { resetFilter(); return true; }
      return false;
    default: return false;
  }
}

bool ContactsScreen::touch(const TouchEvent& e) {
  switch (_mode) {
    case M_CONFIRM:
      if (e.kind == TouchEvent::TAP && millis() - _cf_ms >= 400) {
        if (inRect(e.x, e.y, CB_DEL_X, CB_Y, CB_W, CB_H)) doRemove();
        else if (inRect(e.x, e.y, CB_CAN_X, CB_Y, CB_W, CB_H)) _mode = _back;
      }
      return true;
    case M_NICK:
      if (e.kind == TouchEvent::TAP) {
        if (inRect(e.x, e.y, NB_SAVE_X, CB_Y, CB_W, CB_H)) saveNick();
        else if (inRect(e.x, e.y, NB_CAN_X, CB_Y, CB_W, CB_H)) _mode = _back;
      }
      return true;                          // no swipe-back out of an unsaved edit
    case M_DETAILS:
      if (e.kind == TouchEvent::TAP) _mode = M_LIST;
      if (e.kind == TouchEvent::RELEASE && e.dx > 90 && abs(e.dy) < 60) _mode = M_LIST;
      return true;
    default: break;
  }

  if (_menu >= 0) {
    int mx, my, mw, mh, vis;
    menuRect(mx, my, mw, mh, vis);
    if (_mts.touch(e, _mtop, _menu, _mn, vis, MENU_ROW)) return true;
    if (e.kind != TouchEvent::TAP) return e.kind != TouchEvent::RELEASE;
    if (inRect(e.x, e.y, mx, my + 5, mw, vis * MENU_ROW)) {
      int mi = _mtop + (e.y - my - 5) / MENU_ROW;
      if (mi >= 0 && mi < _mn) {
        _menu = mi;
        action(_mact[mi]);
      }
    } else {
      closeMenu();
    }
    return true;
  }

  // drag scrolls the filtered list
  if (_ts.touch(e, _top, _sel, _fn, VISIBLE, ROW_H)) return true;
  if (e.kind == TouchEvent::LONG && _mode == M_LIST) {   // long press: start ticking contacts
    int idx = _top + (e.y - LIST_TOP) / ROW_H;
    if (e.y >= LIST_TOP && idx >= 0 && idx < _fn) {
      _sel = idx;
      enterSelect();
      uint8_t p[6];
      if (_mode == M_SELECT && rowPub(idx, p)) setMark(p, true);
      return true;
    }
    return false;
  }
  if (e.kind != TouchEvent::TAP) return false;
  if (e.y < LIST_TOP) {
    if (e.y > STATUS_H && e.x >= CHIP_X) openMenu(_mode == M_SELECT ? MK_SELECT : MK_LIST);
    return true;
  }
  // idx is filtered list row, not raw contact index
  int idx = _top + (e.y - LIST_TOP) / ROW_H;
  if (idx >= 0 && idx < _fn) {
    if (_mode == M_SELECT) {
      _sel = idx;
      uint8_t p[6];
      if (rowPub(idx, p)) setMark(p, !isMarked(p));
    } else if (idx == _sel) {
      openMenu(MK_CONTACT);
    } else {
      _sel = idx;
    }
  }
  return true;
}
