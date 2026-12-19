#include "LockScreen.h"
#include "Emoji.h"
#include "BatteryLog.h"
#include "Notify.h"
#include "../MyMesh.h"
#include <helpers/TxtDataHelpers.h>
#include <RTClib.h>
#include <SPIFFS.h>

#define LOCK_FILE  "/lock.cfg"
#define LOCK_MAGIC 0x314B434CUL   // "LCK1"
#define PIN_LEN    4
#define MAX_FAILS  5              // wrong PINs before a wait
#define FAIL_WAIT_MS 30000UL

// keypad: 4 rows x 3, "<" = delete, "OK" = enter
static const char* const KP_LABEL[12] = { "1", "2", "3", "4", "5", "6", "7", "8", "9", "<", "0", "OK" };
#define KP_DEL 9
#define KP_OK  11
#define KP_W   64
#define KP_H   30
#define KP_DX  72
#define KP_DY  34
#define KP_X0  ((SCREEN_W - (2 * KP_DX + KP_W)) / 2)
#define KP_Y0  96

// ---------------------------------------------------------------- settings file

void LockScreen::load() {
  _mode = LOCK_OFF;
  _pin[0] = 0;
  File f = SPIFFS.open(LOCK_FILE, "r");
  if (!f) return;
  uint32_t magic = 0; uint8_t mode = 0; char pin[PIN_LEN + 1] = "";
  if (f.read((uint8_t*)&magic, 4) == 4 && magic == LOCK_MAGIC &&
      f.read(&mode, 1) == 1 && f.read((uint8_t*)pin, PIN_LEN) == PIN_LEN) {
    pin[PIN_LEN] = 0;
    bool ok = true;
    for (int i = 0; i < PIN_LEN; i++) if (pin[i] < '0' || pin[i] > '9') ok = false;
    if (ok) memcpy(_pin, pin, sizeof(_pin));
    _mode = mode <= LOCK_PIN ? mode : LOCK_OFF;
    if (_mode == LOCK_PIN && !hasPin()) _mode = LOCK_ON;   // never a PIN lock without a PIN
  }
  f.close();
}

// Written only when the user changes the mode or the PIN.
void LockScreen::save() {
  File f = SPIFFS.open(LOCK_FILE, "w");
  if (!f) { ui.toast("Could not save lock settings", C_RED); return; }
  uint32_t magic = LOCK_MAGIC;
  char pin[PIN_LEN] = { 0, 0, 0, 0 };
  if (hasPin()) memcpy(pin, _pin, PIN_LEN);
  f.write((uint8_t*)&magic, 4);
  f.write(&_mode, 1);
  f.write((uint8_t*)pin, PIN_LEN);
  f.close();
}

void LockScreen::setMode(uint8_t m) {
  if (m > LOCK_PIN) m = LOCK_OFF;
  if (m == LOCK_PIN && !hasPin()) { startSetPin(); return; }
  if (m == _mode) return;
  _mode = m;
  save();
}

void LockScreen::startSetPin() {
  _phase = PH_NEW;
  _entry[0] = _first[0] = 0;
  _kp = 4;
  _msg[0] = 0;
  ui.requestDraw();
}

// ---------------------------------------------------------------- lock / unlock

bool LockScreen::lockNow() {
  if (_mode == LOCK_OFF) return false;
  _phase = PH_FACE;
  _entry[0] = 0;
  _msg[0] = 0;
  ui.requestDraw();
  return true;
}

void LockScreen::onSleep() {
  if (_mode == LOCK_OFF && _phase != PH_NEW && _phase != PH_REPEAT) return;
  if (_phase == PH_FACE) return;            // already locked (called every second when dimmed)
  // Setting a PIN and the screen went dark: give up on it. If the lock is on,
  // lock; otherwise just go back to the screen underneath.
  if (_phase == PH_NEW || _phase == PH_REPEAT) { _phase = PH_NONE; _first[0] = 0; }
  if (_mode == LOCK_OFF) { _entry[0] = 0; return; }
  lockNow();
}

void LockScreen::unlockNow() {
  _phase = PH_NONE;
  _entry[0] = _first[0] = 0;
  _msg[0] = 0;
  ui.hw.kickActivity();
  ui.requestDraw();
}

int LockScreen::waitLeft() const {
  if (!_wait_until) return 0;
  int32_t ms = (int32_t)(_wait_until - millis());
  return ms > 0 ? (ms + 999) / 1000 : 0;
}

void LockScreen::tryUnlock() {
  if (_mode != LOCK_PIN) { unlockNow(); return; }
  _phase = PH_PIN;
  _entry[0] = 0;
  _kp = 4;
  _msg[0] = 0;
  ui.requestDraw();
}

// ---------------------------------------------------------------- PIN entry

