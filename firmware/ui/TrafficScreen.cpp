#include "AllScreens.h"
#include "TrafficLog.h"
#include "../MyMesh.h"
#include <helpers/AdvertDataHelpers.h>
#include <helpers/TxtDataHelpers.h>
#include <RTClib.h>

// ============================================================ Traffic log

#define TR_SUM_Y   (STATUS_H + 4)
#define TR_HDR_Y   (STATUS_H + 16)
#define TR_TOP     (STATUS_H + 26)
#define TR_ROW_H   12
#define TR_ROWS    15                       // 44 + 15*12 = 224
#define TR_FOOT_Y  (SCREEN_H - 10)
#define TR_DET_TOP (STATUS_H + 4)
#define TR_DET_H   11
#define TR_DET_ROWS 18                      // 22 + 18*11 = 220

// column x positions (6 px per character)
#define TC_TYPE  4
#define TC_FROM  34     // 17 chars
#define TC_ROUTE 142    // 8 chars
#define TC_RSSI  196
#define TC_SNR   226
#define TC_AGE   262
#define TC_COPY  290

static void fmtAge(char* out, size_t sz, uint32_t ms_ago) {
  uint32_t s = ms_ago / 1000;
  if (s < 60)        snprintf(out, sz, "%lus", (unsigned long)s);
  else if (s < 3600) snprintf(out, sz, "%lum", (unsigned long)(s / 60));
  else               snprintf(out, sz, "%luh", (unsigned long)(s / 3600));
}

static const char* nodeTypeName(uint8_t t) {
  switch (t) {
    case ADV_TYPE_CHAT:     return "companion";
    case ADV_TYPE_REPEATER: return "repeater";
    case ADV_TYPE_ROOM:     return "room";
    case ADV_TYPE_SENSOR:   return "sensor";
    default:                return "unknown";
  }
}

// short route label for the list ("Flood 3", "Direct", "Direct 2", "Hop 1/3")
static void fmtRouteShort(char* out, size_t sz, const TrafficEntry& e) {
  int n = TrafficLog::pathHashCount(e);
  if (TrafficLog::payloadType(e) == PAYLOAD_TYPE_TRACE) {
    snprintf(out, sz, "Hop %d/%d", e.trace_done > 99 ? 99 : e.trace_done, n > 99 ? 99 : n);
  } else if (TrafficLog::isFlood(e)) {
    snprintf(out, sz, "Flood %d", n);
  } else if (n == 0) {
    snprintf(out, sz, "Direct");
  } else {
    snprintf(out, sz, "Direct %d", n);
  }
}

void TrafficScreen::enter() {
  _details = false;
  _sel_seq = 0;
  _top = 0;
  _det_scroll = 0;
}

void TrafficScreen::rebuild() {
  _n = 0;
  int total = g_traffic.count();
  const int cap = (int)(sizeof(_seqs) / sizeof(_seqs[0]));
  for (int i = 0; i < total && _n < cap; i++) {
    const TrafficEntry* e = g_traffic.at(i);
    if (e && TrafficLog::matches(*e, _filter)) _seqs[_n++] = e->seq;
  }
}

int TrafficScreen::selIndex() {
  if (_n == 0) return 0;
  if (_sel_seq == 0) return 0;
  for (int i = 0; i < _n; i++) if (_seqs[i] == _sel_seq) return i;
  // the selected packet left the log: hold the same place in the list
  int idx = _top < _n ? _top : _n - 1;
  _sel_seq = idx == 0 ? 0 : _seqs[idx];
  return idx;
}

void TrafficScreen::moveSel(int delta) {
  rebuild();
  if (_n == 0) return;
  int idx = selIndex() + delta;
  if (idx < 0) idx = 0;
  if (idx >= _n) idx = _n - 1;
  _sel_seq = idx == 0 ? 0 : _seqs[idx];   // top row = follow the newest packet
}

void TrafficScreen::openDetails() {
  rebuild();
  if (_n == 0) return;
  _det_seq = _seqs[selIndex()];
  _det_scroll = 0;
  _details = true;
}

void TrafficScreen::stepDetails(int delta) {
  rebuild();
  int idx = -1;
  for (int i = 0; i < _n; i++) if (_seqs[i] == _det_seq) { idx = i; break; }
  if (idx < 0) return;
  idx += delta;
  if (idx < 0 || idx >= _n) return;
  _det_seq = _seqs[idx];
  _sel_seq = idx == 0 ? 0 : _det_seq;      // list selection follows
  _det_scroll = 0;
}

void TrafficScreen::draw() {
  if (_details) drawDetails();
  else drawList();
}

