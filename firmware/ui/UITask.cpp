#include "UITask.h"
#include "../AsyncSave.h"
#include "../Battery.h"
#include "../MyMesh.h"
#include "AllScreens.h"
#include "TimeZones.h"
#include "BatteryLog.h"
#include "GpsPower.h"
#include "TrafficLog.h"
#include "LockScreen.h"
#include "CoverageLog.h"
#include "SosAlerts.h"
#include "Notify.h"
#include "Emoji.h"
#include "Display.h"
#include "Find.h"
#include <helpers/TxtDataHelpers.h>
#include <helpers/AdvertDataHelpers.h>
#include <helpers/ChannelDetails.h>
#include <helpers/sensors/LocationProvider.h>
#include <Utils.h>
#include <SPIFFS.h>
#include <RTClib.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <stdarg.h>
#include <errno.h>
#include <math.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <mbedtls/platform.h>
#include <WebServer.h>
#include <time.h>
#include <HTTPClient.h>
#include <SD.h>

static void wifiBegin(const char* ssid, const char* pass);   // below, with wifiConnect()

#define SETTINGS_FILE "/meshdeck_set.bin"
#define SD_SETTINGS_FILE "/meshdeck/config.bin"   // SD backup, survives a flash wipe (#12)
#define ROOM_CRED_FILE "/meshdeck_rooms.bin"
#define ROOM_CRED_MAGIC 0x524D4331u  // "RMC1"

// ---------------------------------------------------------------- text utils
// sanitizeAscii / ellipsize give plain ASCII for places that count characters
// (fixed-width layouts, files, logs). Chat text, names and toasts keep UTF-8:
// the canvas draws it (Emoji.h).

// One non-ASCII source character -> ASCII in out (at most as many chars as it
// had bytes, so in-place use is safe). Returns bytes used.
static int foldOne(const unsigned char* r, char* out, int* olen) {
  const unsigned char c = *r;
  if (c >= 0xC2 && c <= 0xF4) {
    uint32_t cp;
    const int n = Emo::decode((const char*)r, cp);
    if (cp == 0xFFFE) {                         // cut short: skip what is there
      int k = 1;
      while (k < 4 && (r[k] & 0xC0) == 0x80) k++;
      out[0] = '?';
      *olen = 1;
      return k;
    }
    if (cp == 0x200D || Emo::invisible(cp)) { *olen = 0; return n; }   // joiners, selectors
    const char* f = Emo::fold(cp);
    const int fl = f ? (int)strlen(f) : 0;
    if (f && fl <= n) { memcpy(out, f, fl); *olen = fl; }
    else { out[0] = '?'; *olen = 1; }
    return n;
  }
  out[0] = '?';                                 // Latin-1 / lone continuation / other high bytes
  *olen = 1;
  return 1;
}

void sanitizeAscii(char* s) {
  if (!s) return;
  char* w = s;
  const unsigned char* r = (const unsigned char*)s;
  while (*r) {
    unsigned char c = *r;
    if (c >= 0x20 && c <= 0x7E) {
      *w++ = (char)c;
      r++;
    } else if (c == '\n' || c == '\t') {
      *w++ = ' ';
      r++;
    } else if (c >= 0x80) {
      char f[4];
      int fl;
      r += foldOne(r, f, &fl);
      for (int i = 0; i < fl; i++) *w++ = f[i];
    } else {
      r++;                                      // drop other controls
    }
  }
  *w = 0;
}

void ellipsize(char* dst, size_t dst_sz, const char* src) {
  if (!dst || dst_sz == 0) return;
  if (!src) { dst[0] = 0; return; }
  // Sanitize into dst first (printable ASCII only)
  size_t wi = 0;
  const unsigned char* r = (const unsigned char*)src;
  while (*r && wi + 1 < dst_sz) {
    unsigned char c = *r;
    if (c >= 0x20 && c <= 0x7E) {
      dst[wi++] = (char)c;
      r++;
    } else if (c == '\n' || c == '\t') {
      dst[wi++] = ' ';
      r++;
    } else if (c >= 0x80) {
      char f[4];
      int fl;
      const int n = foldOne(r, f, &fl);
      if (wi + fl >= dst_sz) break;             // doesn't fit whole: stop here
      r += n;
      for (int i = 0; i < fl; i++) dst[wi++] = f[i];
    } else {
      r++;
    }
  }
  dst[wi] = 0;
  // Ellipsize only if the source had more than fits. Text that exactly fills
  // the buffer is complete and stays as it is.
  if (*r && dst_sz >= 4) {
    size_t keep = dst_sz - 4;  // room for "..." + NUL
    if (keep > wi) keep = wi;
    dst[keep] = '.';
    dst[keep + 1] = '.';
    dst[keep + 2] = '.';
    dst[keep + 3] = 0;
  }
}

// draws wrapped UTF-8 text (emoji as bitmaps, see Emoji.h); returns pixel height used
static int richTextInternal(GFXcanvas16* cv, int x, int y, int max_w, const char* text,
                            uint16_t color, int ts, bool render) {
  int cw = 6 * ts, ch = 8 * ts;
  int line_h = ch + 2;
  int cx = 0, cy = 0;
  const char* p = text;
  if (cv && render) {
    cv->setTextSize(ts);
    cv->setTextColor(color);
    cv->setTextWrap(false);
  }
  while (*p) {
    if (*p == '\n') { cx = 0; cy += line_h; p++; continue; }
    if (*p == ' ') {
      if (cx != 0) cx += cw;
      p++;
      continue;
    }
    // measure the next word (whole characters / emoji) for the wrap decision
    const char* q = p;
    int wpx = 0;
    while (*q && *q != ' ' && *q != '\n') {
      int px;
      int n = Emo::cluster(q, ts, &px);
      if (n <= 0) break;
      q += n;
      wpx += px;
    }
    if (q == p) { p++; continue; }
    if (cx != 0 && cx + wpx > max_w && wpx <= max_w) { cx = 0; cy += line_h; }
    while (p < q) {
      int px;
      int n = Emo::cluster(p, ts, &px);
      if (n <= 0) { p = q; break; }
      if (cx > 0 && cx + px > max_w) { cx = 0; cy += line_h; }
      if (render && cv) {
        cv->setCursor(x + cx, y + cy);
        for (int i = 0; i < n; i++) cv->write((uint8_t)p[i]);
      }
      cx += px;
      p += n;
    }
  }
  return cy + line_h;
}

int drawRichText(GFXcanvas16& cv, int x, int y, int max_w, const char* text,
                 uint16_t color, int ts) {
  return richTextInternal(&cv, x, y, max_w, text, color, ts, true);
}

int measureRichTextHeight(GFXcanvas16& cv, int max_w, const char* text, int ts) {
  return richTextInternal(nullptr, 0, 0, max_w, text, 0, ts, false);
}

// ---------------------------------------------------------------- UITask

UITask::UITask(mesh::MainBoard* board, BaseSerialInterface* serial)
    : AbstractUITask(board, serial) {
  memset(_screens, 0, sizeof(_screens));
  memset(&set, 0, sizeof(set));
  memset(&trace, 0, sizeof(trace));
  _toast[0] = 0;
  _qr_url[0] = 0;
  _qr_title[0] = 0;
}

void UITask::earlyInit() {
  // load settings early (SPIFFS not up yet -> defaults; re-loaded in begin())
  set.magic = DECKSET_MAGIC;
  set.brightness = 255;
  set.timeout_s = 60;         // sleep the screen after 60s idle (saves battery; #4)
  set.sounds = 1;
  set.volume = 6;
  set.flip = 0;
  set.always_on = 0;
  set.man_lat = set.man_lon = 0;
  set.touch_map = 2;          // correct T-Deck landscape mapping (swap XY + mirror)
  set.room_login_tries = AUTO_LOGIN_TRIES_DEFAULT;

  hw.begin(false);

  GFXcanvas16& c = cv();
  c.fillScreen(C_BG);
  c.setTextColor(C_ACCENT);
  c.setTextSize(4);
  c.setCursor(58, 92);
  c.print("MeshDeck");
  c.setTextSize(1);
  c.setTextColor(C_FG_DIM);
  c.setCursor(96, 132);
  c.print("MeshCore for T-Deck  v" MESHDECK_VERSION);
  c.setCursor(122, 150);
  c.print("starting radio...");
  hw.push();

  _term = (TermLine*)heap_caps_malloc(sizeof(TermLine) * TERM_LINES, MALLOC_CAP_SPIRAM);
  if (!_term) _term = (TermLine*)malloc(sizeof(TermLine) * TERM_LINES);
  memset(_noise, -128, sizeof(_noise));
  memset(_chan, 0, sizeof(_chan));
}

void UITask::bootStatus(const char* msg) {
  GFXcanvas16& c = cv();
  c.fillRect(0, 144, SCREEN_W, 16, C_BG);
  c.setTextSize(1);
  c.setTextColor(C_FG_DIM);
  c.setCursor((SCREEN_W - (int)strlen(msg) * 6) / 2, 150);
  c.print(msg);
  hw.push();
  Serial.println(msg);
}

void UITask::fatalError(const char* msg) {
  GFXcanvas16& c = cv();
  c.fillScreen(C_BG);
  c.setTextSize(2);
  c.setTextColor(C_RED);
  c.setTextWrap(true);              // long messages continue on the next line
  c.setCursor(20, 100);
  c.print("ERROR: ");
  c.print(msg);
  hw.push();
}

// Accept the current layout and the original 28-byte one (files saved before
// #26). Bytes an older file doesn't have are left zeroed, so new fields start
// at 0 / off. Requiring an exact sizeof() match would reset every setting the
// first time the struct grows.
static bool readSettings(File& f, DeckSettings& out) {
  DeckSettings tmp;
  memset(&tmp, 0, sizeof(tmp));
  int n = f.read((uint8_t*)&tmp, sizeof(tmp));
  if (n < DECKSET_V1_SIZE || tmp.magic != DECKSET_MAGIC) return false;
  out = tmp;
  return true;
}

void UITask::begin(MyMesh* m, SensorManager* s, NodePrefs* p) {
  mesh = m;
  sensors = s;
  prefs = p;

  // load persisted settings now that SPIFFS is mounted
  bool loaded = false;
  File f = SPIFFS.open(SETTINGS_FILE, "r");
  if (f) {
    loaded = readSettings(f, set);
    f.close();
  }
  // If SPIFFS held no valid config (fresh flash, or wiped by a Launcher reflash)
  // restore from the SD backup and re-seed SPIFFS, so the first-boot wizard is
  // skipped and the node comes back exactly as it was. (#12)
  if (!loaded && hw.sdBegin()) {
    File s = SD.open(SD_SETTINGS_FILE, "r");
    if (s) {
      loaded = readSettings(s, set);
      s.close();
    }
    hw.sdEnd();
    if (loaded) {
      File w = SPIFFS.open(SETTINGS_FILE, "w");
      if (w) { w.write((uint8_t*)&set, sizeof(set)); w.close(); }
    }
  }
  // Migrate old saves off the wrong touch mapping: map 0 (landscape-direct) is
  // never correct on the T-Deck GT911, so treat a stored 0 as "use the default".
  if (set.touch_map == 0) set.touch_map = 2;
  applySettings();

  pins.load(hw);                       // map pins: SPIFFS, or the SD mirror (#25)
  trails.begin(hw);                    // close a trail cut off by a power loss (roadmap 14)

  // Bluetooth companion: main.cpp starts it; turn it back off if the user
  // switched it off in the Quick panel (#19)
  if (!loadBluetoothOn() && _serial) {
    _serial->disable();
    termLog(C_TERM_SYS, "bluetooth: off (turn on in the Quick panel)");
  }

  CovLog::begin(*this);                // coverage log on/off (SPIFFS /coverage.cfg)

  // WiFi: reconnect to the saved network on boot (T-Deck Plus)
  loadWifi();
  if (_wifi_want && _wifi_ssid[0]) wifiBegin(_wifi_ssid, _wifi_pass);

  store.begin();
  mutes.load();
  reacts.begin();
  Emo::recentLoad();
  cprefs.load();                  // contact nicknames, list sort, clean-up (/ctprefs.cfg)
  dtrack.bind(&store);
  loadDmRetries();
  loadRoomCreds();
  Sos::loadCfg();                 // incoming SOS alert options (/sos.cfg)
  Notify::loadCfg();              // mentions, sounds, wake, quiet hours (/notify.cfg)
  Display::loadCfg();             // theme and text size (/display.cfg)
  Display::apply(*this);
  Find::loadCfg();                // Find my T-Deck code word (/find.cfg)
  // Auto-login saved rooms a few seconds after boot (mesh + paths settle)
  if (_room_cred_n > 0) _auto_login_at = millis() + 8000;

  _screens[SCR_HOME]      = new HomeScreen(*this);
  _screens[SCR_APPS]      = new AppsScreen(*this);
  _screens[SCR_CHAT]      = new ChatScreen(*this);
  _screens[SCR_CONTACTS]  = new ContactsScreen(*this);
  _screens[SCR_MAP]       = new MapScreen(*this);
  _screens[SCR_NEWMAPS]   = new NewMapsScreen(*this);
  _screens[SCR_LASTHEARD] = new LastHeardScreen(*this);
  _screens[SCR_REPEATERS] = new RepeatersScreen(*this);
  _screens[SCR_TRACE]     = new TraceScreen(*this);
  _screens[SCR_NOISE]     = new NoiseScreen(*this);
  _screens[SCR_TERMINAL]  = new TerminalScreen(*this);
  _screens[SCR_SETTINGS]  = new SettingsScreen(*this);
  _screens[SCR_QR]        = new QRScreen(*this);
  _screens[SCR_ONBOARD]   = new OnboardScreen(*this);
  _screens[SCR_DIAG]      = new DiagScreen(*this);
  _screens[SCR_SOS]       = new SOSScreen(*this);
  _screens[SCR_MAPDL]     = new MapDownloadScreen(*this);
  _screens[SCR_WIFI]      = new WifiScreen(*this);
  _screens[SCR_CHANNELS]  = new ChannelsScreen(*this);
  _screens[SCR_VOICE]     = new VoiceScreen(*this);
  _screens[SCR_GPS]       = new GpsInfoScreen(*this);
  _screens[SCR_PINS]      = new PinsScreen(*this);
  _screens[SCR_FILES]     = new FilesScreen(*this);
  _screens[SCR_UPDATE]    = new UpdateScreen(*this);
  _screens[SCR_TRAILS]    = new TrailsScreen(*this);
  _screens[SCR_TZ]        = new TimeZoneScreen(*this);
  _screens[SCR_BATTERY]   = new BatteryScreen(*this);
  _screens[SCR_TRAFFIC]   = new TrafficScreen(*this);
  _lock = new LockScreen(*this);
  _lock->load();
  _screens[SCR_QUICK]     = new QuickScreen(*this);
  _screens[SCR_TELEMETRY] = new TelemetryScreen(*this);
  _screens[SCR_BACKUP]    = new BackupScreen(*this, false);
  _screens[SCR_RESTORE]   = new BackupScreen(*this, true);
  _screens[SCR_SOSALERT]  = new SosAlertScreen(*this);
  _screens[SCR_NOTIFY]    = new NotifyScreen(*this);
  _screens[SCR_DISPLAY]   = new DisplayScreen(*this);
  _screens[SCR_FIND]      = new FindScreen(*this);


  termLog(C_TERM_SYS, "MeshDeck v%s on MeshCore %s", MESHDECK_VERSION, FIRMWARE_VERSION);
#ifdef MESHDECK_BETA
  termLog(C_TERM_SYS, "beta build: Codec2 voice (LGPL-2.1) - see THIRD_PARTY.md");
#endif
  // NOTE: format the floats separately - StrHelper::ftoa returns a shared static
  // buffer, so calling it twice in one printf would print the same value twice.
  {
    char fq[16], bw[16];
    snprintf(fq, sizeof(fq), "%.3f", prefs->freq);
    snprintf(bw, sizeof(bw), "%.1f", prefs->bw);
    termLog(C_TERM_SYS, "node: %s  freq: %s MHz sf%d bw%s", prefs->node_name, fq, (int)prefs->sf, bw);
  }
  termLog(C_TERM_SYS, "type 'help' for commands");
  termLog(hw.hasKeyboard() ? C_TERM_SYS : C_TERM_ERR,
          "keyboard (0x55): %s", hw.hasKeyboard() ? "detected" : "NOT detected");
  termLog(hw.hasTouch() ? C_TERM_SYS : C_TERM_ERR,
          "touch (GT911): %s", hw.hasTouch() ? "detected" : "NOT detected");

  // show the home screen straight away, before any optional extras.
  // On a fresh flash / factory reset (configured==0) show the radio-preset
  // onboarding first so the user picks a mesh-compatible preset.
  _booted = true;
  _cur = set.configured ? SCR_HOME : SCR_ONBOARD;
  _screens[_cur]->enter();
  if (_cur == SCR_HOME) _lock->lockNow();   // a restart must not get past the lock (no-op when off)
  drawAll();
  _dirty = true;

  // load high-detail map packs from SD, if a card is present
  int packs = sdmaps.load(hw);
  if (packs > 0) {
    for (int i = 0; i < packs; i++) {
      const SDMapPack* p = sdmaps.pack(i);
      termLog(C_TERM_SYS, "map pack: %s (%u pts, %u places)", p->filename, p->npts, p->ncities);
    }
  } else if (packs == 0) {
    termLog(C_TERM_SYS, "sd card: no classic .mdm packs in /meshdeck-maps");
  }

  int npacks = newmaps.load(hw);
  if (npacks > 0) {
    for (int i = 0; i < npacks; i++) {
      const NewMapPack* p = newmaps.pack(i);
      termLog(C_TERM_SYS, "newmap: %s v%u (%u pts, %u feats, %u labels)",
              p->filename, (unsigned)p->format, p->n_points, p->n_feats, p->n_labels);
      if (p->format == 1)
        termLog(C_TERM_SYS, "newmap: %s is MDV1 - rebuild with gen_newmap.py for full routes",
                p->filename);
    }
  } else if (npacks == 0) {
    termLog(C_TERM_SYS, "sd card: no NewMaps .mdv packs in /meshdeck-maps");
  }

  // No startup tones - boot stays quiet. Message/error/UI beeps honor Settings -> Sound.
}

void UITask::reloadSDMaps() {
  int packs = sdmaps.load(hw);
  int npacks = newmaps.load(hw);
  char buf[48];
  if (packs < 0 && npacks < 0) snprintf(buf, sizeof(buf), "No SD card found");
  else snprintf(buf, sizeof(buf), "%d mdm + %d mdv packs",
                packs < 0 ? 0 : packs, npacks < 0 ? 0 : npacks);
  toast(buf, (packs > 0 || npacks > 0) ? C_GREEN : C_YELLOW);
  termLog(C_TERM_SYS, "%s", buf);
}

void UITask::saveSettings() {
  File f = SPIFFS.open(SETTINGS_FILE, "w");
  if (f) {
    f.write((uint8_t*)&set, sizeof(set));
    f.close();
  }
  // Also mirror to SD so the config survives a flash wipe - e.g. reflashing via
  // bmorcelli's Launcher, which erases SPIFFS. Auto-restored on next boot. (#12)
  if (hw.sdBegin()) {
    SD.mkdir("/meshdeck");
    File s = SD.open(SD_SETTINGS_FILE, FILE_WRITE);
    if (s) { s.write((uint8_t*)&set, sizeof(set)); s.close(); }
    hw.sdEnd();
  }
}

void UITask::applySettings() {
  if (set.brightness < 30) set.brightness = 200;   // never allow a black screen from a bad value
  // Sanitise the sleep timeout: only a known-good value is allowed, so a stray/
  // corrupt setting can never make the screen blank itself right after boot.
  {
    bool ok = false;
    const uint16_t valid[] = {0, 15, 30, 60, 120, 300};
    for (uint16_t v : valid) if (set.timeout_s == v) ok = true;
    if (!ok) set.timeout_s = 0;
  }
  hw.setBacklight(set.brightness);
  if (set.kb_light >= KBL_LEVELS) set.kb_light = 0;
  if (set.kb_light) hw.setKbLight(kbLightDuty(set.kb_light));   // 0: leave it to Alt+B
  hw.setSound(set.sounds != 0, set.volume);
  hw.setRotationFlip(set.flip != 0);
  hw.setTouchMap(set.touch_map);
  if (set.tb_speed < 1 || set.tb_speed > 5) set.tb_speed = 3;   // default: medium
  // speed 1..5  ->  pulses-per-step 5,4,3,2,1  (higher speed = fewer pulses)
  hw.setTrackballStep(6 - set.tb_speed);
  if (set.room_login_tries < 1 || set.room_login_tries > AUTO_LOGIN_TRIES_MAX)
    set.room_login_tries = AUTO_LOGIN_TRIES_DEFAULT;
  if (set.man_lat != 0 || set.man_lon != 0) {
    if (sensors && sensors->node_lat == 0 && sensors->node_lon == 0) {
      sensors->node_lat = set.man_lat / 1000000.0;
      sensors->node_lon = set.man_lon / 1000000.0;
    }
  }
}

// ---------------------------------------------------------------- navigation

void UITask::go(ScreenId id) {
  if (id == _cur) return;
  if (_screens[_cur]) _screens[_cur]->leave();
  if (_stack_len < 8) _stack[_stack_len++] = _cur;
  _cur = id;
  _sym_badge_x = -1;                 // drawn again by the new screen's status bar
  _screens[_cur]->enter();
  _dirty = true;
}

void UITask::back() {
  if (_screens[_cur]) _screens[_cur]->leave();
  _sym_badge_x = -1;                 // drawn again by the next screen's status bar
  if (_stack_len > 0) {
    _cur = _stack[--_stack_len];
    _screens[_cur]->enter();
  } else if (_cur != SCR_HOME) {
    _cur = SCR_HOME;
    _screens[_cur]->enter();
  }
  _dirty = true;
}

void UITask::goHome() {
  if (_screens[_cur]) _screens[_cur]->leave();
  _stack_len = 0;
  _cur = SCR_HOME;
  _screens[_cur]->enter();
  _dirty = true;
}

void UITask::toast(const char* msg, uint16_t color) {
  Emo::copy(_toast, sizeof(_toast), msg);
  Emo::clean(_toast);     // UTF-8 kept (emoji in names); controls / broken bytes cleaned
  _toast_color = color;
  _toast_until = millis() + 2600;
  _dirty = true;
}

void UITask::openThread(int thread_idx) {
  _pending_thread = thread_idx;
  if (_cur != SCR_CHAT) go(SCR_CHAT);
  else { _screens[SCR_CHAT]->enter(); _dirty = true; }
}

// ---- channels ----
// Occupied = non-empty name or non-zero secret (companion delete clears both).
static bool channelSlotOccupied(const ChannelDetails& ch) {
  if (ch.name[0]) return true;
  for (int i = 0; i < (int)sizeof(ch.channel.secret); i++)
    if (ch.channel.secret[i]) return true;
  return false;
}

static int secretByteLen(const ChannelDetails& ch) {
  // 256-bit if any of the upper 16 bytes are set; else 128-bit (or empty)
  bool upper = false;
  for (int i = 16; i < 32; i++) if (ch.channel.secret[i]) { upper = true; break; }
  if (upper) return 32;
  for (int i = 0; i < 16; i++) if (ch.channel.secret[i]) return 16;
  return 0;
}

// Known MeshCore public group PSK (base64 of 16 bytes) - same as MyMesh boot seed
static const char* kPublicGroupPskB64 = "izOH6cXN6mrJ5e26oRXNcg==";

