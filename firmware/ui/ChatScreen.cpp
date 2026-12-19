#include "AllScreens.h"
#include "LineEdit.h"
#include "MuteList.h"
#include "Emoji.h"
#include "../MyMesh.h"
#include <helpers/TxtDataHelpers.h>
#include <helpers/AdvertDataHelpers.h>
#include <helpers/ContactInfo.h>
#include <Utils.h>
#include <SPIFFS.h>
#include <ctype.h>

// The message box grows with the text size (Settings > Display): 22 px at
// Normal, as before. CHAT_BOT moves up with it.
#undef INPUT_H
#undef CHAT_BOT
#undef BUB_MAX_W
#define TAB_H      16
#define INPUT_H    (14 + 8 * txtRead())
#define CHAT_TOP   (STATUS_H + 1 + TAB_H)
#define CHAT_BOT   (SCREEN_H - INPUT_H)
#define BUB_MAX_W  230
#define BUB_MAX_W3 250      // Huge text: a little wider, ~13 characters a line
// message bar, left to right: the typed text (with room for the "<"/">"
// marks), the bytes-left counter (3 chars at most: limit 167, smallest 126)
// and the emoji button
#define EMO_BTN_X  (SCREEN_W - 22)   // emoji button (18 px) in the message bar
#define EMOJI_KEY  0x05              // Shift+Alt+E (the keyboard chip sends a Ctrl code; plain Alt+E is just 'e')
#define EMOJI_KEY2 '$'               // the $ key (0 printed on it): one press, no modifier.
                                     // In the picker, $ again types a '$'. With the 123
                                     // layer on the key types 0 as before.
#define CNT_R      (EMO_BTN_X - 4)   // right edge of the bytes-left counter
#define CMP_X      8
#define CMP_W      (CNT_R - 18 - 8 - 8 - CMP_X)
#define CNT_WARN   20       // counter turns yellow at this many bytes left

// quick canned messages - open with a click on an empty compose bar. The
// texts can be changed (picker: e = edit) and live in QuickReplies.cpp.
#define N_CANNED QR_SLOTS

// One clipboard for all chats: Message info > c copies, Quick messages > Paste
// puts it back in the message box (to resend a message nobody repeated, or to
// pass a message on to another chat).
static char g_clip[MD_TEXT_LEN];

// Chat filter (tab bar chip, or Chat actions > Show): which chats get a tab.
// Saved as one number in its own file, so DeckSettings stays unchanged.
#define CHAT_FILTER_FILE "/chatfilter.cfg"
static const char* const FILTER_CHIP[] = { "All", "Unread", "Direct", "Channels" };
static const char* const FILTER_MENU[] = { "Show: all chats", "Show: unread only",
                                           "Show: direct only", "Show: channels only" };
static const char* const FILTER_EMPTY[] = { "No conversations yet", "No unread chats",
                                            "No direct chats yet", "No channel chats" };

// MeshCore apps share contacts in chat as:
//   <publickeyhex:type:Name>
// or with spaces: <hex... :1:NOBBY-KM7GYW>
// Also support: meshcore://contact/add?name=...&public_key=...&type=...
struct ParsedContactShare {
  uint8_t pub[32];
  int     pub_bytes;   // 6..32
  uint8_t type;
  char    name[32];
  bool    ok;
};

