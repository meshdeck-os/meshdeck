#include "SosAlerts.h"
#include "AllScreens.h"
#include "../MyMesh.h"
#include <SPIFFS.h>
#include <math.h>
#include <ctype.h>

// See SosAlerts.h. Written from the public MECP spec text (CC0) only; the code
// meanings below are our own short wording.

namespace Sos {

Cfg cfg = { 1, 1, FMT_MESHDECK, 0 };

static Alert    s_alerts[SOS_ALERTS_MAX];
static int      s_n = 0;
static uint16_t s_next_id = 1;

// screen + alarm state (one alert screen, so plain statics)
static uint16_t s_popup = 0;          // alert waiting to be shown by loop()
static uint16_t s_view = 0;           // alert shown in detail (0 = list)
static bool     s_from_list = false;  // detail opened from the list: back returns there
static bool     s_open = false;       // SosAlertScreen is the current screen
static int      s_btn = 2;            // detail button focus
static int      s_lsel = 0, s_ltop = 0;
static uint32_t s_guard_until = 0;    // ignore input briefly after popping up
static uint16_t s_alarm = 0;          // alert the alarm is sounding for
static uint32_t s_alarm_start = 0, s_alarm_last = 0;

#define SOS_CFG_FILE   "/sos.cfg"
#define ALARM_EVERY_MS 2500UL
#define ALARM_MAX_MS   90000UL        // then it stops by itself (each new beacon re-arms it)
#define INPUT_GUARD_MS 800UL          // keys typed into the old screen don't press buttons
#define STALE_S        1800UL         // older SOS (room backlog, late floods) don't alarm

// ---------------------------------------------------------------- text helpers

const char* findNoCase(const char* hay, const char* needle) {
  if (!hay || !needle || !*needle) return nullptr;
  for (; *hay; hay++) {
    const char* a = hay;
    const char* b = needle;
    while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) { a++; b++; }
    if (!*b) return hay;
  }
  return nullptr;
}

static bool startsNoCase(const char* s, const char* pre) {
  while (*pre) {
    if (tolower((unsigned char)*s) != tolower((unsigned char)*pre)) return false;
    s++; pre++;
  }
  return true;
}

// [+-]?digits.digits ; advances r past it
static bool numAt(const char*& r, double& v) {
  const char* q = r;
  if (*q == '+' || *q == '-') q++;
  if (!isdigit((unsigned char)*q)) return false;
  while (isdigit((unsigned char)*q)) q++;
  if (*q != '.') return false;
  q++;
  if (!isdigit((unsigned char)*q)) return false;
  while (isdigit((unsigned char)*q)) q++;
  v = strtod(r, nullptr);
  r = q;
  return true;
}

bool findLatLon(const char* s, double& lat, double& lon) {
  if (!s) return false;
  for (const char* q = s; *q; q++) {
    if (q > s) {
      char b = q[-1];
      if (isalnum((unsigned char)b) || b == '.') continue;   // only at the start of a number
    }
    const char* r = q;
    double a, b;
    if (!numAt(r, a)) continue;
    if (*r != ',') continue;
    r++;
    if (*r == ' ') r++;
    if (!numAt(r, b)) continue;
    if (a < -90 || a > 90 || b < -180 || b > 180) continue;
    if (a == 0 && b == 0) continue;
    lat = a;
    lon = b;
    return true;
  }
  return false;
}

// ---------------------------------------------------------------- MECP

static bool isCodeAt(const char* s) {
  return s[0] >= 'A' && s[0] <= 'Z' && isdigit((unsigned char)s[1]) &&
         isdigit((unsigned char)s[2]) && (s[3] == 0 || s[3] == ' ');
}

static const char* sevName(int s) {
  static const char* const N[] = { "MAYDAY", "URGENT", "SAFETY", "ROUTINE" };
  return s >= 0 && s <= 3 ? N[s] : "";
}

// Short meanings for the codes that matter here; others show as "<code> <category>".
static const char* codeText(const char* c) {
  static const char* const K[][2] = {
    { "B01", "beacon active" }, { "B02", "acknowledged" }, { "B03", "cancelled, I am OK" },
    { "D01", "drill" }, { "D02", "test" }, { "D03", "end of drill" },
    { "D04", "sent in error" }, { "D05", "end of test" },
    { "P01", "stranded" }, { "P05", "at position" }, { "P06", "lost" },
    { "C01", "send rescue" }, { "R02", "help coming" },
  };
  for (auto& k : K) if (strncmp(c, k[0], 3) == 0) return k[1];
  return nullptr;
}

