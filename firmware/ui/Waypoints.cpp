#include "Waypoints.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* const TYPE_NAMES[WP_NTYPES] = { "Pin", "Camp", "Trailhead", "Repeater" };
static const char* const TYPE_KEYS[WP_NTYPES]  = { "pin", "camp", "trailhead", "repeater" };

const char* Waypoints::typeName(uint8_t t) { return TYPE_NAMES[t < WP_NTYPES ? t : (uint8_t)WP_PIN]; }
const char* Waypoints::typeKey(uint8_t t)  { return TYPE_KEYS[t < WP_NTYPES ? t : (uint8_t)WP_PIN]; }

uint8_t Waypoints::typeFromKey(const char* s, size_t n) {
  while (n && *s == ' ') { s++; n--; }
  while (n && s[n - 1] == ' ') n--;
  for (uint8_t t = 0; t < WP_NTYPES; t++) {
    const char* k = TYPE_KEYS[t];
    if (strlen(k) != n) continue;
    size_t i = 0;
    while (i < n && (s[i] | 0x20) == k[i]) i++;      // ASCII case-insensitive
    if (i == n) return t;
  }
  return WP_PIN;
}

void Waypoints::cleanName(char* out, size_t n, const char* in) {
  size_t o = 0;
  size_t lim = n - 1 < WP_NAME_MAX ? n - 1 : WP_NAME_MAX;
  bool space = true;                                  // drops leading spaces
  for (; in && *in && o < lim; in++) {
    unsigned char ch = (unsigned char)*in;
    if (ch == '\t') ch = ' ';
    if (ch < 0x20 || ch > 0x7E) continue;             // not drawable / UTF-8 bytes
    if (ch == ' ') { if (space) continue; space = true; }
    else space = false;
    out[o++] = (char)ch;
  }
  while (o && out[o - 1] == ' ') o--;
  out[o] = 0;
}

void Waypoints::defaultName(char* out, size_t n, uint8_t type) const {
  const char* base = typeName(type);
  for (int num = 1; num <= WP_MAX + 1; num++) {   // 51 candidates, at most 50 taken
    snprintf(out, n, "%s %d", base, num);
    bool used = false;
    for (int i = 0; i < _n && !used; i++) used = strcmp(_wp[i].name, out) == 0;
    if (!used) return;
  }
}

int Waypoints::add(double lat, double lon, uint8_t type, const char* name, uint32_t created) {
  if (_n >= WP_MAX) return -1;
  if (type >= WP_NTYPES) type = WP_PIN;
  Waypoint& w = _wp[_n];
  w.lat = (int32_t)lround(lat * 1000000.0);
  w.lon = (int32_t)lround(lon * 1000000.0);
  w.created = created;
  w.type = type;
  cleanName(w.name, sizeof(w.name), name);
  if (!w.name[0]) defaultName(w.name, sizeof(w.name), type);   // _n not bumped yet: own slot ignored
  return _n++;
}

bool Waypoints::update(int i, const char* name, uint8_t type) {
  if (i < 0 || i >= _n) return false;
  Waypoint& w = _wp[i];
  w.type = type < WP_NTYPES ? type : (uint8_t)WP_PIN;
  char tmp[WP_NAME_MAX + 1];
  cleanName(tmp, sizeof(tmp), name);
  if (!tmp[0]) {
    w.name[0] = 0;                                    // don't count our own old name as used
    defaultName(tmp, sizeof(tmp), w.type);
  }
  memcpy(w.name, tmp, sizeof(w.name));
  return true;
}

bool Waypoints::remove(int i) {
  if (i < 0 || i >= _n) return false;
  memmove(&_wp[i], &_wp[i + 1], (size_t)(_n - i - 1) * sizeof(Waypoint));
  _n--;
  return true;
}

// ---------------------------------------------------------------- CSV

// Parses a number that must fill the whole field (surrounding spaces allowed).
static bool numField(const char* s, const char* e, double& out) {
  while (s < e && *s == ' ') s++;
  while (e > s && e[-1] == ' ') e--;
  if (s == e || e - s > 24) return false;
  char buf[25];
  memcpy(buf, s, (size_t)(e - s));
  buf[e - s] = 0;
  char* end = nullptr;
  out = strtod(buf, &end);
  return end && *end == 0 && isfinite(out);
}

int Waypoints::parse(const char* text, size_t len) {
  _n = 0;
  const char* p = text;
  const char* end = text + len;
  while (p < end && _n < WP_MAX) {
    const char* eol = p;
    while (eol < end && *eol != '\n' && *eol != 0) eol++;
    const char* le = eol;
    if (le > p && le[-1] == '\r') le--;

    // split off the first four fields; the rest of the line is the name
    const char* f[5];
    const char* fe[4];
    int nf = 0;
    const char* q = p;
    f[0] = p;
    while (q < le && nf < 4) {
      if (*q == ',') { fe[nf] = q; f[++nf] = q + 1; }
      q++;
    }
    const char* first = p;
    while (first < le && *first == ' ') first++;
    bool comment = first == le || *first == '#';

    double lat, lon, created;
    if (!comment && nf == 4 &&
        numField(f[0], fe[0], lat) && numField(f[1], fe[1], lon) &&
        fabs(lat) <= 90 && fabs(lon) <= 180 && !(lat == 0 && lon == 0)) {
      if (!numField(f[3], fe[3], created) || created < 0 || created > 4294967295.0) created = 0;
      char name[64];
      size_t nl = (size_t)(le - f[4]);
      if (nl > sizeof(name) - 1) nl = sizeof(name) - 1;
      memcpy(name, f[4], nl);
      name[nl] = 0;
      add(lat, lon, typeFromKey(f[2], (size_t)(fe[2] - f[2])), name, (uint32_t)created);
    }
    p = eol < end ? eol + 1 : end;
  }
  return _n;
}