static bool isHex(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static int hexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Parse hex (ignoring internal spaces) into out[]; return byte count or -1
static int parseHexBytes(const char* s, int slen, uint8_t* out, int out_max) {
  int ni = 0;
  int hi = -1;
  for (int i = 0; i < slen; i++) {
    if (s[i] == ' ' || s[i] == '\n' || s[i] == '\t') continue;
    int n = hexNibble(s[i]);
    if (n < 0) return -1;
    if (hi < 0) hi = n;
    else {
      if (ni >= out_max) return -1;
      out[ni++] = (uint8_t)((hi << 4) | n);
      hi = -1;
    }
  }
  if (hi >= 0) return -1;  // odd nibble
  return ni;
}

static bool parseAngleContactShare(const char* text, ParsedContactShare& out) {
  out.ok = false;
  out.pub_bytes = 0;
  out.type = ADV_TYPE_CHAT;
  out.name[0] = 0;
  if (!text) return false;

  const char* p = text;
  while ((p = strchr(p, '<')) != nullptr) {
    p++;  // after '<'
    // Find closing '>'
    const char* end = strchr(p, '>');
    if (!end) return false;
    int inner_len = (int)(end - p);
    if (inner_len < 5) { p = end + 1; continue; }

    // Find the *last two* colons so name can contain ':' rarely;
    // format is hex : type : name
    const char* c2 = nullptr;
    const char* c1 = nullptr;
    for (const char* q = end - 1; q > p; q--) {
      if (*q == ':') {
        if (!c2) c2 = q;
        else { c1 = q; break; }
      }
    }
    if (!c1 || !c2 || c2 <= c1 + 1) { p = end + 1; continue; }

    // Hex part: p .. c1
    int hex_len = (int)(c1 - p);
    // trim trailing spaces in hex region
    while (hex_len > 0 && (p[hex_len - 1] == ' ' || p[hex_len - 1] == '\t'))
      hex_len--;
    // trim leading spaces
    while (hex_len > 0 && (*p == ' ' || *p == '\t')) { p++; hex_len--; }

    int nbytes = parseHexBytes(p, hex_len, out.pub, 32);
    if (nbytes < 6) { p = end + 1; continue; }  // need at least 6-byte prefix
    out.pub_bytes = nbytes;

    // Type: c1+1 .. c2
    int t = 0;
    bool any = false;
    for (const char* q = c1 + 1; q < c2; q++) {
      if (*q == ' ') continue;
      if (*q < '0' || *q > '9') { t = -1; break; }
      t = t * 10 + (*q - '0');
      any = true;
    }
    if (!any || t < 0 || t > 15) { p = end + 1; continue; }
    out.type = (uint8_t)t;
    if (out.type == ADV_TYPE_NONE) out.type = ADV_TYPE_CHAT;

    // Name: c2+1 .. end
    const char* np = c2 + 1;
    while (np < end && (*np == ' ' || *np == '\t')) np++;
    int nlen = (int)(end - np);
    while (nlen > 0 && (np[nlen - 1] == ' ' || np[nlen - 1] == '\t')) nlen--;
    if (nlen <= 0 || nlen >= (int)sizeof(out.name)) { p = end + 1; continue; }
    memcpy(out.name, np, nlen);
    out.name[nlen] = 0;
    // Sanitize name to printable ASCII for GFX / ContactInfo
    for (int i = 0; out.name[i]; i++) {
      if ((unsigned char)out.name[i] < 32 || (unsigned char)out.name[i] > 126)
        out.name[i] = '?';
    }
    out.ok = true;
    return true;
  }
  return false;
}

static bool parseUrlContactShare(const char* text, ParsedContactShare& out) {
  out.ok = false;
  out.pub_bytes = 0;
  out.type = ADV_TYPE_CHAT;
  out.name[0] = 0;
  if (!text) return false;
  const char* u = strstr(text, "meshcore://contact/add?");
  if (!u) u = strstr(text, "meshcore://contact/add?");
  if (!u) return false;
  u = strchr(u, '?');
  if (!u) return false;
  u++;

  char pk_hex[80] = {0};
  char name_enc[64] = {0};
  int type = 1;

  // crude query parse
  const char* p = u;
  while (*p && *p != ' ' && *p != '\n') {
    const char* amp = strchr(p, '&');
    const char* end = amp ? amp : p + strlen(p);
    // also stop at whitespace
    for (const char* s = p; s < end; s++)
      if (*s == ' ' || *s == '\n') { end = s; break; }
    if (strncmp(p, "public_key=", 11) == 0) {
      int n = (int)(end - (p + 11));
      if (n > 0 && n < (int)sizeof(pk_hex)) {
        memcpy(pk_hex, p + 11, n);
        pk_hex[n] = 0;
      }
    } else if (strncmp(p, "name=", 5) == 0) {
      int n = (int)(end - (p + 5));
      if (n > 0 && n < (int)sizeof(name_enc)) {
        memcpy(name_enc, p + 5, n);
        name_enc[n] = 0;
      }
    } else if (strncmp(p, "type=", 5) == 0) {
      type = atoi(p + 5);
    }
    if (!amp) break;
    p = amp + 1;
  }

  int nbytes = parseHexBytes(pk_hex, (int)strlen(pk_hex), out.pub, 32);
  if (nbytes < 6) return false;
  out.pub_bytes = nbytes;
  out.type = (uint8_t)((type >= 1 && type <= 4) ? type : ADV_TYPE_CHAT);

  // URL-decode name (+ and %XX minimal)
  int oi = 0;
  for (int i = 0; name_enc[i] && oi < (int)sizeof(out.name) - 1; i++) {
    if (name_enc[i] == '+') out.name[oi++] = ' ';
    else if (name_enc[i] == '%' && isHex(name_enc[i + 1]) && isHex(name_enc[i + 2])) {
      out.name[oi++] = (char)((hexNibble(name_enc[i + 1]) << 4) | hexNibble(name_enc[i + 2]));
      i += 2;
    } else out.name[oi++] = name_enc[i];
  }
  out.name[oi] = 0;
  if (!out.name[0]) strcpy(out.name, "Contact");
  out.ok = true;
  return true;
}

static bool findContactShare(const char* text, ParsedContactShare& out) {
  if (parseAngleContactShare(text, out)) return true;
  if (parseUrlContactShare(text, out)) return true;
  return false;
}

// Official: meshcore://channel/add?name=...&secret=<hex>
struct ParsedChannelShare {
  uint8_t secret[32];
  int     seclen;   // 16 or 32
  char    name[32];
  bool    ok;
};

static bool parseUrlChannelShare(const char* text, ParsedChannelShare& out) {
  out.ok = false;
  out.seclen = 0;
  out.name[0] = 0;
  memset(out.secret, 0, sizeof(out.secret));
  if (!text) return false;

  const char* u = strstr(text, "meshcore://channel/add?");
  if (!u) return false;
  u = strchr(u, '?');
  if (!u) return false;
  u++;

  char sec_hex[80] = {0};
  char name_enc[64] = {0};

  const char* p = u;
  while (*p && *p != ' ' && *p != '\n') {
    const char* amp = strchr(p, '&');
    const char* end = amp ? amp : p + strlen(p);
    for (const char* s = p; s < end; s++)
      if (*s == ' ' || *s == '\n') { end = s; break; }

    if (strncmp(p, "secret=", 7) == 0) {
      int n = (int)(end - (p + 7));
      if (n > 0 && n < (int)sizeof(sec_hex)) {
        memcpy(sec_hex, p + 7, n);
        sec_hex[n] = 0;
      }
    } else if (strncmp(p, "name=", 5) == 0) {
      int n = (int)(end - (p + 5));
      if (n > 0 && n < (int)sizeof(name_enc)) {
        memcpy(name_enc, p + 5, n);
        name_enc[n] = 0;
      }
    }
    // region_scope ignored (optional app-side)
    if (!amp) break;
    p = amp + 1;
  }

  // secret is hex (32 chars = 16 bytes, or 64 = 32 bytes); strip non-hex
  char hex_clean[80];
  int hi = 0;
  for (int i = 0; sec_hex[i] && hi < (int)sizeof(hex_clean) - 1; i++) {
    if (isHex(sec_hex[i])) hex_clean[hi++] = sec_hex[i];
  }
  hex_clean[hi] = 0;
  int nbytes = parseHexBytes(hex_clean, hi, out.secret, 32);
  if (nbytes != 16 && nbytes != 32) return false;
  out.seclen = nbytes;

  // URL-decode name
  int oi = 0;
  for (int i = 0; name_enc[i] && oi < (int)sizeof(out.name) - 1; i++) {
    if (name_enc[i] == '+') out.name[oi++] = ' ';
    else if (name_enc[i] == '%' && isHex(name_enc[i + 1]) && isHex(name_enc[i + 2])) {
      out.name[oi++] = (char)((hexNibble(name_enc[i + 1]) << 4) | hexNibble(name_enc[i + 2]));
      i += 2;
    } else out.name[oi++] = name_enc[i];
  }
  out.name[oi] = 0;
  if (!out.name[0]) strcpy(out.name, "channel");
  for (int i = 0; out.name[i]; i++) {
    if ((unsigned char)out.name[i] < 32 || (unsigned char)out.name[i] > 126)
      out.name[i] = '?';
  }
  out.ok = true;
  return true;
}

static bool findChannelShare(const char* text, ParsedChannelShare& out) {
  return parseUrlChannelShare(text, out);
}

static bool messageHasShare(const char* text) {
  ParsedContactShare ct;
  if (findContactShare(text, ct)) return true;
  ParsedChannelShare ch;
  return findChannelShare(text, ch);
}

// ---------------------------------------------------------------- delivery status

#define DLV_SUB_H 11    // px of the delivery line under an outgoing bubble

// The line under an outgoing bubble: a = the state, b = detail after it.
// Returns false when the bubble gets no line: older delivered DMs keep just
// the tick, and channel messages only show one when there is something to say.
static bool deliveryLine(UITask& ui, const DeckThread* t, const DeckMsg* m, bool newest_out,
                         char* a, size_t asz, uint16_t& ac, char* b, size_t bsz, uint16_t& bc) {
  a[0] = b[0] = 0;
  ac = C_FG_DIM;
  bc = C_FG_FAINT;
  if (!t || !m || !(m->flags & MF_OUT) || (m->flags & MF_VOICE)) return false;
  DTEntry* e = ui.delivery(m);
  const unsigned long age_s = e ? (millis() - e->sent_ms) / 1000 : 0;

  if (t->kind == TK_CHANNEL) {
    if (!e || !e->nhashes) return false;
    if (e->nechoes) {
      snprintf(a, asz, "heard x%u", (unsigned)e->nechoes);
      ac = C_CYAN;
    } else if (!newest_out) {
      return false;
    } else if (millis() - e->sent_ms < DT_LIVE_MS) {
      snprintf(a, asz, "listening for repeats...");
      ac = C_FG_FAINT;
    } else {
      snprintf(a, asz, "no repeat heard");
      ac = C_FG_FAINT;
    }
    return true;
  }

  if (m->flags & MF_DELIVERED) {
    if (!newest_out) return false;
    snprintf(a, asz, "Delivered");
    ac = C_GREEN;
    if (e) {
      char route[16];
      const uint8_t hops = e->route & 63;
      if (e->route == 0xFF) snprintf(route, sizeof(route), "flood");
      else if (hops == 0) snprintf(route, sizeof(route), "direct");
      else snprintf(route, sizeof(route), "%u hop%s", (unsigned)hops, hops == 1 ? "" : "s");
      if (e->trip_ms)
        snprintf(b, bsz, "%s, %lu.%lus", route, (unsigned long)(e->trip_ms / 1000),
                 (unsigned long)((e->trip_ms % 1000) / 100));
      else
        snprintf(b, bsz, "%s", route);
    }
    return true;
  }
  if (m->flags & MF_FAILED) {
    snprintf(a, asz, "Not delivered");
    ac = C_RED;
    snprintf(b, bsz, "tap to resend");
    return true;
  }
  if (!e) { snprintf(a, asz, "Waiting..."); return true; }
  if (e->attempt) {                        // automatic retry under way (Settings > DM retries)
    snprintf(a, asz, "Retry %u/%u... %lus", (unsigned)e->attempt, (unsigned)e->retries, age_s);
    ac = C_YELLOW;
  } else {
    snprintf(a, asz, "Waiting %lus", age_s);
  }
  if (e->nechoes) {
    snprintf(b, bsz, "heard x%u", (unsigned)e->nechoes);
    bc = C_CYAN;
  }
  return true;
}

// our channel message that no repeater was heard repeating (after the
// listening window); false when it wasn't tracked (sent before a restart)
static bool chanUnheard(UITask& ui, const DeckThread* t, const DeckMsg* m) {
  if (!t || !m || t->kind != TK_CHANNEL || !(m->flags & MF_OUT) || (m->flags & MF_VOICE)) return false;
  DTEntry* e = ui.delivery(m);
  return e && e->nhashes && !e->nechoes && millis() - e->sent_ms >= DT_LIVE_MS;
}

// px the delivery line adds under a bubble (0 = no line). draw() and
// newestHeight() both use this, so the unread-jump maths match the drawing.
static int deliverySubH(UITask& ui, const DeckThread* t, const DeckMsg* m, bool newest_out) {
  if (!m || !(m->flags & MF_OUT)) return 0;
  char a[32], b[24];
  uint16_t ac, bc;
  return deliveryLine(ui, t, m, newest_out, a, sizeof(a), ac, b, sizeof(b), bc) ? DLV_SUB_H : 0;
}

// newest outgoing message index in thread t, or -1. failed_only: a DM that
// was Not delivered, or a channel message no repeater was heard repeating.
static int newestOutIn(UITask& ui, DeckThread* t, bool failed_only) {
  for (int i = t ? t->count - 1 : -1; i >= 0; i--) {
    DeckMsg* m = ui.store.msgAt(t, i);
    if (!m || !(m->flags & MF_OUT)) continue;
    if (!failed_only) return i;
    if (t->kind == TK_CHANNEL) { if (chanUnheard(ui, t, m)) return i; continue; }
    if ((m->flags & MF_FAILED) && !(m->flags & MF_VOICE)) return i;
  }
  return -1;
}

int ChatScreen::newestOut(bool failed_only) {
  return newestOutIn(ui, cur(), failed_only);
}

// ---------------------------------------------------------------- message box

// Bytes MeshCore can carry in one text message to this chat
// (src/helpers/BaseChatMesh.cpp, MAX_TEXT_LEN = 160):
//  - DM: up to MAX_TEXT_LEN; a longer one is refused ("Send failed").
//  - channel: goes out as "<node name>: <text>" inside the same MAX_TEXT_LEN,
//    and MeshCore cuts off whatever doesn't fit without saying so.
//  - room server: keeps posts to 150 bytes (MAX_POST_TEXT_LEN - 1 in
//    examples/simple_room_server) and cuts the rest.
#define ROOM_POST_MAX 150

int ChatScreen::composeLimit() {
  DeckThread* t = cur();
  int lim = MAX_TEXT_LEN;
  if (t && t->kind == TK_CHANNEL) {
    lim -= (ui.prefs ? (int)strlen(ui.prefs->node_name) : 0) + 2;
  } else if (t && ui.mesh) {
    ContactInfo* c = ui.contactByPrefix(t->pub_prefix);
    if (c && c->type == ADV_TYPE_ROOM) lim = ROOM_POST_MAX;
  }
  if (lim > MD_TEXT_LEN - 1) lim = MD_TEXT_LEN - 1;
  if (lim < 1) lim = 1;
  return lim;
}

// Insert at the cursor, but only up to the chat's byte limit: the rest is left
// out (whole characters only) instead of being cut off on air later.
int ChatScreen::insertCompose(const char* s, int n, bool toast_if_cut) {
  LineEdit ed{_compose, (int)sizeof(_compose), _clen, _cur, _cview};
  const int lim = composeLimit();
  const int got = ed.insert(s, n, lim);
  if (got < n && toast_if_cut) {
    char msg[40];
    if (got) snprintf(msg, sizeof(msg), "Cut to fit: %d bytes max", lim);
    else snprintf(msg, sizeof(msg), "Message full (%d bytes)", lim);
    ui.toast(msg, C_YELLOW);
  }
  return got;
}

// Does a stored chat sender name this node? Senders are kept as UTF-8 now
// (first 15 bytes, cut at a character); lines saved by older firmware hold the
// ASCII-cleaned form, which only counts when it has a letter or digit left
// (an all-emoji name would be just "??" there and match other such names).
static bool senderIs(const char* stored, const char* full) {
  if (!stored || !stored[0] || !full || !full[0]) return false;
  char nm[MD_SENDER_LEN];
  Emo::copy(nm, sizeof(nm), full);
  Emo::clean(nm);
  if (strcmp(nm, stored) == 0) return true;
  char key[MD_SENDER_LEN];
  MuteList::senderKey(key, sizeof(key), full);   // the old ASCII form, "" if unreadable
  return key[0] && strcmp(key, stored) == 0;
}

// The sender's name as their node calls itself, for a mention. A chat line
// keeps only the first 15 bytes, so look for the full name: the DM contact,
// the name the channel line came with (kept in RAM since boot), else a
// contact or a heard advert with that short name.
bool ChatScreen::senderFullName(DeckThread* t, DeckMsg* m, char* out, size_t sz) {
  out[0] = 0;
  if (!t || !m || (m->flags & MF_OUT) || !m->sender[0]) return false;
  if (t->kind == TK_CONTACT) {
    ContactInfo* c = ui.contactByPrefix(t->pub_prefix);
    if (c && c->type != ADV_TYPE_ROOM && c->name[0]) {   // room posts name their author
      Emo::copy(out, sz, c->name);
      return true;
    }
  }
  if (t->kind == TK_CHANNEL) {
    const char* full = ui.reacts.fullName(m);
    if (full != m->sender) { Emo::copy(out, sz, full); return true; }
  }
  if (ui.mesh) {
    const int n = ui.mesh->getNumContacts();
    for (int i = 0; i < n; i++) {
      ContactInfo ct;
      if (!ui.mesh->getContactByIdx(i, ct)) continue;
      if (senderIs(m->sender, ct.name)) { Emo::copy(out, sz, ct.name); return true; }
    }
  }
  for (int i = 0; i < ui.heardCount(); i++) {
    const HeardEntry* e = ui.heardAt(i);
    if (e && senderIs(m->sender, e->name)) { Emo::copy(out, sz, e->name); return true; }
  }
  Emo::copy(out, sz, m->sender);
  return true;
}

// "@[Name] " for the sender of message msg_idx: the mention form of the
// MeshCore phone app, so its users see who is answered. at_start (Reply): put
// it at the front of the message (once) with the cursor at the end; else
// (tap on a bubble) insert it at the cursor.
void ChatScreen::insertMention(int msg_idx, bool at_start) {
  DeckThread* t = cur();
  DeckMsg* m = t ? ui.store.msgAt(t, msg_idx) : nullptr;
  char name[40];
  if (!senderFullName(t, m, name, sizeof(name))) {
    ui.toast("No name to reply to", C_YELLOW);
    return;
  }
  char tag[48];
  const int n = snprintf(tag, sizeof(tag), "@[%s] ", name);
  if (n <= 0 || n >= (int)sizeof(tag)) return;
  if (at_start && _clen >= n && strncmp(_compose, tag, n) == 0) { _cur = _clen; return; }
  if (_clen + n > composeLimit()) { ui.toast("No room for the mention", C_YELLOW); return; }
  if (at_start) _cur = 0;
  insertCompose(tag, n, false);
  if (at_start) _cur = _clen;
}

void ChatScreen::tick1s() {
  // only the chat itself and Message info show live delivery state
  if (_canned >= 0 || _add_dlg != SHARE_NONE) return;
  if (_overlay != OV_NONE && _overlay != OV_MSG_INFO) return;
  DeckThread* t = cur();
  if (t && ui.deliveryLive(t)) ui.requestDraw();
}

void ChatScreen::enter() {
  // Re-entered without leave() (openThread while already in Chat): settle the
  // thread we were looking at before switching.
  if (_viewing) settleRead();
  _add_dlg = SHARE_NONE;
  closeOverlays();
  // make sure the Public channel thread exists
  ChannelDetails ch;
  if (ui.mesh && ui.mesh->getChannel(0, ch)) {
    ui.store.forChannel(0, ch.name);
  }
  if (!_filter_loaded) loadFilter();
  // jump to a requested thread (from contacts screen / notifications); it gets
  // a tab even when the filter would hide it
  int want = ui.pendingThread();
  rebuildOrder(want);
  if (want >= 0) {
    for (int i = 0; i < _norder; i++) {
      if (_order[i] == want) { _tab = i; break; }
    }
    ui.clearPendingThread();
  }
  if (_tab >= _norder) _tab = 0;
  _scroll = 0;
  // Scrub UTF-8 nicks + re-resolve hex ids across all threads (not only active tab)
  for (int i = 0; i < ui.store.numThreads(); i++)
    ui.reresolveThreadSenders(ui.store.thread(i));
  beginThreadView();   // marks the thread read (as before) and jumps to the first unread
}

void ChatScreen::leave() {
  settleRead();
  _viewing = false;
  _trk = nullptr;
  _div_k = 0;          // the "N new" line only lasts while the chat is open
  _new_n = 0;
  _unseen = 0;
  _ack_unseen = 0;
  _pill_on = false;
}

void ChatScreen::closeOverlays() {
  _overlay = OV_NONE;
  _canned = -1;
  _act_sel = 0;
  _nactions = 0;
  _cn = 0;
  _csel = 0;
  _ctop = 0;
}

void ChatScreen::openActions() {
  _canned = -1;
  _add_dlg = SHARE_NONE;
  _overlay = OV_ACTIONS;
  _act_sel = 0;
  _act_top = 0;
  _act_drag = 0;
  _allread_armed = 0;
  const char* labels[CA_MAX];
  _nactions = buildActionList(labels);
}

// Build the actions list for the current context. Both the renderer and the
// dispatcher use this so the on-screen order and the action IDs never drift
// apart. "New message" is first because starting a DM is the primary action -
// it's the fix for "Chat doesn't take you to user messages" (#6).
int ChatScreen::buildActionList(const char* labels[CA_MAX]) {
  int n = 0;
  DeckThread* t = cur();
  labels[n] = "New message...";    _act_ids[n++] = CA_NEW_MSG;
  labels[n] = "Share contact...";  _act_ids[n++] = CA_SHARE_CONTACT;
  labels[n] = "Quick messages";    _act_ids[n++] = CA_QUICK;
  labels[n] = "Insert emoji...";   _act_ids[n++] = CA_EMOJI;
  labels[n] = FILTER_MENU[_filter < CF_COUNT ? _filter : 0]; _act_ids[n++] = CA_FILTER;
  if (t && t->kind == TK_CHANNEL) { labels[n] = "Share this channel"; _act_ids[n++] = CA_SHARE_CHANNEL; }
  if (t && t->kind == TK_CHANNEL && ui.channelMuteKey(t->channel_idx)) {   // #6
    labels[n] = ui.channelMuted(t->channel_idx) ? "Unmute channel" : "Mute channel";
    _act_ids[n++] = CA_MUTE;
  }
  labels[n] = "Jump to latest";    _act_ids[n++] = CA_JUMP;
  labels[n] = "Message info";      _act_ids[n++] = CA_INFO;    // newest received message
  if (newestOut(false) >= 0) { labels[n] = "Sent message info"; _act_ids[n++] = CA_SENT_INFO; }
  if (t && newestOut(true) >= 0) {
    labels[n] = t->kind == TK_CHANNEL ? "Resend unheard message" : "Resend failed message";
    _act_ids[n++] = CA_RESEND;
  }
  if (_clen > 0) { labels[n] = "Clear typed text"; _act_ids[n++] = CA_CLEAR; }
  if (t && t->count > 0 && t->unread == 0 && !_keep_unread) {
    labels[n] = "Mark this chat unread"; _act_ids[n++] = CA_MARK_UNREAD;
  }
  const bool armed = _allread_armed && millis() - _allread_armed <= 4000;
  if (armed || ui.store.totalUnread() > 0) {
    labels[n] = armed ? "Select again: all read" : "Mark all chats read";
    _act_ids[n++] = CA_ALL_READ;
  }
  if (t) { labels[n] = "Delete this chat..."; _act_ids[n++] = CA_DELETE; }
  return n;
}

void ChatScreen::runAction(int which) {
  if (which < 0 || which >= _nactions) { _overlay = OV_NONE; return; }
  switch (_act_ids[which]) {
    case CA_NEW_MSG:       _pick_new_msg = true;  openContactPicker(); return;
    case CA_SHARE_CONTACT: _pick_new_msg = false; openContactPicker(); return;
    case CA_QUICK:         _overlay = OV_NONE; _canned = 0; return;
    case CA_EMOJI:         openEmoji(false); return;
    case CA_SHARE_CHANNEL: shareCurrentChannel(); _overlay = OV_NONE; return;
    case CA_JUMP:          jumpNewest(); _overlay = OV_NONE; return;
    case CA_CLEAR:         clearCompose(); _overlay = OV_NONE; return;
    case CA_INFO: {
      DeckThread* t = cur();
      int idx = -1;
      for (int i = t ? t->count - 1 : -1; i >= 0 && idx < 0; i--) {
        DeckMsg* m = ui.store.msgAt(t, i);
        if (m && !(m->flags & MF_OUT)) idx = i;
      }
      if (idx < 0) { ui.toast("No received messages here", C_YELLOW); _overlay = OV_NONE; return; }
      openMsgInfo(idx);
      return;
    }
    case CA_DELETE:        _overlay = OV_DELETE; return;   // asks first
    case CA_FILTER: {
      // stays open on this row, so another press moves on to the next filter
      cycleFilter();
      const char* labels[CA_MAX];
      _nactions = buildActionList(labels);   // rows can change with the chat shown
      for (int i = 0; i < _nactions; i++)
        if (_act_ids[i] == CA_FILTER) _act_sel = i;
      return;
    }
    case CA_MARK_UNREAD: {
      DeckThread* t = cur();
      _overlay = OV_NONE;
      if (!t) return;
      ui.store.setUnread(t, 1);              // "1 new" above the newest message next time
      _keep_unread = true;                   // leaving must not mark it read again
      ui.toast("Marked unread", C_ACCENT);
      return;
    }
    case CA_ALL_READ: {
      // like Settings > Clear message history: a second press within 4 s
      const uint32_t now = millis();
      if (!_allread_armed || now - _allread_armed > 4000) {
        _allread_armed = now | 1;
        ui.toast("Marks every chat read - select again", C_YELLOW);
        return;                              // menu stays open
      }
      _allread_armed = 0;
      _overlay = OV_NONE;
      _keep_unread = false;
      const int n = ui.store.markAllRead();
      char m[40];
      snprintf(m, sizeof(m), "%d message%s marked read", n, n == 1 ? "" : "s");
      ui.toast(m, C_GREEN);
      return;
    }
    case CA_MUTE: {
      DeckThread* t = cur();
      if (t && t->kind == TK_CHANNEL) ui.setChannelMuted(t->channel_idx, !ui.channelMuted(t->channel_idx));
      _overlay = OV_NONE;
      return;
    }
    case CA_SENT_INFO: {
      int idx = newestOut(false);
      if (idx < 0) { _overlay = OV_NONE; return; }
      openMsgInfo(idx);
      return;
    }
    case CA_RESEND: {
      int idx = newestOut(true);
      DeckThread* t = cur();
      _overlay = OV_NONE;
      if (idx < 0 || !t) return;
      bool ok;
      if (t->kind == TK_CHANNEL) {
        char txt[MD_TEXT_LEN];               // copy: the send adds a message to the ring
        StrHelper::strncpy(txt, ui.store.msgAt(t, idx)->text, sizeof(txt));
        ok = ui.sendChannel(t->channel_idx, txt);
      } else {
        ok = ui.resendDM(t, ui.store.msgAt(t, idx));
      }
      if (ok) {
        ui.toast("Resending", C_ACCENT);
        _scroll = 0;
      }
      return;
    }
    default:               _overlay = OV_NONE; return;
  }
}

// Open (or create) the DM thread for the contact the picker is on, and jump
// into it. This is what makes "New message..." work from inside Chat (#6).
bool ChatScreen::openDMAt(int picker_i) {
  if (picker_i < 0 || picker_i >= _cn || !ui.mesh) return false;
  static ContactInfo ct;
  if (!ui.mesh->getContactByIdx(_cmap[picker_i], ct)) return false;
  DeckThread* t = ui.store.forContact(ct.id.pub_key, ct.name);
  if (!t) { ui.toast("Could not open DM", C_RED); return false; }
  _overlay = OV_NONE;
  ui.openThread(ui.store.indexOf(t));
  return true;
}

// Picker selection dispatch: open a DM in new-message mode, else share-contact.
void ChatScreen::pickerChoose(int picker_i) {
  if (_pick_new_msg) { openDMAt(picker_i); }
  else if (shareContactAt(picker_i)) { _overlay = OV_NONE; }
}

void ChatScreen::openContactPicker() {
  rebuildContactPicker();
  if (_cn == 0) {
    ui.toast("No contacts yet", C_YELLOW);
    _overlay = OV_NONE;
    return;
  }
  _overlay = OV_PICK_CONTACT;
  _csel = 0;
  _ctop = 0;
}

void ChatScreen::rebuildContactPicker() {
  _cn = 0;
  if (!ui.mesh) return;
  int n = ui.mesh->getNumContacts();
  // two passes: favourites first, then the rest, each in table order
  for (int pass = 0; pass < 2; pass++) {
    for (int i = 0; i < n && _cn < CMAP_MAX; i++) {
      ContactInfo ct;
      if (!ui.mesh->getContactByIdx(i, ct)) continue;
      if (ct.type == ADV_TYPE_NONE) continue;
      if (!ct.name[0]) continue;
      if (ContactPrefs::isFav(ct) != (pass == 0)) continue;
      _cmap[_cn++] = i;
    }
  }
  if (_csel >= _cn) _csel = _cn ? _cn - 1 : 0;
  if (_csel < 0) _csel = 0;
}

static void urlEncodeName(const char* in, char* out, size_t out_sz) {
  static const char* H = "0123456789ABCDEF";
  size_t oi = 0;
  for (const unsigned char* p = (const unsigned char*)in; *p && oi + 1 < out_sz; p++) {
    unsigned char c = *p;
    bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
    if (safe) {
      out[oi++] = (char)c;
    } else if (c == ' ' && oi + 1 < out_sz) {
      out[oi++] = '+';
    } else if (oi + 3 < out_sz) {
      out[oi++] = '%';
      out[oi++] = H[c >> 4];
      out[oi++] = H[c & 0xF];
    } else break;
  }
  out[oi] = 0;
}

bool ChatScreen::shareContactAt(int picker_i) {
  if (picker_i < 0 || picker_i >= _cn || !ui.mesh) return false;
  static ContactInfo ct;
  if (!ui.mesh->getContactByIdx(_cmap[picker_i], ct)) return false;

  char hex[PUB_KEY_SIZE * 2 + 1];
  mesh::Utils::toHex(hex, ct.id.pub_key, PUB_KEY_SIZE);
  for (char* p = hex; *p; p++)
    if (*p >= 'A' && *p <= 'F') *p = (char)(*p - 'A' + 'a');

  char enc[48];
  urlEncodeName(ct.name[0] ? ct.name : "Contact", enc, sizeof(enc));

  uint8_t typ = ct.type ? ct.type : ADV_TYPE_CHAT;
  char msg[MD_TEXT_LEN];
  // Official MeshCore share URL (phone apps parse this)
  int n = snprintf(msg, sizeof(msg),
                   "meshcore://contact/add?name=%s&public_key=%s&type=%u",
                   enc, hex, (unsigned)typ);
  if (n <= 0 || n >= (int)sizeof(msg)) {
    ui.toast("Share text too long", C_RED);
    return false;
  }

  DeckThread* t = cur();
  if (!t) return false;
  bool ok = false;
  if (t->kind == TK_CHANNEL) ok = ui.sendChannel(t->channel_idx, msg);
  else ok = ui.sendDM(t->pub_prefix, msg);
  if (ok) {
    char toast[40];
    snprintf(toast, sizeof(toast), "Shared %s", ct.name);
    ui.toast(toast, C_GREEN);
    _scroll = 0;
  }
  return ok;
}

bool ChatScreen::shareCurrentChannel() {
  DeckThread* t = cur();
  if (!t || t->kind != TK_CHANNEL) {
    ui.toast("Not a channel chat", C_YELLOW);
    return false;
  }
  char url[160];
  if (!ui.channelShareUrl(t->channel_idx, url, sizeof(url))) {
    ui.toast("Can't share channel", C_RED);
    return false;
  }
  if ((int)strlen(url) >= MD_TEXT_LEN) {
    ui.toast("Share text too long", C_RED);
    return false;
  }
  bool ok = ui.sendChannel(t->channel_idx, url);
  if (ok) {
    ui.toast("Channel link sent", C_GREEN);
    _scroll = 0;
  }
  return ok;
}

// Shared layout for exclusive fullscreen overlays (no chat underlay).
// Keep these macros above every use (draw + touch hit-testing).
#define ACT_RH         20
#define ACT_MW         220
#define PICK_ROW       22
#define PICK_LIST_TOP  (STATUS_H + 1 + 16)
#define PICK_LIST_BOT  (SCREEN_H - 16)

// Actions menu geometry, shared by drawing and touch. Up to 8 rows it sits
// where it always did; a longer menu starts higher and scrolls (trackball
// moves the highlight, a finger drag moves the rows).
struct ActGeo { int mx, my, mw, mh, rh, vis; };
static ActGeo actGeo(int n) {
  ActGeo g;
  g.rh = ACT_RH;
  g.mw = ACT_MW;
  g.mx = (SCREEN_W - g.mw) / 2;
  g.my = STATUS_H + 28;
  g.vis = n;
  const int bot = SCREEN_H - 12;            // the hint line
  if (g.my + n * g.rh + 20 > bot) {
    g.my = STATUS_H + 6;
    g.vis = (bot - g.my - 20) / g.rh;
    if (g.vis > n) g.vis = n;
    if (g.vis < 1) g.vis = 1;
  }
  g.mh = g.vis * g.rh + 20;
  return g;
}

void ChatScreen::actScroll(int n, int vis) {
  if (_act_sel >= n) _act_sel = n - 1;
  if (_act_sel < 0) _act_sel = 0;
  if (_act_sel < _act_top) _act_top = _act_sel;
  if (_act_sel >= _act_top + vis) _act_top = _act_sel - vis + 1;
  if (_act_top > n - vis) _act_top = n - vis;
  if (_act_top < 0) _act_top = 0;
}

void ChatScreen::drawActionsMenu() {
  GFXcanvas16& c = ui.cv();
  // Full opaque screen only - never leave chat pixels under the menu
  c.fillScreen(C_BG);
  ui.drawStatusBar("Chat actions");

  const char* labels[CA_MAX];
  int n = buildActionList(labels);
  _nactions = n;

  const ActGeo g = actGeo(n);
  actScroll(n, g.vis);
  const int rh = g.rh, mw = g.mw, mh = g.mh, mx = g.mx, my = g.my;

  c.fillRoundRect(mx, my, mw, mh, 8, C_BG_RAISED);
  c.drawRoundRect(mx, my, mw, mh, 8, C_ACCENT);
  c.setTextSize(1);
  // more rows above / below: small arrows at the right edge
  if (_act_top > 0)
    c.fillTriangle(mx + mw - 12, my + 7, mx + mw - 8, my + 3, mx + mw - 4, my + 7, C_ACCENT);
  if (_act_top + g.vis < n)
    c.fillTriangle(mx + mw - 12, my + mh - 7, mx + mw - 8, my + mh - 3, mx + mw - 4, my + mh - 7, C_ACCENT);
  for (int r = 0; r < g.vis; r++) {
    const int i = _act_top + r;
    int ry = my + 8 + r * rh;
    bool on = (i == _act_sel);
    if (on) c.fillRoundRect(mx + 4, ry - 2, mw - 8, rh - 2, 4, C_BG_ALT);
    c.setTextColor(on ? C_FG : C_FG_DIM);
    c.setCursor(mx + 14, ry - 2 + (rh - 10) / 2);   // centred in the highlight (ry+3 at 20 px)
    c.print(labels[i]);
  }
  if (my + mh > SCREEN_H - 14) return;      // long list: no room for the hint line
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 12);
  c.print("up/down  enter=ok  back=close");
}