// Local base64 (avoid including base64.hpp here - its bodies live in the header
// and would clash with BaseChatMesh's translation unit at link time).
static int b64Val(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

static int encodeB64(const uint8_t* in, int in_len, char* out, int out_cap) {
  static const char* T =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  int oi = 0;
  for (int i = 0; i < in_len; i += 3) {
    int rem = in_len - i;
    uint32_t v = ((uint32_t)in[i]) << 16;
    if (rem > 1) v |= ((uint32_t)in[i + 1]) << 8;
    if (rem > 2) v |= (uint32_t)in[i + 2];
    if (oi + 4 >= out_cap) return -1;
    out[oi++] = T[(v >> 18) & 63];
    out[oi++] = T[(v >> 12) & 63];
    out[oi++] = (rem > 1) ? T[(v >> 6) & 63] : '=';
    out[oi++] = (rem > 2) ? T[v & 63] : '=';
  }
  out[oi] = 0;
  return oi;
}

static int decodeB64(const char* in, uint8_t* out, int out_max) {
  int oi = 0;
  int val = 0, valb = -8;
  for (const char* p = in; *p; p++) {
    if (*p == '=' || *p == ' ' || *p == '\n' || *p == '\t') {
      if (*p == '=') break;
      continue;
    }
    int d = b64Val(*p);
    if (d < 0) return -1;
    val = (val << 6) | d;
    valb += 6;
    if (valb >= 0) {
      if (oi >= out_max) return -1;
      out[oi++] = (uint8_t)((val >> valb) & 0xFF);
      valb -= 8;
    }
  }
  return oi;
}

static bool decodeChannelPsk(const char* psk_base64, uint8_t* secret_out, int& seclen_out) {
  char psk[68];
  StrHelper::strncpy(psk, psk_base64 ? psk_base64 : "", sizeof(psk));
  // strip whitespace
  int w = 0;
  for (int r = 0; psk[r]; r++)
    if (psk[r] != ' ' && psk[r] != '\n' && psk[r] != '\t') psk[w++] = psk[r];
  psk[w] = 0;
  if (!psk[0]) return false;
  // pad to multiple of 4 (T-Deck keyboard can't type '=')
  while ((w % 4) != 0 && w < (int)sizeof(psk) - 1) psk[w++] = '=';
  psk[w] = 0;
  memset(secret_out, 0, 32);
  int len = decodeB64(psk, secret_out, 32);
  if (len != 16 && len != 32) return false;
  seclen_out = len;
  return true;
}

static void hashtagSecret(const char* name, uint8_t secret16[16]) {
  char tag[40];
  if (name && name[0] == '#')
    StrHelper::strncpy(tag, name, sizeof(tag));
  else
    snprintf(tag, sizeof(tag), "#%s", name && name[0] ? name : "channel");
  uint8_t hash[32];
  mesh::Utils::sha256(hash, sizeof(hash), (const uint8_t*)tag, (int)strlen(tag));
  memcpy(secret16, hash, 16);
}

static void randomSecret16(uint8_t secret16[16]) {
  esp_fill_random(secret16, 16);
}

static void syncChannelThreadTitle(MessageStore& store, int mesh_idx, const char* name) {
  for (int i = 0; i < store.numThreads(); i++) {
    DeckThread* t = store.thread(i);
    if (t && t->kind == TK_CHANNEL && t->channel_idx == (uint8_t)mesh_idx) {
      StrHelper::strncpy(t->title, name && name[0] ? name : "?", sizeof(t->title));
    }
  }
}

int UITask::channelCount() {
  if (!mesh) return 0;
  int n = 0;
  ChannelDetails ch;
  for (int i = 0; i < MAX_GROUP_CHANNELS; i++) {
    if (!mesh->getChannel(i, ch)) break;
    if (channelSlotOccupied(ch)) n++;
  }
  return n;
}

int UITask::channelSlotAt(int list_idx) {
  if (!mesh || list_idx < 0) return -1;
  ChannelDetails ch;
  int seen = 0;
  for (int i = 0; i < MAX_GROUP_CHANNELS; i++) {
    if (!mesh->getChannel(i, ch)) break;
    if (!channelSlotOccupied(ch)) continue;
    if (seen == list_idx) return i;
    seen++;
  }
  return -1;
}

bool UITask::channelNameAt(int mesh_idx, char* out, size_t sz) {
  ChannelDetails ch;
  if (!mesh || !mesh->getChannel(mesh_idx, ch) || !channelSlotOccupied(ch)) return false;
  if (ch.name[0]) StrHelper::strncpy(out, ch.name, sz);
  else StrHelper::strncpy(out, "(unnamed)", sz);
  return true;
}

bool UITask::channelKeyBase64(int mesh_idx, char* out, size_t sz) {
  ChannelDetails ch;
  if (!out || sz < 8 || !mesh || !mesh->getChannel(mesh_idx, ch)) return false;
  int seclen = secretByteLen(ch);
  if (seclen <= 0) {
    out[0] = 0;
    return false;
  }
  // 32 bytes -> 44 b64 chars + NUL; 16 -> 24 + NUL
  return encodeB64(ch.channel.secret, seclen, out, (int)sz) > 0;
}

bool UITask::channelKeyHex(int mesh_idx, char* out, size_t sz) {
  ChannelDetails ch;
  if (!out || !mesh || !mesh->getChannel(mesh_idx, ch)) return false;
  int seclen = secretByteLen(ch);
  if (seclen <= 0 || sz < (size_t)(seclen * 2 + 1)) {
    if (out && sz) out[0] = 0;
    return false;
  }
  static const char* H = "0123456789abcdef";
  for (int i = 0; i < seclen; i++) {
    out[i * 2]     = H[(ch.channel.secret[i] >> 4) & 0xF];
    out[i * 2 + 1] = H[ch.channel.secret[i] & 0xF];
  }
  out[seclen * 2] = 0;
  return true;
}

static int urlEncodeComponent(const char* in, char* out, int out_cap) {
  static const char* H = "0123456789ABCDEF";
  int oi = 0;
  for (const unsigned char* p = (const unsigned char*)in; *p; p++) {
    unsigned char c = *p;
    bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
    if (safe) {
      if (oi + 1 >= out_cap) return -1;
      out[oi++] = (char)c;
    } else if (c == ' ') {
      if (oi + 1 >= out_cap) return -1;
      out[oi++] = '+';
    } else {
      if (oi + 3 >= out_cap) return -1;
      out[oi++] = '%';
      out[oi++] = H[c >> 4];
      out[oi++] = H[c & 0xF];
    }
  }
  if (oi >= out_cap) return -1;
  out[oi] = 0;
  return oi;
}

bool UITask::channelShareUrl(int mesh_idx, char* out, size_t sz) {
  // meshcore://channel/add?name=<enc>&secret=<hex>
  if (!out || sz < 48) return false;
  char nm[32], hex[68], enc[96];
  if (!channelNameAt(mesh_idx, nm, sizeof(nm))) return false;
  if (!channelKeyHex(mesh_idx, hex, sizeof(hex))) return false;
  if (urlEncodeComponent(nm, enc, sizeof(enc)) < 0) return false;
  int n = snprintf(out, sz, "meshcore://channel/add?name=%s&secret=%s", enc, hex);
  return n > 0 && (size_t)n < sz;
}

bool UITask::contactShareUrl(const uint8_t* pub_key, const char* name, uint8_t type,
                             char* out, size_t sz) {
  // meshcore://contact/add?name=<enc>&public_key=<64 hex>&type=<n> (MeshCore docs/qr_codes.md)
  if (!pub_key || !out || sz < 120) return false;
  char hex[PUB_KEY_SIZE * 2 + 1], enc[100];
  mesh::Utils::toHex(hex, pub_key, PUB_KEY_SIZE);
  for (char* p = hex; *p; p++)
    if (*p >= 'A' && *p <= 'F') *p = (char)(*p - 'A' + 'a');
  if (urlEncodeComponent(name && name[0] ? name : "Contact", enc, sizeof(enc)) < 0) return false;
  int n = snprintf(out, sz, "meshcore://contact/add?name=%s&public_key=%s&type=%u",
                   enc, hex, (unsigned)(type ? type : ADV_TYPE_CHAT));
  return n > 0 && (size_t)n < sz;
}

const char* UITask::threadTitle(const DeckThread* t) const {
  if (!t) return "?";
  if (t->kind == TK_CONTACT) {
    const char* nk = cprefs.nick(t->pub_prefix);
    if (nk) return nk;
  }
  return t->title;
}

int UITask::findChannelBySecret(const uint8_t* secret, int seclen) {
  if (!mesh || !secret || (seclen != 16 && seclen != 32)) return -1;
  ChannelDetails ch;
  for (int i = 0; i < MAX_GROUP_CHANNELS; i++) {
    if (!mesh->getChannel(i, ch)) break;
    if (!channelSlotOccupied(ch)) continue;
    int have = secretByteLen(ch);
    if (have != seclen) continue;
    if (memcmp(ch.channel.secret, secret, seclen) == 0) return i;
  }
  return -1;
}

bool UITask::channelIsPublic(int mesh_idx) {
  char b64[48];
  if (!channelKeyBase64(mesh_idx, b64, sizeof(b64))) return false;
  return strcmp(b64, kPublicGroupPskB64) == 0;
}

void UITask::openChannel(int channel_idx) {
  ChannelDetails ch;
  if (!mesh || !mesh->getChannel(channel_idx, ch) || !channelSlotOccupied(ch)) {
    toast("No such channel", C_RED);
    return;
  }
  DeckThread* t = store.forChannel((uint8_t)channel_idx, ch.name[0] ? ch.name : "channel");
  if (t) openThread(store.indexOf(t));
}

// ---- mute / block (roadmap #6) ----

uint32_t UITask::channelMuteKey(int mesh_idx) {
  ChannelDetails ch;
  if (!mesh || mesh_idx < 0 || !mesh->getChannel(mesh_idx, ch) || !channelSlotOccupied(ch))
    return 0;
  // FNV-1a over the secret: identifies the channel itself, not its slot
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < sizeof(ch.channel.secret); i++) {
    h ^= ch.channel.secret[i];
    h *= 16777619u;
  }
  return h ? h : 1;
}

bool UITask::channelMuted(int mesh_idx) {
  return mutes.channelMuted(channelMuteKey(mesh_idx));
}

void UITask::setChannelMuted(int mesh_idx, bool on) {
  uint32_t k = channelMuteKey(mesh_idx);
  if (!k) { toast("No such channel", C_RED); return; }
  if (!mutes.setChannelMuted(k, on)) {
    toast("Mute list full (16)", C_YELLOW);
    return;
  }
  toast(on ? "Channel muted" : "Channel unmuted", on ? C_FG_DIM : C_GREEN);
}

bool UITask::threadMuted(DeckThread* t) {
  return t && t->kind == TK_CHANNEL && channelMuted(t->channel_idx);
}

void UITask::setContactBlocked(const ContactInfo& c, bool on) {
  if (!mutes.setBlocked(c.id.pub_key, c.name, on)) {
    toast("Block list full (32)", C_YELLOW);
    return;
  }
  toast(on ? "Blocked - hidden everywhere" : "Unblocked", on ? C_YELLOW : C_GREEN);
}

int UITask::unreadBadgeCount() {
  int n = 0;
  for (int i = 0; i < store.numThreads(); i++) {
    DeckThread* t = store.thread(i);
    if (t && t->unread && !threadMuted(t)) n += t->unread;
  }
  return n;
}

int UITask::addChannelNamed(const char* name, const char* psk_base64) {
  if (!mesh) return -1;

  char nm[32];
  {
    const char* p = name ? name : "";
    while (*p == ' ') p++;
    StrHelper::strncpy(nm, p, sizeof(nm));
    // trim trailing space
    int L = (int)strlen(nm);
    while (L > 0 && nm[L - 1] == ' ') nm[--L] = 0;
  }
  if (!nm[0]) {
    toast("Name required", C_YELLOW);
    return -1;
  }

  // Free slot (empty name + zero secret) - matches companion protocol lifecycle
  int free_idx = -1;
  ChannelDetails probe;
  for (int i = 0; i < MAX_GROUP_CHANNELS; i++) {
    if (!mesh->getChannel(i, probe)) break;
    if (!channelSlotOccupied(probe)) { free_idx = i; break; }
  }
  if (free_idx < 0) {
    toast("Channel list full", C_RED);
    return -1;
  }

  uint8_t secret[32];
  memset(secret, 0, sizeof(secret));
  int seclen = 0;
  const char* how = "joined";

  if (psk_base64 && psk_base64[0]) {
    if (!decodeChannelPsk(psk_base64, secret, seclen)) {
      toast("Bad key (need base64 16/32B)", C_RED);
      return -1;
    }
  } else if (nm[0] == '#') {
    // Hashtag channel: secret = first 16 bytes of sha256("#name")
    hashtagSecret(nm, secret);
    seclen = 16;
    how = "hashtag";
  } else {
    // Private channel with fresh random key
    randomSecret16(secret);
    seclen = 16;
    how = "private";
  }

  ChannelDetails ch;
  memset(&ch, 0, sizeof(ch));
  StrHelper::strncpy(ch.name, nm, sizeof(ch.name));
  memcpy(ch.channel.secret, secret, seclen);
  if (!mesh->setChannel(free_idx, ch)) {
    toast("Channel add failed", C_RED);
    return -1;
  }
  mesh->saveChannels();

  char msg[48];
  if (strcmp(how, "private") == 0)
    snprintf(msg, sizeof(msg), "Added #%s (new key)", nm);
  else if (strcmp(how, "hashtag") == 0)
    snprintf(msg, sizeof(msg), "Joined %s", nm);
  else
    snprintf(msg, sizeof(msg), "Added #%s", nm);
  toast(msg, C_GREEN);
  termLog(C_TERM_SYS, "channel + slot=%d name=%s (%s)", free_idx, nm, how);
  return free_idx;
}

int UITask::addChannelFromSecret(const char* name, const uint8_t* secret, int seclen) {
  if (!mesh || !secret || (seclen != 16 && seclen != 32)) return -1;

  int existing = findChannelBySecret(secret, seclen);
  if (existing >= 0) {
    toast("Already on channel", C_YELLOW);
    return existing;
  }

  char nm[32];
  {
    const char* p = name ? name : "";
    while (*p == ' ') p++;
    StrHelper::strncpy(nm, p, sizeof(nm));
    int L = (int)strlen(nm);
    while (L > 0 && nm[L - 1] == ' ') nm[--L] = 0;
  }
  if (!nm[0]) strcpy(nm, "channel");

  int free_idx = -1;
  ChannelDetails probe;
  for (int i = 0; i < MAX_GROUP_CHANNELS; i++) {
    if (!mesh->getChannel(i, probe)) break;
    if (!channelSlotOccupied(probe)) { free_idx = i; break; }
  }
  if (free_idx < 0) {
    toast("Channel list full", C_RED);
    return -1;
  }

  ChannelDetails ch;
  memset(&ch, 0, sizeof(ch));
  StrHelper::strncpy(ch.name, nm, sizeof(ch.name));
  memcpy(ch.channel.secret, secret, seclen);
  if (!mesh->setChannel(free_idx, ch)) {
    toast("Channel add failed", C_RED);
    return -1;
  }
  mesh->saveChannels();
  char msg[48];
  snprintf(msg, sizeof(msg), "Joined #%s", nm);
  toast(msg, C_GREEN);
  termLog(C_TERM_SYS, "channel join slot=%d name=%s (share)", free_idx, nm);
  return free_idx;
}

bool UITask::renameChannel(int mesh_idx, const char* name) {
  if (!mesh) return false;
  ChannelDetails ch;
  if (!mesh->getChannel(mesh_idx, ch) || !channelSlotOccupied(ch)) {
    toast("No such channel", C_RED);
    return false;
  }
  const char* p = name ? name : "";
  while (*p == ' ') p++;
  if (!*p) {
    toast("Name required", C_YELLOW);
    return false;
  }
  StrHelper::strncpy(ch.name, p, sizeof(ch.name));
  // trim trailing
  int L = (int)strlen(ch.name);
  while (L > 0 && ch.name[L - 1] == ' ') ch.name[--L] = 0;
  if (!mesh->setChannel(mesh_idx, ch)) {
    toast("Rename failed", C_RED);
    return false;
  }
  mesh->saveChannels();
  syncChannelThreadTitle(store, mesh_idx, ch.name);
  store.save();
  toast("Channel renamed", C_GREEN);
  return true;
}

bool UITask::rekeyChannel(int mesh_idx, const char* psk_base64) {
  if (!mesh) return false;
  ChannelDetails ch;
  if (!mesh->getChannel(mesh_idx, ch) || !channelSlotOccupied(ch)) {
    toast("No such channel", C_RED);
    return false;
  }
  if (channelIsPublic(mesh_idx)) {
    toast("Can't rekey Public", C_YELLOW);
    return false;
  }

  uint8_t secret[32];
  memset(secret, 0, sizeof(secret));
  int seclen = 0;
  if (psk_base64 && psk_base64[0]) {
    if (!decodeChannelPsk(psk_base64, secret, seclen)) {
      toast("Bad key (need base64 16/32B)", C_RED);
      return false;
    }
  } else {
    randomSecret16(secret);
    seclen = 16;
  }
  memset(ch.channel.secret, 0, sizeof(ch.channel.secret));
  memcpy(ch.channel.secret, secret, seclen);
  if (!mesh->setChannel(mesh_idx, ch)) {
    toast("Rekey failed", C_RED);
    return false;
  }
  mesh->saveChannels();
  toast(psk_base64 && psk_base64[0] ? "Key updated" : "New random key set", C_GREEN);
  termLog(C_TERM_SYS, "channel rekey slot=%d name=%s", mesh_idx, ch.name);
  return true;
}

bool UITask::removeChannel(int mesh_idx) {
  if (!mesh) return false;
  ChannelDetails ch;
  if (!mesh->getChannel(mesh_idx, ch) || !channelSlotOccupied(ch)) {
    toast("No such channel", C_RED);
    return false;
  }
  if (channelIsPublic(mesh_idx)) {
    toast("Can't remove Public", C_YELLOW);
    return false;
  }
  // Companion delete: empty name + all-zero secret
  ChannelDetails empty;
  memset(&empty, 0, sizeof(empty));
  if (!mesh->setChannel(mesh_idx, empty)) {
    toast("Remove failed", C_RED);
    return false;
  }
  mesh->saveChannels();
  // Leave chat history; mark title so it's obvious the slot is gone
  for (int i = 0; i < store.numThreads(); i++) {
    DeckThread* t = store.thread(i);
    if (t && t->kind == TK_CHANNEL && t->channel_idx == (uint8_t)mesh_idx) {
      char gone[28];
      snprintf(gone, sizeof(gone), "~%s", ch.name[0] ? ch.name : "channel");
      StrHelper::strncpy(t->title, gone, sizeof(t->title));
    }
  }
  store.save();
  toast("Channel removed", C_YELLOW);
  termLog(C_TERM_SYS, "channel - slot=%d was=%s", mesh_idx, ch.name);
  return true;
}

void UITask::openQR(const char* url, const char* title) {
  StrHelper::strncpy(_qr_url, url, sizeof(_qr_url));
  StrHelper::strncpy(_qr_title, title ? title : "", sizeof(_qr_title));
  go(SCR_QR);
}

// ---------------------------------------------------------------- hooks

void UITask::notify(UIEventType t) {
  _dirty = true;
}


void UITask::reresolveThreadSenders(DeckThread* t) {
  if (!t) return;

  bool changed = false;
  for (int i = 0; i < t->count; i++) {
    DeckMsg* m = store.msgAt(t, i);
    if (!m || !m->sender[0]) continue;

    // Room threads: try to replace hex / room-title placeholders with contact names
    if (mesh && t->kind == TK_CONTACT) {
      // Hex fallback from our room code is exactly 8 hex chars
      bool is_hex_id = (strlen(m->sender) == 8);
      if (is_hex_id) {
        for (int k = 0; k < 8; k++) {
          char c = m->sender[k];
          if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'))) {
            is_hex_id = false;
            break;
          }
        }
      }

      bool is_room_name = (strcmp(m->sender, t->title) == 0);

      if (is_hex_id || is_room_name) {
        ContactInfo* author = nullptr;

        if (is_hex_id) {
          uint8_t prefix[4];
          auto hex = [](char c) -> uint8_t {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            return 0;
          };
          for (int b = 0; b < 4; b++) {
            prefix[b] = (hex(m->sender[b * 2]) << 4) | hex(m->sender[b * 2 + 1]);
          }

          author = mesh->lookupContactByPubKey(prefix, 4);
          if (!author) {
            int n = mesh->getNumContacts();
            for (int ci = 0; ci < n; ci++) {
              ContactInfo ct;
              if (mesh->getContactByIdx(ci, ct) &&
                  memcmp(ct.id.pub_key, prefix, 4) == 0) {
                static ContactInfo found;
                found = ct;
                author = &found;
                break;
              }
            }
          }
        }

        if (author && author->name[0]) {
          Emo::copy(m->sender, sizeof(m->sender), author->name);
          changed = true;
        }
      }
    }

    // Names stay UTF-8 (the canvas draws emoji / accents); only repair
    // control characters and broken bytes.
    char before[MD_SENDER_LEN];
    StrHelper::strncpy(before, m->sender, sizeof(before));
    Emo::clean(m->sender);
    if (strcmp(before, m->sender) != 0) changed = true;
  }

  // Persist when we fixed names so reboot stays clean
  if (changed) store.save();
}

void UITask::onVoiceRecv(const mesh::GroupChannel& channel,
                         const uint8_t* voice_data, size_t len,
                         bool end_of_stream, float snr) {
#ifndef MESHDECK_BETA
  (void)channel; (void)voice_data; (void)len; (void)end_of_stream; (void)snr;
  return;  // voice media is beta-only
#else
  char name[32] = "channel";
  ChannelDetails det;
  for (int i = 0; i < 40; i++) {
    if (mesh && mesh->getChannel(i, det) &&
        memcmp(&det.channel, &channel, sizeof(channel)) == 0) {
      StrHelper::strncpy(name, det.name, sizeof(name));
      break;
    }
  }

  // Live voice stays on the call UI only - do not spam chat with "voice 0.9s".
  hw.wavStop();                    // the speaker is voice's now (no notification clip)
  _voice_rx_ms = millis();
  VoiceScreen* vs = static_cast<VoiceScreen*>(_screens[SCR_VOICE]);
  if (vs) vs->pushRxVoice(voice_data, len, end_of_stream, name, snr, nullptr);

  if (!hw.isDisplayOn()) hw.displayOn();
  requestDraw();
#endif
}
void UITask::onVoicePacketSent(uint32_t tag, uint16_t len, bool eos) {
#ifndef MESHDECK_BETA
  (void)tag; (void)len; (void)eos;
#else
  VoiceScreen* vs = static_cast<VoiceScreen*>(_screens[SCR_VOICE]);
  if (vs) vs->onPacketSent(tag, len, eos);
#endif
}

