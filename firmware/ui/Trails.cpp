#include "Trails.h"
#include "UITask.h"
#include "Waypoints.h"
#include <helpers/sensors/LocationProvider.h>
#include <RTClib.h>
#include <SPIFFS.h>
#include <SD.h>
#include <esp_heap_caps.h>
#include <math.h>

#define TRK_REC_COL   RGB565(255, 120, 20)     // trail being recorded
#define TRK_VIEW_COL  RGB565(200, 70, 230)     // a past trail
#define TRK_START_COL RGB565(60, 190, 90)
#define TRK_CLIMB_HYST 3.0f                    // metres of GPS altitude noise to ignore
#define TRK_CLOCK_OK  1700000000UL             // RTC set (GPS, NTP or companion)

static const char TRK_TAIL_FMT[] =
    "</trkseg></trk></gpx>\n"
    "<!-- meshdeck trail d=%010lu t=%010lu c=%06lu n=%07lu s=%010lu -->\n";
static const char TRK_TAIL_KEY[] = "<!-- meshdeck trail d=";

// ---------------------------------------------------------------- TrailTrack

void TrailTrack::clear() {
  _n = 0;
  _stride = 1;
  _skip = 0;
  _has_last = false;
}

void TrailTrack::release() {
  clear();
  if (_p) { heap_caps_free(_p); _p = nullptr; }
}

bool TrailTrack::add(int32_t lat, int32_t lon) {
  if (!_p) {
    const size_t sz = (size_t)TRK_MAX * 2 * sizeof(int32_t);
    _p = (int32_t*)heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!_p) _p = (int32_t*)heap_caps_malloc(sz, MALLOC_CAP_8BIT);
    if (!_p) return false;
  }
  if (_skip > 0) {                       // decimated away, but still drawn as the newest point
    _skip--;
    _has_last = true;
    _last_lat = lat;
    _last_lon = lon;
    return true;
  }
  if (_n >= TRK_MAX) {                   // full: keep every other point, then thin new ones too
    int m = 0;
    for (int i = 0; i < _n; i += 2, m++) {
      _p[m * 2] = _p[i * 2];
      _p[m * 2 + 1] = _p[i * 2 + 1];
    }
    _n = m;
    _stride *= 2;
  }
  _p[_n * 2] = lat;
  _p[_n * 2 + 1] = lon;
  _n++;
  _skip = _stride - 1;
  _has_last = false;
  return true;
}

void TrailTrack::at(int i, int32_t& lat, int32_t& lon) const {
  if (i < _n) { lat = _p[i * 2]; lon = _p[i * 2 + 1]; }
  else        { lat = _last_lat; lon = _last_lon; }
}

template <typename T> static void swapv(T& a, T& b) { T t = a; a = b; b = t; }

void TrailTrack::swap(TrailTrack& o) {
  swapv(_p, o._p);
  swapv(_n, o._n);
  swapv(_stride, o._stride);
  swapv(_skip, o._skip);
  swapv(_has_last, o._has_last);
  swapv(_last_lat, o._last_lat);
  swapv(_last_lon, o._last_lon);
}

// ---------------------------------------------------------------- helpers

static void climbStep(float ele, float& ref, bool& ok, float& climb) {
  if (!ok) { ref = ele; ok = true; return; }
  if (ele > ref + TRK_CLIMB_HYST)      { climb += ele - ref; ref = ele; }
  else if (ele < ref - TRK_CLIMB_HYST) { ref = ele; }
}

static const char* baseName(const char* p) {
  const char* s = strrchr(p, '/');
  return s ? s + 1 : p;
}

static void trailPath(char* out, size_t n, const char* name) {
  snprintf(out, n, "%s/%s", TRK_DIR, name);
}

