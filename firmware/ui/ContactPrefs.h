#pragma once
/*
 * Contacts extras: nicknames, the Contacts list's sort / type choice, and the
 * optional clean-up of contacts not heard for a number of days.
 *
 *  - Favourites are not kept here: they use MeshCore's own favourite bit
 *    (ContactInfo.flags & 0x01), which is already saved in the contacts file,
 *    is shared with the phone apps, and stops MeshCore from overwriting the
 *    contact when the table is full.
 *  - Nicknames are local names for a contact, matched by the first 6 bytes of
 *    its public key. They are shown in place of the advertised name in
 *    Contacts and in Chat; the advertised name stays in the contact's details.
 *  - Clean-up never removes a favourite or a contact with a nickname, and
 *    only runs while the clock looks set.
 *
 * Saved in its own small SPIFFS file (/ctprefs.cfg), loaded at boot. The
 * nickname table lives in PSRAM. Everything is off / empty by default.
 */
#include <Arduino.h>
#include <helpers/ContactInfo.h>

class MyMesh;
class UITask;

#define CT_FLAG_FAV   0x01    // MeshCore ContactInfo.flags: favourite
#define CT_NICK_LEN   20      // characters in a nickname (ASCII)
#define CT_NICK_MAX   100     // nicknames kept

// Contacts list order (favourites always come first)
enum CtSort : uint8_t { CS_ADDED = 0, CS_NAME, CS_HEARD, CS_DIST, CS_TYPE, CS_COUNT };
// Contacts list type filter
enum CtShow : uint8_t { CW_ALL = 0, CW_CHAT, CW_REPEATER, CW_ROOM, CW_SENSOR, CW_FAV, CW_COUNT };

class ContactPrefs {
public:
  void load();

  // ---- nicknames ----
  const char* nick(const uint8_t* prefix6) const;          // nullptr = none
  bool setNick(const uint8_t* pub6, const char* nick);     // "" clears; false = list full
  void forget(const uint8_t* pub6);                        // contact removed: drop its nickname
  // What to show for a contact: nickname, else advertised name, else "?"
  const char* displayName(const ContactInfo& c) const;

  // ---- favourites (MeshCore flag) ----
  static bool isFav(const ContactInfo& c) { return (c.flags & CT_FLAG_FAV) != 0; }

  // ---- list view choice ----
  uint8_t sort() const { return _sort; }
  uint8_t show() const { return _show; }
  void setSort(uint8_t s);
  void setShow(uint8_t s);
  static const char* sortName(uint8_t s);
  static const char* showName(uint8_t s);
  static bool showMatches(uint8_t show, const ContactInfo& c);

  // ---- clean-up ----
  uint8_t cleanDays() const { return _clean; }             // 0 = off, else 30 / 60 / 90
  void setCleanDays(uint8_t d);
  static bool clockOk(uint32_t now);                       // the clock looks set
  // A contact that clean-up may remove: heard more than `days` ago, not a
  // favourite, no nickname, not a transient slot.
  bool stale(const ContactInfo& c, uint32_t now, int days) const;
  int  staleCount(MyMesh* m, uint32_t now, int days) const;
  int  removeStale(MyMesh* m, uint32_t now, int days);     // saves the contacts; returns removed
  void tick(UITask& ui);                                   // automatic clean-up, call from loop()

private:
  void save();
  struct Nick {
    uint8_t prefix[6];
    char    name[CT_NICK_LEN + 1];
  };
  Nick*   _n = nullptr;          // CT_NICK_MAX entries, PSRAM
  int     _nn = 0;
  uint8_t _sort = CS_ADDED;
  uint8_t _show = CW_ALL;
  uint8_t _clean = 0;
  uint32_t _next_clean_ms = 0;   // millis() of the next automatic check
};
