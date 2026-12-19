#include "AllScreens.h"
#include "Emoji.h"
#include "../MyMesh.h"
#include <helpers/AdvertDataHelpers.h>
#include <helpers/TxtDataHelpers.h>

// name line + status line; taller at Large / Huge text (28 at Normal)
static int rpRowH() { return 12 + 8 * txtList() + 8 * txtSub(); }
#define RP_ROW_H (rpRowH())
#define RP_TOP (STATUS_H + 4)
#define RP_FOOTER 28
#define RP_VIS ((SCREEN_H - RP_TOP - RP_FOOTER) / RP_ROW_H)

void RepeatersScreen::enter() {
  rebuild();
  // Only kick auto-login for rooms not already OK this session
  ui.tryAutoLoginRooms();
}

void RepeatersScreen::rebuild() {
  _n = 0;
  int n = ui.mesh->getNumContacts();
  for (int i = 0; i < n && _n < 24; i++) {
    ContactInfo ct;
    if (!ui.mesh->getContactByIdx(i, ct)) continue;
    if (ct.type != ADV_TYPE_REPEATER && ct.type != ADV_TYPE_ROOM) continue;
    memcpy(_prefixes[_n], ct.id.pub_key, 6);
    Emo::copy(_names[_n], sizeof(_names[_n]), ct.name);
    Emo::clean(_names[_n]);     // UTF-8 kept: the canvas draws emoji / accents
    _types[_n] = ct.type;
    _last_adv[_n] = ct.lastmod;
    _n++;
  }
  if (_sel >= _n) _sel = _n ? _n - 1 : 0;
}

ContactInfo* RepeatersScreen::selContact() {
  if (_sel >= _n) return nullptr;
  return ui.mesh->lookupContactByPubKey(_prefixes[_sel], 6);
}

bool RepeatersScreen::consoleIsFor(const uint8_t* prefix6) const {
  if (!prefix6 || !_console_bound) return false;
  return memcmp(_console_prefix, prefix6, 6) == 0;
}

void RepeatersScreen::ensureConsoleFor(const uint8_t* prefix6) {
  if (!prefix6) return;
  if (_console_bound && memcmp(_console_prefix, prefix6, 6) == 0) return;
  memcpy(_console_prefix, prefix6, 6);
  _console_bound = true;
  _cn = 0;  // new peer - don't mix prior console history
}

void RepeatersScreen::onCliResponse(const char* from, const char* text) {
  // Local UI lines (">") only while a console is open
  if (_mode != MODE_CONSOLE) return;
  addLine(from, text);
}

void RepeatersScreen::addLine(const char* from, const char* text) {
  if (_cn >= 14) {
    memmove(&_clines[0], &_clines[1], sizeof(CLine) * 13);
    _cn = 13;
  }
  StrHelper::strncpy(_clines[_cn].from, from, sizeof(_clines[_cn].from));
  StrHelper::strncpy(_clines[_cn].text, text, sizeof(_clines[_cn].text));
  sanitizeAscii(_clines[_cn].from);
  sanitizeAscii(_clines[_cn].text);
  _cn++;
}

void RepeatersScreen::onPeerLine(const uint8_t* prefix6, const char* from, const char* text) {
  // Admin tabs: a reply to an action, and keep the console history complete
  if (prefix6 && _admin_bound && memcmp(_admin_prefix, prefix6, 6) == 0 &&
      (_mode == MODE_ADMIN || _mode == MODE_CONSOLE))
    adminCliLine(text);
  if (_mode == MODE_ADMIN) {
    if (consoleIsFor(prefix6)) addLine(from, text);
    return;
  }
  // Only traffic for the peer whose console is open
  if (_mode != MODE_CONSOLE) return;
  if (!consoleIsFor(prefix6)) return;
  onCliResponse(from, text);
}

void RepeatersScreen::replaceWaitingLine(const char* from, const char* text) {
  if (_mode != MODE_CONSOLE) return;
  // Replace last "waiting for reply..." line so the console doesn't look stuck
  for (int i = _cn - 1; i >= 0; i--) {
    if (strstr(_clines[i].text, "waiting for reply") != nullptr) {
      StrHelper::strncpy(_clines[i].from, from, sizeof(_clines[i].from));
      StrHelper::strncpy(_clines[i].text, text, sizeof(_clines[i].text));
      sanitizeAscii(_clines[i].from);
      sanitizeAscii(_clines[i].text);
      return;
    }
  }
  onCliResponse(from, text);
}

void RepeatersScreen::onLoginFinished(const char* name, bool ok) {
  const bool was_waiting = _awaiting_login;
  _awaiting_login = false;
  if (_mode != MODE_CONSOLE) { _admin_after_login = false; return; }
  // "sys" = UITask's login timeout (no reply at all); only one login is
  // pending at a time, so if this console was waiting it was ours
  const bool timeout = name && strcmp(name, "sys") == 0;
  if (timeout && !was_waiting) return;
  // Only update if this login result is for the console's peer
  if (name && name[0] && !timeout && _sel < _n) {
    char nm[sizeof(_names[0])];
    Emo::copy(nm, sizeof(nm), name);
    Emo::clean(nm);                  // same as _names
    if (strcmp(_names[_sel], nm) != 0) return;
  }
  const bool to_admin = _admin_after_login;
  _admin_after_login = false;
  if (ok)
    replaceWaitingLine(name ? name : "sys", "LOGIN OK - session active");
  else if (timeout)
    replaceWaitingLine("sys", "LOGIN: no reply (timed out)");
  else
    replaceWaitingLine(name ? name : "sys", "LOGIN FAILED");
  // Repeater login started here: go straight to its Status tab
  if (ok && to_admin) openAdmin(TAB_STATUS);
}

void RepeatersScreen::openLogin() {
  ContactInfo* ct = selContact();
  if (!ct) return;
  ensureConsoleFor(ct->id.pub_key);
  _mode = MODE_LOGIN;
  _console_from_admin = false;
  _llen = 0;
  _line[0] = 0;
  _show_pwd = false;
  // Auto-login is rooms-only (repeaters: remember password, no boot login)
  _login_auto = (ct->type == ADV_TYPE_ROOM);
  // Prefill saved password
  if (const UITask::RoomCred* e = ui.findRoomCred(ct->id.pub_key)) {
    StrHelper::strncpy(_line, e->password, sizeof(_line));
    _llen = (int)strlen(_line);
    if (ct->type == ADV_TYPE_ROOM)
      _login_auto = e->auto_login != 0;
    else
      _login_auto = false;
  }
}

void RepeatersScreen::submitLogin() {
  ContactInfo* ct = selContact();
  if (!ct) { _mode = MODE_LIST; return; }
  _line[_llen] = 0;
  // Empty password is allowed (some rooms use blank).
  // Never request boot auto-login for repeaters.
  const bool want_auto = (ct->type == ADV_TYPE_ROOM) && _login_auto;
  if (ui.beginRoomLogin(*ct, _line, want_auto)) {
    // Leave password screen so user sees console / wait state (not silent stuck)
    ensureConsoleFor(ct->id.pub_key);
    _mode = MODE_CONSOLE;
    _awaiting_login = true;
    _admin_after_login = (ct->type == ADV_TYPE_REPEATER);
    onCliResponse(">", "login sent...");
    onCliResponse(">", "waiting for reply...");
    // If already connected, beginRoomLogin returns true without a wait
    if (ui.mesh && ui.mesh->isLoggedInto(ct->id.pub_key)) {
      _awaiting_login = false;
      _admin_after_login = false;
      onCliResponse(">", "already in session");
      if (ct->type == ADV_TYPE_REPEATER) openAdmin(TAB_STATUS);
    }
  } else {
    // beginRoomLogin already toasted (send fail / busy). Stay on login with
    // password preserved so user can edit and retry.
    onCliResponse(">", "login not sent - see toast");
  }
  // Keep typed password for retry on failure; only clear on success path
  if (_mode == MODE_CONSOLE) {
    _llen = 0;
    _line[0] = 0;
  }
}

void RepeatersScreen::openConsole() {
  if (!_n) return;
  ContactInfo* ct = selContact();
  if (ct) ensureConsoleFor(ct->id.pub_key);
  else if (_sel < _n) ensureConsoleFor(_prefixes[_sel]);
  _mode = MODE_CONSOLE;
  _console_from_admin = false;
  _llen = 0;
  _line[0] = 0;
}

void RepeatersScreen::toggleAuto() {
  ContactInfo* ct = selContact();
  if (!ct) return;
  if (ct->type != ADV_TYPE_ROOM) {
    ui.toast("Auto-login is for rooms only", C_YELLOW);
    return;
  }
  const UITask::RoomCred* e = ui.findRoomCred(ct->id.pub_key);
  if (!e) {
    ui.toast("Login once first to save", C_YELLOW);
    return;
  }
  bool next = !e->auto_login;
  if (!ui.setRoomAutoLogin(ct->id.pub_key, next)) {
    ui.toast("Auto-login is for rooms only", C_YELLOW);
    return;
  }
  char msg[40];
  snprintf(msg, sizeof(msg), "Auto-login %s", next ? "ON" : "OFF");
  ui.toast(msg, next ? C_GREEN : C_YELLOW);
}