static const char* catName(char l) {
  switch (l) {
    case 'M': return "medical";  case 'T': return "terrain";   case 'W': return "weather";
    case 'S': return "supplies"; case 'P': return "position";  case 'C': return "coordination";
    case 'R': return "response"; case 'D': return "drill";     case 'L': return "leisure";
    case 'X': return "threat";   case 'H': return "offer";     case 'B': return "beacon";
    case 'U': return "private";
    default:  return "?";
  }
}

static void appendf(char* out, size_t n, const char* fmt, const char* a, const char* b = "") {
  size_t l = strlen(out);
  if (l + 1 >= n) return;
  snprintf(out + l, n - l, fmt, a, b);
}

static void fmtMeaning(char* out, size_t n, const Parsed& p) {
  out[0] = 0;
  if (!p.mecp) {
    snprintf(out, n, p.drill ? "DRILL - practice SOS, not a real emergency" : "SOS - help needed");
    return;
  }
  snprintf(out, n, "%s - ", p.drill ? "DRILL" : sevName(p.sev));
  const char* c = p.codes;
  bool first = true;
  while (*c) {
    char code[4] = { c[0], c[1], c[2], 0 };
    c += 3;
    while (*c == ' ') c++;
    if (p.drill && (!strcmp(code, "D01") || !strcmp(code, "D02"))) continue;   // said already
    const char* t = codeText(code);
    if (!first) appendf(out, n, "%s", ", ");
    if (t) appendf(out, n, "%s", t);
    else appendf(out, n, "%s %s", code, catName(code[0]));
    first = false;
  }
}

bool parse(const char* t, Parsed& p) {
  memset(&p, 0, sizeof(p));
  p.sev = -1;
  p.text = "";
  if (!t) return false;
  while (*t == ' ') t++;

  if (strncmp(t, "MECP/", 5) == 0) {
    if (t[5] < '0' || t[5] > '3' || t[6] != '/') return false;
    p.mecp = true;
    p.sev = t[5] - '0';
    const char* s = t + 7;
    bool b01 = false, b02 = false, b03 = false, end = false;
    int n = 0;
    size_t cl = 0;
    while (isCodeAt(s)) {
      if (cl + 4 < sizeof(p.codes)) {
        if (cl) p.codes[cl++] = ' ';
        memcpy(p.codes + cl, s, 3);
        cl += 3;
        p.codes[cl] = 0;
      }
      if (!strncmp(s, "B01", 3)) b01 = true;
      else if (!strncmp(s, "B02", 3)) b02 = true;
      else if (!strncmp(s, "B03", 3)) b03 = true;
      else if (!strncmp(s, "D01", 3) || !strncmp(s, "D02", 3)) p.drill = true;
      else if (!strncmp(s, "D03", 3) || !strncmp(s, "D05", 3)) end = true;
      n++;
      s += 3;
      if (*s == ' ') s++;                    // next token: another code, or free text
    }
    if (n == 0) return false;
    p.text = s;
    if (b03 || end) p.kind = K_CANCEL;
    else if (b02) p.kind = K_ACK;
    else if (b01 || p.sev == 0) p.kind = K_SOS;
    else return false;
    p.has_pos = findLatLon(p.text, p.lat, p.lon);
    return true;
  }

  // MeshDeck's own text (UITask::fmtOwnSOS / fmtPinSOS), optionally "DRILL - " first
  const char* s = t;
  if (startsNoCase(s, "DRILL")) {
    p.drill = true;
    s += 5;
    while (*s == ' ' || *s == '-' || *s == ':') s++;
  }
  if (strncmp(s, "SOS!", 4) == 0) p.kind = K_SOS;
  else if (startsNoCase(s, "SOS cancelled") || startsNoCase(s, "SOS canceled")) p.kind = K_CANCEL;
  else if (findNoCase(t, "SOS received")) p.kind = K_ACK;
  else return false;
  p.text = t;
  p.has_pos = findLatLon(t, p.lat, p.lon);
  return true;
}

// ---------------------------------------------------------------- store

int count() { return s_n; }
Alert* at(int i) { return i >= 0 && i < s_n ? &s_alerts[i] : nullptr; }
Alert* byId(uint16_t id) {
  if (!id) return nullptr;
  for (int i = 0; i < s_n; i++) if (s_alerts[i].id == id) return &s_alerts[i];
  return nullptr;
}

static bool samePlace(const Alert& a, bool dm, uint8_t chan, const uint8_t* key6) {
  if (a.dm != dm) return false;
  return dm ? (key6 && memcmp(a.key, key6, 6) == 0) : a.chan == chan;
}

