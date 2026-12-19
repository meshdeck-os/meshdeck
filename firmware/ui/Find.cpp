#include "Find.h"
#include "AllScreens.h"
#include "Theme.h"
#include <helpers/TxtDataHelpers.h>
#include <SPIFFS.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ctype.h>

// See Find.h.

namespace Find {

Cfg cfg = { 1, "" };

#define FIND_CFG_FILE  "/find.cfg"
#define FIND_EVERY_MS  700UL      // one flash + tone round
#define FIND_REPLY_GAP 30000UL    // at most one reply DM per 30 s

static bool     s_pending = false;   // request() seen, loop() starts it
static bool     s_on = false;
static bool     s_flash = false;     // current flash phase (drawn by FindScreen)
static uint32_t s_start = 0, s_last = 0, s_last_reply = 0;
static char     s_who[MD_SENDER_LEN] = "";
static char     s_pending_who[MD_SENDER_LEN] = "";

void loadCfg() {
  File f = SPIFFS.open(FIND_CFG_FILE, "r");
  if (!f) return;
  Cfg c;
  memset(&c, 0, sizeof(c));
  size_t n = f.read((uint8_t*)&c, sizeof(c));
  f.close();
  if (n == sizeof(c) && c.ver == 1) {
    c.code[FIND_CODE_LEN - 1] = 0;
    cfg = c;
  }
}

void saveCfg() {
  File f = SPIFFS.open(FIND_CFG_FILE, "w");
  if (!f) return;
  f.write((const uint8_t*)&cfg, sizeof(cfg));
  f.close();
}

void request(const char* who) {
  StrHelper::strncpy(s_pending_who, who && who[0] ? who : "?", sizeof(s_pending_who));
  s_pending = true;
}

bool active() { return s_on; }

// Lights back to the user's settings.
static void restoreLights(UITask& ui) {
  ui.hw.setBacklight(ui.set.brightness);
  ui.hw.kbLightOverride(-1);
}

void stop(UITask& ui) {
  if (!s_on) return;
  s_on = false;
  s_pending = false;
  restoreLights(ui);
  ui.termLog(C_TERM_SYS, "Find: alarm stopped");
  if (ui.current() == SCR_FIND) ui.back();
  ui.hw.kickActivity();
  ui.requestDraw();
}

// Whole message equals the code word, ignoring case and surrounding spaces.
static bool isCode(const char* body) {
  const size_t n = strlen(cfg.code);
  if (n < FIND_CODE_MIN || !body) return false;
  while (*body == ' ') body++;
  size_t blen = strlen(body);
  while (blen && body[blen - 1] == ' ') blen--;
  if (blen != n) return false;
  for (size_t i = 0; i < n; i++)
    if (tolower((unsigned char)body[i]) != tolower((unsigned char)cfg.code[i])) return false;
  return true;
}

bool onDM(UITask& ui, const char* sender, const char* body, const uint8_t* key6) {
  if (!isCode(body)) return false;
  ui.termLog(C_TERM_ERR, "Find: code word from %s", sender);
  request(sender);
  if (key6 && (s_last_reply == 0 || millis() - s_last_reply > FIND_REPLY_GAP)) {
    s_last_reply = millis();
    char r[48];
    int pct = ui.batteryPercent();
    if (pct >= 0) snprintf(r, sizeof(r), "Find: alarm on, battery %d%%", pct);
    else snprintf(r, sizeof(r), "Find: alarm on");
    ui.sendDM(key6, r);
  }
  return true;
}

static void webLoop(UITask& ui);

void loop(UITask& ui) {
  webLoop(ui);
  if (s_pending) {
    s_pending = false;
    StrHelper::strncpy(s_who, s_pending_who, sizeof(s_who));
    const bool was_on = s_on;
    s_on = true;
    s_start = millis();                    // a new request restarts the 2 minutes
    if (!was_on) {
      s_last = millis() - FIND_EVERY_MS;   // first round now
      s_flash = false;
      ui.termLog(C_TERM_ERR, "Find: alarm from %s", s_who);
    }
    if (!ui.hw.isDisplayOn()) ui.hw.displayOn();
    ui.hw.setBacklight(255);
    // Not over a call (beta voice) or an incoming SOS alert: someone else's
    // emergency comes first. The alarm still sounds; any key stops it.
    if (ui.current() != SCR_FIND && ui.current() != SCR_VOICE && ui.current() != SCR_SOSALERT)
      ui.go(SCR_FIND);
    ui.requestDraw();
  }
  if (!s_on) return;
  if (millis() - s_start > FIND_MAX_MS) { stop(ui); return; }
  if (millis() - s_last < FIND_EVERY_MS) return;
  s_last = millis();
  if (!ui.hw.isDisplayOn()) ui.hw.displayOn();
  ui.hw.kickActivity();                    // keep the screen on while it sounds
  ui.hw.setBacklight(255);                 // again: always-on clock dimming may have reset it
  s_flash = !s_flash;
  ui.hw.kbLightOverride(s_flash ? 255 : 0);
  if (ui.current() == SCR_FIND) ui.requestDraw();
  if (ui.current() == SCR_VOICE) return;   // the call has the speaker
  ui.hw.alarmTone(s_flash ? 2093 : 1568, 160);
  ui.hw.alarmTone(s_flash ? 1568 : 2093, 160);
}

// ---------------------------------------------------------------- Wi-Fi listener
// Runs only while: a code word is set, Wi-Fi is connected, and the remote
// screen (which owns port 80 and has its own Find button) is off.

static const char WEB_PAGE[] PROGMEM = R"HTML(<!doctype html><html><head>
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Find my T-Deck</title>
<style>
body{background:#0d0f12;color:#cdd6de;font-family:system-ui,sans-serif;text-align:center;margin:0;padding:24px}
input,button{font-size:20px;padding:12px;border-radius:8px;width:min(320px,90vw);box-sizing:border-box}
input{border:1px solid #333;background:#11151a;color:#e6edf3;margin:12px 0}
button{border:0;background:#7a1f1f;color:#fff;cursor:pointer}
#r{margin-top:16px;min-height:1.5em}
</style></head><body>
<h2>Find my T-Deck</h2>
<p>Enter the Find code word set on the T-Deck to sound its alarm.</p>
<input id="c" type="password" placeholder="code word" autocomplete="off"><br>
<button id="b">Sound the alarm</button>
<div id="r"></div>
<script>
const c=document.getElementById('c'),r=document.getElementById('r');
async function go(){r.textContent='...';
 try{const x=await fetch('/find',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},
  body:'c='+encodeURIComponent(c.value)});r.textContent=await x.text();}catch(e){r.textContent='No answer';}}
document.getElementById('b').onclick=go;
c.addEventListener('keydown',e=>{if(e.key==='Enter')go();});
</script></body></html>)HTML";

static WebServer* s_web = nullptr;
static uint8_t    s_bad = 0;            // wrong code words in a row
static uint32_t   s_bad_until = 0;      // refusing until (millis)

void webStop() {
  if (!s_web) return;
  s_web->stop();
  delete s_web;
  s_web = nullptr;
}

static void webStart(UITask& ui) {
  s_web = new WebServer(80);
  s_web->on("/", HTTP_GET, []() { s_web->send_P(200, "text/html", WEB_PAGE); });
  s_web->on("/find", HTTP_POST, [&ui]() {
    if (s_bad_until && (int32_t)(millis() - s_bad_until) < 0) {
      s_web->send(429, "text/plain", "Too many wrong code words - try again in a minute");
      return;
    }
    s_bad_until = 0;
    if (isCode(s_web->arg("c").c_str())) {
      s_bad = 0;
      request("Wi-Fi");
      char r[48];
      int pct = ui.batteryPercent();
      if (pct >= 0) snprintf(r, sizeof(r), "Alarm on - battery %d%%", pct);
      else snprintf(r, sizeof(r), "Alarm on");
      s_web->send(200, "text/plain", r);
    } else {
      if (++s_bad >= FIND_WEB_TRIES) { s_bad = 0; s_bad_until = millis() + 60000UL; }
      s_web->send(403, "text/plain", "Wrong code word");
    }
  });
  s_web->onNotFound([]() { s_web->send(404, "text/plain", "Not found"); });
  s_web->begin();
  ui.termLog(C_TERM_SYS, "Find: listening on http://%s/", WiFi.localIP().toString().c_str());
}

static void webLoop(UITask& ui) {
  const bool want = strlen(cfg.code) >= FIND_CODE_MIN && ui.wifiState() == 2 && !ui.remoteScreenOn();
  if (!want) { webStop(); return; }
  if (!s_web) webStart(ui);
  s_web->handleClient();
}

bool flashPhase() { return s_flash; }
const char* who() { return s_who; }

}  // namespace Find

static void centeredText(GFXcanvas16& c, int y, int size, uint16_t col, const char* s) {
  c.setTextSize(size);
  c.setTextColor(col);
  c.setCursor((SCREEN_W - (int)strlen(s) * 6 * size) / 2, y);
  c.print(s);
}

void FindScreen::draw() {
  GFXcanvas16& c = ui.cv();
  const bool f = Find::flashPhase();
  const uint16_t bg = f ? C_RED : C_FG;
  const uint16_t fg = f ? C_FG : C_RED;
  c.fillScreen(bg);
  centeredText(c, 50, 3, fg, "FIND MY");
  centeredText(c, 84, 3, fg, "T-DECK");
  char line[48];
  snprintf(line, sizeof(line), "Alarm from %.24s", Find::who());
  centeredText(c, 130, 1, fg, line);
  centeredText(c, 180, 2, fg, "Press any key");
  centeredText(c, 202, 1, fg, "or touch the screen to stop");
  c.setTextSize(1);
}
