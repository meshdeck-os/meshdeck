/*
 * GPS serial speed auto-detect - see GpsBaud.h.
 *
 * Listens on Serial1 for one complete NMEA sentence with a correct checksum,
 * first at the build's GPS_BAUD_RATE, then at the other common speed
 * (9600 <-> 38400). Bytes read at the wrong speed are garbage, so only a
 * checksum match counts. Modules send a burst of sentences every second, so
 * 1.5 s per speed always covers one burst. When the first speed is right
 * this returns as soon as one sentence has arrived.
 */
#include "GpsBaud.h"
#include <Arduino.h>

#ifndef ENV_INCLUDE_GPS
#define ENV_INCLUDE_GPS 0
#endif

static uint32_t s_baud = 0;
static bool     s_switched = false;

uint32_t gpsBaudDetected() { return s_baud; }
bool     gpsBaudSwitched() { return s_switched; }

#if ENV_INCLUDE_GPS == 1

#ifndef GPS_BAUD_RATE
#define GPS_BAUD_RATE 9600   // MeshCore's default when a board sets none
#endif

#define LISTEN_MS 1500

static int hexVal(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

// True once a "$...*HH" sentence with a matching XOR checksum arrives.
static bool seeValidNmea(uint32_t ms) {
  char body[90];
  int n = -1;                       // -1: waiting for '$'
  const uint32_t t0 = millis();
  while (millis() - t0 < ms) {
    while (Serial1.available()) {
      const int c = Serial1.read();
      if (c == '$') { n = 0; continue; }
      if (n < 0) continue;
      if (c == '\r' || c == '\n') {
        if (n >= 4 && body[n - 3] == '*') {
          uint8_t x = 0;
          for (int i = 0; i < n - 3; i++) x ^= (uint8_t)body[i];
          const int hi = hexVal(body[n - 2]), lo = hexVal(body[n - 1]);
          if (hi >= 0 && lo >= 0 && x == (uint8_t)((hi << 4) | lo)) return true;
        }
        n = -1;
        continue;
      }
      if (c < 0x20 || c > 0x7E || n >= (int)sizeof(body)) { n = -1; continue; }
      body[n++] = (char)c;
    }
    delay(10);
  }
  return false;
}

uint32_t gpsBaudAutodetect() {
  const uint32_t first = GPS_BAUD_RATE;
  const uint32_t other = (first == 9600) ? 38400 : 9600;

  if (seeValidNmea(LISTEN_MS)) {
    s_baud = first;
  } else {
    Serial1.updateBaudRate(other);
    while (Serial1.available()) Serial1.read();
    if (seeValidNmea(LISTEN_MS)) {
      s_baud = other;
      s_switched = true;
    } else {
      Serial1.updateBaudRate(first);   // nothing either way: leave it as built
      s_baud = 0;
    }
  }
  Serial.printf("GPS baud: %lu%s\n", (unsigned long)(s_baud ? s_baud : first),
                s_baud ? (s_switched ? " (auto-detected)" : "") : " (no NMEA seen, kept)");
  return s_baud;
}

#else

uint32_t gpsBaudAutodetect() { return 0; }

#endif