static Alert* find(bool dm, uint8_t chan, const uint8_t* key6, const char* from) {
  for (int i = 0; i < s_n; i++)
    if (samePlace(s_alerts[i], dm, chan, key6) && strcmp(s_alerts[i].from, from) == 0)
      return &s_alerts[i];
  return nullptr;
}

static Alert* insertNew() {
  if (s_n < SOS_ALERTS_MAX) s_n++;
  memmove(&s_alerts[1], &s_alerts[0], sizeof(Alert) * (s_n - 1));   // oldest drops off the end
  Alert* a = &s_alerts[0];
  memset(a, 0, sizeof(*a));
  a->id = s_next_id++;
  if (s_next_id == 0) s_next_id = 1;
  return a;
}

// ---------------------------------------------------------------- options

void loadCfg() {
  File f = SPIFFS.open(SOS_CFG_FILE, "r");
  if (!f) return;                      // defaults
  Cfg c = cfg;
  f.read((uint8_t*)&c, sizeof(c));     // a shorter (older) file leaves the rest at defaults
  f.close();
  if (c.ver == 1) cfg = c;
  if (cfg.format > FMT_MECP) cfg.format = FMT_MESHDECK;
  if (cfg.auto_stop > 50) cfg.auto_stop = 0;
}

void saveCfg() {
  File f = SPIFFS.open(SOS_CFG_FILE, "w");
  if (!f) return;
  f.write((const uint8_t*)&cfg, sizeof(cfg));
  f.close();
}

// ---------------------------------------------------------------- receive

static void stopAlarm() { s_alarm = 0; }

static void startAlarm(const Alert& a) {
  if (a.drill) return;                 // a drill gets one chime (loop), never the alarm
  s_alarm = a.id;
  s_alarm_start = millis();
  s_alarm_last = millis() - ALARM_EVERY_MS;   // first round now
}

static void gotSos(UITask& ui, const Parsed& p, const char* sender, bool dm, uint8_t chan,
                   const char* place, const uint8_t* key6) {
  Alert* a = find(dm, chan, key6, sender);
  const bool fresh = !a || a->status == ST_CANCELLED;   // new, or a new SOS after "I am OK"
  if (!a) {
    a = insertNew();
    StrHelper::strncpy(a->from, sender, sizeof(a->from));
    StrHelper::strncpy(a->place, place, sizeof(a->place));
    a->dm = dm;
    a->chan = chan;
    if (dm && key6) memcpy(a->key, key6, 6);
  }
  if (fresh) {
    a->status = ST_ACTIVE;
    a->silenced = false;
    a->acked_by_me = false;
    a->ack_by[0] = 0;
    a->has_pos = false;
    a->count = 0;
    a->first_ms = millis();
  }
  a->mecp = p.mecp;
  a->drill = p.drill;
  a->sev = p.sev;
  StrHelper::strncpy(a->text, p.text[0] ? p.text : "(no text)", sizeof(a->text));
  StrHelper::strncpy(a->codes, p.codes, sizeof(a->codes));
  fmtMeaning(a->meaning, sizeof(a->meaning), p);
  if (p.has_pos) { a->has_pos = true; a->lat = p.lat; a->lon = p.lon; }   // keep the last known
  a->last_ms = millis();
  if (a->count < 65535) a->count++;

  ui.termLog(C_TERM_ERR, "%s from %s (%s) x%u: %s", a->drill ? "SOS DRILL" : "SOS",
             a->from, a->place, (unsigned)a->count, a->text);
  if (fresh) {
    s_popup = a->id;
    startAlarm(*a);
  } else if (!a->silenced && a->status == ST_ACTIVE) {
    // still on screen and unanswered: bring it to the front and keep the alarm going
    if (s_view != a->id) s_popup = a->id;
    if (s_alarm != a->id) startAlarm(*a);
    else s_alarm_start = millis();
  } else {
    char t[64];
    snprintf(t, sizeof(t), "%s again: %s (%u)", a->drill ? "DRILL" : "SOS", a->from, (unsigned)a->count);
    ui.toast(t, a->drill ? C_ORANGE : C_RED);
  }
  ui.requestDraw();
}

