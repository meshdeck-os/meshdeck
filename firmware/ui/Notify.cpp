#include "Notify.h"
#include "Emoji.h"
#include <SPIFFS.h>
#include <SD.h>
#include <ctype.h>
#include <string.h>
#include <strings.h>

#define NOTIFY_CFG_FILE "/notify.cfg"
#define WAKE_SHORT_MS   10000UL       // Wake = "10 s"
#define SD_RETRY_MS     60000UL       // after a failed SD sound, use the tone this long

namespace Notify {

Cfg cfg = {
  1,                                  // ver
  1,                                  // mention_muted: on
  { SRC_BUILTIN, SRC_BUILTIN, SRC_BUILTIN },
  WAKE_ON,                            // wake as before
  0, 0, 0,                            // quiet hours off, no DMs, not quiet now
  22 * 60, 7 * 60                     // 22:00 - 07:00 when turned on
};

void loadCfg() {
  File f = SPIFFS.open(NOTIFY_CFG_FILE, "r");
  if (!f) return;                     // defaults
  Cfg c = cfg;
  f.read((uint8_t*)&c, sizeof(c));    // a shorter (older) file leaves the rest at defaults
  f.close();
  if (c.ver != 1) return;
  for (int i = 0; i < EV_COUNT; i++) if (c.snd[i] >= SRC_COUNT) c.snd[i] = SRC_BUILTIN;
  if (c.wake >= WAKE_COUNT) c.wake = WAKE_ON;
  if (c.q_start >= 1440) c.q_start = 22 * 60;
  if (c.q_end >= 1440) c.q_end = 7 * 60;
  c.mention_muted = c.mention_muted ? 1 : 0;
  c.quiet_on = c.quiet_on ? 1 : 0;
  c.quiet_dms = c.quiet_dms ? 1 : 0;
  c.quiet_now = c.quiet_now ? 1 : 0;
  cfg = c;
}

void saveCfg() {
  File f = SPIFFS.open(NOTIFY_CFG_FILE, "w");
  if (!f) return;
  f.write((const uint8_t*)&cfg, sizeof(cfg));
  f.close();
}

// ---------------------------------------------------------------- mentions

static bool wordCh(char c) { return isalnum((unsigned char)c) || c == '_'; }

bool isMention(const char* text, const char* my_name) {
  if (!text || !text[0] || !my_name) return false;
  // Names and text keep UTF-8 (emoji, accents). Compare folded copies, so an
  // accent typed as a plain letter, or an emoji with or without U+FE0F,
  // still matches.
  char nm[48];
  Emo::foldKey(nm, sizeof(nm), my_name);
  char* s = nm;
  while (*s == ' ') s++;
  size_t n = strlen(s);
  while (n && s[n - 1] == ' ') s[--n] = 0;
  if (n == 0) return false;
  char tx[MD_TEXT_LEN * 2];
  Emo::foldKey(tx, sizeof(tx), text);

  // "@[Name]", as the MeshCore apps write a mention (exact, so any name works)
  for (const char* p = strstr(tx, "@["); p; p = strstr(p + 2, "@[")) {
    if (strncasecmp(p + 2, s, n) == 0 && p[2 + n] == ']') return true;
  }
  // the name as a whole word, any case ("@Name" too); needs two letters or
  // digits so a short or all-emoji name doesn't match everything
  int alnum = 0;
  for (size_t i = 0; i < n; i++) if (isalnum((unsigned char)s[i])) alnum++;
  if (n < 2 || alnum < 2) return false;
  for (const char* p = tx; *p; p++) {
    if (p != tx && wordCh(p[-1])) continue;
    if (strncasecmp(p, s, n) != 0) continue;
    if (wordCh(p[n])) continue;
    return true;
  }
  return false;
}

// ---------------------------------------------------------------- quiet hours

bool inQuietHours(UITask& ui) {
  if (!cfg.quiet_on || cfg.q_start == cfg.q_end) return false;
  const uint32_t e = ui.localEpoch();
  if (e < 1000000000UL) return false;      // clock not set yet: can't tell
  const uint16_t m = (uint16_t)((e % 86400UL) / 60);
  if (cfg.q_start < cfg.q_end) return m >= cfg.q_start && m < cfg.q_end;
  return m >= cfg.q_start || m < cfg.q_end;   // over midnight
}

bool quietActive(UITask& ui) { return cfg.quiet_now || inQuietHours(ui); }

// ---------------------------------------------------------------- sounds

const char* sdPath(Event ev) {
  switch (ev) {
    case EV_DM:      return SOUND_DIR "/dm.wav";
    case EV_MENTION: return SOUND_DIR "/mention.wav";
    default:         return SOUND_DIR "/channel.wav";
  }
}

static void builtin(DeckHW& hw, Event ev) {
  switch (ev) {
    case EV_DM:      hw.chimeDM(); break;
    case EV_MENTION: hw.chimeMention(); break;
    default:         hw.chimeMessage(); break;   // the classic message chime
  }
}

static uint32_t s_sd_fail_ms[EV_COUNT] = { 0, 0, 0 };

void play(UITask& ui, Event ev, bool preview) {
  DeckHW& hw = ui.hw;
  if (!hw.soundOn() || hw.volume() == 0) {
    if (preview) ui.toast("Sounds are off (Settings > Sounds / Volume)", C_YELLOW);
    return;
  }
  if (ui.voiceBusy()) {                    // the speaker belongs to the call
    if (preview) ui.toast("Not during a voice call", C_YELLOW);
    return;
  }
  const uint8_t src = cfg.snd[ev];
  if (src == SRC_OFF) {
    if (preview) ui.toast("This sound is off", C_FG_DIM);
    return;
  }
  if (hw.wavBusy()) {
    if (!preview) return;                  // a clip is already sounding for an earlier message
    hw.wavStop();
  }
  if (src == SRC_SD && (preview || !s_sd_fail_ms[ev] || millis() - s_sd_fail_ms[ev] > SD_RETRY_MS)) {
    char err[40];
    if (hw.wavPlay(sdPath(ev), err, sizeof(err))) { s_sd_fail_ms[ev] = 0; return; }
    s_sd_fail_ms[ev] = millis() | 1;
    ui.termLog(C_TERM_ERR, "sound: %s: %s - built-in tone instead", sdPath(ev), err);
    if (preview) {
      char t[64];
      snprintf(t, sizeof(t), "SD sound: %s - built-in tone", err);
      ui.toast(t, C_YELLOW);
    }
  }
  builtin(hw, ev);
}

void checkFiles(UITask& ui) {
  DeckHW& hw = ui.hw;
  if (hw.wavBusy()) hw.wavStop();
  if (!hw.sdBegin()) {
    hw.sdEnd();
    ui.termLog(C_TERM_ERR, "sounds: no SD card");
    ui.toast("No SD card", C_RED);
    return;
  }
  bool made = false;
  if (!SD.exists(SOUND_DIR)) {
    if (!SD.exists("/meshdeck")) SD.mkdir("/meshdeck");
    made = SD.mkdir(SOUND_DIR);
  }
  hw.sdEnd();
  if (made) ui.termLog(C_TERM_SYS, "sounds: created %s on the SD card", SOUND_DIR);
  ui.termLog(C_TERM_SYS, "sounds: WAV, PCM 8/16-bit, mono/stereo, 8-48 kHz, up to 4 s");
  static const char* const NAME[EV_COUNT] = { "DM", "channel", "mention" };
  int ok = 0;
  for (int i = 0; i < EV_COUNT; i++) {
    char err[40];
    // Opening it the way it will be played checks the header; stopped again
    // before the next UI loop, so nothing is heard.
    if (hw.wavPlay(sdPath((Event)i), err, sizeof(err))) {
      hw.wavStop();
      ok++;
      s_sd_fail_ms[i] = 0;
      ui.termLog(C_TERM_RX, "sounds: %s OK (%s)", sdPath((Event)i),
                 cfg.snd[i] == SRC_SD ? "in use" : "set the sound to SD file to use it");
    } else {
      ui.termLog(cfg.snd[i] == SRC_SD ? C_TERM_ERR : C_TERM_SYS, "sounds: %s: %s (%s sound)",
                 sdPath((Event)i), err, NAME[i]);
    }
  }
  char t[48];
  snprintf(t, sizeof(t), "SD sounds: %d of 3 OK - see Terminal", ok);
  ui.toast(t, ok ? C_GREEN : C_YELLOW);
}

// ---------------------------------------------------------------- wake

static uint32_t s_wake_ms = 0;            // millis() of a short wake, 0 = none
static uint32_t s_wake_act = 0;           // activity stamp it set

bool shortWakeOver(DeckHW& hw) {
  if (!s_wake_ms) return false;
  if (hw.lastActivityMillis() != s_wake_act) { s_wake_ms = 0; return false; }   // used since
  return millis() - s_wake_ms > WAKE_SHORT_MS;
}

static void wake(UITask& ui) {
  DeckHW& hw = ui.hw;
  const uint32_t idle = millis() - hw.lastActivityMillis();
  // asleep: dark, dimmed by Always-on clock, or still in a short wake nobody touched
  const bool asleep = !hw.isDisplayOn() ||
                      (ui.set.always_on && ui.set.timeout_s && idle > (uint32_t)ui.set.timeout_s * 1000) ||
                      (s_wake_ms && hw.lastActivityMillis() == s_wake_act);
  switch (cfg.wake) {
    case WAKE_SHORT:
      if (!hw.isDisplayOn()) hw.displayOn();
      hw.kickActivity();
      if (asleep) { s_wake_ms = millis() | 1; s_wake_act = hw.lastActivityMillis(); }
      break;
    case WAKE_OFF:
      if (!asleep) hw.kickActivity();      // in use: keep it on, as before
      break;
    default:                               // WAKE_ON: as before
      if (!hw.isDisplayOn()) hw.displayOn();
      hw.kickActivity();
      s_wake_ms = 0;
      break;
  }
}

// ---------------------------------------------------------------- incoming

void onMessage(UITask& ui, Event ev, bool muted, const char* toast, uint16_t col) {
  ui.requestDraw();
  // Muted channel (#6): stored and counted, but no popup, sound or wake-up,
  // unless it names us and mentions may alert there.
  if (muted && !(ev == EV_MENTION && cfg.mention_muted)) return;
  if (ui.current() != SCR_CHAT) ui.toast(toast, col);
  const bool let_through = cfg.quiet_dms && (ev == EV_DM || ev == EV_MENTION);
  if (quietActive(ui) && !let_through) return;   // no sound, no wake (SOS has its own alarm)
  play(ui, ev, false);
  wake(ui);
}

}  // namespace Notify

