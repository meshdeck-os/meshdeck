#include "MessageStore.h"
#include "Theme.h"
#include <helpers/TxtDataHelpers.h>
#include <SPIFFS.h>
#include "../AsyncSave.h"
#include <esp_heap_caps.h>

#define MSG_FILE "/meshdeck_msgs.bin"
#define MSG_FILE_MAGIC 0x4D444B31   // "MDK1"
#define SAVE_DEBOUNCE_MS 8000
#define PERSIST_PER_THREAD 16

// Unread counts, kept across a restart. A separate small file rather than a
// field in MSG_FILE: older firmware still reads MSG_FILE unchanged (no magic
// bump, so flashing back keeps the history), and marking a chat read writes
// only this file, never the big message file.
//   u32 magic "MDU1", u8 n, then n x { u8 kind, u8 channel_idx,
//   u8 pub_prefix[6], u16 unread }   (only threads with unread > 0)
// No file (first boot after an update, or nothing unread) = all read.
#define UNREAD_FILE "/chat_unread.bin"
#define UNREAD_MAGIC 0x4D445531    // "MDU1"

uint16_t nameColor(const char* name) {
  uint32_t h = 5381;
  while (*name) h = h * 33 + (uint8_t)(*name++);
  return NAME_COLORS[h & 7];
}

DeckMsg* MessageStore::allocRing() {
  size_t sz = sizeof(DeckMsg) * MD_THREAD_MSGS;
  DeckMsg* m = (DeckMsg*)heap_caps_malloc(sz, MALLOC_CAP_SPIRAM);
  if (!m) m = (DeckMsg*)malloc(sz);
  if (m) memset(m, 0, sz);
  return m;
}

void MessageStore::begin() {
  memset(_threads, 0, sizeof(_threads));
  _num = 0;
  load();
}

DeckThread* MessageStore::forChannel(uint8_t channel_idx, const char* name) {
  for (int i = 0; i < _num; i++) {
    if (_threads[i].kind == TK_CHANNEL && _threads[i].channel_idx == channel_idx) {
      if (name && name[0]) StrHelper::strncpy(_threads[i].title, name, sizeof(_threads[i].title));
      return &_threads[i];
    }
  }
  if (_num >= MD_MAX_THREADS) return nullptr;
  DeckThread* t = &_threads[_num];
  memset(t, 0, sizeof(*t));
  t->kind = TK_CHANNEL;
  t->channel_idx = channel_idx;
  StrHelper::strncpy(t->title, (name && name[0]) ? name : "channel", sizeof(t->title));
  t->msgs = allocRing();
  if (!t->msgs) return nullptr;
  _num++;
  return t;
}

DeckThread* MessageStore::forContact(const uint8_t* pub_key, const char* name) {
  for (int i = 0; i < _num; i++) {
    if (_threads[i].kind == TK_CONTACT && memcmp(_threads[i].pub_prefix, pub_key, 6) == 0) {
      if (name && name[0]) StrHelper::strncpy(_threads[i].title, name, sizeof(_threads[i].title));
      return &_threads[i];
    }
  }
  if (_num >= MD_MAX_THREADS) return nullptr;
  DeckThread* t = &_threads[_num];
  memset(t, 0, sizeof(*t));
  t->kind = TK_CONTACT;
  memcpy(t->pub_prefix, pub_key, 6);
  StrHelper::strncpy(t->title, (name && name[0]) ? name : "???", sizeof(t->title));
  t->msgs = allocRing();
  if (!t->msgs) return nullptr;
  _num++;
  return t;
}