static void gotAck(UITask& ui, const Parsed& p, const char* sender, bool dm, uint8_t chan,
                   const uint8_t* key6) {
  // the alert in this channel/DM whose sender the ack names...
  Alert* best = nullptr;
  for (int i = 0; i < s_n && !best; i++) {
    Alert& a = s_alerts[i];
    if (!samePlace(a, dm, chan, key6) || a.status == ST_CANCELLED) continue;
    if (strcmp(a.from, sender) == 0 || strlen(a.from) < 2) continue;
    if (findNoCase(p.text, a.from)) best = &a;
  }
  // ...or, for a bare MECP B02, the newest open one there
  for (int i = 0; i < s_n && !best && p.mecp; i++) {
    Alert& a = s_alerts[i];
    if (samePlace(a, dm, chan, key6) && a.status == ST_ACTIVE && strcmp(a.from, sender) != 0)
      best = &a;
  }
  if (!best) return;
  best->status = ST_ACKED;
  StrHelper::strncpy(best->ack_by, sender, sizeof(best->ack_by));
  char t[64];
  snprintf(t, sizeof(t), "%s acknowledged %s's SOS", sender, best->from);
  ui.toast(t, C_GREEN);
  ui.termLog(C_TERM_RX, "%s", t);
  ui.requestDraw();
}

static void gotCancel(UITask& ui, const char* sender, bool dm, uint8_t chan, const uint8_t* key6) {
  Alert* a = find(dm, chan, key6, sender);
  if (!a || a->status == ST_CANCELLED) return;
  a->status = ST_CANCELLED;
  a->last_ms = millis();
  if (s_alarm == a->id) stopAlarm();
  char t[64];
  snprintf(t, sizeof(t), "%s: SOS cancelled - OK", a->from);
  ui.toast(t, C_GREEN);
  ui.termLog(C_TERM_RX, "%s", t);
  ui.requestDraw();
}

// A word starting "ack" (ack, acked, acknowledged), case-insensitive.
static bool hasAckWord(const char* s) {
  for (const char* q = s; (q = findNoCase(q, "ack")) != nullptr; q++)
    if (q == s || !isalpha((unsigned char)q[-1])) return true;
  return false;
}

// Is this a reply acknowledging OUR running beacon? It must come in the beacon's
// channel (or any DM) and name us, except a bare MECP "B02" with no text.
static void checkOwnBeacon(UITask& ui, const char* sender, const char* body, bool sos,
                           const Parsed& p, bool dm, uint8_t chan) {
  if (!ui.sosHeardIn(dm, chan) || !ui.prefs) return;
  const bool ack = sos ? p.kind == K_ACK : hasAckWord(body);
  if (!ack) return;
  char me[MD_SENDER_LEN];               // others see our name cut to this (UITask::onChannelMsg)
  StrHelper::strncpy(me, ui.prefs->node_name, sizeof(me));
  sanitizeAscii(me);
  const bool named = strlen(me) >= 2 && findNoCase(body, me);
  const bool bare_b02 = sos && p.mecp && !p.text[0];
  if (named || bare_b02) ui.sosAcked(sender);
}

void onMessage(UITask& ui, const char* sender, const char* body, bool dm, uint8_t chan,
               const char* place, const uint8_t* key6, uint32_t ts) {
  if (!body || !body[0] || !sender) return;
  Parsed p;
  const bool sos = parse(body, p);
  const uint32_t now = ui.epochNow();
  if (now > 1700000000UL && ts > 1700000000UL && ts + STALE_S < now) return;   // old news
  checkOwnBeacon(ui, sender, body, sos, p, dm, chan);
  if (!sos || !cfg.alerts) return;
  switch (p.kind) {
    case K_SOS:    gotSos(ui, p, sender, dm, chan, place ? place : "", key6); break;
    case K_ACK:    gotAck(ui, p, sender, dm, chan, key6); break;
    case K_CANCEL: gotCancel(ui, sender, dm, chan, key6); break;
    default: break;
  }
}

void loop(UITask& ui) {
  // Leaving the Voice screen hangs up a call and its audio owns the speaker, so
  // there the alert waits (one toast) until the user leaves it.
  static uint16_t voice_told = 0;
  const bool in_voice = ui.current() == SCR_VOICE;
  if (s_popup && in_voice) {
    if (voice_told != s_popup) {
      voice_told = s_popup;
      if (Alert* a = byId(s_popup)) {
        char t[64];
        snprintf(t, sizeof(t), "SOS from %s - leave Voice to see it", a->from);
        ui.toast(t, C_RED);
      }
    }
    return;
  }
  if (s_popup) {
    const uint16_t id = s_popup;
    s_popup = 0;
    if (Alert* a = byId(id)) {
      if (!ui.hw.isDisplayOn()) ui.hw.displayOn();
      ui.hw.kickActivity();
      s_view = id;
      s_from_list = false;
      s_btn = 2;                               // focus on the harmless button
      s_guard_until = millis() + INPUT_GUARD_MS;
      if (!s_open) ui.go(SCR_SOSALERT);
      if (a->drill) { ui.hw.beep(1319, 90); ui.hw.beep(1319, 90); }
      ui.requestDraw();
    }
  }
  if (s_alarm) {
    Alert* a = byId(s_alarm);
    if (!a || a->silenced || a->status == ST_CANCELLED || millis() - s_alarm_start > ALARM_MAX_MS) {
      stopAlarm();
      ui.requestDraw();
    } else if (!in_voice && millis() - s_alarm_last >= ALARM_EVERY_MS) {
      s_alarm_last = millis();
      if (!ui.hw.isDisplayOn()) { ui.hw.displayOn(); ui.requestDraw(); }
      ui.hw.kickActivity();                  // keep the screen on while it sounds
      ui.hw.beep(1760, 130);                 // ~0.3 s; Sounds off / volume 0 = silent
      ui.hw.beep(1175, 130);
    }
  }
}