// ---------------------------------------------------------------- message info

#define MI_LINE   11
#define MI_BTN_W  150
#define MI_BTN_H  22
#define MI_BTN_X  8
#define MI_BTN_Y  (SCREEN_H - 14 - MI_BTN_H - 2)
#define MI_REACT_W 66
#define MI_REACT_H 20
#define MI_REACT_X (SCREEN_W - 8 - MI_REACT_W)
#define MI_REACT_Y (STATUS_H + 3)

void ChatScreen::openMsgInfo(int msg_idx) {
  _canned = -1;
  _add_dlg = SHARE_NONE;
  _info_idx = msg_idx;
  _info_opened = millis();
  _overlay = OV_MSG_INFO;
}

bool ChatScreen::infoContact(ContactInfo& out) {
  DeckThread* t = cur();
  DeckMsg* m = t ? ui.store.msgAt(t, _info_idx) : nullptr;
  if (!m || (m->flags & MF_OUT) || !ui.mesh) return false;
  if (t->kind == TK_CONTACT) {
    ContactInfo* c = ui.contactByPrefix(t->pub_prefix);
    if (c) { out = *c; return true; }
    return false;
  }
  // channel: the sender is only a name, so match it against contact names
  int n = ui.mesh->getNumContacts();
  for (int i = 0; i < n; i++) {
    ContactInfo ct;
    if (!ui.mesh->getContactByIdx(i, ct)) continue;
    if (senderIs(m->sender, ct.name)) { out = ct; return true; }
  }
  return false;
}

bool ChatScreen::infoHeard(ContactInfo& out) {
  DeckThread* t = cur();
  DeckMsg* m = t ? ui.store.msgAt(t, _info_idx) : nullptr;
  if (!m || (m->flags & MF_OUT) || !m->sender[0]) return false;
  // a channel sender is only a name: find their advert in Heard by name, then
  // the full contact in the recent-advert cache (same as Heard > Save contact)
  for (int i = 0; i < ui.heardCount(); i++) {
    const HeardEntry* e = ui.heardAt(i);
    if (!e) continue;
    if (!senderIs(m->sender, e->name)) continue;
    ContactInfo* recent = ui.findRecentContact(e->prefix);
    if (recent) { out = *recent; return true; }
  }
  return false;
}

void ChatScreen::infoSave() {
  ContactInfo ct;
  if (!ui.mesh || !infoHeard(ct)) return;
  if (ui.mesh->addContact(ct)) {
    ui.mesh->saveContacts();
    ui.toast("Contact saved - DM them, then Trace route", C_GREEN);
  } else {
    ui.toast("Contact list full", C_RED);
  }
}

void ChatScreen::infoTrace() {
  ContactInfo ct;
  if (!infoContact(ct)) { ui.toast("Sender isn't in your contacts", C_YELLOW); return; }
  ContactInfo* live = ui.contactByPrefix(ct.id.pub_key);
  if (live && live->out_path_len == 0xFF) {   // saved from an advert: no route learned yet
    ui.toast("No route yet - send them a DM first", C_YELLOW);
    return;
  }
  if (live && ui.startTrace(*live)) { _overlay = OV_NONE; ui.go(SCR_TRACE); }
}

bool ChatScreen::infoCanResend() {
  DeckThread* t = cur();
  DeckMsg* m = t ? ui.store.msgAt(t, _info_idx) : nullptr;
  if (m && chanUnheard(ui, t, m)) return true;
  return m && t->kind == TK_CONTACT && (m->flags & MF_OUT) && (m->flags & MF_FAILED) &&
         !(m->flags & MF_VOICE);
}

void ChatScreen::infoResend() {
  if (!infoCanResend()) return;
  DeckThread* t = cur();
  if (t->kind == TK_CHANNEL) {              // a new copy at the bottom of the chat
    char txt[MD_TEXT_LEN];
    StrHelper::strncpy(txt, ui.store.msgAt(t, _info_idx)->text, sizeof(txt));
    if (ui.sendChannel(t->channel_idx, txt)) {
      ui.toast("Resending", C_ACCENT);
      _overlay = OV_NONE;
      _scroll = 0;
    }
    return;
  }
  if (ui.resendDM(t, ui.store.msgAt(t, _info_idx))) ui.toast("Resending", C_ACCENT);
}

void ChatScreen::infoCopy() {
  DeckThread* t = cur();
  DeckMsg* m = t ? ui.store.msgAt(t, _info_idx) : nullptr;
  if (!m || (m->flags & MF_VOICE) || !m->text[0]) { ui.toast("Nothing to copy", C_YELLOW); return; }
  StrHelper::strncpy(g_clip, m->text, sizeof(g_clip));
  ui.toast("Copied: Quick messages > Paste", C_GREEN);
}

void ChatScreen::infoStep(int dir) {
  DeckThread* t = cur();
  if (!t) return;
  const int i = _info_idx + dir;
  if (i < 0 || i >= (int)t->count || !ui.store.msgAt(t, i)) return;
  _info_idx = i;
}

int ChatScreen::cannedRows() { return N_CANNED + (g_clip[0] ? 1 : 0); }

// a row of the Quick messages list: the Paste row (when something was copied)
// fills the message box to check or edit first; the others send right away
void ChatScreen::pickCanned(int row) {
  if (g_clip[0]) {
    if (row == 0) {                         // paste at the cursor, within the limit
      _canned = -1;
      insertCompose(g_clip, (int)strlen(g_clip), true);
      return;
    }
    row--;
  }
  sendCanned(row);
}

// Quick messages list: full screen, like the other overlays
void ChatScreen::drawCanned() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Quick messages");
  const int rows = cannedRows();
  const int off = rows - N_CANNED;          // 1 when the Paste row is on top
  const int rh = rows > N_CANNED ? 18 : 20;
  const int mw = 200, mh = rows * rh + 20;
  const int mx = (SCREEN_W - mw) / 2;
  const int my = rows > N_CANNED ? STATUS_H + 6 : STATUS_H + 24;
  c.fillRoundRect(mx, my, mw, mh, 8, C_BG_RAISED);
  c.drawRoundRect(mx, my, mw, mh, 8, C_ACCENT);
  c.setTextSize(1);
  for (int i = 0; i < rows; i++) {
    const int ry = my + 8 + i * rh;
    const bool s = (i == _canned);
    if (s) c.fillRoundRect(mx + 4, ry - 1, mw - 8, rh - 2, 4, C_ACCENT_DK);
    c.setCursor(mx + 12, ry + (rh - 8) / 2);
    char p[MD_TEXT_LEN + 8];                // UTF-8: emoji in a copied message draw
    if (i < off) {
      char tmp[MD_TEXT_LEN + 8];
      snprintf(tmp, sizeof(tmp), "Paste: %s", g_clip);
      Emo::fit(p, sizeof(p), tmp, 200 - 24);
      c.setTextColor(s ? C_FG : C_GREEN);
    } else {
      Emo::fit(p, sizeof(p), QuickReplies::get(i - off), 200 - 24);
      c.setTextColor(s ? C_FG : C_FG_DIM);
    }
    c.print(p);
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 12);
  c.print(off ? "enter=send (Paste: to box)  v=paste  e=edit" : "enter=send  e=edit  back=close");
}

// ---- quick message editor: Quick messages > e ----
#define QE_BOX_Y  (STATUS_H + 30)
#define QE_BOX_H  24
#define QE_TEXT_X 18
#define QE_TEXT_W (SCREEN_W - 2 * QE_TEXT_X - 6)

void ChatScreen::openQuickEdit(int row) {
  const int slot = row - (cannedRows() - N_CANNED);
  if (slot < 0 || slot >= N_CANNED) { ui.toast("Pick a quick message to edit", C_YELLOW); return; }
  _qe_slot = slot;
  _qview = 0;
  LineEdit ed{_qedit, (int)sizeof(_qedit), _qlen, _qcur, _qview};
  ed.set(QuickReplies::get(slot));
  _canned = -1;
  _overlay = OV_QEDIT;
}

void ChatScreen::saveQuickEdit() {
  if (_qe_slot < 0) { _overlay = OV_NONE; return; }
  _qedit[_qlen] = 0;
  QuickReplies::set(_qe_slot, _qedit);
  ui.toast(QuickReplies::isCustom(_qe_slot) ? "Quick message saved" : "Built-in text restored", C_GREEN);
  _overlay = OV_NONE;
  _canned = _qe_slot + (cannedRows() - N_CANNED);   // back to the list, on that row
  _qe_slot = -1;
}

void ChatScreen::drawQuickEdit() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Edit quick message");
  c.setTextSize(1);
  char line[64];
  snprintf(line, sizeof(line), "Quick message %d of %d", _qe_slot + 1, N_CANNED);
  c.setTextColor(C_FG_DIM);
  c.setCursor(QE_TEXT_X - 6, STATUS_H + 14);
  c.print(line);

  c.fillRoundRect(QE_TEXT_X - 10, QE_BOX_Y, SCREEN_W - 2 * (QE_TEXT_X - 10), QE_BOX_H, 4, C_BG_RAISED);
  c.drawRoundRect(QE_TEXT_X - 10, QE_BOX_Y, SCREEN_W - 2 * (QE_TEXT_X - 10), QE_BOX_H, 4, C_ACCENT);
  LineEdit ed{_qedit, (int)sizeof(_qedit), _qlen, _qcur, _qview};
  ed.draw(c, QE_TEXT_X, QE_BOX_Y + 8, QE_TEXT_W, C_FG, C_ACCENT, C_FG_FAINT, true);

  const int left = QR_LEN - 1 - _qlen;
  snprintf(line, sizeof(line), "%d bytes left", left);
  c.setTextColor(left <= 8 ? C_YELLOW : C_FG_FAINT);
  c.setCursor(SCREEN_W - QE_TEXT_X + 4 - (int)strlen(line) * 6, QE_BOX_Y + QE_BOX_H + 6);
  c.print(line);

  char b[(SCREEN_W - 2 * QE_TEXT_X) / 6 + 1], tmp[QR_LEN + 12];
  snprintf(tmp, sizeof(tmp), "Built-in: %s", QuickReplies::builtin(_qe_slot));
  ellipsize(b, sizeof(b), tmp);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(QE_TEXT_X - 6, QE_BOX_Y + QE_BOX_H + 26);
  c.print(b);
  c.setCursor(QE_TEXT_X - 6, QE_BOX_Y + QE_BOX_H + 40);
  c.print("Save it empty to go back to the built-in text.");
  c.setCursor(QE_TEXT_X - 6, QE_BOX_Y + QE_BOX_H + 54);
  c.print("Trackball left/right moves the cursor.");

  c.setCursor(8, SCREEN_H - 12);
  c.print("enter=save  shift+$=clear  back=cancel");
}

