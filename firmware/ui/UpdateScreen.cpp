#include "AllScreens.h"
#include "../MyMesh.h"            // FIRMWARE_VERSION
#include "Theme.h"
#include <WiFi.h>
#include <WebServer.h>
#include <SD.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <esp_app_format.h>
#include <esp_heap_caps.h>
#include <esp_random.h>

/*
 * Update firmware (Settings > Update firmware): install a new MeshDeck
 * version without a USB cable, from a browser over WiFi or from the SD card.
 *
 * From a browser (WiFi connected and the Remote screen on): http://<ip>/update
 * asks for the 6-digit code shown on this screen (a new one every time it
 * opens), then takes the update .bin in pieces. From the SD card: S installs
 * /firmware.bin, a slice per UI loop pass so the screen shows progress.
 *
 * Either way the new version is written to the other app slot (the T-Deck's
 * flash has two, 6.25 MB each) while this one keeps running. Only when every
 * byte is in and ESP-IDF has checked the image (checksum and SHA-256) does
 * the device switch slots and restart. Anything short of that - a wrong file,
 * a dropped connection, Back, the power going - leaves this version in place.
 * Settings, contacts, channels and messages live in the data partition, which
 * an update never touches.
 *
 * Before writing anything the first piece must look like an ESP32-S3 app
 * image (a -full.bin flash image starts with the bootloader instead and is
 * refused), and before switching slots the file must carry MD_FW_TAG below,
 * so only MeshDeck builds that have this screen are installed this way.
 */

// Version mark: "MeshDeck-firmware:<version>" plus its terminating 0, found
// anywhere in an image. Only this one copy of the text is in the firmware
// (the page builds its own from two halves), and drawing "This device"
// uses it, so the linker keeps it.
#define FW_TAG_PRE   "MeshDeck-firmware:"
#define FW_TAG_PLEN  (sizeof(FW_TAG_PRE) - 1)
extern const char MD_FW_TAG[];
const char MD_FW_TAG[] = FW_TAG_PRE MESHDECK_VERSION;

#define FW_PIECE_MAX (64 * 1024)      // one browser piece / one SD read (PSRAM)
#define FW_SD_FILE   "/firmware.bin"
#define FW_IDLE_MS   30000            // browser silent this long: stop
#define FW_MIN_SIZE  0x10000          // smaller than any MeshDeck build
#define FW_RESTART_MS 2000            // after the last reply has gone out

enum FwSrc : uint8_t { FW_NONE = 0, FW_WEB, FW_SD };

struct FwState {
  char     code[7];                   // "" while the screen is closed: the API refuses
  uint8_t  wrong;
  uint32_t lock_until;
  // the install in progress
  FwSrc    src;
  uint32_t total, have, last_ms;
  uint8_t  tag_m, tag_st;             // version mark scanner
  uint8_t  ver_n;
  char     ver[32];
  bool     tag_ok;
  uint32_t restart_at;                // set when installed
  uint32_t sd_at;                     // next SD slice not before this
  // one browser piece
  uint8_t* piece;
  uint32_t piece_n, piece_off, piece_total;
  bool     piece_ok, raw_seen;
  int      up_st;
  char     up_err[192];
  // last result, shown on the screen
  char     msg[192];
  uint16_t msg_col;
};

static FwState    s;
static UITask*    u_ui = nullptr;
static WebServer* u_web = nullptr;
static char       s_err[192];         // fw*() error text

static bool isBackKey(uint8_t k) { return k == 0x1B || k == 0x08 || k == 0x7F || k == '`'; }

static void fmtMB(char* out, size_t n, uint32_t b) {
  if (b < 1024 * 1024) snprintf(out, n, "%u KB", (unsigned)((b + 512) / 1024));
  else snprintf(out, n, "%.1f MB", b / (1024.0 * 1024.0));
}

static void setMsg(const char* m, uint16_t col) {
  snprintf(s.msg, sizeof(s.msg), "%s", m);
  s.msg_col = col;
}

// ---------------------------------------------------------------- install

static void tagReset() { s.tag_m = s.tag_st = s.ver_n = 0; s.tag_ok = false; s.ver[0] = 0; }