void openList(UITask& ui) {
  s_view = 0;
  s_from_list = false;
  s_guard_until = 0;
  ui.go(SCR_SOSALERT);
}

// ---------------------------------------------------------------- geometry / text

bool fmtDistance(UITask& ui, char* out, size_t n, double lat, double lon) {
  double mlat, mlon;
  if (!ui.ownPos(mlat, mlon)) return false;
  const double R = 6371.0, D2R = 0.017453292519943295;
  double p1 = mlat * D2R, p2 = lat * D2R, dp = (lat - mlat) * D2R, dl = (lon - mlon) * D2R;
  double h = sin(dp / 2) * sin(dp / 2) + cos(p1) * cos(p2) * sin(dl / 2) * sin(dl / 2);
  double km = 2 * R * atan2(sqrt(h), sqrt(1 - h));
  double brg = atan2(sin(dl) * cos(p2), cos(p1) * sin(p2) - sin(p1) * cos(p2) * cos(dl)) / D2R;
  if (brg < 0) brg += 360;
  static const char* const DIR[] = { "N", "NE", "E", "SE", "S", "SW", "W", "NW" };
  const char* d = DIR[(int)((brg + 22.5) / 45.0) & 7];
  if (km < 1.0) snprintf(out, n, "%d m %s", (int)(km * 1000 + 0.5), d);
  else if (km < 100.0) snprintf(out, n, "%.1f km %s", km, d);
  else snprintf(out, n, "%d km %s", (int)(km + 0.5), d);
  return true;
}

void fmtAge(char* out, size_t n, uint32_t since_ms) {
  uint32_t s = (millis() - since_ms) / 1000;
  if (s < 10) snprintf(out, n, "just now");
  else if (s < 60) snprintf(out, n, "%lu s ago", (unsigned long)s);
  else if (s < 3600) snprintf(out, n, "%lu min ago", (unsigned long)(s / 60));
  else snprintf(out, n, "%lu h ago", (unsigned long)(s / 3600));
}

void drawOnMap(UITask& ui, double clat, double clon, float scale) {
  GFXcanvas16& c = ui.cv();
  const double ys = scale / cos(clat * 0.017453292519943295);
  c.setTextSize(1);
  for (int i = 0; i < s_n; i++) {
    const Alert& a = s_alerts[i];
    if (!a.has_pos || a.status == ST_CANCELLED) continue;
    if (millis() - a.last_ms > 6UL * 3600UL * 1000UL) continue;   // old: off the map
    int x = (int)lround((a.lon - clon) * scale) + SCREEN_W / 2;
    int y = SCREEN_H / 2 - (int)lround((a.lat - clat) * ys);
    if (x < -10 || x > SCREEN_W + 10 || y < -10 || y > SCREEN_H + 10) continue;
    const uint16_t col = a.drill ? C_ORANGE : C_RED;
    c.fillCircle(x, y, 6, col);
    c.drawCircle(x, y, 7, 0xFFFF);
    c.drawCircle(x, y, 10, col);
    char lbl[24];
    snprintf(lbl, sizeof(lbl), "%s %s", a.drill ? "DRILL" : "SOS", a.from);
    c.setTextColor(0x0000);
    c.setCursor(x + 13, y - 3);
    c.print(lbl);
    c.setTextColor(col);
    c.setCursor(x + 12, y - 4);
    c.print(lbl);
  }
}

}  // namespace Sos

// ---------------------------------------------------------------- screen

using namespace Sos;

#define SA_BTN_Y   158
#define SA_BTN_H   24
#define SA_BTN_W   98
#define SA_LIST_TOP (STATUS_H + 6)
#define SA_LIST_RH  24
#define SA_FOOT     14
enum { B_MAP = 0, B_ACK, B_CLOSE, B_N };