void ChatScreen::drawMsgInfo() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);                       // opaque: no chat pixels underneath
  ui.drawStatusBar("Message info");
  DeckThread* t = cur();
  DeckMsg* m = t ? ui.store.msgAt(t, _info_idx) : nullptr;
  if (!m) { _overlay = OV_NONE; return; }
  const bool out = m->flags & MF_OUT;
  char line[64], buf[40];
  int y = STATUS_H + 6;

  // who + when
  c.setTextSize(2);
  c.setTextColor(out ? C_ACCENT : nameColor(m->sender[0] ? m->sender : t->title));
  c.setCursor(8, y);
  {
    char nm[64];
    Emo::fit(nm, sizeof(nm), out ? "You" : (m->sender[0] ? m->sender : ui.threadTitle(t)),
             MI_REACT_X - 8 - 6, 2);
    c.print(nm);
  }
  if (infoCanReact()) {                     // e: react with an emoji
    c.drawRoundRect(MI_REACT_X, MI_REACT_Y, MI_REACT_W, MI_REACT_H, 4, C_ACCENT);
    c.setTextSize(1);
    c.setTextColor(C_ACCENT);
    c.setCursor(MI_REACT_X + 8, MI_REACT_Y + 6);
    c.print("e  React");
  }
  c.setTextSize(1);
  y += 20;
  if (m->ts > 1600000000UL) {               // clock was set when it arrived
    uint32_t lt = ui.toLocal(m->ts);
    char ago[16];
    ui.fmtAgo(ago, sizeof(ago), m->ts);
    snprintf(line, sizeof(line), "%s %02lu:%02lu  (%s)", out ? "Sent" : "Received",
             (unsigned long)((lt / 3600) % 24), (unsigned long)((lt / 60) % 60), ago);
    c.setTextColor(C_FG_DIM);
    c.setCursor(8, y);
    c.print(line);
  }
  y += 12;
  char txt[MD_TEXT_LEN];
  Emo::fit(txt, sizeof(txt), m->text, SCREEN_W - 16);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, y);
  c.print(txt);
  y += 16;

  if (out) {
    DTEntry* e = ui.delivery(m);
    const bool dm = t->kind == TK_CONTACT;
    if (!dm) {
      c.setTextColor(C_FG);
      c.setCursor(8, y);
      c.print("Channel message: no delivery receipt.");
      y += 16;
    } else {
      // status, spelled out
      uint16_t sc = C_FG_DIM;
      if (m->flags & MF_DELIVERED) { snprintf(line, sizeof(line), "Delivered"); sc = C_GREEN; }
      else if (m->flags & MF_FAILED) { snprintf(line, sizeof(line), "Not delivered (no ACK came back)"); sc = C_RED; }
      else if (e && e->attempt) {
        snprintf(line, sizeof(line), "Retry %u/%u, waiting %lus", (unsigned)e->attempt,
                 (unsigned)e->retries, (unsigned long)((millis() - e->sent_ms) / 1000));
        sc = C_YELLOW;
      }
      else if (e) snprintf(line, sizeof(line), "Waiting for ACK  %lus",
                           (unsigned long)((millis() - e->sent_ms) / 1000));
      else snprintf(line, sizeof(line), "Waiting for ACK");
      c.setTextColor(C_FG_DIM);
      c.setCursor(8, y);
      c.print("Status: ");
      c.setTextColor(sc);
      c.print(line);
      y += 16;
      // how it went out
      const uint8_t hops = m->hops & 63;
      if (m->hops == 0xFF) snprintf(line, sizeof(line), "Sent by flood (no route known yet)");
      else if (hops == 0) snprintf(line, sizeof(line), "Sent direct, no repeaters");
      else snprintf(line, sizeof(line), "Sent along a %u-hop route", (unsigned)hops);
      c.setTextColor(C_FG);
      c.setCursor(8, y);
      c.print(line);
      y += MI_LINE;
      if (e && e->trip_ms && (m->flags & MF_DELIVERED)) {
        snprintf(line, sizeof(line), "ACK came back after %lu.%lu s",
                 (unsigned long)(e->trip_ms / 1000), (unsigned long)((e->trip_ms % 1000) / 100));
        c.setCursor(8, y);
        c.print(line);
        y += MI_LINE;
      }
      if (e && e->attempt) {
        snprintf(line, sizeof(line), "Sent %u times (%u automatic retr%s)", (unsigned)(e->attempt + 1),
                 (unsigned)e->attempt, e->attempt == 1 ? "y" : "ies");
        c.setCursor(8, y);
        c.print(line);
        y += MI_LINE;
      }
      y += 5;
    }

    // repeats of our own flood packet
    c.setTextColor(C_FG_FAINT);
    c.setCursor(8, y);
    if (!e) {
      c.print("Repeats: not tracked (sent before a restart)");
    } else if (!e->nhashes) {
      c.print("Repeats: not counted for direct-route sends");
    } else if (!e->nechoes) {
      c.print("No repeater heard repeating it yet");
    } else {
      snprintf(line, sizeof(line), "Heard repeated by %u repeater%s:", (unsigned)e->nechoes,
               e->nechoes == 1 ? "" : "s");
      c.print(line);
      const int top = y + MI_LINE;
      int rows = (MI_BTN_Y - 4 - top) / MI_LINE;
      if (rows < 1) rows = 1;
      const int kept = e->nechoes < DT_ECHO_IDS ? e->nechoes : DT_ECHO_IDS;
      const int cols = kept > rows ? 2 : 1;
      const int colw = (SCREEN_W - 16) / cols;
      const int show = kept <= rows * cols ? kept : rows * cols;
      for (int h = 0; h < show; h++) {
        const uint32_t id = e->echo_ids[h];
        uint8_t hsz = (uint8_t)(id >> 24);
        if (hsz > 3) hsz = 3;
        const uint8_t hb[3] = { (uint8_t)(id >> 16), (uint8_t)(id >> 8), (uint8_t)id };
        ui.fmtRouteHop(buf, sizeof(buf), hb, hsz);
        char fit[48];
        ellipsize(fit, (size_t)(colw / 6), buf);
        c.setTextColor(C_FG);
        c.setCursor(8 + (h / rows) * colw, top + (h % rows) * MI_LINE);
        c.print(fit);
      }
    }
  } else {
    // hops + signal
    const uint8_t hops = m->hops == 0xFF ? 0xFF : (m->hops & 63);
    if (hops == 0xFF) snprintf(line, sizeof(line), "Direct route");
    else if (hops == 0) snprintf(line, sizeof(line), "0 hops: heard straight from the sender");
    else snprintf(line, sizeof(line), "%u hop%s", (unsigned)hops, hops == 1 ? "" : "s");
    if (m->snr4) {
      snprintf(buf, sizeof(buf), "   SNR %d dB", (int)m->snr4 / 4);
      strncat(line, buf, sizeof(line) - strlen(line) - 1);
    }
    c.setTextColor(C_FG);
    c.setCursor(8, y);
    c.print(line);
    y += 16;

    // route
    const uint8_t* r = ui.store.routeOf(t, m);
    c.setTextColor(C_FG_FAINT);
    c.setCursor(8, y);
    if (!r) {
      c.print("Route: not kept (arrived before the last reboot)");
    } else if (r[0] == ROUTE_DIRECT) {
      c.print("Route: direct packets don't list their repeaters");
      ContactInfo ct;
      if (t->kind == TK_CONTACT && infoContact(ct)) {
        char p[48];
        ui.fmtContactPath(p, sizeof(p), ct);
        snprintf(line, sizeof(line), "Your route to them: %s", p);
        y += MI_LINE;
        c.setCursor(8, y);
        c.print(line);
      }
    } else {
      const uint8_t count = r[1] & 63, hsz = (r[1] >> 6) + 1;
      const uint8_t kept = (uint8_t)(MD_ROUTE_BYTES / hsz) < count ? (uint8_t)(MD_ROUTE_BYTES / hsz) : count;
      if (count == 0) {
        c.print("Route: no repeaters");
      } else {
        c.print("Route, from the sender to you:");
        // one column, or two when the route is longer than the space
        const int top = y + MI_LINE;
        const int rows = (MI_BTN_Y - 4 - top) / MI_LINE;
        const int cols = kept > rows ? 2 : 1;
        const int colw = (SCREEN_W - 16) / cols;
        // if even two columns aren't enough, the last cell says how many are left
        const int show = (kept <= rows * cols && kept == count) ? kept
                       : (kept < rows * cols ? kept : rows * cols - 1);
        for (int h = 0; h < show; h++) {
          ui.fmtRouteHop(buf, sizeof(buf), r + 2 + h * hsz, hsz);
          char cell[48];
          snprintf(cell, sizeof(cell), "%2d. %s", h + 1, buf);
          char fit[48];
          ellipsize(fit, (size_t)(colw / 6), cell);    // keep each cell inside its column
          c.setTextColor(C_FG);
          c.setCursor(8 + (h / rows) * colw, top + (h % rows) * MI_LINE);
          c.print(fit);
        }
        if (show < count) {
          snprintf(line, sizeof(line), "+ %u more hops", (unsigned)(count - show));
          c.setTextColor(C_FG_FAINT);
          c.setCursor(8 + (show / rows) * colw, top + (show % rows) * MI_LINE);
          c.print(line);
        }
      }
    }
  }

  ContactInfo ct;
  if (infoContact(ct) && ct.out_path_len == 0xFF) {
    // A contact saved from an advert has no route until a DM goes through
    // (MeshCore learns it from the reply), and Trace needs that route.
    c.setTextColor(C_FG_FAINT);
    c.setCursor(8, MI_BTN_Y + 2);
    c.print("Contact, but no route to them yet:");
    c.setCursor(8, MI_BTN_Y + 13);
    c.print("send them a DM, then Trace route works.");
  } else if (infoContact(ct)) {
    c.drawRoundRect(MI_BTN_X, MI_BTN_Y, MI_BTN_W, MI_BTN_H, 4, C_ACCENT);
    c.setTextColor(C_ACCENT);
    c.setCursor(MI_BTN_X + 10, MI_BTN_Y + 7);
    c.print("t  Trace route");
  } else if (!out && infoHeard(ct)) {      // heard their advert: one step to a contact
    c.drawRoundRect(MI_BTN_X, MI_BTN_Y, MI_BTN_W, MI_BTN_H, 4, C_GREEN);
    c.setTextColor(C_GREEN);
    c.setCursor(MI_BTN_X + 10, MI_BTN_Y + 7);
    c.print("s  Save contact");
    c.setTextColor(C_FG_FAINT);
    c.setCursor(MI_BTN_X + MI_BTN_W + 8, MI_BTN_Y + 7);
    c.print("then trace");
  } else if (out && infoCanResend()) {
    c.drawRoundRect(MI_BTN_X, MI_BTN_Y, MI_BTN_W, MI_BTN_H, 4, C_ACCENT);
    c.setTextColor(C_ACCENT);
    c.setCursor(MI_BTN_X + 10, MI_BTN_Y + 7);
    c.print("r  Resend");
  } else if (!out) {
    c.setTextColor(C_FG_FAINT);
    c.setCursor(8, MI_BTN_Y + 2);
    c.print("Not a contact, and no advert from them yet.");
    c.setCursor(8, MI_BTN_Y + 13);
    c.print("When one arrives, Save contact shows here.");
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  if (!out && infoCanReact())
    c.print("up/dn=msgs  c=copy  r=reply  e=react  back");
  else if (infoCanReact())
    c.print("up/down=other msgs  c=copy  e=react  back=close");
  else
    c.print(out ? "up/down=other msgs  c=copy  back=close"
                : "up/down=other msgs  c=copy  r=reply  back=close");
}

void ChatScreen::drawContactPicker() {
  GFXcanvas16& c = ui.cv();
  // Full opaque list screen - chat must not show through
  c.fillScreen(C_BG);
  ui.drawStatusBar(_pick_new_msg ? "New message - pick contact" : "Share contact");

  c.setTextSize(1);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, STATUS_H + 4);
  {
    DeckThread* t = cur();
    char into[80];
    if (t && t->title[0]) {
      char nm[64];
      Emo::fit(nm, sizeof(nm), ui.threadTitle(t), 23 * 6);   // nickname, if set
      snprintf(into, sizeof(into), "into: %s%s", t->kind == TK_CHANNEL ? "#" : "", nm);
    } else {
      strcpy(into, "into current chat");
    }
    c.print(into);
  }

  const int rh = PICK_ROW;
  const int top = PICK_LIST_TOP;
  const int bot = PICK_LIST_BOT;
  int vis = (bot - top) / rh;
  if (vis < 1) vis = 1;

  if (_csel < _ctop) _ctop = _csel;
  if (_csel >= _ctop + vis) _ctop = _csel - vis + 1;
  if (_ctop < 0) _ctop = 0;

  if (_cn == 0) {
    c.setTextColor(C_FG_FAINT);
    c.setCursor(40, (top + bot) / 2);
    c.print("No contacts to share");
  }

  // Static avoids large ContactInfo stack frames in the draw path
  static ContactInfo ct;
  for (int r = _ctop; r < _cn && r < _ctop + vis; r++) {
    if (!ui.mesh || !ui.mesh->getContactByIdx(_cmap[r], ct)) continue;
    int y = top + (r - _ctop) * rh;
    if (y + rh > bot) break;
    bool on = (r == _csel);
    if (on) c.fillRoundRect(4, y, SCREEN_W - 8, rh - 2, 5, C_BG_RAISED);
    uint16_t tc = ct.type == ADV_TYPE_REPEATER ? C_ORANGE :
                  ct.type == ADV_TYPE_ROOM     ? C_PURPLE :
                  ct.type == ADV_TYPE_SENSOR   ? C_YELLOW : C_CYAN;
    c.fillCircle(16, y + rh / 2 - 1, 5, tc);
    c.setTextColor(on ? C_FG : C_FG_DIM);
    char nm[72];
    const bool fav = ContactPrefs::isFav(ct);
    const char* dn = ui.cprefs.displayName(ct);
    Emo::fit(nm, sizeof(nm), dn && dn[0] ? dn : "?", (fav ? 27 : 29) * 6);
    c.setCursor(28, y + 5);
    if (fav) {                       // favourite: a star before the name
      c.setTextColor(C_YELLOW);
      c.print("* ");
      c.setTextColor(on ? C_FG : C_FG_DIM);
    }
    c.print(nm);
    if (on) {
      c.setTextColor(C_ACCENT);
      c.setCursor(SCREEN_W - 8 - 4 * 6, y + 5);
      c.print("send");
    }
  }

  if (_cn > vis) {
    int bar_h = (bot - top) * vis / _cn;
    if (bar_h < 4) bar_h = 4;
    int bar_y = top + (bot - top - bar_h) * _ctop / (_cn - vis);
    c.fillRect(SCREEN_W - 3, bar_y, 2, bar_h, C_FG_FAINT);
  }

  c.fillRect(0, SCREEN_H - 14, SCREEN_W, 14, C_BG);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, SCREEN_H - 12);
  c.print("tap/enter=send   back=menu");
}

bool ChatScreen::tryOfferContactShare(const char* text) {
  ParsedContactShare sh;
  if (!findContactShare(text, sh) || !ui.mesh) return false;

  // Prefer a full ContactInfo from recent adverts when we only have a prefix
  ContactInfo* recent = ui.findRecentContact(sh.pub);  // matches 6-byte prefix
  if (sh.pub_bytes < (int)PUB_KEY_SIZE) {
    if (!recent) {
      ContactInfo* live = ui.mesh->lookupContactByPubKey(sh.pub, sh.pub_bytes);
      if (live) {
        ui.toast("Already in contacts", C_YELLOW);
        return true;
      }
      ui.toast("Need full key or advert first", C_YELLOW);
      return true;  // handled (cannot add without full key)
    }
    memcpy(_add_pub, recent->id.pub_key, PUB_KEY_SIZE);
    _add_type = recent->type ? recent->type : sh.type;
    if (sh.name[0]) StrHelper::strncpy(_add_name, sh.name, sizeof(_add_name));
    else StrHelper::strncpy(_add_name, recent->name, sizeof(_add_name));
  } else {
    ContactInfo* live = ui.mesh->lookupContactByPubKey(sh.pub, PUB_KEY_SIZE);
    if (live) {
      ui.toast("Already in contacts", C_YELLOW);
      return true;
    }
    memcpy(_add_pub, sh.pub, PUB_KEY_SIZE);
    _add_type = sh.type;
    StrHelper::strncpy(_add_name, sh.name, sizeof(_add_name));
  }
  if (!_add_name[0]) strcpy(_add_name, "Contact");
  _add_dlg = SHARE_CONTACT;
  return true;
}

bool ChatScreen::tryOfferChannelShare(const char* text) {
  ParsedChannelShare sh;
  if (!findChannelShare(text, sh) || !ui.mesh) return false;

  int existing = ui.findChannelBySecret(sh.secret, sh.seclen);
  if (existing >= 0) {
    char nm[32];
    if (ui.channelNameAt(existing, nm, sizeof(nm)))
      ui.toast("Already on channel", C_YELLOW);
    else
      ui.toast("Already on channel", C_YELLOW);
    return true;
  }

  memcpy(_add_pub, sh.secret, 32);
  _add_seclen = sh.seclen;
  StrHelper::strncpy(_add_name, sh.name, sizeof(_add_name));
  if (!_add_name[0]) strcpy(_add_name, "channel");
  _add_dlg = SHARE_CHANNEL;
  return true;
}

bool ChatScreen::confirmAddShare() {
  if (!ui.mesh) { _add_dlg = SHARE_NONE; return false; }

  if (_add_dlg == SHARE_CHANNEL) {
    int slot = ui.addChannelFromSecret(_add_name, _add_pub, _add_seclen);
    _add_dlg = SHARE_NONE;
    if (slot >= 0) {
      // Jump into the new channel chat
      ui.openChannel(slot);
    }
    return true;
  }

  if (_add_dlg != SHARE_CONTACT) {
    _add_dlg = SHARE_NONE;
    return false;
  }

  ContactInfo ci;
  memset(&ci, 0, sizeof(ci));
  memcpy(ci.id.pub_key, _add_pub, PUB_KEY_SIZE);
  StrHelper::strncpy(ci.name, _add_name, sizeof(ci.name));
  ci.type = _add_type ? _add_type : ADV_TYPE_CHAT;
  ci.out_path_len = OUT_PATH_UNKNOWN;
  ci.lastmod = ui.epochNow();
  ci.shared_secret_valid = false;

  // If we have a richer recent advert (path, GPS), prefer that
  ContactInfo* recent = ui.findRecentContact(_add_pub);
  if (recent && memcmp(recent->id.pub_key, _add_pub, PUB_KEY_SIZE) == 0) {
    ci = *recent;
    if (_add_name[0]) StrHelper::strncpy(ci.name, _add_name, sizeof(ci.name));
    ci.shared_secret_valid = false;
  }

  if (ui.mesh->lookupContactByPubKey(ci.id.pub_key, PUB_KEY_SIZE)) {
    ui.toast("Already in contacts", C_YELLOW);
    _add_dlg = SHARE_NONE;
    return true;
  }
  if (ui.mesh->addContact(ci)) {
    ui.mesh->saveContacts();
    char msg[48];
    snprintf(msg, sizeof(msg), "Added %s", ci.name);
    ui.toast(msg, C_GREEN);
    ui.termLog(C_TERM_SYS, "contact added from share: %s type=%u",
               ci.name, (unsigned)ci.type);
    // Refresh message senders: hex IDs for this contact become real names
    for (int i = 0; i < ui.store.numThreads(); i++)
      ui.reresolveThreadSenders(ui.store.thread(i));
  } else {
    ui.toast("Contact list full", C_RED);
  }
  _add_dlg = SHARE_NONE;
  return true;
}