void RepeatersScreen::draw() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  c.setTextSize(1);
  if (_mode == MODE_SCAN) { drawScan(); return; }
  if (_mode == MODE_ADMIN) { drawAdmin(); return; }

  // -- Login dialog ------------------------------------------
  if (_mode == MODE_LOGIN) {
    ContactInfo* ct = selContact();
    char title[40];
    snprintf(title, sizeof(title), "Login: %s", ct ? ct->name : "?");
    ui.drawStatusBar(title);

    c.setTextColor(C_FG_DIM);
    c.setCursor(12, STATUS_H + 16);
    c.print(ct && ct->type == ADV_TYPE_ROOM ? "Room password" : "Repeater password");

    // Password field
    c.fillRoundRect(10, STATUS_H + 36, SCREEN_W - 20, 28, 6, C_BG_RAISED);
    c.drawRoundRect(10, STATUS_H + 36, SCREEN_W - 20, 28, 6, C_ACCENT);
    c.setCursor(18, STATUS_H + 46);
    if (_llen == 0) {
      c.setTextColor(C_FG_FAINT);
      c.print(_show_pwd ? "(type password)" : "(type password, * hidden)");
    } else {
      c.setTextColor(C_FG);
      if (_show_pwd) {
        _line[_llen] = 0;
        c.print(_line);
      } else {
        for (int i = 0; i < _llen; i++) c.write('*');
      }
    }
    // caret
    int cx = 18 + (_llen * 6);
    c.fillRect(cx, STATUS_H + 44, 2, 12, C_ACCENT);

    // Auto-login toggle (rooms only)
    const bool is_room = ct && ct->type == ADV_TYPE_ROOM;
    c.setTextColor(C_FG_DIM);
    c.setCursor(12, STATUS_H + 80);
    c.print("After login");
    if (is_room) {
      c.setTextColor(_login_auto ? C_GREEN : C_FG_FAINT);
      c.setCursor(12, STATUS_H + 96);
      c.printf("[%c] Remember & auto-login on boot", _login_auto ? 'x' : ' ');
    } else {
      c.setTextColor(C_FG_FAINT);
      c.setCursor(12, STATUS_H + 96);
      c.print("Password saved for one-tap (no auto)");
    }

    c.setTextColor(C_FG_FAINT);
    c.setCursor(12, STATUS_H + 120);
    c.print("ENTER  login");
    c.setCursor(12, STATUS_H + 134);
    if (is_room)
      c.print("A/TAB  auto-login");
    else
      c.print("(auto-login: rooms only)");
    c.setCursor(12, STATUS_H + 148);
    c.printf("UP  %s password", _show_pwd ? "hide" : "show");
    c.setCursor(12, STATUS_H + 162);
    c.print("BACK  cancel");

    if (const UITask::RoomCred* e = ct ? ui.findRoomCred(ct->id.pub_key) : nullptr) {
      c.setTextColor(C_CYAN);
      c.setCursor(12, SCREEN_H - 16);
      c.print(e->password[0] ? "Saved password loaded" : "Saved (empty password)");
    }
    return;
  }

  // -- Console -----------------------------------------------
  if (_mode == MODE_CONSOLE) {
    char title[44];
    snprintf(title, sizeof(title), "%s", _sel < _n ? _names[_sel] : "?");
    ui.drawStatusBar(title);

    ContactInfo* ct = selContact();
    bool on = ct && (ui.mesh->isLoggedInto(ct->id.pub_key) ||
                     ui.roomSessionOk(ct->id.pub_key));
    bool syncing = ct && ui.isRoomSyncing(ct->id.pub_key);
    c.setTextColor(syncing ? C_YELLOW : (on ? C_GREEN : (_awaiting_login ? C_YELLOW : C_FG_FAINT)));
    c.setCursor(SCREEN_W - 56, 4);
    if (syncing) {
      uint32_t rem = ui.roomSyncRemainingMs(ct->id.pub_key);
      char chip[8];
      snprintf(chip, sizeof(chip), "syn%u", (unsigned)((rem + 999) / 1000));
      c.print(chip);
    } else {
      c.print(on ? "IN" : (_awaiting_login ? "wait" : "out"));
    }

    // Console log: long replies must wrap with real line advance or they
    // paint over the next message (GFX default wrap doesn't move our y).
    const int text_x = 4 + 11 * 6;
    const int text_max_w = SCREEN_W - text_x - 4;
    const int line_h = 10;
    const int log_bot = SCREEN_H - 22;
    c.setTextSize(1);
    c.setTextWrap(false);

    int y = STATUS_H + 6;
    for (int i = 0; i < _cn && y < log_bot; i++) {
      c.setTextColor(C_FG_FAINT);
      c.setCursor(4, y);
      c.print(_clines[i].from);

      // Wrap body text; first line aligns with "from", continuations indent
      const char* p = _clines[i].text;
      int body_y = y;
      const int max_chars = text_max_w / 6;
      if (max_chars < 1) {
        y += line_h;
        continue;
      }
      bool first = true;
      while (*p && body_y + line_h <= log_bot) {
        int n = 0;
        int last_space = -1;
        while (p[n] && n < max_chars) {
          if (p[n] == ' ') last_space = n;
          if (p[n] == '\n') { n++; break; }
          n++;
        }
        int take = n;
        if (p[n] && last_space > 8 && n >= max_chars)
          take = last_space + 1;  // break on word when possible
        if (take <= 0) take = 1;

        int print_n = take;
        if (print_n > 0 && p[print_n - 1] == '\n') print_n--;
        char buf[56];
        if (print_n >= (int)sizeof(buf)) print_n = (int)sizeof(buf) - 1;
        memcpy(buf, p, print_n);
        buf[print_n] = 0;

        c.setTextColor(C_TERM_RX);
        c.setCursor(text_x, body_y);
        c.print(buf);

        body_y += line_h;
        p += take;
        while (*p == ' ') p++;
        first = false;
        (void)first;
      }
      // Next log entry starts below the last wrapped line of this one
      y = body_y + 2;
    }

    c.fillRect(0, SCREEN_H - 20, SCREEN_W, 20, C_BG_RAISED);
    c.setCursor(6, SCREEN_H - 14);
    if (_llen == 0) {
      c.setTextColor(C_FG_FAINT);
      c.print("cmd  |  /l /s /a /n /c /r");
    } else {
      c.setTextColor(C_FG);
      _line[_llen] = 0;
      c.print(_line);
    }
    c.fillRect(6 + _llen * 6 + 1, SCREEN_H - 15, 2, 10, C_ACCENT);
    return;
  }

  // -- List --------------------------------------------------
  char title[40];
  snprintf(title, sizeof(title), "Repeaters & rooms (%d)", _n);
  ui.drawStatusBar(title);

  if (_n == 0) {
    c.setTextColor(C_FG_FAINT);
    c.setCursor(40, 110);
    c.print("No repeaters or rooms heard yet");
    c.setCursor(50, 126);
    c.print("Wait for adverts nearby");
    c.setCursor(22, 150);
    c.setTextColor(C_ACCENT);
    c.print("or press S to scan for repeaters");
    return;
  }
  if (_sel < _top) _top = _sel;
  if (_sel >= _top + RP_VIS) _top = _sel - RP_VIS + 1;

  for (int i = _top; i < _n && i < _top + RP_VIS; i++) {
    int y = RP_TOP + (i - _top) * RP_ROW_H;
    bool sel = i == _sel;
    if (sel) c.fillRoundRect(2, y, SCREEN_W - 4, RP_ROW_H - 2, 5, C_BG_RAISED);
    bool is_room = _types[i] == ADV_TYPE_ROOM;
    c.fillRect(2, y, 3, RP_ROW_H - 2, is_room ? C_PURPLE : C_ORANGE);

    // Leave room on the right for status chips (ON / AUTO / KEY)
    const int chip_w = 78;
    const int ls = txtList(), ss = txtSub();
    c.setTextColor(sel ? C_FG : C_FG_DIM);
    c.setCursor(12, y + 3);
    {
      char name[64];
      // UTF-8: emoji names draw; 21 letters at Normal, clear of the chips when big
      Emo::fit(name, sizeof(name), _names[i], ls == 1 ? 21 * 6 : SCREEN_W - 12 - chip_w - 6, ls);
      c.setTextSize(ls);
      c.print(name);
      c.setTextSize(1);
    }

    ContactInfo* live = ui.mesh->lookupContactByPubKey(_prefixes[i], 6);
    bool connected = live && ui.mesh->isLoggedInto(live->id.pub_key);
    bool sess_ok = ui.roomSessionOk(_prefixes[i]);
    const UITask::RoomCred* cred = ui.findRoomCred(_prefixes[i]);
    bool has_key = cred && (cred->password[0] || true);  // any saved cred
    has_key = (cred != nullptr);
    // AUTO chip only for rooms that opted into boot re-login
    bool auto_on = is_room && cred && cred->auto_login;
    char ago[8];
    ui.fmtAgo(ago, sizeof(ago), _last_adv[i]);

    // Two independent facts (ASCII only for GFX font):
    //   1) session now: IN vs out
    //   2) rooms: auto-login preference; repeaters: key saved only
    bool logged_in = connected || sess_ok;
    c.setTextColor(C_FG_FAINT);
    c.setCursor(12, y + 3 + 8 * ls + 4);         // y + 15 at Normal
    const char* kind = is_room ? "room" : "rpt";
    char st[48];
    if (logged_in && auto_on)
      snprintf(st, sizeof(st), "%s | LOGGED IN | auto on", kind);
    else if (logged_in && has_key)
      snprintf(st, sizeof(st), "%s | LOGGED IN | key", kind);
    else if (logged_in)
      snprintf(st, sizeof(st), "%s | LOGGED IN", kind);
    else if (auto_on)
      snprintf(st, sizeof(st), "%s | not in | auto on", kind);
    else if (has_key)
      snprintf(st, sizeof(st), "%s | not in | key saved", kind);
    else
      snprintf(st, sizeof(st), "%s | not in | last %s", kind, ago);
    if (ss > 1) {
      char sh[48];
      ellipsize(sh, (SCREEN_W - 12 - 6) / (6 * ss) + 1, st);
      c.setTextSize(ss);
      c.print(sh);
      c.setTextSize(1);
    } else {
      c.print(st);
    }

    // Chips (right -> left). Always show session chip; AUTO only for rooms.
    //   IN   = currently logged in (this boot / keep-alive)
    //   AUTO = room will re-login after reboot
    //   KEY  = password saved (one-tap); not auto for repeaters
    int cx = SCREEN_W - 6;
    if (auto_on) {
      const char* lab = "AUTO";
      int w = (int)strlen(lab) * 6 + 6;
      cx -= w;
      c.fillRoundRect(cx, y + 6, w - 2, 14, 3, C_BG);
      c.drawRoundRect(cx, y + 6, w - 2, 14, 3, C_CYAN);
      c.setTextColor(C_CYAN);
      c.setCursor(cx + 3, y + 9);
      c.print(lab);
      cx -= 3;
    } else if (has_key) {
      const char* lab = "KEY";
      int w = (int)strlen(lab) * 6 + 6;
      cx -= w;
      c.fillRoundRect(cx, y + 6, w - 2, 14, 3, C_BG);
      c.drawRoundRect(cx, y + 6, w - 2, 14, 3, C_YELLOW);
      c.setTextColor(C_YELLOW);
      c.setCursor(cx + 3, y + 9);
      c.print(lab);
      cx -= 3;
    }
    // Session chip always present so IN vs out is never ambiguous
    {
      const char* lab = logged_in ? "IN" : "out";
      uint16_t col = logged_in ? C_GREEN : C_FG_FAINT;
      int w = (int)strlen(lab) * 6 + 6;
      cx -= w;
      c.fillRoundRect(cx, y + 6, w - 2, 14, 3, C_BG);
      c.drawRoundRect(cx, y + 6, w - 2, 14, 3, col);
      c.setTextColor(col);
      c.setCursor(cx + 3, y + 9);
      c.print(lab);
    }
  }

  c.setTextColor(C_FG_FAINT);
  c.setCursor(4, SCREEN_H - 24);
  c.print("IN=session  AUTO=rooms only  R=resync");
  c.setCursor(4, SCREEN_H - 12);
  c.print("ENTER open  L login  A auto  C console  S scan");
}