static bool isBackKey(uint8_t k) { return k == 0x1B || k == 0x08 || k == 0x7F || k == '`'; }
static int btnX(int b) { return 8 + b * (SA_BTN_W + 5); }
static int listRows() { return (SCREEN_H - SA_LIST_TOP - SA_FOOT) / SA_LIST_RH; }
static bool guarded() { return (int32_t)(millis() - s_guard_until) < 0; }

void SosAlertScreen::enter() {
  s_open = true;
  if (!byId(s_view)) s_view = 0;
  if (s_lsel >= s_n) s_lsel = 0;
}

void SosAlertScreen::leave() {
  s_open = false;
  for (int i = 0; i < s_n; i++) s_alerts[i].silenced = true;   // seen: leaving silences
  stopAlarm();
}

bool SosAlertScreen::closeDetail() {
  if (Alert* a = byId(s_view)) { a->silenced = true; if (s_alarm == a->id) stopAlarm(); }
  if (s_from_list) { s_view = 0; return true; }
  return false;                                      // leave the screen
}

void SosAlertScreen::press(Alert& a, int b) {
  if (b == B_MAP) {
    if (!a.has_pos) { ui.toast("No position in this SOS", C_YELLOW); return; }
    a.silenced = true;
    ui.openMapAt(a.lat, a.lon);
  } else if (b == B_ACK) {
    a.silenced = true;
    if (s_alarm == a.id) stopAlarm();
    if (!ui.mesh || !ui.prefs) return;
    // Same language back: MECP B02 to a MECP SOS, plain text otherwise.
    char msg[96];
    if (a.mecp) snprintf(msg, sizeof(msg), "MECP/%d/%sB02 SOS received - %s",
                         a.drill ? 3 : 2, a.drill ? "D01 " : "", a.from);
    else snprintf(msg, sizeof(msg), "%sSOS received - %s", a.drill ? "DRILL - " : "", a.from);
    bool ok = a.dm ? ui.sendDM(a.key, msg) : ui.sendChannel(a.chan, msg);
    if (ok) {
      a.acked_by_me = true;
      if (a.status == ST_ACTIVE) a.status = ST_ACKED;
      ui.toast("Acknowledgement sent", C_GREEN);
    }
  } else {
    if (!closeDetail()) ui.back();
  }
  ui.requestDraw();
}

void SosAlertScreen::draw() {
  Alert* a = byId(s_view);
  if (a) drawDetail(*a);
  else drawList();
}