void TrafficScreen::drawList() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Traffic");
  c.setTextSize(1);

  rebuild();
  uint32_t now = millis();

  // summary strip over all packet types: count, rate, airtime share, window
  int all = g_traffic.count();
  uint32_t span = now < TRAFFIC_WINDOW_MS ? now : TRAFFIC_WINDOW_MS;
  if (all >= TRAFFIC_MAX) {             // ring is full: window is what it still holds
    const TrafficEntry* o = g_traffic.at(all - 1);
    if (o) span = now - o->ms;
  }
  if (span < 60000UL) span = 60000UL;   // avoid silly rates in the first minute
  uint32_t air = 0;
  for (int i = 0; i < all; i++) {
    const TrafficEntry* e = g_traffic.at(i);
    if (e) air += e->air_ms;
  }
  char sum[48];
  snprintf(sum, sizeof(sum), "%d pkts  %.1f/min  air %.1f%%  %lum",
           all, all * 60000.0f / span, air * 100.0f / span, (unsigned long)((span + 30000UL) / 60000UL));
  c.setTextColor(C_FG_DIM);
  c.setCursor(4, TR_SUM_Y);
  c.print(sum);

  char flt[20];
  snprintf(flt, sizeof(flt), "< %s >", TrafficLog::filterName(_filter));
  int fw = strlen(flt) * 6;
  c.fillRoundRect(SCREEN_W - fw - 8, TR_SUM_Y - 2, fw + 6, 11, 3,
                  _filter == TFILT_ALL ? C_BG_ALT : C_ACCENT_DK);
  c.setTextColor(_filter == TFILT_ALL ? C_FG_DIM : C_FG);
  c.setCursor(SCREEN_W - fw - 5, TR_SUM_Y);
  c.print(flt);

  // column header
  c.setTextColor(C_FG_FAINT);
  c.setCursor(TC_TYPE, TR_HDR_Y);  c.print("TYPE");
  c.setCursor(TC_FROM, TR_HDR_Y);  c.print("FROM");
  c.setCursor(TC_ROUTE, TR_HDR_Y); c.print("ROUTE");
  c.setCursor(TC_RSSI, TR_HDR_Y);  c.print("RSSI");
  c.setCursor(TC_SNR, TR_HDR_Y);   c.print("SNR");
  c.setCursor(TC_AGE, TR_HDR_Y);   c.print("AGE");

  if (_n == 0) {
    c.setTextColor(C_FG_FAINT);
    char m[52];
    if (_filter == TFILT_ALL) snprintf(m, sizeof(m), "No packets heard in the last hour");
    else snprintf(m, sizeof(m), "No %s packets in the last hour", TrafficLog::filterName(_filter));
    c.setCursor(SCREEN_W / 2 - (int)strlen(m) * 3, 120);
    c.print(m);
  } else {
    int sel = selIndex();
    if (sel < _top) _top = sel;
    if (sel >= _top + TR_ROWS) _top = sel - TR_ROWS + 1;
    if (_top > _n - 1) _top = _n - 1;
    if (_top < 0) _top = 0;

    for (int r = 0; r < TR_ROWS && _top + r < _n; r++) {
      const TrafficEntry* e = g_traffic.bySeq(_seqs[_top + r]);
      if (!e) continue;
      int y = TR_TOP + r * TR_ROW_H;
      bool selected = (_top + r) == sel;
      if (selected) c.fillRoundRect(1, y - 2, SCREEN_W - 2, TR_ROW_H, 3, C_ACCENT_DK);

      c.setTextColor(TrafficLog::typeColor(*e));
      c.setCursor(TC_TYPE, y);
      c.print(TrafficLog::shortType(*e));

      char from[TRAFFIC_FROM_LEN + 2];
      StrHelper::strncpy(from, e->from, 18);          // column is 17 characters wide
      if (e->flags & TF_FROM_AMBIG) {                 // several nodes share this hash
        size_t fl = strlen(from);
        if (fl > 16) fl = 16;
        from[fl] = '?';
        from[fl + 1] = 0;
      }
      c.setTextColor((e->flags & TF_FROM_SELF) ? C_GREEN :
                     (e->flags & TF_FROM_HASH) ? C_FG_DIM : C_FG);
      c.setCursor(TC_FROM, y);
      c.print(from);

      char t[16];
      fmtRouteShort(t, sizeof(t), *e);
      c.setTextColor(C_FG_DIM);
      c.setCursor(TC_ROUTE, y);
      c.print(t);

      snprintf(t, sizeof(t), "%d", (int)e->rssi);
      c.setCursor(TC_RSSI, y);
      c.print(t);

      float snr = e->snr4 / 4.0f;
      snprintf(t, sizeof(t), "%.1f", snr);
      c.setTextColor(snr > 2 ? C_GREEN : snr > -8 ? C_YELLOW : C_RED);
      c.setCursor(TC_SNR, y);
      c.print(t);

      fmtAge(t, sizeof(t), now - e->ms);
      c.setTextColor(C_FG_DIM);
      c.setCursor(TC_AGE, y);
      c.print(t);

      if (e->copy > 1) {
        snprintf(t, sizeof(t), "x%u", (unsigned)e->copy);
        c.setTextColor(C_FG_FAINT);
        c.setCursor(TC_COPY, y);
        c.print(t);
      }
    }
  }

  c.setTextColor(C_FG_FAINT);
  c.setCursor(4, TR_FOOT_Y);
  c.print("Enter=details  </>=filter  hold=back");
}