void RepeatersScreen::resyncSelected(bool full_history) {
  ContactInfo* ct = selContact();
  if (!ct) return;
  if (ct->type != ADV_TYPE_ROOM) {
    ui.toast("Resync is for rooms only", C_YELLOW);
    return;
  }
  if (!ui.findRoomCred(ct->id.pub_key)) {
    ui.toast("Login once first (save password)", C_YELLOW);
    openLogin();
    return;
  }
  ensureConsoleFor(ct->id.pub_key);
  _mode = MODE_CONSOLE;
  _awaiting_login = true;
  onCliResponse(">", full_history ? "resync full backlog..." : "re-login...");
  onCliResponse(">", "waiting for reply...");
  if (!ui.resyncRoom(*ct, full_history)) {
    _awaiting_login = false;
    onCliResponse(">", "resync failed");
  }
}

void RepeatersScreen::sendLine() {
  ContactInfo* ct = selContact();
  if (!ct || _llen == 0) { _llen = 0; return; }
  _line[_llen] = 0;

  // Local slash commands - typed as /l, /s, ... then ENTER so bare letters
  // can start normal words (e.g. "set", "advert", "clock").
  if (_line[0] == '/') {
    const char* p = _line + 1;
    while (*p == ' ') p++;
    char tok[16];
    int ti = 0;
    while (*p && *p != ' ' && ti < (int)sizeof(tok) - 1) {
      char ch = *p++;
      if (ch >= 'A' && ch <= 'Z') ch = (char)(ch + 32);
      tok[ti++] = ch;
    }
    tok[ti] = 0;

    if (tok[0] == 0) { _llen = 0; _line[0] = 0; return; }

    // UI-only actions (not sent to the node)
    if (strcmp(tok, "l") == 0 || strcmp(tok, "login") == 0) {
      onCliResponse(">", "/login");
      _llen = 0; _line[0] = 0;
      openLogin();
      return;
    }
    if (strcmp(tok, "r") == 0 || strcmp(tok, "resync") == 0) {
      onCliResponse(">", "/resync");
      _llen = 0; _line[0] = 0;
      resyncSelected(true);
      return;
    }

    // Expand short forms into the remote CLI command, then send
    const char* expand = nullptr;
    if (strcmp(tok, "s") == 0 || strcmp(tok, "stats") == 0) expand = "stats";
    else if (strcmp(tok, "a") == 0 || strcmp(tok, "advert") == 0) expand = "advert";
    else if (strcmp(tok, "c") == 0 || strcmp(tok, "clock") == 0) expand = "clock sync";
    else if (strcmp(tok, "n") == 0 || strcmp(tok, "neighbors") == 0) expand = "neighbors";

    if (expand) {
      StrHelper::strncpy(_line, expand, sizeof(_line));
      _llen = (int)strlen(_line);
    }
    // Unknown /cmd is left as-is and sent to the node
  }

  // Room backlog sync: any TX to the room contends with stop-and-wait push ACKs
  if (!ui.allowSendToContact(*ct, true)) return;
  uint32_t est_timeout;
  // Unique timestamp: the repeater drops a command older than our last
  // request to it (e.g. an admin-tab status request sent this second).
  int res = ui.mesh->sendCommandData(*ct, ui.mesh->getRTCClock()->getCurrentTimeUnique(), 0, _line, est_timeout);
  if (res == MSG_SEND_FAILED) ui.toast("Send failed", C_RED);
  else {
    onCliResponse(">", _line);
    ui.termLog(C_TERM_TX, "[cmd->%s] %s", ct->name, _line);
  }
  _llen = 0;
  _line[0] = 0;
}

bool RepeatersScreen::key(uint8_t k) {
  // -- Login dialog --
  if (_mode == MODE_LOGIN) {
    if (k == 0x0D) { submitLogin(); return true; }
    if (k == 0x08 || k == 0x7F) {
      if (_llen > 0) { _llen--; return true; }
      _mode = MODE_LIST;
      return true;
    }
    if (k == 0x1B) { _mode = MODE_LIST; _llen = 0; return true; }
    if (k == 'a' || k == 'A') {
      // Rooms only: toggle auto-login when password line empty
      ContactInfo* ct = selContact();
      if (_llen == 0 && ct && ct->type == ADV_TYPE_ROOM) {
        _login_auto = !_login_auto;
        return true;
      }
    }
    // Toggle auto with tab when typing (rooms only; tab rarely in passwords)
    if (k == 0x09) {
      ContactInfo* ct = selContact();
      if (ct && ct->type == ADV_TYPE_ROOM) {
        _login_auto = !_login_auto;
        return true;
      }
    }
    // All printable chars (including '.') go into the password.
    // Show/hide uses trackball UP/DOWN - see nav().
    if (k >= 32 && k < 127 && _llen < 15) {  // MeshCore max 15
      _line[_llen++] = k;
      return true;
    }
    return false;
  }

  // -- Console --
  // No bare-letter shortcuts here - letters type into the command line.
  // Shortcuts are slash commands: /l /s /a /n /c /r then ENTER (see sendLine).
  if (_mode == MODE_CONSOLE) {
    if (k == 0x0D) { sendLine(); return true; }
    if (k == 0x08 || k == 0x7F) {
      if (_llen > 0) { _llen--; return true; }
      _mode = _console_from_admin ? MODE_ADMIN : MODE_LIST;
      _console_from_admin = false;
      return true;
    }
    if (k >= 32 && k < 127 && _llen < (int)sizeof(_line) - 2) {
      _line[_llen++] = k;
      return true;
    }
    return false;
  }

  if (_mode == MODE_SCAN) return scanKey(k);
  if (_mode == MODE_ADMIN) return adminKey(k);

  // -- List --
  if (k == 's' || k == 'S') { startScan(); return true; }
  if (!_n) return false;
  if (k == 0x0D || k == ' ') {
    ContactInfo* ct = selContact();
    if (!ct) return true;
    bool on = ui.mesh && ui.mesh->isLoggedInto(ct->id.pub_key);
    const UITask::RoomCred* e = ui.findRoomCred(ct->id.pub_key);
    if (on) {
      if (ct->type == ADV_TYPE_REPEATER) openAdmin(TAB_STATUS);
      else openConsole();
    } else if (e) {
      // One-tap re-login with saved cred (blank password rooms included).
      // Boot auto-login only for rooms - repeaters keep the password only.
      const bool want_auto = (ct->type == ADV_TYPE_ROOM) && e->auto_login;
      if (ui.beginRoomLogin(*ct, e->password, want_auto)) {
        ensureConsoleFor(ct->id.pub_key);
        _mode = MODE_CONSOLE;
        _console_from_admin = false;
        _awaiting_login = true;
        _admin_after_login = (ct->type == ADV_TYPE_REPEATER);
        onCliResponse(">", "re-login with saved password...");
        onCliResponse(">", "waiting for reply...");
        if (ui.mesh && ui.mesh->isLoggedInto(ct->id.pub_key)) {
          _awaiting_login = false;
          _admin_after_login = false;
          onCliResponse(">", "already in session");
        }
      } else {
        // Send blocked - open password UI so user can force a manual attempt
        openLogin();
      }
    } else {
      openLogin();
    }
    return true;
  }
  if (k == 'l' || k == 'L') { openLogin(); return true; }
  if (k == 'r' || k == 'R') { resyncSelected(true); return true; }
  if (k == 'a' || k == 'A') { toggleAuto(); return true; }
  if (k == 'c' || k == 'C') { openConsole(); return true; }
  if (k == 'f' || k == 'F') {
    ContactInfo* ct = selContact();
    if (ct && ui.findRoomCred(ct->id.pub_key)) {
      ui.forgetRoomCred(ct->id.pub_key);
      ui.toast("Password forgotten", C_YELLOW);
    }
    return true;
  }
  return false;
}