void SosAlertScreen::drawDetail(Alert& a) {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar(a.drill ? "SOS drill received" : "SOS received");

  const bool ok = a.status == ST_CANCELLED;
  const uint16_t band = ok ? C_GREEN : (a.drill ? C_ORANGE : C_RED);
  c.fillRect(0, STATUS_H, SCREEN_W, 44, band);
  const char* big = ok ? "OK" : (a.drill ? "DRILL" : "SOS");
  c.setTextSize(3);
  c.setTextColor(C_ON_FILL);
  c.setCursor(8, STATUS_H + 11);
  c.print(big);
  const int nx = 8 + (int)strlen(big) * 18 + 12;
  char buf[64], sh[54];
  c.setTextSize(2);
  ellipsize(sh, (SCREEN_W - 4 - nx) / 12 + 1, a.from);
  c.setCursor(nx, STATUS_H + 6);
  c.print(sh);
  c.setTextSize(1);
  char age[16];
  fmtAge(age, sizeof(age), a.first_ms);
  snprintf(buf, sizeof(buf), a.dm ? "%s - %s" : "on %s - %s", a.place, age);
  ellipsize(sh, (SCREEN_W - 4 - nx) / 6 + 1, buf);
  c.setCursor(nx, STATUS_H + 28);
  c.print(sh);

  // the readable text, up to two lines
  const int cols = (SCREEN_W - 16) / 6;
  char l1[54], l2[54];
  const size_t tl = strlen(a.text);
  if ((int)tl <= cols) { StrHelper::strncpy(l1, a.text, sizeof(l1)); l2[0] = 0; }
  else {
    int cut = cols;
    for (int i = cols; i > cols / 2; i--) if (a.text[i] == ' ') { cut = i; break; }
    memcpy(l1, a.text, cut);
    l1[cut] = 0;
    const char* rest = a.text + cut;
    while (*rest == ' ') rest++;
    ellipsize(l2, cols + 1, rest);
  }
  c.setTextColor(C_FG);
  c.setCursor(8, 66);
  c.print(l1);
  c.setCursor(8, 76);
  c.print(l2);

  ellipsize(sh, cols + 1, a.meaning);
  c.setTextColor(a.drill ? C_ORANGE : C_YELLOW);
  c.setCursor(8, 88);
  c.print(sh);
  if (a.mecp) {
    snprintf(buf, sizeof(buf), "MECP %s", a.codes);
    ellipsize(sh, cols + 1, buf);
    c.setTextColor(C_FG_FAINT);
    c.setCursor(8, 98);
    c.print(sh);
  }

  // position / distance / beacons
  c.fillRoundRect(6, 108, SCREEN_W - 12, 44, 4, C_BG_ALT);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(14, 113); c.print("Position");
  c.setCursor(14, 126); c.print("Distance");
  c.setCursor(14, 139); c.print("Beacons");
  c.setTextColor(C_FG);
  c.setCursor(80, 113);
  if (a.has_pos) { MapOverlay::fmtLatLon(buf, sizeof(buf), a.lat, a.lon); c.print(buf); }
  else { c.setTextColor(C_FG_DIM); c.print("not included"); }
  c.setCursor(80, 126);
  if (!a.has_pos) { c.setTextColor(C_FG_DIM); c.print("-"); }
  else if (fmtDistance(ui, buf, sizeof(buf), a.lat, a.lon)) { c.setTextColor(C_YELLOW); c.print(buf); }
  else { c.setTextColor(C_FG_DIM); c.print("set your position (GPS or manual)"); }
  fmtAge(age, sizeof(age), a.last_ms);
  if (a.count > 1) snprintf(buf, sizeof(buf), "%u received, last %s", (unsigned)a.count, age);
  else snprintf(buf, sizeof(buf), "1 received");
  c.setTextColor(C_FG);
  c.setCursor(80, 139);
  c.print(buf);

  // buttons
  const bool alarm = s_alarm == a.id;
  const char* LBL[B_N] = { "Show on map", a.acked_by_me ? "Ack again" : "Acknowledge",
                           alarm ? "Silence" : "Close" };
  const uint16_t COL[B_N] = { a.has_pos ? C_ACCENT : C_BG_ALT, C_GREEN, C_BG_RAISED };
  for (int b = 0; b < B_N; b++) {
    const int x = btnX(b);
    c.fillRoundRect(x, SA_BTN_Y, SA_BTN_W, SA_BTN_H, 5, COL[b]);
    if (b == s_btn) {
      c.drawRoundRect(x, SA_BTN_Y, SA_BTN_W, SA_BTN_H, 5, C_HILITE);
      c.drawRoundRect(x + 1, SA_BTN_Y + 1, SA_BTN_W - 2, SA_BTN_H - 2, 4, C_HILITE);
    }
    c.setTextColor(b == B_MAP && !a.has_pos ? C_FG_FAINT : (b == B_CLOSE ? C_FG : 0x0000));
    c.setCursor(x + (SA_BTN_W - (int)strlen(LBL[b]) * 6) / 2, SA_BTN_Y + 8);
    c.print(LBL[b]);
  }

  // status line
  uint16_t sc = C_FG_DIM;
  if (ok) { snprintf(buf, sizeof(buf), "%s cancelled the SOS: I am OK", a.from); sc = C_GREEN; }
  else if (a.acked_by_me) { snprintf(buf, sizeof(buf), "You acknowledged it"); sc = C_GREEN; }
  else if (a.ack_by[0]) { snprintf(buf, sizeof(buf), "Acknowledged by %s", a.ack_by); sc = C_GREEN; }
  else if (alarm) { snprintf(buf, sizeof(buf), "Alarm sounding - Silence stops it"); sc = C_RED; }
  else if (a.drill) { snprintf(buf, sizeof(buf), "Practice only - not a real emergency"); sc = C_ORANGE; }
  else snprintf(buf, sizeof(buf), "Acknowledge sends \"SOS received\" back");
  ellipsize(sh, cols + 1, buf);
  c.setTextColor(sc);
  c.setCursor(8, 190);
  c.print(sh);

  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print(s_from_list ? "L/R=choose  enter=press  back=list" : "L/R=choose  enter=press  back=close");
}