void ChatScreen::drawAddShareDialog() {
  GFXcanvas16& c = ui.cv();
  // Solid scrim (striped dim left chat tappable/visible under dialog)
  c.fillScreen(C_BG);

  const int bw = 280, bh = 110;
  const int bx = (SCREEN_W - bw) / 2, by = (SCREEN_H - bh) / 2;
  c.fillRoundRect(bx, by, bw, bh, 8, C_BG_RAISED);
  c.drawRoundRect(bx, by, bw, bh, 8, C_ACCENT);

  c.setTextSize(1);
  c.setTextColor(C_FG);
  c.setCursor(bx + 14, by + 14);
  c.print(_add_dlg == SHARE_CHANNEL ? "Join channel?" : "Add contact?");

  c.setTextColor(C_CYAN);
  c.setCursor(bx + 14, by + 34);
  {
    char line[40];
    if (_add_dlg == SHARE_CHANNEL) {
      char with_hash[36];
      snprintf(with_hash, sizeof(with_hash), "#%s", _add_name);
      ellipsize(line, sizeof(line), with_hash);
    } else {
      ellipsize(line, sizeof(line), _add_name);
    }
    c.print(line);
  }

  c.setTextColor(C_FG_FAINT);
  c.setCursor(bx + 14, by + 50);
  if (_add_dlg == SHARE_CHANNEL) {
    c.printf("shared key  %02X%02X%02X%02X...  (%dB)",
             _add_pub[0], _add_pub[1], _add_pub[2], _add_pub[3],
             _add_seclen);
  } else {
    const char* kind =
        _add_type == ADV_TYPE_REPEATER ? "repeater" :
        _add_type == ADV_TYPE_ROOM     ? "room" :
        _add_type == ADV_TYPE_SENSOR   ? "sensor" : "companion";
    c.printf("%s  %02X%02X%02X%02X...", kind,
             _add_pub[0], _add_pub[1], _add_pub[2], _add_pub[3]);
  }

  // Buttons
  c.fillRoundRect(bx + 20, by + 72, 100, 24, 5, C_GREEN);
  c.fillRoundRect(bx + 150, by + 72, 100, 24, 5, C_BG_ALT);
  c.drawRoundRect(bx + 150, by + 72, 100, 24, 5, C_FG_DIM);
  c.setTextColor(C_BG);
  c.setCursor(bx + 48, by + 80);
  c.print(_add_dlg == SHARE_CHANNEL ? "Join" : "Add");
  c.setTextColor(C_FG);
  c.setCursor(bx + 170, by + 80);
  c.print("Cancel");
}

// ---- Delete this chat (asks first) ----
#define DEL_BTN_Y  168
#define DEL_BTN_H  30
#define DEL_BTN_W  120
#define DEL_BTN_X0 28
#define DEL_BTN_X1 (SCREEN_W - 28 - DEL_BTN_W)

void ChatScreen::drawDeleteConfirm() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Delete chat");
  DeckThread* t = cur();
  c.setTextSize(1);
  char nm[64];
  Emo::fit(nm, sizeof(nm), t ? ui.threadTitle(t) : "?", 27 * 6);
  char line[80];
  c.setTextColor(C_FG);
  c.setTextSize(2);
  c.setCursor(16, STATUS_H + 22);
  c.print("Delete this chat?");
  c.setTextSize(1);
  c.setCursor(16, STATUS_H + 52);
  snprintf(line, sizeof(line), "%s", nm);
  c.setTextColor(C_ACCENT);
  c.print(line);
  c.setTextColor(C_FG_DIM);
  c.setCursor(16, STATUS_H + 70);
  snprintf(line, sizeof(line), "Its %d message%s are removed from this T-Deck.",
           t ? (int)t->count : 0, (t && t->count == 1) ? "" : "s");
  c.print(line);
  c.setCursor(16, STATUS_H + 84);
  c.print(t && t->kind == TK_CHANNEL ? "The channel itself is kept (Channels app)."
                                     : "The contact itself is kept (Contacts app).");
  c.setCursor(16, STATUS_H + 98);
  c.print("New messages will open a fresh tab.");
  c.fillRoundRect(DEL_BTN_X0, DEL_BTN_Y, DEL_BTN_W, DEL_BTN_H, 6, C_RED);
  c.setTextColor(C_BG);
  c.setCursor(DEL_BTN_X0 + (DEL_BTN_W - 6 * 6) / 2, DEL_BTN_Y + 11);
  c.print("Delete");
  c.drawRoundRect(DEL_BTN_X1, DEL_BTN_Y, DEL_BTN_W, DEL_BTN_H, 6, C_FG_DIM);
  c.setTextColor(C_FG);
  c.setCursor(DEL_BTN_X1 + (DEL_BTN_W - 6 * 6) / 2, DEL_BTN_Y + 11);
  c.print("Cancel");
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, SCREEN_H - 12);
  c.print("enter/click = delete   back = cancel");
}

void ChatScreen::deleteCurrent() {
  _overlay = OV_NONE;
  if (_norder == 0) return;
  int idx = _order[_tab];
  _trk = nullptr;                    // unread tracking pointed at the old tab layout
  if (!ui.deleteChatThread(idx)) return;
  rebuildOrder(-1);
  if (_tab >= _norder) _tab = _norder ? _norder - 1 : 0;
  _scroll = 0;
  beginThreadView();                 // start unread tracking on the tab now shown
  ui.toast("Chat deleted", C_YELLOW);
}

DeckThread* ChatScreen::cur() {
  if (_norder == 0) return nullptr;
  return ui.store.thread(_order[_tab]);
}

bool ChatScreen::filterMatch(const DeckThread* t) const {
  if (!t) return false;
  switch (_filter) {
    case CF_UNREAD:   return t->unread > 0;
    case CF_DIRECT:   return t->kind == TK_CONTACT;     // DMs and rooms
    case CF_CHANNELS: return t->kind == TK_CHANNEL;
    default:          return true;
  }
}

// Tabs = threads passing the filter, newest first. `keep` (a thread index, or
// -1) always gets a tab: the chat on screen must not vanish under the user
// when it stops matching (Unread: it was just read). It drops out once the
// user moves to another tab.
void ChatScreen::rebuildOrder(int keep) {
  int all[MD_MAX_THREADS];
  ui.store.sortByRecent(all);
  const int n = ui.store.numThreads();
  _norder = 0;
  for (int i = 0; i < n; i++)
    if (all[i] == keep || filterMatch(ui.store.thread(all[i]))) _order[_norder++] = all[i];
}

void ChatScreen::loadFilter() {
  _filter_loaded = true;
  File f = SPIFFS.open(CHAT_FILTER_FILE, "r");
  if (!f) return;                           // no file: All
  int v = f.readStringUntil('\n').toInt();
  f.close();
  _filter = (v > 0 && v < CF_COUNT) ? (uint8_t)v : CF_ALL;
}

void ChatScreen::cycleFilter() {
  _filter = (uint8_t)((_filter + 1) % CF_COUNT);
  File f = SPIFFS.open(CHAT_FILTER_FILE, "w");
  if (f) { f.printf("%u\n", (unsigned)_filter); f.close(); }
  DeckThread* t = cur();
  if (t && filterMatch(t)) {                // still a match: stay on it
    const int idx = ui.store.indexOf(t);
    rebuildOrder(idx);
    for (int i = 0; i < _norder; i++)
      if (_order[i] == idx) { _tab = i; break; }
  } else {                                  // move to the newest chat that matches
    settleRead();
    rebuildOrder(-1);
    _tab = 0;
    beginThreadView();
  }
  char m[40];
  snprintf(m, sizeof(m), "Chats: %s", FILTER_CHIP[_filter]);
  ui.toast(m, C_ACCENT);
}

void ChatScreen::switchTab(int dir) {
  if (_norder == 0) return;
  closeOverlays();
  settleRead();
  _tab = (_tab + dir + _norder) % _norder;
  beginThreadView();
}

// ---- bubble layout (shared by draw() and the unread-jump scroll maths) ----
#define CHIP_MAX  4     // reaction chips shown under one message

struct BubbleLayout {
  bool out, show_name, has_share;
  char name[48];      // truncated sender (UTF-8: emoji names draw)
  char sig[24];       // hops + SNR on the name row
  char rep[6];        // "x3" for collapsed repeats (#6)
  char quote[80];     // "Name: text" of the message a reply answers ("" = none), UTF-8
  int  bub_w, text_max_w, bub_h;
  int  nchips, chip_h, chip_row;    // reactions: chips along the bubble bottom
  ReactChip chips[CHIP_MAX];
};

// what layoutBubble needs to look up reactions (once per frame, not per bubble)
struct ChipCtx {
  UITask* ui;
  const DeckThread* t;
  bool any;           // the thread has reactions at all
  bool room;
};

static ChipCtx chipCtx(UITask& ui, const DeckThread* t) {
  ChipCtx x;
  x.ui = &ui;
  x.t = t;
  x.any = t && ui.reacts.any(t);
  x.room = x.any && ui.threadIsRoom(t);
  return x;
}

static int chipW(const ReactChip& ch, int cs) {
  int w = 3 + Emo::size(cs) + 3;
  if (ch.count > 1) w += 1 + (ch.count >= 100 ? 3 : ch.count >= 10 ? 2 : 1) * 6 * cs;
  return w;
}

#define BUB_GAP   8     // px between bubbles
#define DIV_EXTRA 14    // extra px taken by the "N new" divider
#define QUOTE_H   11    // px of the quote line in a reply bubble
#define QUOTE_IND 6     // quote text indent (after its bar)

// A reply starts with "@[Name]", the mention form of the MeshCore phone app
// (MeshDeck's Reply and tap-a-bubble write it too). Find what it answers: the
// newest earlier message from Name in this chat, and give it as "Name: text"
// for a dim quote line above the reply. Names are compared the way a chat line
// stores them (first 15 bytes, UTF-8; ASCII-cleaned in older history), which
// also covers "@[me]".
static bool replyQuote(UITask& ui, DeckThread* t, int i, const DeckMsg* m, char* out, size_t sz) {
  out[0] = 0;
  if (!t || !m || (m->flags & MF_VOICE) || m->text[0] != '@' || m->text[1] != '[') return false;
  const char* nm = m->text + 2;
  const char* close = strchr(nm, ']');
  if (!close || close == nm || close - nm > 40) return false;
  char name[41];
  memcpy(name, nm, close - nm);
  name[close - nm] = 0;
  for (int j = i - 1, n = 0; j >= 0 && n < 24; j--, n++) {
    const DeckMsg* q = ui.store.msgAt(t, j);
    if (!q || (q->flags & MF_VOICE) || !q->text[0] || !senderIs(q->sender, name)) continue;
    if (!(q->flags & MF_OUT) && ui.mutes.senderBlocked(q->sender)) continue;   // hidden (#6)
    const char* qt = q->text;
    if (qt[0] == '@' && qt[1] == '[') {      // it was a reply too: skip its own "@[..] "
      const char* e = strchr(qt + 2, ']');
      if (e && e[1]) { qt = e + 1; while (*qt == ' ') qt++; }
    }
    char tmp[MD_SENDER_LEN + MD_TEXT_LEN + 4];
    snprintf(tmp, sizeof(tmp), "%s: %s", q->sender, qt);
    Emo::fit(out, sz, tmp, BUB_MAX_W);       // UTF-8: emoji draw; cut to the bubble below
    return true;
  }
  return false;
}

// Message text: the text size (Settings > Display), but at least 2x while
// the older "Large chat text" switch (#15) is on.
static int chatTextSize(UITask& ui) {
  const int s = txtRead();
  return (ui.set.ui_flags & UIF_BIGTEXT) && s < 2 ? 2 : s;
}

static void layoutBubble(UITask& ui, GFXcanvas16& c, DeckThread* t, int i, const DeckMsg* m, int cs,
                         BubbleLayout& L, const ChipCtx& cx) {
  L.out = (m->flags & MF_OUT) != 0;
  L.show_name = !L.out && m->sender[0];

  // Truncated name, UTF-8 kept (the canvas draws emoji / accents)
  L.name[0] = 0;
  // (2x at Huge text: 12 letters wide, so the row stays inside the bubble)
  if (L.show_name) {
    if (txtSub() > 1) Emo::fit(L.name, sizeof(L.name), m->sender, 12 * 12, 2);
    else Emo::fit(L.name, sizeof(L.name), m->sender, 14 * 6);
  }

  // Reactions (chips along the bottom of the bubble)
  L.nchips = 0;
  L.chip_h = cs >= 2 ? Emo::size(cs) + 4 : 13;
  L.chip_row = 0;
  if (cx.any) {
    const char* self = cx.ui->prefs ? cx.ui->prefs->node_name : "";
    L.nchips = cx.ui->reacts.chips(cx.t, m, cx.room, self, L.chips, CHIP_MAX);
    if (L.nchips) L.chip_row = L.chip_h + 3;
  }

  // Name-line meta (hops + SNR) - build before width calc
  L.sig[0] = 0;
  if (L.show_name) {
    // hops is the raw path_len: hop count in the low 6 bits, hash size in
    // the top 2 (so 2-byte routes used to show "?")
    if (m->hops == 0xFF || (m->hops & 63) == 0) {
      strcpy(L.sig, "direct");
    } else {
      snprintf(L.sig, sizeof(L.sig), "%uhop", (unsigned)(m->hops & 63));
    }
    if (m->snr4 != 0) {
      char s2[12];
      snprintf(s2, sizeof(s2), " %ddB", (int)m->snr4 / 4);
      strncat(L.sig, s2, sizeof(L.sig) - strlen(L.sig) - 1);
    }
  }

  // Collapsed identical repeats (#6): "x3" after the name
  L.rep[0] = 0;
  if (L.show_name && m->repeat >= 2) snprintf(L.rep, sizeof(L.rep), "x%u", (unsigned)m->repeat);
  const int ns = txtSub();                 // name row: 2x at Huge
  const int rep_w = L.rep[0] ? (int)strlen(L.rep) * 6 * ns + 6 : 0;
  const int max_w = cs >= 3 ? BUB_MAX_W3 : BUB_MAX_W;

  // Width first - height must use the *same* wrap width as drawRichText,
  // or multi-line text overflows into the next bubble.
  int bub_w = max_w;

  // Message text width in px per line (emoji are wider than a letter, UTF-8
  // letters narrower than their bytes); word-wrap may still add lines
  int longest = 0;
  const char* ls = m->text;
  for (const char* p = m->text; ; p++) {
    if (*p == '\n' || *p == 0) {
      const int w = Emo::widthN(ls, (int)(p - ls), cs);
      if (w > longest) longest = w;
      if (!*p) break;
      ls = p + 1;
    }
  }
  int want_w = longest + 18;

  // Name row needs: pad + name + gap + sig + pad
  if (L.show_name) {
    // hops / SNR stay 1x
    int name_row_w = 7 + Emo::width(L.name, ns) + rep_w + 8 + (int)strlen(L.sig) * 6 + 7;
    if (want_w < name_row_w) want_w = name_row_w;
  }
  if (L.nchips) {
    int cw = 14 - 3;
    for (int i = 0; i < L.nchips; i++) cw += chipW(L.chips[i], cs) + 3;
    if (want_w < cw) want_w = cw;
  }

  // Reply: room for its quote line (cut to the widest bubble)
  replyQuote(ui, t, i, m, L.quote, sizeof(L.quote));
  if (L.quote[0]) {
    int quote_w = 7 + QUOTE_IND + Emo::width(L.quote) + 7;
    if (want_w < quote_w) want_w = quote_w;
  }

  if (want_w < bub_w) bub_w = want_w;
  if (bub_w < 40) bub_w = 40;
  if (bub_w > max_w) bub_w = max_w;
  L.bub_w = bub_w;
  if (L.quote[0]) {
    const int fit_px = bub_w - 14 - QUOTE_IND;
    if (Emo::width(L.quote) > fit_px) {
      char q[sizeof(L.quote)];
      strcpy(q, L.quote);
      Emo::fit(L.quote, sizeof(L.quote), q, fit_px);
    }
  }

  L.text_max_w = bub_w - 14;
  const int text_h = measureRichTextHeight(c, L.text_max_w, m->text, cs);
  L.has_share = messageHasShare(m->text);
  // top pad 4 + text + bottom pad 4; name row + optional "tap to add" chip
  int bub_h = text_h + 8 + (L.show_name ? 8 * ns + 2 : 0) + (L.quote[0] ? QUOTE_H : 0) + (L.has_share ? 12 : 0) +
              L.chip_row;
  // Extra gap so wrapped last lines never kiss the next bubble
  if (bub_h < 18) bub_h = 18;
  L.bub_h = bub_h;
}

