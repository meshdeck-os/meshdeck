#include "ContactPrefs.h"
#include "UITask.h"
#include "../MyMesh.h"
#include <helpers/AdvertDataHelpers.h>
#include <SPIFFS.h>
#include <string.h>

#define CTP_FILE  "/ctprefs.cfg"
#define CTP_MAGIC 0x4D444331     // "MDC1"

// A clock before this (2025-01-01) has not been set: no clean-up then.
#define CTP_CLOCK_MIN 1735689600UL
// Automatic clean-up: first look 10 min after boot (time to get the clock
// from GPS, WiFi or the phone), then every 6 hours.
#define CTP_FIRST_MS  (10UL * 60 * 1000)
#define CTP_EVERY_MS  (6UL * 3600 * 1000)

/*
 * /ctprefs.cfg layout (little-endian):
 *   u32 magic "MDC1"
 *   u8  sort (CtSort)   u8 show (CtShow)   u8 clean-up days (0 = off)   u8 reserved
 *   u8  nickname count
 *   count x { u8 key prefix[6]; char name[21] (NUL-padded) }
 */

static bool allocTable(void*& p, size_t sz) {
  if (p) return true;
  p = heap_caps_calloc(1, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) p = calloc(1, sz);      // no PSRAM: small enough for the heap
  return p != nullptr;
}

void ContactPrefs::load() {
  _nn = 0;
  _sort = CS_ADDED;
  _show = CW_ALL;
  _clean = 0;
  _next_clean_ms = CTP_FIRST_MS;
  void* p = _n;
  if (!allocTable(p, sizeof(Nick) * CT_NICK_MAX)) return;
  _n = (Nick*)p;

  File f = SPIFFS.open(CTP_FILE, "r");
  if (!f) return;
  uint32_t magic = 0;
  uint8_t hdr[5];
  if (f.read((uint8_t*)&magic, 4) != 4 || magic != CTP_MAGIC ||
      f.read(hdr, sizeof(hdr)) != (int)sizeof(hdr)) {
    f.close();
    return;
  }
  _sort = hdr[0] < CS_COUNT ? hdr[0] : CS_ADDED;
  _show = hdr[1] < CW_COUNT ? hdr[1] : CW_ALL;
  _clean = (hdr[2] == 30 || hdr[2] == 60 || hdr[2] == 90) ? hdr[2] : 0;
  int n = hdr[4] > CT_NICK_MAX ? CT_NICK_MAX : hdr[4];
  for (int i = 0; i < n; i++) {
    Nick e;
    if (f.read((uint8_t*)&e, sizeof(e)) != (int)sizeof(e)) break;
    e.name[CT_NICK_LEN] = 0;
    if (e.name[0]) _n[_nn++] = e;
  }
  f.close();
}

void ContactPrefs::save() {
  File f = SPIFFS.open(CTP_FILE, "w");
  if (!f) return;
  uint32_t magic = CTP_MAGIC;
  uint8_t hdr[5] = { _sort, _show, _clean, 0, (uint8_t)_nn };
  f.write((uint8_t*)&magic, 4);
  f.write(hdr, sizeof(hdr));
  for (int i = 0; i < _nn; i++) f.write((const uint8_t*)&_n[i], sizeof(Nick));
  f.close();
}

// ---------------------------------------------------------------- nicknames

const char* ContactPrefs::nick(const uint8_t* prefix6) const {
  if (!prefix6 || !_n) return nullptr;
  for (int i = 0; i < _nn; i++)
    if (memcmp(_n[i].prefix, prefix6, 6) == 0) return _n[i].name;
  return nullptr;
}

const char* ContactPrefs::displayName(const ContactInfo& c) const {
  const char* nk = nick(c.id.pub_key);
  if (nk) return nk;
  return c.name[0] ? c.name : "?";
}

bool ContactPrefs::setNick(const uint8_t* pub6, const char* name) {
  if (!pub6 || !_n) return false;
  // keep printable ASCII only, trim spaces at both ends
  char clean[CT_NICK_LEN + 1];
  int o = 0;
  for (const char* s = name ? name : ""; *s && o < CT_NICK_LEN; s++)
    if (*s >= 0x20 && *s < 0x7F && !(o == 0 && *s == ' ')) clean[o++] = *s;
  while (o > 0 && clean[o - 1] == ' ') o--;
  clean[o] = 0;

  for (int i = 0; i < _nn; i++) {
    if (memcmp(_n[i].prefix, pub6, 6) != 0) continue;
    if (clean[0]) {
      memset(_n[i].name, 0, sizeof(_n[i].name));
      strcpy(_n[i].name, clean);
    } else {
      _n[i] = _n[--_nn];
    }
    save();
    return true;
  }
  if (!clean[0]) return true;
  if (_nn >= CT_NICK_MAX) return false;
  memset(&_n[_nn], 0, sizeof(Nick));
  memcpy(_n[_nn].prefix, pub6, 6);
  strcpy(_n[_nn].name, clean);
  _nn++;
  save();
  return true;
}