void SosAlertScreen::drawList() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Received SOS");
  c.setTextSize(1);
  if (s_n == 0) {
    c.setTextColor(C_FG_DIM);
    c.setCursor(16, 80);
    c.print("No SOS received since power-on.");
    c.setTextColor(C_FG_FAINT);
    c.setCursor(16, 98);
    c.print(cfg.alerts ? "An incoming SOS sounds an alarm and opens here."
                       : "SOS alerts are off (Settings).");
  }
  const int rows = listRows();
  if (s_lsel >= s_n) s_lsel = s_n ? s_n - 1 : 0;
  if (s_lsel < s_ltop) s_ltop = s_lsel;
  if (s_lsel >= s_ltop + rows) s_ltop = s_lsel - rows + 1;
  for (int r = 0; r < rows && s_ltop + r < s_n; r++) {
    const int i = s_ltop + r;
    const Alert& a = s_alerts[i];
    const int y = SA_LIST_TOP + r * SA_LIST_RH;
    const bool on = i == s_lsel;
    c.fillRoundRect(6, y, SCREEN_W - 12, SA_LIST_RH - 3, 4, on ? C_BG_RAISED : C_BG_ALT);
    if (on) c.drawRoundRect(6, y, SCREEN_W - 12, SA_LIST_RH - 3, 4, C_ACCENT);
    const char* tag = a.status == ST_CANCELLED ? "OK" : (a.drill ? "DRILL" : "SOS");
    c.setTextColor(a.status == ST_CANCELLED ? C_GREEN : (a.drill ? C_ORANGE : C_RED));
    c.setCursor(12, y + 7);
    c.print(tag);
    char nm[16], pl[14], age[16], right[28];
    ellipsize(nm, sizeof(nm), a.from);
    ellipsize(pl, sizeof(pl), a.place);
    c.setTextColor(on ? C_FG : C_FG_DIM);
    c.setCursor(50, y + 7);
    c.print(nm);
    c.setTextColor(C_FG_FAINT);
    c.setCursor(142, y + 7);
    c.print(pl);
    fmtAge(age, sizeof(age), a.last_ms);
    snprintf(right, sizeof(right), "x%u %s", (unsigned)a.count, age);
    c.setTextColor(a.status == ST_ACKED ? C_GREEN : C_FG_DIM);
    c.setCursor(SCREEN_W - 12 - (int)strlen(right) * 6, y + 7);
    c.print(right);
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print("up/down  enter=open  back=close");
}

bool SosAlertScreen::key(uint8_t k) {
  if (guarded()) return true;                        // swallow typing meant for the old screen
  Alert* a = byId(s_view);
  if (a) {
    if (k == 0x0D) { press(*a, s_btn); return true; }
    if (isBackKey(k)) return closeDetail();
    return false;                                    // i/j/k/l move the focus
  }
  if (k == 0x0D) { if (s_n) { s_view = s_alerts[s_lsel].id; s_from_list = true; s_btn = B_CLOSE; } return true; }
  return false;
}

bool SosAlertScreen::nav(NavEvent e) {
  if (guarded()) return true;
  Alert* a = byId(s_view);
  if (a) {
    if (e == NAV_LEFT || e == NAV_UP)    { if (s_btn > 0) s_btn--; return true; }
    if (e == NAV_RIGHT || e == NAV_DOWN) { if (s_btn < B_N - 1) s_btn++; return true; }
    if (e == NAV_SELECT) { press(*a, s_btn); return true; }
    if (e == NAV_BACK) return closeDetail();
    return false;
  }
  if (e == NAV_UP)   { if (s_lsel > 0) s_lsel--; return true; }
  if (e == NAV_DOWN) { if (s_lsel < s_n - 1) s_lsel++; return true; }
  if ((e == NAV_SELECT || e == NAV_RIGHT) && s_n) {
    s_view = s_alerts[s_lsel].id;
    s_from_list = true;
    s_btn = B_CLOSE;
    return true;
  }
  return false;
}

bool SosAlertScreen::touch(const TouchEvent& e) {
  if (guarded()) return true;
  Alert* a = byId(s_view);
  if (e.kind == TouchEvent::RELEASE && e.dx > 90 && abs(e.dy) < 60) {   // swipe right = back
    if (a) return closeDetail();
    return false;
  }
  if (e.kind != TouchEvent::TAP) return e.kind != TouchEvent::RELEASE;
  if (a) {
    if (e.y >= SA_BTN_Y && e.y < SA_BTN_Y + SA_BTN_H) {
      for (int b = 0; b < B_N; b++)
        if (e.x >= btnX(b) && e.x < btnX(b) + SA_BTN_W) { s_btn = b; press(*a, b); }
    }
    return true;
  }
  if (e.y >= SA_LIST_TOP) {
    int i = s_ltop + (e.y - SA_LIST_TOP) / SA_LIST_RH;
    if (i >= 0 && i < s_n) { s_lsel = i; s_view = s_alerts[i].id; s_from_list = true; s_btn = B_CLOSE; }
  }
  return true;
}