bool RepeatersScreen::nav(NavEvent e) {
  if (_mode == MODE_LOGIN) {
    if (e == NAV_SELECT) { submitLogin(); return true; }
    if (e == NAV_BACK) { _mode = MODE_LIST; _llen = 0; return true; }
    // Trackball up/down: show/hide password (never steals printable keys)
    if (e == NAV_UP || e == NAV_DOWN) {
      _show_pwd = !_show_pwd;
      return true;
    }
    if (e == NAV_LEFT || e == NAV_RIGHT) {
      ContactInfo* ct = selContact();
      if (ct && ct->type == ADV_TYPE_ROOM) {
        _login_auto = !_login_auto;
        return true;
      }
      return true;
    }
    return false;
  }
  if (_mode == MODE_CONSOLE) {
    if (e == NAV_SELECT) { sendLine(); return true; }
    if (e == NAV_BACK) {
      _mode = _console_from_admin ? MODE_ADMIN : MODE_LIST;
      _console_from_admin = false;
      _llen = 0;
      return true;
    }
    return false;
  }
  if (_mode == MODE_ADMIN) return adminNav(e);
  if (_mode == MODE_SCAN) {
    switch (e) {
      case NAV_UP:     if (_hsel > 0) _hsel--; return true;
      case NAV_DOWN:   if (_hsel < _nh - 1) _hsel++; return true;
      case NAV_SELECT: openHit(); return true;
      case NAV_BACK:   _mode = MODE_LIST; return true;
      default: return false;
    }
  }
  switch (e) {
    case NAV_UP:   if (_sel > 0) _sel--; return true;
    case NAV_DOWN: if (_sel < _n - 1) _sel++; return true;
    case NAV_SELECT: return key(0x0D);
    default: return false;
  }
}

// ---------------------------------------------------------------- repeater scan
//
// S sends one zero-hop discover request. Every repeater in direct range answers
// with its key and the SNR it heard us at; we add the SNR we heard its answer
// at. Repeaters answer at most 4 requests per 2 minutes (from anyone), so scans
// are spaced 30 s apart here.

#define SCAN_GAP_MS    30000UL   // min time between scans
#define SCAN_LISTEN_MS 15000UL   // show "listening" this long (answers are delayed at random)
#define SC_TOP   (STATUS_H + 32)
#define SC_ROW_H 28
#define SC_VIS   ((SCREEN_H - SC_TOP - 28) / SC_ROW_H)

static int8_t minSnr(const int8_t a, const int8_t b) { return a < b ? a : b; }

// Colour and bars by quality: green >= 5 dB, yellow 0..5, orange down to -7, red below
static uint16_t snrColor(int8_t snr4) {
  if (snr4 >= 20) return C_GREEN;
  if (snr4 >= 0) return C_YELLOW;
  if (snr4 >= -28) return C_ORANGE;
  return C_RED;
}
static int snrBars(int8_t snr4) {
  if (snr4 >= 20) return 4;
  if (snr4 >= 0) return 3;
  if (snr4 >= -28) return 2;
  return 1;
}

static void drawSnr(GFXcanvas16& c, int x, int y, int8_t snr4) {
  uint16_t col = snrColor(snr4);
  int bars = snrBars(snr4);
  for (int b = 0; b < 4; b++) {
    int h = 3 + b * 2;
    c.fillRect(x + b * 4, y + 9 - h, 3, h, b < bars ? col : C_FG_FAINT);
  }
  char v[10];
  int t = snr4 * 10 / 4;                        // tenths of a dB
  snprintf(v, sizeof(v), "%c%d.%d", t < 0 ? '-' : '+', abs(t) / 10, abs(t) % 10);
  c.setTextColor(col);
  c.setCursor(x + 20, y + 2);
  c.print(v);
}

void RepeatersScreen::nameHit(ScanHit& h) {
  ContactInfo* ct = ui.mesh->lookupContactByPubKey(h.prefix, 6);
  if (ct) {
    StrHelper::strncpy(h.name, ct->name, sizeof(h.name));
    sanitizeAscii(h.name);
    h.kind = HIT_CONTACT;
    return;
  }
  for (int i = 0; i < ui.heardCount(); i++) {
    const HeardEntry* e = ui.heardAt(i);
    if (e && memcmp(e->prefix, h.prefix, 6) == 0) {
      StrHelper::strncpy(h.name, e->name, sizeof(h.name));
      sanitizeAscii(h.name);
      h.kind = HIT_HEARD;
      return;
    }
  }
  // never seen: show the key prefix until an advert names it
  snprintf(h.name, sizeof(h.name), "%02x%02x%02x%02x", h.prefix[0], h.prefix[1], h.prefix[2], h.prefix[3]);
  h.kind = HIT_NEW;
}

void RepeatersScreen::startScan() {
  uint32_t now = millis();
  if (_scan_ms && now - _scan_ms < SCAN_GAP_MS) {
    _mode = MODE_SCAN;                          // show the last results
    char msg[40];
    snprintf(msg, sizeof(msg), "Next scan allowed in %lus",
             (unsigned long)((SCAN_GAP_MS - (now - _scan_ms) + 999) / 1000));
    ui.toast(msg, C_YELLOW);
    return;
  }
  uint32_t tag = ui.mesh ? ui.mesh->sendRepeaterScan() : 0;
  if (!tag) { ui.toast("Scan not sent (radio busy)", C_RED); return; }
  _scan_tag = tag;
  _scan_ms = now ? now : 1;
  _nh = 0; _hsel = 0; _htop = 0;
  _mode = MODE_SCAN;
}

bool RepeatersScreen::onScanReply(const uint8_t* pub_key, int8_t snr_in4, int8_t snr_out4, uint32_t tag) {
  if (_scan_tag == 0 || tag != _scan_tag) return false;
  int at = -1;
  for (int i = 0; i < _nh; i++) if (memcmp(_hits[i].prefix, pub_key, 6) == 0) { at = i; break; }
  ScanHit h;
  if (at >= 0) {                                // same repeater again: keep the newest numbers
    h = _hits[at];
    for (int i = at; i < _nh - 1; i++) _hits[i] = _hits[i + 1];
    _nh--;
  } else {
    if (_nh >= (int)(sizeof(_hits) / sizeof(_hits[0]))) return false;
    memcpy(h.prefix, pub_key, 6);
    nameHit(h);
  }
  h.snr_in4 = snr_in4;
  h.snr_out4 = snr_out4;
  // keep the list best-first, by the weaker of the two directions
  int pos = _nh;
  while (pos > 0 && minSnr(_hits[pos - 1].snr_in4, _hits[pos - 1].snr_out4) < minSnr(h.snr_in4, h.snr_out4)) {
    _hits[pos] = _hits[pos - 1];
    pos--;
  }
  _hits[pos] = h;
  _nh++;
  return true;
}

void RepeatersScreen::tick1s() {
  if (_mode == MODE_ADMIN || _cli_act >= 0 || _st_tag || _nb_tag) adminTick();
  if (_mode != MODE_SCAN) return;
  // a New one may have advertised since; pick up its name
  for (int i = 0; i < _nh; i++) if (_hits[i].kind != HIT_CONTACT) nameHit(_hits[i]);
  ui.requestDraw();                             // listening / cooldown countdown
}

void RepeatersScreen::openHit() {
  if (_hsel >= _nh) return;
  const ScanHit& h = _hits[_hsel];
  if (h.kind != HIT_CONTACT) {
    ui.toast(h.kind == HIT_HEARD ? "Heard, but not in Contacts" : "Not in Contacts yet", C_YELLOW);
    return;
  }
  rebuild();
  for (int i = 0; i < _n; i++) {
    if (memcmp(_prefixes[i], h.prefix, 6) == 0) {
      _sel = i;
      _mode = MODE_LIST;
      key(0x0D);                                // same as Enter on the list: login / console
      return;
    }
  }
}

bool RepeatersScreen::scanKey(uint8_t k) {
  if (k == 's' || k == 'S') { startScan(); return true; }
  if (k == 0x0D || k == ' ') { openHit(); return true; }
  if (k == 0x08 || k == 0x7F || k == 0x1B || k == '`') { _mode = MODE_LIST; return true; }
  return false;
}