// Height of the newest n bubbles, each with the gap above it.
int ChatScreen::newestHeight(DeckThread* t, int n) {
  if (!t) return 0;
  if (n > t->count) n = t->count;
  GFXcanvas16& c = ui.cv();
  const int cs = chatTextSize(ui);
  const int newest_out = newestOutIn(ui, t, false);
  const ChipCtx cx = chipCtx(ui, t);
  int h = 0;
  for (int k = 0; k < n; k++) {
    const int i = t->count - 1 - k;
    DeckMsg* m = ui.store.msgAt(t, i);
    if (!m) continue;
    if (!(m->flags & MF_OUT) && ui.mutes.senderBlocked(m->sender)) continue;   // hidden (#6)
    BubbleLayout L;
    layoutBubble(ui, c, t, i, m, cs, L, cx);
    // + the delivery line under our own bubbles, as draw() stacks it
    h += L.bub_h + deliverySubH(ui, t, m, i == newest_out) + BUB_GAP;
  }
  return h;
}

int ChatScreen::incomingInNewest(DeckThread* t, int n) {
  if (!t) return 0;
  if (n > t->count) n = t->count;
  int in = 0;
  for (int k = 0; k < n; k++) {
    DeckMsg* m = ui.store.msgAt(t, t->count - 1 - k);
    if (m && !(m->flags & MF_OUT)) in++;
  }
  return in;
}

// Called whenever a thread becomes the visible one (enter, tab switch). Takes
// the unread count *before* marking it read, and if there was any, places a
// "N new" divider above the first unread message and scrolls so that divider
// sits near the top of the chat area. No unread = exactly the old behaviour.
void ChatScreen::beginThreadView() {
  _div_k = 0;
  _new_n = 0;
  _unseen = 0;
  _ack_unseen = 0;
  _scroll = 0;
  _pill_on = false;
  _keep_unread = false;
  DeckThread* t = cur();
  _trk = t;
  _viewing = (t != nullptr);
  if (!t) return;
  _trk_head = t->head;
  const int n = t->unread;
  ui.store.markRead(t);
  if (n <= 0 || t->count == 0) return;

  _new_n = n;
  _div_k = n < t->count ? n : t->count;   // older unread may have left the ring
  _unseen = _div_k;
  _ack_unseen = _div_k;
  // Bubbles are stacked up from CHAT_BOT - 4 + _scroll; the divider text ends
  // up 16 px above the first unread bubble. Put that text at CHAT_TOP + 4.
  const int s = newestHeight(t, _div_k) - BUB_GAP;
  const int want = s + 24 - (CHAT_BOT - CHAT_TOP);
  _scroll = want > 0 ? want : 0;
}

// Messages added to the open thread since the last look (received, or sent
// from the phone app). Keeps the divider above the same message, counts them
// as not yet seen, and when scrolled up keeps the view still instead of
// letting it creep upwards. At the bottom (_scroll == 0) nothing moves, as before.
void ChatScreen::syncTracking() {
  DeckThread* t = _trk;
  if (!_viewing || !t) return;
  const int delta = ((int)t->head - (int)_trk_head + MD_THREAD_MSGS) % MD_THREAD_MSGS;
  _trk_head = t->head;
  if (delta <= 0) return;
  if (_div_k > 0) {
    _div_k += delta;
    if (_div_k > t->count) _div_k = t->count;
  }
  _unseen += delta;
  if (_unseen > t->count) _unseen = t->count;
  _ack_unseen += delta;
  if (_ack_unseen > t->count) _ack_unseen = t->count;
  if (_scroll > 0) _scroll += newestHeight(t, delta);
}

// Leaving the thread: messages that arrived while it was open count as read
// only if they were on screen when the user last pressed a key, rolled the
// trackball or touched the screen (so a chat left open in a pocket keeps its
// new messages unread). Before this, every message that arrived while the chat
// was open stayed unread after leaving, so the next visit would have shown a
// "N new" line above messages already read. This only ever lowers the count.
void ChatScreen::settleRead() {
  DeckThread* t = _trk;
  if (!_viewing || !t) return;
  const int idx = ui.store.indexOf(t);
  if (idx < 0 || idx >= ui.store.numThreads()) return;
  syncTracking();
  if (_keep_unread) return;                 // marked unread on purpose
  const int keep = incomingInNewest(t, _ack_unseen);
  if (keep < (int)t->unread) ui.store.setUnread(t, (uint16_t)keep);   // saved for the next boot
}

void ChatScreen::jumpNewest() {
  _scroll = 0;
  _unseen = 0;
  _pill_on = false;
}

// ---------------------------------------------------------------- emoji picker

#define EMO_COLS  14
#define EMO_CELL  22
#define EMO_X0    ((SCREEN_W - EMO_COLS * EMO_CELL) / 2)
#define EMO_Y0    (STATUS_H + 16)
#define EMO_ROWS  ((SCREEN_H - 14 - EMO_Y0) / EMO_CELL)

bool ChatScreen::insertEmoji(int idx) {
  const uint32_t cp = Emo::cpAt(idx);
  if (!cp) return false;
  char e[8];
  int n = Emo::encode(cp, e);
  if (Emo::needsVS16(cp)) n += Emo::encode(0xFE0F, e + n);   // so phones show the emoji style
  if (_clen + n > composeLimit()) {         // never half an emoji
    char msg[40];
    snprintf(msg, sizeof(msg), "Message full (%d bytes)", composeLimit());
    ui.toast(msg, C_YELLOW);
    return false;
  }
  insertCompose(e, n, false);               // at the cursor
  Emo::recentPush(idx);
  return true;
}

bool ChatScreen::infoCanReact() {
  DeckThread* t = cur();
  DeckMsg* m = t ? ui.store.msgAt(t, _info_idx) : nullptr;
  return m && !(m->flags & MF_VOICE) && m->text[0] && !ui.threadIsRoom(t);
}

void ChatScreen::openEmoji(bool react) {
  _canned = -1;
  _add_dlg = SHARE_NONE;
  _emo_react = react;
  _overlay = OV_EMOJI;
  _emo_sel = 0;
  _emo_top = 0;
}

void ChatScreen::closeEmoji() {
  _overlay = _emo_react ? OV_MSG_INFO : OV_NONE;   // a reaction started from Message info
}

int ChatScreen::emojiHead() {
  return _emo_react ? Emo::quickCount() : Emo::recentCount();
}

int ChatScreen::emojiCells() {
  return (emojiHead() ? EMO_COLS : 0) + Emo::pickCount();
}

int ChatScreen::emojiAt(int cell) {
  const int head = emojiHead();
  if (cell < 0) return -1;
  if (head) {
    if (cell < EMO_COLS) {
      if (cell >= head) return -1;               // the top row is padded to a full row
      return _emo_react ? Emo::quickAt(cell) : Emo::recentAt(cell);
    }
    cell -= EMO_COLS;
  }
  return Emo::pickAt(cell);
}

void ChatScreen::emojiMove(int d) {
  const int cells = emojiCells();
  int n = _emo_sel + d;
  if (n < 0) n = d < -1 ? _emo_sel % EMO_COLS : 0;
  if (n >= cells) n = cells - 1;
  if (emojiAt(n) < 0) n = d > 0 ? EMO_COLS : emojiHead() - 1;   // skip the top row's padding
  if (n < 0) n = 0;
  _emo_sel = n;
}

void ChatScreen::emojiChoose(int cell, bool keep_open) {
  const int idx = emojiAt(cell);
  if (idx < 0) return;
  if (_emo_react) {
    if (ui.sendReaction(cur(), _info_idx, idx)) {
      Emo::recentPush(idx);
      ui.toast("Reaction sent", C_GREEN);
      _overlay = OV_NONE;                         // back to the chat: the chip shows there
    } else {
      closeEmoji();
    }
    return;
  }
  insertEmoji(idx);
  if (!keep_open) _overlay = OV_NONE;
}

void ChatScreen::drawEmojiPicker() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);                             // exclusive overlay: no chat underneath
  ui.drawStatusBar(_emo_react ? "React" : "Insert emoji");
  const int head = emojiHead();
  const int cells = emojiCells();
  const int rows = (cells + EMO_COLS - 1) / EMO_COLS;
  const int vis = EMO_ROWS;
  if (_emo_sel >= cells) _emo_sel = cells - 1;
  if (_emo_sel < 0) _emo_sel = 0;
  const int srow = _emo_sel / EMO_COLS;
  if (srow < _emo_top) _emo_top = srow;
  if (srow >= _emo_top + vis) _emo_top = srow - vis + 1;
  if (_emo_top > rows - vis) _emo_top = rows - vis > 0 ? rows - vis : 0;

  // section of the selected emoji, and in react mode the message it's for
  const char* lbl = (head && _emo_sel < EMO_COLS) ? (_emo_react ? "Quick reactions" : "Recently used")
                    : Emo::catName(Emo::catOf(_emo_sel - (head ? EMO_COLS : 0)));
  c.setTextSize(1);
  c.setTextColor(C_ACCENT);
  c.setCursor(8, STATUS_H + 4);
  c.print(lbl);
  if (_emo_react) {
    DeckThread* t = cur();
    DeckMsg* m = t ? ui.store.msgAt(t, _info_idx) : nullptr;
    if (m) {
      const int x = 8 + (int)strlen(lbl) * 6 + 12;
      char snip[MD_TEXT_LEN];
      Emo::fit(snip, sizeof(snip), m->text, SCREEN_W - 8 - x);
      c.setTextColor(C_FG_DIM);
      c.setCursor(x, STATUS_H + 4);
      c.print(snip);
    }
  }

  for (int r = 0; r < vis; r++) {
    for (int col = 0; col < EMO_COLS; col++) {
      const int cell = (_emo_top + r) * EMO_COLS + col;
      if (cell >= cells) break;
      const int x = EMO_X0 + col * EMO_CELL, y = EMO_Y0 + r * EMO_CELL;
      if (cell == _emo_sel) {
        c.fillRoundRect(x, y, EMO_CELL, EMO_CELL, 4, C_ACCENT_DK);
        c.drawRoundRect(x, y, EMO_CELL, EMO_CELL, 4, C_ACCENT);
      }
      const int idx = emojiAt(cell);
      if (idx >= 0) Emo::draw(c, x + (EMO_CELL - 18) / 2, y + (EMO_CELL - 18) / 2, idx, 18);
    }
  }
  // the top row (recent / quick) apart from the full list
  if (head && _emo_top == 0 && vis > 1)
    c.drawFastHLine(EMO_X0, EMO_Y0 + EMO_CELL, EMO_COLS * EMO_CELL, C_FG_FAINT);
  // scroll position
  if (rows > vis) {
    const int track = vis * EMO_CELL;
    int bar_h = track * vis / rows;
    if (bar_h < 6) bar_h = 6;
    const int bar_y = EMO_Y0 + (track - bar_h) * _emo_top / (rows - vis);
    c.fillRect(SCREEN_W - 3, bar_y, 2, bar_h, C_FG_FAINT);
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, SCREEN_H - 11);
  c.print(_emo_react ? "enter=react  back=cancel" : "enter=insert  space=more  $=a $ sign  back=close");
}