// Is the summary comment there? Fills st from it.
static bool readSummary(File& f, TrailStats& st, bool& closed) {
  char buf[161];
  const size_t sz = f.size();
  const size_t want = sz < sizeof(buf) - 1 ? sz : sizeof(buf) - 1;
  closed = false;
  if (want == 0 || !f.seek(sz - want)) return false;
  const int r = f.read((uint8_t*)buf, want);
  if (r <= 0) return false;
  buf[r] = 0;
  closed = strstr(buf, "</gpx>") != nullptr;
  const char* k = strstr(buf, TRK_TAIL_KEY);
  if (!k) return false;
  unsigned long d, t, c, n, s;
  if (sscanf(k + strlen(TRK_TAIL_KEY) - 2, "d=%lu t=%lu c=%lu n=%lu s=%lu", &d, &t, &c, &n, &s) != 5)
    return false;
  if (!strstr(k, "-->")) return false;   // cut off mid-comment
  st.dist_m = (float)d;
  st.dur_s = t;
  st.climb_m = (float)c;
  st.points = n;
  st.start_utc = s;
  st.known = true;
  return true;
}

// "2026-11-30T19:43:05Z" -> UTC epoch (0 if it doesn't parse)
static uint32_t parseIsoTime(const char* s) {
  int y, mo, d, h, mi, se;
  if (sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &se) != 6) return 0;
  if (y < 2000 || y > 2099 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
  return DateTime(y, mo, d, h, mi, se).unixtime();
}

static double attrNum(const char* tag, const char* name, bool& ok) {
  // name is " lat=" etc. Accept ' or " quotes.
  const char* p = strstr(tag, name);
  ok = false;
  if (!p) return 0;
  p += strlen(name);
  if (*p != '"' && *p != '\'') return 0;
  char* end = nullptr;
  double v = strtod(p + 1, &end);
  ok = end && end != p + 1;
  return v;
}

/*
 * Stream every <trkpt> in a GPX file. Works on our one-point-per-line files and
 * on GPX from elsewhere (any layout), as long as one <trkpt> element fits the
 * buffer. good_end: file offset just after the last complete point (or after
 * <trkseg> when there are none; 0 if not even that was found).
 */
typedef void (*TrkPtFn)(void* ctx, double lat, double lon, bool has_ele, float ele, uint32_t utc);

static bool scanGpx(File& f, TrkPtFn fn, void* ctx, uint32_t& good_end) {
  const int CAP = 2048;
  char* buf = (char*)malloc(CAP + 1);
  if (!buf) return false;
  good_end = 0;
  uint32_t base = 0;                     // file offset of buf[0]
  int len = 0;
  bool eof = false;
  f.seek(0);
  while (true) {
    if (!eof && len < CAP) {
      int r = f.read((uint8_t*)buf + len, CAP - len);
      if (r <= 0) eof = true;
      else {
        for (int i = len; i < len + r; i++) if (buf[i] == 0) buf[i] = ' ';   // keep strstr going
        len += r;
      }
    }
    buf[len] = 0;
    if (good_end == 0) {
      char* ts = strstr(buf, "<trkseg>");
      if (ts) good_end = base + (uint32_t)(ts - buf) + 8;
    }
    int pos = 0;
    while (true) {
      char* s = strstr(buf + pos, "<trkpt");
      if (!s) {                          // keep a few bytes in case "<trkpt" is split
        int keep = len - pos < 8 ? len - pos : 8;
        pos = len - keep;
        break;
      }
      char* gt = strchr(s, '>');
      if (!gt) { pos = (int)(s - buf); break; }
      char* e;
      if (gt > s && gt[-1] == '/') e = gt + 1;              // <trkpt .../>
      else {
        e = strstr(gt, "</trkpt>");
        if (!e) { pos = (int)(s - buf); break; }
        e += 8;
      }
      char save = *e;
      *e = 0;
      char save_gt = *gt;
      *gt = 0;                           // attributes only
      bool ok_lat, ok_lon;
      double lat = attrNum(s, " lat=", ok_lat);
      double lon = attrNum(s, " lon=", ok_lon);
      *gt = save_gt;
      bool has_ele = false;
      float ele = 0;
      uint32_t utc = 0;
      if (char* el = strstr(gt, "<ele>")) { ele = strtof(el + 5, nullptr); has_ele = true; }
      if (char* tm = strstr(gt, "<time>")) utc = parseIsoTime(tm + 6);
      *e = save;
      if (ok_lat && ok_lon && fabs(lat) <= 90 && fabs(lon) <= 180) fn(ctx, lat, lon, has_ele, ele, utc);
      good_end = base + (uint32_t)(e - buf);
      if (*e == '\n') good_end++;
      pos = (int)(e - buf);
    }
    if (pos == 0 && len >= CAP) pos = 6; // one element bigger than the buffer: skip it
    memmove(buf, buf + pos, len - pos);
    len -= pos;
    base += pos;
    if (eof && (len == 0 || pos == 0)) break;
  }
  free(buf);
  return true;
}