void LockScreen::addDigit(char d) {
  if (_phase == PH_PIN && waitLeft()) return;
  size_t n = strlen(_entry);
  if (n >= PIN_LEN) return;
  _entry[n] = d;
  _entry[n + 1] = 0;
  if (n + 1 == PIN_LEN) submit();          // no need to press OK
}

void LockScreen::submit() {
  if (strlen(_entry) != PIN_LEN) {
    snprintf(_msg, sizeof(_msg), "Enter %d digits", PIN_LEN);
    _msg_col = C_YELLOW;
    return;
  }
  if (_phase == PH_PIN) {
    if (strcmp(_entry, _pin) == 0) { _fails = 0; unlockNow(); return; }
    _entry[0] = 0;
    ui.hw.chimeError();
    if (++_fails >= MAX_FAILS) {
      _fails = 0;
      _wait_until = millis() + FAIL_WAIT_MS;
      if (!_wait_until) _wait_until = 1;
      _msg[0] = 0;                         // drawPad shows the countdown
    } else {
      snprintf(_msg, sizeof(_msg), "Wrong PIN - %d tries left", MAX_FAILS - _fails);
      _msg_col = C_RED;
    }
  } else if (_phase == PH_NEW) {
    memcpy(_first, _entry, sizeof(_first));
    _entry[0] = 0;
    _phase = PH_REPEAT;
    _msg[0] = 0;
  } else if (_phase == PH_REPEAT) {
    if (strcmp(_entry, _first) != 0) {
      _phase = PH_NEW;
      _entry[0] = _first[0] = 0;
      strcpy(_msg, "PINs did not match - try again");
      _msg_col = C_RED;
      ui.hw.chimeError();
      return;
    }
    memcpy(_pin, _entry, sizeof(_pin));
    _mode = LOCK_PIN;                      // a new PIN turns the PIN lock on
    save();
    _phase = PH_NONE;
    _entry[0] = _first[0] = 0;
    _msg[0] = 0;
    ui.toast("PIN saved - lock screen on with PIN", C_GREEN);
  }
}

// Leave the keypad: back to the lock face, or out of Set PIN.
void LockScreen::cancelPad() {
  _entry[0] = _first[0] = 0;
  _msg[0] = 0;
  _phase = (_phase == PH_PIN) ? PH_FACE : PH_NONE;
  ui.requestDraw();
}

void LockScreen::padPress(int idx) {
  _kp = idx;
  if (idx == KP_DEL) {
    size_t n = strlen(_entry);
    if (n) _entry[n - 1] = 0; else cancelPad();
  } else if (idx == KP_OK) {
    submit();
  } else {
    addDigit(KP_LABEL[idx][0]);
  }
  ui.requestDraw();
}

// The T-Deck keys with a number printed on them, so a PIN can be typed
// without switching to the 123 layer first.
static char keyDigit(uint8_t k) {
  if (k >= '0' && k <= '9') return (char)k;
  switch (k | 0x20) {
    case 'w': return '1'; case 'e': return '2'; case 'r': return '3';
    case 's': return '4'; case 'd': return '5'; case 'f': return '6';
    case 'z': return '7'; case 'x': return '8'; case 'c': return '9';
  }
  if (k == '$') return '0';
  return 0;
}

// ---------------------------------------------------------------- input

bool LockScreen::key(uint8_t k) {
  if (_phase == PH_FACE) {
    if (k == 0x0D || k == ' ') tryUnlock();
    else if (_mode == LOCK_PIN && keyDigit(k)) {   // start typing the PIN straight away
      tryUnlock();
      addDigit(keyDigit(k));
    }
    ui.requestDraw();
    return true;                           // nothing gets past the lock
  }
  char d = keyDigit(k);
  if (d) addDigit(d);
  else if (k == 0x0D) submit();
  else if (k == 0x08 || k == 0x7F) padPress(KP_DEL);
  else if (k == 0x1B || k == '`') cancelPad();
  ui.requestDraw();
  return true;
}

bool LockScreen::nav(NavEvent e) {
  if (_phase == PH_FACE) {
    if (e == NAV_SELECT) tryUnlock();
    return true;                           // rolling the ball does nothing on the face
  }
  switch (e) {
    case NAV_UP:     if (_kp >= 3) _kp -= 3; break;
    case NAV_DOWN:   if (_kp < 9) _kp += 3; break;
    case NAV_LEFT:   if (_kp % 3) _kp--; break;
    case NAV_RIGHT:  if (_kp % 3 < 2) _kp++; break;
    case NAV_SELECT: padPress(_kp); break;
    case NAV_BACK:   cancelPad(); break;
    default: break;
  }
  ui.requestDraw();
  return true;
}

