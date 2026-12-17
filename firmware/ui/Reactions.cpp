#include "Reactions.h"
#include "Emoji.h"
#include <Utils.h>
#include <SPIFFS.h>
#include <esp_heap_caps.h>
#include <string.h>

#define RX_FILE   "/meshdeck_react.bin"
#define RX_MAGIC  0x4D445231u        // "MDR1"
#define RX_SAVE_DEBOUNCE_MS 8000

static const char CROCK[] = "0123456789abcdefghjkmnpqrstvwxyz";

static void* psAlloc(size_t sz) {
  void* p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM);
  if (!p) p = malloc(sz);
  if (p) memset(p, 0, sz);
  return p;
}

static uint16_t whoKey(const char* who) {
  uint32_t h = 5381;
  while (who && *who) h = h * 33 + (uint8_t)(*who++);
  return (uint16_t)(h ^ (h >> 16));
}

void Reactions::begin() {
  if (!_r) _r = (Rec*)psAlloc(sizeof(Rec) * RX_MAX);
  if (!_names) _names = (NameRec*)psAlloc(sizeof(NameRec) * NAMES_MAX);
  load();
}

void Reactions::loop() {
  if (_dirty_at && millis() - _dirty_at > RX_SAVE_DEBOUNCE_MS) {
    _dirty_at = 0;
    save();
  }
}

// ---------------------------------------------------------------- hashes

void Reactions::hashMC1(const char* text, uint32_t ts, uint8_t out[5]) {
  uint8_t le[4] = { (uint8_t)ts, (uint8_t)(ts >> 8), (uint8_t)(ts >> 16), (uint8_t)(ts >> 24) };
  mesh::Utils::sha256(out, 5, (const uint8_t*)text, (int)strlen(text), le, 4);
}

void Reactions::hashRoom(const char* text, uint8_t out[5]) {
  const uint8_t one = 0x01;
  mesh::Utils::sha256(out, 5, &one, 1, (const uint8_t*)text, (int)strlen(text));
}

void Reactions::crockford(const uint8_t in[5], char out[9]) {
  uint64_t v = 0;
  for (int i = 0; i < 5; i++) v = (v << 8) | in[i];
  for (int i = 7; i >= 0; i--) { out[i] = CROCK[v & 31]; v >>= 5; }
  out[8] = 0;
}

static bool crockDecode(const char* s, uint8_t out[5]) {
  uint64_t v = 0;
  for (int i = 0; i < 8; i++) {
    char c = s[i];
    if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
    if (c == 'o') c = '0';
    if (c == 'i' || c == 'l') c = '1';
    const char* p = c ? strchr(CROCK, c) : nullptr;
    if (!p) return false;
    v = (v << 5) | (uint64_t)(p - CROCK);
  }
  for (int i = 4; i >= 0; i--) { out[i] = (uint8_t)v; v >>= 8; }
  return true;
}

// MeshCore Open: the Dart VM String.hashCode (one-at-a-time over UTF-16 code
// units, 30 bits) of "<ts><sender><first 5 UTF-16 units of text>", low 16 bits.
uint16_t Reactions::hashMCO(uint32_t ts, const char* sender, const char* text) {
  uint32_t h = 0;
  auto unit = [&h](uint32_t u) {
    h += u;
    h += h << 10;
    h ^= h >> 6;
  };
  auto feed = [&](const char* s, int max_units) {
    int units = 0;
    while (s && *s && units < max_units) {
      uint32_t cp;
      int n = Emo::decode(s, cp);
      if (n <= 0) break;
      s += n;
      if (cp == 0xFFFE) cp = 0xFFFD;
      if (cp >= 0x10000) {
        cp -= 0x10000;
        unit(0xD800 + (cp >> 10));
        if (++units >= max_units) break;
        unit(0xDC00 + (cp & 0x3FF));
      } else {
        unit(cp);
      }
      units++;
    }
  };
  char num[12];
  snprintf(num, sizeof(num), "%lu", (unsigned long)ts);
  feed(num, 0x7FFFFFFF);
  feed(sender, 0x7FFFFFFF);
  feed(text, 5);
  h += h << 3;
  h ^= h >> 11;
  h += h << 15;
  h &= 0x3FFFFFFF;
  if (h == 0) h = 1;
  return (uint16_t)(h & 0xFFFF);
}

// ---------------------------------------------------------------- parsing

static int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