static bool verChar(uint8_t b) { return isalnum(b) || b == '.' || b == '_' || b == '-' || b == '+'; }

// finds MD_FW_TAG's prefix followed by a version and a 0, across pieces
static void tagScan(const uint8_t* b, size_t n) {
  for (size_t i = 0; i < n && !s.tag_ok; i++) {
    const uint8_t c = b[i];
    if (s.tag_st == 0) {
      if (c == (uint8_t)MD_FW_TAG[s.tag_m]) {
        if (++s.tag_m == FW_TAG_PLEN) { s.tag_st = 1; s.ver_n = 0; }
      } else s.tag_m = (c == (uint8_t)MD_FW_TAG[0]) ? 1 : 0;
    } else if (c == 0 && s.ver_n) {
      s.ver[s.ver_n] = 0;
      s.tag_ok = true;
    } else if (c && verChar(c) && s.ver_n + 1 < sizeof(s.ver)) {
      s.ver[s.ver_n++] = (char)c;
    } else {                                   // not a version after all
      s.tag_st = 0;
      s.tag_m = (c == (uint8_t)MD_FW_TAG[0]) ? 1 : 0;
    }
  }
}

static void fwAbort() {
  if (Update.isRunning()) Update.abort();
  s.src = FW_NONE;
}

// checks the start of the file (b, at least 0x24 bytes) and opens the other slot
static const char* fwStart(FwSrc src, uint32_t total, const uint8_t* b, size_t n) {
  if (total < FW_MIN_SIZE || n < 0x24) return "Too small to be MeshDeck firmware";
  if (b[0] != ESP_IMAGE_HEADER_MAGIC) return "Not a firmware file";
  if ((uint16_t)(b[12] | (b[13] << 8)) != ESP_CHIP_ID_ESP32S3)
    return "Firmware for another chip - the T-Deck needs ESP32-S3 firmware";
  uint32_t magic;
  memcpy(&magic, b + 0x20, 4);                 // esp_app_desc_t follows the first segment header
  if (magic != ESP_APP_DESC_MAGIC_WORD)
    return "That's a full flash image (-full.bin). Use the update file, without -full in its name";
  fwAbort();
  if (!Update.begin(total, U_FLASH)) {
    snprintf(s_err, sizeof(s_err), "Can't start the update: %s", Update.errorString());
    Update.abort();
    return s_err;
  }
  s.src = src;
  s.total = total;
  s.have = 0;
  s.last_ms = millis();
  s.restart_at = 0;
  tagReset();
  return nullptr;
}

static const char* fwWrite(const uint8_t* b, size_t n) {
  if (s.have + n > s.total) { fwAbort(); return "More data than the file size"; }
  tagScan(b, n);
  if (Update.write((uint8_t*)b, n) != n) {
    snprintf(s_err, sizeof(s_err), "Write failed: %s", Update.errorString());
    fwAbort();
    return s_err;
  }
  s.have += n;
  s.last_ms = millis();
  if (u_ui) u_ui->hw.kickActivity();           // in use: don't sleep under it
  return nullptr;
}

// every byte is in: check the mark, let ESP-IDF verify the image, switch slots
static const char* fwFinish() {
  if (!s.tag_ok) {
    fwAbort();
    return "No MeshDeck version mark in this file: it isn't MeshDeck firmware, or it's too old to "
           "install this way. Use the web flasher (USB) instead";
  }
  if (!Update.end()) {
    snprintf(s_err, sizeof(s_err), "Install failed: %s", Update.errorString());
    fwAbort();
    return s_err;
  }
  s.src = FW_NONE;
  s.restart_at = millis() + FW_RESTART_MS;
  if (!s.restart_at) s.restart_at = 1;
  char m[96];
  snprintf(m, sizeof(m), "Installed %s - restarting", s.ver);
  setMsg(m, C_GREEN);
  if (u_ui) u_ui->requestDraw();
  return nullptr;
}

// ---------------------------------------------------------------- web

