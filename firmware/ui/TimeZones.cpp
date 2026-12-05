#include "TimeZones.h"
#include <RTClib.h>

namespace {

struct Rule { uint8_t month, week, wday; int16_t at_min; };   // week 5 = last
struct Zone {
  const char* name;
  const char* std_abbr;
  const char* dst_abbr;     // nullptr = no daylight saving
  int16_t std_min;          // UTC offset in standard time, minutes (east positive)
  int16_t dst_min;          // added during daylight saving
  Rule start, end;          // start: local standard time; end: local daylight time
};

#define US_RULE  { 3, 2, 0, 120 }, { 11, 1, 0, 120 }    // M3.2.0,M11.1.0
#define EU_RULE(s, e) { 3, 5, 0, s }, { 10, 5, 0, e }   // last Sunday of March / October, 01:00 UTC
#define AU_RULE  { 10, 1, 0, 120 }, { 4, 1, 0, 180 }    // M10.1.0,M4.1.0/3
#define NO_RULE  { 0, 0, 0, 0 }, { 0, 0, 0, 0 }

// Only add new zones at the end: settings store the index.
const Zone ZONES[] = {
  { "UTC",                             "UTC",  nullptr,   0,  0, NO_RULE },            // UTC0
  { "US Eastern (New York)",           "EST",  "EDT",  -300, 60, US_RULE },            // EST5EDT,M3.2.0,M11.1.0
  { "US Central (Chicago)",            "CST",  "CDT",  -360, 60, US_RULE },            // CST6CDT,M3.2.0,M11.1.0
  { "US Mountain (Denver)",            "MST",  "MDT",  -420, 60, US_RULE },            // MST7MDT,M3.2.0,M11.1.0
  { "US Arizona (no DST)",             "MST",  nullptr, -420, 0, NO_RULE },            // MST7
  { "US Pacific (Los Angeles)",        "PST",  "PDT",  -480, 60, US_RULE },            // PST8PDT,M3.2.0,M11.1.0
  { "US Alaska (Anchorage)",           "AKST", "AKDT", -540, 60, US_RULE },            // AKST9AKDT,M3.2.0,M11.1.0
  { "US Hawaii (no DST)",              "HST",  nullptr, -600, 0, NO_RULE },            // HST10
  { "Canada Atlantic (Halifax)",       "AST",  "ADT",  -240, 60, US_RULE },            // AST4ADT,M3.2.0,M11.1.0
  { "Canada Newfoundland",             "NST",  "NDT",  -210, 60, US_RULE },            // NST3:30NDT,M3.2.0,M11.1.0
  { "Mexico City (no DST)",            "CST",  nullptr, -360, 0, NO_RULE },            // CST6
  { "Brazil (Sao Paulo)",              "-03",  nullptr, -180, 0, NO_RULE },            // <-03>3
  { "UK & Ireland (London)",           "GMT",  "BST",     0, 60, EU_RULE(60, 120) },   // GMT0BST,M3.5.0/1,M10.5.0
  { "Western Europe (Lisbon)",         "WET",  "WEST",    0, 60, EU_RULE(60, 120) },   // WET0WEST,M3.5.0/1,M10.5.0
  { "Central Europe (Berlin)",         "CET",  "CEST",   60, 60, EU_RULE(120, 180) },  // CET-1CEST,M3.5.0,M10.5.0/3
  { "Eastern Europe (Athens)",         "EET",  "EEST",  120, 60, EU_RULE(180, 240) },  // EET-2EEST,M3.5.0/3,M10.5.0/4
  { "South Africa",                    "SAST", nullptr,  120, 0, NO_RULE },            // SAST-2
  { "Moscow, Istanbul",                "+03",  nullptr,  180, 0, NO_RULE },            // <+03>-3
  { "India",                           "IST",  nullptr,  330, 0, NO_RULE },            // IST-5:30
  { "China, Singapore, Perth",         "+08",  nullptr,  480, 0, NO_RULE },            // <+08>-8
  { "Japan, Korea",                    "+09",  nullptr,  540, 0, NO_RULE },            // <+09>-9
  { "Australia Central (Adelaide)",    "ACST", "ACDT",  570, 60, AU_RULE },            // ACST-9:30ACDT,M10.1.0,M4.1.0/3
  { "Australia Queensland (Brisbane)", "AEST", nullptr,  600, 0, NO_RULE },            // AEST-10
  { "Australia East (Sydney)",         "AEST", "AEDT",  600, 60, AU_RULE },            // AEST-10AEDT,M10.1.0,M4.1.0/3
  { "New Zealand (Auckland)",          "NZST", "NZDT",  720, 60, { 9, 5, 0, 120 }, { 4, 1, 0, 180 } },  // NZST-12NZDT,M9.5.0,M4.1.0/3
};
const int N = sizeof(ZONES) / sizeof(ZONES[0]);

// days since 1970-01-01 for a civil date (proleptic Gregorian)
int32_t daysFromCivil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int32_t)doe - 719468;
}