bool LockScreen::touch(const TouchEvent& e) {
  if (_phase == PH_FACE) {
    // swipe up anywhere (a tap does nothing, so a pocket touch can't unlock)
    if (e.kind == TouchEvent::RELEASE && e.dy < -60 && abs(e.dx) < 100) tryUnlock();
    return true;
  }
  if (e.kind != TouchEvent::TAP) return true;
  for (int i = 0; i < 12; i++) {
    int x = KP_X0 + (i % 3) * KP_DX, y = KP_Y0 + (i / 3) * KP_DY;
    if (e.x >= x - 3 && e.x < x + KP_W + 3 && e.y >= y - 2 && e.y < y + KP_H + 2) {
      padPress(i);
      break;
    }
  }
  return true;
}

void LockScreen::tick1s() {
  if (_wait_until && !waitLeft()) { _wait_until = 0; _msg[0] = 0; }
}

// ---------------------------------------------------------------- drawing

void LockScreen::draw() {
  if (_phase == PH_FACE) drawFace();
  else drawPad();
}

static void centered(GFXcanvas16& c, int y, int size, uint16_t col, const char* s) {
  c.setTextSize(size);
  c.setTextColor(col);
  c.setCursor((SCREEN_W - (int)strlen(s) * 6 * size) / 2, y);
  c.print(s);
}

// small padlock, top-left corner at (x, y), 9 x 11 px
static void padlock(GFXcanvas16& c, int x, int y, uint16_t col) {
  c.drawRoundRect(x + 1, y, 7, 9, 3, col);
  c.fillRect(x, y + 4, 9, 7, col);
}

void LockScreen::drawFace() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);

  // top line: padlock + node name, battery on the right
  padlock(c, 8, 4, C_FG_DIM);
  c.setTextSize(1);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(22, 7);
  char nm[24];
  ellipsize(nm, 21, ui.prefs ? ui.prefs->node_name : "MeshDeck");
  c.print(nm);

  char b[32] = "";
  uint16_t bcol = C_FG_DIM;
  int pct = ui.batteryPercent();
  if (ui.batteryCharging()) { strcpy(b, "charging"); bcol = C_YELLOW; }
  else if (pct >= 0) {
    int h10 = BattLog::hoursLeftX10();
    if (h10 >= 999)      snprintf(b, sizeof(b), "%d%%  99h+ left", pct);
    else if (h10 >= 100) snprintf(b, sizeof(b), "%d%%  ~%dh left", pct, (h10 + 5) / 10);
    else if (h10 >= 0)   snprintf(b, sizeof(b), "%d%%  ~%d.%dh left", pct, h10 / 10, h10 % 10);
    else                 snprintf(b, sizeof(b), "%d%%", pct);
    if (pct <= 20) bcol = C_RED;
  }
  c.setTextColor(bcol);
  c.setCursor(SCREEN_W - 8 - (int)strlen(b) * 6, 7);
  c.print(b);

  // big clock + date
  char clk[8];
  ui.fmtClock(clk, sizeof(clk));
  centered(c, 28, 6, C_FG, clk);
  uint32_t e = ui.localEpoch();
  if (e > 1000000000) {
    DateTime dt(e);
    static const char* DOW[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    char d[24];
    snprintf(d, sizeof(d), "%s %02d/%02d/%04d", DOW[dt.dayOfTheWeek()], dt.day(), dt.month(), dt.year());
    centered(c, 84, 2, C_FG_DIM, d);
  }

  // unread count (muted channels don't count, as on the status bar badge)
  int unread = ui.unreadBadgeCount();
  char u[28];
  if (unread > 0) snprintf(u, sizeof(u), "%d unread message%s", unread, unread == 1 ? "" : "s");
  else strcpy(u, "No unread messages");
  centered(c, 110, 1, unread > 0 ? C_ACCENT : C_FG_FAINT, u);

  // latest received message: who, where, how long ago, and its first line
  DeckThread* bt = nullptr;
  DeckMsg* bm = nullptr;
  for (int t = 0; t < ui.store.numThreads(); t++) {
    DeckThread* th = ui.store.thread(t);
    if (!th) continue;
    // muted channel: not shown here, except a line naming us when mentions
    // alert in muted channels (it woke the screen, so show what it was)
    const bool muted = ui.threadMuted(th);
    if (muted && !Notify::cfg.mention_muted) continue;
    for (int i = (int)th->count - 1; i >= 0; i--) {
      DeckMsg* m = ui.store.msgAt(th, i);
      if (!m || (m->flags & MF_OUT)) continue;
      if (muted && !(m->flags & MF_MENTION)) continue;
      if (ui.mutes.senderBlocked(m->sender)) continue;   // blocked: hidden everywhere
      if (!bm || m->ts > bm->ts) { bm = m; bt = th; }
      break;                               // newest incoming in this thread
    }
  }
  if (bm && bt) {
    const int y = 124;
    c.fillRoundRect(8, y, SCREEN_W - 16, 38, 6, C_BG_ALT);
    const char* who = bm->sender[0] ? bm->sender : ui.threadTitle(bt);   // DM: nickname, if set
    char ws[64], where[24], ago[8], head[64];
    Emo::fit(ws, sizeof(ws), who, 16 * 6);      // UTF-8: emoji names draw
    if (bt->kind == TK_CHANNEL) { char tt[20]; ellipsize(tt, 17, bt->title); snprintf(where, sizeof(where), "#%s", tt); }
    else if (bm->sender[0] && strcmp(bm->sender, bt->title) != 0) ellipsize(where, 18, bt->title);   // room
    else strcpy(where, "DM");
    ui.fmtAgo(ago, sizeof(ago), bm->ts);
    c.setTextSize(1);
    c.setTextColor(nameColor(who));
    c.setCursor(16, y + 6);
    c.print(ws);
    snprintf(head, sizeof(head), "%s  %s", where, ago);
    c.setTextColor(C_FG_FAINT);
    c.setCursor(SCREEN_W - 16 - (int)strlen(head) * 6, y + 6);
    c.print(head);
    // first line only
    char line[MD_TEXT_LEN];
    StrHelper::strncpy(line, bm->text, sizeof(line));
    char* nl = strpbrk(line, "\r\n");
    if (nl) *nl = 0;
    char shown[MD_TEXT_LEN];
    Emo::fit(shown, sizeof(shown), line, 49 * 6);   // emoji draw in the preview too
    // SOS alerts stand out: MeshDeck text or MECP in red, drills in orange
    bool sos = strncmp(line, "SOS", 3) == 0 || strncmp(line, "MECP/", 5) == 0;
    bool drill = strncmp(line, "DRILL", 5) == 0 || strncmp(line, "MECP/3/D", 8) == 0;
    c.setTextColor(drill ? C_ORANGE : sos ? C_RED : C_FG);
    c.setCursor(16, y + 22);
    c.print(shown);
  }

  if (ui.sosActive()) {
    if (ui.sosDrill()) centered(c, 170, 1, C_ORANGE, "Your SOS drill beacon is on");
    else centered(c, 170, 1, C_RED, "Your SOS beacon is on");
  }

  // unlock hint with an up arrow
  const int ax = SCREEN_W / 2, ay = 190;
  c.drawLine(ax - 8, ay + 6, ax, ay, C_FG_DIM);
  c.drawLine(ax, ay, ax + 8, ay + 6, C_FG_DIM);
  centered(c, 204, 1, C_FG_DIM, _mode == LOCK_PIN ? "Click or swipe up, then enter your PIN"
                                                   : "Click or swipe up to unlock");
}