void RepeatersScreen::drawScan() {
  GFXcanvas16& c = ui.cv();
  ui.drawStatusBar("Repeater scan");
  uint32_t age = millis() - _scan_ms;

  c.setCursor(6, STATUS_H + 4);
  if (age < SCAN_LISTEN_MS) {
    c.setTextColor(C_CYAN);
    c.printf("Scanning... %d answered, listening %lus", _nh,
             (unsigned long)((SCAN_LISTEN_MS - age + 999) / 1000));
  } else {
    c.setTextColor(C_FG_DIM);
    if (_nh) c.printf("Zero-hop scan - %d answered", _nh);
    else c.print("No repeaters answered");
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, STATUS_H + 18);
  c.print("REPEATER");
  c.setCursor(178, STATUS_H + 18);
  c.print("HEARS YOU");
  c.setCursor(254, STATUS_H + 18);
  c.print("YOU HEAR");

  if (_hsel >= _nh) _hsel = _nh ? _nh - 1 : 0;
  if (_hsel < _htop) _htop = _hsel;
  if (_hsel >= _htop + SC_VIS) _htop = _hsel - SC_VIS + 1;
  for (int i = _htop; i < _nh && i < _htop + SC_VIS; i++) {
    const ScanHit& h = _hits[i];
    int y = SC_TOP + (i - _htop) * SC_ROW_H;
    bool sel = i == _hsel;
    if (sel) c.fillRoundRect(2, y, SCREEN_W - 4, SC_ROW_H - 2, 5, C_BG_RAISED);
    char name[27];
    ellipsize(name, sizeof(name), h.name);
    c.setTextColor(sel ? C_FG : C_FG_DIM);
    c.setCursor(8, y + 3);
    c.print(name);
    static const char* const KIND[] = { "Contact", "Heard", "New" };
    const uint16_t KCOL[] = { C_GREEN, C_CYAN, C_YELLOW };
    c.setTextColor(KCOL[h.kind]);
    c.setCursor(8, y + 15);
    c.print(KIND[h.kind]);
    drawSnr(c, 178, y + 3, h.snr_in4);
    drawSnr(c, 254, y + 3, h.snr_out4);
  }

  c.setTextColor(C_FG_FAINT);
  c.setCursor(4, SCREEN_H - 24);
  if (age < SCAN_GAP_MS)
    c.printf("Direct range only. Next scan in %lus", (unsigned long)((SCAN_GAP_MS - age + 999) / 1000));
  else
    c.print("Only repeaters in direct range answer.");
  c.setCursor(4, SCREEN_H - 12);
  c.print("ENTER open  S scan  BACK list   SNR in dB");
}

// ---------------------------------------------------------------- repeater admin
//
// After logging in to a repeater, ENTER opens these tabs instead of only the
// console:
//   Status      the repeater's stats (the same status request the phone app
//               sends; guests may ask too): battery, uptime, clock, noise
//               floor, last RSSI/SNR, packets, airtime, queue.
//   Neighbours  the repeaters it hears, strongest first, with SNR and age.
//   Actions     common CLI commands (advert, clock sync, clock, reboot); the
//               ones that change something need a second ENTER.
//   Console     the console as before.
// Requests go out only when the user asks (or on first opening a tab), never
// on a timer, so this costs no airtime while the screen just sits there.

#define AD_TAB_Y          (STATUS_H + 16)
#define AD_TAB_H          14
#define AD_TOP            (AD_TAB_Y + AD_TAB_H + 8)
#define AD_ROW_H          14
#define AD_TIMEOUT_MIN_MS 15000UL
#define AD_TIMEOUT_MAX_MS 60000UL
#define AD_CONFIRM_MS     6000UL      // second ENTER must come within this
#define AD_STALE_MS       60000UL     // reopening a tab asks again after this
#define AD_CLOCK_SET      1700000000UL
#define NB_PAGE           10          // 10 x 11 bytes fits the repeater's reply buffer
#define NB_TOP            (AD_TOP + 24)
#define NB_ROW_H          14
#define NB_VIS            10

// Neighbours request (MeshCore simple_repeater): type, version 0, count,
// offset (2 bytes), order (2 = strongest first), key prefix length, 4 random
// bytes. Reply: total (2), count (2), then per entry: key prefix, seconds
// since heard (4), SNR x4 (1).
#define RPT_REQ_GET_NEIGHBOURS 0x06

static const char* const TAB_NAME[] = { "Status", "Neighbours", "Actions", "Console" };

struct AdminAction { const char* label; const char* cmd; const char* desc; bool confirm; };
static const AdminAction ACTIONS[] = {
  { "Send advert", "advert",     "it floods its advert now",    true  },
  { "Sync clock",  "clock sync", "set its clock to ours",       true  },
  { "Check clock", "clock",      "ask what time it has",        false },
  { "Reboot",      "reboot",     "restart it (off air a bit)",  true  },
  { "Console",     nullptr,      "type any command",            false },
};
static const int N_ACTIONS = (int)(sizeof(ACTIONS) / sizeof(ACTIONS[0]));
#define ACT_SYNC   1
#define ACT_REBOOT 3

static uint16_t rd16(const uint8_t* p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }

static uint32_t replyTimeout(uint32_t est) {
  uint32_t t = est * 2;                         // there and back
  if (t < AD_TIMEOUT_MIN_MS) t = AD_TIMEOUT_MIN_MS;
  if (t > AD_TIMEOUT_MAX_MS) t = AD_TIMEOUT_MAX_MS;
  return t;
}

static void fmtDur(char* out, size_t sz, uint32_t s) {
  if (s < 60) snprintf(out, sz, "%lus", (unsigned long)s);
  else if (s < 3600) snprintf(out, sz, "%lum", (unsigned long)(s / 60));
  else if (s < 86400) snprintf(out, sz, "%luh %lum", (unsigned long)(s / 3600), (unsigned long)((s % 3600) / 60));
  else snprintf(out, sz, "%lud %luh", (unsigned long)(s / 86400), (unsigned long)((s % 86400) / 3600));
}

static void fmtAgoShort(char* out, size_t sz, uint32_t s) {
  if (s < 60) snprintf(out, sz, "%lus ago", (unsigned long)s);
  else if (s < 3600) snprintf(out, sz, "%lum ago", (unsigned long)(s / 60));
  else if (s < 86400) snprintf(out, sz, "%luh ago", (unsigned long)(s / 3600));
  else snprintf(out, sz, "%lud ago", (unsigned long)(s / 86400));
}

// days since 1970-01-01 for a calendar date (proleptic Gregorian)
static int32_t daysFromCivil(int y, int m, int d) {
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const int yoe = y - era * 400;
  const int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + doe - 719468;
}

static int tabX(int t) {
  int x = 6;
  for (int i = 0; i < t; i++) x += (int)strlen(TAB_NAME[i]) * 6 + 16;
  return x;
}
static int tabW(int t) { return (int)strlen(TAB_NAME[t]) * 6 + 10; }

ContactInfo* RepeatersScreen::adminContact() {
  if (!_admin_bound || !ui.mesh) return nullptr;
  return ui.mesh->lookupContactByPubKey(_admin_prefix, 6);
}

void RepeatersScreen::openAdmin(uint8_t tab) {
  if (_sel >= _n) return;
  const uint8_t* p = _prefixes[_sel];
  if (!_admin_bound || memcmp(_admin_prefix, p, 6) != 0) {
    // another repeater: drop the last one's numbers and pending requests
    memcpy(_admin_prefix, p, 6);
    _admin_bound = true;
    _st_valid = false; _st_tag = 0; _st_sent_ms = 0; _st_late = false; _st_err[0] = 0;
    _nb_valid = false; _nb_tag = 0; _nb_sent_ms = 0; _nb_late = false; _nb_err[0] = 0;
    _nbn = 0; _nb_total = 0; _nbsel = 0; _nbtop = 0;
    _cli_act = -1; _act_reply[0] = 0; _asel = 0;
    _clk_their = _clk_our = 0;
  }
  ensureConsoleFor(p);
  _aconfirm = -1;
  _console_from_admin = false;
  _mode = MODE_ADMIN;
  adminTab(tab);
}

void RepeatersScreen::adminTab(uint8_t tab) {
  _aconfirm = -1;
  if (tab == TAB_CONSOLE) {
    // the console sends to the selected row: point it at this repeater
    for (int i = 0; i < _n; i++)
      if (memcmp(_prefixes[i], _admin_prefix, 6) == 0) { _sel = i; break; }
    ensureConsoleFor(_admin_prefix);
    _mode = MODE_CONSOLE;
    _console_from_admin = true;
    _llen = 0;
    _line[0] = 0;
    return;
  }
  if (tab >= TAB_COUNT) return;
  _tab = tab;
  // First look (or a while since the last ask): ask once. Never on a timer.
  const uint32_t now = millis();
  if (tab == TAB_STATUS && (!_st_tag || _st_late) &&
      (_st_sent_ms == 0 || now - _st_sent_ms > AD_STALE_MS))
    requestStatus();
  if (tab == TAB_NEIGH && (!_nb_tag || _nb_late) &&
      (_nb_sent_ms == 0 || now - _nb_sent_ms > AD_STALE_MS))
    requestNeighbours(false);
}

void RepeatersScreen::requestStatus() {
  if (_st_tag && !_st_late) { ui.toast("Still waiting for its reply", C_YELLOW); return; }
  ContactInfo* ct = adminContact();
  if (!ct) { snprintf(_st_err, sizeof(_st_err), "Repeater is not in Contacts"); return; }
  if (!ui.allowSendToContact(*ct, true)) return;
  uint8_t req = REQ_TYPE_GET_STATUS;
  uint32_t est = 0;
  uint32_t tag = ui.mesh->sendAdminRequest(*ct, &req, 1, est);
  _st_sent_ms = millis() | 1;
  _st_late = false;
  if (!tag) {
    _st_tag = 0;
    snprintf(_st_err, sizeof(_st_err), "Not sent (radio busy) - ENTER to retry");
    return;
  }
  _st_tag = tag;
  _st_timeout_ms = replyTimeout(est);
  _st_err[0] = 0;
}