void UITask::onVoicePacketAcked(uint32_t tag, bool eos) {
#ifndef MESHDECK_BETA
  (void)tag; (void)eos;
#else
  VoiceScreen* vs = static_cast<VoiceScreen*>(_screens[SCR_VOICE]);
  if (vs) vs->onPacketAcked(tag, eos);
#endif
}
void UITask::onVoiceRecvFromContact(const ContactInfo& from,
                                    const uint8_t* voice_data, size_t len,
                                    bool end_of_stream, float snr) {
#ifndef MESHDECK_BETA
  (void)from; (void)voice_data; (void)len; (void)end_of_stream; (void)snr;
  return;  // call signaling + media are beta-only
#else
  // Control frames (flags bit7) are signaling only - no beep.
  // INVITE rings once inside VoiceScreen::handleCallControl.
  // Live call media is never written to chat (was "voice 0.9s" spam each burst).
  const bool is_ctrl = (len >= 1 && (voice_data[0] & 0x80) != 0);
  hw.wavStop();                    // the speaker is voice's now (no notification clip)
  _voice_rx_ms = millis();

  VoiceScreen* vs = static_cast<VoiceScreen*>(_screens[SCR_VOICE]);
  if (vs) vs->pushRxVoice(voice_data, len, end_of_stream, from.name, snr, &from);

  if (!is_ctrl) {
    // Soft activity only for media; don't beep every packet during a call
    if (!hw.isDisplayOn()) hw.displayOn();
  }
  // Avoid redraw storms during media (chat was the old reason to draw)
  if (is_ctrl || end_of_stream)
    requestDraw();
#endif
}
void UITask::onContactMsg(const ContactInfo& from, const char* text, uint32_t sender_ts,
                          uint8_t path_len, float snr, const uint8_t* sender_prefix) {
  uint32_t ts = sender_ts ? sender_ts : epochNow();

  char sender[MD_SENDER_LEN];
  const char* body = text;
  bool got_name = false;

  // ---- 1. Resolve real author from signed-plain 4-byte prefix ----
  if (sender_prefix && mesh) {
    ContactInfo* author = mesh->lookupContactByPubKey(sender_prefix, 4);

    // Brute-force fallback in case the normal lookup misses
    if (!author) {
      int n = mesh->getNumContacts();
      for (int i = 0; i < n; i++) {
        ContactInfo ct;
        if (mesh->getContactByIdx(i, ct) &&
            memcmp(ct.id.pub_key, sender_prefix, 4) == 0) {
          static ContactInfo found;
          found = ct;
          author = &found;
          break;
        }
      }
    }

    if (author && author->name[0]) {
      Emo::copy(sender, sizeof(sender), author->name);
      got_name = true;
    } else {
      // Unknown author - show short id instead of the room name
      snprintf(sender, sizeof(sender), "%02X%02X%02X%02X",
               sender_prefix[0], sender_prefix[1],
               sender_prefix[2], sender_prefix[3]);
      got_name = true;
    }
  }

  // ---- 2. Fallback: classic "Name: message" text convention ----
  if (!got_name) {
    const char* colon = strchr(text, ':');
    if (colon && (colon - text) >= 1 && (colon - text) <= 16) {
      size_t sl = colon - text;
      bool looks_like_name = true;
      for (size_t i = 0; i < sl; i++) {
        char ch = text[i];
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
              (ch >= '0' && ch <= '9') || ch == ' ' || ch == '_' ||
              ch == '-' || ch == '.')) {
          looks_like_name = false;
          break;
        }
      }
      int spaces = 0;
      for (size_t i = 0; i < sl; i++) if (text[i] == ' ') spaces++;
      if (spaces > 1) looks_like_name = false;

      if (looks_like_name) {
        memcpy(sender, text, sl);
        sender[sl] = 0;
        body = colon + 1;
        while (*body == ' ') body++;
        got_name = true;
      }
    }
  }

  // ---- 3. Last resort: room / contact name ----
  if (!got_name) {
    Emo::copy(sender, sizeof(sender), from.name);
  }

  if (!body || !*body) body = text;

  // ---- debug ----
  termLog(C_TERM_SYS, "onContactMsg from=%s prefix=%s -> sender='%s' text=%.40s",
          from.name,
          sender_prefix ? "yes" : "no",
          sender,
          text);

  // Kept as UTF-8 (the canvas draws emoji and accents); only controls and
  // broken bytes are cleaned. Cut at a character boundary.
  char sender_clean[MD_SENDER_LEN];
  char body_clean[MD_TEXT_LEN];
  Emo::copy(sender_clean, sizeof(sender_clean), sender);
  Emo::copy(body_clean, sizeof(body_clean), body);
  Emo::clean(sender_clean);
  Emo::clean(body_clean);
  if (!body_clean[0] && body && body[0]) {
    // Sanitize wiped body - keep a placeholder so the post is still visible
    StrHelper::strncpy(body_clean, "(message)", sizeof(body_clean));
  }

  // Blocked node (#6): by public key (the DM sender, or a room post's 4-byte
  // author prefix), or by author name for room posts that carry no prefix.
  // Room session bookkeeping below still runs; only the UI side is skipped.
  const bool blocked = mutes.isBlocked(from.id.pub_key, 6) ||
                       (sender_prefix && mutes.isBlocked(sender_prefix, 4)) ||
                       (from.type == ADV_TYPE_ROOM && mutes.senderBlocked(sender_clean));

  // ---- store + UI ----
  DeckThread* t = blocked ? nullptr : store.forContact(from.id.pub_key, from.name);
  // An emoji reaction from a phone app: a chip under the message it points at
  // (no line, sound or unread); if that message isn't here, a normal line.
  int reaction = 0;
  if (t && from.type != ADV_TYPE_REPEATER) {
    const bool room = from.type == ADV_TYPE_ROOM;
    const uint8_t* who_key = (room && sender_prefix) ? sender_prefix : from.id.pub_key;
    char who[12];
    snprintf(who, sizeof(who), "%02X%02X%02X%02X", who_key[0], who_key[1], who_key[2], who_key[3]);
    char fb[MD_TEXT_LEN];
    reaction = takeReaction(t, body, who, sender_clean, room, false, fb, sizeof(fb));
    // "r:hhhh:ii" looks like "Name: text" to the split above
    if (reaction == 0 && body != text)
      reaction = takeReaction(t, text, who, sender_clean, room, false, fb, sizeof(fb));
    if (reaction > 0) {
      _rx_route_ok = false;
      termLog(C_TERM_RX, "[%s] %s reacted", from.name, sender_clean);
    } else if (reaction < 0) {
      Emo::copy(body_clean, sizeof(body_clean), fb);
    }
  }
  // A DM resent because its ACK got lost keeps its original timestamp (MeshCore
  // retries, and DM retries here): if this copy is already shown, skip it.
  // MeshCore has already sent the ACK, so the sender still sees Delivered.
  if (t && reaction <= 0 && sender_ts && from.type != ADV_TYPE_ROOM && from.type != ADV_TYPE_REPEATER) {
    for (int j = t->count - 1, k = 0; j >= 0 && k < 8; j--, k++) {
      DeckMsg* old = store.msgAt(t, j);
      if (old && !(old->flags & MF_OUT) && old->ts == ts && strcmp(old->text, body_clean) == 0) {
        _rx_route_ok = false;
        termLog(C_TERM_SYS, "[DM] %s: repeat of a message already shown", sender_clean);
        return;
      }
    }
  }
  // A room post that names us is a mention (a DM is always for us anyway).
  // A reaction never is, even one that names us as the target's author.
  const bool is_room = from.type == ADV_TYPE_ROOM;
  const bool mention = is_room && !blocked && reaction == 0 &&
                       Notify::isMention(body_clean, prefs ? prefs->node_name : nullptr);
  if (t && reaction > 0) {
    _dirty = true;                       // chip added; nothing stored
  } else if (t) {
    attachRxRoute(t, store.addMsg(t, sender_clean, body_clean, ts, mention ? MF_MENTION : 0,
                                  (int8_t)(snr * 4), path_len, 0));
  } else if (!blocked) {
    termLog(C_TERM_ERR, "store full - dropped msg from %s", from.name);
  }

  // Room/repeater: show backlog in console; establish session if missing.
  // History often arrives before (or without) a formal login RESPONSE.
  // Same receive path as upstream meshdeck; messages land in the room's chat thread.
  if (from.type == ADV_TYPE_ROOM || from.type == ADV_TYPE_REPEATER) {
    if (mesh) {
      mesh->completePendingLogin(from, true);  // no-op if not pending
      mesh->ensureServerSession(from);
    }
    if (!roomSessionOk(from.id.pub_key))
      markRoomSessionOk(from.id.pub_key);
    // Extend backlog sync quiet timer (each post = more coming)
    if (from.type == ADV_TYPE_ROOM)
      noteRoomSyncRx(from.id.pub_key);
    if (!blocked) {
      char line[72];
      snprintf(line, sizeof(line), "%s: %.48s", sender_clean, body_clean);
      // Only into the console for *this* room/repeater (not the open peer)
      repLogFrom(from, line);
    }
    termLog(C_TERM_RX, "[room/%s] %s: %s", from.name, sender_clean, body_clean);
  } else {
    termLog(C_TERM_RX, "[DM] %s: %s", sender_clean, body_clean);
  }
  if (blocked) {
    termLog(C_TERM_SYS, "hidden: %s is blocked", sender_clean);
    return;
  }
  if (reaction > 0) return;              // shown as a chip: no SOS check, popup or sound

  // Incoming SOS (MeshDeck text or MECP): alarm + full-screen alert (roadmap #4)
  if (from.type != ADV_TYPE_REPEATER) {
    char place[24];
    if (from.type == ADV_TYPE_ROOM) snprintf(place, sizeof(place), "room %s", from.name);
    else StrHelper::strncpy(place, "direct message", sizeof(place));
    sanitizeAscii(place);
    char sos_from[MD_SENDER_LEN], sos_body[MD_TEXT_LEN];   // SOS code works on ASCII
    StrHelper::strncpy(sos_from, sender_clean, sizeof(sos_from));
    StrHelper::strncpy(sos_body, body_clean, sizeof(sos_body));
    sanitizeAscii(sos_from);
    sanitizeAscii(sos_body);
    Sos::onMessage(*this, sos_from, sos_body, true, 0, place, from.id.pub_key, ts);
  }
  // Find my T-Deck: the code word in a DM from a contact (not a room) sounds the alarm
  if (from.type == ADV_TYPE_CHAT) {
    char find_from[MD_SENDER_LEN], find_body[MD_TEXT_LEN];  // Find screen prints ASCII
    StrHelper::strncpy(find_from, sender_clean, sizeof(find_from));
    StrHelper::strncpy(find_body, body_clean, sizeof(find_body));
    sanitizeAscii(find_from);
    sanitizeAscii(find_body);
    Find::onDM(*this, find_from, find_body, from.id.pub_key);
  }

  char buf[48];
  if (from.type == ADV_TYPE_ROOM)
    snprintf(buf, sizeof(buf), "%s%s | %.20s", mention ? "@ " : "", from.name, body_clean);
  else {
    const char* nk = cprefs.nick(from.id.pub_key);   // the contact's nickname, if set
    snprintf(buf, sizeof(buf), "%s: %.24s", nk ? nk : sender_clean, body_clean);
  }
  // A reaction whose message isn't here is a line, but a quiet one: popup only
  if (reaction < 0) {
    if (_cur != SCR_CHAT) toast(buf, C_GREEN);
    _dirty = true;
    return;
  }
  // toast, sound and wake-up as set in Settings > Notifications (quiet hours,
  // tone per event); room posts sound like channel lines, a DM has its own tone
  Notify::onMessage(*this, mention ? Notify::EV_MENTION : is_room ? Notify::EV_CHANNEL : Notify::EV_DM,
                    false, buf, mention ? C_ORANGE : C_GREEN);
}

void UITask::onCliResponse(const ContactInfo& from, const char* text) {
  termLog(C_TERM_RX, "[%s] %s", from.name, text);
  repLogFrom(from, text);
  _dirty = true;
}
void UITask::rememberRecentContact(const ContactInfo& c) {
  // de-dupe by 6-byte prefix
  for (int i = 0; i < _recent_ct_count; i++) {
    if (memcmp(_recent_ct[i].id.pub_key, c.id.pub_key, 6) == 0) {
      _recent_ct[i] = c;
      return;
    }
  }
  _recent_ct[_recent_ct_head] = c;
  _recent_ct_head = (_recent_ct_head + 1) % RECENT_CONTACTS;
  if (_recent_ct_count < RECENT_CONTACTS) _recent_ct_count++;
}

ContactInfo* UITask::findRecentContact(const uint8_t* prefix6) {
  for (int i = 0; i < _recent_ct_count; i++) {
    if (memcmp(_recent_ct[i].id.pub_key, prefix6, 6) == 0)
      return &_recent_ct[i];
  }
  return nullptr;
}
void UITask::onChannelMsg(uint8_t channel_idx, const char* channel_name, const char* text,
                          uint32_t ts, uint8_t path_len, float snr) {
  char sender[MD_SENDER_LEN];
  char full_name[RX_NAME];                  // the whole name (sender keeps 15 bytes)
  const char* body = strchr(text, ':');
  if (body && body - text < (int)sizeof(sender) + 12) {
    size_t sl = body - text;
    if (sl >= sizeof(full_name)) sl = sizeof(full_name) - 1;
    memcpy(full_name, text, sl);
    full_name[sl] = 0;
    Emo::clean(full_name);
    Emo::copy(sender, sizeof(sender), full_name);   // never cut inside a character
    body++;
    while (*body == ' ') body++;
  } else {
    strcpy(sender, "?");
    full_name[0] = 0;
    body = text;
  }

  // Prefer a plausible sender timestamp; otherwise use local epoch
  uint32_t now = epochNow();
  uint32_t msg_ts = ts;
  if (msg_ts < 1000000000UL || msg_ts > now + 3600UL) {
    msg_ts = now;   // not a sane unix epoch -> use receive time
  }

  termLog(C_TERM_SYS,
          "chMsg idx=%u ts_in=%lu now=%lu use=%lu hops=%u snr=%.1f from=%s",
          (unsigned)channel_idx,
          (unsigned long)ts,
          (unsigned long)now,
          (unsigned long)msg_ts,
          (unsigned)path_len,
          snr,
          sender);

  // Kept as UTF-8: the canvas draws emoji and accents (Emoji.h)
  Emo::clean(sender);
  char body_clean[MD_TEXT_LEN];
  Emo::copy(body_clean, sizeof(body_clean), body ? body : "");
  Emo::clean(body_clean);
  if (!body_clean[0] && body && body[0])
    StrHelper::strncpy(body_clean, "(message)", sizeof(body_clean));

  termLog(C_TERM_RX, "[#%s] %s", channel_name, text);

  // Blocked node (#6): channel lines only carry "Name: text", so match the name
  if (mutes.senderBlocked(sender)) {
    termLog(C_TERM_SYS, "hidden: %s is blocked", sender);
    return;
  }

  // Emoji reaction from a phone app: a chip under the message it points at.
  // Uses the sender's own timestamp (ts), which is what the hash covers.
  DeckThread* t = store.forChannel(channel_idx, channel_name);
  int r = 0;
  if (t) {
    char fb[MD_TEXT_LEN];
    r = takeReaction(t, body ? body : "", full_name[0] ? full_name : sender, sender, false,
                               channelMuted(channel_idx), fb, sizeof(fb));
    if (r > 0) {
      _rx_route_ok = false;
      _dirty = true;
      return;
    }
    if (r < 0) Emo::copy(body_clean, sizeof(body_clean), fb);
  }

  // Incoming SOS: alarm + full-screen alert (roadmap #4). Checked before the
  // repeat collapse and the mute below, so a repeated beacon still updates
  // its alert and an SOS in a muted channel still alerts.
  {
    char place[24];
    snprintf(place, sizeof(place), "#%s", channel_name ? channel_name : "?");
    sanitizeAscii(place);
    char sos_from[MD_SENDER_LEN], sos_body[MD_TEXT_LEN];   // SOS code works on ASCII
    StrHelper::strncpy(sos_from, sender, sizeof(sos_from));
    StrHelper::strncpy(sos_body, body_clean, sizeof(sos_body));
    sanitizeAscii(sos_from);
    sanitizeAscii(sos_body);
    Sos::onMessage(*this, sos_from, sos_body, false, channel_idx, place, nullptr, msg_ts);
  }

  // A line that names us ("@[Name]" or the name as a word): highlighted in
  // chat, own tone, and it alerts even in a muted channel (Notify options).
  // A reaction's "@[Name]" names the author of the message reacted to: no mention.
  const bool mention = r == 0 && Notify::isMention(body_clean, prefs ? prefs->node_name : nullptr);
  if (t) {
    // Same text from the same sender within an hour: count it on the earlier
    // line ("x2") instead of a new line, with no unread, sound or popup.
    if (store.collapseRepeat(t, sender, body_clean, msg_ts, 3600)) {
      _dirty = true;
      return;
    }
    DeckMsg* m = store.addMsg(t, sender, body_clean, msg_ts, mention ? MF_MENTION : 0,
                              (int8_t)(snr * 4), path_len, 0);
    if (m && full_name[0]) reacts.noteName(m, full_name);   // reactions name the full sender
    attachRxRoute(t, m);
  }

  // Muted channel (#6): stored and counted, but no popup, sound or wake-up
  // (Notify::onMessage), unless it's a mention and mentions may alert there.
  char buf[48];
  if (r < 0) {
    // a reaction whose message isn't here: a line, but no sound or wake-up
    snprintf(buf, sizeof(buf), "#%s %.24s", channel_name, body_clean);
    if (!channelMuted(channel_idx) && _cur != SCR_CHAT) toast(buf, C_ACCENT);
    _dirty = true;
    return;
  }
  snprintf(buf, sizeof(buf), "%s#%s %.20s", mention ? "@ " : "", channel_name, text);
  Notify::onMessage(*this, mention ? Notify::EV_MENTION : Notify::EV_CHANNEL,
                    channelMuted(channel_idx), buf, mention ? C_ORANGE : C_ACCENT);
}

void UITask::onAckDelivered(uint32_t ack, const ContactInfo* contact, uint32_t trip_ms) {
  DTEntry* e = dtrack.findAck(ack);
  bool hit = store.markDelivered(ack);
  if (!hit && e && !(e->m->flags & MF_DELIVERED)) {   // ACK of an earlier attempt
    e->m->flags = (e->m->flags | MF_DELIVERED) & ~MF_FAILED;
    store.save();
    hit = true;
  }
  if (hit) {
    if (e && !e->trip_ms) e->trip_ms = trip_ms ? trip_ms : 1;
    termLog(C_TERM_SYS, "delivered (%u ms)", trip_ms);
    _dirty = true;
  }
}

void UITask::onAdvertSeen(const ContactInfo& contact, bool is_new, uint8_t path_len) {
  rememberRecentContact(contact);
  
  HeardEntry* e = &_heard[_heard_head];
  memset(e, 0, sizeof(*e));
  StrHelper::strncpy(e->name, contact.name, sizeof(e->name));
  e->type = contact.type;
  e->hops = path_len;
  e->snr4 = mesh ? (int8_t)(mesh->getLastSNR() * 4) : 0;
  e->rssi = mesh ? (int16_t)mesh->getLastRSSI() : 0;
  e->at = epochNow();
  e->lat = contact.gps_lat;
  e->lon = contact.gps_lon;
  memcpy(e->prefix, contact.id.pub_key, 6);
  _heard_head = (_heard_head + 1) % HEARD_MAX;
  if (_heard_count < HEARD_MAX) _heard_count++;

  termLog(C_TERM_SYS, "advert: %s (%s%s)", contact.name,
          contact.type == ADV_TYPE_REPEATER ? "repeater" :
          contact.type == ADV_TYPE_ROOM ? "room" : "chat",
          is_new ? ", new" : "");
  if (is_new) {
    char buf[48];
    snprintf(buf, sizeof(buf), "New node: %s", contact.name);
    toast(buf, C_PURPLE);
  }
  _dirty = true;

#ifdef MESHDECK_BETA
  VoiceScreen* vs = static_cast<VoiceScreen*>(_screens[SCR_VOICE]);
  if (vs) vs->onTargetAdvert(contact);
#endif

}

// Estimated LoRa time on air (ms) for a packet of len bytes with the current
// radio settings: explicit header, CRC on, MeshCore's preamble (32 symbols up
// to SF8, 16 above), low data rate optimisation when a symbol lasts > 16 ms.
static uint32_t loraAirtimeMs(int len, uint8_t sf, float bw_khz, uint8_t cr) {
  if (sf < 5 || sf > 12 || bw_khz <= 0.f || len <= 0) return 0;
  if (cr < 5 || cr > 8) cr = 5;                  // prefs store 5..8 for 4/5..4/8
  float tsym = (float)(1UL << sf) / bw_khz;      // ms per symbol
  int de = tsym > 16.f ? 1 : 0;
  int npre = sf <= 8 ? 32 : 16;
  int num = 8 * len - 4 * sf + 28 + 16;          // +16 = CRC, explicit header
  int den = 4 * (sf - 2 * de);
  int blocks = num > 0 ? (num + den - 1) / den : 0;
  float nsym = npre + 4.25f + 8 + blocks * cr;
  return (uint32_t)(nsym * tsym + 0.5f);
}

void UITask::onRawRx(float snr, float rssi, int len) {
  _last_rx_rssi = rssi;
  _last_rx_snr = snr;
  _last_rx_millis = millis();
  _rx_count++;
  if (_chan_count) {
    ChanMinute& b = _chan[_chan_cur];
    if (b.pkts < 0xFFFF) b.pkts++;
    if (prefs) b.rx_ms += loraAirtimeMs(len, prefs->sf, prefs->bw, prefs->cr);
  }
  if (_cur == SCR_DIAG) _dirty = true;
  termLog(C_TERM_SYS, "rx: %d bytes, rssi %d, snr %s", len, (int)rssi, StrHelper::ftoa(snr));
}

// Called 4x/sec from loop(): rolls the per-minute buckets, adds the noise
// sample and our own transmit time since the last call.
void UITask::chanSample(int noise_dbm) {
  uint32_t now = millis();
  unsigned long tx = mesh ? mesh->getTotalAirTime() : 0;
  if (!_chan_count) {                      // first call: start the first minute
    memset(_chan, 0, sizeof(_chan));
    _chan_cur = 0;
    _chan_count = 1;
    _chan_start = now;
    _chan_tx_last = tx;
  }
  int rolls = 0;
  while (now - _chan_start >= 60000UL && rolls < CHAN_MINUTES) {
    _chan_start += 60000UL;
    _chan_cur = (_chan_cur + 1) % CHAN_MINUTES;
    memset(&_chan[_chan_cur], 0, sizeof(ChanMinute));
    if (_chan_count < CHAN_MINUTES) _chan_count++;
    rolls++;
  }
  if (now - _chan_start >= 60000UL) _chan_start = now;   // stalled > 1 h: resync

  ChanMinute& b = _chan[_chan_cur];
  if (tx >= _chan_tx_last) b.tx_ms += (uint32_t)(tx - _chan_tx_last);
  _chan_tx_last = tx;
  if (noise_dbm < 0 && noise_dbm > -160 && b.ncnt < 0xFFFF) {   // 0 = not calibrated yet
    b.nsum += noise_dbm;
    b.ncnt++;
  }
}

void UITask::onPacketRx(const mesh::Packet* pkt, int len, float rssi, uint32_t air_ms) {
  g_traffic.add(*this, pkt, len, rssi, air_ms);
  if (_cur == SCR_TRAFFIC && hw.isDisplayOn()) _dirty = true;
}

void UITask::onRawRxBytes(float snr, float rssi, const uint8_t* raw, int len) {
  CovLog::onRx(snr, rssi, raw, len);       // no-op unless the coverage log is on
}

static void hopName(MyMesh* m, const uint8_t* h, int e, char* out, size_t n);  // below

void UITask::onTraceResult(uint32_t tag, uint8_t path_len, const uint8_t* path_hashes,
                           const uint8_t* path_snrs, uint8_t snr_count, float final_snr) {
  if (trace.tag != 0 && tag == trace.tag) {
    trace.valid = true;
    const int e = trace.hash_bytes ? trace.hash_bytes : 1;
    trace.hops = snr_count > sizeof(trace.snrs) ? sizeof(trace.snrs) : snr_count;
    for (int i = 0; i < trace.hops; i++) {
      trace.snrs[i] = (int8_t)path_snrs[i];
      const bool have = (i + 1) * e <= path_len;
      trace.hashes[i] = have ? path_hashes[i * e] : 0;
      if (have) hopName(mesh, &path_hashes[i * e], e, trace.names[i], sizeof(trace.names[i]));
    }
    trace.final_snr = final_snr;
    trace.at_millis = millis();
    termLog(C_TERM_SYS, "trace back: %d hops, final snr %s", trace.hops, StrHelper::ftoa(final_snr));
    toast("Trace complete", C_GREEN);
    _dirty = true;
  }
}