struct StatCtx {
  TrailStats* st;
  TrailTrack* trk;
  bool have = false;
  double plat = 0, plon = 0;
  float ref = 0;
  bool ele_ok = false;
  uint32_t first_utc = 0, last_utc = 0;
  int32_t min_lat = 0, max_lat = 0, min_lon = 0, max_lon = 0;
};

static void statPoint(void* vctx, double lat, double lon, bool has_ele, float ele, uint32_t utc) {
  StatCtx& c = *(StatCtx*)vctx;
  if (c.have) c.st->dist_m += (float)wpDistanceM(c.plat, c.plon, lat, lon);
  const int32_t la = (int32_t)lround(lat * 1e6), lo = (int32_t)lround(lon * 1e6);
  if (!c.have || la < c.min_lat) c.min_lat = la;
  if (!c.have || la > c.max_lat) c.max_lat = la;
  if (!c.have || lo < c.min_lon) c.min_lon = lo;
  if (!c.have || lo > c.max_lon) c.max_lon = lo;
  c.have = true;
  c.plat = lat;
  c.plon = lon;
  if (has_ele) climbStep(ele, c.ref, c.ele_ok, c.st->climb_m);
  if (utc) {
    if (!c.first_utc) c.first_utc = utc;
    c.last_utc = utc;
  }
  c.st->points++;
  if (c.trk) c.trk->add(la, lo);
}

static void finishStats(StatCtx& c) {
  c.st->start_utc = c.first_utc;
  c.st->dur_s = c.last_utc > c.first_utc ? c.last_utc - c.first_utc : 0;
  c.st->known = true;
}

// ---------------------------------------------------------------- file writing

void Trails::tailText(char* out, size_t n, const TrailStats& st) {
  auto cap = [](double v, unsigned long mx) -> unsigned long {
    if (v < 0) return 0;
    return v > mx ? mx : (unsigned long)(v + 0.5);
  };
  snprintf(out, n, TRK_TAIL_FMT, cap(st.dist_m, 4000000000UL), cap(st.dur_s, 4000000000UL),
           cap(st.climb_m, 999999UL), cap(st.points, 9999999UL), (unsigned long)st.start_utc);
}

static int fmtPoint(char* out, size_t n, int32_t lat, int32_t lon, int32_t ele_dm, uint32_t utc) {
  char tm[40] = "";
  if (utc >= TRK_CLOCK_OK) {
    DateTime dt(utc);
    snprintf(tm, sizeof(tm), "<time>%04d-%02d-%02dT%02d:%02d:%02dZ</time>", dt.year(), dt.month(),
             dt.day(), dt.hour(), dt.minute(), dt.second());
  }
  return snprintf(out, n, "<trkpt lat=\"%.6f\" lon=\"%.6f\"><ele>%.1f</ele>%s</trkpt>\n",
                  lat / 1e6, lon / 1e6, ele_dm / 10.0, tm);
}

// Write the queued points over the old closing tags, then the closing tags and
// summary again. Retrying after a failure rewrites the same bytes.
bool Trails::flush(DeckHW& hw) {
  const size_t cap = (size_t)_qn * 140 + 160;
  char* buf = (char*)malloc(cap);
  if (!buf) return false;
  size_t len = 0;
  for (int i = 0; i < _qn; i++) {
    int w = fmtPoint(buf + len, cap - len, _q[i].lat, _q[i].lon, _q[i].ele_dm, _q[i].utc);
    if (w <= 0 || (size_t)w >= cap - len) break;
    len += w;
  }
  const size_t pts_len = len;
  tailText(buf + len, cap - len, _st);
  len += strlen(buf + len);

  bool ok = false;
  if (hw.sdBegin()) {
    File f = SD.open(_path, "r+");
    if (f) {
      if (f.seek(_data_end)) ok = f.write((const uint8_t*)buf, len) == len;
      f.close();
    }
  }
  hw.sdEnd();
  free(buf);
  if (ok) {
    _data_end += pts_len;
    _qn = 0;
  }
  return ok;
}