void RepeatersScreen::requestNeighbours(bool more) {
  if (_nb_tag && !_nb_late) { ui.toast("Still waiting for its reply", C_YELLOW); return; }
  if (more && (!_nb_valid || _nbn >= _nb_total || _nbn >= NB_MAX)) {
    ui.toast(_nbn >= NB_MAX ? "List is full" : "No more to load", C_FG_DIM);
    return;
  }
  ContactInfo* ct = adminContact();
  if (!ct) { snprintf(_nb_err, sizeof(_nb_err), "Repeater is not in Contacts"); return; }
  if (!ui.allowSendToContact(*ct, true)) return;
  const int off = more ? _nbn : 0;
  int cnt = NB_MAX - off;
  if (cnt > NB_PAGE) cnt = NB_PAGE;
  uint8_t req[11];
  req[0] = RPT_REQ_GET_NEIGHBOURS;
  req[1] = 0;                                  // request version
  req[2] = (uint8_t)cnt;
  uint16_t o = (uint16_t)off;
  memcpy(&req[3], &o, 2);
  req[5] = 2;                                  // strongest first
  req[6] = 6;                                  // key prefix bytes per entry
  uint32_t rnd = esp_random();                 // keeps the packet hash unique
  memcpy(&req[7], &rnd, 4);
  uint32_t est = 0;
  uint32_t tag = ui.mesh->sendAdminRequest(*ct, req, sizeof(req), est);
  _nb_sent_ms = millis() | 1;
  _nb_late = false;
  if (!tag) {
    _nb_tag = 0;
    snprintf(_nb_err, sizeof(_nb_err), "Not sent (radio busy) - ENTER to retry");
    return;
  }
  _nb_tag = tag;
  _nb_req_off = off;
  _nb_timeout_ms = replyTimeout(est);
  _nb_err[0] = 0;
}

bool RepeatersScreen::onAdminReply(const uint8_t* pub_key, uint32_t tag, const uint8_t* data, uint8_t len) {
  if (!pub_key || !_admin_bound || tag == 0 || memcmp(pub_key, _admin_prefix, 6) != 0) return false;
  if (tag == _st_tag) { _st_tag = 0; parseStatus(data, len); return true; }
  if (tag == _nb_tag) { _nb_tag = 0; parseNeighbours(data, len); return true; }
  return false;
}

void RepeatersScreen::parseStatus(const uint8_t* d, uint8_t len) {
  _st_late = false;
  // Repeater stats layout (MeshCore simple_repeater RepeaterStats). Older
  // firmware sends fewer fields at the end; 24 bytes is the minimum we use.
  if (!d || len < 24) {
    snprintf(_st_err, sizeof(_st_err), "Odd reply (%u bytes) - can't read it", (unsigned)len);
    return;
  }
  RptStatus s;
  memset(&s, 0, sizeof(s));
  s.batt_mv = rd16(d + 0);
  s.queue   = rd16(d + 2);
  s.noise   = (int16_t)rd16(d + 4);
  s.rssi    = (int16_t)rd16(d + 6);
  s.rx      = rd32(d + 8);
  s.tx      = rd32(d + 12);
  s.air_tx  = rd32(d + 16);
  s.up      = rd32(d + 20);
  // 24..39 flood/direct counts, 40 error flags
  if (len >= 44) { s.snr4 = (int16_t)rd16(d + 42); s.has_snr = true; }
  if (len >= 52) { s.air_rx = rd32(d + 48); s.has_air_rx = true; }
  if (len >= 56) { s.rx_err = rd32(d + 52); s.has_rx_err = true; }
  _st = s;
  _st_valid = true;
  _st_ms = millis();
  _st_err[0] = 0;
}

void RepeatersScreen::parseNeighbours(const uint8_t* d, uint8_t len) {
  _nb_late = false;
  if (!d || len < 4) {
    snprintf(_nb_err, sizeof(_nb_err), "Odd reply (%u bytes) - can't read it", (unsigned)len);
    return;
  }
  int total = (int16_t)rd16(d);
  int cnt = (int16_t)rd16(d + 2);
  if (total < 0) total = 0;
  if (_nb_req_off == 0 || _nb_req_off != _nbn) { _nbn = 0; _nbsel = 0; _nbtop = 0; }
  const int esz = 6 + 4 + 1;
  const uint8_t* p = d + 4;
  int left = (int)len - 4;
  for (int i = 0; i < cnt && left >= esz && _nbn < NB_MAX; i++) {
    Neighbour& n = _nb[_nbn++];
    memcpy(n.prefix, p, 6);
    n.ago = rd32(p + 6);
    n.snr4 = (int8_t)p[10];
    // name from Contacts, else Last heard, else the key prefix
    ContactInfo* ct = ui.mesh ? ui.mesh->lookupContactByPubKey(n.prefix, 6) : nullptr;
    n.name[0] = 0;
    if (ct) {
      StrHelper::strncpy(n.name, ct->name, sizeof(n.name));
    } else {
      for (int h = 0; h < ui.heardCount(); h++) {
        const HeardEntry* e = ui.heardAt(h);
        if (e && memcmp(e->prefix, n.prefix, 6) == 0) { StrHelper::strncpy(n.name, e->name, sizeof(n.name)); break; }
      }
    }
    if (!n.name[0])
      snprintf(n.name, sizeof(n.name), "%02x%02x%02x%02x", n.prefix[0], n.prefix[1], n.prefix[2], n.prefix[3]);
    sanitizeAscii(n.name);
    p += esz;
    left -= esz;
  }
  _nb_total = total < _nbn ? _nbn : total;
  _nb_valid = true;
  _nb_ms = millis();
  _nb_err[0] = 0;
}

void RepeatersScreen::runAction(int idx) {
  if (idx < 0 || idx >= N_ACTIONS) return;
  const AdminAction& a = ACTIONS[idx];
  if (!a.cmd) { adminTab(TAB_CONSOLE); return; }
  ContactInfo* ct = adminContact();
  if (!ct) { ui.toast("Repeater is not in Contacts", C_RED); return; }
  uint32_t tc = 0, oc = 0;
  int8_t adm = -1;
  if (ui.mesh->getLoginInfo(_admin_prefix, tc, oc, adm) && adm == 0) {
    ui.toast("Guest login: needs the admin password", C_YELLOW);
    return;
  }
  if (idx == ACT_SYNC && ui.epochNow() < AD_CLOCK_SET) {
    ui.toast("Our clock isn't set yet (GPS / WiFi)", C_YELLOW);
    return;
  }
  if (a.confirm && _aconfirm != idx) {          // first press only asks
    _aconfirm = idx;
    _aconfirm_ms = millis();
    return;
  }
  _aconfirm = -1;
  if (_cli_act >= 0) { ui.toast("Still waiting for the last reply", C_YELLOW); return; }
  if (!ui.allowSendToContact(*ct, true)) return;
  uint32_t est = 0;
  int res = ui.mesh->sendCommandData(*ct, ui.mesh->getRTCClock()->getCurrentTimeUnique(), 0, a.cmd, est);
  if (res == MSG_SEND_FAILED) {
    snprintf(_act_reply, sizeof(_act_reply), "%s: not sent (radio busy)", a.label);
    _act_col = C_RED;
    return;
  }
  if (consoleIsFor(_admin_prefix)) addLine(">", a.cmd);
  ui.termLog(C_TERM_TX, "[cmd->%s] %s", ct->name, a.cmd);
  if (idx == ACT_REBOOT) {                      // it restarts before it can answer
    _cli_act = -1;
    snprintf(_act_reply, sizeof(_act_reply), "Reboot sent. It won't reply; log in again in a minute.");
    _act_col = C_YELLOW;
    return;
  }
  _cli_act = idx;
  _cli_sent_ms = millis();
  _cli_timeout_ms = replyTimeout(est);
  snprintf(_act_reply, sizeof(_act_reply), "%s: sent, waiting for reply...", a.label);
  _act_col = C_FG_DIM;
}

// A console reply from the admin repeater: show it on the Actions tab, and
// read the time out of "clock" / "clock sync" replies for the Status tab.
void RepeatersScreen::adminCliLine(const char* text) {
  if (!text || !text[0] || strncmp(text, "LOGIN", 5) == 0) return;   // UITask's own login lines
  char t[72];
  StrHelper::strncpy(t, text, sizeof(t));
  for (char* q = t; *q; q++) if (*q == '\n' || *q == '\r') *q = ' ';
  const char* label = (_cli_act >= 0 && _cli_act < N_ACTIONS) ? ACTIONS[_cli_act].label : "Reply";
  snprintf(_act_reply, sizeof(_act_reply), "%s: %s", label, t);
  if (strncmp(t, "OK", 2) == 0) _act_col = C_GREEN;
  else if (strstr(t, "ERR") || strstr(t, "Err") || strstr(t, "rror")) _act_col = C_RED;
  else _act_col = C_FG;
  // "HH:MM - d/m/yyyy UTC" or "OK - clock set: HH:MM - d/m/yyyy UTC"
  const char* p = strstr(t, "set: ");
  p = p ? p + 5 : t;
  int h, m, d, mo, y;
  if (sscanf(p, "%d:%d - %d/%d/%d", &h, &m, &d, &mo, &y) == 5 &&
      y >= 2000 && y < 2100 && mo >= 1 && mo <= 12 && d >= 1 && d <= 31 &&
      h >= 0 && h < 24 && m >= 0 && m < 60) {
    _clk_their = (uint32_t)((int64_t)daysFromCivil(y, mo, d) * 86400 + h * 3600 + m * 60);
    _clk_our = ui.epochNow();
  }
  _cli_act = -1;
}