void LockScreen::drawPad() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  const char* title = _phase == PH_NEW ? "New PIN" : _phase == PH_REPEAT ? "Repeat the PIN" : "Enter PIN";
  centered(c, 12, 2, C_FG, title);
  if (_phase == PH_PIN) padlock(c, 8, 8, C_FG_DIM);
  else centered(c, 34, 1, C_FG_FAINT, "4 digits - backspace or hold the ball to cancel");

  // one dot per digit
  size_t n = strlen(_entry);
  for (int i = 0; i < PIN_LEN; i++) {
    int x = SCREEN_W / 2 - 36 + i * 24, y = 58;
    if ((int)i < (int)n) c.fillCircle(x, y, 6, C_ACCENT);
    else c.drawCircle(x, y, 6, C_FG_DIM);
  }

  int w = (_phase == PH_PIN) ? waitLeft() : 0;
  if (w) {
    char m[40];
    snprintf(m, sizeof(m), "Too many tries - wait %d s", w);
    centered(c, 76, 1, C_RED, m);
  } else if (_msg[0]) {
    centered(c, 76, 1, Theme::remap(_msg_col), _msg);
  } else if (_phase == PH_PIN) {
    centered(c, 76, 1, C_FG_FAINT, "type the digits, or roll and click");
  }

  c.setTextSize(2);
  for (int i = 0; i < 12; i++) {
    int x = KP_X0 + (i % 3) * KP_DX, y = KP_Y0 + (i / 3) * KP_DY;
    bool sel = i == _kp;
    c.fillRoundRect(x, y, KP_W, KP_H, 5, sel ? C_BG_RAISED : C_BG_ALT);
    c.drawRoundRect(x, y, KP_W, KP_H, 5, sel ? C_ACCENT : C_FG_FAINT);
    const char* l = KP_LABEL[i];
    c.setTextColor(w ? C_FG_FAINT : (sel ? C_FG : C_FG_DIM));
    c.setCursor(x + (KP_W - (int)strlen(l) * 12) / 2, y + (KP_H - 16) / 2);
    c.print(l);
  }
}