void Trails::saveCfg(const char* path) {
  if (!path || !path[0]) { SPIFFS.remove(TRK_CFG); return; }
  File f = SPIFFS.open(TRK_CFG, "w");
  if (f) { f.print(path); f.close(); }
}

// ---------------------------------------------------------------- recording

const char* Trails::start(UITask& ui) {
  if (_rec) return "Already recording";
  const UITask::GpsState gs = ui.gpsState();
  if (gs == UITask::GPS_OFF) return "GPS is off: Settings > GPS module";
  if (gs == UITask::GPS_NO_MODULE) return "No GPS module found";
  const uint32_t utc = ui.epochNow();
  if (!ui.hw.sdBegin()) { ui.hw.sdEnd(); return "No SD card"; }
  SD.mkdir("/meshdeck");
  SD.mkdir(TRK_DIR);

  // name: local date and time, or trail-N while the clock isn't set
  char base[16], name[TRK_NAME_MAX], path[48];
  name[0] = 0;
  if (utc >= TRK_CLOCK_OK) {
    DateTime dt(ui.localEpoch());          // the file name uses local time
    snprintf(base, sizeof(base), "%04d%02d%02d-%02d%02d", dt.year(), dt.month(), dt.day(),
             dt.hour(), dt.minute());
    for (int i = 1; i < 10 && !name[0]; i++) {
      if (i == 1) snprintf(name, sizeof(name), "%s.gpx", base);
      else snprintf(name, sizeof(name), "%s-%d.gpx", base, i);
      trailPath(path, sizeof(path), name);
      if (SD.exists(path)) name[0] = 0;
    }
  } else {
    for (int i = 1; i < 1000 && !name[0]; i++) {
      snprintf(name, sizeof(name), "trail-%03d.gpx", i);
      trailPath(path, sizeof(path), name);
      if (SD.exists(path)) name[0] = 0;
    }
  }
  if (!name[0]) { ui.hw.sdEnd(); return "Too many trails this minute"; }

  char title[32];
  fmtName(title, sizeof(title), name);
  char head[256];
  int hl = snprintf(head, sizeof(head),
                    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                    "<gpx version=\"1.1\" creator=\"MeshDeck\" "
                    "xmlns=\"http://www.topografix.com/GPX/1/1\">\n"
                    "<trk><name>Trail %s</name><trkseg>\n", title);
  _st = TrailStats();
  _st.known = true;
  char tail[160];
  tailText(tail, sizeof(tail), _st);
  bool ok = false;
  File f = SD.open(path, FILE_WRITE);
  if (f) {
    ok = f.write((const uint8_t*)head, hl) == (size_t)hl &&
         f.write((const uint8_t*)tail, strlen(tail)) == strlen(tail);
    f.close();
  }
  if (!ok) SD.remove(path);
  ui.hw.sdEnd();
  if (!ok) return "Can't write to the SD card";

  snprintf(_name, sizeof(_name), "%s", name);
  snprintf(_path, sizeof(_path), "%s", path);
  _data_end = hl;
  _have_last = false;
  _ele_ok = false;
  _qn = 0;
  _dropped = 0;
  _write_warned = false;
  _retry_ms = 0;
  _fix = ui.gpsFix();
  _shown_min = 0;
  _track.clear();
  _rec = true;
  saveCfg(_path);
  return nullptr;
}