// ---------------------------------------------------------------- Settings > Notifications

enum NRow : int {
  NR_QUIETNOW = 0, NR_QUIET, NR_QFROM, NR_QUNTIL, NR_QDMS, NR_MENTMUTE, NR_WAKE,
  NR_SND_DM, NR_SND_CH, NR_SND_MEN, NR_CHECK, NR_COUNT
};

static const char* const NR_LABEL[NR_COUNT] = {
  "Quiet now", "Quiet hours", "  from", "  until", "Allow DMs in quiet hours",
  "Mentions in muted channels", "Wake screen on message",
  "DM sound", "Channel sound", "Mention sound", "Check SD sound files"
};

#define NR_ROW_H 18
#define NR_TOP   (STATUS_H + 4)
#define NR_VAL_W 110                      // touch: value column on the right

static Notify::Event rowEvent(int r) {
  return r == NR_SND_DM ? Notify::EV_DM : r == NR_SND_MEN ? Notify::EV_MENTION : Notify::EV_CHANNEL;
}
static bool isSoundRow(int r) { return r == NR_SND_DM || r == NR_SND_CH || r == NR_SND_MEN; }
static bool isStepRow(int r) { return r == NR_QFROM || r == NR_QUNTIL || r == NR_WAKE || isSoundRow(r); }