void RepeatersScreen::adminTick() {
  const uint32_t now = millis();
  // Timed out: say so, but keep the tag so a late reply still lands
  if (_st_tag && !_st_late && now - _st_sent_ms >= _st_timeout_ms) {
    _st_late = true;
    snprintf(_st_err, sizeof(_st_err), "No reply after %lu s - ENTER to retry",
             (unsigned long)(_st_timeout_ms / 1000));
  }
  if (_nb_tag && !_nb_late && now - _nb_sent_ms >= _nb_timeout_ms) {
    _nb_late = true;
    snprintf(_nb_err, sizeof(_nb_err), "No reply after %lu s - ENTER to retry",
             (unsigned long)(_nb_timeout_ms / 1000));
  }
  if (_cli_act >= 0 && now - _cli_sent_ms >= _cli_timeout_ms) {
    snprintf(_act_reply, sizeof(_act_reply), "%s: no reply after %lu s",
             ACTIONS[_cli_act].label, (unsigned long)(_cli_timeout_ms / 1000));
    _act_col = C_RED;
    _cli_act = -1;
  }
  if (_aconfirm >= 0 && now - _aconfirm_ms > AD_CONFIRM_MS) _aconfirm = -1;
  if (_mode == MODE_ADMIN) ui.requestDraw();    // countdowns, "updated N ago"
}

bool RepeatersScreen::adminKey(uint8_t k) {
  if (k == 0x0D || k == ' ') return adminNav(NAV_SELECT);
  if (k == 0x08 || k == 0x7F || k == 0x1B || k == '`') { _aconfirm = -1; _mode = MODE_LIST; return true; }
  if (k == 0x09) { adminTab((uint8_t)((_tab + 1) % TAB_CONSOLE)); return true; }
  if (k == 'r' || k == 'R') {
    if (_tab == TAB_NEIGH) requestNeighbours(false);
    else { _tab = TAB_STATUS; _aconfirm = -1; requestStatus(); }
    return true;
  }
  if (k == 'c' || k == 'C') { adminTab(TAB_CONSOLE); return true; }
  if ((k == 'm' || k == 'M') && _tab == TAB_NEIGH) { requestNeighbours(true); return true; }
  return false;   // i/k/j/l still work as arrows via the global fallback
}

bool RepeatersScreen::adminNav(NavEvent e) {
  switch (e) {
    case NAV_LEFT:
      if (_tab > 0) adminTab((uint8_t)(_tab - 1));
      return true;
    case NAV_RIGHT:
      adminTab((uint8_t)(_tab + 1));              // past Actions = console
      return true;
    case NAV_UP:
      if (_tab == TAB_NEIGH && _nbsel > 0) _nbsel--;
      if (_tab == TAB_ACTIONS && _asel > 0) { _asel--; _aconfirm = -1; }
      return true;
    case NAV_DOWN:
      if (_tab == TAB_NEIGH) {
        if (_nbsel < _nbn - 1) _nbsel++;
        else if (_nb_valid && _nbn < _nb_total && _nbn < NB_MAX && !_nb_tag)
          requestNeighbours(true);                // scrolled past the end: load more
      }
      if (_tab == TAB_ACTIONS && _asel < N_ACTIONS - 1) { _asel++; _aconfirm = -1; }
      return true;
    case NAV_SELECT:
      if (_tab == TAB_STATUS) requestStatus();
      else if (_tab == TAB_NEIGH) requestNeighbours(false);
      else if (_tab == TAB_ACTIONS) runAction(_asel);
      return true;
    case NAV_BACK:
      _aconfirm = -1;
      _mode = MODE_LIST;
      return true;
    default:
      return false;
  }
}

bool RepeatersScreen::touch(const TouchEvent& e) {
  // Drag scrolls whichever list is showing: repeaters, scan answers or the
  // Neighbours tab. Login, console, Status and Actions don't scroll.
  if (_mode == MODE_LIST && _ts.touch(e, _top, _sel, _n, RP_VIS, RP_ROW_H)) return true;
  if (_mode == MODE_SCAN && _ts.touch(e, _htop, _hsel, _nh, SC_VIS, SC_ROW_H)) return true;
  if (_mode == MODE_ADMIN && _tab == TAB_NEIGH &&
      _ts.touch(e, _nbtop, _nbsel, _nbn, NB_VIS, NB_ROW_H)) return true;
  // Tap a row to pick it, tap the picked row again to open it (as Enter does)
  if (_mode == MODE_LIST && e.kind == TouchEvent::TAP && _n > 0) {
    if (e.y < RP_TOP || e.y >= RP_TOP + RP_VIS * RP_ROW_H) return false;
    const int idx = _top + (e.y - RP_TOP) / RP_ROW_H;
    if (idx >= _n) return false;
    if (idx == _sel) key(0x0D);
    else _sel = idx;
    return true;
  }
  if (_mode == MODE_SCAN && e.kind == TouchEvent::TAP && _nh > 0) {
    if (e.y < SC_TOP || e.y >= SC_TOP + SC_VIS * SC_ROW_H) return false;
    const int idx = _htop + (e.y - SC_TOP) / SC_ROW_H;
    if (idx >= _nh) return false;
    if (idx == _hsel) openHit();
    else _hsel = idx;
    return true;
  }
  // Admin tabs can be tapped; everything else keeps the default (swipe = back)
  if (_mode != MODE_ADMIN || e.kind != TouchEvent::TAP) return false;
  if (e.y < AD_TAB_Y - 4 || e.y > AD_TAB_Y + AD_TAB_H + 4) return false;
  for (int i = 0; i < TAB_COUNT; i++) {
    if (e.x >= tabX(i) && e.x < tabX(i) + tabW(i)) { adminTab((uint8_t)i); return true; }
  }
  return false;
}

static void statRow(GFXcanvas16& c, int y, const char* label, const char* val, uint16_t col) {
  c.setTextColor(C_FG_DIM);
  c.setCursor(10, y);
  c.print(label);
  c.setTextColor(col);
  c.setCursor(120, y);
  c.print(val);
  c.drawFastHLine(8, y + 10, SCREEN_W - 16, C_BG_ALT);
}

// Print text in lines of up to max_chars, breaking at spaces; returns next y.
static int printWrapped(GFXcanvas16& c, int x, int y, const char* s, int max_chars, int max_lines) {
  char buf[64];
  if (max_chars > (int)sizeof(buf) - 1) max_chars = (int)sizeof(buf) - 1;
  for (int line = 0; line < max_lines && *s; line++) {
    int n = (int)strlen(s);
    int take = n;
    if (n > max_chars) {
      take = max_chars;
      for (int i = max_chars; i > max_chars / 2; i--) if (s[i] == ' ') { take = i; break; }
    }
    memcpy(buf, s, take);
    buf[take] = 0;
    c.setCursor(x, y);
    c.print(buf);
    y += 12;
    s += take;
    while (*s == ' ') s++;
  }
  return y;
}