bool Trails::tick(UITask& ui) {
  if (!_rec) return false;
  bool changed = false;
  const uint32_t now = millis();
  const bool fix = ui.gpsFix();
  if (fix != _fix) { _fix = fix; changed = true; }

  LocationProvider* loc = (fix && ui.sensors) ? ui.sensors->getLocationProvider() : nullptr;
  if (loc) {
    const int32_t lat = (int32_t)loc->getLatitude(), lon = (int32_t)loc->getLongitude();
    const float ele = loc->getAltitude() / 1000.0f;
    bool take = !_have_last;
    double d = 0;
    if (_have_last && now - _last_ms >= TRK_MIN_MS) {
      d = wpDistanceM(_last_lat / 1e6, _last_lon / 1e6, lat / 1e6, lon / 1e6);
      take = d >= TRK_MIN_M;
    }
    if (take && (lat != 0 || lon != 0)) {
      const uint32_t utc = ui.epochNow();
      if (!_have_last) {
        _start_ms = now;
        _st.start_utc = utc >= TRK_CLOCK_OK ? utc : 0;
      }
      _st.dist_m += (float)d;
      climbStep(ele, _ele_ref, _ele_ok, _st.climb_m);
      _st.points++;
      _have_last = true;
      _last_lat = lat;
      _last_lon = lon;
      _last_ms = now;
      _track.add(lat, lon);
      if (_qn >= TRK_QUEUE) {            // card keeps failing: drop the oldest unwritten point
        memmove(&_q[0], &_q[1], sizeof(QPt) * (TRK_QUEUE - 1));
        _qn--;
        _dropped++;
      }
      if (_qn == 0) _q_first_ms = now;
      _q[_qn++] = { lat, lon, (int32_t)lroundf(ele * 10.0f), utc };
      changed = true;
    }
  }
  if (_have_last) {
    _st.dur_s = (now - _start_ms) / 1000;
    const uint32_t m = _st.dur_s / 60;
    if (m != _shown_min) { _shown_min = m; changed = true; }
  }
  const bool waited = _retry_ms == 0 || (int32_t)(now - _retry_ms) >= 0;
  if (_qn > 0 && waited && (_qn >= TRK_FLUSH_N || now - _q_first_ms >= TRK_FLUSH_MS)) {
    if (!flush(ui.hw)) {
      _retry_ms = now + TRK_RETRY_MS;    // card missing or full: don't retry every second
      if (!_write_warned) { _write_warned = true; ui.toast("Trail: can't write to SD card", C_YELLOW); }
    } else {
      _retry_ms = 0;
      _write_warned = false;
    }
  }
  return changed;
}

void Trails::stop(UITask& ui) {
  if (!_rec) return;
  _rec = false;
  saveCfg(nullptr);
  if (!_have_last) {                     // never got a fix: nothing worth keeping
    if (ui.hw.sdBegin()) SD.remove(_path);
    ui.hw.sdEnd();
    _track.clear();
    ui.toast("Trail stopped: no GPS points", C_FG_DIM);
    return;
  }
  _st.dur_s = (millis() - _start_ms) / 1000;
  const bool ok = flush(ui.hw);
  if (_dropped) Serial.printf("[trail] %lu points not written (SD)\n", (unsigned long)_dropped);
  char d[16], t[16], msg[48];
  wpFmtDist(d, sizeof(d), _st.dist_m);
  fmtDur(t, sizeof(t), _st.dur_s);
  if (ok) snprintf(msg, sizeof(msg), "Trail saved: %s, %s", d, t);
  else snprintf(msg, sizeof(msg), "Trail: last points not saved (SD)");
  ui.toast(msg, ok ? C_GREEN : C_YELLOW);

  // keep it on the map as the shown trail
  _view.swap(_track);
  _track.release();
  snprintf(_view_name, sizeof(_view_name), "%s", _name);
  _view_st = _st;
  for (int i = 0; i < _view.drawCount(); i++) {
    int32_t la, lo;
    _view.at(i, la, lo);
    if (i == 0 || la < _vmin_lat) _vmin_lat = la;
    if (i == 0 || la > _vmax_lat) _vmax_lat = la;
    if (i == 0 || lo < _vmin_lon) _vmin_lon = lo;
    if (i == 0 || lo > _vmax_lon) _vmax_lon = lo;
  }
  _name[0] = 0;
}

// ---------------------------------------------------------------- repair

