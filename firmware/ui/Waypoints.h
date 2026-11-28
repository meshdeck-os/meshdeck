#pragma once
/*
 * Map pins (waypoints), #25 phase 2.
 *
 * Up to WP_MAX named pins, each with a type (pin / camp / trailhead / repeater).
 * Stored as a small CSV so the file can be read and edited on a PC:
 *
 *     # MeshDeck pins v1: lat,lon,type,created,name
 *     47.677300,-116.780500,camp,1764200000,North camp
 *
 * The name is the last field, so it may contain commas. Lines starting with #
 * are comments. Unknown types load as "pin"; malformed lines are skipped.
 *
 * Saved to SPIFFS (WP_FILE) and mirrored to the SD card (WP_SD_FILE), the same
 * way DeckSettings is: if SPIFFS has no pin file (fresh flash, or wiped by a
 * Launcher reflash) the SD copy is restored on boot.
 *
 * The list/parse/format logic has no Arduino dependencies so it can be tested
 * on a PC; load()/save() are only built for the device.
 */
#include <stdint.h>
#include <stddef.h>

#define WP_MAX       50
#define WP_NAME_MAX  20                          // characters, excluding the NUL
#define WP_FILE      "/pins.csv"                 // SPIFFS
#define WP_SD_FILE   "/meshdeck/waypoints.csv"   // SD mirror

enum WpType : uint8_t { WP_PIN = 0, WP_CAMP, WP_TRAIL, WP_RPT, WP_NTYPES };

struct Waypoint {
  int32_t  lat, lon;          // degrees * 1e6
  uint32_t created;           // epoch seconds (0 = unknown)
  uint8_t  type;              // WpType
  char     name[WP_NAME_MAX + 1];
};

class DeckHW;

class Waypoints {
public:
  int  count() const { return _n; }
  bool full() const  { return _n >= WP_MAX; }
  const Waypoint* at(int i) const { return (i >= 0 && i < _n) ? &_wp[i] : nullptr; }

  // Returns the new index, or -1 when full. An empty name gets a default one.
  int  add(double lat, double lon, uint8_t type, const char* name, uint32_t created);
  bool update(int i, const char* name, uint8_t type);
  bool remove(int i);
  void clear() { _n = 0; }

  // "Camp 3": the type's name plus the lowest number not already used by it.
  void defaultName(char* out, size_t n, uint8_t type) const;

  // CSV. parse() replaces the current list and returns how many pins it kept.
  int    parse(const char* text, size_t len);
  size_t format(char* out, size_t cap) const;     // bytes written, excluding NUL
  static constexpr size_t FORMAT_CAP = 64 + WP_MAX * 72;

  static const char* typeName(uint8_t t);         // "Pin", "Camp", "Trailhead", "Repeater"
  static const char* typeKey(uint8_t t);          // CSV spelling: "pin", "camp", ...
  static uint8_t     typeFromKey(const char* s, size_t n);

  // Keep printable ASCII only (the display font has nothing else), collapse
  // runs of spaces, trim both ends, and cut to WP_NAME_MAX characters.
  static void cleanName(char* out, size_t n, const char* in);

#ifdef ARDUINO
  void load(DeckHW& hw);      // SPIFFS, falling back to the SD mirror
  bool save(DeckHW& hw);      // SPIFFS + SD mirror; false if SPIFFS failed
#endif

private:
  Waypoint _wp[WP_MAX];
  int _n = 0;
};

// ---- geo helpers (pins list, sharing) ----
double wpDistanceM(double lat1, double lon1, double lat2, double lon2);
double wpBearingDeg(double lat1, double lon1, double lat2, double lon2);   // 0 = N, 90 = E
const char* wpCompass8(double deg);                                         // "N", "NE", ...
void wpFmtDist(char* out, size_t n, double m);                              // "850 m", "1.2 km"