// MeshCore's own (single) send timer fired. Tracked DMs run their own timer,
// so this only fails the newest waiting message when it isn't one of those.
void UITask::onSendTimeout() {
  DeckMsg* best = nullptr;
  for (int i = 0; i < store.numThreads(); i++) {
    DeckThread* t = store.thread(i);
    for (int j = 0; t && j < t->count; j++) {
      DeckMsg* m = store.msgAt(t, j);
      if (m && (m->flags & MF_OUT) && !(m->flags & (MF_DELIVERED | MF_FAILED)) && m->ack != 0)
        if (!best || m->ts >= best->ts) best = m;
    }
  }
  if (best && !dtrack.find(best)) {
    best->flags |= MF_FAILED;
    store.save();
  }
  termLog(C_TERM_ERR, "send timeout (no ack)");
  _dirty = true;
}

void UITask::logF(const char* fmt, ...) {
  char buf[TERM_COLS];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  termLog(C_TERM_SYS, "%s", buf);
}

// ---------------------------------------------------------------- terminal

void UITask::termLog(uint16_t color, const char* fmt, ...) {
  if (!_term) return;
  TermLine* l = &_term[_term_head];
  l->color = color;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(l->text, TERM_COLS, fmt, ap);
  va_end(ap);
  _term_head = (_term_head + 1) % TERM_LINES;
  if (_term_count < TERM_LINES) _term_count++;
  Serial.println(l->text);   // mirror to USB serial
  if (_cur == SCR_TERMINAL) _dirty = true;
}

TermLine* UITask::termLine(int i) {
  if (!_term || i < 0 || i >= _term_count) return nullptr;
  int start = (_term_head - _term_count + TERM_LINES * 2) % TERM_LINES;
  return &_term[(start + i) % TERM_LINES];
}

const HeardEntry* UITask::heardAt(int i) const {
  if (i < 0 || i >= _heard_count) return nullptr;
  int idx = (_heard_head - 1 - i + HEARD_MAX * 2) % HEARD_MAX;
  return &_heard[idx];
}

// ---------------------------------------------------------------- actions

void UITask::noteRxRoute(bool flood, uint8_t path_len, const uint8_t* path) {
  _rx_route_ok = true;
  _rx_route_flood = flood;
  _rx_route_len = path_len;
  memset(_rx_route, 0, sizeof(_rx_route));
  if (flood && path) {
    size_t n = (size_t)(path_len & 63) * ((path_len >> 6) + 1);
    memcpy(_rx_route, path, n < sizeof(_rx_route) ? n : sizeof(_rx_route));
  }
}

void UITask::attachRxRoute(DeckThread* t, DeckMsg* m) {
  if (!_rx_route_ok) return;
  _rx_route_ok = false;                    // one route per received packet
  if (t && m)
    store.setRoute(t, m, _rx_route_flood ? ROUTE_FLOOD : ROUTE_DIRECT, _rx_route_len, _rx_route);
}

void UITask::fmtRouteHop(char* out, size_t sz, const uint8_t* hash, uint8_t hsz) {
  char hex[12] = "";
  for (uint8_t b = 0; b < hsz && b < 4; b++) snprintf(hex + b * 2, sizeof(hex) - b * 2, "%02x", hash[b]);
  int matches = 0;
  char name[32] = "";
  int n = mesh ? mesh->getNumContacts() : 0;
  for (int i = 0; i < n; i++) {
    ContactInfo ct;
    if (!mesh->getContactByIdx(i, ct) || memcmp(ct.id.pub_key, hash, hsz) != 0) continue;
    if (++matches == 1) ellipsize(name, sizeof(name), ct.name);
  }
  if (matches == 1) snprintf(out, sz, "%s  %s", hex, name);
  else if (matches > 1) snprintf(out, sz, "%s  (%d matches)", hex, matches);
  else snprintf(out, sz, "%s", hex);
}

ContactInfo* UITask::contactByPrefix(const uint8_t* prefix6) {
  return mesh ? mesh->lookupContactByPubKey(prefix6, 6) : nullptr;
}

bool UITask::sendDM(const uint8_t* pub_prefix, const char* text) {
  ContactInfo* c = contactByPrefix(pub_prefix);
  if (!c) { toast("Contact not found", C_RED); return false; }
  if (!allowSendToContact(*c, true)) return false;
  uint32_t expected_ack = 0, est_timeout = 0;
  const uint32_t now = epochNow();
  mesh->takeOwnTextFlood(nullptr);                 // drop any stale hash before this send
  int res = mesh->sendMessage(*c, now, 0, text, expected_ack, est_timeout);
  if (res == MSG_SEND_FAILED) {
    toast("Send failed", C_RED);
    hw.chimeError();
    return false;
  }
  mesh->registerExpectedAck(expected_ack, c);
  char me[MD_SENDER_LEN];
  Emo::copy(me, sizeof(me), prefs->node_name);
  Emo::clean(me);
  const uint8_t route = res == MSG_SEND_SENT_FLOOD ? 0xFF : c->out_path_len;
  DeckThread* t = store.forContact(c->id.pub_key, c->name);
  DeckMsg* m = t ? store.addMsg(t, me, text, now, MF_OUT, 0, route, expected_ack) : nullptr;
  if (m) trackSent(t, m, now, expected_ack, est_timeout, route);
  termLog(C_TERM_TX, "[DM->%s] %s", c->name, text);
  return true;
}

bool UITask::sendChannel(uint8_t channel_idx, const char* text_in) {
  ChannelDetails ch;
  if (!mesh->getChannel(channel_idx, ch)) { toast("No such channel", C_RED); return false; }
  // MeshCore cuts "<name>: <text>" at MAX_TEXT_LEN bytes; cut first, at a
  // character boundary, so no half emoji goes out and the stored copy is
  // exactly what was sent (reactions to it hash that text)
  char text[MD_TEXT_LEN];
  int room = MAX_TEXT_LEN - (int)strlen(prefs->node_name) - 2;
  if (room < 1) room = 1;
  Emo::copy(text, (size_t)room + 1 < sizeof(text) ? (size_t)room + 1 : sizeof(text), text_in);
  const uint32_t now = epochNow();                 // one timestamp for the packet and the stored copy
  mesh->takeOwnTextFlood(nullptr);                 // drop any stale hash before this send
  if (!mesh->sendGroupMessage(now, ch.channel, prefs->node_name, text, strlen(text))) {
    toast("Send failed", C_RED);
    hw.chimeError();
    return false;
  }
  char me[MD_SENDER_LEN];
  Emo::copy(me, sizeof(me), prefs->node_name);
  Emo::clean(me);
  DeckThread* t = store.forChannel(channel_idx, ch.name);
  DeckMsg* m = t ? store.addMsg(t, me, text, now, MF_OUT | MF_DELIVERED, 0, 0, 0) : nullptr;
  if (m) trackSent(t, m, m->ts, 0, 0, 0xFF);      // no ACK on channels: just "heard xN"
  termLog(C_TERM_TX, "[#%s] %s: %s", ch.name, prefs->node_name, text);
  return true;
}

// ---------------------------------------------------------------- reactions

bool UITask::threadIsRoom(const DeckThread* t) {
  if (!t || t->kind != TK_CONTACT || !mesh) return false;
  ContactInfo* c = mesh->lookupContactByPubKey(t->pub_prefix, 6);
  return c && c->type == ADV_TYPE_ROOM;
}

int UITask::takeReaction(DeckThread* t, const char* body, const char* who, const char* shown,
                         bool room, bool quiet, char* fb, size_t fb_sz) {
  ReactParse p;
  if (!t || !body || !Reactions::parse(body, p)) return 0;
  const char* self = prefs ? prefs->node_name : "";
  const int idx = reacts.findTarget(t, p, room, self);
  if (idx < 0) {
    Reactions::describe(p, fb, fb_sz);
    Emo::clean(fb);
    termLog(C_TERM_SYS, "reaction from %s: message not here, shown as a line", who);
    return -1;
  }
  const uint8_t htype = p.type == RH_MC1 && room ? RH_ROOM : p.type;
  const bool fresh = reacts.add(t, htype, p.hash, p.emoji, who, false);
  if (fresh && !quiet) {
    // a quiet popup only: reactions don't count as unread and don't chime
    char line[64];
    char nm[24];
    Emo::copy(nm, sizeof(nm), shown ? shown : who);
    snprintf(line, sizeof(line), "%s reacted %s", nm, p.emoji);
    if (_cur != SCR_CHAT) toast(line, C_ACCENT);
    if (hw.isDisplayOn()) hw.kickActivity();
  }
  return 1;
}

bool UITask::sendReaction(DeckThread* t, int msg_idx, int emoji_idx) {
  DeckMsg* m = t ? store.msgAt(t, msg_idx) : nullptr;
  const uint32_t cp = Emo::cpAt(emoji_idx);
  if (!m || !cp || !mesh || !prefs) return false;
  if ((m->flags & MF_VOICE) || !m->text[0]) { toast("Can't react to this message", C_YELLOW); return false; }
  if (threadIsRoom(t)) { toast("Reactions in rooms: not yet", C_YELLOW); return false; }
  // the emoji as phones expect it (text-style ones need U+FE0F)
  char emo[12];
  int n = Emo::encode(cp, emo);
  if (Emo::needsVS16(cp)) n += Emo::encode(0xFE0F, emo + n);
  emo[n] = 0;
  uint8_t h[5];
  Reactions::hashMC1(m->text, m->ts, h);
  char h8[9];
  Reactions::crockford(h, h8);
  char txt[MAX_TEXT_LEN];
  const uint32_t now = epochNow();
  bool ok = false;
  if (t->kind == TK_CHANNEL) {
    ChannelDetails ch;
    if (!mesh->getChannel(t->channel_idx, ch)) { toast("No such channel", C_RED); return false; }
    // MeshCore One form: "@[<who wrote it>]<emoji>\n<hash>"
    const char* author = (m->flags & MF_OUT) ? prefs->node_name : reacts.fullName(m);
    snprintf(txt, sizeof(txt), "@[%s]%s\n%s", author, emo, h8);
    mesh->takeOwnTextFlood(nullptr);
    ok = mesh->sendGroupMessage(now, ch.channel, prefs->node_name, txt, strlen(txt));
  } else {
    ContactInfo* c = contactByPrefix(t->pub_prefix);
    if (!c) { toast("Contact not found", C_RED); return false; }
    if (!allowSendToContact(*c, true)) return false;
    snprintf(txt, sizeof(txt), "%s\n%s", emo, h8);
    uint32_t ack = 0, est = 0;
    mesh->takeOwnTextFlood(nullptr);
    ok = mesh->sendMessage(*c, now, 0, txt, ack, est) != MSG_SEND_FAILED;
  }
  if (!ok) {
    toast("Send failed", C_RED);
    hw.chimeError();
    return false;
  }
  reacts.add(t, RH_MC1, h, emo, prefs->node_name, true);
  termLog(C_TERM_TX, "reaction %s -> %.30s", emo, m->text);
  _dirty = true;
  return true;
}

// A trace only comes back if it is sent there AND back: each repeater on the
// list adds its SNR and passes it on, and we hear the last one. So the list is
// the route out, the target itself if it relays (repeater or room server),
// then the route back. A chat node doesn't relay, so that trace turns at the
// last repeater before it; a chat node in direct range can't be traced.
bool UITask::startTrace(const ContactInfo& target) {
  uint8_t route[MAX_PATH_SIZE];
  uint8_t enc = 0;
  if (!mesh->getRouteTo(target, route, enc)) {
    toast("No known route yet", C_YELLOW);
    return false;
  }
  const int n = enc & 63, sz = (enc >> 6) + 1;
  const int e = sz >= 2 ? 2 : 1;              // trace hashes are 1 or 2 bytes
  const bool relays = target.type == ADV_TYPE_REPEATER || target.type == ADV_TYPE_ROOM;
  if (!relays && n == 0) {
    toast("In direct range: only repeaters answer a trace", C_YELLOW);
    return false;
  }
  const int back = relays ? n : n - 1;
  const int total = n + (relays ? 1 : 0) + back;
  if (total > (int)(sizeof(trace.snrs))) {
    toast("Route too long to trace", C_YELLOW);
    return false;
  }
  uint8_t tp[sizeof(trace.snrs) * 2];
  int k = 0;
  for (int h = 0; h < n; h++)     { memcpy(&tp[k], &route[h * sz], e); k += e; }
  if (relays)                     { memcpy(&tp[k], target.id.pub_key, e); k += e; }
  for (int h = back - 1; h >= 0; h--) { memcpy(&tp[k], &route[h * sz], e); k += e; }

  uint32_t tag = mesh->sendTracePath(tp, k, e == 2 ? 1 : 0);
  if (!tag) { toast("Trace failed to send", C_RED); return false; }
  memset(&trace, 0, sizeof(trace));
  trace.tag = tag;
  trace.sent_millis = millis();
  trace.hash_bytes = e;
  trace.to_last_repeater = !relays;
  StrHelper::strncpy(trace.target, target.name, sizeof(trace.target));
  termLog(C_TERM_TX, "trace -> %s (%d hops each way)", target.name, relays ? n + 1 : n);
  return true;
}

// Name of the repeater (or room) whose key starts with these hash bytes.
static void hopName(MyMesh* m, const uint8_t* h, int e, char* out, size_t n) {
  out[0] = 0;
  const int cnt = m->getNumContacts();
  for (int i = 0; i < cnt; i++) {
    ContactInfo ct;
    if (!m->getContactByIdx(i, ct)) continue;
    if (ct.type != ADV_TYPE_REPEATER && ct.type != ADV_TYPE_ROOM) continue;
    if (memcmp(ct.id.pub_key, h, e) != 0) continue;
    StrHelper::strncpy(out, ct.name, n);
    return;
  }
}

bool UITask::voiceBusy() {
#ifdef MESHDECK_BETA
  if (_cur == SCR_VOICE) return true;
  VoiceScreen* vs = static_cast<VoiceScreen*>(_screens[SCR_VOICE]);
  if (vs && (vs->isInCall() || vs->hasIncomingCall())) return true;
  if (_voice_rx_ms && millis() - _voice_rx_ms < 5000) return true;
#endif
  return false;
}

bool UITask::startVoiceCall(const ContactInfo& to) {
#ifdef MESHDECK_BETA
  hw.wavStop();                    // a notification clip must not hold the speaker
  VoiceScreen* vs = static_cast<VoiceScreen*>(_screens[SCR_VOICE]);
  if (!vs) {
    toast("Voice unavailable", C_RED);
    return false;
  }
  if (vs->isInCall()) {
    toast("Already in a call", C_YELLOW);
    return false;
  }
  if (!mesh) {
    toast("No mesh", C_RED);
    return false;
  }
  // Voice is local-only: direct or 1 hop (e.g. your own repeater). No mesh flood.
  ContactInfo live = to;
  if (ContactInfo* p = mesh->lookupContactByPubKey(to.id.pub_key, 6))
    live = *p;
  if (!mesh->canVoiceCallContact(live)) {
    uint8_t hops = MyMesh::voiceHopCount(live.out_path_len);
    char msg[56];
    snprintf(msg, sizeof(msg), "Call needs <=%u hop (path %u hops)",
             (unsigned)MyMesh::VOICE_MAX_HOPS, (unsigned)hops);
    toast(msg, C_YELLOW);
    termLog(C_TERM_ERR, "voice call blocked: %s path hops=%u max=%u",
            live.name, (unsigned)hops, (unsigned)MyMesh::VOICE_MAX_HOPS);
    return false;
  }
  {
    uint8_t hops = MyMesh::voiceHopCount(live.out_path_len);
    if (hops == 0xFF)
      termLog(C_TERM_SYS, "voice call %s: no path -> zero-hop direct", live.name);
    else
      termLog(C_TERM_SYS, "voice call %s: %u hop path", live.name, (unsigned)hops);
  }
  vs->prepareOutbound(live);
  go(SCR_VOICE);   // enter() auto-sends INVITE
  return true;
#else
  (void)to;
  toast("Voice requires beta build", C_YELLOW);
  return false;
#endif
}

void UITask::repLog(const char* from, const char* text) {
  // Local/system console line (e.g. ">") - shown on the open console only
  char fbuf[32], tbuf[72];
  StrHelper::strncpy(fbuf, from ? from : "?", sizeof(fbuf));
  StrHelper::strncpy(tbuf, text ? text : "", sizeof(tbuf));
  sanitizeAscii(fbuf);
  sanitizeAscii(tbuf);
  RepeatersScreen* r = (RepeatersScreen*)_screens[SCR_REPEATERS];
  if (r) r->onCliResponse(fbuf, tbuf);
}

void UITask::onDiscoverResp(uint8_t node_type, const uint8_t* pub_key, int8_t snr_in4,
                            int8_t snr_out4, uint32_t tag) {
  if (node_type != ADV_TYPE_REPEATER) return;
  RepeatersScreen* r = (RepeatersScreen*)_screens[SCR_REPEATERS];
  if (r && r->onScanReply(pub_key, snr_in4, snr_out4, tag) && _cur == SCR_REPEATERS) _dirty = true;
}

void UITask::onAdminResponse(const ContactInfo& from, uint32_t tag, const uint8_t* data, uint8_t len) {
  RepeatersScreen* r = (RepeatersScreen*)_screens[SCR_REPEATERS];
  if (r && r->onAdminReply(from.id.pub_key, tag, data, len) && _cur == SCR_REPEATERS) _dirty = true;
}

void UITask::repLogFrom(const ContactInfo& from, const char* text) {
  char fbuf[32], tbuf[72];
  StrHelper::strncpy(fbuf, from.name[0] ? from.name : "?", sizeof(fbuf));
  StrHelper::strncpy(tbuf, text ? text : "", sizeof(tbuf));
  sanitizeAscii(fbuf);
  sanitizeAscii(tbuf);
  RepeatersScreen* r = (RepeatersScreen*)_screens[SCR_REPEATERS];
  if (r) r->onPeerLine(from.id.pub_key, fbuf, tbuf);
}

// ---------------------------------------------------------------- status helpers

// Calibrated + smoothed + LiPo-curve battery state; see Battery.h for why this
// no longer uses the board's raw getBattMilliVolts().
int UITask::batteryPercent() const { return Battery::percent(); }
bool UITask::batteryCharging() const { return Battery::charging(); }

UITask::GpsState UITask::gpsState() const {
  if (!prefs || !prefs->gps_enabled) return GPS_OFF;
  if (!sensors) return GPS_NO_MODULE;
  // MeshCore only exposes the "gps" setting when a module sent data at boot.
  const char* v = sensors->getSettingByKey("gps");
  if (!v) return GPS_NO_MODULE;
  if (v[0] != '1') return GPS_OFF;
  LocationProvider* loc = sensors->getLocationProvider();
  if (loc && loc->isValid()) return GPS_FIX;
  return _gps_fix_ms ? GPS_LOST : GPS_SEARCHING;
}

void UITask::setManualPos(double lat, double lon) {
  set.man_lat = (int32_t)lround(lat * 1000000.0);
  set.man_lon = (int32_t)lround(lon * 1000000.0);
  saveSettings();
  // A live fix keeps winning (GPS overwrites node_lat/lon every update anyway);
  // otherwise the manual position takes effect now (map "me", adverts, SOS).
  if (sensors && !gpsFix()) {
    sensors->node_lat = set.man_lat / 1000000.0;
    sensors->node_lon = set.man_lon / 1000000.0;
    // MeshCore restores node_lat/lon from its own prefs at boot, and the manual
    // position is only applied when those are empty. Save them too, or a
    // previously stored position comes back after a reboot.
    if (mesh) mesh->savePrefs();
  }
}

void UITask::clearManualPos() {
  set.man_lat = set.man_lon = 0;
  saveSettings();
  if (sensors && !gpsFix()) {
    // fall back to the last real fix this boot, else no position at all
    sensors->node_lat = _gps_fix_ms ? _gps_fix_lat : 0;
    sensors->node_lon = _gps_fix_ms ? _gps_fix_lon : 0;
    if (mesh) mesh->savePrefs();         // don't bring the old position back at boot
  }
}

void UITask::openMap(MapReq req) {
  _map_req = req;
  ScreenId under = _stack_len > 0 ? _stack[_stack_len - 1] : SCR_HOME;
  if (under == SCR_MAP || under == SCR_NEWMAPS) back();   // came here from a map
  else go(_last_map);
}

void UITask::openMapAt(double lat, double lon) {
  _map_goto_lat = lat;
  _map_goto_lon = lon;
  openMap(MAPREQ_GOTO);
}

void UITask::dropPin(double lat, double lon) {
  if (pins.full()) { toast("Pin list full (50) - delete one first", C_YELLOW); return; }
  static_cast<PinsScreen*>(_screens[SCR_PINS])->requestNew(lat, lon);
  go(SCR_PINS);
}

void UITask::openPin(int idx) {
  if (!pins.at(idx)) return;
  static_cast<PinsScreen*>(_screens[SCR_PINS])->requestPin(idx);
  go(SCR_PINS);
}

int UITask::meshBars() const {
  uint32_t now = epochNow();
  int n = 0;
  float best_snr = -30;
  for (int i = 0; i < _heard_count; i++) {
    const HeardEntry* e = heardAt(i);
    if (e && now - e->at < 1800) {
      n++;
      if (e->snr4 / 4.0f > best_snr) best_snr = e->snr4 / 4.0f;
    }
  }
  if (n == 0) return millis() - _last_rx_millis < 120000 ? 1 : 0;
  if (best_snr > 5) return 4;
  if (best_snr > 0) return 3;
  if (best_snr > -10) return 2;
  return 1;
}

bool UITask::ownPos(double& lat, double& lon) const {
  if (sensors && (sensors->node_lat != 0 || sensors->node_lon != 0)) {
    lat = sensors->node_lat;
    lon = sensors->node_lon;
    return true;
  }
  if (set.man_lat != 0 || set.man_lon != 0) {
    lat = set.man_lat / 1000000.0;
    lon = set.man_lon / 1000000.0;
    return true;
  }
  lat = lon = 0;
  return false;
}

uint32_t UITask::epochNow() const {
  return mesh ? mesh->getRTCClock()->getCurrentTime() : 0;
}

int32_t UITask::utcOffsetAt(uint32_t utc) const {
  return Tz::offsetSec((int)set.tz_zone - 1, set.tz_offset, utc);   // zone 0 = fixed offset
}

uint32_t UITask::toLocal(uint32_t utc) const {
  return utc + utcOffsetAt(utc);
}

uint32_t UITask::localEpoch() const {
  uint32_t e = epochNow();
  if (e < 1000000000) return e;                       // clock not set yet
  return toLocal(e);                                  // time zone, with daylight saving
}

void UITask::fmtClock(char* out, size_t sz) const {
  uint32_t e = localEpoch();
  if (e < 1000000000) { snprintf(out, sz, "--:--"); return; }
  DateTime dt(e);
  snprintf(out, sz, "%02d:%02d", dt.hour(), dt.minute());
}