// Blank out anything after the last whole point and write the closing tags.
bool Trails::repair(DeckHW& hw, const char* path, TrailStats* out) {
  (void)hw;                              // caller holds the SD session
  File f = SD.open(path, "r");
  if (!f) return false;
  const uint32_t size = f.size();
  TrailStats st;
  StatCtx ctx;
  ctx.st = &st;
  ctx.trk = nullptr;
  uint32_t good_end = 0;
  bool ok = scanGpx(f, statPoint, &ctx, good_end);
  f.close();
  if (!ok || good_end == 0) return false;   // not a GPX we can mend
  finishStats(ctx);

  // duration from the first and last point's time, since the recording stopped early
  char tail[160];
  tailText(tail, sizeof(tail), st);
  const uint32_t tl = strlen(tail);
  File w = SD.open(path, "r+");
  if (!w) return false;
  ok = w.seek(good_end);
  if (ok && size > good_end + tl) {      // spaces over the broken bytes (whitespace is fine in XML)
    char sp[64];
    memset(sp, ' ', sizeof(sp));
    uint32_t pad = size - good_end - tl;
    while (ok && pad > 0) {
      uint32_t n = pad < sizeof(sp) ? pad : sizeof(sp);
      ok = w.write((const uint8_t*)sp, n) == n;
      pad -= n;
    }
  }
  if (ok) ok = w.write((const uint8_t*)tail, tl) == tl;
  w.close();
  if (ok && out) *out = st;
  return ok;
}

void Trails::begin(DeckHW& hw) {
  if (!SPIFFS.exists(TRK_CFG)) return;
  char path[48] = "";
  File c = SPIFFS.open(TRK_CFG, "r");
  if (c) {
    int n = c.read((uint8_t*)path, sizeof(path) - 1);
    path[n > 0 ? n : 0] = 0;
    c.close();
  }
  SPIFFS.remove(TRK_CFG);
  if (strncmp(path, TRK_DIR "/", strlen(TRK_DIR) + 1) != 0) return;
  if (!hw.sdBegin()) { hw.sdEnd(); return; }
  File f = SD.open(path, "r");
  if (f) {
    TrailStats st;
    bool closed;
    bool good = readSummary(f, st, closed);
    f.close();
    if (!good) {
      bool ok = repair(hw, path, nullptr);
      Serial.printf("[trail] %s after restart: %s\n", ok ? "closed" : "could not close", path);
    }
  }
  hw.sdEnd();
}

// ---------------------------------------------------------------- list / show / delete

int Trails::scan(DeckHW& hw, TrailInfo* out, int max) {
  if (!out || max <= 0) return 0;
  if (!hw.sdBegin()) { hw.sdEnd(); return -1; }
  int n = 0;
  File dir = SD.open(TRK_DIR);
  if (dir && dir.isDirectory()) {
    File f = dir.openNextFile();
    while (f) {
      const char* nm = baseName(f.name());
      const size_t l = strlen(nm);
      if (!f.isDirectory() && l > 4 && l < TRK_NAME_MAX && strcasecmp(nm + l - 4, ".gpx") == 0) {
        // insert, newest name first; past max, drop the oldest
        int pos = n;
        while (pos > 0 && strcmp(out[pos - 1].name, nm) < 0) pos--;
        if (pos < max) {
          int last = n < max ? n : max - 1;
          for (int j = last; j > pos; j--) out[j] = out[j - 1];
          snprintf(out[pos].name, sizeof(out[pos].name), "%s", nm);
          out[pos].size = f.size();
          out[pos].st = TrailStats();
          if (n < max) n++;
        }
      }
      f.close();
      f = dir.openNextFile();
    }
  }
  if (dir) dir.close();

  char path[48];
  for (int i = 0; i < n; i++) {
    trailPath(path, sizeof(path), out[i].name);
    File f = SD.open(path, "r");
    if (!f) continue;
    bool closed = false;
    bool good = readSummary(f, out[i].st, closed);
    f.close();
    const bool live = _rec && strcmp(out[i].name, _name) == 0;
    if (live) { out[i].st = _st; continue; }
    if (!good && !closed) {               // cut off (power loss): close it now
      TrailStats st;
      if (repair(hw, path, &st)) out[i].st = st;
    }
  }
  hw.sdEnd();
  return n;
}