void NotifyScreen::enter() {
  if (_sel < 0 || _sel >= NR_COUNT) _sel = 0;
  _armed = false;
}

void NotifyScreen::draw() {
  using namespace Notify;
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Notifications");
  c.setTextSize(1);

  static const char* const SRC_NAME[SRC_COUNT] = { "built-in", "SD file", "off" };
  static const char* const WAKE_NAME[WAKE_COUNT] = { "on", "10 s", "off" };
  for (int r = 0; r < NR_COUNT; r++) {
    const int y = NR_TOP + r * NR_ROW_H;
    const bool sel = r == _sel;
    if (sel) c.fillRoundRect(2, y - 1, SCREEN_W - 4, NR_ROW_H - 1, 4, C_BG_RAISED);
    const bool dim = (r == NR_QFROM || r == NR_QUNTIL) && !cfg.quiet_on;
    c.setTextColor(dim ? C_FG_FAINT : sel ? C_FG : C_FG_DIM);
    c.setCursor(8, y + 4);
    c.print(NR_LABEL[r]);

    char v[24] = "";
    switch (r) {
      case NR_QUIETNOW: strcpy(v, cfg.quiet_now ? "on" : "off"); break;
      case NR_QUIET:
        if (!cfg.quiet_on) strcpy(v, "off");
        else strcpy(v, inQuietHours(ui) ? "on (quiet now)" : "on");
        break;
      case NR_QFROM:   snprintf(v, sizeof(v), "%02u:%02u", cfg.q_start / 60, cfg.q_start % 60); break;
      case NR_QUNTIL:  snprintf(v, sizeof(v), "%02u:%02u", cfg.q_end / 60, cfg.q_end % 60); break;
      case NR_QDMS:    strcpy(v, cfg.quiet_dms ? "yes" : "no"); break;
      case NR_MENTMUTE: strcpy(v, cfg.mention_muted ? "alert" : "silent"); break;
      case NR_WAKE:    strcpy(v, WAKE_NAME[cfg.wake < WAKE_COUNT ? cfg.wake : 0]); break;
      case NR_SND_DM: case NR_SND_CH: case NR_SND_MEN:
        strcpy(v, SRC_NAME[cfg.snd[rowEvent(r)] < SRC_COUNT ? cfg.snd[rowEvent(r)] : 0]);
        break;
      case NR_CHECK:   strcpy(v, ">"); break;
    }
    if (sel && isStepRow(r)) {
      char t[28];
      snprintf(t, sizeof(t), "< %s >", v);
      strcpy(v, t);
    }
    c.setTextColor(dim ? C_FG_FAINT : sel ? C_ACCENT : C_FG_FAINT);
    c.setCursor(SCREEN_W - 8 - (int)strlen(v) * 6, y + 4);
    c.print(v);
  }

  // what the highlighted row does
  char h[56];
  switch (_sel) {
    case NR_QUIETNOW: strcpy(h, "no message sounds/wake until off; SOS still sounds"); break;
    case NR_QUIET:
      if (ui.epochNow() < 1000000000UL) strcpy(h, "clock not set yet: quiet hours wait for it");
      else strcpy(h, "every day, local time; SOS still sounds");
      break;
    case NR_QFROM: case NR_QUNTIL: strcpy(h, "L/R = 30 min steps (time zone in Settings)"); break;
    case NR_QDMS:     strcpy(h, "DMs and mentions still sound and wake"); break;
    case NR_MENTMUTE: strcpy(h, "a line naming you in a muted channel"); break;
    case NR_WAKE:     strcpy(h, "on = until the screen timeout; 10 s = a look"); break;
    case NR_SND_DM: case NR_SND_CH: case NR_SND_MEN:
      snprintf(h, sizeof(h), "enter=test  SD: %s", Notify::sdPath(rowEvent(_sel)));
      break;
    default:          strcpy(h, "enter=check the card (details in Terminal)"); break;
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, SCREEN_H - 11);
  c.print(h);
}