size_t Waypoints::format(char* out, size_t cap) const {
  if (!cap) return 0;
  size_t o = 0;
  auto put = [&](int w) { if (w > 0) o = (o + (size_t)w < cap) ? o + (size_t)w : cap - 1; };
  put(snprintf(out, cap, "# MeshDeck pins v1: lat,lon,type,created,name\n"));
  for (int i = 0; i < _n; i++) {
    const Waypoint& w = _wp[i];
    put(snprintf(out + o, cap - o, "%.6f,%.6f,%s,%lu,%s\n",
                 w.lat / 1000000.0, w.lon / 1000000.0, typeKey(w.type),
                 (unsigned long)w.created, w.name));
  }
  out[o] = 0;
  return o;
}

// ---------------------------------------------------------------- geo

static const double DEG = 0.017453292519943295;

double wpDistanceM(double lat1, double lon1, double lat2, double lon2) {
  double dlat = (lat2 - lat1) * DEG, dlon = (lon2 - lon1) * DEG;
  double a = sin(dlat / 2) * sin(dlat / 2) +
             cos(lat1 * DEG) * cos(lat2 * DEG) * sin(dlon / 2) * sin(dlon / 2);
  return 6371000.0 * 2 * atan2(sqrt(a), sqrt(1 - a));
}

double wpBearingDeg(double lat1, double lon1, double lat2, double lon2) {
  double y = sin((lon2 - lon1) * DEG) * cos(lat2 * DEG);
  double x = cos(lat1 * DEG) * sin(lat2 * DEG) -
             sin(lat1 * DEG) * cos(lat2 * DEG) * cos((lon2 - lon1) * DEG);
  double b = atan2(y, x) / DEG;
  return b < 0 ? b + 360 : b;
}

const char* wpCompass8(double deg) {
  static const char* const P[8] = { "N", "NE", "E", "SE", "S", "SW", "W", "NW" };
  int i = (int)floor((deg + 22.5) / 45.0) & 7;
  return P[i];
}

void wpFmtDist(char* out, size_t n, double m) {
  if (m < 1000)        snprintf(out, n, "%d m", (int)(m + 0.5));
  else if (m < 10000)  snprintf(out, n, "%.1f km", m / 1000.0);
  else                 snprintf(out, n, "%d km", (int)(m / 1000.0 + 0.5));
}

// ---------------------------------------------------------------- storage (device only)

#ifdef ARDUINO
#include <SPIFFS.h>
#include <SD.h>
#include "DeckHW.h"

static const size_t WP_READ_MAX = 8192;   // generous: hand-edited files may have comments

static size_t readAll(File& f, char* buf, size_t cap) {
  size_t n = 0;
  while (f.available() && n < cap) {
    int r = f.read((uint8_t*)buf + n, cap - n);
    if (r <= 0) break;
    n += (size_t)r;
  }
  return n;
}

void Waypoints::load(DeckHW& hw) {
  _n = 0;
  char* buf = (char*)malloc(WP_READ_MAX);
  if (!buf) return;
  size_t len = 0;
  bool from_sd = false;
  if (SPIFFS.exists(WP_FILE)) {
    File f = SPIFFS.open(WP_FILE, "r");
    if (f) { len = readAll(f, buf, WP_READ_MAX); f.close(); }
  } else if (hw.sdBegin()) {
    // no pin file in SPIFFS: restore the SD mirror if there is one
    File s = SD.open(WP_SD_FILE, "r");
    if (s) { len = readAll(s, buf, WP_READ_MAX); s.close(); from_sd = len > 0; }
    hw.sdEnd();
  } else {
    hw.sdEnd();
  }
  parse(buf, len);
  free(buf);
  if (from_sd) save(hw);                  // re-seed SPIFFS
}

bool Waypoints::save(DeckHW& hw) {
  char* buf = (char*)malloc(FORMAT_CAP);
  if (!buf) return false;
  size_t len = format(buf, FORMAT_CAP);
  bool ok = false;
  File f = SPIFFS.open(WP_FILE, "w");
  if (f) { ok = f.write((const uint8_t*)buf, len) == len; f.close(); }
  if (hw.sdBegin()) {
    SD.mkdir("/meshdeck");
    File s = SD.open(WP_SD_FILE, FILE_WRITE);
    if (s) { s.write((const uint8_t*)buf, len); s.close(); }
  }
  hw.sdEnd();
  free(buf);
  return ok;
}
#endif
