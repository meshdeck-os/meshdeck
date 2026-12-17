#pragma once
/*
 * Mute / block lists (roadmap #6).
 *
 *  - Muted channels: messages are still stored and counted as unread, but
 *    they never beep, pop up a toast or wake the screen, and they do not add
 *    to the red unread badge. A channel is identified by a 32-bit hash of its
 *    secret, so the mute follows the channel even if its slot number changes,
 *    and a different channel later added in the same slot is not muted.
 *  - Blocked nodes: DMs are matched by public key, room posts by the author's
 *    4-byte key prefix, and channel lines (which only carry "Name: text") by
 *    the sender name, exactly as MeshDeck stores it in a chat line.
 *
 * Persisted in its own small SPIFFS file (/mute.cfg), loaded at boot.
 */
#include <Arduino.h>
#include "MessageStore.h"

#define MUTE_CH_MAX 16
#define BLOCK_MAX   32

class MuteList {
public:
  void load();

  bool channelMuted(uint32_t key) const;
  bool setChannelMuted(uint32_t key, bool on);          // false = list full

  // prefix: first n bytes of a public key (n = 4 for room posts, 6 otherwise)
  bool isBlocked(const uint8_t* prefix, int n) const;
  // sender: a stored chat-line sender name (UTF-8, max 15 bytes; compared in ASCII)
  bool senderBlocked(const char* sender) const;
  bool setBlocked(const uint8_t* pub6, const char* name, bool on);  // false = list full
  int  blockedCount() const { return _nb; }

  // The name a chat line would show for a node called `name`: the first 15
  // bytes, ASCII-cleaned. Empty if nothing readable is left.
  static void senderKey(char* out, size_t sz, const char* name);

private:
  void save();
  struct Blocked {
    uint8_t prefix[6];
    char    key[MD_SENDER_LEN];   // senderKey() of the node name at block time
  };
  uint32_t _ch[MUTE_CH_MAX];
  int      _nch = 0;
  Blocked  _b[BLOCK_MAX];
  int      _nb = 0;
};
