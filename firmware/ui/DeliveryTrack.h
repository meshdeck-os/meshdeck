#pragma once
/*
 * Delivery tracking for messages we send (RAM only, the last DT_SLOTS sends).
 *
 * DeckMsg is saved to flash as raw bytes and must not change, so the extra
 * live detail behind the chat's "Delivered / Waiting 12s / Not delivered /
 * heard x3" lines is kept here instead: when each attempt went out, how long
 * to wait for its ACK, how long the ACK took, and which repeaters we heard
 * repeating the message. After a reboot older messages simply have none.
 */
#include <Arduino.h>
#include "MessageStore.h"

#define DT_SLOTS      12          // sends remembered
#define DT_ATTEMPTS   4           // first send + up to 3 retries
#define DT_ECHO_IDS   12          // distinct repeaters remembered per message
#define DT_HASH_LEN   8           // MAX_HASH_SIZE in MeshCore
#define DT_LIVE_MS    35000UL     // a channel send stays "live" (1 s redraws) this long

struct DTEntry {
  bool        used;
  DeckThread* t;
  DeckMsg*    m;                  // slot in t's ring
  uint32_t    ts;                 // m->ts when tracked: a reused ring slot won't match
  uint32_t    pkt_ts;             // timestamp inside the packet (automatic retries reuse it)
  uint32_t    first_ms;           // millis() of the first attempt
  uint32_t    sent_ms;            // millis() of the latest attempt
  uint32_t    timeout_ms;         // ACK wait for the latest attempt; 0 = channel (no ACK)
  uint32_t    trip_ms;            // ACK round trip once delivered; 0 = unknown
  uint32_t    acks[DT_ATTEMPTS];  // expected ACK of each attempt
  uint8_t     hashes[DT_ATTEMPTS][DT_HASH_LEN];   // packet hash of each flood attempt
  uint8_t     nacks, nhashes;
  uint8_t     attempt;            // 0 = first send, n = nth automatic retry
  uint8_t     retries;            // automatic retries allowed for this message
  uint8_t     route;              // path_len of the direct route used, 0xFF = flood
  uint8_t     nechoes;            // distinct repeaters heard repeating it
  uint32_t    echo_ids[DT_ECHO_IDS];   // [31..24] hash size, [23..0] up to 3 hash bytes
};

class DeliveryTrack {
public:
  void bind(MessageStore* s) { _store = s; }
  // Start tracking m (reuses its entry if it already has one).
  DTEntry* track(DeckThread* t, DeckMsg* m);
  DTEntry* find(const DeckMsg* m);             // valid entry for this message, or nullptr
  DTEntry* findAck(uint32_t ack);              // entry that expects this ACK (any attempt)
  DTEntry* at(int i);                          // validated slot i (0..DT_SLOTS-1), or nullptr
  void addAck(DTEntry* e, uint32_t ack);
  void addHash(DTEntry* e, const uint8_t* hash);
  // A flood copy of one of our packets was heard: true if a new repeater counted.
  bool noteEcho(const uint8_t* hash, uint8_t path_len, const uint8_t* path);
  // Something in thread t is still changing by the second (waiting DM, fresh send).
  bool live(const DeckThread* t);
  // A chat tab is about to be removed from the store's packed array: drop its
  // entries (their messages are freed) and move later tabs' pointers down one.
  void threadRemoved(const DeckThread* gone, int num_threads_before);

private:
  bool valid(DTEntry& e);
  MessageStore* _store = nullptr;
  DTEntry _e[DT_SLOTS] = {};
};