void ContactPrefs::forget(const uint8_t* pub6) {
  if (!pub6 || !_n) return;
  for (int i = 0; i < _nn; i++) {
    if (memcmp(_n[i].prefix, pub6, 6) != 0) continue;
    _n[i] = _n[--_nn];
    save();
    return;
  }
}

// ---------------------------------------------------------------- list view

void ContactPrefs::setSort(uint8_t s) {
  if (s >= CS_COUNT || s == _sort) return;
  _sort = s;
  save();
}

void ContactPrefs::setShow(uint8_t s) {
  if (s >= CW_COUNT || s == _show) return;
  _show = s;
  save();
}

const char* ContactPrefs::sortName(uint8_t s) {
  switch (s) {
    case CS_NAME:  return "name";
    case CS_HEARD: return "last heard";
    case CS_DIST:  return "distance";
    case CS_TYPE:  return "type";
    default:       return "added";
  }
}

const char* ContactPrefs::showName(uint8_t s) {
  switch (s) {
    case CW_CHAT:     return "chat nodes";
    case CW_REPEATER: return "repeaters";
    case CW_ROOM:     return "rooms";
    case CW_SENSOR:   return "sensors";
    case CW_FAV:      return "favourites";
    default:          return "all";
  }
}

bool ContactPrefs::showMatches(uint8_t show, const ContactInfo& c) {
  switch (show) {
    case CW_CHAT:     return c.type == ADV_TYPE_CHAT;
    case CW_REPEATER: return c.type == ADV_TYPE_REPEATER;
    case CW_ROOM:     return c.type == ADV_TYPE_ROOM;
    case CW_SENSOR:   return c.type == ADV_TYPE_SENSOR;
    case CW_FAV:      return isFav(c);
    default:          return true;
  }
}

// ---------------------------------------------------------------- clean-up

void ContactPrefs::setCleanDays(uint8_t d) {
  if (d != 30 && d != 60 && d != 90) d = 0;
  if (d == _clean) return;
  _clean = d;
  _next_clean_ms = millis() + CTP_FIRST_MS;   // never straight after switching it on
  save();
}

bool ContactPrefs::clockOk(uint32_t now) { return now >= CTP_CLOCK_MIN; }

bool ContactPrefs::stale(const ContactInfo& c, uint32_t now, int days) const {
  if (days <= 0 || !clockOk(now)) return false;
  if (c.type == ADV_TYPE_NONE) return false;          // transient slot, not a saved contact
  if (isFav(c) || nick(c.id.pub_key)) return false;
  if (c.lastmod == 0 || c.lastmod > now) return false;   // unknown, or heard "in the future"
  return now - c.lastmod > (uint32_t)days * 86400UL;
}

int ContactPrefs::staleCount(MyMesh* m, uint32_t now, int days) const {
  if (!m) return 0;
  int n = 0;
  ContactInfo ct;
  for (int i = 0; i < m->getNumContacts(); i++)
    if (m->getContactByIdx(i, ct) && stale(ct, now, days)) n++;
  return n;
}

int ContactPrefs::removeStale(MyMesh* m, uint32_t now, int days) {
  if (!m) return 0;
  int removed = 0;
  ContactInfo ct;
  // backwards, so the indices still to visit don't move
  for (int i = m->getNumContacts() - 1; i >= 0; i--) {
    if (!m->getContactByIdx(i, ct) || !stale(ct, now, days)) continue;
    if (m->removeContact(ct)) removed++;
  }
  if (removed) m->saveContacts();
  return removed;
}

void ContactPrefs::tick(UITask& ui) {
  if (!_clean || !ui.mesh) return;
  if ((int32_t)(millis() - _next_clean_ms) < 0) return;
  _next_clean_ms = millis() + CTP_EVERY_MS;
  const uint32_t now = ui.epochNow();
  if (!clockOk(now)) return;
  // Only when something was heard within the window: a node that has been
  // off for months (or a clock that jumped ahead) must not wipe the list.
  bool recent = false;
  ContactInfo ct;
  for (int i = 0; i < ui.mesh->getNumContacts() && !recent; i++) {
    if (!ui.mesh->getContactByIdx(i, ct) || ct.type == ADV_TYPE_NONE) continue;
    if (ct.lastmod && ct.lastmod <= now && now - ct.lastmod <= (uint32_t)_clean * 86400UL) recent = true;
  }
  if (!recent) {
    ui.termLog(C_TERM_SYS, "contacts: clean-up skipped, nothing heard in %u days", (unsigned)_clean);
    return;
  }
  int n = removeStale(ui.mesh, now, _clean);
  if (n > 0) {
    ui.termLog(C_TERM_SYS, "contacts: removed %d not heard for %u days", n, (unsigned)_clean);
    char t[48];
    snprintf(t, sizeof(t), "Removed %d old contact%s", n, n == 1 ? "" : "s");
    ui.toast(t, C_YELLOW);
  }
}
