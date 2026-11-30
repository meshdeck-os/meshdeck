#pragma once
/*
 * Named time zones with daylight saving (roadmap item 10).
 *
 * A small built-in table of common zones and their daylight-saving rules,
 * worked out here rather than through the C library's TZ variable: setting TZ
 * is global, and other code (MeshCore's RTC drivers) uses mktime() expecting
 * UTC. Each rule is the same as the POSIX TZ string shown next to it in
 * TimeZones.cpp ("Mm.w.d/time": month, week 1-5 (5 = last), weekday 0 = Sunday,
 * local time of the change).
 *
 * DeckSettings::tz_zone stores the zone as index + 1 (0 = the old fixed
 * "UTC+N" offset, which is how existing settings load). Only add zones at the
 * end of the table, so saved indexes keep pointing at the same zone.
 */
#include <Arduino.h>

namespace Tz {
  int count();
  const char* name(int zone);
  bool hasDst(int zone);
  // Offset from UTC in seconds at the given UTC time. zone < 0 = fixed offset
  // of custom_hours.
  int32_t offsetSec(int zone, int8_t custom_hours, uint32_t utc);
  // Abbreviation in effect at that time ("CST", "CDT", ...).
  const char* abbr(int zone, uint32_t utc);
  // UTC time of the next daylight-saving change after utc, or 0 if none.
  uint32_t nextChange(int zone, uint32_t utc);
}