void TrafficScreen::drawDetails() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Packet details");
  c.setTextSize(1);

  const TrafficEntry* e = g_traffic.bySeq(_det_seq);
  if (!e) {
    c.setTextColor(C_FG_DIM);
    c.setCursor(10, 100);
    c.print("This packet has left the log");
    c.setCursor(10, 114);
    c.print("(older than 1 hour, or 100 newer packets).");
    c.setTextColor(C_FG_FAINT);
    c.setCursor(4, TR_FOOT_Y);
    c.print("hold/Enter=back to list");
    _det_lines = 0;
    return;
  }

  // Lines are produced in order; only the visible window is drawn, so a long
  // path costs nothing until it is scrolled to.
  int line = 0, drawn = 0;
  char buf[64];
  auto emit = [&](uint16_t col, const char* text) {
    if (line >= _det_scroll && drawn < TR_DET_ROWS) {
      char t[53];
      ellipsize(t, sizeof(t), text);             // 52 chars max on a 320 px row
      c.setTextColor(col);
      c.setCursor(4, TR_DET_TOP + drawn * TR_DET_H);
      c.print(t);
      drawn++;
    }
    line++;
  };
  auto visible = [&]() { return line >= _det_scroll && drawn < TR_DET_ROWS; };

  uint8_t type = TrafficLog::payloadType(*e);
  uint32_t now = millis();

  snprintf(buf, sizeof(buf), "%s  (%s)", TrafficLog::longType(*e), TrafficLog::shortType(*e));
  emit(TrafficLog::typeColor(*e), buf);

  // who
  const char* amb = (e->flags & TF_FROM_AMBIG) ? "?" : "";
  if (type == PAYLOAD_TYPE_GRP_TXT || type == PAYLOAD_TYPE_GRP_DATA) {
    if (e->flags & TF_FROM_HASH) snprintf(buf, sizeof(buf), "Channel: not one of yours (hash %02x)", e->src);
    else snprintf(buf, sizeof(buf), "Channel: %s%s  (hash %02x)", e->from, amb, e->src);
    emit(C_FG, buf);
  } else if (type == PAYLOAD_TYPE_ADVERT) {
    snprintf(buf, sizeof(buf), "From: %s  (%s, key %02x..)", e->from, nodeTypeName(e->sub), e->src);
    emit(C_FG, buf);
  } else if (strcmp(e->from, "-") != 0) {
    if (e->flags & TF_FROM_HASH) snprintf(buf, sizeof(buf), "From: unknown node (%s)", e->from);
    else if (e->flags & TF_FROM_AMBIG) snprintf(buf, sizeof(buf), "From: %s? (hash %02x, shared)", e->from, e->src);
    else snprintf(buf, sizeof(buf), "From: %s  (hash %02x)", e->from, e->src);
    emit(C_FG, buf);
  } else {
    emit(C_FG_DIM, "From: not in this packet type");
  }
  if (e->flags & TF_HAS_DEST) {
    if (visible()) {
      char nm[32];
      int m = TrafficLog::resolveHash(ui, &e->dest, 1, false, nm, sizeof(nm));
      if (m == 0) snprintf(buf, sizeof(buf), "To: unknown node (hash %02x)", e->dest);
      else snprintf(buf, sizeof(buf), "To: %s%s  (hash %02x)", nm, m > 1 ? "?" : "", e->dest);
      emit(C_FG, buf);
    } else {
      line++;
    }
  }

  // when
  {
    char ago[12];
    fmtAge(ago, sizeof(ago), now - e->ms);
    if (e->epoch > 1000000000UL) {
      DateTime dt(e->epoch + (ui.localEpoch() - ui.epochNow()));
      snprintf(buf, sizeof(buf), "Heard: %s ago, at %02d:%02d:%02d", ago, dt.hour(), dt.minute(), dt.second());
    } else {
      snprintf(buf, sizeof(buf), "Heard: %s ago", ago);
    }
    emit(C_FG, buf);
  }

  // route
  int hops = TrafficLog::pathHashCount(*e);
  const char* scoped = TrafficLog::hasTransport(*e) ? ", scoped" : "";
  if (type == PAYLOAD_TYPE_TRACE) {
    snprintf(buf, sizeof(buf), "Route: trace, %u of %d hops done", (unsigned)e->trace_done, hops);
  } else if (TrafficLog::isFlood(*e)) {
    if (hops == 0) snprintf(buf, sizeof(buf), "Route: flood, heard straight from sender%s", scoped);
    else snprintf(buf, sizeof(buf), "Route: flood, %d hop%s so far%s", hops, hops == 1 ? "" : "s", scoped);
  } else {
    if (hops == 0) snprintf(buf, sizeof(buf), "Route: direct, last hop%s", scoped);
    else snprintf(buf, sizeof(buf), "Route: direct, %d hop%s still to go%s", hops, hops == 1 ? "" : "s", scoped);
  }
  emit(C_FG, buf);

  snprintf(buf, sizeof(buf), "Signal: RSSI %d dBm   SNR %.1f dB", (int)e->rssi, e->snr4 / 4.0f);
  emit(C_FG, buf);
  snprintf(buf, sizeof(buf), "Size: %u bytes   airtime about %u ms", (unsigned)e->len, (unsigned)e->air_ms);
  emit(C_FG, buf);
  if (e->copy > 1) snprintf(buf, sizeof(buf), "Copy: heard %u times (repeated by others)", (unsigned)e->copy);
  else snprintf(buf, sizeof(buf), "Copy: first time heard");
  emit(e->copy > 1 ? C_FG_DIM : C_FG, buf);

  // type specific
  if (e->flags & TF_HAS_AUX) {
    if (type == PAYLOAD_TYPE_ACK) snprintf(buf, sizeof(buf), "Ack code: %08lx", (unsigned long)e->aux);
    else snprintf(buf, sizeof(buf), "Tag: %08lx", (unsigned long)e->aux);
    emit(C_FG_DIM, buf);
  }
  if (type == PAYLOAD_TYPE_TRACE && e->trace_done > 0) {
    int ns = e->trace_done < TRAFFIC_TRACE_SNRS ? e->trace_done : TRAFFIC_TRACE_SNRS;
    int u = snprintf(buf, sizeof(buf), "Hop SNRs:");
    for (int i = 0; i < ns && u > 0 && u < (int)sizeof(buf) - 8; i++)
      u += snprintf(buf + u, sizeof(buf) - u, " %.1f", e->trace_snr[i] / 4.0f);
    emit(C_FG_DIM, buf);
  }

  // path, hop by hop, with repeater names where we know them
  int hsz = TrafficLog::pathHashSize(*e);
  if (hops == 0) {
    emit(C_FG_DIM, type == PAYLOAD_TYPE_TRACE ? "Path: none" : "Path: none (no repeaters)");
  } else {
    if (type == PAYLOAD_TYPE_TRACE) snprintf(buf, sizeof(buf), "Trace route (%d-byte hashes):", hsz);
    else if (TrafficLog::isFlood(*e)) snprintf(buf, sizeof(buf), "Path so far (%d-byte hashes, sender side first):", hsz);
    else snprintf(buf, sizeof(buf), "Path still to go (%d-byte hashes, next first):", hsz);
    emit(C_FG_DIM, buf);
    for (int h = 0; h < hops; h++) {
      if (!visible()) { line++; continue; }
      const uint8_t* ph = &e->path[h * hsz];
      char hex[20];
      int show = hsz > 4 ? 4 : hsz;          // 8-byte trace hashes: first 4 bytes is plenty
      int u = 0;
      for (int b = 0; b < show; b++) u += snprintf(hex + u, sizeof(hex) - u, "%02x", ph[b]);
      char nm[32];
      int m = TrafficLog::resolveHash(ui, ph, hsz > 6 ? 6 : hsz, true, nm, sizeof(nm));
      const char* note = "";
      if (type != PAYLOAD_TYPE_TRACE) {
        if (TrafficLog::isFlood(*e) && h == hops - 1) note = "  <- heard";
        else if (!TrafficLog::isFlood(*e) && h == 0) note = "  <- next";
      }
      char nn[19];
      ellipsize(nn, sizeof(nn), m ? nm : "unknown");
      if (m > 1) snprintf(buf, sizeof(buf), "%2d. %-8s %s (+%d)%s", h + 1, hex, nn, m - 1, note);
      else snprintf(buf, sizeof(buf), "%2d. %-8s %s%s", h + 1, hex, nn, note);
      emit(m ? C_FG : C_FG_DIM, buf);
    }
  }

  _det_lines = line;
  if (_det_scroll > 0 && _det_scroll > _det_lines - TR_DET_ROWS) {
    _det_scroll = _det_lines > TR_DET_ROWS ? _det_lines - TR_DET_ROWS : 0;
    ui.requestDraw();                     // content shrank: redraw at the new scroll
  }

  c.setTextColor(C_FG_FAINT);
  c.setCursor(4, TR_FOOT_Y);
  c.print(_det_lines > TR_DET_ROWS ? "up/dn=scroll  </>=newer/older  hold=back"
                                   : "</>=newer/older packet  hold=back");
}