void NotifyScreen::adjust(int dir) {
  using namespace Notify;
  switch (_sel) {
    case NR_QUIETNOW:
      cfg.quiet_now = !cfg.quiet_now;
      ui.toast(cfg.quiet_now ? "Quiet: no message sounds until turned off" : "Quiet now off",
               cfg.quiet_now ? C_PURPLE : C_FG_DIM);
      break;
    case NR_QUIET:    cfg.quiet_on = !cfg.quiet_on; break;
    case NR_QFROM:    cfg.q_start = (uint16_t)((cfg.q_start + 1440 + dir * 30) % 1440); break;
    case NR_QUNTIL:   cfg.q_end = (uint16_t)((cfg.q_end + 1440 + dir * 30) % 1440); break;
    case NR_QDMS:     cfg.quiet_dms = !cfg.quiet_dms; break;
    case NR_MENTMUTE: cfg.mention_muted = !cfg.mention_muted; break;
    case NR_WAKE:     cfg.wake = (uint8_t)((cfg.wake + WAKE_COUNT + dir) % WAKE_COUNT); break;
    case NR_SND_DM: case NR_SND_CH: case NR_SND_MEN: {
      uint8_t& s = cfg.snd[rowEvent(_sel)];
      s = (uint8_t)((s + SRC_COUNT + dir) % SRC_COUNT);
      break;
    }
    default: return;
  }
  saveCfg();
  ui.requestDraw();
}

void NotifyScreen::activate() {
  if (isSoundRow(_sel)) Notify::play(ui, rowEvent(_sel), true);
  else if (_sel == NR_CHECK) Notify::checkFiles(ui);
  else adjust(1);
  ui.requestDraw();
}

bool NotifyScreen::key(uint8_t k) {
  if (k == 0x0D || k == ' ') { activate(); return true; }
  return false;                           // backspace = back
}

bool NotifyScreen::nav(NavEvent e) {
  switch (e) {
    case NAV_UP:     if (_sel > 0) _sel--; _armed = false; return true;
    case NAV_DOWN:   if (_sel < NR_COUNT - 1) _sel++; _armed = false; return true;
    case NAV_LEFT:   adjust(-1); return true;
    case NAV_RIGHT:  adjust(1); return true;
    case NAV_SELECT: activate(); return true;
    default:         return false;
  }
}

// A tap highlights a row; a second tap acts on it. On a highlighted row with
// choices, the left part of the value steps back and the rest steps forward.
bool NotifyScreen::touch(const TouchEvent& e) {
  if (e.kind != TouchEvent::TAP) return false;   // swipe right = back
  if (e.y < NR_TOP || e.y >= NR_TOP + NR_COUNT * NR_ROW_H) return true;
  const int r = (e.y - NR_TOP) / NR_ROW_H;
  if (r != _sel || !_armed) { _sel = r; _armed = true; ui.requestDraw(); return true; }
  if (isStepRow(r) && e.x >= SCREEN_W - NR_VAL_W) adjust(e.x < SCREEN_W - NR_VAL_W * 2 / 3 ? -1 : 1);
  else activate();
  return true;
}