void RepeatersScreen::drawAdmin() {
  GFXcanvas16& c = ui.cv();
  ContactInfo* ct = adminContact();
  char name[24];
  ellipsize(name, sizeof(name), ct ? ct->name : "Repeater");
  ui.drawStatusBar(name);
  const uint32_t now = millis();

  // who we are there, and how we reach it
  uint32_t lt = 0, lo = 0;
  int8_t adm = -1;
  const bool have_login = ui.mesh && ui.mesh->getLoginInfo(_admin_prefix, lt, lo, adm);
  const bool in = ct && ui.mesh && (ui.mesh->isLoggedInto(ct->id.pub_key) || ui.roomSessionOk(ct->id.pub_key));
  char path[20] = "";
  if (ct) {
    if (ct->out_path_len == OUT_PATH_UNKNOWN) snprintf(path, sizeof(path), "no path yet");
    else if ((ct->out_path_len & 63) == 0) snprintf(path, sizeof(path), "direct");
    else snprintf(path, sizeof(path), "%d hop%s", ct->out_path_len & 63, (ct->out_path_len & 63) == 1 ? "" : "s");
  }
  char sub[60];
  if (!in) {
    snprintf(sub, sizeof(sub), "Not logged in - BACK, then ENTER to log in");
    c.setTextColor(C_YELLOW);
  } else {
    const char* role = !have_login || adm < 0 ? "Logged in" : (adm ? "Logged in as admin" : "Guest (read only)");
    snprintf(sub, sizeof(sub), "%s - %s", role, path);
    c.setTextColor(adm == 0 && have_login ? C_YELLOW : C_GREEN);
  }
  c.setCursor(6, STATUS_H + 4);
  c.print(sub);

  // tabs
  for (int i = 0; i < TAB_COUNT; i++) {
    const int x = tabX(i), w = tabW(i);
    if (i == _tab) {
      c.fillRoundRect(x, AD_TAB_Y, w, AD_TAB_H, 4, C_ACCENT_DK);
      c.drawRoundRect(x, AD_TAB_Y, w, AD_TAB_H, 4, C_ACCENT);
      c.setTextColor(C_FG);
    } else {
      c.setTextColor(C_FG_DIM);
    }
    c.setCursor(x + 5, AD_TAB_Y + 3);
    c.print(TAB_NAME[i]);
  }

  char v[48];
  c.setTextColor(C_FG_FAINT);

  // -- Status --------------------------------------------------
  if (_tab == TAB_STATUS) {
    const RptStatus& s = _st;
    const bool ok = _st_valid;
    int y = AD_TOP;
    uint16_t col = C_FG_FAINT;
    if (ok && s.batt_mv) {
      snprintf(v, sizeof(v), "%u.%02u V", (unsigned)(s.batt_mv / 1000), (unsigned)((s.batt_mv % 1000) / 10));
      col = s.batt_mv >= 3800 ? C_GREEN : s.batt_mv >= 3500 ? C_YELLOW : C_RED;
    } else snprintf(v, sizeof(v), "-");
    statRow(c, y, "Battery", v, col); y += AD_ROW_H;

    if (ok) fmtDur(v, sizeof(v), s.up); else snprintf(v, sizeof(v), "-");
    statRow(c, y, "Uptime", v, ok ? C_FG : C_FG_FAINT); y += AD_ROW_H;

    // Clock: newest of the login reply (to the second) and a "clock" reply
    // (to the minute), compared with ours when it arrived
    {
      uint32_t their = 0, our = 0, tol = 60;
      if (have_login) { their = lt; our = lo; }
      if (_clk_our && _clk_our >= our) { their = _clk_their; our = _clk_our; tol = 120; }
      col = C_FG_FAINT;
      if (!our) snprintf(v, sizeof(v), "unknown (Actions: Check clock)");
      else if (our < AD_CLOCK_SET) snprintf(v, sizeof(v), "ours isn't set (GPS / WiFi)");
      else {
        const int64_t diff = (int64_t)their - (int64_t)our;
        const uint32_t ad = (uint32_t)(diff < 0 ? -diff : diff);
        if (ad <= tol) { snprintf(v, sizeof(v), "in step with ours"); col = C_GREEN; }
        else {
          char dur[16];
          fmtDur(dur, sizeof(dur), ad);
          snprintf(v, sizeof(v), "%s %s ours", dur, diff < 0 ? "behind" : "ahead of");
          col = ad > 86400 ? C_RED : C_YELLOW;
        }
      }
      statRow(c, y, "Clock", v, col); y += AD_ROW_H;
    }

    if (ok) snprintf(v, sizeof(v), "%d dBm", (int)s.noise); else snprintf(v, sizeof(v), "-");
    statRow(c, y, "Noise floor", v, ok ? C_FG : C_FG_FAINT); y += AD_ROW_H;

    if (ok && s.has_snr) {
      const int t = s.snr4 * 10 / 4;            // tenths of a dB
      snprintf(v, sizeof(v), "%d dBm / %c%d.%d dB", (int)s.rssi, t < 0 ? '-' : '+', abs(t) / 10, abs(t) % 10);
    } else if (ok) snprintf(v, sizeof(v), "%d dBm", (int)s.rssi);
    else snprintf(v, sizeof(v), "-");
    statRow(c, y, "Last RSSI / SNR", v, ok ? C_FG : C_FG_FAINT); y += AD_ROW_H;

    if (ok) snprintf(v, sizeof(v), "%lu / %lu", (unsigned long)s.rx, (unsigned long)s.tx);
    else snprintf(v, sizeof(v), "-");
    statRow(c, y, "Packets rx / tx", v, ok ? C_FG : C_FG_FAINT); y += AD_ROW_H;

    if (ok && s.up) {
      const uint32_t tx10 = (uint32_t)((uint64_t)s.air_tx * 1000 / s.up);
      if (s.has_air_rx) {
        const uint32_t rx10 = (uint32_t)((uint64_t)s.air_rx * 1000 / s.up);
        snprintf(v, sizeof(v), "tx %lu.%lu%%  rx %lu.%lu%%", (unsigned long)(tx10 / 10), (unsigned long)(tx10 % 10),
                 (unsigned long)(rx10 / 10), (unsigned long)(rx10 % 10));
      } else {
        snprintf(v, sizeof(v), "tx %lu.%lu%%", (unsigned long)(tx10 / 10), (unsigned long)(tx10 % 10));
      }
    } else snprintf(v, sizeof(v), "-");
    statRow(c, y, "Airtime", v, ok ? C_FG : C_FG_FAINT); y += AD_ROW_H;

    if (ok && s.has_rx_err) snprintf(v, sizeof(v), "%u  (rx errors %lu)", (unsigned)s.queue, (unsigned long)s.rx_err);
    else if (ok) snprintf(v, sizeof(v), "%u", (unsigned)s.queue);
    else snprintf(v, sizeof(v), "-");
    statRow(c, y, "Queue", v, ok ? C_FG : C_FG_FAINT); y += AD_ROW_H;

    y += 4;
    c.setCursor(10, y);
    if (_st_tag && !_st_late) {
      c.setTextColor(C_CYAN);
      c.printf("Asking the repeater... %lus", (unsigned long)((now - _st_sent_ms) / 1000));
    } else if (_st_err[0]) {
      c.setTextColor(C_RED);
      c.print(_st_err);
      if (_st_late) {
        c.setTextColor(C_FG_FAINT);
        c.setCursor(10, y + 12);
        c.print("Out of range, or log in again from the list");
      }
    } else if (ok) {
      char dur[16];
      fmtDur(dur, sizeof(dur), (now - _st_ms) / 1000);
      c.setTextColor(C_FG_FAINT);
      c.printf("Updated %s ago", dur);
    }
    c.setTextColor(C_FG_FAINT);
    c.setCursor(4, SCREEN_H - 12);
    c.print("ENTER refresh  <> tabs  C console  BACK list");
    return;
  }

  // -- Neighbours ----------------------------------------------
  if (_tab == TAB_NEIGH) {
    c.setCursor(10, AD_TOP);
    if (_nb_tag && !_nb_late) {
      c.setTextColor(C_CYAN);
      c.printf("Asking the repeater... %lus", (unsigned long)((now - _nb_sent_ms) / 1000));
    } else if (_nb_err[0]) {
      c.setTextColor(C_RED);
      c.print(_nb_err);
    } else if (_nb_valid && _nb_total == 0) {
      c.setTextColor(C_FG_DIM);
      c.print("It hears no other repeaters yet");
    } else if (_nb_valid) {
      c.setTextColor(C_FG_DIM);
      if (_nbn < _nb_total && _nbn < NB_MAX)
        c.printf("Hears %d, showing %d - scroll down for more", _nb_total, _nbn);
      else
        c.printf("Hears %d repeater%s, strongest first", _nb_total, _nb_total == 1 ? "" : "s");
    }
    if (_nbn > 0) {
      c.setTextColor(C_FG_FAINT);
      c.setCursor(10, AD_TOP + 12);
      c.print("REPEATER");
      c.setCursor(190, AD_TOP + 12);
      c.print("SNR");
      c.setCursor(262, AD_TOP + 12);
      c.print("HEARD");
    }
    if (_nbsel >= _nbn) _nbsel = _nbn ? _nbn - 1 : 0;
    if (_nbsel < _nbtop) _nbtop = _nbsel;
    if (_nbsel >= _nbtop + NB_VIS) _nbtop = _nbsel - NB_VIS + 1;
    for (int i = _nbtop; i < _nbn && i < _nbtop + NB_VIS; i++) {
      const Neighbour& n = _nb[i];
      const int y = NB_TOP + (i - _nbtop) * NB_ROW_H;
      const bool sel = i == _nbsel;
      if (sel) c.fillRoundRect(2, y - 3, SCREEN_W - 4, NB_ROW_H, 3, C_BG_RAISED);
      char nm[29];
      ellipsize(nm, sizeof(nm), n.name);
      c.setTextColor(sel ? C_FG : C_FG_DIM);
      c.setCursor(10, y);
      c.print(nm);
      drawSnr(c, 190, y - 2, n.snr4);
      fmtAgoShort(v, sizeof(v), n.ago);
      c.setTextColor(C_FG_DIM);
      c.setCursor(262, y);
      c.print(v);
    }
    c.setTextColor(C_FG_FAINT);
    c.setCursor(4, SCREEN_H - 12);
    c.print("ENTER refresh  M more  <> tabs  BACK list");
    return;
  }

  // -- Actions -------------------------------------------------
  const bool guest = have_login && adm == 0;
  for (int i = 0; i < N_ACTIONS; i++) {
    const AdminAction& a = ACTIONS[i];
    const int y = AD_TOP + i * 18;
    const bool sel = i == _asel;
    if (sel) c.fillRoundRect(2, y - 4, SCREEN_W - 4, 16, 4, C_BG_RAISED);
    c.setTextColor(guest && a.cmd ? C_FG_FAINT : (i == ACT_REBOOT ? C_RED : (sel ? C_FG : C_FG_DIM)));
    c.setCursor(10, y);
    c.print(a.label);
    c.setCursor(100, y);
    if (_aconfirm == i) {
      c.setTextColor(C_YELLOW);
      c.print("press ENTER again to confirm");
    } else {
      c.setTextColor(C_FG_FAINT);
      c.print(guest && a.cmd ? "needs admin login" : a.desc);
    }
  }
  int y = AD_TOP + N_ACTIONS * 18 + 6;
  if (_act_reply[0]) {
    c.setTextColor(C_FG_FAINT);
    c.setCursor(6, y);
    c.print("Last reply");
    c.setTextColor(_act_col ? Theme::remap(_act_col) : C_FG);
    printWrapped(c, 6, y + 12, _act_reply, (SCREEN_W - 12) / 6, 3);
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(4, SCREEN_H - 12);
  c.print(_aconfirm >= 0 ? "ENTER confirm  UP/DOWN cancel  BACK list"
                         : "ENTER run  <> tabs  C console  BACK list");
}
