#include "BatteryLog.h"
#include <esp_heap_caps.h>
#include "../Battery.h"

namespace {
const int      MIN_N       = 60;        // one-minute samples kept for the estimate
const uint32_t MIN_MS      = 60000UL;
const uint32_t HIST_MS     = 300000UL;  // graph: one sample every 5 minutes
const float    FLAT_PER_H  = 0.2f;      // below this the battery is barely draining

float    m_pct[MIN_N];                  // percent at the end of each minute
uint8_t  m_on[MIN_N];                   // seconds the screen was on in that minute
int      m_head = 0, m_count = 0;
float    m_drain = -1;                  // %/h, -1 = not known yet

uint8_t* h_buf = nullptr;                // BattLog::HIST_N bytes, PSRAM, made on first use
int      h_head = 0, h_count = 0;

bool     started = false, was_chg = false;
uint32_t last_sec = 0, last_min = 0, last_hist = 0, unplug_ms = 0;
int      sec_on = 0, sec_all = 0;

void resetEstimate() { m_head = 0; m_count = 0; m_drain = -1; }

// least-squares slope of percent over the kept minutes, as a drain in %/h
void recompute() {
  if (m_count < MIN_N) { m_drain = -1; return; }
  float sx = 0, sy = 0, sxx = 0, sxy = 0;
  int n = m_count;
  for (int k = 0; k < n; k++) {                 // oldest first
    float y = m_pct[(m_head - n + k + MIN_N) % MIN_N];
    sx += k; sy += y; sxx += (float)k * k; sxy += k * y;
  }
  float den = n * sxx - sx * sx;
  if (den <= 0) { m_drain = -1; return; }
  float slope = (n * sxy - sx * sy) / den;      // % per minute (negative while draining)
  m_drain = -slope * 60.0f;
  if (m_drain < 0) m_drain = 0;                 // noise on a full or idle battery
}

void pushHist(bool chg) {
  int p = Battery::percent();
  uint8_t v = (p < 0 || p > 100) ? BattLog::HIST_UNKNOWN : (uint8_t)p;
  if (chg) v |= 0x80;
  if (!h_buf) {
    h_buf = (uint8_t*)heap_caps_calloc(BattLog::HIST_N, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!h_buf) return;                     // no history rather than no battery screen
  }
  h_buf[h_head] = v;
  h_head = (h_head + 1) % BattLog::HIST_N;
  if (h_count < BattLog::HIST_N) h_count++;
}
} // namespace

namespace BattLog {

void tick(bool screen_on) {
  uint32_t now = millis();
  bool chg = Battery::charging();
  if (!started) {
    started = true;
    last_sec = last_min = last_hist = unplug_ms = now;
    was_chg = chg;
    pushHist(chg);                              // so the graph starts at boot
    return;
  }
  if (chg != was_chg) {                         // plugged in or unplugged
    was_chg = chg;
    resetEstimate();
    if (!chg) unplug_ms = now;
    sec_on = sec_all = 0;
    last_min = now;
  }
  if (now - last_sec >= 1000) {
    last_sec = now;
    sec_all++;
    if (screen_on) sec_on++;
  }
  if (now - last_min >= MIN_MS) {
    last_min = now;
    float p = Battery::percentF();
    if (!chg && p >= 0) {
      m_pct[m_head] = p;
      m_on[m_head] = (uint8_t)(sec_all ? (sec_on * 60 + sec_all / 2) / sec_all : 0);
      m_head = (m_head + 1) % MIN_N;
      if (m_count < MIN_N) m_count++;
      recompute();
    }
    sec_on = sec_all = 0;
  }
  if (now - last_hist >= HIST_MS) {
    last_hist = now;
    pushHist(chg);
  }
}

float drainPerHour() { return Battery::charging() ? -1 : m_drain; }

int hoursLeftX10() {
  if (Battery::charging() || m_drain < 0) return -1;
  int p = Battery::percent();
  if (p < 0) return -1;
  if (m_drain < FLAT_PER_H) return 999;
  int h10 = (int)(p * 10.0f / m_drain + 0.5f);
  return h10 > 999 ? 999 : h10;
}

int estimateMinutes() { return Battery::charging() ? 0 : m_count; }

int minutesOnBattery() {
  if (Battery::charging()) return -1;
  return (int)((millis() - unplug_ms) / 60000UL);
}

int screenOnPct() {
  if (m_count == 0) return -1;
  int s = 0;
  for (int k = 0; k < m_count; k++) s += m_on[(m_head - 1 - k + MIN_N) % MIN_N];
  return (s * 100 + m_count * 30) / (m_count * 60);
}

int historyCount() { return h_count; }

uint8_t historyAt(int i) {
  if (i < 0 || i >= h_count) return HIST_UNKNOWN;
  if (!h_buf) return HIST_UNKNOWN;
  return h_buf[(h_head - 1 - i + HIST_N) % HIST_N];
}

} // namespace BattLog