int daysInMonth(int y, int m) {
  static const uint8_t D[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
  if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
  return D[m - 1];
}

// UTC seconds of a rule's change in year y; off_min = UTC offset in force before it
int64_t changeUtc(int y, const Rule& r, int off_min) {
  int32_t first = daysFromCivil(y, r.month, 1);
  int wd1 = (int)((first % 7 + 7 + 4) % 7);            // 1970-01-01 was a Thursday
  int day = 1 + (r.wday - wd1 + 7) % 7 + (r.week - 1) * 7;
  while (day > daysInMonth(y, r.month)) day -= 7;      // week 5 = last
  int64_t local = (int64_t)(first + day - 1) * 86400 + (int64_t)r.at_min * 60;
  return local - (int64_t)off_min * 60;
}

bool inDst(const Zone& z, uint32_t utc) {
  if (!z.dst_abbr) return false;
  int y = DateTime(utc + (int32_t)z.std_min * 60).year();
  int64_t s = changeUtc(y, z.start, z.std_min);
  int64_t e = changeUtc(y, z.end, z.std_min + z.dst_min);
  if (z.start.month < z.end.month) return utc >= s && utc < e;   // northern hemisphere
  return utc >= s || utc < e;                                     // southern: spans new year
}

} // namespace

namespace Tz {

int count() { return N; }

const char* name(int zone) { return zone >= 0 && zone < N ? ZONES[zone].name : "Custom"; }

bool hasDst(int zone) { return zone >= 0 && zone < N && ZONES[zone].dst_abbr; }

int32_t offsetSec(int zone, int8_t custom_hours, uint32_t utc) {
  if (zone < 0 || zone >= N) return (int32_t)custom_hours * 3600;
  const Zone& z = ZONES[zone];
  return ((int32_t)z.std_min + (inDst(z, utc) ? z.dst_min : 0)) * 60;
}

const char* abbr(int zone, uint32_t utc) {
  if (zone < 0 || zone >= N) return "";
  const Zone& z = ZONES[zone];
  return inDst(z, utc) ? z.dst_abbr : z.std_abbr;
}

uint32_t nextChange(int zone, uint32_t utc) {
  if (!hasDst(zone)) return 0;
  const Zone& z = ZONES[zone];
  int y = DateTime(utc + (int32_t)z.std_min * 60).year();
  int64_t best = 0;
  for (int yy = y; yy <= y + 1; yy++) {
    int64_t c[2] = { changeUtc(yy, z.start, z.std_min), changeUtc(yy, z.end, z.std_min + z.dst_min) };
    for (int i = 0; i < 2; i++)
      if (c[i] > (int64_t)utc && (best == 0 || c[i] < best)) best = c[i];
  }
  return (uint32_t)best;
}

} // namespace Tz