bool Reactions::parse(const char* text, ReactParse& out) {
  memset(&out, 0, sizeof(out));
  if (!text) return false;
  const size_t len = strlen(text);

  // MeshCore Open: r:hhhh:ii
  if (len == 9 && text[0] == 'r' && text[1] == ':' && text[6] == ':') {
    int v[6];
    const int pos[6] = { 2, 3, 4, 5, 7, 8 };
    for (int i = 0; i < 6; i++) if ((v[i] = hexVal(text[pos[i]])) < 0) return false;
    const char* e = Emo::mcoReact(v[4] * 16 + v[5]);
    if (!e) return false;
    out.type = RH_MCO;
    out.hash[0] = (uint8_t)(v[0] * 16 + v[1]);
    out.hash[1] = (uint8_t)(v[2] * 16 + v[3]);
    Emo::normKey(out.emoji, sizeof(out.emoji), e);
    return true;
  }

  // MeshCore One: <head>\n<8 crockford chars>
  if (len < 10 || text[len - 9] != '\n') return false;
  if (!crockDecode(text + len - 8, out.hash)) return false;
  const size_t hl = len - 9;
  if (hl >= 96) return false;
  char head[96];
  memcpy(head, text, hl);
  head[hl] = 0;

  char* emoji = head;
  char* name = nullptr;
  if (head[0] == '@' && head[1] == '[') {                 // @[name]emoji
    char* close = strrchr(head, ']');
    if (!close) return false;
    *close = 0;
    name = head + 2;
    emoji = close + 1;
  } else if (hl > 0 && head[hl - 1] == ']') {             // emoji@[name] (before MC1 1.4.1)
    char* open = strstr(head, "@[");
    if (!open) return false;
    head[hl - 1] = 0;
    *open = 0;
    name = open + 2;
  }
  if (!Emo::isSingleEmoji(emoji)) return false;
  out.type = RH_MC1;
  Emo::normKey(out.emoji, sizeof(out.emoji), emoji);
  if (name) Emo::copy(out.name, sizeof(out.name), name);
  return true;
}

void Reactions::describe(const ReactParse& p, char* out, size_t sz) {
  // the target's name is only meaningful for channels (rooms send a key prefix)
  if (p.name[0] && p.type == RH_MC1) snprintf(out, sz, "reacted %s to %s", p.emoji, p.name);
  else snprintf(out, sz, "reacted %s", p.emoji);
}

// ---------------------------------------------------------------- matching

bool Reactions::sameThread(const Rec& r, const DeckThread* t) const {
  if (!r.used || !t || r.kind != t->kind) return false;
  return t->kind == TK_CHANNEL ? r.chan == t->channel_idx : memcmp(r.pub, t->pub_prefix, 6) == 0;
}

bool Reactions::msgHash(const DeckThread* t, const DeckMsg* m, uint8_t htype, bool room,
                        const char* self, uint8_t out[5]) const {
  if (!m || (m->flags & MF_VOICE) || !m->text[0]) return false;
  const bool out_msg = (m->flags & MF_OUT) != 0;
  switch (htype) {
    case RH_MC1:  hashMC1(m->text, m->ts, out); return true;
    case RH_ROOM: hashRoom(m->text, out); return true;
    case RH_MCO: {
      const char* sender = nullptr;                       // DMs: no name in the hash
      if (t->kind == TK_CHANNEL) sender = out_msg ? self : fullName(m);
      else if (room) sender = out_msg ? self : m->sender;
      const uint16_t h = hashMCO(m->ts, sender ? sender : "", m->text);
      out[0] = (uint8_t)(h >> 8);
      out[1] = (uint8_t)h;
      return true;
    }
  }
  return false;
}

int Reactions::findTarget(DeckThread* t, const ReactParse& p, bool room, const char* self) const {
  if (!t) return -1;
  const uint8_t htype = p.type == RH_MC1 && room ? RH_ROOM : p.type;
  const int hlen = htype == RH_MCO ? 2 : 5;
  // MeshCore Open DMs: the hash has no sender, so (like the app) a reaction
  // from the other side only matches our own messages
  const bool out_only = htype == RH_MCO && t->kind == TK_CONTACT && !room;
  // ring access without a MessageStore: oldest slot is head - count
  for (int k = t->count - 1; k >= 0; k--) {
    const int slot = (t->head - t->count + k + MD_THREAD_MSGS * 2) % MD_THREAD_MSGS;
    const DeckMsg* m = &t->msgs[slot];
    if (out_only && !(m->flags & MF_OUT)) continue;
    uint8_t h[5];
    if (msgHash(t, m, htype, room, self, h) && memcmp(h, p.hash, hlen) == 0) return k;
  }
  return -1;
}

bool Reactions::add(const DeckThread* t, uint8_t htype, const uint8_t* hash, const char* emoji,
                    const char* who, bool mine) {
  if (!_r || !t || !hash || !emoji || !emoji[0]) return false;
  const uint16_t wk = whoKey(who);
  char key[RX_EMOJI];
  Emo::normKey(key, sizeof(key), emoji);
  const int hlen = htype == RH_MCO ? 2 : 5;
  for (int i = 0; i < RX_MAX; i++) {
    const Rec& r = _r[i];
    if (sameThread(r, t) && r.htype == htype && r.who == wk && memcmp(r.hash, hash, hlen) == 0 &&
        strcmp(r.emoji, key) == 0)
      return false;                                       // relayed again / already shown
  }
  Rec& r = _r[_head];
  memset(&r, 0, sizeof(r));
  r.used = 1;
  r.kind = t->kind;
  r.chan = t->channel_idx;
  memcpy(r.pub, t->pub_prefix, 6);
  r.htype = htype;
  memcpy(r.hash, hash, hlen);
  r.mine = mine ? 1 : 0;
  r.who = wk;
  r.ts = millis() / 1000;
  Emo::copy(r.emoji, sizeof(r.emoji), key);
  _head = (_head + 1) % RX_MAX;
  _dirty_at = millis() | 1;
  return true;
}

