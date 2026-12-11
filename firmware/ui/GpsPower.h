#pragma once
/*
 * GPS power saving (roadmap #30).
 *
 * When Settings -> GPS module is "every N min", NodePrefs.gps_interval holds
 * N*60 (>= GPS_CYCLE_MIN_SECS). The GPS is then woken once per interval, kept
 * on until it has a fix and has set the clock (or for at most 3 minutes), and
 * then told to sleep until the next interval. "on" (interval < 5 min) and "off"
 * behave exactly as before. While a trail is recording or the coverage log is
 * on, the cycle pauses and the module stays awake (both need a live fix).
 */
#include <Arduino.h>

class UITask;
struct NodePrefs;

enum GpsCycleState : uint8_t {
  GPSC_OFF = 0,     // not in interval mode (GPS off, or always on)
  GPSC_SEARCH,      // awake, waiting for a fix
  GPSC_SLEEP,       // module told to sleep until the next interval
};

bool    gpsCycleMode(const NodePrefs* p);   // prefs say "every N min"
void    gpsPowerTick(UITask& ui);           // call about once per second
uint8_t gpsCycleState();
// Call in setup() before sensors.begin(): restarts a u-blox left stopped by a reset.
void gpsWakeAtBoot();
// Short Home-screen status ("GPS sleeping, next 12m"). false = not in interval mode.
bool    gpsCycleStatus(char* out, size_t n, uint16_t& color);