DeckMsg* MessageStore::addMsg(DeckThread* t, const char* sender, const char* text,
                              uint32_t ts, uint8_t flags, int8_t snr4, uint8_t hops, uint32_t ack,
                              const uint8_t* voice, uint16_t voice_len) {
  if (!t || !t->msgs) return nullptr;

  DeckMsg* m = &t->msgs[t->head];

  // Free any previous voice payload in this slot
  if (m->voice_data) {
    heap_caps_free(m->voice_data);
    m->voice_data = nullptr;
    m->voice_len = 0;
  }

  memset(m, 0, sizeof(*m));

  m->ts = ts;
  m->ack = ack;
  m->snr4 = snr4;
  m->hops = hops;
  m->flags = flags;

  if (sender) StrHelper::strncpy(m->sender, sender, sizeof(m->sender));
  if (text)   StrHelper::strncpy(m->text, text, sizeof(m->text));

  if (voice && voice_len > 0 && (flags & MF_VOICE)) {
    m->voice_data = (uint8_t*)heap_caps_malloc(voice_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (m->voice_data) {
      memcpy(m->voice_data, voice, voice_len);
      m->voice_len = voice_len;
    } else {
      m->voice_len = 0;
    }
  }

  if (t->routes) memset(t->routes + (size_t)t->head * MD_ROUTE_REC, 0, MD_ROUTE_REC);  // slot reused

  t->head = (t->head + 1) % MD_THREAD_MSGS;
  if (t->count < MD_THREAD_MSGS) t->count++;
  t->last_ts = ts;
  if (!(flags & MF_OUT)) { t->unread++; touchUnread(); }

  _dirty_at = millis();
  return m;
}

DeckMsg* MessageStore::msgAt(DeckThread* t, int i) {
  if (!t || !t->msgs || i < 0 || i >= t->count) return nullptr;
  int start = (t->head - t->count + MD_THREAD_MSGS * 2) % MD_THREAD_MSGS;
  return &t->msgs[(start + i) % MD_THREAD_MSGS];
}

void MessageStore::setRoute(DeckThread* t, const DeckMsg* m, uint8_t kind, uint8_t path_len,
                            const uint8_t* path) {
  if (!t || !t->msgs || !m || m < t->msgs || m >= t->msgs + MD_THREAD_MSGS) return;
  if (!t->routes) {
    size_t sz = (size_t)MD_THREAD_MSGS * MD_ROUTE_REC;
    t->routes = (uint8_t*)heap_caps_malloc(sz, MALLOC_CAP_SPIRAM);
    if (!t->routes) t->routes = (uint8_t*)malloc(sz);
    if (!t->routes) return;
    memset(t->routes, 0, sz);
  }
  uint8_t* r = t->routes + (size_t)(m - t->msgs) * MD_ROUTE_REC;
  memset(r, 0, MD_ROUTE_REC);
  r[0] = kind;
  r[1] = path_len;
  if (kind == ROUTE_FLOOD && path) {
    size_t n = (size_t)(path_len & 63) * ((path_len >> 6) + 1);   // hash count * hash size
    if (n > MD_ROUTE_BYTES) n = MD_ROUTE_BYTES;                  // very long routes: first hops only
    memcpy(r + 2, path, n);
  }
}

const uint8_t* MessageStore::routeOf(const DeckThread* t, const DeckMsg* m) const {
  if (!t || !t->routes || !m || m < t->msgs || m >= t->msgs + MD_THREAD_MSGS) return nullptr;
  const uint8_t* r = t->routes + (size_t)(m - t->msgs) * MD_ROUTE_REC;
  return r[0] == ROUTE_NONE ? nullptr : r;
}

DeckMsg* MessageStore::collapseRepeat(DeckThread* t, const char* sender, const char* text,
                                      uint32_t ts, uint32_t window_s) {
  if (!t || !sender || !sender[0] || !text) return nullptr;
  for (int i = t->count - 1; i >= 0; i--) {
    DeckMsg* m = msgAt(t, i);
    if (!m || (m->flags & MF_OUT) || strcmp(m->sender, sender) != 0) continue;
    // m is this sender's previous line - collapse only if it is the same text
    if ((m->flags & MF_VOICE) || strcmp(m->text, text) != 0) return nullptr;
    uint32_t age = ts >= m->ts ? ts - m->ts : m->ts - ts;
    if (age > window_s) return nullptr;
    if (m->repeat < 2) m->repeat = 2;
    else if (m->repeat < 255) m->repeat++;
    _dirty_at = millis();
    return m;
  }
  return nullptr;
}

bool MessageStore::markDelivered(uint32_t ack) {
  if (ack == 0) return false;
  for (int i = 0; i < _num; i++) {
    DeckThread* t = &_threads[i];
    for (int j = 0; j < t->count; j++) {
      DeckMsg* m = msgAt(t, j);
      if (m && (m->flags & MF_OUT) && m->ack == ack) {
        m->flags |= MF_DELIVERED;
        m->flags &= ~MF_FAILED;
        _dirty_at = millis();
        return true;
      }
    }
  }
  return false;
}

void MessageStore::markTimedOut() {
  DeckMsg* best = nullptr;
  for (int i = 0; i < _num; i++) {
    DeckThread* t = &_threads[i];
    for (int j = 0; j < t->count; j++) {
      DeckMsg* m = msgAt(t, j);
      if (m && (m->flags & MF_OUT) && !(m->flags & (MF_DELIVERED | MF_FAILED)) && m->ack != 0) {
        if (!best || m->ts >= best->ts) best = m;
      }
    }
  }
  if (best) { best->flags |= MF_FAILED; _dirty_at = millis(); }
}

void MessageStore::markRead(DeckThread* t) {
  if (t && t->unread) { t->unread = 0; touchUnread(); }
}

void MessageStore::setUnread(DeckThread* t, uint16_t n) {
  if (t && t->unread != n) { t->unread = n; touchUnread(); }
}

int MessageStore::markAllRead() {
  int n = 0;
  for (int i = 0; i < _num; i++) {
    n += _threads[i].unread;
    _threads[i].unread = 0;
  }
  if (n) touchUnread();
  return n;
}

void MessageStore::clearAll() {
  // Full wipe - removes the tabs themselves, not just the messages
  for (int i = 0; i < _num; i++) {
    if (_threads[i].msgs) {
      // free the ring if your allocator needs it (optional)
    }
    if (_threads[i].routes) { free(_threads[i].routes); _threads[i].routes = nullptr; }
  }
  _num = 0;                 // <-- this is the important line
  persistNow();             // writes an empty store to /meshdeck_msgs.bin
  persistUnread();          // nothing left unread: saves an empty list
}

// Delete one chat tab: free its messages (and any voice clips), close the gap
// so the tabs stay packed, and save. The contact or channel itself is kept;
// a new message from it simply opens a fresh tab.
bool MessageStore::removeThread(int i) {
  if (i < 0 || i >= _num) return false;
  DeckThread& t = _threads[i];
  if (t.msgs) {
    for (int j = 0; j < MD_THREAD_MSGS; j++)
      if (t.msgs[j].voice_data) heap_caps_free(t.msgs[j].voice_data);
    heap_caps_free(t.msgs);
  }
  if (t.routes) free(t.routes);
  for (int j = i; j < _num - 1; j++) _threads[j] = _threads[j + 1];
  _num--;
  memset(&_threads[_num], 0, sizeof(DeckThread));
  persistNow();
  touchUnread();
  return true;
}

int MessageStore::totalUnread() const {
  int n = 0;
  for (int i = 0; i < _num; i++) n += _threads[i].unread;
  return n;
}

void MessageStore::sortByRecent(int* order) const {
  for (int i = 0; i < _num; i++) order[i] = i;
  for (int i = 1; i < _num; i++) {
    int v = order[i];
    int j = i - 1;
    while (j >= 0 && _threads[order[j]].last_ts < _threads[v].last_ts) {
      order[j + 1] = order[j];
      j--;
    }
    order[j + 1] = v;
  }
}

void MessageStore::save() { _dirty_at = millis(); }

void MessageStore::loop() {
  if (_dirty_at && millis() - _dirty_at > SAVE_DEBOUNCE_MS) {
    _dirty_at = 0;
    persistNow();
  }
  if (_unread_dirty_at && millis() - _unread_dirty_at > SAVE_DEBOUNCE_MS) {
    _unread_dirty_at = 0;
    persistUnread();
  }
}

// Written by AsyncSave's background task: a new message changes the unread
// counts, and even this tiny write could hold typing up for a second. With
// nothing unread the file holds just the header (count 0), rather than being
// removed, so a queued older copy can't bring stale counts back.
void MessageStore::persistUnread() {
  _unread_dirty_at = 0;
  uint8_t n = 0;
  for (int i = 0; i < _num; i++) if (_threads[i].unread) n++;
  const size_t len = 5 + (size_t)n * 10;
  uint8_t* buf = AsyncSave::alloc(len);
  if (!buf) return;
  uint8_t* q = buf;
  const uint32_t magic = UNREAD_MAGIC;
  memcpy(q, &magic, 4); q += 4;
  *q++ = n;
  for (int i = 0; i < _num; i++) {
    const DeckThread* t = &_threads[i];
    if (!t->unread) continue;
    *q++ = t->kind;
    *q++ = t->channel_idx;
    memcpy(q, t->pub_prefix, 6); q += 6;
    memcpy(q, &t->unread, 2);    q += 2;
  }
  AsyncSave::submit(SPIFFS, UNREAD_FILE, buf, q - buf);
}

// After load(): give each thread back its unread count. Matched by identity
// (channel slot / contact key prefix), so a reordered or missing thread is
// harmless; entries for threads that no longer exist are dropped.
void MessageStore::loadUnread() {
  AsyncSave::recover(SPIFFS, UNREAD_FILE);
  File f = SPIFFS.open(UNREAD_FILE, "r");
  if (!f) return;
  uint32_t magic = 0;
  uint8_t n = 0;
  if (f.read((uint8_t*)&magic, 4) != 4 || magic != UNREAD_MAGIC || f.read(&n, 1) != 1) {
    f.close();
    return;
  }
  for (int k = 0; k < n; k++) {
    uint8_t rec[10];
    if (f.read(rec, sizeof(rec)) != (int)sizeof(rec)) break;
    uint16_t u = (uint16_t)(rec[8] | (rec[9] << 8));
    for (int i = 0; i < _num; i++) {
      DeckThread* t = &_threads[i];
      if (t->kind != rec[0]) continue;
      if (t->kind == TK_CHANNEL ? t->channel_idx != rec[1] : memcmp(t->pub_prefix, rec + 2, 6) != 0)
        continue;
      // only the newest PERSIST_PER_THREAD messages survive a restart, and an
      // unread count can't point above the oldest message still there
      t->unread = u < t->count ? u : t->count;
      break;
    }
  }
  f.close();
}

// Built in RAM and written by AsyncSave's background task (through a .tmp
// file), so a save no longer holds up typing for half a second.
void MessageStore::persistNow() {
  size_t len = 5;
  for (int i = 0; i < _num; i++) {
    const DeckThread* t = &_threads[i];
    const uint8_t n = t->count > PERSIST_PER_THREAD ? PERSIST_PER_THREAD : t->count;
    len += 1 + 1 + 6 + sizeof(t->title) + 4 + 1 + (size_t)n * sizeof(DeckMsg);
  }
  uint8_t* buf = AsyncSave::alloc(len);
  if (!buf) return;
  uint8_t* q = buf;
  auto put = [&q](const void* p, size_t k) { memcpy(q, p, k); q += k; };
  const uint32_t magic = MSG_FILE_MAGIC;
  const uint8_t num = _num;
  put(&magic, 4);
  put(&num, 1);
  for (int i = 0; i < _num; i++) {
    DeckThread* t = &_threads[i];
    put(&t->kind, 1);
    put(&t->channel_idx, 1);
    put(t->pub_prefix, 6);
    put(t->title, sizeof(t->title));
    put(&t->last_ts, 4);
    const uint8_t n = t->count > PERSIST_PER_THREAD ? PERSIST_PER_THREAD : t->count;
    put(&n, 1);
    for (int j = t->count - n; j < t->count; j++) {
      // Note: voice_data pointer is not persisted (runtime only)
      put(msgAt(t, j), sizeof(DeckMsg));
    }
  }
  AsyncSave::submit(SPIFFS, MSG_FILE, buf, q - buf);
}

void MessageStore::load() {
  AsyncSave::recover(SPIFFS, MSG_FILE);
  File f = SPIFFS.open(MSG_FILE, "r");
  if (!f) return;
  uint32_t magic = 0;
  uint8_t num = 0;
  if (f.read((uint8_t*)&magic, 4) != 4 || magic != MSG_FILE_MAGIC) { f.close(); return; }
  f.read(&num, 1);
  if (num > MD_MAX_THREADS) num = MD_MAX_THREADS;
  for (int i = 0; i < num; i++) {
    DeckThread* t = &_threads[_num];
    memset(t, 0, sizeof(*t));
    f.read(&t->kind, 1);
    f.read(&t->channel_idx, 1);
    f.read(t->pub_prefix, 6);
    f.read((uint8_t*)t->title, sizeof(t->title));
    f.read((uint8_t*)&t->last_ts, 4);
    uint8_t n = 0;
    f.read(&n, 1);
    if (n > PERSIST_PER_THREAD) n = PERSIST_PER_THREAD;
    t->msgs = allocRing();
    if (!t->msgs) break;
    for (int j = 0; j < n; j++) {
      f.read((uint8_t*)&t->msgs[j], sizeof(DeckMsg));
      // Clear any stale voice pointers loaded from flash
      t->msgs[j].voice_data = nullptr;
      t->msgs[j].voice_len = 0;
      // A DM still waiting at power-off can't be confirmed any more (the
      // expected-ACK table lives in RAM), so show it as Not delivered.
      DeckMsg& m = t->msgs[j];
      if ((m.flags & MF_OUT) && m.ack && !(m.flags & (MF_DELIVERED | MF_FAILED))) m.flags |= MF_FAILED;
    }
    t->count = n;
    t->head = n % MD_THREAD_MSGS;
    t->unread = 0;            // set from UNREAD_FILE below (older files: none = 0)
    _num++;
  }
  f.close();
  loadUnread();
}