bool Reactions::any(const DeckThread* t) const {
  if (!_r || !t) return false;
  for (int i = 0; i < RX_MAX; i++) if (sameThread(_r[i], t)) return true;
  return false;
}

int Reactions::chips(const DeckThread* t, const DeckMsg* m, bool room, const char* self,
                     ReactChip* out, int max) const {
  if (!_r || !t || !m || max <= 0) return 0;
  int n = 0;
  uint8_t have = 0;                                       // bit per hash type computed
  uint8_t h[4][5];
  for (int i = 0; i < RX_MAX; i++) {
    const Rec& r = _r[i];
    if (!sameThread(r, t) || r.htype < RH_MC1 || r.htype > RH_MCO) continue;
    if (r.htype == RH_MCO && t->kind == TK_CONTACT && !room) {
      // MeshCore Open DM: theirs point at our messages, ours at theirs
      if (((m->flags & MF_OUT) != 0) == (r.mine != 0)) continue;
    }
    if (!(have & (1 << r.htype))) {
      if (!msgHash(t, m, r.htype, room, self, h[r.htype])) return 0;
      have |= 1 << r.htype;
    }
    if (memcmp(h[r.htype], r.hash, r.htype == RH_MCO ? 2 : 5) != 0) continue;
    int k = 0;
    while (k < n && strcmp(out[k].emoji, r.emoji) != 0) k++;
    if (k == n) {
      if (n >= max) continue;
      memset(&out[n], 0, sizeof(out[n]));
      Emo::copy(out[n].emoji, sizeof(out[n].emoji), r.emoji);
      n++;
    }
    if (out[k].count < 255) out[k].count++;
    if (r.mine) out[k].mine = true;
  }
  return n;
}

void Reactions::dropThread(const DeckThread* t) {
  if (!_r) return;
  bool any_dropped = false;
  for (int i = 0; i < RX_MAX; i++)
    if (sameThread(_r[i], t)) { _r[i].used = 0; any_dropped = true; }
  if (any_dropped) save();
}

void Reactions::clearAll() {
  if (_r) memset(_r, 0, sizeof(Rec) * RX_MAX);
  _head = 0;
  SPIFFS.remove(RX_FILE);
}

// ---------------------------------------------------------------- full names

void Reactions::noteName(const DeckMsg* m, const char* full) {
  if (!_names || !m || !full) return;
  NameRec& r = _names[_nhead];
  r.m = m;
  r.ts = m->ts;
  Emo::copy(r.name, sizeof(r.name), full);
  _nhead = (_nhead + 1) % NAMES_MAX;
}

const char* Reactions::fullName(const DeckMsg* m) const {
  if (!m) return "";
  if (_names) {
    for (int i = 0; i < NAMES_MAX; i++) {
      const NameRec& r = _names[i];
      // the ring slot may have been reused: the stored name must still fit
      if (r.m == m && r.ts == m->ts && strncmp(r.name, m->sender, strlen(m->sender)) == 0)
        return r.name;
    }
  }
  return m->sender;
}

// ---------------------------------------------------------------- persistence

void Reactions::save() {
  if (!_r) return;
  File f = SPIFFS.open(RX_FILE, "w");
  if (!f) return;
  uint32_t magic = RX_MAGIC;
  uint16_t n = 0;
  for (int i = 0; i < RX_MAX; i++) if (_r[i].used) n++;
  f.write((uint8_t*)&magic, 4);
  f.write((uint8_t*)&n, 2);
  // oldest first, so the ring order survives a reboot
  for (int k = 0; k < RX_MAX; k++) {
    const Rec& r = _r[(_head + k) % RX_MAX];
    if (r.used) f.write((const uint8_t*)&r, sizeof(Rec));
  }
  f.close();
}

void Reactions::load() {
  if (!_r) return;
  memset(_r, 0, sizeof(Rec) * RX_MAX);
  _head = 0;
  File f = SPIFFS.open(RX_FILE, "r");
  if (!f) return;
  uint32_t magic = 0;
  uint16_t n = 0;
  if (f.read((uint8_t*)&magic, 4) == 4 && magic == RX_MAGIC && f.read((uint8_t*)&n, 2) == 2) {
    for (int i = 0; i < n && i < RX_MAX; i++) {
      Rec r;
      if (f.read((uint8_t*)&r, sizeof(Rec)) != (int)sizeof(Rec)) break;
      r.emoji[RX_EMOJI - 1] = 0;
      if (!r.used) continue;
      _r[_head] = r;
      _head = (_head + 1) % RX_MAX;
    }
  }
  f.close();
}