void ChatScreen::draw() {
  GFXcanvas16& c = ui.cv();

  // IMPORTANT: draw ONLY the overlay when open. Painting chat first then
  // overlaying caused partial/corrupt displays on device (and left underlay
  // content tappable). Early-return keeps a single clean frame.
  if (_overlay == OV_PICK_CONTACT) {
    drawContactPicker();
    return;
  }
  if (_overlay == OV_ACTIONS) {
    drawActionsMenu();
    return;
  }
  if (_overlay == OV_MSG_INFO) {
    drawMsgInfo();
    return;
  }
  if (_overlay == OV_DELETE) {
    drawDeleteConfirm();
    return;
  }
  if (_overlay == OV_QEDIT) {
    drawQuickEdit();
    return;
  }
  if (_overlay == OV_EMOJI) {
    drawEmojiPicker();
    return;
  }
  if (_canned >= 0) {
    drawCanned();      // Quick messages as exclusive screen too
    return;
  }
  if (_add_dlg != SHARE_NONE) {
    drawAddShareDialog();
    return;
  }

  c.fillScreen(C_BG);
  ui.drawStatusBar("Chat");

  // Keep the current tab stable while threads are re-ordered
  int prev_thread = (_norder && _tab < _norder) ? _order[_tab] : -1;
  rebuildOrder(prev_thread);
  if (prev_thread >= 0) {
    for (int i = 0; i < _norder; i++) {
      if (_order[i] == prev_thread) { _tab = i; break; }
    }
  }
  if (_tab >= _norder) _tab = 0;
  // A chat just appeared in an empty (filtered) list: open it the usual way
  if (!_trk && cur()) beginThreadView();

  DeckThread* t = cur();
  _nhits = 0;
  _pill_on = false;

  // Unread-jump bookkeeping only applies to the thread it was set up for
  const bool trk = _viewing && t && t == _trk;
  if (trk) syncTracking();
  const int div_at = (trk && _div_k > 0) ? (_div_k < t->count ? _div_k : t->count) : 0;
  int first_seen_k = -1;   // newest message fully inside the chat area this frame

  // ---- messages first (bottom-up), constrained to [CHAT_TOP, CHAT_BOT) ----
  if (!t || t->count == 0) {
    const char* msg = t ? "No messages yet - say hi!" : FILTER_EMPTY[_filter];
    c.setTextColor(C_FG_FAINT);
    c.setCursor((SCREEN_W - (int)strlen(msg) * 6) / 2, (CHAT_TOP + CHAT_BOT) / 2);
    c.print(msg);
    if (!t && _filter != CF_ALL) {
      static const char hint[] = "Tap the filter at top left, or / > Show";
      c.setCursor((SCREEN_W - (int)strlen(hint) * 6) / 2, (CHAT_TOP + CHAT_BOT) / 2 + 14);
      c.print(hint);
    }
  } else {
    int y = CHAT_BOT - 4 + _scroll;
    bool dbg_once = true;
    const int cs = chatTextSize(ui);
    const int newest_out = newestOut(false);
    const ChipCtx cx = chipCtx(ui, t);

    for (int i = t->count - 1; i >= 0 && y > CHAT_TOP; i--) {
      DeckMsg* m = ui.store.msgAt(t, i);
      if (!m) continue;
      const int k = t->count - 1 - i;   // 0 = newest

      // Blocked node (#6): hide lines received before the block too
      if (!(m->flags & MF_OUT) && ui.mutes.senderBlocked(m->sender)) continue;
      BubbleLayout L;
      layoutBubble(ui, c, t, i, m, cs, L, cx);
      const bool out = L.out;
      const bool show_name = L.show_name;
      const char* namebuf = L.name;
      const char* sig = L.sig;
      const char* rep = L.rep;
      const int bub_w = L.bub_w;
      const int text_max_w = L.text_max_w;
      const bool has_share = L.has_share;
      const int bub_h = L.bub_h;

      // delivery line under our own bubbles ("Delivered", "Waiting 12s", "heard x3")
      char st_a[32], st_b[24];
      uint16_t st_ac, st_bc;
      const bool st = out && deliveryLine(ui, t, m, i == newest_out, st_a, sizeof(st_a), st_ac,
                                          st_b, sizeof(st_b), st_bc);
      const int sub_h = st ? DLV_SUB_H : 0;

      const int by = y - sub_h - bub_h;

      // Entirely above the chat window - stop
      if (by + bub_h <= CHAT_TOP) break;

      // Straddles the top edge - skip so we never paint on the tabs
      if (by < CHAT_TOP) {
        y = by - 5;
        if (k == div_at - 1) y -= DIV_EXTRA;   // divider is above it, off screen
        continue;
      }

      if (first_seen_k < 0 && y <= CHAT_BOT) first_seen_k = k;

      const int bx = out ? (SCREEN_W - bub_w - 6) : 6;

      c.fillRoundRect(bx, by, bub_w, bub_h, 7, out ? C_BUB_OUT : C_BUB_IN);
      // a line that names us (@mention): orange outline, "@" by its time
      const bool mention = !out && (m->flags & MF_MENTION);
      if (has_share)
        c.drawRoundRect(bx, by, bub_w, bub_h, 7, C_CYAN);
      else if (mention) {
        c.drawRoundRect(bx, by, bub_w, bub_h, 7, C_ORANGE);
        c.drawRoundRect(bx + 1, by + 1, bub_w - 2, bub_h - 2, 6, C_ORANGE);
      }

      int ty = by + 4;
      if (show_name) {
        const int ns = txtSub();
        c.setTextSize(ns);
        c.setTextColor(nameColor(m->sender));
        c.setCursor(bx + 7, ty);
        c.print(namebuf);
        if (rep[0]) {
          c.setTextColor(C_ACCENT);
          c.setCursor(bx + 7 + Emo::width(namebuf, ns) + 6, ty);
          c.print(rep);
        }

        c.setTextSize(1);                    // hops / SNR stay 1x
        c.setTextColor(C_FG_FAINT);
        int rw = (int)strlen(sig) * 6;
        c.setCursor(bx + bub_w - rw - 6, ty + 4 * (ns - 1));
        c.print(sig);

        ty += 8 * ns + 2;
      }

      // Reply: a dim line with the message it answers, behind a bar
      if (L.quote[0]) {
        const uint16_t qc = out ? C_QUOTE_OUT : C_FG_DIM;
        c.drawFastVLine(bx + 7, ty - 1, 9, qc);
        c.setTextSize(1);
        c.setTextColor(qc);
        c.setCursor(bx + 7 + QUOTE_IND, ty);
        c.print(L.quote);
        ty += QUOTE_H;
      }

      // Contact shares: draw body in accent so it looks tappable
      const int used_h = drawRichText(c, bx + 7, ty, text_max_w, m->text,
                                      has_share ? C_CYAN :
                                      (out ? C_BUB_OUT_TXT : C_FG), cs);
      (void)used_h;
      if (has_share && bub_h >= 28) {
        c.setTextColor(C_ACCENT);
        c.setCursor(bx + 7, by + bub_h - 10 - L.chip_row);
        ParsedChannelShare chs;
        c.print(findChannelShare(m->text, chs) ? "tap to join" : "tap to add");
      }

      // Reaction chips: emoji + count, outlined when one of them is ours
      if (L.nchips) {
        const int esz = Emo::size(cs);
        int chx = bx + 7;
        const int chy = by + bub_h - 4 - L.chip_h;
        for (int ci = 0; ci < L.nchips; ci++) {
          const ReactChip& ch = L.chips[ci];
          const int w = chipW(ch, cs);
          if (chx + w > bx + bub_w - 4) break;
          c.fillRoundRect(chx, chy, w, L.chip_h, 5, out ? C_ACCENT_DK : C_BG_ALT);
          if (ch.mine) c.drawRoundRect(chx, chy, w, L.chip_h, 5, C_ACCENT);
          Emo::drawStr(c, chx + 3, chy + (L.chip_h - esz) / 2, ch.emoji, esz, C_FG_DIM);
          if (ch.count > 1) {
            char num[4];
            snprintf(num, sizeof(num), "%u", (unsigned)ch.count);
            c.setTextSize(cs);
            c.setTextColor(C_FG);
            c.setCursor(chx + 3 + esz + 1, chy + (L.chip_h - 8 * cs) / 2 + 1);
            c.print(num);
          }
          chx += w + 3;
        }
        c.setTextSize(1);
      }

      // Relative time under every bubble
      char ago[10];
      ui.fmtAgo(ago, sizeof(ago), m->ts);

      if (dbg_once) {
        static uint32_t last_dbg_ms = 0;
        if (millis() - last_dbg_ms > 1500) {
          ui.termLog(C_TERM_SYS,
                     "draw kind=%u out=%d ts=%lu ago='%s' hops=%u snr4=%d bub_w=%d sender='%s'",
                     (unsigned)t->kind,
                     out ? 1 : 0,
                     (unsigned long)m->ts,
                     ago,
                     (unsigned)m->hops,
                     (int)m->snr4,
                     bub_w,
                     m->sender);
          last_dbg_ms = millis();
        }
        dbg_once = false;
      }

      c.setTextSize(1);
      c.setTextColor(C_FG_FAINT);

      if (out) {
        c.setCursor(bx - (int)strlen(ago) * 6 - 18, by + bub_h - 8);
        c.print(ago);

        const uint16_t tc =
            (m->flags & MF_DELIVERED) ? C_GREEN :
            (m->flags & MF_FAILED)    ? C_RED   : C_FG_FAINT;
        c.setTextColor(tc);
        c.setCursor(bx - 14, by + bub_h - 8);
        if (m->flags & MF_DELIVERED) {
          c.drawLine(bx - 14, by + bub_h - 5, bx - 12, by + bub_h - 3, tc);
          c.drawLine(bx - 12, by + bub_h - 3, bx -  8, by + bub_h - 8, tc);
          c.drawLine(bx - 10, by + bub_h - 5, bx -  8, by + bub_h - 3, tc);
          c.drawLine(bx -  8, by + bub_h - 3, bx -  4, by + bub_h - 8, tc);
        } else if (m->flags & MF_FAILED) {
          c.print("x");
        } else {
          c.print("...");
        }
      } else {
        c.setCursor(bx + bub_w + 4, by + bub_h - 8);
        c.print(ago);
        if (mention) {
          c.setTextColor(C_ORANGE);
          c.print(" @");
        }
      }

      if (st) {   // right-aligned under the bubble
        const int wa = (int)strlen(st_a) * 6, wb = st_b[0] ? 12 + (int)strlen(st_b) * 6 : 0;
        const int sx = SCREEN_W - 6 - wa - wb;
        c.setTextColor(st_ac);
        c.setCursor(sx, by + bub_h + 2);
        c.print(st_a);
        if (st_b[0]) {
          c.setTextColor(st_bc);
          c.setCursor(sx + wa + 12, by + bub_h + 2);
          c.print(st_b);
        }
      }

      if (_nhits < 24) {
        _hits[_nhits].y0 = by;
        _hits[_nhits].y1 = y;
        _hits[_nhits].msg_idx = i;
        _hits[_nhits].has_share = has_share ? 1 : 0;
        _nhits++;
      }

      y = by - BUB_GAP;  // spacing between bubbles

      // "N new" divider above the first unread message
      if (k == div_at - 1) {
        const int ty = y - 8;           // 8 px text row, ending at the gap
        if (ty >= CHAT_TOP && y <= CHAT_BOT) {
          char lbl[16];
          snprintf(lbl, sizeof(lbl), "%d new", _new_n);
          const int tw = (int)strlen(lbl) * 6;
          const int tx = (SCREEN_W - tw) / 2;
          const int ly = y - 4;
          c.drawFastHLine(8, ly, tx - 8 - 8, C_ACCENT);
          c.drawFastHLine(tx + tw + 8, ly, SCREEN_W - 8 - (tx + tw + 8), C_ACCENT);
          c.setTextSize(1);
          c.setTextColor(C_ACCENT);
          c.setCursor(tx, ty);
          c.print(lbl);
        }
        y -= DIV_EXTRA;
      }
    }
  }

  // Seen tracking: at the bottom everything is in view; otherwise anything
  // newer than the newest fully visible bubble is still unseen.
  if (trk) {
    if (_scroll <= 0) _unseen = 0;
    else if (first_seen_k >= 0 && first_seen_k < _unseen) _unseen = first_seen_k;
  }

  // ---- jump-to-newest pill, while scrolled up ----
  if (t && t->count > 0 && _scroll > 0) {
    char lbl[20];
    const int more = trk ? incomingInNewest(t, _unseen) : 0;
    if (more > 0) snprintf(lbl, sizeof(lbl), "v %d more", more);
    else strcpy(lbl, "v newest");
    const int pw = (int)strlen(lbl) * 6 + 16;
    const int ph = 16;
    const int px = SCREEN_W - 6 - pw;
    const int py = CHAT_BOT - 4 - ph;
    c.fillRoundRect(px, py, pw, ph, 8, C_ACCENT);
    c.setTextSize(1);
    c.setTextColor(C_BG);
    c.setCursor(px + 8, py + 4);
    c.print(lbl);
    _pill_on = true;
    _pill_x0 = px;
    _pill_y0 = py;
    _pill_x1 = px + pw;
    _pill_y1 = py + ph;
  }

  // ---- tab bar drawn LAST so messages can never cover it ----
  c.fillRect(0, STATUS_H + 1, SCREEN_W, TAB_H, C_BG);
  {
    c.setTextSize(1);
    // filter chip first (tap = next filter); filled while a filter is on
    const char* fl = FILTER_CHIP[_filter];
    int fw = (int)strlen(fl) * 6 + 10;
    if (fw < 30) fw = 30;                     // big enough for a finger
    const bool fon = _filter != CF_ALL;
    if (fon) c.fillRoundRect(2, STATUS_H + 2, fw, TAB_H - 3, 4, C_CYAN);
    else     c.drawRoundRect(2, STATUS_H + 2, fw, TAB_H - 3, 4, C_FG_FAINT);
    c.setTextColor(fon ? C_BG : C_FG_DIM);
    c.setCursor(2 + (fw - (int)strlen(fl) * 6) / 2, STATUS_H + 5);
    c.print(fl);
    _chip_x1 = 2 + fw;
    int tx = _chip_x1 + 4;
    for (int i = 0; i < _norder && tx < SCREEN_W - 20; i++) {
      DeckThread* tt = ui.store.thread(_order[i]);
      if (!tt) continue;

      char nm[48];
      Emo::fit(nm, sizeof(nm), ui.threadTitle(tt), 15 * 6);   // a contact's nickname, if set
      char label[52];
      snprintf(label, sizeof(label), "%s%s",
               tt->kind == TK_CHANNEL ? "#" : "", nm);

      const bool muted = ui.threadMuted(tt);   // #6
      const int w = Emo::width(label) + 12 + (muted ? 8 : 0);
      const bool selt = (i == _tab);

      if (selt) {
        c.fillRoundRect(tx, STATUS_H + 2, w, TAB_H - 3, 4, C_ACCENT_DK);
        c.drawRoundRect(tx, STATUS_H + 2, w, TAB_H - 3, 4, C_ACCENT);
      }
      c.setTextColor(selt ? C_FG : C_FG_DIM);
      c.setCursor(tx + 6, STATUS_H + 5);
      c.print(label);

      if (muted) {
        // small "off" mark: circle with a slash, after the name
        const int mx = tx + w - 9, my = STATUS_H + 8;
        c.drawCircle(mx, my, 3, C_FG_FAINT);
        c.drawLine(mx - 2, my + 2, mx + 2, my - 2, C_FG_FAINT);
      }
      if (tt->unread > 0 && !selt) {
        c.fillCircle(tx + w - 3, STATUS_H + 4, 3, muted ? C_FG_FAINT : C_RED);
      }
      tx += w + 4;
    }
  }
  c.drawFastHLine(0, CHAT_TOP - 1, SCREEN_W, C_FG_FAINT);

  // ---- compose bar ----
  c.fillRect(0, CHAT_BOT, SCREEN_W, INPUT_H, C_BG_RAISED);
  c.setTextSize(1);
  // emoji button at the right end (tap, or the $ key)
  // A plain grey outline face, so it reads as a button and not as a message
  {
    const int fx = EMO_BTN_X + 9, fy = CHAT_BOT + INPUT_H / 2;
    c.drawCircle(fx, fy, 7, C_FG_DIM);
    c.drawPixel(fx - 3, fy - 2, C_FG_DIM);
    c.drawPixel(fx + 3, fy - 2, C_FG_DIM);
    c.drawPixel(fx - 3, fy + 2, C_FG_DIM);              // smile: a shallow curve
    c.drawFastHLine(fx - 2, fy + 3, 5, C_FG_DIM);
    c.drawPixel(fx + 3, fy + 2, C_FG_DIM);
  }
  const int ts = txtRead();                // message box text size
  const int cty = CHAT_BOT + 7;            // top of the box's text (7 px pad)
  c.setTextSize(ts);

  c.setCursor(8, cty);
  // Room backlog: block compose hint while syncing
  bool room_sync = false;
  uint32_t sync_rem = 0;
  if (t && t->kind == TK_CONTACT && ui.mesh) {
    ContactInfo* live = ui.mesh->lookupContactByPubKey(t->pub_prefix, 6);
    if (live && live->type == ADV_TYPE_ROOM && ui.isRoomSyncing(live->id.pub_key)) {
      room_sync = true;
      sync_rem = ui.roomSyncRemainingMs(live->id.pub_key);
    }
  }
  if (room_sync) {
    if (ts > 2) c.setTextSize(2);          // keep the seconds on screen
    c.setTextColor(C_YELLOW);
    char hint[44];
    snprintf(hint, sizeof(hint), "Syncing room... %us",
             (unsigned)((sync_rem + 999) / 1000));
    c.print(hint);
  } else if (_clen == 0) {
    c.setTextColor(C_FG_FAINT);
    if (ts > 1)     // the long hints don't fit bigger text
      c.print(t && t->kind == TK_CHANNEL ? "Message" : "Type a message");
    else if (_pill_on)   // scrolled up: Enter / click jumps to the newest message
      c.print(t && t->kind == TK_CHANNEL
                  ? "Message  (click=newest)"
                  : "Type a message  (click=newest)");
    else
      c.print(t && t->kind == TK_CHANNEL
                  ? "Message  (click=quick msgs  /=menu)"
                  : "Type a message  (click=quick  /=menu)");
  } else {
    // bytes left for this chat (MeshCore limits are in bytes, see composeLimit;
    // an emoji takes 4)
    const int left = composeLimit() - _clen;
    char cnt[8];
    snprintf(cnt, sizeof(cnt), "%d", left);
    c.setTextSize(1);
    c.setTextColor(left <= 0 ? C_RED : left <= CNT_WARN ? C_YELLOW : C_FG_FAINT);
    c.setCursor(CNT_R - (int)strlen(cnt) * 6, cty + 4 * (ts - 1));
    c.print(cnt);
    LineEdit ed{_compose, (int)sizeof(_compose), _clen, _cur, _cview};
    ed.draw(c, CMP_X, cty, CMP_W, left < 0 ? C_RED : C_FG, C_ACCENT, C_FG_DIM, true, ts);
  }
  c.setTextSize(1);

  // Overlays handled by early-return above - do not paint them here
}

void ChatScreen::sendCompose() {
  DeckThread* t = cur();
  if (!t || _clen == 0) return;
  _compose[_clen] = 0;
  // too long for this chat (typed in a DM, then moved to a channel): say so
  // and keep the text, rather than let MeshCore cut it off or refuse it
  const int over = _clen - composeLimit();
  if (over > 0) {
    char msg[40];
    snprintf(msg, sizeof(msg), "Too long by %d byte%s", over, over == 1 ? "" : "s");
    ui.toast(msg, C_RED);
    ui.hw.chimeError();
    return;
  }
  bool ok;
  if (t->kind == TK_CHANNEL) ok = ui.sendChannel(t->channel_idx, _compose);
  else ok = ui.sendDM(t->pub_prefix, _compose);
  if (ok) {
    LineEdit{_compose, (int)sizeof(_compose), _clen, _cur, _cview}.clear();
    _scroll = 0;
    ui.hw.beep(1568, 40);
  }
}

// send one of the quick messages, then close the picker. Sent as it is, so
// a half-typed line in the message box stays there.
void ChatScreen::sendCanned(int i) {
  _canned = -1;
  DeckThread* t = cur();
  if (!t || i < 0 || i >= N_CANNED) return;
  char txt[QR_LEN];                        // QR_LEN is well inside every chat's limit
  StrHelper::strncpy(txt, QuickReplies::get(i), sizeof(txt));
  if (!txt[0]) return;
  const bool ok = t->kind == TK_CHANNEL ? ui.sendChannel(t->channel_idx, txt)
                                        : ui.sendDM(t->pub_prefix, txt);
  if (ok) {
    _scroll = 0;
    ui.hw.beep(1568, 40);
  }
}

void ChatScreen::clearCompose() {
  LineEdit{_compose, (int)sizeof(_compose), _clen, _cur, _cview}.clear();
  ui.toast("text cleared", C_FG_DIM);
}