void UITask::fmtAgo(char* out, size_t sz, uint32_t then) const {
  uint32_t now = epochNow();
  if (then == 0 || then > now) {
    snprintf(out, sz, "-");
    return;
  }
  uint32_t d = now - then;
  if (d < 60) snprintf(out, sz, "%lus", (unsigned long)d);
  else if (d < 3600) snprintf(out, sz, "%lum", (unsigned long)(d / 60));
  else if (d < 86400) snprintf(out, sz, "%luh", (unsigned long)(d / 3600));
  else snprintf(out, sz, "%lud", (unsigned long)(d / 86400));
}

void UITask::fmtContactPath(char* out, size_t sz, const ContactInfo& ct) const {
  if (!out || sz == 0) return;
  out[0] = 0;
  // 0xFF / OUT_PATH_UNKNOWN = no stored direct path (send will flood)
  if (ct.out_path_len == 0xFF) {
    snprintf(out, sz, "flood (no path)");
    return;
  }
  // path_len packs hop count (low 6 bits) and hash size (high 2 bits: 0->1B, 1->2B, 2->3B)
  uint8_t hops = (uint8_t)(ct.out_path_len & 63);
  uint8_t hsz  = (uint8_t)((ct.out_path_len >> 6) + 1);
  if (hsz > 3) hsz = 1;
  if (hops == 0) {
    snprintf(out, sz, "direct");
    return;
  }
  size_t used = 0;
  for (uint8_t h = 0; h < hops; h++) {
    if (h > 0) {
      if (used + 4 >= sz) break;
      out[used++] = ' ';
      out[used++] = '>';
      out[used++] = ' ';
      out[used] = 0;
    }
    for (uint8_t b = 0; b < hsz; b++) {
      if (used + 3 >= sz) break;
      uint8_t v = ct.out_path[(size_t)h * hsz + b];
      static const char* hex = "0123456789abcdef";
      out[used++] = hex[(v >> 4) & 0xF];
      out[used++] = hex[v & 0xF];
      out[used] = 0;
    }
  }
  if (used == 0) snprintf(out, sz, "direct");
}

void UITask::drawStatusBar(const char* title) {
  GFXcanvas16& c = cv();
  c.fillRect(0, 0, SCREEN_W, STATUS_H, C_BG_ALT);
  c.drawFastHLine(0, STATUS_H, SCREEN_W, C_FG_FAINT);
  c.setTextSize(1);
  c.setTextColor(C_FG);
  c.setCursor(6, 5);
  char t[36];
  ellipsize(t, 30, title);
  c.print(t);

  // clock (center)
  char clk[8];
  fmtClock(clk, sizeof(clk));
  c.setCursor(SCREEN_W / 2 - 15, 5);
  c.setTextColor(C_FG_DIM);
  c.print(clk);

  int x = SCREEN_W - 6;

  // battery
  int pct = batteryPercent();
  x -= 24;
  // cyan outline = Power saver on (#14); the fill keeps showing the level
  const uint16_t outline = (set.ui_flags & UIF_PWRSAVE) ? C_CYAN : C_FG_DIM;
  c.drawRect(x, 5, 18, 9, outline);
  c.fillRect(x + 18, 7, 2, 5, outline);
  if (batteryCharging()) {
    // on USB power: the real level can't be measured, so show a bolt instead
    // of a (false) full bar
    c.drawLine(x + 11, 4, x + 7, 9, C_YELLOW);
    c.drawLine(x + 12, 4, x + 8, 9, C_YELLOW);
    c.drawFastHLine(x + 7, 9, 5, C_YELLOW);
    c.drawLine(x + 11, 9, x + 7, 14, C_YELLOW);
    c.drawLine(x + 10, 9, x + 6, 14, C_YELLOW);
  } else if (pct >= 0) {
    uint16_t bc = pct > 30 ? C_GREEN : pct > 15 ? C_YELLOW : C_RED;
    c.fillRect(x + 2, 7, (14 * pct) / 100, 5, bc);
  }

  // estimated time left on battery, once there's an hour of history
  if (!batteryCharging()) {
    int h10 = BattLog::hoursLeftX10();
    if (h10 >= 0) {
      char e[6];
      if (h10 >= 999) strcpy(e, "99h+");
      else if (h10 >= 100) snprintf(e, sizeof(e), "%dh", (h10 + 5) / 10);
      else snprintf(e, sizeof(e), "%d.%dh", h10 / 10, h10 % 10);
      x -= (int)strlen(e) * 6 + 3;
      c.setTextColor(C_FG_DIM);
      c.setCursor(x, 5);
      c.print(e);
    }
  }

  // mesh signal bars
  int bars = meshBars();
  x -= 26;
  for (int i = 0; i < 4; i++) {
    int bh = 3 + i * 3;
    uint16_t bc = i < bars ? C_ACCENT : C_FG_FAINT;
    c.fillRect(x + i * 5, 14 - bh, 3, bh, bc);
  }

  // unread badge
  int unread = unreadBadgeCount();   // muted channels don't add to the badge
  if (unread > 0) {
    x -= 24;
    c.fillRoundRect(x, 3, 20, 12, 6, C_RED);
    c.setTextColor(C_ON_FILL);
    c.setCursor(x + (unread > 9 ? 4 : 8), 5);
    c.print(unread > 99 ? 99 : unread);
  }

  // GPS fix marker (green = has a position fix, faint = on but no fix yet,
  // cyan = power-save mode, module asleep until the next fix)
  if (prefs && prefs->gps_enabled) {
    x -= 12;
    uint8_t gcs = gpsCycleState();
    c.setTextColor(gcs == GPSC_SLEEP ? C_CYAN : gcs == GPSC_SEARCH ? C_FG_FAINT
                   : gpsFix() ? C_GREEN : C_FG_FAINT);
    c.setCursor(x, 5);
    c.print("G");
  }
  // WiFi marker (green = connected, yellow = connecting)
  int ws = wifiState();
  if (ws) {
    x -= 12;
    c.setTextColor(ws == 2 ? C_GREEN : C_YELLOW);
    c.setCursor(x, 5);
    c.print("W");
  }

  // Quiet now / quiet hours in force: message sounds and wake-ups are off
  if (Notify::quietActive(*this)) {
    x -= 12;
    c.setTextColor(C_PURPLE);
    c.setCursor(x, 5);
    c.print("Q");
  }

  // BLE connected marker
  if (hasConnection()) {
    x -= 12;
    c.setTextColor(C_ACCENT);
    c.setCursor(x, 5);
    c.print("B");
  }

  // Software number/symbol layer (Alt+C) is on: letters type numbers, so keep
  // a marker up the whole time, not just the short toast.
  // Drawn in the middle of the bar, away from the buttons below the corners
  // (Home's Edit and Apps), with a wide tap zone: tap = back to letters.
  _sym_badge_x = -1;
  if (_sym_shift) {
    const int bx = (SCREEN_W - 21) / 2;
    c.fillRect(bx - 3, 0, 27, STATUS_H, C_BG_ALT);   // over a long title
    drawSymBadge(bx, 3);
  }

  // recording a trail (roadmap 14): "REC" when there's room left of the
  // markers, else just the red dot
  if (trails.recording()) {
    const bool word = x - 30 > SCREEN_W / 2 + 18;   // clear of the clock
    x -= word ? 30 : 10;
    c.fillCircle(x + 3, 9, 3, C_RED);
    if (word) {
      c.setTextColor(C_RED);
      c.setCursor(x + 9, 5);
      c.print("REC");
    }
  }
}

void UITask::drawSymBadge(int x, int y) {
  if (!_sym_shift) { _sym_badge_x = -1; return; }
  _sym_badge_x = x;                  // tap zone (dispatchInput) is centred on it
  GFXcanvas16& c = cv();
  c.fillRoundRect(x, y, 21, 12, 3, C_CYAN);
  c.setTextSize(1);
  c.setTextColor(C_BG);
  c.setCursor(x + 2, y + 2);
  c.print("123");
}

// ---------------------------------------------------------------- main loop

void UITask::loop() {
  Battery::update();                       // ~1 sample/s, also feeds MyMesh reports
  BattLog::tick(hw.isDisplayOn());         // history + time-left estimate
  if (!_booted) return;

  // repaint when the battery indicator changes (plug/unplug, level step)
  {
    static int last_pct = -2;
    static bool last_chg = false;
    int p = Battery::percent();
    bool ch = Battery::charging();
    if (p != last_pct || ch != last_chg) {
      last_pct = p; last_chg = ch;
      if (hw.isDisplayOn()) _dirty = true;
    }
  }

  AsyncSave::userActiveAt(hw.lastActivityMillis());   // background saves wait while you type
  store.loop();
  // notification WAV clip from SD (Notify.cpp): next slice + speaker refill;
  // voice (beta) takes the speaker over at once
  if (hw.wavBusy()) {
    if (voiceBusy()) hw.wavStop();
    else hw.soundPoll();
  }
  reacts.loop();
  CovLog::tick();                          // coverage log: write a batch to SD when due
  cprefs.tick(*this);                      // contacts: optional clean-up of old ones
  if (_web) _web->handleClient();          // remote screen web server
  remoteScreenPoll();                      // ...and the frame it is sending
  if (_cur == SCR_FILES)                   // SD file manager: time-sliced card work
    static_cast<FilesScreen*>(_screens[SCR_FILES])->poll();
  if (_cur == SCR_UPDATE)                  // firmware update: SD slices, restart when done
    static_cast<UpdateScreen*>(_screens[SCR_UPDATE])->poll();

  // noise floor sampling (4x/sec)
  if (millis() - _last_noise_sample > 250) {
    _last_noise_sample = millis();
    _last_noise = mesh->getNoiseFloorNow();
    int8_t v = _last_noise < -128 ? -128 : (_last_noise > 0 ? 0 : (int8_t)_last_noise);
    _noise[_noise_head] = v;
    _noise_head = (_noise_head + 1) % NOISE_SAMPLES;
    chanSample(_last_noise);
    if (_cur == SCR_NOISE && hw.isDisplayOn()) _dirty = true;
  }

  dispatchInput();

#ifdef MESHDECK_BETA
  // TX: drain encode queue on loop. RX decode runs on dedicated c2dec task
  // (large internal stack; half-duplex with c2work).
  {
    VoiceScreen* vs = static_cast<VoiceScreen*>(_screens[SCR_VOICE]);
    if (vs && (_cur == SCR_VOICE || vs->isInCall())) {
      vs->pollPTT();
      vs->pollRxPlayback();  // ensures c2dec is alive while listening
    }
  }
#endif

  // auto-advert: periodic flood advert so nearby nodes keep discovering us
  if (set.adv_interval_min > 0) {
    uint32_t period = (uint32_t)set.adv_interval_min * 60000UL;
    if (millis() - _last_auto_adv > period) {
      _last_auto_adv = millis();
      if (mesh) { mesh->advertFlood(); termLog(C_TERM_TX, "auto-advert (flood)"); }
    }
  }
  // auto-advert on movement: flood an advert once we've moved past the set
  // distance (>=30 s apart), so trackers update without spamming while still. (#10)
  {
    uint8_t mv = set.adv_move_10m;                  // threshold in units of 10 m; 0 = off
    if (mv > 0 && gpsFix() && sensors) {
      double lat = sensors->node_lat, lon = sensors->node_lon;
      if (_adv_last_lat == 0 && _adv_last_lon == 0) { _adv_last_lat = lat; _adv_last_lon = lon; }
      else {
        double dlat = (lat - _adv_last_lat) * 111320.0;
        double dlon = (lon - _adv_last_lon) * 111320.0 * cos(lat * 3.14159265 / 180.0);
        double dist = sqrt(dlat * dlat + dlon * dlon);
        if (dist >= mv * 10.0 && millis() - _adv_move_ms > 30000UL) {
          _adv_move_ms = millis(); _adv_last_lat = lat; _adv_last_lon = lon;
          if (mesh) { mesh->advertFlood(); termLog(C_TERM_TX, "auto-advert (moved %dm)", (int)dist); }
        }
      }
    }
  }

  // Power saver (#14): when enabled (UIF_PWRSAVE), drop the CPU to 80 MHz
  // while the screen is off and restore 240 MHz when it's on. 80 MHz still runs
  // WiFi/BLE and the LoRa SPI, so reachability is unaffected.
  {
    uint8_t want = (set.ui_flags & UIF_PWRSAVE) ? (hw.isDisplayOn() ? 240 : 80) : 240;
    if (want != _cpu_mhz) { setCpuFrequencyMhz(want); _cpu_mhz = want; }
  }

  // SOS beacon: repeat an SOS + latest position until cancelled
  if (_sos_active && millis() - _sos_last > 120000UL) {
    sendSOSNow();
  }
  Sos::loop(*this);                        // received SOS: pop-up + alarm
  Find::loop(*this);                       // Find my T-Deck alarm

  // NTP clock sync: when WiFi is connected, fetch UTC once and set the RTC.
  if (wifiState() == 2) {
    // Remote screen kept on: start it again after a restart or a WiFi drop
    if (_remote_want && !_remote_on) startRemoteScreen();
    if (!_ntp_started) {
      configTime(0, 0, "pool.ntp.org", "time.nist.gov");
      _ntp_started = true;
      _ntp_last_try = millis();
    } else if (!_ntp_done && millis() - _ntp_last_try > 500) {
      _ntp_last_try = millis();
      time_t now = time(nullptr);
      if (now > 1700000000) {
        if (mesh) mesh->getRTCClock()->setCurrentTime((uint32_t)now);
        _ntp_done = true;
        toast("Clock synced (NTP)", C_GREEN);
      }
    }
  } else {
    _ntp_started = false;
    _ntp_done = false;
    if (_remote_on) stopRemoteScreen();
  }

  // USB serial -> terminal commands
  while (Serial.available()) {
    char ch = Serial.read();
    if (ch == '\n' || ch == '\r') {
      if (_ser_len > 0) {
        _ser_line[_ser_len] = 0;
        _ser_len = 0;
        TerminalScreen* t = (TerminalScreen*)_screens[SCR_TERMINAL];
        t->execCommand(_ser_line);
      }
    } else if (_ser_len < (int)sizeof(_ser_line) - 1) {
      _ser_line[_ser_len++] = ch;
    }
  }

  // 1 Hz tick for clocks etc
  if (millis() - _last_tick > 1000) {
    _last_tick = millis();
    // Stuck login pending: free UI so ENTER on password can work again
    if (_login_pending_valid && _login_pending_ms &&
        (int32_t)(millis() - _login_pending_ms) > (int32_t)LOGIN_PENDING_TIMEOUT_MS) {
      const bool was_auto = _login_pending_from_auto;
      // No RESPONSE usually means wrong password, clock/replay, offline, or
      // (historically) a stale direct path. Reset path so a retry floods cleanly.
      if (mesh) {
        if (ContactInfo* live =
                mesh->lookupContactByPubKey(_login_pending_prefix, 6)) {
          if (live->out_path_len != OUT_PATH_UNKNOWN) {
            mesh->resetPathTo(*live);
            termLog(C_TERM_SYS, "login timeout: path reset for %s", live->name);
          }
        }
        mesh->clearPendingLogin();
      }
      clearLoginPending("timeout (no response)");
      toast("Login timed out - check pwd/clock, retry", C_YELLOW);
      RepeatersScreen* rs = (RepeatersScreen*)_screens[SCR_REPEATERS];
      if (rs) rs->onLoginFinished("sys", false);
      // Retry auto-login later; after manual timeout wait longer so user can act
      _auto_login_at = millis() + (was_auto ? 1500 : 15000);
    }
    // End room sync windows that finished quietly / hit max; refresh countdown UI
    for (int i = 0; i < ROOM_SYNC_SLOTS; i++) {
      if (!_room_sync[i].active) continue;
      if (roomSyncRemainingMs(_room_sync[i].prefix) == 0)
        endRoomSync(_room_sync[i].prefix, "quiet/timeout");
      else
        _dirty = true;  // countdown chip / compose hint
    }
    if (_auto_login_at && (int32_t)(millis() - _auto_login_at) >= 0) {
      _auto_login_at = 0;
      tryAutoLoginRooms();
    }
    // remember the last real GPS fix (for "fix lost N min ago" and clearManualPos)
    if (gpsState() == GPS_FIX) {
      LocationProvider* loc = sensors->getLocationProvider();
      _gps_fix_ms = millis();
      _gps_fix_lat = loc->getLatitude() / 1000000.0;
      _gps_fix_lon = loc->getLongitude() / 1000000.0;
    }
    gpsPowerTick(*this);   // GPS power saving: wake / sleep the module (#30)
    // trail recording runs whatever is on screen (and with the screen off)
    if (trails.tick(*this) && (_cur == SCR_MAP || _cur == SCR_NEWMAPS) && hw.isDisplayOn())
      _dirty = true;                     // the map's trail banner changed
    deliveryTick();                        // per-DM ACK timers
    _screens[_cur]->tick1s();
#ifdef MESHDECK_BETA
    // Ring timeout / Codec2 finish while user is on another screen (incoming)
    if (_cur != SCR_VOICE) {
      VoiceScreen* vs = static_cast<VoiceScreen*>(_screens[SCR_VOICE]);
      if (vs && (vs->hasIncomingCall() || vs->isInCall()))
        vs->tick1s();
    }
#endif
    if ((_cur == SCR_HOME || _cur == SCR_DIAG) && hw.isDisplayOn()) _dirty = true;
    if (lockShowing()) {                 // lock clock + wrong-PIN countdown
      _lock->tick1s();
      if (hw.isDisplayOn()) _dirty = true;
    }
#ifdef MESHDECK_BETA
    {
      VoiceScreen* vs_in = static_cast<VoiceScreen*>(_screens[SCR_VOICE]);
      if (vs_in && vs_in->hasIncomingCall()) {
        _dirty = true;
        hw.kickActivity();  // don't sleep while ringing
      }
    }
#endif
    checkDim();
  }

  // keep the Settings screen live so the input-test readout updates smoothly
  if (_cur == SCR_SETTINGS && hw.isDisplayOn() && millis() - _last_settings_refresh > 100) {
    _last_settings_refresh = millis();
    _dirty = true;
  }

  if (_toast_until && millis() > _toast_until) {
    _toast_until = 0;
    _dirty = true;
  }

  if (_dirty && hw.isDisplayOn()) {
    _dirty = false;
    drawAll();
  }
}
void UITask::checkDim() {
  if (set.timeout_s == 0) return;
  uint32_t idle = millis() - hw.lastActivityMillis();
  // a short look after a message (Notify Wake = 10 s) ends like a timeout
  bool expired = idle > (uint32_t)set.timeout_s * 1000 || Notify::shortWakeOver(hw);

  if (set.always_on) {
    // Always-On Clock: don't power the panel off (the clock must stay visible),
    // but after the timeout drop to a low backlight to save battery instead of
    // sitting at full brightness. Restore the user's brightness on activity. (#1)
    const uint8_t DIM = 30;               // matches the min brightness (30..255)
    if (hw.isDisplayOn()) {
      uint8_t target = expired ? DIM : set.brightness;
      if (target != _dim_level) { hw.setBacklight(target); _dim_level = target; }
      if (expired && _lock) _lock->onSleep();   // dimmed = asleep for the lock screen
    }
    return;
  }

  if (hw.isDisplayOn() && expired) {
    // Lock first and draw it into the frame buffer, so the screen that was
    // showing never flashes up when the display wakes.
    if (_lock) { _lock->onSleep(); if (lockShowing()) _lock->draw(); }
    hw.displayOff();
  }
}

bool UITask::lockNow() {
  if (!_lock || !_lock->lockNow()) return false;
  _dirty = true;
  return true;
}

// The lock stays out of the way of the call screen (MESHDECK_BETA voice: an
// accepted incoming call opens it), the incoming SOS alert (someone needs
// help: it must be seen, and Acknowledge / Silence must work without the PIN)
// and first-boot setup. It is still there when you leave them.
bool UITask::lockShowing() const {
  return _lock && _lock->showing() && _cur != SCR_VOICE && _cur != SCR_SOSALERT &&
         _cur != SCR_FIND && _cur != SCR_ONBOARD;
}

// Remap a letter key to the number/symbol printed on it (T-Deck legend), used
// when the software symbol layer is active. Numbers/other chars pass through.
static uint8_t symMap(uint8_t k) {
  uint8_t c = (k >= 'A' && k <= 'Z') ? (uint8_t)(k - 'A' + 'a') : k;
  switch (c) {
    case 'q': return '#'; case 'w': return '1'; case 'e': return '2'; case 'r': return '3';
    case 't': return '('; case 'y': return ')'; case 'u': return '_'; case 'i': return '-';
    case 'o': return '+'; case 'p': return '@';
    case 'a': return '*'; case 's': return '4'; case 'd': return '5'; case 'f': return '6';
    case 'g': return '/'; case 'h': return ':'; case 'j': return ';'; case 'k': return '\'';
    case 'l': return '"';
    case 'z': return '7'; case 'x': return '8'; case 'c': return '9'; case 'v': return '?';
    case 'b': return '!'; case 'n': return ','; case 'm': return '.';
    case '$': return '0';
    default:  return k;   // digits, space, enter, backspace, etc. unchanged
  }
}

// Quick panel (#19) shortcuts, kept here so they're easy to change:
//  * QUICK_PANEL_KEY: a key code no screen uses for typing. Alt+C reaches us as
//    0x0C (Ctrl-style code), so Alt+Q is expected to arrive as 0x11. The code
//    each key sends shows in Settings > Trackball speed (input test) and on USB
//    serial as "[kbd] raw=". Set it to 0 to turn the key off.
//  * A swipe down that starts within QUICK_SWIPE_TOP px of the top edge (the
//    status bar). Drags that start there aren't passed to the screen; the lift
//    still is (so screens can reset their drag state) unless it opened the panel.
#define QUICK_PANEL_KEY  0x11
// Tap zone of the "123" badge (centre of the status bar): a thumb aimed at the
// top edge lands lower, so it reaches down to just above Home's buttons (y 40).
#define SYM_TAP_BOTTOM   40
#define SYM_TAP_HALF_W   45
#define QUICK_SWIPE_TOP  16

// Screens the Quick panel must not open over: leaving the incoming SOS alert
// silences it (and would skip its input guard), and leaving the Voice screen
// hangs up a call.
static bool quickBlockedOn(ScreenId s) {
  return s == SCR_SOSALERT || s == SCR_VOICE;
}

bool UITask::quickSwipe(const TouchEvent& te) {
  if (quickBlockedOn(_cur)) return false;
  if (te.kind != TouchEvent::DRAG && te.kind != TouchEvent::RELEASE) return false;
  if (hw.touchStartY() >= QUICK_SWIPE_TOP) return false;
  if (te.kind == TouchEvent::DRAG) return true;
  if (te.dy >= 40 && te.dy > abs(te.dx) && _cur != SCR_QUICK) {
    go(SCR_QUICK);
    return true;
  }
  return false;
}