bool Trails::showFile(DeckHW& hw, const char* name) {
  if (_rec && strcmp(name, _name) == 0) return true;   // already drawn live
  _view.clear();
  _view_name[0] = 0;
  char path[48];
  trailPath(path, sizeof(path), name);
  if (!hw.sdBegin()) { hw.sdEnd(); return false; }
  File f = SD.open(path, "r");
  bool ok = false;
  if (f) {
    TrailStats st;
    StatCtx ctx;
    ctx.st = &st;
    ctx.trk = &_view;
    uint32_t good_end;
    ok = scanGpx(f, statPoint, &ctx, good_end) && ctx.have;
    if (ok) {
      finishStats(ctx);
      TrailStats sum;
      bool closed;
      if (readSummary(f, sum, closed)) st = sum;   // ours: recorded duration, same climb rule
      _view_st = st;
      _vmin_lat = ctx.min_lat; _vmax_lat = ctx.max_lat;
      _vmin_lon = ctx.min_lon; _vmax_lon = ctx.max_lon;
      snprintf(_view_name, sizeof(_view_name), "%s", name);
    }
    f.close();
  }
  hw.sdEnd();
  if (!ok) _view.release();
  return ok;
}

void Trails::hide() {
  _view.release();
  _view_name[0] = 0;
}

bool Trails::shownCentre(double& lat, double& lon) const {
  if (_view.empty()) return false;
  lat = ((double)_vmin_lat + _vmax_lat) / 2e6;
  lon = ((double)_vmin_lon + _vmax_lon) / 2e6;
  return true;
}

bool Trails::remove(DeckHW& hw, const char* name) {
  if (_rec && strcmp(name, _name) == 0) return false;
  if (strcmp(name, _view_name) == 0) hide();
  char path[48];
  trailPath(path, sizeof(path), name);
  bool ok = false;
  if (hw.sdBegin()) ok = SD.remove(path);
  hw.sdEnd();
  return ok;
}

// ---------------------------------------------------------------- drawing

void Trails::fmtDur(char* out, size_t n, uint32_t s) {
  const uint32_t m = s / 60;
  if (m < 60) snprintf(out, n, "%lum", (unsigned long)m);
  else snprintf(out, n, "%luh %02lum", (unsigned long)(m / 60), (unsigned long)(m % 60));
}

void Trails::fmtName(char* out, size_t n, const char* file) {
  int y, mo, d, h, mi;
  char rest[8] = "";
  if (sscanf(file, "%4d%2d%2d-%2d%2d%7[^.]", &y, &mo, &d, &h, &mi, rest) >= 5 && y >= 2000)
    snprintf(out, n, "%04d-%02d-%02d %02d:%02d%s%s", y, mo, d, h, mi, rest[0] ? " #" : "",
             rest[0] == '-' ? rest + 1 : rest);
  else {
    snprintf(out, n, "%s", file);
    char* dot = strrchr(out, '.');
    if (dot && strcasecmp(dot, ".gpx") == 0) *dot = 0;
  }
}

// Clip a segment to the rectangle [x0,x1] x [y0,y1] (Liang-Barsky).
static bool clipSeg(double& ax, double& ay, double& bx, double& by,
                    double x0, double y0, double x1, double y1) {
  double t0 = 0, t1 = 1;
  const double dx = bx - ax, dy = by - ay;
  const double p[4] = { -dx, dx, -dy, dy };
  const double q[4] = { ax - x0, x1 - ax, ay - y0, y1 - ay };
  for (int i = 0; i < 4; i++) {
    if (p[i] == 0) { if (q[i] < 0) return false; continue; }
    const double r = q[i] / p[i];
    if (p[i] < 0) { if (r > t1) return false; if (r > t0) t0 = r; }
    else          { if (r < t0) return false; if (r < t1) t1 = r; }
  }
  const double nax = ax + t0 * dx, nay = ay + t0 * dy;
  bx = ax + t1 * dx; by = ay + t1 * dy;
  ax = nax; ay = nay;
  return true;
}