bool TrafficScreen::key(uint8_t k) {
  if (_details) {
    if (k == 0x0D || k == 0x08 || k == 0x7F || k == 0x1B || k == '`') {
      _details = false;
      return true;
    }
    return false;    // i/k/j/l fall through to nav()
  }
  if (k == 0x0D) { openDetails(); return true; }
  if (k == 'f' || k == 'F') {
    _filter = (_filter + 1) % TFILT_COUNT;
    _sel_seq = 0; _top = 0;
    return true;
  }
  return false;      // backspace with nothing to do: global back
}

bool TrafficScreen::nav(NavEvent e) {
  if (_details) {
    switch (e) {
      case NAV_UP:    if (_det_scroll > 0) _det_scroll--; return true;
      case NAV_DOWN:  if (_det_scroll + TR_DET_ROWS < _det_lines) _det_scroll++; return true;
      case NAV_LEFT:  stepDetails(-1); return true;   // newer
      case NAV_RIGHT: stepDetails(+1); return true;   // older
      case NAV_SELECT:
      case NAV_BACK:  _details = false; return true;
      default: return false;
    }
  }
  switch (e) {
    case NAV_UP:    moveSel(-1); return true;
    case NAV_DOWN:  moveSel(+1); return true;
    case NAV_LEFT:  _filter = (_filter + TFILT_COUNT - 1) % TFILT_COUNT; _sel_seq = 0; _top = 0; return true;
    case NAV_RIGHT: _filter = (_filter + 1) % TFILT_COUNT; _sel_seq = 0; _top = 0; return true;
    case NAV_SELECT: openDetails(); return true;
    default: return false;   // NAV_BACK: leave the screen
  }
}