void UITask::dispatchInput() {
  // any input wakes the display
  uint8_t k = hw.readKey();
  if (k) Serial.printf("[kbd] raw=%u\n", k);   // diagnostics: what the keyboard sends

  // readKey() resets a wedged I2C bus by itself; note each reset in the Terminal
  {
    static uint16_t seen_recoveries = 0;
    uint16_t r = hw.i2cRecoveries();
    if (r != seen_recoveries) {
      seen_recoveries = r;
      termLog(C_TERM_ERR, "kbd: no reply, I2C bus reset #%u%s", (unsigned)r,
              hw.kbRecoveryPaused() ? " (pausing resets)" : "");
    }
    static uint16_t seen_ghosts = 0;
    uint16_t g = hw.touchGhosts();
    if (g != seen_ghosts) {
      seen_ghosts = g;
      termLog(C_TERM_ERR, "touch: ignoring stuck point at %d,%d",
              hw.touchGhostX(), hw.touchGhostY());
    }
  }

  // Software number/symbol layer. The stock keyboard chip's Alt key does NOT
  // emit numbers on many T-Deck units, so we provide our own. Alt+C reaches us
  // as 0x0C and toggles the layer; when active, letters map to their printed
  // number/symbol. (Settings text fields also toggle it with the trackball.)
  if (k == 0x0C) {
    _sym_shift = !_sym_shift;
    _sym_field = false;
    toast(_sym_shift ? "123 / symbols ON" : "letters", _sym_shift ? C_ACCENT : C_FG_DIM);
    _dirty = true;
    k = 0;
  }
  if (k && _sym_shift) k = symMap(k);
  if (!k && _inj_key) { k = _inj_key; _inj_key = 0; }        // web remote-screen key
  NavEvent nv = hw.readNav();
  if (nv == NAV_NONE && _inj_nav) { nv = (NavEvent)_inj_nav; _inj_nav = 0; }
  TouchEvent te;
  bool has_touch = hw.readTouch(te);
  if (!has_touch && _inj_tap) {
    te.kind = TouchEvent::TAP; te.x = _inj_x; te.y = _inj_y; has_touch = true; _inj_tap = false;
  }

  // A layer the trackball switched on in a text field ends with the field.
  if (_sym_field && _sym_shift && !(_screens[_cur] && _screens[_cur]->textFieldOpen())) symOff();

  // Find my T-Deck alarm: any key, ball move or touch stops it, whatever is on
  // screen (the lock stays locked), and is not passed on.
  if (Find::active() && (k || nv != NAV_NONE || has_touch)) {
    Find::stop(*this);
    return;
  }

  if (!hw.isDisplayOn()) {
    if (k || nv != NAV_NONE || has_touch) {
      hw.displayOn();
      _dirty = true;
    }
    return;
  }

  Screen* s = _screens[_cur];
  bool used = false;

#ifdef MESHDECK_BETA
  // Incoming voice call: Accept/Decline captures all input above the screen
  VoiceScreen* vs_ring = static_cast<VoiceScreen*>(_screens[SCR_VOICE]);
  if (vs_ring && vs_ring->hasIncomingCall()) {
    if (k) {
      if (k == 0x0D || k == ' ') {
        vs_ring->acceptInbound();
        go(SCR_VOICE);
      } else if (k == 'n' || k == 'N' || k == 0x1B) {
        vs_ring->rejectInbound(true);
      }
      // swallow everything else while ringing
      used = true;
      _dirty = true;
    }
    if (nv != NAV_NONE) {
      if (nv == NAV_SELECT) {
        vs_ring->acceptInbound();
        go(SCR_VOICE);
      } else if (nv == NAV_BACK) {
        vs_ring->rejectInbound(true);
      }
      used = true;
      _dirty = true;
    }
    if (has_touch) {
      // Tap left half = decline, right half = accept
      if (te.kind == TouchEvent::TAP) {
        if (te.x < SCREEN_W / 2)
          vs_ring->rejectInbound(true);
        else {
          vs_ring->acceptInbound();
          go(SCR_VOICE);
        }
      }
      used = true;
      _dirty = true;
    }
    return;
  }
#endif

  // Lock screen: takes every key, ball move and touch until unlocked. Comes
  // after the incoming-call block above, so a ringing call can still be
  // answered or declined while locked.
  if (lockShowing()) {
    if (k) _lock->key(k);
    if (nv != NAV_NONE) _lock->nav(nv);
    if (has_touch) _lock->touch(te);
    if (k || nv != NAV_NONE || has_touch) _dirty = true;
    return;
  }

  if (k && QUICK_PANEL_KEY && k == QUICK_PANEL_KEY) {
    if (!quickBlockedOn(_cur)) {         // ignored on the SOS alert / a call
      toggleQuickPanel();
      s = _screens[_cur];
      _dirty = true;
    }
    k = 0;
  }
  if (k) {
    used = s->key(k);
    if (!used) {
      // keyboard fallback navigation: only fires when the current screen did
      // NOT consume the key, so text screens (chat/terminal) are unaffected.
      // i/k = up/down, j/l = left/right, space/enter = select.
      switch (k) {
        case 'i': case 'I': used = s->nav(NAV_UP); break;
        case 'k': case 'K': used = s->nav(NAV_DOWN); break;
        case 'j': case 'J': used = s->nav(NAV_LEFT); break;
        case 'l': case 'L': used = s->nav(NAV_RIGHT); break;
        case ' ': used = s->nav(NAV_SELECT); break;
        case 0x08:            // backspace
        case 0x7F:            // delete (some T-Deck keebs send this for backspace)
        case 0x1B:            // esc
        case '`':             // handy always-back key
          back(); used = true; break;
      }
    }
    _dirty = true;
  }
  if (nv != NAV_NONE) {
    used = s->nav(nv);
    if (!used && nv == NAV_BACK) back();   // trackball press-and-hold = back
    _dirty = true;
  }
  if (has_touch && te.kind == TouchEvent::TAP && _sym_shift && _sym_badge_x >= 0 &&
      te.y < SYM_TAP_BOTTOM && te.x >= _sym_badge_x + 10 - SYM_TAP_HALF_W &&
      te.x <= _sym_badge_x + 10 + SYM_TAP_HALF_W) {
    symOff();                                  // tap the "123" badge: back to letters
    toast("letters", C_FG_DIM);
  } else if (has_touch && quickSwipe(te)) {
    _dirty = true;
  } else if (has_touch) {
    used = s->touch(te);
    if (!used && te.kind == TouchEvent::RELEASE && te.dx > 90 && abs(te.dy) < 60) back();  // swipe right = back
    _dirty = true;
  }
}

void UITask::drawAll() {
  if (lockShowing()) _lock->draw();
  else _screens[_cur]->draw();

  // toast popup overlays everything
  if (_toast_until && millis() < _toast_until && _toast[0]) {
    GFXcanvas16& c = cv();
    const int ts = txtRead();
    if (ts == 1) {                         // Normal text: one line, as always
      int w = Emo::width(_toast) + 20;
      if (w > SCREEN_W - 10) w = SCREEN_W - 10;
      int x = (SCREEN_W - w) / 2;
      c.fillRoundRect(x, 24, w, 22, 8, C_BG_RAISED);
      c.drawRoundRect(x, 24, w, 22, 8, _toast_color);
      c.setTextSize(1);
      c.setTextColor(C_FG);
      c.setCursor(x + 10, 31);
      char t[sizeof(_toast)];
      Emo::fit(t, sizeof(t), _toast, w - 16);
      c.print(t);
    } else {
      // Large / Huge: wrap at spaces onto up to 4 lines (widths in px, so
      // emoji and UTF-8 letters measure as they draw)
      const int lh = 8 * ts + 3, maxw = SCREEN_W - 10 - 20;
      const char* starts[4];
      int lens[4], nl = 0, widest = 0;
      const char* p = _toast;
      while (*p && nl < 4) {
        int i = 0, px = 0, sp = -1, sp_px = 0;
        while (p[i]) {
          int cpx;
          const int n = Emo::cluster(p + i, ts, &cpx);
          if (n <= 0 || px + cpx > maxw) break;
          if (p[i] == ' ') { sp = i; sp_px = px; }
          px += cpx;
          i += n;
        }
        int n = i, w = px;
        if (p[i] && sp > 0) { n = sp; w = sp_px; }        // break at the last space
        if (n == 0) { n = Emo::cluster(p, ts, &w); if (n <= 0) break; }   // too wide: one unit
        starts[nl] = p;
        lens[nl] = n;
        if (w > widest) widest = w;
        nl++;
        p += n;
        while (*p == ' ') p++;
      }
      const int w = widest + 20, h = nl * lh + 11;
      const int x = (SCREEN_W - w) / 2;
      c.fillRoundRect(x, 24, w, h, 8, C_BG_RAISED);
      c.drawRoundRect(x, 24, w, h, 8, _toast_color);
      c.setTextSize(ts);
      c.setTextColor(C_FG);
      for (int i = 0; i < nl; i++) {
        c.setCursor(x + 10, 24 + 7 + i * lh);
        for (int k = 0; k < lens[i]; k++) c.write(starts[i][k]);
      }
      c.setTextSize(1);
    }
  }

#ifdef MESHDECK_BETA
  // Incoming call modal sits above the current screen (and toast)
  VoiceScreen* vs = static_cast<VoiceScreen*>(_screens[SCR_VOICE]);
  if (vs && vs->hasIncomingCall() && _cur != SCR_VOICE) {
    vs->drawIncomingOverlay(cv());
  }
#endif

  hw.push();
}

// ---------------------------------------------------------------- discovery / SOS / presets

void UITask::discover() {
  if (mesh) mesh->advertFlood();
  toast("Advert sent - listening...", C_CYAN);
  termLog(C_TERM_TX, "discover: flood advert sent");
  go(SCR_LASTHEARD);
}

void UITask::applyPreset(float freq, float bw, uint8_t sf, uint8_t cr) {
  if (!prefs || !mesh) return;
  prefs->freq = freq;
  prefs->bw = bw;
  prefs->sf = sf;
  prefs->cr = cr;
  mesh->applyRadioPrefs();
  mesh->savePrefs();
  char fq[16];
  snprintf(fq, sizeof(fq), "%.3f", freq);
  termLog(C_TERM_SYS, "radio preset: %s MHz sf%d bw%.1f cr%d", fq, (int)sf, bw, (int)cr);
}

void UITask::finishOnboarding() {
  set.configured = 1;
  saveSettings();
  goHome();
}

void UITask::toggleSOS() {
  if (_sos_active) {
    stopSOS("Stopped by you");
    toast("SOS cancelled", C_YELLOW);
    termLog(C_TERM_SYS, "SOS cancelled");
    return;
  }
  startSOSHere(0);          // Public
}

// End the beacon and remember why, so the SOS screen can say so and offer "I am OK".
void UITask::stopSOS(const char* why) {
  if (!_sos_active) return;
  _sos_active = false;
  _sos_ended = true;
  StrHelper::strncpy(_sos_end_why, why, sizeof(_sos_end_why));
  _sos_end_chan = _sos_chan;
  _sos_end_drill = _sos_drill;
  _sos_end_mecp = _sos_mecp;
  _sos_pin = false;
  _sos_chan = 0;
  _sos_drill = false;
  _dirty = true;
}

void UITask::sosAcked(const char* by) {
  if (!_sos_active) return;
  char why[40];
  snprintf(why, sizeof(why), "Acknowledged by %s", by && by[0] ? by : "?");
  stopSOS(why);
  char t[64];
  snprintf(t, sizeof(t), "SOS %s - beacon stopped", why);
  toast(t, C_GREEN);
  termLog(C_TERM_RX, "%s", t);
  if (!hw.isDisplayOn()) hw.displayOn();
  hw.kickActivity();
  hw.chimeMessage();
}

void UITask::sosSendOk() {
  if (!_sos_ended) return;
  char msg[80];
  if (_sos_end_drill)
    snprintf(msg, sizeof(msg), "%sDRILL - SOS cancelled - drill over", _sos_end_mecp ? "MECP/3/D03 " : "");
  else
    snprintf(msg, sizeof(msg), "%sSOS cancelled - I am OK", _sos_end_mecp ? "MECP/2/B03 " : "");
  if (mesh && sendChannel((uint8_t)_sos_end_chan, msg)) {
    _sos_ended = false;
    toast(_sos_end_drill ? "Drill over sent" : "\"I am OK\" sent", C_GREEN);
  }
  _dirty = true;
}

// Shared checks for both kinds of SOS. Returns false (with a toast) if it can't start.
static bool sosCanStart(UITask& ui, MyMesh* mesh, int channel_idx, bool active) {
  if (ui.set.sos_disabled) { ui.toast("SOS is disabled in Settings", C_YELLOW); return false; }
  if (active) { ui.toast("An SOS is already active", C_YELLOW); return false; }
  ChannelDetails ch;
  if (channel_idx < 0 || !mesh || !mesh->getChannel(channel_idx, ch)) {
    ui.toast("No such channel", C_RED);
    return false;
  }
  return true;
}

bool UITask::startSOSHere(int channel_idx, bool drill) {
  if (!sosCanStart(*this, mesh, channel_idx, _sos_active)) return false;
  // Require a real location before the beacon can arm: a live GPS fix if a
  // module is connected, otherwise the manual position.
  double lat, lon;
  if (!ownPos(lat, lon)) {
    toast("Set a location first (GPS or manual)", C_YELLOW);
    hw.chimeError();
    _dirty = true;
    return false;
  }
  _sos_pin = false;
  _sos_chan = channel_idx;
  _sos_drill = drill;
  _sos_mecp = Sos::cfg.format == Sos::FMT_MECP;
  _sos_sends = 0;
  _sos_ended = false;
  _sos_active = true;
  hw.chimeError();
  _sos_last = 0;            // force an immediate first broadcast
  sendSOSNow();
  toast(drill ? "SOS DRILL - broadcasting" : "SOS ACTIVE - broadcasting", drill ? C_ORANGE : C_RED);
  _dirty = true;
  return true;
}

void UITask::fmtOwnSOS(char* out, size_t n, double lat, double lon) const {
  snprintf(out, n, "SOS! %s needs help @ %.5f,%.5f", prefs ? prefs->node_name : "?", lat, lon);
}

void UITask::openSOSFor(int pin_idx) {
  static_cast<SOSScreen*>(_screens[SCR_SOS])->request(pin_idx);
  go(SCR_SOS);
}

void UITask::fmtPinSOS(char* out, size_t n, const char* label, double lat, double lon) const {
  // The channel already shows who sent it, so the text only says where.
  snprintf(out, n, "SOS! Help needed at %s @ %.5f,%.5f", label, lat, lon);
}

bool UITask::startSOSAt(double lat, double lon, const char* label, int channel_idx, bool drill) {
  if (!sosCanStart(*this, mesh, channel_idx, _sos_active)) return false;
  _sos_pin = true;
  _sos_lat = lat;
  _sos_lon = lon;
  StrHelper::strncpy(_sos_label, label, sizeof(_sos_label));
  sanitizeAscii(_sos_label);
  _sos_chan = channel_idx;
  _sos_drill = drill;
  _sos_mecp = Sos::cfg.format == Sos::FMT_MECP;
  _sos_sends = 0;
  _sos_ended = false;
  _sos_active = true;
  hw.chimeError();
  _sos_last = 0;            // force an immediate first broadcast
  sendSOSNow();
  toast(drill ? "SOS DRILL - broadcasting" : "SOS ACTIVE - broadcasting", drill ? C_ORANGE : C_RED);
  _dirty = true;
  return true;
}

void UITask::fmtSOSBeacon(char* out, size_t n, const char* pin_label, bool have_pos,
                          double lat, double lon, bool drill, bool mecp) const {
  const char* me = prefs ? prefs->node_name : "?";
  if (!mecp) {                             // MeshDeck's own text (the default)
    char m[110];
    if (pin_label) fmtPinSOS(m, sizeof(m), pin_label, lat, lon);
    else if (have_pos) fmtOwnSOS(m, sizeof(m), lat, lon);
    else snprintf(m, sizeof(m), "SOS! %s needs help (no GPS fix)", me);
    snprintf(out, n, "%s%s", drill ? "DRILL - " : "", m);
    return;
  }
  // MECP (CC0 spec): codes first, then the position, then the readable text.
  // Real: severity 0 MAYDAY + B01 beacon. Drill: severity 3 + D01 so MECP apps
  // treat it as practice. P05 = "at these coordinates".
  char said[64];
  if (pin_label) snprintf(said, sizeof(said), "SOS! Help needed at %s", pin_label);
  else if (have_pos) snprintf(said, sizeof(said), "SOS! %s needs help", me);
  else snprintf(said, sizeof(said), "SOS! %s needs help (no GPS fix)", me);
  const char* head = drill ? "MECP/3/D01 B01" : "MECP/0/B01";
  if (pin_label || have_pos)
    snprintf(out, n, "%s P05 %.5f,%.5f %s%s", head, lat, lon, drill ? "DRILL - " : "", said);
  else
    snprintf(out, n, "%s %s%s", head, drill ? "DRILL - " : "", said);
}

void UITask::sendSOSNow() {
  _sos_last = millis();
  char msg[140];
  double lat, lon;
  if (_sos_pin) {
    fmtSOSBeacon(msg, sizeof(msg), _sos_label, true, _sos_lat, _sos_lon, _sos_drill, _sos_mecp);
  } else {
    const bool have = ownPos(lat, lon);
    fmtSOSBeacon(msg, sizeof(msg), nullptr, have, lat, lon, _sos_drill, _sos_mecp);
  }
  sendChannel((uint8_t)_sos_chan, msg);   // Public unless a pin SOS chose another
  termLog(C_TERM_TX, "%s", msg);
  if (_sos_sends < 65535) _sos_sends++;
  // optional auto-stop after N sends (Settings: SOS auto-stop; default never)
  if (Sos::cfg.auto_stop && _sos_sends >= Sos::cfg.auto_stop) {
    char why[40];
    snprintf(why, sizeof(why), "Stopped after %u sends", (unsigned)_sos_sends);
    stopSOS(why);
    toast(why, C_YELLOW);
    termLog(C_TERM_SYS, "SOS %s", why);
  }
}

// ---------------------------------------------------------------- Room / repeater credentials

void UITask::loadRoomCreds() {
  _room_cred_n = 0;
  memset(_room_session_ok, 0, sizeof(_room_session_ok));
  memset(_room_auto_tries, 0, sizeof(_room_auto_tries));
  _auto_login_wait_rounds = 0;
  File f = SPIFFS.open(ROOM_CRED_FILE, "r");
  if (!f) return;
  uint32_t magic = 0;
  int n = 0;
  if (f.read((uint8_t*)&magic, 4) != 4 || magic != ROOM_CRED_MAGIC) { f.close(); return; }
  if (f.read((uint8_t*)&n, 4) != 4 || n < 0 || n > ROOM_CRED_MAX) { f.close(); return; }
  bool scrubbed = false;
  for (int i = 0; i < n; i++) {
    if (f.read((uint8_t*)&_room_creds[i], sizeof(RoomCred)) != sizeof(RoomCred)) break;
    _room_creds[i].password[sizeof(_room_creds[i].password) - 1] = 0;
    _room_creds[i].name[sizeof(_room_creds[i].name) - 1] = 0;
    // Migration: never auto-login repeaters (passwords may still be saved)
    if (_room_creds[i].type != ADV_TYPE_ROOM && _room_creds[i].auto_login) {
      _room_creds[i].auto_login = 0;
      scrubbed = true;
    }
    _room_cred_n++;
  }
  f.close();
  if (scrubbed) saveRoomCreds();
  termLog(C_TERM_SYS, "room logins: %d saved", _room_cred_n);
}

int UITask::roomCredIndex(const uint8_t* prefix6) const {
  if (!prefix6) return -1;
  for (int i = 0; i < _room_cred_n; i++)
    if (memcmp(_room_creds[i].pub_prefix, prefix6, 6) == 0) return i;
  return -1;
}

void UITask::markRoomSessionOk(const uint8_t* prefix6) {
  int i = roomCredIndex(prefix6);
  if (i >= 0) _room_session_ok[i] = 1;
}

bool UITask::roomSessionOk(const uint8_t* prefix6) const {
  int i = roomCredIndex(prefix6);
  return i >= 0 && _room_session_ok[i] != 0;
}

uint8_t UITask::autoLoginMaxTries() const {
  uint8_t n = set.room_login_tries;
  if (n < 1) n = AUTO_LOGIN_TRIES_DEFAULT;
  if (n > AUTO_LOGIN_TRIES_MAX) n = AUTO_LOGIN_TRIES_MAX;
  return n;
}

bool UITask::roomNeedsAutoLogin(int idx) const {
  if (idx < 0 || idx >= _room_cred_n) return false;
  const RoomCred& e = _room_creds[idx];
  // Auto-login is for rooms only - never boot-login repeaters
  if (e.type != ADV_TYPE_ROOM) return false;
  // auto_login alone is enough - blank passwords are valid for some rooms
  if (!e.auto_login) return false;
  if (_room_session_ok[idx]) return false;
  if (_room_auto_tries[idx] >= autoLoginMaxTries()) return false;
  if (!mesh) return false;
  ContactInfo* live = mesh->lookupContactByPubKey(e.pub_prefix, 6);
  // Contact not in book yet - still "needs" auto-login when it appears
  if (!live) return true;
  // Live type wins if contact book disagrees with saved cred
  if (live->type != ADV_TYPE_ROOM) return false;
  if (mesh->isLoggedInto(live->id.pub_key)) return false;
  return true;
}

void UITask::clearLoginPending(const char* why) {
  if (!_login_pending_valid) return;
  _login_pending_valid = false;
  _login_pending_ms = 0;
  _login_pending_pwd[0] = 0;
  _login_pending_from_auto = false;
  if (why) termLog(C_TERM_SYS, "login pending cleared: %s", why);
}

int UITask::roomSyncIndex(const uint8_t* prefix6) const {
  if (!prefix6) return -1;
  for (int i = 0; i < ROOM_SYNC_SLOTS; i++) {
    if (_room_sync[i].active &&
        memcmp(_room_sync[i].prefix, prefix6, 6) == 0)
      return i;
  }
  return -1;
}

void UITask::beginRoomSync(const uint8_t* prefix6) {
  if (!prefix6) return;
  int idx = roomSyncIndex(prefix6);
  if (idx < 0) {
    // Free slot or replace oldest
    idx = 0;
    uint32_t oldest = UINT32_MAX;
    for (int i = 0; i < ROOM_SYNC_SLOTS; i++) {
      if (!_room_sync[i].active) { idx = i; break; }
      if (_room_sync[i].login_ms < oldest) {
        oldest = _room_sync[i].login_ms;
        idx = i;
      }
    }
  }
  memcpy(_room_sync[idx].prefix, prefix6, 6);
  _room_sync[idx].login_ms = millis();
  _room_sync[idx].last_rx_ms = millis();  // require quiet after login too
  _room_sync[idx].active = true;
  termLog(C_TERM_SYS, "room sync started (backlog) - wait before posting");
  toast("Syncing room backlog...", C_CYAN);
  _dirty = true;
}

void UITask::noteRoomSyncRx(const uint8_t* prefix6) {
  int idx = roomSyncIndex(prefix6);
  if (idx < 0) return;  // not in a sync window for this room
  _room_sync[idx].last_rx_ms = millis();
  _dirty = true;
}

void UITask::endRoomSync(const uint8_t* prefix6, const char* why) {
  int idx = roomSyncIndex(prefix6);
  if (idx < 0) return;
  _room_sync[idx].active = false;
  termLog(C_TERM_SYS, "room sync done%s%s",
          why ? ": " : "", why ? why : "");
  toast("Room ready - you can post", C_GREEN);
  _dirty = true;
}

uint32_t UITask::roomSyncRemainingMs(const uint8_t* prefix6) const {
  int idx = roomSyncIndex(prefix6);
  if (idx < 0) return 0;
  const RoomSync& s = _room_sync[idx];
  if (!s.active) return 0;
  uint32_t now = millis();
  uint32_t since_login = now - s.login_ms;
  uint32_t since_rx    = now - s.last_rx_ms;

  // Hard cap always wins
  if (since_login >= ROOM_SYNC_MAX_MS) return 0;

  uint32_t need = 0;
  if (since_login < ROOM_SYNC_MIN_MS)
    need = ROOM_SYNC_MIN_MS - since_login;
  if (since_rx < ROOM_SYNC_QUIET_MS) {
    uint32_t q = ROOM_SYNC_QUIET_MS - since_rx;
    if (q > need) need = q;
  }
  // Don't exceed max
  if (since_login + need > ROOM_SYNC_MAX_MS)
    need = ROOM_SYNC_MAX_MS - since_login;
  return need;
}