static void drawTrack(GFXcanvas16& c, const TrailTrack& t, double clat, double clon, float scale,
                      uint16_t col, uint16_t casing) {
  const int n = t.drawCount();
  if (n <= 0) return;
  const double ys = scale / cos(clat * 0.017453292519943295);
  double px = 0, py = 0;
  int sx = INT32_MIN, sy = 0;            // start marker
  for (int i = 0; i < n; i++) {
    int32_t la, lo;
    t.at(i, la, lo);
    const double x = (lo / 1e6 - clon) * scale + SCREEN_W / 2;
    const double y = SCREEN_H / 2 - (la / 1e6 - clat) * ys;
    if (i == 0 && x > -10 && x < SCREEN_W + 10 && y > -10 && y < SCREEN_H + 10) {
      sx = (int)lround(x);
      sy = (int)lround(y);
    }
    if (i > 0) {
      double ax = px, ay = py, bx = x, by = y;
      if (clipSeg(ax, ay, bx, by, -4, -4, SCREEN_W + 4, SCREEN_H + 4)) {
        const int x0 = (int)lround(ax), y0 = (int)lround(ay);
        const int x1 = (int)lround(bx), y1 = (int)lround(by);
        if (casing != col) {
          c.drawLine(x0 - 1, y0, x1 - 1, y1, casing);
          c.drawLine(x0 + 2, y0, x1 + 2, y1, casing);
          c.drawLine(x0, y0 - 1, x1, y1 - 1, casing);
          c.drawLine(x0, y0 + 2, x1, y1 + 2, casing);
        }
        c.drawLine(x0, y0, x1, y1, col);
        c.drawLine(x0 + 1, y0, x1 + 1, y1, col);
        c.drawLine(x0, y0 + 1, x1, y1 + 1, col);
      }
    }
    px = x;
    py = y;
  }
  if (sx != INT32_MIN) {
    c.fillCircle(sx, sy, 5, casing != col ? casing : C_BG);
    c.fillCircle(sx, sy, 4, TRK_START_COL);
  }
}

void Trails::drawOnMap(GFXcanvas16& c, double clat, double clon, float scale, uint16_t casing) const {
  drawTrack(c, _view, clat, clon, scale, TRK_VIEW_COL, casing);
  if (_rec) drawTrack(c, _track, clat, clon, scale, TRK_REC_COL, casing);
}

void Trails::drawBanner(UITask& ui) const {
  if (!_rec && _view.empty()) return;
  GFXcanvas16& c = ui.cv();
  char l1[40], l2[40], d[16], t[16], cl[16];
  uint16_t c2 = C_FG_DIM;
  const TrailStats& st = _rec ? _st : _view_st;
  wpFmtDist(d, sizeof(d), st.dist_m);
  fmtDur(t, sizeof(t), st.dur_s);
  snprintf(cl, sizeof(cl), "+%d m", (int)(st.climb_m + 0.5f));
  int x1 = 0;                            // text start of line 1
  if (_rec) {
    snprintf(l1, sizeof(l1), "%s  %s", d, t);
    if (!_have_last) {
      snprintf(l2, sizeof(l2), "Waiting for GPS");
      c2 = C_YELLOW;
    } else {
      snprintf(l2, sizeof(l2), "%s climb  %s", cl, _fix ? "GPS fix" : "No GPS fix");
      c2 = _fix ? C_FG_DIM : C_YELLOW;
    }
    x1 = 34;                             // after the dot and "REC"
  } else {
    fmtName(l1, sizeof(l1), _view_name);
    snprintf(l2, sizeof(l2), "%s  %s  %s", d, t, cl);
  }
  int w = x1 + (int)strlen(l1) * 6;
  int w2 = (int)strlen(l2) * 6;
  if (w2 > w) w = w2;
  w += 14;
  if (w > 216) w = 216;
  const int bx = 6, by = STATUS_H + 4, bh = 28;
  c.fillRoundRect(bx, by, w, bh, 4, C_BG_RAISED);
  c.drawRoundRect(bx, by, w, bh, 4, _rec ? TRK_REC_COL : TRK_VIEW_COL);
  c.setTextSize(1);
  int tx = bx + 7;
  if (_rec) {
    c.fillCircle(tx + 3, by + 8, 3, C_RED);
    c.setTextColor(C_RED);
    c.setCursor(tx + 10, by + 5);
    c.print("REC");
  }
  c.setTextColor(_rec ? C_FG : TRK_VIEW_COL);
  c.setCursor(tx + x1, by + 5);
  c.print(l1);
  c.setTextColor(c2);
  c.setCursor(tx, by + 16);
  c.print(l2);
}