bool ChatScreen::key(uint8_t k) {
  _ack_unseen = _unseen;   // user is here: what is on screen now has been seen
  // Add contact/channel confirm dialog
  if (_add_dlg != SHARE_NONE) {
    if (k == 0x0D || k == 'y' || k == 'Y' || k == 'a' || k == 'A' ||
        k == 'j' || k == 'J') {
      confirmAddShare();
      return true;
    }
    if (k == 0x1B || k == 0x08 || k == 0x7F || k == 'n' || k == 'N') {
      _add_dlg = SHARE_NONE;
      return true;
    }
    return true;  // swallow keys while dialog open
  }
  if (_overlay == OV_QEDIT) {
    LineEdit ed{_qedit, (int)sizeof(_qedit), _qlen, _qcur, _qview};
    if (k == 0x0D) { saveQuickEdit(); return true; }
    if (k == 0x1B) { _overlay = OV_NONE; _canned = _qe_slot + (cannedRows() - N_CANNED); return true; }
    if (k == 0x08 || k == 0x7F) {
      if (_qlen == 0) { _overlay = OV_NONE; _canned = _qe_slot + (cannedRows() - N_CANNED); return true; }
      ed.backspace();
      return true;
    }
    if (k == 0x04) { ed.clear(); return true; }   // Shift + $, as in the message box
    if (k >= 32 && k < 127) {
      const char ch = (char)k;
      if (!ed.insert(&ch, 1, QR_LEN - 1)) ui.toast("Quick message full", C_YELLOW);
    }
    return true;
  }
  if (_overlay == OV_EMOJI) {
    if (k == 0x0D) { emojiChoose(_emo_sel, false); return true; }
    if (k == ' ' && !_emo_react) { emojiChoose(_emo_sel, true); return true; }
    if (k == EMOJI_KEY2) {             // $ twice = a plain '$' in the message
      const bool react = _emo_react;
      closeEmoji();
      if (!react) { const char ch = '$'; insertCompose(&ch, 1, true); }
      return true;
    }
    if (k == 0x1B || k == 0x08 || k == 0x7F || k == '`' || k == EMOJI_KEY) closeEmoji();
    return true;
  }
  if (_overlay == OV_MSG_INFO) {
    if (k == 'e' || k == 'E') {
      if (infoCanReact()) openEmoji(true);
      else ui.toast(ui.threadIsRoom(cur()) ? "Reactions in rooms: not yet" : "Can't react to this message", C_YELLOW);
      return true;
    }
    if (k == 't' || k == 'T') { infoTrace(); return true; }
    if (k == 's' || k == 'S') { infoSave(); return true; }
    if (k == 'r' || k == 'R') {             // our failed message: resend; a received one: reply
      if (infoCanResend()) { infoResend(); return true; }
      DeckThread* t = cur();
      DeckMsg* m = t ? ui.store.msgAt(t, _info_idx) : nullptr;
      if (m && !(m->flags & MF_OUT)) { _overlay = OV_NONE; _scroll = 0; insertMention(_info_idx, true); }
      return true;
    }
    if (k == 'c' || k == 'C') { infoCopy(); return true; }
    if (k == 0x0D || k == 0x1B || k == 0x08 || k == 0x7F || k == '`') _overlay = OV_NONE;
    return true;                            // the typed line underneath stays untouched
  }
  if (_overlay == OV_DELETE) {
    if (k == 0x0D) { deleteCurrent(); return true; }
    if (k == 0x1B || k == 0x08 || k == 0x7F || k == '`') { _overlay = OV_NONE; return true; }
    return true;   // nothing else while asking
  }
  if (_overlay == OV_ACTIONS) {
    if (k == 0x0D) { runAction(_act_sel); return true; }
    if (k == 0x1B || k == 0x08 || k == 0x7F) { _overlay = OV_NONE; return true; }
    return true;
  }
  if (_overlay == OV_PICK_CONTACT) {
    if (k == 0x0D) {
      pickerChoose(_csel);
      return true;
    }
    if (k == 0x1B || k == 0x08 || k == 0x7F) {
      openActions();  // back to actions menu
      return true;
    }
    return true;
  }
  // canned quick-message picker open: digits pick, backspace/esc close
  if (_canned >= 0) {
    if (k >= '1' && k <= '0' + N_CANNED) { sendCanned(k - '1'); return true; }
    if (k == 0x0D) { pickCanned(_canned); return true; }
    if ((k == 'v' || k == 'V') && g_clip[0]) { pickCanned(0); return true; }
    if (k == 'e' || k == 'E') { openQuickEdit(_canned); return true; }
    _canned = -1;   // any other key closes the picker
    return true;
  }
  if (k == EMOJI_KEY || k == EMOJI_KEY2) { openEmoji(false); return true; }   // $ or Shift+Alt+E: emoji picker
  if (k == 0x0D) {
    if (_clen == 0 && _pill_on) { jumpNewest(); return true; }  // scrolled up -> newest
    if (_clen == 0) { _canned = 0; return true; }   // empty + enter -> quick messages
    sendCompose();
    return true;
  }
  // Shift + $ clears the whole typed line. Alt/Shift + Backspace can't be
  // used: the T-Deck keyboard chip sends a plain 0x08 for backspace no matter
  // which modifier is held. Shift + $ reaches us as 0x04 because the chip
  // "upper-cases" printable keys by subtracting 32 ('$' 0x24 -> 0x04).
  if (k == 0x04) {
    if (_clen > 0) clearCompose();
    return true;
  }
  if (k == 0x08 || k == 0x7F) {   // backspace OR delete (T-Deck sends 0x7F)
    if (_clen == 0) return false; // empty compose -> back
    LineEdit ed{_compose, (int)sizeof(_compose), _clen, _cur, _cview};
    // Auto-repeat / chunk delete (#16). The keyboard chip reports each key once
    // and can't signal "held", so instead sustained *fast* backspaces (held key
    // if the chip repeats, or just rapid taps) accelerate: the first few delete
    // single chars, then it switches to deleting a whole word per press. A
    // normal, paced backspace always deletes one char.
    uint32_t now = millis();
    if (now - _bs_last < 220) { if (_bs_run < 999) _bs_run++; }
    else _bs_run = 0;
    _bs_last = now;
    // Both work on the text before the cursor; at the very start nothing happens.
    if (_bs_run >= 3) ed.deleteWordBack();   // spaces, then the word
    else ed.backspace();                     // one character or emoji (all bytes of it)
    return true;
  }
  if (k == 0x09) { switchTab(1); return true; }   // tab key
  // '/' opens chat actions (keyboard without long-press)
  if (k == '/' && _clen == 0) { openActions(); return true; }
  if (k >= 32 && k < 127) {       // typed at the cursor; refused at the byte limit
    const char ch = (char)k;
    insertCompose(&ch, 1, true);
    return true;                  // (a full box must not turn space into "select")
  }
  return false;
}

bool ChatScreen::nav(NavEvent e) {
  _ack_unseen = _unseen;
  if (_add_dlg != SHARE_NONE) {
    if (e == NAV_SELECT) { confirmAddShare(); return true; }
    if (e == NAV_BACK || e == NAV_LEFT) { _add_dlg = SHARE_NONE; return true; }
    return true;
  }
  if (_overlay == OV_QEDIT) {
    LineEdit ed{_qedit, (int)sizeof(_qedit), _qlen, _qcur, _qview};
    if (e == NAV_LEFT)   { ed.left(); return true; }
    if (e == NAV_RIGHT)  { ed.right(); return true; }
    if (e == NAV_SELECT) { saveQuickEdit(); return true; }
    if (e == NAV_BACK)   { _overlay = OV_NONE; _canned = _qe_slot + (cannedRows() - N_CANNED); return true; }
    return true;
  }
  if (_overlay == OV_EMOJI) {
    switch (e) {
      case NAV_UP:     emojiMove(-EMO_COLS); return true;
      case NAV_DOWN:   emojiMove(EMO_COLS); return true;
      case NAV_LEFT:   emojiMove(-1); return true;
      case NAV_RIGHT:  emojiMove(1); return true;
      case NAV_SELECT: emojiChoose(_emo_sel, false); return true;
      case NAV_BACK:   closeEmoji(); return true;
      default: return true;
    }
  }
  if (_overlay == OV_MSG_INFO) {
    if (e == NAV_UP)   { infoStep(-1); return true; }   // older message
    if (e == NAV_DOWN) { infoStep(1);  return true; }   // newer message
    if (e == NAV_SELECT || e == NAV_BACK || e == NAV_LEFT) _overlay = OV_NONE;
    return true;
  }
  if (_overlay == OV_DELETE) {
    if (e == NAV_SELECT) { deleteCurrent(); return true; }
    if (e == NAV_BACK) { _overlay = OV_NONE; return true; }
    return true;
  }
  if (_overlay == OV_ACTIONS) {
    if (e == NAV_UP) { if (_act_sel > 0) _act_sel--; return true; }
    if (e == NAV_DOWN) { if (_act_sel < _nactions - 1) _act_sel++; return true; }
    if (e == NAV_SELECT) { runAction(_act_sel); return true; }
    if (e == NAV_BACK) { _overlay = OV_NONE; return true; }
    return true;
  }
  if (_overlay == OV_PICK_CONTACT) {
    if (e == NAV_UP) { if (_csel > 0) _csel--; return true; }
    if (e == NAV_DOWN) { if (_csel < _cn - 1) _csel++; return true; }
    if (e == NAV_SELECT) {
      pickerChoose(_csel);
      return true;
    }
    if (e == NAV_BACK) { openActions(); return true; }
    return true;
  }
  // canned quick-message picker navigation
  if (_canned >= 0) {
    switch (e) {
      case NAV_UP:    if (_canned > 0) _canned--; return true;
      case NAV_DOWN:  if (_canned < cannedRows() - 1) _canned++; return true;
      case NAV_SELECT: pickCanned(_canned); return true;
      case NAV_BACK:  _canned = -1; return true;
      default: return true;
    }
  }
  switch (e) {
    case NAV_UP:    _scroll += 24; return true;
    case NAV_DOWN:  _scroll -= 24; if (_scroll < 0) _scroll = 0; return true;
    // With text in the box, left/right move its cursor; with an empty box
    // they switch chats as before. Up/down always scroll the messages.
    case NAV_LEFT:
      if (_clen > 0) { LineEdit{_compose, (int)sizeof(_compose), _clen, _cur, _cview}.left(); return true; }
      switchTab(-1); return true;
    case NAV_RIGHT:
      if (_clen > 0) { LineEdit{_compose, (int)sizeof(_compose), _clen, _cur, _cview}.right(); return true; }
      switchTab(1); return true;
    case NAV_SELECT:
      if (_clen == 0 && _pill_on) { jumpNewest(); return true; }   // scrolled up -> newest
      if (_clen == 0) { _canned = 0; return true; }
      sendCompose(); return true;
    default: return false;
  }
}

bool ChatScreen::touch(const TouchEvent& e) {
  _ack_unseen = _unseen;
  if (_add_dlg != SHARE_NONE) {
    if (e.kind != TouchEvent::TAP) return true;
    // Dialog buttons: Add/Join left, Cancel right
    const int bw = 280, bh = 110;
    const int bx = (SCREEN_W - bw) / 2, by = (SCREEN_H - bh) / 2;
    if (e.y >= by + 72 && e.y <= by + 96) {
      if (e.x >= bx + 20 && e.x <= bx + 120) {
        confirmAddShare();
        return true;
      }
      if (e.x >= bx + 150 && e.x <= bx + 250) {
        _add_dlg = SHARE_NONE;
        return true;
      }
    }
    // Tap outside cancels
    if (e.x < bx || e.x > bx + bw || e.y < by || e.y > by + bh)
      _add_dlg = SHARE_NONE;
    return true;
  }

  // ---- quick message editor: a tap in the box moves the cursor ----
  if (_overlay == OV_QEDIT) {
    if (e.kind == TouchEvent::TAP && e.y >= QE_BOX_Y && e.y < QE_BOX_Y + QE_BOX_H)
      _qcur = LineEdit{_qedit, (int)sizeof(_qedit), _qlen, _qcur, _qview}.hit(QE_TEXT_X, e.x);
    return true;
  }

  // ---- emoji picker (layout must match drawEmojiPicker) ----
  if (_overlay == OV_EMOJI) {
    static int drag = 0;
    if (e.kind == TouchEvent::DRAG) {         // finger drag scrolls the grid by rows
      drag += e.dy;
      while (drag >= EMO_CELL)  { drag -= EMO_CELL; emojiMove(-EMO_COLS); }
      while (drag <= -EMO_CELL) { drag += EMO_CELL; emojiMove(EMO_COLS); }
      return true;
    }
    drag = 0;
    if (e.kind != TouchEvent::TAP) return true;
    if (e.y >= EMO_Y0 && e.y < EMO_Y0 + EMO_ROWS * EMO_CELL &&
        e.x >= EMO_X0 && e.x < EMO_X0 + EMO_COLS * EMO_CELL) {
      const int cell = (_emo_top + (e.y - EMO_Y0) / EMO_CELL) * EMO_COLS + (e.x - EMO_X0) / EMO_CELL;
      if (emojiAt(cell) >= 0 && cell < emojiCells()) {
        _emo_sel = cell;
        emojiChoose(cell, false);
      }
      return true;
    }
    closeEmoji();                             // tap outside the grid closes
    return true;
  }

  // ---- message info (layout must match drawMsgInfo) ----
  if (_overlay == OV_MSG_INFO) {
    if (e.kind == TouchEvent::RELEASE && millis() - _info_opened < 1500) return true;   // lift of the long-press
    if (e.kind != TouchEvent::TAP) return true;
    if (e.y >= MI_REACT_Y && e.y < MI_REACT_Y + MI_REACT_H && e.x >= MI_REACT_X && infoCanReact()) {
      openEmoji(true);
      return true;
    }
    ContactInfo ct;
    if (e.y >= MI_BTN_Y && e.x >= MI_BTN_X && e.x < MI_BTN_X + MI_BTN_W) {
      if (infoContact(ct) && ct.out_path_len != 0xFF) { infoTrace(); return true; }
      if (infoHeard(ct))   { infoSave(); return true; }   // the card then offers Trace
      if (infoCanResend()) { infoResend(); return true; }
    }
    _overlay = OV_NONE;                     // tap anywhere else closes
    return true;
  }
  // ---- delete confirmation: tap Delete or Cancel (layout = drawDeleteConfirm) ----
  if (_overlay == OV_DELETE) {
    if (e.kind != TouchEvent::TAP) return true;
    if (e.y >= DEL_BTN_Y && e.y < DEL_BTN_Y + DEL_BTN_H) {
      if (e.x >= DEL_BTN_X0 && e.x < DEL_BTN_X0 + DEL_BTN_W) deleteCurrent();
      else if (e.x >= DEL_BTN_X1 && e.x < DEL_BTN_X1 + DEL_BTN_W) _overlay = OV_NONE;
    }
    return true;
  }

  // ---- long-press actions menu (layout must match drawActionsMenu) ----
  if (_overlay == OV_ACTIONS) {
    if (e.kind == TouchEvent::LONG) return true;
    int n = _nactions > 0 ? _nactions : 3;
    const ActGeo g = actGeo(n);
    if (e.kind == TouchEvent::DRAG) {         // long menu: drag the rows
      if (g.vis >= n) return true;
      _act_drag += e.dy;
      while (_act_drag >= g.rh)  { _act_drag -= g.rh; if (_act_top > 0) _act_top--; }
      while (_act_drag <= -g.rh) { _act_drag += g.rh; if (_act_top < n - g.vis) _act_top++; }
      if (_act_sel < _act_top) _act_sel = _act_top;
      if (_act_sel >= _act_top + g.vis) _act_sel = _act_top + g.vis - 1;
      return true;
    }
    if (e.kind != TouchEvent::TAP) { _act_drag = 0; return true; }
    const int rh = g.rh, mw = g.mw, mh = g.mh, mx = g.mx, my = g.my;
    if (e.x >= mx && e.x < mx + mw && e.y >= my + 8 && e.y < my + 8 + g.vis * rh) {
      int i = _act_top + (e.y - (my + 8)) / rh;
      if (i >= 0 && i < n) { _act_sel = i; runAction(i); }
      return true;
    }
    // Tap outside menu box closes
    if (e.x < mx || e.x >= mx + mw || e.y < my || e.y >= my + mh)
      _overlay = OV_NONE;
    return true;
  }

  // ---- contact picker (layout must match drawContactPicker) ----
  if (_overlay == OV_PICK_CONTACT) {
    if (e.kind == TouchEvent::LONG) return true;
    if (e.kind == TouchEvent::DRAG) {
      // finger drag: positive dy = scroll list up (older), same as list feel
      if (e.dy > 6 && _csel > 0) _csel--;
      else if (e.dy < -6 && _csel < _cn - 1) _csel++;
      return true;
    }
    if (e.kind != TouchEvent::TAP) return true;
    const int rh = PICK_ROW;
    const int top = PICK_LIST_TOP;
    const int bot = PICK_LIST_BOT;
    int vis = (bot - top) / rh;
    if (vis < 1) vis = 1;
    if (e.y >= top && e.y < bot) {
      int r = _ctop + (e.y - top) / rh;
      if (r >= _ctop && r < _ctop + vis && r < _cn) {
        _csel = r;
        pickerChoose(_csel);
      }
      return true;
    }
    // Tap footer/status -> back to actions
    openActions();
    return true;
  }

  // Long-press a message: its info. Anywhere else: chat actions (as before).
  if (e.kind == TouchEvent::LONG) {
    for (int i = 0; i < _nhits; i++) {
      if (e.y >= _hits[i].y0 && e.y <= _hits[i].y1) {
        openMsgInfo(_hits[i].msg_idx);
        ui.hw.beep(1200, 20);
        return true;
      }
    }
    openActions();
    ui.hw.beep(1200, 20);
    return true;
  }

  if (e.kind == TouchEvent::DRAG) {
    _scroll += e.dy;
    if (_scroll < 0) _scroll = 0;
    return true;
  }
  if (e.kind == TouchEvent::TAP) {
    // emoji button in the message bar
    if (e.y >= CHAT_BOT && e.x >= EMO_BTN_X - 6) { openEmoji(false); return true; }
    // tab bar tap: cycle
    // (the filter chip at its left end: next filter)
    if (e.y < CHAT_TOP && e.y > STATUS_H) {
      if (e.x <= _chip_x1 + 3) cycleFilter();
      else switchTab(1);
      return true;
    }
    // jump-to-newest pill (a little slack around it for fingers)
    if (_pill_on && e.x >= _pill_x0 - 4 && e.x <= _pill_x1 + 4 &&
        e.y >= _pill_y0 - 4 && e.y < CHAT_BOT) {
      jumpNewest();
      return true;
    }
    // message box: a tap in the typed text puts the cursor there
    if (e.y >= CHAT_BOT) {
      if (_clen > 0) _cur = LineEdit{_compose, (int)sizeof(_compose), _clen, _cur, _cview}.hit(CMP_X, e.x, txtRead());
      return true;
    }
    // bubble tap: contact/channel share -> confirm; URL -> QR; else mention
    DeckThread* t = cur();
    if (!t) return true;
    for (int i = 0; i < _nhits; i++) {
      if (e.y >= _hits[i].y0 && e.y <= _hits[i].y1) {
        DeckMsg* m = ui.store.msgAt(t, _hits[i].msg_idx);
        if (!m) return true;
        // tap a Not delivered outgoing message to resend it (in place: the
        // same bubble goes back to Waiting)
        if ((m->flags & MF_OUT) && (m->flags & MF_FAILED)) {
          bool ok = t->kind == TK_CONTACT ? ui.resendDM(t, m) : ui.sendChannel(t->channel_idx, m->text);
          if (ok) ui.toast("Resending message", C_ACCENT);
          return true;
        }
        // Official meshcore:// contact or channel share links
        if (tryOfferContactShare(m->text))
          return true;
        if (tryOfferChannelShare(m->text))
          return true;
        // bare meshcore://channel URLs also handled above; http -> QR
        const char* url = strstr(m->text, "http");
        if (url) {
          char u[128];
          int n = 0;
          while (url[n] && url[n] != ' ' && url[n] != '\n' && n < 126) { u[n] = url[n]; n++; }
          u[n] = 0;
          ui.openQR(u);
          return true;
        }
        if (!(m->flags & MF_OUT) && m->sender[0]) insertMention(_hits[i].msg_idx, false);
        return true;
      }
    }
    return true;
  }
  return false;
}
