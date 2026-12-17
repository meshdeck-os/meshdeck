#pragma once
/*
 * Emoji reactions in chat.
 *
 * MeshCore has no reaction packet: the phone apps send a reaction as an
 * ordinary text message in a fixed form, and every app that understands the
 * form shows it as a chip under the message it points at. MeshDeck reads the
 * two forms in use and sends the first one:
 *
 *  MeshCore One (documented in the MeshCore One repo, docs/Reactions.md):
 *    channel   "@[<target sender>]<emoji>\n<hash>"   (older: "<emoji>@[<sender>]\n<hash>")
 *    DM        "<emoji>\n<hash>"
 *    room post "@[<author key prefix>]<emoji>\n<hash>"
 *    hash = first 5 bytes of SHA-256(UTF-8 text + LE32 sender timestamp),
 *    room posts SHA-256(0x01 + text); written as 8 Crockford base32 chars.
 *  MeshCore Open (zjs81/meshcore-open, MIT, reaction_helper.dart):
 *    "r:<hhhh>:<ii>"  hhhh = 16-bit hash of "<ts><sender><first 5 chars>",
 *    ii = index into its emoji list (EmojiData.h MCO_REACT). Read only.
 *
 * Reactions are kept apart from the message ring (they never use a history
 * slot) in a small PSRAM table saved to /meshdeck_react.bin, and matched to
 * messages by hash when a bubble is drawn.
 */
#include <Arduino.h>
#include "MessageStore.h"

#define RX_MAX    96      // reactions kept (oldest dropped first)
#define RX_EMOJI  16      // emoji bytes kept per reaction (U+FE0F stripped)
#define RX_NAME   33

// how a reaction identifies its message
#define RH_MC1    1       // MeshCore One, text + timestamp
#define RH_ROOM   2       // MeshCore One, room post (no timestamp)
#define RH_MCO    3       // MeshCore Open 16-bit hash

struct ReactParse {
  uint8_t type;           // RH_MC1 (caller turns it into RH_ROOM for rooms) or RH_MCO
  uint8_t hash[5];        // RH_MC1: 40 bits; RH_MCO: hash[0] hi, hash[1] lo
  char emoji[RX_EMOJI];   // key form (no U+FE0F)
  char name[RX_NAME];     // "@[name]" of MeshCore One reactions, else ""
};

struct ReactChip {
  char emoji[RX_EMOJI];
  uint8_t count;
  bool mine;
};

class Reactions {
public:
  void begin();                         // PSRAM tables + load
  void loop();                          // debounced save

  static bool parse(const char* text, ReactParse& out);
  // Text for a reaction whose message isn't here, shown as a normal line
  static void describe(const ReactParse& p, char* out, size_t sz);

  // Newest message in t that p points at, or -1. self: our node name.
  int findTarget(DeckThread* t, const ReactParse& p, bool room, const char* self) const;
  // Remember a reaction. who: the reacting node (name or key). False if it
  // was already there (same node, same emoji, same message).
  bool add(const DeckThread* t, uint8_t htype, const uint8_t* hash, const char* emoji,
           const char* who, bool mine);
  // Chips for message m (emoji + count), at most max. Returns how many.
  int chips(const DeckThread* t, const DeckMsg* m, bool room, const char* self,
            ReactChip* out, int max) const;
  bool any(const DeckThread* t) const;
  void dropThread(const DeckThread* t);  // chat deleted
  void clearAll();

  static void hashMC1(const char* text, uint32_t ts, uint8_t out[5]);
  static void hashRoom(const char* text, uint8_t out[5]);
  static void crockford(const uint8_t in[5], char out[9]);
  static uint16_t hashMCO(uint32_t ts, const char* sender, const char* text);

  // Full sender name of a channel message (DeckMsg keeps 15 bytes). RAM only.
  void noteName(const DeckMsg* m, const char* full);
  const char* fullName(const DeckMsg* m) const;

private:
  struct Rec {
    uint8_t  used, kind, chan, htype;
    uint8_t  pub[6];
    uint8_t  hash[5];
    uint8_t  mine;
    uint16_t who;
    uint16_t pad;
    uint32_t ts;
    char     emoji[RX_EMOJI];
  };
  struct NameRec {
    const DeckMsg* m;
    uint32_t ts;
    char name[RX_NAME];
  };
  static const int NAMES_MAX = 64;

  bool sameThread(const Rec& r, const DeckThread* t) const;
  bool msgHash(const DeckThread* t, const DeckMsg* m, uint8_t htype, bool room, const char* self,
               uint8_t out[5]) const;
  void save();
  void load();

  Rec* _r = nullptr;
  int _head = 0;
  uint32_t _dirty_at = 0;
  NameRec* _names = nullptr;
  int _nhead = 0;
};
