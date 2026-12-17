#include "AllScreens.h"
#include <esp_heap_caps.h>
#include <helpers/TxtDataHelpers.h>
#include <ctype.h>

/*
 * Download map packs over WiFi. On enter the screen fetches maps/index.txt
 * from the flasher site, lists every available region, and lets you type to
 * filter and press enter to pull the selected .mdm onto the SD card.
 */

#define MD_ROW_H 18
#define MD_TOP   (STATUS_H + 4)
#define MD_VIS   ((SCREEN_H - MD_TOP - 16) / MD_ROW_H)

static bool ci_contains(const char* hay, const char* needle) {
  if (!needle[0]) return true;
  for (const char* h = hay; *h; h++) {
    const char* a = h; const char* b = needle;
    while (*a && *b && tolower((uint8_t)*a) == tolower((uint8_t)*b)) { a++; b++; }
    if (!*b) return true;
  }
  return false;
}

void MapDownloadScreen::enter() {
  _sel = 0; _top = 0; _flen = 0; _filter[0] = 0;
  _n = 0; _nf = 0; _status = nullptr; _err[0] = 0; _confirm = -1;
  if (ui.wifiState() != 2) {
    _status = "Connect WiFi first (Settings > WiFi)";
    return;
  }
  ui.toast("Fetching map list...", C_CYAN);
  loadIndex();
}

void MapDownloadScreen::loadIndex() {
  // 4 KB only while parsing, in PSRAM (was a static buffer in internal RAM)
  const size_t BUF_SZ = 4096;
  char* buf = (char*)heap_caps_malloc(BUF_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf) { _status = "Out of memory"; return; }
  int len = 0;
  const char* err = ui.downloadMapIndex(buf, BUF_SZ, len);
  if (err) { _status = err; heap_caps_free(buf); return; }

  _n = 0;
  char* p = buf;
  while (*p && _n < MAPDL_MAX) {
    char* nl = strchr(p, '\n');
    if (nl) *nl = 0;
    char* bar = strchr(p, '|');
    if (bar && p[0]) {
      *bar = 0;
      StrHelper::strncpy(_codes[_n], p, sizeof(_codes[_n]));
      StrHelper::strncpy(_names[_n], bar + 1, sizeof(_names[_n]));
      // trim a trailing CR if the file has CRLF line endings
      int nlen = strlen(_names[_n]);
      if (nlen > 0 && _names[_n][nlen - 1] == '\r') _names[_n][nlen - 1] = 0;
      _n++;
    }
    if (!nl) break;
    p = nl + 1;
  }
  heap_caps_free(buf);               // names and codes were copied out above
  _status = _n ? nullptr : "No regions found";
  rebuildFilter();
}

void MapDownloadScreen::rebuildFilter() {
  _nf = 0;
  for (int i = 0; i < _n; i++)
    if (ci_contains(_names[i], _filter)) _filt[_nf++] = i;
  if (_sel >= _nf) _sel = _nf > 0 ? _nf - 1 : 0;
  if (_sel < 0) _sel = 0;
  _top = 0;
}

void MapDownloadScreen::downloadSel() {
  if (_nf == 0) return;
  // First press only asks: a click while rolling the trackball (or a stray
  // tap) used to start downloading whatever row it was on.
  if (_confirm != _sel) { _confirm = _sel; return; }
  _confirm = -1;
  int idx = _filt[_sel];
  const char* err = ui.downloadMapPack(_codes[idx]);
  if (err) {
    ui.toast(err, C_RED);
    StrHelper::strncpy(_err, err, sizeof(_err));   // the toast is gone in 2.6 s
  } else {
    char msg[40];
    snprintf(msg, sizeof(msg), "%s map saved", _names[idx]);
    ui.toast(msg, C_GREEN);
  }
}

void MapDownloadScreen::draw() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Download maps");
  c.setTextSize(1);

  if (_status) {
    c.setTextColor(C_YELLOW);
    c.setCursor(10, 60);
    c.print(_status);
    c.setTextColor(C_FG_FAINT);
    c.setCursor(10, SCREEN_H - 12);
    c.print("back to return");
    return;
  }

  if (_sel < _top) _top = _sel;
  if (_sel >= _top + MD_VIS) _top = _sel - MD_VIS + 1;

  for (int r = _top; r < _nf && r < _top + MD_VIS; r++) {
    int i = _filt[r];
    int y = MD_TOP + (r - _top) * MD_ROW_H;
    bool sel = r == _sel;
    if (sel) c.fillRoundRect(2, y - 1, SCREEN_W - 4, MD_ROW_H - 1, 4, C_BG_RAISED);
    c.setTextColor(sel ? C_FG : C_FG_DIM);
    c.setCursor(8, y + 4);
    c.print(_names[i]);
    if (sel) {
      bool ask = _confirm == r;
      c.setTextColor(ask ? C_YELLOW : C_ACCENT);
      c.setCursor(SCREEN_W - 8 - 8 * 6, y + 4);
      c.print(ask ? "confirm?" : "download");
    }
  }

  // filter / hint bar
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, SCREEN_H - 12);
  if (_err[0]) {
    c.setTextColor(C_RED);
    c.print(_err);
  } else if (_confirm >= 0 && _confirm == _sel && _sel < _nf) {
    char nm[21], line[52];
    ellipsize(nm, sizeof(nm), _names[_filt[_sel]]);
    snprintf(line, sizeof(line), "Download %s? press again", nm);
    c.setTextColor(C_YELLOW);
    c.print(line);
  } else if (_flen > 0) {
    char line[48];
    snprintf(line, sizeof(line), "search: %s   (%d)", _filter, _nf);
    c.setTextColor(C_YELLOW);
    c.print(line);
  } else {
    c.print("type to search   enter twice = download");
  }
}

bool MapDownloadScreen::key(uint8_t k) {
  if (_status) return false;
  _err[0] = 0;
  if (k == 0x0D) { downloadSel(); return true; }
  _confirm = -1;                         // any other key cancels a pending download
  if (k == 0x08 || k == 0x7F) {          // backspace / delete
    if (_flen == 0) return false;        // nothing typed -> back, like other lists
    _filter[--_flen] = 0; rebuildFilter();
    return true;
  }
  if (k >= 32 && k < 127 && _flen < (int)sizeof(_filter) - 1) {
    _filter[_flen++] = k;
    _filter[_flen] = 0;
    rebuildFilter();
    return true;
  }
  return false;
}

bool MapDownloadScreen::nav(NavEvent e) {
  if (_status) return false;
  _err[0] = 0;
  if (e != NAV_SELECT) _confirm = -1;    // moving cancels a pending download
  switch (e) {
    case NAV_UP:     if (_sel > 0) _sel--; return true;
    case NAV_DOWN:   if (_sel < _nf - 1) _sel++; return true;
    case NAV_SELECT: downloadSel(); return true;
    default: return false;
  }
}

bool MapDownloadScreen::touch(const TouchEvent& e) {
  if (_status) return false;
  {
    // drag scrolls the region list; moving cancels a pending download, as
    // the trackball does
    int top0 = _top, sel0 = _sel;
    if (_ts.touch(e, _top, _sel, _nf, MD_VIS, MD_ROW_H)) {
      if (_top != top0 || _sel != sel0) _confirm = -1;
      return true;
    }
  }
  if (e.kind != TouchEvent::TAP) return false;
  _err[0] = 0;
  if (e.y < MD_TOP) return false;
  int r = _top + (e.y - MD_TOP) / MD_ROW_H;
  if (r >= 0 && r < _nf) { _sel = r; downloadSel(); return true; }
  return false;
}
