#pragma once
/*
 * Trails (roadmap item 14): record a GPS track to the SD card as GPX, draw it
 * on both maps, and list / show / delete past trails.
 *
 * Recording
 *   A point is kept once at least TRK_MIN_MS has passed AND we have moved at
 *   least TRK_MIN_M from the last kept point, so standing still adds nothing.
 *   Points collect in a small RAM queue and are written every few points with
 *   one short SD session (the card is shared with the display and the maps,
 *   so no file is held open between writes).
 *
 * File: /meshdeck/trails/<YYYYMMDD-HHMM>.gpx (local time)
 *   Every write puts the new points where the closing tags were and then writes
 *   the closing tags again, followed by a fixed-width summary comment:
 *
 *     </trkseg></trk></gpx>
 *     <!-- meshdeck trail d=0000004213 t=0000004320 c=000310 n=0000812 s=1764531780 -->
 *
 *   (distance m, duration s, climb m, points, start UTC). So the file is a
 *   complete GPX after every write, and the list reads the summary from the
 *   last bytes instead of parsing the whole track. If power fails in the
 *   middle of a write, the file is repaired at the next boot (the recording
 *   path is kept in SPIFFS TRK_CFG while recording) or when the Trails list
 *   finds it: everything after the last whole <trkpt> is blanked out and the
 *   closing tags are written again.
 *
 * Memory
 *   Only a decimated copy is kept for drawing: up to TRK_MAX points; when it
 *   fills, every other point is dropped and from then on only every 2nd (4th,
 *   ...) new point is kept. The buffers live in PSRAM and are freed when no
 *   trail is recording or shown.
 */
#include <Arduino.h>

#define TRK_DIR      "/meshdeck/trails"
#define TRK_CFG      "/trail.cfg"        // SPIFFS: path of the trail being recorded
#define TRK_MAX      2000                // points kept in RAM per drawn trail
#define TRK_MIN_MS   5000                // at most one point every 5 s ...
#define TRK_MIN_M    10.0                // ... and only after moving 10 m
#define TRK_QUEUE    24                  // points waiting to be written
#define TRK_FLUSH_N  5                   // write once this many are waiting
#define TRK_FLUSH_MS 60000UL             // or the oldest has waited this long
#define TRK_RETRY_MS 30000UL             // after a failed write, wait this long
#define TRK_NAME_MAX 24                  // "20261130-1943-2.gpx" + NUL fits

class UITask;
class DeckHW;
class GFXcanvas16;

// A decimated polyline for drawing. lat/lon are degrees * 1e6.
class TrailTrack {
public:
  ~TrailTrack() { release(); }
  int  count() const { return _n; }
  bool empty() const { return _n == 0 && !_has_last; }
  void clear();                         // forget the points, keep the buffer
  void release();                       // forget the points and free the buffer
  bool add(int32_t lat, int32_t lon);   // false only when out of memory
  // point i of the drawn line: the decimated points, then the newest point if
  // decimation skipped it (so the line always reaches the current position)
  int  drawCount() const { return _n + (_has_last ? 1 : 0); }
  void at(int i, int32_t& lat, int32_t& lon) const;
  void swap(TrailTrack& o);
private:
  int32_t* _p = nullptr;                // lat, lon pairs
  int _n = 0;
  int _stride = 1, _skip = 0;
  bool _has_last = false;
  int32_t _last_lat = 0, _last_lon = 0;
};

struct TrailStats {
  float    dist_m = 0;
  float    climb_m = 0;
  uint32_t dur_s = 0;
  uint32_t points = 0;
  uint32_t start_utc = 0;               // 0 = unknown
  bool     known = false;               // false: a GPX from elsewhere, not summarised
};

struct TrailInfo {
  char       name[TRK_NAME_MAX];        // file name in TRK_DIR, with .gpx
  uint32_t   size;
  TrailStats st;
};

class Trails {
public:
  // ---- recording ----
  bool recording() const { return _rec; }
  bool hasPoint() const  { return _have_last; }   // false: waiting for the first GPS fix
  const char* start(UITask& ui);        // nullptr = started, else a reason to show
  void stop(UITask& ui);
  // 1 Hz from UITask::loop, whatever screen is showing. True when the map
  // banner would change (new point, the minute ticked, fix gained or lost).
  bool tick(UITask& ui);
  const TrailStats& recStats() const { return _st; }
  const char* recName() const { return _name; }

  // ---- boot: close a trail left open by a power loss or reset ----
  void begin(DeckHW& hw);

  // ---- list / show / delete ----
  // Newest first (names sort by date). Returns how many entries were filled,
  // or -1 when there is no SD card.
  int  scan(DeckHW& hw, TrailInfo* out, int max);
  bool showFile(DeckHW& hw, const char* name);    // load into the "shown" track
  void hide();
  bool shown() const { return !_view.empty(); }
  const char* shownName() const { return _view_name; }
  const TrailStats& shownStats() const { return _view_st; }
  bool remove(DeckHW& hw, const char* name);
  // centre of the shown trail's bounding box
  bool shownCentre(double& lat, double& lon) const;

  // ---- drawing (both maps use x = (lon - clon) * scale, y scaled by 1/cos) ----
  void drawOnMap(GFXcanvas16& c, double clat, double clon, float scale, uint16_t casing) const;
  void drawBanner(UITask& ui) const;     // top-left card; nothing when idle

  // "4.2 km", "1h 12m", "2026-11-30 19:43" from a file name
  static void fmtDur(char* out, size_t n, uint32_t s);
  static void fmtName(char* out, size_t n, const char* file);

private:
  struct QPt { int32_t lat, lon, ele_dm; uint32_t utc; };
  bool flush(DeckHW& hw);
  static void tailText(char* out, size_t n, const TrailStats& st);
  void saveCfg(const char* path);
  static bool repair(DeckHW& hw, const char* path, TrailStats* st);

  bool     _rec = false;
  char     _name[TRK_NAME_MAX] = "";
  char     _path[48] = "";
  uint32_t _data_end = 0;               // file offset where the closing tags start
  TrailStats _st;
  uint32_t _start_ms = 0;               // millis() of the first point
  bool     _have_last = false;
  int32_t  _last_lat = 0, _last_lon = 0;
  uint32_t _last_ms = 0;
  float    _ele_ref = 0;                // climb hysteresis reference
  bool     _ele_ok = false;
  bool     _fix = false;
  uint32_t _shown_min = 0;
  QPt      _q[TRK_QUEUE];
  int      _qn = 0;
  uint32_t _q_first_ms = 0;
  uint32_t _dropped = 0;
  bool     _write_warned = false;
  uint32_t _retry_ms = 0;               // millis() before which no write is tried (0 = any time)

  TrailTrack _track;                    // the trail being recorded
  TrailTrack _view;                     // a past trail shown on the maps
  char       _view_name[TRK_NAME_MAX] = "";
  TrailStats _view_st;
  int32_t    _vmin_lat = 0, _vmax_lat = 0, _vmin_lon = 0, _vmax_lon = 0;
};