bool UITask::isRoomSyncing(const uint8_t* prefix6) const {
  return roomSyncRemainingMs(prefix6) > 0;
}

bool UITask::allowSendToContact(const ContactInfo& c, bool toast_if_blocked) {
  // Only gate room servers (backlog push is room-specific)
  if (c.type != ADV_TYPE_ROOM) return true;
  uint32_t rem = roomSyncRemainingMs(c.id.pub_key);
  if (rem == 0) return true;
  if (toast_if_blocked) {
    char msg[48];
    snprintf(msg, sizeof(msg), "Syncing room... %us",
             (unsigned)((rem + 999) / 1000));
    toast(msg, C_YELLOW);
  }
  return false;
}

bool UITask::resyncRoom(const ContactInfo& c, bool full_history) {
  if (!mesh) return false;
  ContactInfo* live = mesh->lookupContactByPubKey(c.id.pub_key, 6);
  if (!live) {
    toast("Room not in contacts", C_RED);
    return false;
  }
  if (live->type != ADV_TYPE_ROOM) {
    toast("Not a room server", C_YELLOW);
    return false;
  }

  if (full_history) {
    mesh->resetRoomSyncSince(*live);
    termLog(C_TERM_SYS, "resync %s: full backlog requested", live->name);
  } else {
    termLog(C_TERM_SYS, "resync %s: re-login (keep sync_since)", live->name);
  }

  // Clear session flags so UI doesn't think we're done
  int idx = roomCredIndex(live->id.pub_key);
  if (idx >= 0) {
    _room_session_ok[idx] = 0;
    // Give resync its own auto-try budget
    _room_auto_tries[idx] = 0;
  }
  // Drop any in-progress sync window; fresh one starts on login OK
  int si = roomSyncIndex(live->id.pub_key);
  if (si >= 0) _room_sync[si].active = false;

  clearLoginPending("resync");

  const RoomCred* e = findRoomCred(live->id.pub_key);
  const char* pwd = e ? e->password : "";
  bool auto_on = e ? (e->auto_login != 0) : true;

  if (!beginRoomLogin(*live, pwd, auto_on, true /* force */)) {
    toast("Resync login failed", C_RED);
    return false;
  }
  toast(full_history ? "Resyncing full backlog..." : "Reconnecting to room...",
        C_CYAN);
  return true;
}

void UITask::saveRoomCreds() {
  File f = SPIFFS.open(ROOM_CRED_FILE, "w");
  if (!f) return;
  uint32_t magic = ROOM_CRED_MAGIC;
  f.write((uint8_t*)&magic, 4);
  f.write((uint8_t*)&_room_cred_n, 4);
  for (int i = 0; i < _room_cred_n; i++)
    f.write((uint8_t*)&_room_creds[i], sizeof(RoomCred));
  f.close();
}

const UITask::RoomCred* UITask::findRoomCred(const uint8_t* prefix6) const {
  if (!prefix6) return nullptr;
  for (int i = 0; i < _room_cred_n; i++)
    if (memcmp(_room_creds[i].pub_prefix, prefix6, 6) == 0)
      return &_room_creds[i];
  return nullptr;
}

UITask::RoomCred* UITask::findRoomCredMut(const uint8_t* prefix6) {
  return const_cast<RoomCred*>(findRoomCred(prefix6));
}

void UITask::saveRoomCred(const ContactInfo& c, const char* password, bool auto_login) {
  if (!password) return;
  int idx = roomCredIndex(c.id.pub_key);
  RoomCred* e = nullptr;
  if (idx < 0) {
    if (_room_cred_n >= ROOM_CRED_MAX) {
      memmove(&_room_creds[0], &_room_creds[1],
              sizeof(RoomCred) * (ROOM_CRED_MAX - 1));
      memmove(&_room_session_ok[0], &_room_session_ok[1],
              sizeof(_room_session_ok) - 1);
      memmove(&_room_auto_tries[0], &_room_auto_tries[1],
              sizeof(_room_auto_tries) - 1);
      _room_cred_n = ROOM_CRED_MAX - 1;
    }
    idx = _room_cred_n++;
    e = &_room_creds[idx];
    memset(e, 0, sizeof(*e));
    memcpy(e->pub_prefix, c.id.pub_key, 6);
    _room_session_ok[idx] = 0;
    _room_auto_tries[idx] = 0;
  } else {
    e = &_room_creds[idx];
  }
  StrHelper::strncpy(e->password, password, sizeof(e->password));
  e->type = c.type;
  // Auto-login only applies to room servers (not repeaters)
  e->auto_login = (c.type == ADV_TYPE_ROOM && auto_login) ? 1 : 0;
  StrHelper::strncpy(e->name, c.name, sizeof(e->name));
  saveRoomCreds();
  termLog(C_TERM_SYS, "saved login for %s (auto=%d type=%u)",
          e->name, e->auto_login ? 1 : 0, (unsigned)e->type);
}

void UITask::forgetRoomCred(const uint8_t* prefix6) {
  for (int i = 0; i < _room_cred_n; i++) {
    if (memcmp(_room_creds[i].pub_prefix, prefix6, 6) == 0) {
      memmove(&_room_creds[i], &_room_creds[i + 1],
              sizeof(RoomCred) * (_room_cred_n - i - 1));
      memmove(&_room_session_ok[i], &_room_session_ok[i + 1],
              (size_t)(_room_cred_n - i - 1));
      memmove(&_room_auto_tries[i], &_room_auto_tries[i + 1],
              (size_t)(_room_cred_n - i - 1));
      _room_cred_n--;
      saveRoomCreds();
      return;
    }
  }
}

bool UITask::setRoomAutoLogin(const uint8_t* prefix6, bool on) {
  RoomCred* e = findRoomCredMut(prefix6);
  if (!e) return false;
  // Repeaters can save a password for one-tap, but never boot auto-login
  if (e->type != ADV_TYPE_ROOM) {
    if (e->auto_login) {
      e->auto_login = 0;
      saveRoomCreds();
    }
    return false;
  }
  e->auto_login = on ? 1 : 0;
  saveRoomCreds();
  return true;
}

bool UITask::beginRoomLogin(const ContactInfo& c, const char* password,
                            bool auto_login_if_ok, bool force, bool from_auto) {
  if (!mesh || !password) return false;

  // Already keep-alive connected - treat as success so UI leaves password screen
  // (unless force=true for resync)
  if (!force && mesh->isLoggedInto(c.id.pub_key)) {
    markRoomSessionOk(c.id.pub_key);
    termLog(C_TERM_SYS, "login skip %s (already connected)", c.name);
    toast("Already logged in", C_GREEN);
    return true;
  }
  if (force && mesh->isLoggedInto(c.id.pub_key)) {
    mesh->endServerSession(c.id.pub_key);
  }

  // Expire stuck "in flight" state (no RESPONSE / never matched) so retries work
  if (_login_pending_valid && _login_pending_ms &&
      (int32_t)(millis() - _login_pending_ms) > (int32_t)LOGIN_PENDING_TIMEOUT_MS) {
    clearLoginPending("timeout");
    mesh->clearPendingLogin();
  }

  if (_login_pending_valid) {
    // Same peer: allow re-send (previous attempt may have been lost on air)
    if (memcmp(_login_pending_prefix, c.id.pub_key, 6) == 0) {
      clearLoginPending("retry same peer");
      mesh->clearPendingLogin();
    } else if (from_auto) {
      // Auto never steals the slot from another peer (esp. not from manual)
      termLog(C_TERM_SYS, "auto-login skip %s (login in flight for other peer)",
              c.name);
      return false;
    } else {
      // Manual login wins: drop the other in-flight attempt (usually auto-login)
      termLog(C_TERM_SYS,
              "manual login to %s preempts pending login (was auto=%d)",
              c.name, _login_pending_from_auto ? 1 : 0);
      clearLoginPending("preempted by manual");
      mesh->clearPendingLogin();
      // Pause auto-login so it doesn't immediately re-grab the slot
      _auto_login_at = 0;
    }
  } else if (mesh->hasPendingLogin()) {
    // UI cleared but mesh still waiting - same rules
    if (from_auto) {
      termLog(C_TERM_SYS, "auto-login skip %s (mesh pending_login set)", c.name);
      return false;
    }
    mesh->clearPendingLogin();
  }

  // Stale session_ok without mesh connection: allow re-login (force clear flag)
  {
    int idx = roomCredIndex(c.id.pub_key);
    if (idx >= 0) _room_session_ok[idx] = 0;
  }

  memcpy(_login_pending_prefix, c.id.pub_key, 6);
  StrHelper::strncpy(_login_pending_pwd, password, sizeof(_login_pending_pwd));
  _login_pending_auto = auto_login_if_ok;
  _login_pending_from_auto = from_auto;
  _login_pending_valid = true;
  _login_pending_ms = millis();
  uint32_t est = 0;
  int res = mesh->loginWithPassword(c, password, est);
  if (res == MSG_SEND_FAILED) {
    clearLoginPending("send failed");
    toast("Login send failed", C_RED);
    return false;
  }
  char msg[48];
  snprintf(msg, sizeof(msg), "Logging in to %s...", c.name);
  toast(msg, C_CYAN);
  // Passwords are per-node (keyed by pub prefix) - log which target + length only
  termLog(C_TERM_TX, "[login->%s] type=%u pwd_len=%u auto_try=%d",
          c.name, (unsigned)c.type, (unsigned)strlen(password), from_auto ? 1 : 0);
  // Only appear on this peer's open console (not another room/repeater console)
  if (!from_auto) repLogFrom(c, "login sent...");
  return true;
}

void UITask::tryAutoLoginRooms() {
  if (!mesh || _room_cred_n == 0) return;

  // Don't block forever if a previous attempt never completed
  // (try already counted when the TX was started)
  if (_login_pending_valid && _login_pending_ms &&
      (int32_t)(millis() - _login_pending_ms) > (int32_t)LOGIN_PENDING_TIMEOUT_MS) {
    clearLoginPending("auto-login timeout");
    mesh->clearPendingLogin();
  }
  if (_login_pending_valid) return;  // wait for current attempt

  // One room at a time (MeshCore has a single pending_login)
  bool waiting_for_contact = false;
  for (int i = 0; i < _room_cred_n; i++) {
    if (!roomNeedsAutoLogin(i)) continue;
    ContactInfo* live = mesh->lookupContactByPubKey(_room_creds[i].pub_prefix, 6);
    if (!live) {
      waiting_for_contact = true;
      continue;
    }
    const uint8_t max_tries = autoLoginMaxTries();
    // Count this TX attempt before send
    if (_room_auto_tries[i] >= max_tries) continue;
    _room_auto_tries[i]++;
    // Use this room's own saved password only (creds keyed by 6-byte pub prefix)
    termLog(C_TERM_TX, "auto-login try %u/%u -> %s pwd_len=%u",
            (unsigned)_room_auto_tries[i], (unsigned)max_tries,
            _room_creds[i].name[0] ? _room_creds[i].name : live->name,
            (unsigned)strlen(_room_creds[i].password));
    if (beginRoomLogin(*live, _room_creds[i].password, true,
                       false /* force */, true /* from_auto */)) {
      // If already connected, beginRoomLogin returns true without pending -
      // don't leave a dead retry schedule for this room
      if (mesh->isLoggedInto(live->id.pub_key)) {
        _room_session_ok[i] = 1;
      }
    } else {
      // Send failed / busy - leave try counted; schedule another room later
      _auto_login_at = millis() + 2500;
    }
    return;
  }
  // Contact not in book yet: retry a few times then stop (not forever)
  if (waiting_for_contact) {
    const uint8_t max_tries = autoLoginMaxTries();
    if (_auto_login_wait_rounds < max_tries) {
      _auto_login_wait_rounds++;
      termLog(C_TERM_SYS, "auto-login: waiting for room contact (%u/%u)",
              (unsigned)_auto_login_wait_rounds, (unsigned)max_tries);
      _auto_login_at = millis() + 5000;
    } else {
      termLog(C_TERM_SYS, "auto-login: gave up waiting for room contacts");
      _auto_login_at = 0;
    }
    return;
  }
  _auto_login_at = 0;
}

void UITask::onLoginResult(const ContactInfo& from, bool ok) {
  termLog(ok ? C_TERM_RX : C_TERM_ERR, "[%s] login %s", from.name, ok ? "OK" : "FAIL");
  // Clear "waiting for reply..." with a definitive console line
  repLogFrom(from, ok ? "LOGIN OK - session active" : "LOGIN FAILED");

  bool match = _login_pending_valid &&
               memcmp(_login_pending_prefix, from.id.pub_key, 6) == 0;
  // Also accept 4-byte prefix match (mesh pending_login is only 4 bytes)
  if (!match && _login_pending_valid &&
      memcmp(_login_pending_prefix, from.id.pub_key, 4) == 0)
    match = true;

  // Capture before clearLoginPending wipes flags
  const bool was_auto = _login_pending_from_auto;

  if (ok) {
    // Always persist credentials on successful pending login (blank pwd OK).
    // saveRoomCred keys by this contact's pub prefix - never overwrites another node.
    if (match) {
      saveRoomCred(from, _login_pending_pwd, _login_pending_auto);
    }
    markRoomSessionOk(from.id.pub_key);
    // If no cred slot yet (history path without pending), still try mark
    if (!findRoomCred(from.id.pub_key) && match) {
      saveRoomCred(from, _login_pending_pwd, _login_pending_auto);
      markRoomSessionOk(from.id.pub_key);
    }
    char msg[48];
    snprintf(msg, sizeof(msg), "Logged in: %s", from.name);
    toast(msg, C_GREEN);
    // Room servers push backlog stop-and-wait - block TX until quiet
    if (from.type == ADV_TYPE_ROOM)
      beginRoomSync(from.id.pub_key);
  } else {
    toast("Login failed", C_RED);
  }

  // Always release UI pending on match so password screen can retry
  if (match) clearLoginPending(ok ? "ok" : "fail");

  // Notify repeaters console if open
  {
    RepeatersScreen* rs = (RepeatersScreen*)_screens[SCR_REPEATERS];
    if (rs) rs->onLoginFinished(from.name, ok);
  }

  // Schedule next auto-login only if some room still has tries left.
  // After a manual login, wait longer so auto doesn't immediately re-block.
  bool more = false;
  for (int i = 0; i < _room_cred_n; i++) {
    if (roomNeedsAutoLogin(i)) { more = true; break; }
  }
  if (more) {
    _auto_login_at = millis() + (was_auto ? 2500 : 15000);
  } else {
    _auto_login_at = 0;
    // Log if any room exhausted tries without session
    const uint8_t max_tries = autoLoginMaxTries();
    for (int i = 0; i < _room_cred_n; i++) {
      if (_room_creds[i].auto_login && !_room_session_ok[i] &&
          _room_auto_tries[i] >= max_tries) {
        termLog(C_TERM_SYS, "auto-login stopped for %s after %u tries",
                _room_creds[i].name[0] ? _room_creds[i].name : "?",
                (unsigned)max_tries);
      }
    }
  }
  _dirty = true;
}

// ---------------------------------------------------------------- Quick panel + Bluetooth (#19)

void UITask::toggleQuickPanel() {
  if (_cur == SCR_QUICK) back();
  else go(SCR_QUICK);
}

// /bluetooth.cfg holds "ble=0" or "ble=1"; no file = on (the default)
#define BLUETOOTH_FILE "/bluetooth.cfg"

bool UITask::loadBluetoothOn() {
  File f = SPIFFS.open(BLUETOOTH_FILE, "r");
  if (!f) return true;
  String s = f.readStringUntil('\n');
  f.close();
  s.trim();
  return s != "ble=0";
}

bool UITask::bluetoothOn() const { return _serial && _serial->isEnabled(); }
bool UITask::bluetoothLinked() const { return _serial && _serial->isEnabled() && _serial->isConnected(); }

void UITask::setBluetooth(bool on) {
  if (!_serial || on == bluetoothOn()) return;
  bool was_linked = bluetoothLinked();
  if (on) _serial->enable(); else _serial->disable();
  File f = SPIFFS.open(BLUETOOTH_FILE, "w");
  if (f) { f.print(on ? "ble=1\n" : "ble=0\n"); f.close(); }
  termLog(C_TERM_SYS, "bluetooth: %s", on ? "on" : "off");
  if (on) toast("Bluetooth on - phone app can connect", C_GREEN);
  else toast(was_linked ? "Bluetooth off - phone app disconnected" : "Bluetooth off", C_YELLOW);
}

// ---------------------------------------------------------------- WiFi

// DM retries (Settings): own small file, so DeckSettings stays unchanged
#define DM_RETRY_FILE "/dmretry.cfg"

void UITask::loadDmRetries() {
  File f = SPIFFS.open(DM_RETRY_FILE, "r");
  if (!f) return;                          // no file: off
  int v = f.readStringUntil('\n').toInt();
  f.close();
  _dm_retries = (uint8_t)(v < 0 ? 0 : v > DM_RETRIES_MAX ? DM_RETRIES_MAX : v);
}

void UITask::setDmRetries(uint8_t n) {
  if (n > DM_RETRIES_MAX) n = DM_RETRIES_MAX;
  if (n == _dm_retries) return;
  _dm_retries = n;
  File f = SPIFFS.open(DM_RETRY_FILE, "w");
  if (!f) return;
  f.printf("%u\n", (unsigned)n);
  f.close();
}

void UITask::loadWifi() {
  File f = SPIFFS.open("/wifi.cfg", "r");
  if (!f) return;
  String s = f.readStringUntil('\n'); s.trim();
  String p = f.readStringUntil('\n'); p.trim();
  String w = f.readStringUntil('\n');
  String r = f.readStringUntil('\n');
  StrHelper::strncpy(_wifi_ssid, s.c_str(), sizeof(_wifi_ssid));
  StrHelper::strncpy(_wifi_pass, p.c_str(), sizeof(_wifi_pass));
  _wifi_want = w.toInt() != 0;
  _remote_want = r.toInt() != 0;
  f.close();
}

void UITask::saveWifi() {
  File f = SPIFFS.open("/wifi.cfg", "w");
  if (!f) return;
  f.printf("%s\n%s\n%d\n%d\n", _wifi_ssid, _wifi_pass, _wifi_want ? 1 : 0, _remote_want ? 1 : 0);
  f.close();
}

// Join the strongest access point with this SSID. The Arduino default
// (WIFI_FAST_SCAN) joins the first one the scan finds, and the ESP32 never
// roams, so on a mesh or multi-AP network the T-Deck could sit on a far AP
// until the next restart: pings looked fine, but bigger transfers (the
// Remote screen) lost packets and stalled for seconds. Scanning every
// channel adds about a second to connecting. The setting goes into the
// station config, so automatic reconnects after a drop use it too.
static void wifiBegin(const char* ssid, const char* pass) {
  WiFi.mode(WIFI_STA);
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  WiFi.begin(ssid, pass);
}

void UITask::wifiConnect() {
  if (_wifi_ssid[0] == 0) { toast("Set a WiFi SSID first", C_YELLOW); return; }
  _wifi_want = true;
  saveWifi();
  wifiBegin(_wifi_ssid, _wifi_pass);
  toast("WiFi: connecting...", C_CYAN);
  termLog(C_TERM_SYS, "WiFi connecting to %s", _wifi_ssid);
}

void UITask::setRemoteScreenKept(bool on) {
  if (on) startRemoteScreen(); else stopRemoteScreen();
  _remote_want = _remote_on;             // only kept if it really started
  saveWifi();
}

void UITask::wifiOff() {
  _wifi_want = false;
  saveWifi();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  toast("WiFi off", C_YELLOW);
}

int UITask::wifiState() const {
  if (!_wifi_want) return 0;
  return WiFi.status() == WL_CONNECTED ? 2 : 1;
}

// TLS needs roughly 40 KB for its buffers and handshake. The prebuilt mbedTLS
// takes all of it from internal RAM (CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC), which
// BLE + WiFi leave short: a T-Deck with the remote screen on had 44 KB of
// internal heap free in total, and map downloads failed with "SSL - Memory
// allocation failed" (shown before as "HTTP error"), while 8 MB of PSRAM sat
// unused. While a map request runs, point mbedTLS at PSRAM (internal RAM as a
// fallback), the same as ESP-IDF's CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC, then put
// the default back. Declare it before the WiFiClientSecure so it outlives it.
// heap_caps_free() frees from either heap, so blocks allocated on one side of
// the switch can be freed on the other.
static void* tlsCallocPsram(size_t n, size_t size) {
  void* p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}
static void* tlsCallocInternal(size_t n, size_t size) {   // = the prebuilt default
  return heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}
static void tlsFree(void* p) { heap_caps_free(p); }
struct TlsInPsram {
  TlsInPsram()  { mbedtls_platform_set_calloc_free(tlsCallocPsram, tlsFree); }
  ~TlsInPsram() { mbedtls_platform_set_calloc_free(tlsCallocInternal, tlsFree); }
};

// Can the map server's name be looked up? A failed lookup also shows up as
// "can't connect" (-1), so check it first and say so.
const char* UITask::mapHostCheck(const char* what) {
  IPAddress ip;
  if (WiFi.hostByName("meshdeck-os.github.io", ip) == 1) return nullptr;
  termLog(C_TERM_ERR, "%s: DNS lookup of meshdeck-os.github.io failed (DNS %s)", what,
          WiFi.dnsIP().toString().c_str());
  return "Can't look up the map server (DNS)";
}

// Say why a map request failed instead of a bare "HTTP error": the server's
// HTTP status, the TLS error, or HTTPClient's own error, with details (WiFi
// signal, free memory) in the Terminal.
// GET with a 15 s connect timeout (HTTPClient's default is 5 s, which the
// T-Deck can miss: its WiFi shares the radio with Bluetooth) and one retry
// if the connection itself failed. ms = how long the last attempt took.
int UITask::mapGet(HTTPClient& http, WiFiClientSecure& client, const char* url, uint32_t& ms) {
  int code = -1;
  for (int attempt = 0; attempt < 2; attempt++) {
    if (attempt) { http.end(); termLog(C_TERM_SYS, "map: connection failed, trying again"); delay(500); }
    if (!http.begin(client, url)) return HTTPC_ERROR_CONNECTION_REFUSED;
    http.setConnectTimeout(15000);
    http.setTimeout(15000);
    uint32_t t0 = millis();
    code = http.GET();
    ms = millis() - t0;
    if (code > 0) break;                       // got an answer (even an HTTP error): don't retry
  }
  return code;
}

