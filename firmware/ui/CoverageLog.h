#pragma once
/*
 * Coverage logging (roadmap item 15). Optional, off by default.
 *
 * While on and the GPS has a live fix, every received LoRa packet is written
 * as one CSV line to /meshdeck/coverage/<YYYYMMDD>.csv on the SD card (one
 * file per local day). Lines are kept in RAM and written in batches (every
 * 30 s, or sooner once 20 are waiting) so the card isn't written for every
 * packet; the write happens from the UI loop, never from the radio callback.
 *
 * File header (first line of each file):
 *   time_utc,lat,lon,alt_m,rssi_dbm,snr_db,last_hop,hops,len
 * time_utc  ISO 8601 UTC, e.g. 2026-11-30T14:05:09Z
 * lat,lon   decimal degrees (WGS84), 6 decimals
 * alt_m     GPS altitude in whole metres
 * rssi_dbm  received signal strength, dBm
 * snr_db    signal to noise ratio, dB
 * last_hop  hex prefix of the repeater we heard it from (flood packets that
 *           were relayed); empty when not known (direct-routed packets, or
 *           heard straight from the sender)
 * hops      flood packets: how many repeaters it passed; empty for direct
 * len       packet length in bytes
 *
 * The on/off choice is kept in SPIFFS (/coverage.cfg), not in DeckSettings.
 */
#include <Arduino.h>

class UITask;

namespace CovLog {
  // Call once at boot, after SPIFFS is mounted. Loads the on/off choice.
  void begin(UITask& ui);
  // Every received packet (from the raw-rx hook). Cheap: formats one line
  // into RAM when logging is on and there's a GPS fix; never touches the SD.
  void onRx(float snr, float rssi, const uint8_t* raw, int len);
  // From the UI loop: writes waiting lines when a batch is due.
  void tick();

  bool enabled();
  // Turning on checks for an SD card first (returns false if none: stays off).
  // Turning off writes any waiting lines. Saves the choice.
  bool setEnabled(bool on);

  // Lines in today's file, including ones still waiting in RAM. Lines already
  // in the file from before this boot are counted at the first write.
  int linesToday();
  // Today's file name, e.g. "20261130.csv"; "" while the clock isn't set.
  void todayFile(char* out, size_t n);
  // Last SD problem ("No SD card", "SD write failed"), or nullptr.
  const char* error();
}