static const char UPDATE_PAGE[] PROGMEM = R"HTML(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>MeshDeck firmware update</title>
<style>
body{background:#0d0f12;color:#cdd6de;font-family:system-ui,sans-serif;margin:0 auto;padding:12px;max-width:640px}
h3{font-weight:600;margin:8px 0}
[hidden]{display:none!important}
button,input{font-size:15px;padding:7px 12px;border:0;border-radius:7px;background:#222a31;color:#e6edf3}
button{cursor:pointer}button:hover{background:#3a4650}button:disabled{opacity:.4}
#code{border:1px solid #333;background:#11151a;width:7em;letter-spacing:4px;font-size:20px}
#file{max-width:100%;margin:6px 0}
#bar{height:14px;border-radius:7px;background:#1d2329;margin:12px 0;overflow:hidden}
#fill{height:100%;width:0;background:#409cff}
#msg{min-height:1.3em;margin:10px 0;color:#f0c846}
b{color:#e6edf3}
.hint{color:#8a949c;font-size:13px}
</style></head><body>
<h3>MeshDeck &middot; firmware update</h3>
<div id="login"><p>Type the 6-digit code shown in Settings &gt; Update firmware on the device.</p>
<input id="code" inputmode="numeric" maxlength="6" autocomplete="off"> <button id="go">Open</button></div>
<div id="main" hidden>
<p>This device: <b id="cur"></b></p>
<input id="file" type="file" accept=".bin"><br><button id="inst">Install</button>
<div id="bar"><div id="fill"></div></div>
<p class="hint">Choose the update file (for example meshdeck-preview.bin), not the -full.bin. Settings, contacts,
channels and messages are kept. The new version only takes over once all of it has arrived and checked out;
until then, and if anything goes wrong, the device keeps the version it has.</p>
</div>
<div id="msg"></div>
<script>
const CH=1436*23; /* piece: a multiple of the server's 1436-byte read, under its 64 KB limit */
const TAG='MeshDeck-'+'firmware:';
const $=id=>document.getElementById(id);
let code='',cur='',max=0,busy=0;
function say(t){$('msg').textContent=t||''}
function bar(p){$('fill').style.width=p+'%'}
function wait(ms){return new Promise(r=>setTimeout(r,ms))}
function fmt(n){return n<1048576?Math.round(n/1024)+' KB':(n/1048576).toFixed(1)+' MB'}
function login(t){$('main').hidden=true;$('login').hidden=false;say(t);try{sessionStorage.removeItem('u')}catch(e){}}
async function api(ep,opt){
 const r=await fetch('/update/api/'+ep+'?code='+code,opt);
 let j={};try{j=await r.json()}catch(e){}
 if(r.ok)return j;
 const e=new Error(j.err||('Error '+r.status));e.st=r.status;
 if(r.status==401||r.status==403||r.status==429)login(e.message);
 throw e}
function findVer(b){
 const t=new TextEncoder().encode(TAG);
 for(let i=b.indexOf(t[0]);i>=0&&i+t.length<b.length;i=b.indexOf(t[0],i+1)){
  let k=0;while(k<t.length&&b[i+k]==t[k])k++;
  if(k<t.length)continue;
  let v='',j=i+k;
  while(j<b.length&&b[j]&&/[A-Za-z0-9._+-]/.test(String.fromCharCode(b[j]))&&v.length<31)v+=String.fromCharCode(b[j++]);
  if(v&&j<b.length&&b[j]==0)return v}
 return ''}
async function install(){
 const f=$('file').files[0];if(busy)return;
 if(!f){say('Choose the firmware .bin file first');return}
 const b=new Uint8Array(await f.arrayBuffer());
 if(b.length<65536||b[0]!=0xE9){say('Not a firmware file');return}
 if((b[12]|(b[13]<<8))!=9){say('Firmware for another chip - the T-Deck needs ESP32-S3 firmware');return}
 if(new DataView(b.buffer).getUint32(0x20,true)!=0xABCD5432){say("That's a full flash image (-full.bin). Choose the update file, without -full in its name");return}
 if(max&&b.length>max){say('Too big for this device ('+fmt(b.length)+')');return}
 const v=findVer(b);
 if(!v){say("No MeshDeck version mark in this file: it isn't MeshDeck firmware, or it's too old to install this way. Use the web flasher (USB) instead");return}
 if(!confirm('Install MeshDeck '+v+' over '+cur+'?\n\nThe device restarts when it is done. Keep it on and near the WiFi until then.'))return;
 busy=1;$('inst').disabled=true;bar(0);
 let off=0,done=0;
 try{
  do{const end=Math.min(off+CH,b.length);
   for(let t=1;;t++){
    try{const j=await api('fw',{method:'POST',headers:{'Content-Type':'application/octet-stream','X-Code':code,'X-Off':''+off,'X-Total':''+b.length},body:b.subarray(off,end)});done=j.done;break}
    catch(e){if(t>=3||(e.st&&e.st<500))throw e;await wait(1500)}}
   off=end;bar(Math.floor(off*100/b.length));say('Sending '+v+': '+fmt(off)+' of '+fmt(b.length))
  }while(off<b.length);
  say(done?'Installed '+v+'. The device is restarting. To use the browser again, turn the Remote screen back on.':'The device did not confirm the install');
 }catch(e){say('Update stopped: '+e.message+'. Nothing was installed - the device keeps '+cur);bar(0)}
 busy=0;$('inst').disabled=false}
async function go(){
 code=$('code').value.trim();
 if(!/^[0-9]{6}$/.test(code)){say('The code has 6 digits');return}
 try{const j=await api('info');cur=j.ver;max=j.max;$('cur').textContent='MeshDeck '+j.ver;
  $('login').hidden=true;$('main').hidden=false;say('');try{sessionStorage.setItem('u',code)}catch(e){}}
 catch(e){say(e.message)}}
$('go').onclick=go;$('code').onkeydown=e=>{if(e.key=='Enter')go()};
$('inst').onclick=install;
try{const c=sessionStorage.getItem('u');if(c){$('code').value=c;go()}}catch(e){}
</script></body></html>)HTML";

static void sendJson(int st, const char* body) {
  u_web->sendHeader("Cache-Control", "no-store");
  u_web->send(st, "application/json", body);
}

// messages are ours or Update.errorString(): keep them JSON-safe anyway
static void sendErr(int st, const char* msg) {
  char buf[256];
  size_t o = snprintf(buf, sizeof(buf), "{\"err\":\"");
  for (const char* p = msg; *p && o + 4 < sizeof(buf); p++)
    buf[o++] = (*p == '"' || *p == '\\' || (uint8_t)*p < 0x20) ? '\'' : *p;
  snprintf(buf + o, sizeof(buf) - o, "\"}");
  sendJson(st, buf);
}

// 0 = allowed, else the HTTP status to refuse with (and why). hdr_only: a raw
// body is handed over before the server reads the query string (see Files).
static int authCheck(const char** why, bool hdr_only = false) {
  if (!u_ui || u_ui->current() != SCR_UPDATE || !s.code[0]) {
    *why = "Open Settings > Update firmware on the device first";
    return 403;
  }
  if (u_ui->lockShowing()) { *why = "The device is locked - unlock it first"; return 423; }
  if (s.lock_until) {
    if ((int32_t)(millis() - s.lock_until) < 0) { *why = "Too many wrong codes - wait 30 seconds"; return 429; }
    s.lock_until = 0;
  }
  String c = u_web->header("X-Code");
  if (!c.length() && !hdr_only) c = u_web->arg("code");
  if (c.length() != 6 || strcmp(c.c_str(), s.code) != 0) {
    if (++s.wrong >= 5) {
      s.wrong = 0;
      s.lock_until = millis() + 30000;
      if (!s.lock_until) s.lock_until = 1;
      u_ui->toast("Update: 5 wrong codes, browser blocked 30 s", C_YELLOW);
    }
    *why = "Wrong code";
    return 401;
  }
  s.wrong = 0;
  u_ui->hw.kickActivity();
  return 0;
}

static void upErr(int st, const char* msg) {
  if (s.up_st) return;                         // keep the first error
  s.up_st = st;
  snprintf(s.up_err, sizeof(s.up_err), "%s", msg);
}

// GET /update/api/info -> {"ver","slot","max"}
static void apiInfo() {
  const char* why = "";
  int st = authCheck(&why);
  if (st) { sendErr(st, why); return; }
  const esp_partition_t* run = esp_ota_get_running_partition();
  const esp_partition_t* nxt = esp_ota_get_next_update_partition(nullptr);
  char buf[128];
  snprintf(buf, sizeof(buf), "{\"ver\":\"%s\",\"slot\":\"%s\",\"max\":%u}", MD_FW_TAG + FW_TAG_PLEN,
           run ? run->label : "?", nxt ? (unsigned)nxt->size : 0u);
  sendJson(200, buf);
}

// POST /update/api/fw, headers X-Code, X-Off, X-Total, body = the next piece.
// A piece is collected in PSRAM and written only once it has all arrived, so
// one cut off on the way can simply be sent again; one sent again after its
// reply was lost is acknowledged without writing it twice.
static void pieceStart() {
  s.up_st = 0;
  s.up_err[0] = 0;
  s.piece_n = 0;
  s.piece_ok = false;
  s.raw_seen = true;
  const char* why = "";
  int st = authCheck(&why, true);
  if (st) { upErr(st, why); return; }
  if (!s.piece) { upErr(503, "Not enough memory on the device"); return; }
  if (s.src == FW_SD) { upErr(409, "The device is installing from its SD card"); return; }
  if (s.restart_at) { upErr(409, "Already installed - the device is restarting"); return; }
  s.piece_off = strtoul(u_web->header("X-Off").c_str(), nullptr, 10);
  s.piece_total = strtoul(u_web->header("X-Total").c_str(), nullptr, 10);
  if (s.piece_off && (s.src != FW_WEB || s.piece_total != s.total || s.piece_off > s.have)) {
    upErr(409, "Update out of step - start it again");
    return;
  }
  s.piece_ok = true;
}

static void pieceData(const uint8_t* b, size_t n) {
  if (!s.piece_ok || !n) return;
  if (s.piece_n + n > FW_PIECE_MAX) { s.piece_ok = false; upErr(413, "Piece too big"); return; }
  memcpy(s.piece + s.piece_n, b, n);
  s.piece_n += n;
}

static void pieceEnd() {
  if (!s.piece_ok) return;
  s.piece_ok = false;
  const char* err = nullptr;
  const bool resent_first = s.src == FW_WEB && s.piece_total == s.total && s.have == s.piece_n;
  if (s.piece_off == 0 && !resent_first) {    // a (new) start
    err = fwStart(FW_WEB, s.piece_total, s.piece, s.piece_n);
    if (err) { setMsg(err, C_RED); upErr(422, err); return; }
    setMsg("", C_FG);
  } else if (s.piece_off < s.have) {          // sent again after a lost reply
    if (s.piece_off + s.piece_n != s.have) upErr(409, "Update out of step - start it again");
    return;
  }
  err = fwWrite(s.piece, s.piece_n);
  if (!err && s.have == s.total) err = fwFinish();
  if (err) { setMsg(err, C_RED); upErr(422, err); }
  if (u_ui) u_ui->requestDraw();
}

static void apiFwRaw() {
  HTTPRaw& raw = u_web->raw();
  switch (raw.status) {
    case RAW_START:   pieceStart(); break;
    case RAW_WRITE:   pieceData(raw.buf, raw.currentSize); break;
    case RAW_END:     pieceEnd(); break;
    case RAW_ABORTED: s.piece_ok = false; upErr(400, "Piece cut off"); break;
  }
}

static void apiFwDone() {
  if (!s.raw_seen) { sendErr(415, "Send the file as raw data"); return; }
  s.raw_seen = false;
  if (s.up_st) { sendErr(s.up_st, s.up_err); s.up_st = 0; return; }
  char buf[96];
  snprintf(buf, sizeof(buf), "{\"have\":%u,\"done\":%d}", (unsigned)s.have, s.restart_at ? 1 : 0);
  sendJson(200, buf);
}

void updateWebRoutes(UITask& ui, WebServer& web) {
  u_ui = &ui;
  u_web = &web;
  web.on("/update", HTTP_GET, []() { u_web->send_P(200, "text/html", UPDATE_PAGE); });
  web.on("/update/api/info", HTTP_GET, apiInfo);
  web.on("/update/api/fw", HTTP_POST, apiFwDone, apiFwRaw);
}

// ---------------------------------------------------------------- screen

void UpdateScreen::enter() {
  u_ui = &ui;
  _confirm = false;
  uint8_t* keep = s.piece;                     // entered again without leaving: reuse it
  memset(&s, 0, sizeof(s));
  s.piece = keep ? keep : (uint8_t*)heap_caps_malloc(FW_PIECE_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  snprintf(s.code, sizeof(s.code), "%06u", (unsigned)(esp_random() % 1000000UL));
}

void UpdateScreen::leave() {
  if (s.restart_at) { delay(300); ESP.restart(); }   // installed: don't stay on the old version
  if (s.src != FW_NONE) { fwAbort(); ui.toast("Update cancelled - nothing installed", C_YELLOW); }
  s.code[0] = 0;                               // the /update API refuses from now on
  if (s.piece) { heap_caps_free(s.piece); s.piece = nullptr; }
}

void UpdateScreen::cancel() {
  if (s.src == FW_NONE) return;
  fwAbort();
  setMsg("Cancelled - nothing installed", C_YELLOW);
}

void UpdateScreen::askSD() {
  if (s.src != FW_NONE) return;
  if (!s.piece) { setMsg("Not enough memory", C_RED); return; }
  _sd_size = 0;
  if (!ui.hw.sdBegin()) { ui.hw.sdEnd(); setMsg("No SD card found", C_RED); return; }
  File f = SD.open(FW_SD_FILE);
  if (f) { _sd_size = f.size(); f.close(); }
  ui.hw.sdEnd();
  if (!_sd_size) { setMsg("No " FW_SD_FILE " on the SD card", C_RED); return; }
  _confirm = true;
}

void UpdateScreen::startSD() {
  _confirm = false;
  s.src = FW_SD;                               // fwStart() opens the slot on the first slice
  s.total = _sd_size;
  s.have = 0;
  tagReset();
  s.sd_at = millis() + 150;                    // let this screen draw first
  setMsg("", C_FG);
}

// one SD session per slice: the card shares the SPI bus with the display
void UpdateScreen::sdSlice() {
  const char* err = nullptr;
  if (!ui.hw.sdBegin()) err = "SD card not found";
  File f;
  if (!err) { f = SD.open(FW_SD_FILE); if (!f) err = "Can't open " FW_SD_FILE; }
  int n = 0;
  uint32_t size = 0;
  if (!err) {
    size = f.size();
    uint32_t want = size > s.have ? size - s.have : 0;
    if (want > FW_PIECE_MAX) want = FW_PIECE_MAX;
    if (s.have && size != s.total) err = FW_SD_FILE " changed while installing";
    else if (!f.seek(s.have)) err = "Can't read the SD card";
    else n = want ? f.read(s.piece, want) : 0;
    if (!err && n <= 0) err = "Can't read the SD card";
  }
  if (f) f.close();
  ui.hw.sdEnd();
  if (!err && s.have == 0) {
    err = fwStart(FW_SD, size, s.piece, (size_t)n);
    if (err) s.src = FW_NONE;
  }
  if (!err) err = fwWrite(s.piece, (size_t)n);
  if (!err && s.have == s.total) err = fwFinish();
  if (err) { fwAbort(); setMsg(err, C_RED); }
  ui.requestDraw();
}

void UpdateScreen::poll() {
  const uint32_t now = millis();
  if (s.restart_at && (int32_t)(now - s.restart_at) >= 0) {
    ui.termLog(C_TERM_SYS, "update: installed %s, restarting", s.ver);
    ESP.restart();
  }
  if (s.src == FW_WEB && now - s.last_ms > FW_IDLE_MS) {
    fwAbort();
    setMsg("The browser stopped sending - nothing installed", C_YELLOW);
    ui.requestDraw();
  }
  if (s.src == FW_SD && (int32_t)(now - s.sd_at) >= 0) sdSlice();
  if (s.src != FW_NONE && now - _last_draw > 300) ui.requestDraw();
}

void UpdateScreen::tick1s() { ui.requestDraw(); }   // WiFi / remote screen state

void UpdateScreen::startRemote() {
  if (ui.wifiState() != 2) { ui.toast("Connect WiFi first (WiFi app)", C_YELLOW); return; }
  if (ui.remoteScreenOn()) { ui.toast("Remote screen is already on", C_ACCENT); return; }
  ui.startRemoteScreen();                      // same as WiFi > Remote screen
}

bool UpdateScreen::key(uint8_t k) {
  if (s.restart_at) return true;
  if (s.src != FW_NONE) {                      // installing: only Back (stop)
    if (isBackKey(k)) cancel();
    return true;
  }
  if (_confirm) {
    if (k == 0x0D || k == 'y' || k == 'Y') startSD();
    else if (isBackKey(k) || k == 'n' || k == 'N') _confirm = false;
    return true;
  }
  switch (k) {
    case 'w': case 'W': startRemote(); return true;
    case 's': case 'S': askSD(); return true;
  }
  return false;                                // Back leaves
}

bool UpdateScreen::nav(NavEvent e) {
  if (s.restart_at) return true;
  if (s.src != FW_NONE) {
    if (e == NAV_BACK || e == NAV_LEFT) cancel();
    return true;
  }
  if (_confirm) {
    if (e == NAV_SELECT) return key(0x0D);
    if (e == NAV_BACK || e == NAV_LEFT) _confirm = false;
    return true;
  }
  return false;
}

// ---------------------------------------------------------------- drawing

void UpdateScreen::draw() {
  _last_draw = millis();
  if (s.src != FW_NONE || s.restart_at) drawBusy();
  else if (_confirm) drawConfirm();
  else drawIdle();
}

void UpdateScreen::drawIdle() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Update firmware");
  c.setTextSize(1);
  char line[80];
  int y = STATUS_H + 6;

  c.setTextColor(C_FG_DIM);
  c.setCursor(8, y);
  c.print("This device: ");
  c.setTextColor(C_FG);
  c.print("MeshDeck ");
  c.print(MD_FW_TAG + FW_TAG_PLEN);
  y += 12;
  const esp_partition_t* run = esp_ota_get_running_partition();
  snprintf(line, sizeof(line), "MeshCore %s, running from %s", FIRMWARE_VERSION, run ? run->label : "?");
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, y);
  c.print(line);
  y += 14;
  c.drawFastHLine(4, y, SCREEN_W - 8, C_BG_RAISED);
  y += 8;

  c.setTextColor(C_ACCENT);
  c.setCursor(8, y);
  c.print("From a browser (WiFi)");
  y += 12;
  c.setCursor(16, y);
  if (!s.piece) {
    c.setTextColor(C_RED);
    c.print("Not enough memory");
  } else if (ui.wifiState() != 2) {
    c.setTextColor(C_FG_FAINT);
    c.print("Connect WiFi first (WiFi app)");
  } else if (!ui.remoteScreenOn()) {
    c.setTextColor(C_FG_FAINT);
    c.print("W = turn on Remote screen");
  } else {
    snprintf(line, sizeof(line), "http://%s/update", WiFi.localIP().toString().c_str());
    c.setTextColor(C_ACCENT);
    c.print(line);
    c.setTextColor(C_FG_DIM);
    c.print("  code ");
    c.setTextColor(C_YELLOW);
    c.print(s.code);
    y += 12;
    c.setTextColor(C_FG_FAINT);
    c.setCursor(16, y);
    c.print("Open it, choose the update .bin, Install");
  }
  y += 18;

  c.setTextColor(C_ACCENT);
  c.setCursor(8, y);
  c.print("From the SD card");
  y += 12;
  c.setTextColor(C_FG_DIM);
  c.setCursor(16, y);
  c.print("S = install " FW_SD_FILE);
  y += 18;

  c.setTextColor(C_FG_DIM);
  c.setCursor(8, y);
  c.print("Settings, contacts and messages are kept.");
  y += 12;
  c.setCursor(8, y);
  c.print("If anything fails, this version stays.");
  y += 16;

  if (s.msg[0]) {                              // last result, wrapped at spaces
    const size_t W = 50;                       // characters per line
    char ln[W + 1];
    const char* p = s.msg;
    c.setTextColor(s.msg_col);
    for (int i = 0; *p && i < 5; i++, y += 11) {
      size_t n = strlen(p);
      if (n > W) {
        n = W;
        while (n > W / 2 && p[n] != ' ') n--;   // break at the last space that fits
        if (p[n] != ' ') n = W;
      }
      memcpy(ln, p, n);
      ln[n] = 0;
      c.setCursor(8, y);
      c.print(ln);
      p += n;
      while (*p == ' ') p++;
    }
  }

  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print(ui.remoteScreenOn() ? "S=SD card  back=close" : "W=browser  S=SD card  back=close");
}

void UpdateScreen::drawConfirm() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Update firmware");
  char line[64], sz[16];
  fmtMB(sz, sizeof(sz), _sd_size);
  c.setTextSize(2);
  c.setTextColor(C_ACCENT);
  c.setCursor(10, STATUS_H + 14);
  c.print("Install from SD?");
  c.setTextSize(1);
  snprintf(line, sizeof(line), FW_SD_FILE " (%s)", sz);
  c.setTextColor(C_FG);
  c.setCursor(10, STATUS_H + 44);
  c.print(line);
  c.setTextColor(C_FG_DIM);
  c.setCursor(10, STATUS_H + 62);
  c.print("It is checked before it takes over: if it");
  c.setCursor(10, STATUS_H + 74);
  c.print("isn't MeshDeck firmware, nothing changes.");
  c.setCursor(10, STATUS_H + 92);
  c.print("The device restarts when it is done.");
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print("enter=install  back=cancel");
}

void UpdateScreen::drawBusy() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Updating");
  char line[80], a[16], b[16];
  c.setTextSize(2);
  c.setCursor(10, STATUS_H + 14);
  if (s.restart_at) {
    c.setTextColor(C_GREEN);
    c.print("Installed");
    c.setTextSize(1);
    snprintf(line, sizeof(line), "MeshDeck %s", s.ver);
    c.setTextColor(C_FG);
    c.setCursor(10, STATUS_H + 44);
    c.print(line);
    c.setTextColor(C_FG_DIM);
    c.setCursor(10, STATUS_H + 62);
    c.print("Restarting...");
    return;
  }
  c.setTextColor(C_ACCENT);
  c.print(s.src == FW_SD ? "From the SD card" : "From the browser");
  c.setTextSize(1);
  c.setCursor(10, STATUS_H + 44);
  c.setTextColor(C_FG_DIM);
  c.print("Version: ");
  c.setTextColor(s.tag_ok ? C_FG : C_FG_FAINT);
  c.print(s.tag_ok ? s.ver : "(not found yet)");

  const int bx = 10, by = STATUS_H + 64, bw = SCREEN_W - 20, bh = 14;
  const uint32_t pct = s.total ? (uint32_t)((uint64_t)s.have * 100 / s.total) : 0;
  c.drawRoundRect(bx, by, bw, bh, 4, C_BG_RAISED);
  if (s.have) c.fillRoundRect(bx + 2, by + 2, (int)((uint64_t)(bw - 4) * s.have / (s.total ? s.total : 1)), bh - 4, 3, C_ACCENT);
  fmtMB(a, sizeof(a), s.have);
  fmtMB(b, sizeof(b), s.total);
  snprintf(line, sizeof(line), "%s of %s (%u%%)", a, b, (unsigned)pct);
  c.setTextColor(C_FG);
  c.setCursor(10, by + bh + 8);
  c.print(line);

  c.setTextColor(C_FG_DIM);
  c.setCursor(10, SCREEN_H - 40);
  c.print("Back stops it. Until it's done, this");
  c.setCursor(10, SCREEN_H - 28);
  c.print("version stays.");
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print("back=stop");
}
