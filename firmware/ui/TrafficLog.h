#pragma once
/*
 * MeshDeck traffic log: a RAM ring of the most recent received LoRa packets
 * (parsed by MeshCore, before routing), for the Traffic screen.
 *
 * Nothing is persisted. The ring lives in PSRAM when available and is
 * allocated on the first received packet.
 */
#include <Arduino.h>
#include <MeshCore.h>

namespace mesh { class Packet; }
class UITask;

#define TRAFFIC_MAX        100          // packets kept
#define TRAFFIC_WINDOW_MS  3600000UL    // and never older than one hour
#define TRAFFIC_FROM_LEN   18
#define TRAFFIC_TRACE_SNRS 8

// entry flags
#define TF_HAS_DEST   0x01   // dest hash is valid (DM / request / response / path / anon req)
#define TF_FROM_HASH  0x02   // 'from' is only a hash we could not resolve
#define TF_FROM_AMBIG 0x04   // several known nodes share that hash
#define TF_FROM_SELF  0x08   // our own packet heard back from a repeater
#define TF_HAS_AUX    0x10   // aux holds an ACK code / trace tag / discovery tag

struct TrafficEntry {
  uint32_t seq;        // 1.. (0 = empty slot)
  uint32_t ms;         // millis() when received
  uint32_t epoch;      // RTC time when received (0 if the clock is unset)
  uint32_t hash4;      // first 4 bytes of the MeshCore packet hash (repeat detection)
  uint32_t aux;        // ACK code / trace tag / discovery tag
  uint16_t air_ms;     // estimated airtime
  int16_t  rssi;
  int8_t   snr4;       // SNR * 4
  uint8_t  header;     // raw header: payload type + route type
  uint8_t  len;        // bytes on air
  uint8_t  path_len;   // raw MeshCore path_len (hash size in top 2 bits, count in low 6).
                       // TRACE: count of route hashes; hash size in trace_hsz.
  uint8_t  trace_hsz;  // TRACE only: bytes per route hash (1, 2, 4 or 8)
  uint8_t  trace_done; // TRACE only: hops already completed (SNRs collected)
  uint8_t  copy;       // 1 = first time heard, 2+ = the same packet heard again
  uint8_t  sub;        // advert node type / control subtype
  uint8_t  dest;       // destination hash (if TF_HAS_DEST)
  uint8_t  src;        // source hash byte (if TF_FROM_HASH / resolved from a hash)
  uint8_t  flags;      // TF_*
  int8_t   trace_snr[TRAFFIC_TRACE_SNRS];
  char     from[TRAFFIC_FROM_LEN];
  uint8_t  path[MAX_PATH_SIZE];   // path hashes (TRACE: the planned route hashes)
};

// filter groups for the Traffic screen (left/right)
enum TrafficFilter : uint8_t {
  TFILT_ALL = 0, TFILT_ADVERT, TFILT_DM, TFILT_GROUP, TFILT_ACK, TFILT_REQ,
  TFILT_PATH, TFILT_TRACE, TFILT_OTHER, TFILT_COUNT
};

class TrafficLog {
public:
  // Record one received packet. Cheap enough to run for every packet.
  void add(UITask& ui, const mesh::Packet* pkt, int len, float rssi, uint32_t air_ms);

  // Entries inside the one-hour window, newest first (0 = newest).
  int count() const;
  const TrafficEntry* at(int i) const;
  const TrafficEntry* bySeq(uint32_t seq) const;
  uint32_t total() const { return _total; }   // packets logged since boot

  // helpers shared with the screen
  static uint8_t payloadType(const TrafficEntry& e) { return (e.header >> 2) & 0x0F; }
  static uint8_t routeType(const TrafficEntry& e) { return e.header & 0x03; }
  static bool isFlood(const TrafficEntry& e) { return routeType(e) == 0 || routeType(e) == 1; }
  static bool hasTransport(const TrafficEntry& e) { return routeType(e) == 0 || routeType(e) == 3; }
  static int pathHashSize(const TrafficEntry& e);
  static int pathHashCount(const TrafficEntry& e);
  static const char* shortType(const TrafficEntry& e);   // "ADV", "MSG", ...
  static const char* longType(const TrafficEntry& e);    // "Advert", "Direct message", ...
  static uint16_t typeColor(const TrafficEntry& e);
  static bool matches(const TrafficEntry& e, uint8_t filter);
  static const char* filterName(uint8_t filter);
  // Name for a node hash/prefix: contacts first (repeaters preferred when
  // prefer_repeater), then the Last heard list. Returns the number of known
  // nodes matching; out gets the best name ("" if none), "me" for our own hash.
  static int resolveHash(UITask& ui, const uint8_t* h, int sz, bool prefer_repeater,
                         char* out, size_t out_sz);

private:
  TrafficEntry* _ring = nullptr;
  bool _alloc_failed = false;
  int _head = 0;        // next slot to write
  int _count = 0;       // filled slots
  uint32_t _seq = 0;
  uint32_t _total = 0;
};

extern TrafficLog g_traffic;
