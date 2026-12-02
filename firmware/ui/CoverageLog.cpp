#include "CoverageLog.h"
#include <esp_heap_caps.h>
#include "UITask.h"
#include <helpers/sensors/LocationProvider.h>
#include <Packet.h>
#include <SPIFFS.h>
#include <SD.h>
#include <time.h>
#include <math.h>

namespace {
const char*    CFG_FILE   = "/coverage.cfg";        // SPIFFS: "1" or "0"
const char*    DIR_TOP    = "/meshdeck";
const char*    DIR_COV    = "/meshdeck/coverage";
const char*    HEADER     = "time_utc,lat,lon,alt_m,rssi_dbm,snr_db,last_hop,hops,len\n";
const int      MAX_PEND   = 32;                     // lines held in RAM at most
const int      LINE_CAP   = 96;                     // one CSV line (~80 chars used)
const int      BATCH      = 20;                     // write once this many are waiting...
const uint32_t FLUSH_MS   = 30000UL;                // ...or the oldest has waited this long
const uint32_t CLOCK_OK   = 1700000000UL;           // RTC set (GPS/NTP/app sync)
const size_t   COUNT_CAP  = 1024UL * 1024UL;        // count lines only in files up to 1 MB

UITask*  g_ui = nullptr;
bool     g_on = false;

char   (*p_line)[LINE_CAP] = nullptr;                 // MAX_PEND lines, PSRAM, made when logging starts
uint32_t p_ymd[MAX_PEND];                           // local date of each waiting line
int      p_n = 0;
uint32_t p_first_ms = 0;                            // when the oldest waiting line arrived

uint32_t c_ymd = 0;                                 // day whose file we've counted
int      c_lines = 0;                               // data lines in that file
const char* g_err = nullptr;

uint32_t ymdOf(uint32_t epoch) {
  time_t t = (time_t)epoch;
  struct tm tm;
  gmtime_r(&t, &tm);
  return (uint32_t)(tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday;
}

uint32_t todayYmd() {
  if (!g_ui) return 0;
  uint32_t loc = g_ui->localEpoch();
  return loc >= CLOCK_OK ? ymdOf(loc) : 0;
}

void saveCfg() {
  File f = SPIFFS.open(CFG_FILE, "w");
  if (!f) return;
  f.print(g_on ? "1\n" : "0\n");
  f.close();
}

// Hex prefix of the repeater the packet came from, and the hop count, when the
// packet says so. Flood packets carry the hashes of every repeater they passed,
// oldest first, so the last one is the repeater we heard. Direct packets carry
// the hops still to go, which says nothing about who sent it to us.
void routeInfo(const uint8_t* raw, int len, char* hop, size_t hop_n, char* hops, size_t hops_n) {
  hop[0] = 0;
  hops[0] = 0;
  if (!raw || len < 2) return;
  uint8_t hdr = raw[0];
  uint8_t route = hdr & PH_ROUTE_MASK;
  uint8_t ptype = (hdr >> PH_TYPE_SHIFT) & PH_TYPE_MASK;
  if (route != ROUTE_TYPE_FLOOD && route != ROUTE_TYPE_TRANSPORT_FLOOD) return;
  if (ptype == PAYLOAD_TYPE_TRACE) return;          // its path holds SNRs, not hashes
  int i = 1;
  if (route == ROUTE_TYPE_TRANSPORT_FLOOD) i += 4;  // two 16-bit transport codes
  if (i >= len) return;
  uint8_t pl = raw[i++];
  int sz = (pl >> 6) + 1, cnt = pl & 63;
  if (sz == 4 || i + cnt * sz > len) return;        // reserved size / bad encoding
  snprintf(hops, hops_n, "%d", cnt);
  if (cnt == 0) return;                             // heard straight from the sender
  const uint8_t* last = raw + i + (cnt - 1) * sz;
  size_t o = 0;
  for (int k = 0; k < sz && o + 3 <= hop_n; k++)
    o += snprintf(hop + o, hop_n - o, "%02x", last[k]);
}

void filePath(char* out, size_t n, uint32_t ymd) {
  snprintf(out, n, "%s/%08lu.csv", DIR_COV, (unsigned long)ymd);
}

// Data lines already in a file (header not counted). Big files are estimated
// from their size so a long day's log can't stall the UI loop.
int countLines(const char* path) {
  File f = SD.open(path, FILE_READ);
  if (!f) return 0;
  size_t sz = f.size();
  int n = 0;
  if (sz > COUNT_CAP) {
    n = (int)(sz / 72) + 1;                          // typical line length
  } else {
    uint8_t buf[512];
    int r;
    while ((r = f.read(buf, sizeof(buf))) > 0)
      for (int k = 0; k < r; k++) if (buf[k] == '\n') n++;
  }
  f.close();
  return n > 0 ? n - 1 : 0;                         // minus the header line
}

// Write all waiting lines, grouped by day (a batch can straddle midnight).
void flush() {
  if (p_n == 0 || !g_ui) return;
  DeckHW& hw = g_ui->hw;
  if (!hw.sdBegin()) {
    hw.sdEnd();
    g_err = "No SD card";
    p_n = 0;                                        // drop: don't grow or retry per packet
    return;
  }
  if (!SD.exists(DIR_TOP)) SD.mkdir(DIR_TOP);
  if (!SD.exists(DIR_COV)) SD.mkdir(DIR_COV);
  bool ok = true;
  int i = 0;
  while (i < p_n) {
    uint32_t ymd = p_ymd[i];
    char path[48];
    filePath(path, sizeof(path), ymd);
    bool fresh = !SD.exists(path);
    if (ymd != c_ymd) {
      c_ymd = ymd;
      c_lines = fresh ? 0 : countLines(path);
    }
    File f = SD.open(path, FILE_APPEND);
    int j = i;
    while (j < p_n && p_ymd[j] == ymd) j++;         // this day's lines: [i, j)
    if (!f) {
      ok = false;
    } else {
      if (fresh && f.print(HEADER) == 0) ok = false;
      for (int k = i; k < j && ok; k++) {
        size_t l = strlen(p_line[k]);
        if (f.write((const uint8_t*)p_line[k], l) != l) ok = false;
        else c_lines++;
      }
      f.close();
    }
    i = j;
  }
  hw.sdEnd();
  g_err = ok ? nullptr : "SD write failed";
  p_n = 0;
}
} // namespace

namespace CovLog {

void begin(UITask& ui) {
  g_ui = &ui;
  g_on = false;
  File f = SPIFFS.open(CFG_FILE, "r");
  if (f) {
    g_on = f.read() == '1';
    f.close();
  }
}

void onRx(float snr, float rssi, const uint8_t* raw, int len) {
  if (!g_on || !g_ui) return;
  if (g_ui->gpsState() != UITask::GPS_FIX || !g_ui->sensors) return;
  LocationProvider* loc = g_ui->sensors->getLocationProvider();
  if (!loc) return;
  uint32_t utc = g_ui->epochNow();
  if (utc < CLOCK_OK) return;                       // no trustworthy time yet
  long la = loc->getLatitude(), lo = loc->getLongitude();
  if (la == 0 && lo == 0) return;
  if (p_n >= MAX_PEND) return;                      // SD writes stalled: drop, don't block

  char hop[8], hops[4];
  routeInfo(raw, len, hop, sizeof(hop), hops, sizeof(hops));
  time_t t = (time_t)utc;
  struct tm tm;
  gmtime_r(&t, &tm);
  if (!p_line) {
    p_line = (char (*)[LINE_CAP])heap_caps_calloc(MAX_PEND, LINE_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p_line) return;
  }
  snprintf(p_line[p_n], LINE_CAP,
           "%04d-%02d-%02dT%02d:%02d:%02dZ,%.6f,%.6f,%ld,%d,%.2f,%s,%s,%d\n",
           tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
           la / 1000000.0, lo / 1000000.0, (long)lround(loc->getAltitude() / 1000.0),
           (int)lroundf(rssi), snr, hop, hops, len);
  p_ymd[p_n] = ymdOf(g_ui->localEpoch());           // utc is epochNow(), so this is its local time
  if (p_n == 0) p_first_ms = millis();
  p_n++;
}

void tick() {
  if (p_n == 0) return;
  if (p_n >= BATCH || millis() - p_first_ms >= FLUSH_MS) flush();
}

bool enabled() { return g_on; }

bool setEnabled(bool on) {
  if (on == g_on) return true;
  if (on) {
    if (!g_ui) return false;
    bool sd = g_ui->hw.sdBegin();
    g_ui->hw.sdEnd();
    if (!sd) { g_err = "No SD card"; return false; }
    g_err = nullptr;
    g_on = true;
  } else {
    flush();
    g_on = false;
  }
  saveCfg();
  return true;
}

int linesToday() {
  uint32_t today = todayYmd();
  if (!today) return 0;
  int n = (c_ymd == today) ? c_lines : 0;
  for (int i = 0; i < p_n; i++) if (p_ymd[i] == today) n++;
  return n;
}

void todayFile(char* out, size_t n) {
  uint32_t today = todayYmd();
  if (today) snprintf(out, n, "%08lu.csv", (unsigned long)today);
  else if (n) out[0] = 0;
}

const char* error() { return g_err; }

} // namespace CovLog
