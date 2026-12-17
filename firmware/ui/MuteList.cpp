#include "MuteList.h"
#include "UITask.h"   // sanitizeAscii
#include <SPIFFS.h>
#include <string.h>

#define MUTE_FILE  "/mute.cfg"
#define MUTE_MAGIC 0x4D444D31   // "MDM1"

void MuteList::senderKey(char* out, size_t sz, const char* name) {
  if (!out || sz == 0) return;
  out[0] = 0;
  if (!name) return;
  // Same steps as UITask::onChannelMsg: keep the first 15 raw bytes, then clean.
  char tmp[MD_SENDER_LEN];
  size_t n = strnlen(name, MD_SENDER_LEN - 1);
  memcpy(tmp, name, n);
  tmp[n] = 0;
  sanitizeAscii(tmp);
  // A name that is all '?' (emoji) or blank would match unrelated lines.
  bool readable = false;
  for (const char* p = tmp; *p; p++) {
    if (*p != '?' && *p != ' ') { readable = true; break; }
  }
  if (!readable) return;
  strncpy(out, tmp, sz - 1);
  out[sz - 1] = 0;
}

void MuteList::load() {
  _nch = 0;
  _nb = 0;
  File f = SPIFFS.open(MUTE_FILE, "r");
  if (!f) return;
  uint32_t magic = 0;
  uint8_t nch = 0, nb = 0;
  if (f.read((uint8_t*)&magic, 4) != 4 || magic != MUTE_MAGIC ||
      f.read(&nch, 1) != 1 || f.read(&nb, 1) != 1) {
    f.close();
    return;
  }
  if (nch > MUTE_CH_MAX) nch = MUTE_CH_MAX;
  if (nb > BLOCK_MAX) nb = BLOCK_MAX;
  for (int i = 0; i < nch; i++) {
    uint32_t k = 0;
    if (f.read((uint8_t*)&k, 4) != 4) break;
    if (k) _ch[_nch++] = k;
  }
  for (int i = 0; i < nb; i++) {
    Blocked b;
    if (f.read(b.prefix, 6) != 6) break;
    if (f.read((uint8_t*)b.key, sizeof(b.key)) != (int)sizeof(b.key)) break;
    b.key[sizeof(b.key) - 1] = 0;
    _b[_nb++] = b;
  }
  f.close();
}

void MuteList::save() {
  File f = SPIFFS.open(MUTE_FILE, "w");
  if (!f) return;
  uint32_t magic = MUTE_MAGIC;
  uint8_t nch = (uint8_t)_nch, nb = (uint8_t)_nb;
  f.write((uint8_t*)&magic, 4);
  f.write(&nch, 1);
  f.write(&nb, 1);
  for (int i = 0; i < _nch; i++) f.write((uint8_t*)&_ch[i], 4);
  for (int i = 0; i < _nb; i++) {
    f.write(_b[i].prefix, 6);
    f.write((uint8_t*)_b[i].key, sizeof(_b[i].key));
  }
  f.close();
}

bool MuteList::channelMuted(uint32_t key) const {
  if (!key) return false;
  for (int i = 0; i < _nch; i++)
    if (_ch[i] == key) return true;
  return false;
}

bool MuteList::setChannelMuted(uint32_t key, bool on) {
  if (!key) return false;
  for (int i = 0; i < _nch; i++) {
    if (_ch[i] != key) continue;
    if (!on) {
      _ch[i] = _ch[--_nch];
      save();
    }
    return true;
  }
  if (!on) return true;
  if (_nch >= MUTE_CH_MAX) return false;
  _ch[_nch++] = key;
  save();
  return true;
}

bool MuteList::isBlocked(const uint8_t* prefix, int n) const {
  if (!prefix || n <= 0) return false;
  if (n > 6) n = 6;
  for (int i = 0; i < _nb; i++)
    if (memcmp(_b[i].prefix, prefix, n) == 0) return true;
  return false;
}

// Stored chat senders are UTF-8 now (emoji names), keys are the ASCII form.
// Compare in ASCII; a '?' in a key matches any one character, so keys saved
// before accented letters were folded ("Jos?") and names cut in the middle of
// a character still match.
static bool keyMatches(const char* key, const char* name) {
  while (*key && *name) {
    if (*key != '?' && *key != *name) return false;
    key++;
    name++;
  }
  if (*name) return false;
  while (*key == '?') key++;
  return *key == 0;
}

bool MuteList::senderBlocked(const char* sender) const {
  if (!sender || !sender[0] || _nb == 0) return false;
  char k[sizeof(_b[0].key)];
  senderKey(k, sizeof(k), sender);
  if (!k[0]) return false;
  for (int i = 0; i < _nb; i++)
    if (_b[i].key[0] && keyMatches(_b[i].key, k)) return true;
  return false;
}

bool MuteList::setBlocked(const uint8_t* pub6, const char* name, bool on) {
  if (!pub6) return false;
  for (int i = 0; i < _nb; i++) {
    if (memcmp(_b[i].prefix, pub6, 6) != 0) continue;
    if (on) {
      senderKey(_b[i].key, sizeof(_b[i].key), name);   // refresh the name
    } else {
      _b[i] = _b[--_nb];
    }
    save();
    return true;
  }
  if (!on) return true;
  if (_nb >= BLOCK_MAX) return false;
  memcpy(_b[_nb].prefix, pub6, 6);
  senderKey(_b[_nb].key, sizeof(_b[_nb].key), name);
  _nb++;
  save();
  return true;
}