// Say why a map request failed instead of a bare "HTTP error": the server's
// HTTP status, the TLS error, or HTTPClient's own error, with details (WiFi
// signal, free memory) in the Terminal.
const char* UITask::mapHttpFail(const char* what, int code, WiFiClientSecure* tls, uint32_t ms) {
  static char msg[48];
  const char* why;
  // mbedTLS "generic error" (-1) means the TCP connection to the server never
  // opened, before any TLS: say whether it timed out or was refused, with the
  // WiFi signal, which is what to check next.
  if (tls && code < 0) {
    char g[64] = "";
    int e = tls->lastError(g, sizeof(g));
    if (e == -1) {
      int rssi = WiFi.RSSI();
      if (ms >= 14000) snprintf(msg, sizeof(msg), "No answer from server (WiFi %d dBm)", rssi);
      else snprintf(msg, sizeof(msg), "Server connection failed (WiFi %d dBm)", rssi);
      termLog(C_TERM_ERR, "%s: TCP connect failed after %lu ms, errno %d, WiFi %d dBm, heap %u, largest %u",
              what, (unsigned long)ms, errno, rssi,
              (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
              (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
      return msg;
    }
  }
  // A failed connect (-1) is usually the TLS handshake; mbedTLS says why
  // (e.g. "SSL - Memory allocation failed"). Show that instead of a guess.
  char terr[96] = "";
  if (tls && code < 0 && tls->lastError(terr, sizeof(terr)) != 0 && terr[0]) {
    const char* t = strncmp(terr, "SSL - ", 6) == 0 ? terr + 6 : terr;
    snprintf(msg, sizeof(msg), "TLS: %s", t);
    termLog(C_TERM_ERR, "%s: TLS error (%d): %s, heap %u, largest %u", what, code, terr,
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return msg;
  }
  switch (code) {
    case HTTPC_ERROR_CONNECTION_REFUSED:  why = "Can't connect to server"; break;
    case HTTPC_ERROR_SEND_HEADER_FAILED:
    case HTTPC_ERROR_SEND_PAYLOAD_FAILED: why = "Connection dropped"; break;
    case HTTPC_ERROR_NOT_CONNECTED:
    case HTTPC_ERROR_CONNECTION_LOST:     why = "Connection lost"; break;
    case HTTPC_ERROR_NO_STREAM:
    case HTTPC_ERROR_NO_HTTP_SERVER:      why = "No reply from server"; break;
    case HTTPC_ERROR_TOO_LESS_RAM:        why = "Not enough memory"; break;
    case HTTPC_ERROR_READ_TIMEOUT:        why = "Server timed out"; break;
    case 404:                             why = "Not found on server"; break;
    default:                              why = code > 0 ? "Server error" : "Network error"; break;
  }
  if (code > 0) snprintf(msg, sizeof(msg), "%s (HTTP %d)", why, code);
  else snprintf(msg, sizeof(msg), "%s (%d)", why, code);
  termLog(C_TERM_ERR, "%s: %s, heap %u, largest %u", what, msg,
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  return msg;
}

// Fetch a .mdm map pack over WiFi (from the flasher site) onto the SD card.
const char* UITask::downloadMapPack(const char* name) {
  if (wifiState() != 2) return "Connect WiFi first";
  char url[128];
  snprintf(url, sizeof(url), "https://meshdeck-os.github.io/meshdeck/maps/%s.mdm", name);
  if (const char* e = mapHostCheck("map download")) return e;
  TlsInPsram tls_mem;
  WiFiClientSecure client; client.setInsecure();
  HTTPClient http;
  uint32_t ms = 0;
  int code = mapGet(http, client, url, ms);
  if (code != 200) { http.end(); return mapHttpFail("map download", code, &client, ms); }
  if (!hw.sdBegin()) { http.end(); return "No SD card"; }
  SD.mkdir("/meshdeck-maps");
  char path[48]; snprintf(path, sizeof(path), "/meshdeck-maps/%s.mdm", name);
  if (SD.exists(path)) SD.remove(path);   // avoid stale trailing bytes on re-download
  File f = SD.open(path, FILE_WRITE);
  if (!f) { http.end(); hw.sdEnd(); return "SD write failed"; }
  WiFiClient* stream = http.getStreamPtr();
  uint8_t buf[512];
  int total = 0, size = http.getSize(), len = size;
  bool wfail = false;
  uint32_t last_rx = millis();
  // stop if no data arrives for 15 s (not after a fixed total time, which
  // would cut a big map short on a slow link)
  while (http.connected() && (len > 0 || len == -1) && millis() - last_rx < 15000) {
    size_t avail = stream->available();
    if (avail) {
      int r = stream->readBytes(buf, avail > sizeof(buf) ? sizeof(buf) : avail);
      if (r > 0 && f.write(buf, r) != (size_t)r) { wfail = true; break; }
      total += r; last_rx = millis();
      if (len > 0) { len -= r; if (len == 0) break; }
    } else delay(2);
  }
  f.close(); http.end();
  // never leave a cut-off map on the card: it would load as a broken map
  if (wfail || len > 0 || total <= 0) SD.remove(path);
  hw.sdEnd();
  if (wfail) return "SD card full or write failed";
  if (len > 0) {
    static char msg[48];
    snprintf(msg, sizeof(msg), "Download cut off (%d of %d KB)", total / 1024, size / 1024);
    termLog(C_TERM_ERR, "map download: %s", msg);
    return msg;
  }
  if (total <= 0) return "Empty download";
  reloadSDMaps();
  return nullptr;
}

// Fetch the list of available map packs (maps/index.txt) over WiFi.
const char* UITask::downloadMapIndex(char* buf, size_t sz, int& outlen) {
  outlen = 0;
  if (wifiState() != 2) return "Connect WiFi first";
  if (const char* e = mapHostCheck("map list")) return e;
  TlsInPsram tls_mem;
  WiFiClientSecure client; client.setInsecure();
  HTTPClient http;
  const char* url = "https://meshdeck-os.github.io/meshdeck/maps/index.txt";
  uint32_t ms = 0;
  int code = mapGet(http, client, url, ms);
  if (code != 200) { http.end(); return mapHttpFail("map list", code, &client, ms); }
  String body = http.getString();
  http.end();
  int n = body.length();
  if (n <= 0) return "Empty index";
  if (n > (int)sz - 1) n = sz - 1;
  memcpy(buf, body.c_str(), n);
  buf[n] = 0;
  outlen = n;
  return nullptr;
}

const char* UITask::prepareSD() {
  if (!hw.sdBegin()) return "No SD card";
  bool ok = SD.exists("/meshdeck-maps") || SD.mkdir("/meshdeck-maps");
  hw.sdEnd();
  return ok ? nullptr : "SD error";
}

// ---------------------------------------------------------------- Onboarding screen

struct RadioPreset { const char* name; float freq; float bw; uint8_t sf; uint8_t cr; };
static const RadioPreset PRESETS[] = {
  { "EU/UK (Narrow)",      869.618f, 62.5f,   8, 8 },
  { "EU/UK (Deprecated)",  869.525f, 250.0f, 11, 5 },
  { "Netherlands",         869.618f, 62.5f,   7, 5 },
  { "Czech (Narrow)",      869.432f, 62.5f,   7, 5 },
  { "Switzerland",         869.618f, 62.5f,   8, 8 },
  { "Portugal 868",        869.618f, 62.5f,   7, 6 },
  { "EU 433 (Narrow)",     433.650f, 62.5f,   8, 8 },
  { "EU 433 (LongRange)",  433.650f, 250.0f, 11, 5 },
  { "USA / Canada",        910.525f, 62.5f,   7, 5 },
  { "Australia",           915.800f, 250.0f, 10, 5 },
  { "Australia (Narrow)",  916.575f, 62.5f,   7, 8 },
  { "New Zealand",         917.375f, 250.0f, 11, 5 },
  { "New Zealand (Narrow)",917.375f, 62.5f,   7, 5 },
  { "Vietnam (Narrow)",    920.250f, 62.5f,   8, 5 },
};
#define N_PRESETS ((int)(sizeof(PRESETS)/sizeof(PRESETS[0])))
#define ONB_TOTAL (N_PRESETS + 1)          // + "Keep current"
#define ONB_ROW_H 26
#define ONB_TOP   (STATUS_H + 6)
#define ONB_HINT_H 16                      // bottom hint line
#define ONB_VIS   ((SCREEN_H - ONB_TOP - ONB_HINT_H) / ONB_ROW_H)
#define ONB_LIST_H (ONB_VIS * ONB_ROW_H)

void OnboardScreen::enter() {
  _phase = 0;
  StrHelper::strncpy(_name, ui.prefs ? ui.prefs->node_name : "", sizeof(_name));
  _nlen = strlen(_name);
  _sel = 0; _top = 0;
  _drag_acc = 0; _dragged = false;
}
void OnboardScreen::draw() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  c.setTextSize(1);

  // ---- phase 0: enter node name ----
  if (_phase == 0) {
    ui.drawStatusBar("Welcome - set your name");
    c.setTextColor(C_FG_DIM);
    c.setCursor(20, 56);
    c.print("This is how other nodes see you.");

    int bx = 20, by = 86, boxw = SCREEN_W - 40, bh = 26;
    c.fillRoundRect(bx, by, boxw, bh, 5, C_BG_RAISED);
    c.drawRoundRect(bx, by, boxw, bh, 5, C_ACCENT);
    _name[_nlen] = 0;
    c.setTextColor(C_FG);
    c.setCursor(bx + 8, by + 9);
    c.print(_name);
    c.fillRect(bx + 8 + _nlen * 6 + 1, by + 7, 2, 12, C_ACCENT);   // cursor

    c.setTextColor(C_FG_FAINT);
    c.setCursor(20, SCREEN_H - 20);
    c.print("type a name, then enter or tap = next");
    return;
  }

  // ---- phase 1: radio preset list ----
  ui.drawStatusBar("Select Radio Preset");

  if (_sel < _top) _top = _sel;
  if (_sel >= _top + ONB_VIS) _top = _sel - ONB_VIS + 1;

  for (int i = _top; i < ONB_TOTAL && i < _top + ONB_VIS; i++) {
    int y = ONB_TOP + (i - _top) * ONB_ROW_H;
    bool sel = i == _sel;
    if (sel) c.fillRoundRect(2, y - 1, SCREEN_W - 4, ONB_ROW_H - 2, 5, C_BG_RAISED);
    if (i < N_PRESETS) {
      const RadioPreset& p = PRESETS[i];
      c.setTextColor(sel ? C_FG : C_FG_DIM);
      c.setCursor(10, y + 2);
      c.print(p.name);
      char params[48];
      char fq[16];
      snprintf(fq, sizeof(fq), "%.3f", p.freq);
      snprintf(params, sizeof(params), "%s MHz  SF%d  BW%.1f  CR%d", fq, (int)p.sf, p.bw, (int)p.cr);
      c.setTextColor(C_FG_FAINT);
      c.setCursor(10, y + 13);
      c.print(params);
    } else {
      c.setTextColor(sel ? C_ACCENT : C_FG_DIM);
      c.setCursor(10, y + 6);
      c.print("Keep current settings");
    }
  }

  // scrollbar
  if (ONB_TOTAL > ONB_VIS) {
    int bar_h = ONB_LIST_H * ONB_VIS / ONB_TOTAL;
    int bar_y = ONB_TOP + (ONB_LIST_H - bar_h) * _top / (ONB_TOTAL - ONB_VIS);
    c.fillRect(SCREEN_W - 3, bar_y, 2, bar_h, C_FG_FAINT);
  }

  c.setTextColor(C_FG_FAINT);
  c.setCursor(10, SCREEN_H - 12);
  c.print(ONB_TOTAL > ONB_VIS ? "tap a preset to choose it, drag to scroll"
                              : "tap a preset to choose it");
}

void OnboardScreen::choose(int i) {
  // save the node name entered in phase 0
  if (_nlen > 0 && ui.prefs && ui.mesh) {
    _name[_nlen] = 0;
    StrHelper::strncpy(ui.prefs->node_name, _name, sizeof(ui.prefs->node_name));
    ui.mesh->savePrefs();
  }
  if (i >= 0 && i < N_PRESETS) {
    const RadioPreset& p = PRESETS[i];
    ui.applyPreset(p.freq, p.bw, p.sf, p.cr);
    char buf[44];
    snprintf(buf, sizeof(buf), "%s selected", p.name);
    ui.toast(buf, C_GREEN);
  } else {
    ui.toast("Keeping current radio settings", C_YELLOW);
  }
  ui.finishOnboarding();
}


bool OnboardScreen::key(uint8_t k) {
  if (_phase == 0) {
    if (k == 0x0D) { if (_nlen > 0) { _phase = 1; _sel = 0; _top = 0; } return true; }
    if (k == 0x08 || k == 0x7F) { if (_nlen > 0) _nlen--; return true; }
    if (k >= 32 && k < 127 && _nlen < (int)sizeof(_name) - 2) { _name[_nlen++] = k; return true; }
    return true;
  }
  if (k == 0x0D) { choose(_sel); return true; }
  return false;
}

bool OnboardScreen::nav(NavEvent e) {
  if (_phase == 0) {
    if (e == NAV_SELECT && _nlen > 0) { _phase = 1; _sel = 0; _top = 0; }
    return true;   // no list navigation during name entry
  }
  switch (e) {
    case NAV_UP:     if (_sel > 0) _sel--; return true;
    case NAV_DOWN:   if (_sel < ONB_TOTAL - 1) _sel++; return true;
    case NAV_SELECT: choose(_sel); return true;
    case NAV_BACK:   _phase = 0; return true;   // back to the name step
    default: return true;
  }
}

bool OnboardScreen::touch(const TouchEvent& e) {
  if (_phase == 0) {
    if (e.kind != TouchEvent::TAP) return false;
    if (_nlen > 0) { _phase = 1; _sel = 0; _top = 0; _drag_acc = 0; _dragged = false; }
    return true;
  }

  // phase 1: drag scrolls the list, one tap on a row chooses it
  if (e.kind == TouchEvent::DRAG) {
    _dragged = true;
    _drag_acc += e.dy;
    while (_drag_acc <= -ONB_ROW_H && _top < ONB_TOTAL - ONB_VIS) { _top++; _drag_acc += ONB_ROW_H; }
    while (_drag_acc >= ONB_ROW_H && _top > 0) { _top--; _drag_acc -= ONB_ROW_H; }
    if (_top == 0 && _drag_acc > 0) _drag_acc = 0;                       // no overscroll build-up
    if (_top >= ONB_TOTAL - ONB_VIS && _drag_acc < 0) _drag_acc = 0;
    if (_sel < _top) _sel = _top;                                         // keep the highlight on screen,
    if (_sel >= _top + ONB_VIS) _sel = _top + ONB_VIS - 1;                // or draw() would scroll back
    return true;
  }
  if (e.kind == TouchEvent::RELEASE) {
    _drag_acc = 0; _dragged = false;
    if (e.dx > 90 && abs(e.dy) < 60) _phase = 0;    // swipe right = back to the name step
    return true;
  }
  if (e.kind != TouchEvent::TAP) return true;
  if (_dragged) { _dragged = false; _drag_acc = 0; return true; }   // finger moved: not a choice
  if (e.y < ONB_TOP || e.y >= ONB_TOP + ONB_LIST_H) return true;     // status bar / hint line
  int idx = _top + (e.y - ONB_TOP) / ONB_ROW_H;
  if (idx >= 0 && idx < ONB_TOTAL) {
    _sel = idx;
    choose(idx);
  }
  return true;
}

// ---------------------------------------------------------------- Radio diagnostics screen

void DiagScreen::enter() { _page = 0; }

void DiagScreen::refreshStorage() {
  _flash_tot_kb  = SPIFFS.totalBytes() / 1024;
  _flash_used_kb = SPIFFS.usedBytes()  / 1024;
  _sd_present = false;
  if (ui.hw.sdBegin()) {                       // grabs the shared SPI bus briefly
    uint64_t tot = SD.totalBytes(), used = SD.usedBytes();
    if (tot > 0) { _sd_present = true; _sd_tot_mb = tot / (1024*1024); _sd_free_mb = (tot - used) / (1024*1024); }
    ui.hw.sdEnd();
  }
}

void DiagScreen::draw() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  c.setTextSize(1);

  // rolling free-RAM history, sampled once per redraw (~1/s on this screen) (#3)
  static const int RAMN = 116;
  static uint16_t ramHist[RAMN];
  ramHist[_ram_head] = (uint16_t)(ESP.getFreeHeap() / 1024);
  _ram_head = (_ram_head + 1) % RAMN;

  if (_page == 1) {                              // ---- page 2: storage + graph (#3)
    ui.drawStatusBar("Storage & Performance");
    int y2 = STATUS_H + 10; char sv[48];
    c.setTextColor(C_ACCENT); c.setCursor(8, y2); c.print("Storage"); y2 += 15;

    c.setTextColor(C_FG_DIM); c.setCursor(12, y2); c.print("Flash (SPIFFS)");
    snprintf(sv, sizeof(sv), "%u / %u KB", (unsigned)_flash_used_kb, (unsigned)_flash_tot_kb);
    c.setTextColor(C_FG); c.setCursor(170, y2); c.print(sv); y2 += 14;

    c.setTextColor(C_FG_DIM); c.setCursor(12, y2); c.print("SD card");
    if (_sd_present) { snprintf(sv, sizeof(sv), "%u free / %u MB", (unsigned)_sd_free_mb, (unsigned)_sd_tot_mb); c.setTextColor(C_GREEN); }
    else             { snprintf(sv, sizeof(sv), "no card"); c.setTextColor(C_FG_FAINT); }
    c.setCursor(170, y2); c.print(sv); y2 += 14;

    c.setTextColor(C_FG_DIM); c.setCursor(12, y2); c.print("CPU clock");
    snprintf(sv, sizeof(sv), "%u MHz", (unsigned)getCpuFrequencyMhz());
    c.setTextColor(C_FG); c.setCursor(170, y2); c.print(sv); y2 += 14;

    // battery sense voltage (smoothed / instantaneous) so the calibration can be
    // checked against a multimeter on the cell
    c.setTextColor(C_FG_DIM); c.setCursor(12, y2); c.print("Battery");
    if (Battery::charging())
      snprintf(sv, sizeof(sv), "%u/%u mV  USB", (unsigned)Battery::milliVolts(), (unsigned)Battery::rawMilliVolts());
    else
      snprintf(sv, sizeof(sv), "%u/%u mV  %d%%", (unsigned)Battery::milliVolts(), (unsigned)Battery::rawMilliVolts(), Battery::percent());
    c.setTextColor(C_FG); c.setCursor(170, y2); c.print(sv); y2 += 18;

    c.setTextColor(C_ACCENT); c.setCursor(8, y2); c.print("Free RAM (KB)"); y2 += 14;
    const int GX = 34, GY = y2, GW = SCREEN_W - GX - 8, GH = SCREEN_H - GY - 22;
    c.drawRect(GX, GY, GW, GH, C_FG_FAINT);
    uint16_t mn = 0xFFFF, mx = 0;
    for (int i = 0; i < RAMN; i++) { uint16_t vv = ramHist[i]; if (!vv) continue; if (vv < mn) mn = vv; if (vv > mx) mx = vv; }
    if (!mx) { c.setTextColor(C_FG_FAINT); c.setCursor(GX + 6, GY + GH / 2); c.print("sampling..."); }
    else {
      if (mx == mn) mx = mn + 1;
      int px = -1, py = -1;
      for (int i = 0; i < RAMN; i++) {
        uint16_t val = ramHist[(_ram_head + i) % RAMN];
        if (!val) continue;
        int x = GX + i * GW / RAMN;
        int yy = GY + GH - (int)((long)(val - mn) * GH / (mx - mn));
        if (yy < GY) yy = GY; if (yy > GY + GH) yy = GY + GH;
        if (px >= 0) c.drawLine(px, py, x, yy, C_ACCENT);
        px = x; py = yy;
      }
      char lbl[8];
      c.setTextColor(C_FG_FAINT);
      snprintf(lbl, sizeof(lbl), "%u", (unsigned)mx); c.setCursor(4, GY - 3);        c.print(lbl);
      snprintf(lbl, sizeof(lbl), "%u", (unsigned)mn); c.setCursor(4, GY + GH - 6);    c.print(lbl);
    }
    c.setTextColor(C_FG_FAINT); c.setCursor(6, SCREEN_H - 10); c.print("roll left = back to radio");
    return;
  }

  ui.drawStatusBar("Radio Diagnostics");
  NodePrefs* p = ui.prefs;
  int y = STATUS_H + 10;
  char v[40];

  // radio profile
  c.setTextColor(C_ACCENT); c.setCursor(8, y); c.print("Radio profile"); y += 15;

  char fq[16]; snprintf(fq, sizeof(fq), "%.3f", p ? p->freq : 0);
  c.setTextColor(C_FG_DIM); c.setCursor(12, y); c.print("Frequency");
  snprintf(v, sizeof(v), "%s MHz", fq);
  c.setTextColor(C_FG); c.setCursor(150, y); c.print(v); y += 14;

  c.setTextColor(C_FG_DIM); c.setCursor(12, y); c.print("SF / BW / CR");
  snprintf(v, sizeof(v), "SF%d  %.1f  CR%d", p ? (int)p->sf : 0, p ? p->bw : 0, p ? (int)p->cr : 0);
  c.setTextColor(C_FG); c.setCursor(150, y); c.print(v); y += 14;

  c.setTextColor(C_FG_DIM); c.setCursor(12, y); c.print("TX power");
  snprintf(v, sizeof(v), "%d dBm", p ? (int)p->tx_power_dbm : 0);
  c.setTextColor(C_FG); c.setCursor(150, y); c.print(v); y += 18;

  // receive activity
  c.setTextColor(C_ACCENT); c.setCursor(8, y); c.print("Receive"); y += 15;

  c.setTextColor(C_FG_DIM); c.setCursor(12, y); c.print("Last packet");
  if (ui.rxCount() == 0) {
    c.setTextColor(C_RED); c.setCursor(150, y); c.print("never heard");
  } else {
    uint32_t age = (millis() - ui.lastRxMillis()) / 1000;
    snprintf(v, sizeof(v), "%us ago", age);
    c.setTextColor(age < 60 ? C_GREEN : age < 300 ? C_YELLOW : C_FG_FAINT);
    c.setCursor(150, y); c.print(v);
  }
  y += 14;

  c.setTextColor(C_FG_DIM); c.setCursor(12, y); c.print("RSSI / SNR");
  snprintf(v, sizeof(v), "%d dBm  %s", (int)ui.lastRxRssi(), StrHelper::ftoa(ui.lastRxSnr()));
  c.setTextColor(C_FG); c.setCursor(150, y); c.print(v); y += 14;

  c.setTextColor(C_FG_DIM); c.setCursor(12, y); c.print("Packets RX");
  snprintf(v, sizeof(v), "%u", ui.rxCount());
  c.setTextColor(C_FG); c.setCursor(150, y); c.print(v); y += 18;

  // mesh
  c.setTextColor(C_ACCENT); c.setCursor(8, y); c.print("Mesh"); y += 15;
  c.setTextColor(C_FG_DIM); c.setCursor(12, y); c.print("Contacts / heard");
  snprintf(v, sizeof(v), "%d / %d", (int)(ui.mesh ? ui.mesh->getNumContacts() : 0), (int)ui.heardCount());
  c.setTextColor(C_FG); c.setCursor(150, y); c.print(v); y += 18;

  // system performance (#3)
  c.setTextColor(C_ACCENT); c.setCursor(8, y); c.print("System"); y += 15;
  c.setTextColor(C_FG_DIM); c.setCursor(12, y); c.print("RAM / PSRAM free");
  snprintf(v, sizeof(v), "%u / %u KB", (unsigned)(ESP.getFreeHeap() / 1024),
           (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
  c.setTextColor(C_FG); c.setCursor(150, y); c.print(v); y += 14;
  c.setTextColor(C_FG_DIM); c.setCursor(12, y); c.print("Uptime");
  uint32_t up = millis() / 1000;
  snprintf(v, sizeof(v), "%uh %02um %02us", up / 3600, (up % 3600) / 60, up % 60);
  c.setTextColor(C_FG); c.setCursor(150, y); c.print(v);

  c.setTextColor(C_FG_FAINT); c.setCursor(6, SCREEN_H - 10);
  c.print("A=advert     roll right = storage & graph");
}

bool DiagScreen::key(uint8_t k) {
  if (_page == 0 && (k == 'a' || k == 'A')) {
    if (ui.mesh) ui.mesh->advertFlood();
    ui.toast("Advert sent", C_CYAN);
    return true;
  }
  return false;
}

bool DiagScreen::nav(NavEvent e) {
  if (e == NAV_RIGHT && _page == 0) { _page = 1; refreshStorage(); return true; }
  if (e == NAV_LEFT  && _page == 1) { _page = 0; return true; }
  return false;   // BACK (hold) still propagates to leave the screen
}