bool TrafficScreen::touch(const TouchEvent& e) {
  if (_details) {
    // drag scrolls a long packet (path lines); a tap that ends it stays put
    if (_ts.touch(e, _det_scroll, _det_lines, TR_DET_ROWS, TR_DET_H)) return true;
    if (e.kind == TouchEvent::TAP) { _details = false; return true; }
    if (e.kind == TouchEvent::RELEASE && e.dx > 90 && abs(e.dy) < 60) { _details = false; return true; }
    return false;
  }
  if (e.kind == TouchEvent::DRAG || e.kind == TouchEvent::TAP || e.kind == TouchEvent::RELEASE) {
    // drag scrolls the list. The selection is kept by packet (seq), so map it
    // to a row and back; the top row means "follow the newest packet".
    rebuild();
    int sel = selIndex();
    if (_ts.touch(e, _top, sel, _n, TR_ROWS, TR_ROW_H)) {
      if (e.kind == TouchEvent::DRAG && _n > 0) _sel_seq = sel == 0 ? 0 : _seqs[sel];
      return true;
    }
  }
  if (e.kind != TouchEvent::TAP) return false;
  if (e.y < STATUS_H) return false;
  if (e.y < TR_HDR_Y + 8) {                 // summary / filter strip: next filter
    _filter = (_filter + 1) % TFILT_COUNT;
    _sel_seq = 0; _top = 0;
    return true;
  }
  if (e.y < TR_TOP - 2) return true;
  int row = (e.y - (TR_TOP - 2)) / TR_ROW_H;
  rebuild();
  int idx = _top + row;
  if (row < 0 || row >= TR_ROWS || idx < 0 || idx >= _n) return true;
  if (idx == selIndex()) openDetails();
  else _sel_seq = idx == 0 ? 0 : _seqs[idx];
  return true;
}
