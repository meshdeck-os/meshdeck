#pragma once
/*
 * MeshDeck UI orchestrator. Implements the AbstractUITask hook interface,
 * owns the hardware layer, message store, and all screens.
 */
#include <Arduino.h>
#include "../AbstractUITask.h"
#include "DeckHW.h"
#include "MessageStore.h"
#include "MuteList.h"
#include "ContactPrefs.h"
#include "Reactions.h"
#include "DeliveryTrack.h"
#include "SDMap.h"
#include "NewMap.h"
#include "Waypoints.h"
#include "Trails.h"
#include "Theme.h"
#include <helpers/SensorManager.h>

class MyMesh;
class UITask;
class WebServer;   // ESP32 web server (remote screen), included only in WebScreen.cpp
class WiFiClientSecure;
class HTTPClient;
class LockScreen;   // lock screen overlay (LockScreen.h)

enum ScreenId : uint8_t {
  SCR_HOME = 0, SCR_CHAT, SCR_CONTACTS, SCR_MAP, SCR_NEWMAPS, SCR_LASTHEARD, SCR_REPEATERS,
  SCR_TRACE, SCR_NOISE, SCR_TERMINAL, SCR_SETTINGS, SCR_QR,
  SCR_ONBOARD, SCR_DIAG, SCR_SOS, SCR_MAPDL, SCR_WIFI, SCR_CHANNELS, SCR_VOICE, SCR_GPS, SCR_APPS, SCR_PINS, SCR_FILES, SCR_UPDATE, SCR_TRAILS, SCR_TZ, SCR_BATTERY, SCR_TRAFFIC, SCR_QUICK, SCR_TELEMETRY, SCR_BACKUP, SCR_RESTORE, SCR_SOSALERT, SCR_NOTIFY,
  SCR_FIND, SCR_DISPLAY, SCR_COUNT
};

class Screen {
public:
  Screen(UITask& u) : ui(u) {}
  virtual void enter() {}
  /** Called when navigating away from this screen (before the next enter). */
  virtual void leave() {}
  virtual void draw() = 0;
  virtual bool key(uint8_t c) { return false; }
  virtual bool nav(NavEvent e) { return false; }
  virtual bool touch(const TouchEvent& e) { return false; }
  virtual void tick1s() {}
  /** True while a text field is open for typing. A number/symbol layer that
   *  the trackball switched on in a field goes back to letters once this is
   *  false again (the field closed, or another screen came up). */
  virtual bool textFieldOpen() const { return false; }
protected:
  UITask& ui;
};

// ---- persisted UI settings ----
#define DECKSET_MAGIC 0x4D444B53
struct DeckSettings {
  uint32_t magic;
  uint8_t brightness;      // 30..255
  uint16_t timeout_s;      // display sleep timeout (0 = never)
  uint8_t sounds;
  uint8_t volume;          // 0..10
  uint8_t flip;
  uint8_t always_on;       // keep clock screen lit
  int32_t man_lat, man_lon;   // manual position * 1e6 (0,0 = unset)
  uint8_t touch_map;          // 0..3, touch coordinate mapping
  uint8_t tb_speed;           // trackball speed 1(slow)..5(fast); 0 = unset -> default
  uint8_t configured;         // 0 = show first-boot radio-preset onboarding
  uint8_t adv_interval_min;   // auto-advert period in minutes (0 = off)
  int8_t  tz_offset;          // local time = UTC + tz_offset hours (-12..+14)
  uint8_t sos_disabled;       // 1 = hide/disable the SOS beacon tile
  uint8_t room_login_tries;   // auto-login attempts per room per boot (1..20, default 5)
  uint8_t adv_move_10m;       // advert-on-move threshold in 10 m units, 0 = off (#10; was reserved[0])
  // ---- end of the original 28-byte layout (DECKSET_V1_SIZE) ----
  uint8_t ui_flags;           // UIF_* bits (#26: these used to sit in an out-of-bounds reserved[1])
  uint8_t kb_light;           // keyboard backlight level 0 (off)..KBL_LEVELS-1; 0 in older files
  uint8_t tz_zone;            // named time zone (TimeZones.h) index + 1; 0 = fixed tz_offset
  uint8_t reserved[5];        // spare: add new fields here; older files load with them zeroed
};
#define DECKSET_V1_SIZE 28    // size of settings files written before #26
#define UIF_PWRSAVE 0x01      // Power saver (#14)
#define UIF_BIGTEXT 0x02      // Large chat text (#15)
#define KBL_LEVELS  5         // Keyboard light: off, 25%, 50%, 75%, 100%
static inline uint8_t kbLightDuty(uint8_t level) { return level >= 4 ? 255 : level * 64; }
static_assert(offsetof(DeckSettings, ui_flags) == DECKSET_V1_SIZE,
              "fields before ui_flags must keep the original on-disk layout");

// ---- last heard ----
#define HEARD_MAX 32
struct HeardEntry {
  char name[24];
  uint8_t type;            // ADV_TYPE_*
  uint8_t hops;            // path len, 0xFF unknown
  int8_t snr4;
  int16_t rssi;
  uint32_t at;             // epoch
  int32_t lat, lon;        // * 1e6 (0,0 = none)
  uint8_t prefix[6];
};

// ---- terminal ----
#define TERM_LINES 160
#define TERM_COLS  84
struct TermLine { uint16_t color; char text[TERM_COLS]; };

// ---- noise history ----
#define NOISE_SAMPLES 320

// ---- channel activity: one bucket per minute, last hour ----
#define CHAN_MINUTES 60
struct ChanMinute {
  uint32_t rx_ms;     // estimated airtime of packets we received
  uint32_t tx_ms;     // measured airtime of our own transmissions
  uint16_t pkts;      // packets received
  uint16_t ncnt;      // noise floor samples taken
  int32_t  nsum;      // sum of those samples (dBm)
};
// ---- ChatScreen layout constants (needed because draw() lives here) ----
#define TAB_H      16
#define INPUT_H    22
#define CHAT_TOP   (STATUS_H + 1 + TAB_H)
#define CHAT_BOT   (SCREEN_H - INPUT_H)
#define BUB_MAX_W  230


// ---- trace result ----
struct TraceResult {
  bool valid;
  uint32_t tag;
  char target[28];
  uint8_t hops;
  int8_t snrs[32];         // snr*4 per hop
  uint8_t hashes[32];      // first byte of each hop's hash
  char names[32][12];      // hop names (repeaters we know), "" if unknown
  uint8_t hash_bytes;      // 1 or 2 bytes per hop hash in the trace
  bool to_last_repeater;   // target doesn't relay: turned at the repeater before it
  float final_snr;
  uint32_t at_millis;
  uint32_t sent_millis;
};

class UITask : public AbstractUITask {
public:
  UITask(mesh::MainBoard* board, BaseSerialInterface* serial);

  void earlyInit();                    // display splash before radio init
  void bootStatus(const char* msg);    // update the splash progress line
  void fatalError(const char* msg);
  void begin(MyMesh* mesh, SensorManager* sensors, NodePrefs* prefs);

  // ---- AbstractUITask ----
  void msgRead(int msgcount) override {}
  void newMsg(uint8_t path_len, const char* from_name, const char* text, int msgcount) override {}
  void notify(UIEventType t = UIEventType::none) override;
  void loop() override;

  // ---- rich hooks from MyMesh ----
  void reresolveThreadSenders(DeckThread* t);
  void onVoiceRecv(const mesh::GroupChannel& channel,
                   const uint8_t* voice_data, size_t len,
                   bool end_of_stream, float snr) override;

  void onVoiceRecvFromContact(const ContactInfo& from,
                              const uint8_t* voice_data, size_t len,
                              bool end_of_stream, float snr) override;

  void onVoicePacketSent(uint32_t tag, uint16_t len, bool eos) override;
  void onVoicePacketAcked(uint32_t tag, bool eos) override;

  void onContactMsg(const ContactInfo& from, const char* text, uint32_t sender_ts,
                  uint8_t path_len, float snr,
                  const uint8_t* sender_prefix = nullptr) override;
  void onCliResponse(const ContactInfo& from, const char* text) override;
  void onChannelMsg(uint8_t channel_idx, const char* channel_name, const char* text,
                    uint32_t ts, uint8_t path_len, float snr) override;
  void onAckDelivered(uint32_t ack, const ContactInfo* contact, uint32_t trip_ms) override;
  void onAdvertSeen(const ContactInfo& contact, bool is_new, uint8_t path_len) override;
  void onRawRx(float snr, float rssi, int len) override;
  void onRawRxBytes(float snr, float rssi, const uint8_t* raw, int len) override;
  void noteRxRoute(bool flood, uint8_t path_len, const uint8_t* path) override;
  void onDiscoverResp(uint8_t node_type, const uint8_t* pub_key, int8_t snr_in4,
                      int8_t snr_out4, uint32_t tag) override;
  void onAdminResponse(const ContactInfo& from, uint32_t tag, const uint8_t* data, uint8_t len) override;
  void onPacketRx(const mesh::Packet* pkt, int len, float rssi, uint32_t air_ms) override;
  void onTraceResult(uint32_t tag, uint8_t path_len, const uint8_t* path_hashes,
                     const uint8_t* path_snrs, uint8_t snr_count, float final_snr) override;
  void onTelemetryResponse(const ContactInfo& from, const uint8_t* lpp, uint8_t len) override;
  void onSendTimeout() override;
  void onOwnFloodEcho(const uint8_t* hash, uint8_t path_len, const uint8_t* path) override;
  void logF(const char* fmt, ...) override;

  // ---- services for screens ----
  GFXcanvas16& cv() { return hw.cv(); }
  DeckHW hw;
  MessageStore store;
  SDMaps sdmaps;               // classic high-detail coastline packs (.mdm)
  NewMaps newmaps;             // NewMaps multi-layer OSM packs (.mdv)
  Waypoints pins;              // map pins (#25 phase 2); save with pins.save(hw)
  Trails trails;               // GPS trail recording + the trail shown on the maps (roadmap 14)
  void reloadSDMaps();         // rescan the card (Settings action)
  MyMesh* mesh = nullptr;
  SensorManager* sensors = nullptr;
  NodePrefs* prefs = nullptr;
  DeckSettings set;

  void go(ScreenId id);
  ScreenId current() const { return _cur; }   // the screen on display
  void back();
  void goHome();
  void toast(const char* msg, uint16_t color = C_ACCENT);
  void requestDraw() { _dirty = true; }
  void saveSettings();
  void applySettings();

  // Room / repeater login credentials (SPIFFS) + auto-login
  static constexpr int ROOM_CRED_MAX = 16;
  static constexpr uint8_t AUTO_LOGIN_TRIES_DEFAULT = 5;
  static constexpr uint8_t AUTO_LOGIN_TRIES_MAX = 20;
  uint8_t autoLoginMaxTries() const;  // from DeckSettings, clamped
  struct RoomCred {
    uint8_t pub_prefix[6];
    char    password[16];   // MeshCore max 15 + NUL
    uint8_t auto_login;     // 1 = re-login after reboot (rooms only; ignored for repeaters)
    uint8_t type;           // ADV_TYPE_ROOM / REPEATER
    char    name[24];
  };
  void loadRoomCreds();
  void saveRoomCreds();
  const RoomCred* findRoomCred(const uint8_t* prefix6) const;
  RoomCred* findRoomCredMut(const uint8_t* prefix6);
  void saveRoomCred(const ContactInfo& c, const char* password, bool auto_login);
  void forgetRoomCred(const uint8_t* prefix6);
  bool setRoomAutoLogin(const uint8_t* prefix6, bool on);
  // from_auto=false (manual): may preempt a different peer's in-flight login.
  // from_auto=true: never interrupts a manual login; skips if any login pending.
  bool beginRoomLogin(const ContactInfo& c, const char* password, bool auto_login_if_ok,
                      bool force = false, bool from_auto = false);
  void tryAutoLoginRooms();   // call after boot / when repeaters list opens
  void onLoginResult(const ContactInfo& from, bool ok) override;
  bool roomSessionOk(const uint8_t* prefix6) const;  // logged in this boot
  // After login, room servers push backlog stop-and-wait. Block TX until quiet.
  bool isRoomSyncing(const uint8_t* prefix6) const;
  // Remaining ms until send allowed (0 = ready). Also true for non-rooms.
  uint32_t roomSyncRemainingMs(const uint8_t* prefix6) const;
  bool allowSendToContact(const ContactInfo& c, bool toast_if_blocked = true);
  // Re-login and re-request backlog (full_history zeros sync_since)
  bool resyncRoom(const ContactInfo& c, bool full_history = true);
  int  roomCredCount() const { return _room_cred_n; }
  const RoomCred* roomCredAt(int i) const {
    return (i >= 0 && i < _room_cred_n) ? &_room_creds[i] : nullptr;
  }

  // discovery / diagnostics / SOS
  void discover();                     // send a flood advert + jump to Heard
  uint32_t rxCount() const { return _rx_count; }
  void applyPreset(float freq, float bw, uint8_t sf, uint8_t cr);  // onboarding radio preset
  void finishOnboarding();             // mark configured + go home
  void toggleSOS();                    // stop the SOS beacon, or start it (own position, Public)
  bool sosActive() const { return _sos_active; }
  void sendSOSNow();
  // #25 phase 3: the SOS screen chooses where (own position or a map pin) and
  // which channel. Both start the same 2-minute beacon; stop it with toggleSOS().
  // drill: clearly marked practice messages ("DRILL - SOS! ..." / MECP D01).
  bool startSOSHere(int channel_idx, bool drill = false);
  bool startSOSAt(double lat, double lon, const char* label, int channel_idx, bool drill = false);
  void openSOSFor(int pin_idx);        // SOS screen with "Where" set to this pin
  void fmtOwnSOS(char* out, size_t n, double lat, double lon) const;
  // The exact beacon text in the chosen SOS format (Settings: MeshDeck or MECP).
  // pin_label nullptr = own position; have_pos false = "no GPS fix".
  void fmtSOSBeacon(char* out, size_t n, const char* pin_label, bool have_pos,
                    double lat, double lon, bool drill, bool mecp) const;
  // Roadmap #5: the beacon can end by itself (acknowledged / after N sends).
  bool sosDrill() const { return _sos_drill; }
  int  sosSends() const { return _sos_sends; }
  bool sosHeardIn(bool dm, uint8_t chan) const { return _sos_active && (dm || chan == _sos_chan); }
  void sosAcked(const char* by);       // someone acknowledged our SOS: stop the beacon
  bool sosEnded() const { return _sos_ended; }    // stopped, "I am OK" not sent or dismissed
  const char* sosEndWhy() const { return _sos_end_why; }
  bool sosEndDrill() const { return _sos_end_drill; }
  void sosSendOk();                    // "I am OK" (MECP B03) / "drill over" to the beacon channel
  void sosDismissEnd() { _sos_ended = false; _dirty = true; }
  bool sosAtPin() const { return _sos_pin; }
  const char* sosLabel() const { return _sos_label; }
  int  sosChannel() const { return _sos_chan; }
  void sosPinPos(double& lat, double& lon) const { lat = _sos_lat; lon = _sos_lon; }
  void fmtPinSOS(char* out, size_t n, const char* label, double lat, double lon) const;

  // Quick panel (#19): one screen of toggles. Opened with a swipe down from
  // the top edge, or QUICK_PANEL_KEY (UITask.cpp).
  void toggleQuickPanel();             // open it, or close it if it's showing
  // Bluetooth companion (phone app link). MeshCore can stop and restart the BLE
  // service at runtime; the choice is kept in /bluetooth.cfg (on by default).
  bool bluetoothOn() const;
  bool bluetoothLinked() const;        // a phone app is connected
  void setBluetooth(bool on);          // applies now and saves

  // WiFi + connectivity (T-Deck Plus: built-in GPS, WiFi on the ESP32-S3)
  void loadWifi();
  void saveWifi();
  void wifiConnect();                  // connect using stored SSID/pass
  void wifiOff();
  int  wifiState() const;              // 0 off, 1 connecting, 2 connected
  char* wifiSsid() { return _wifi_ssid; }
  char* wifiPass() { return _wifi_pass; }
  // ---- GPS state (GPS Info screen, status bar, home screen) ----
  // A manual position is written into the same sensors->node_lat/lon that GPS
  // updates, so "a position is set" does NOT mean "GPS has a fix". These read
  // the location provider itself.
  enum GpsState : uint8_t { GPS_OFF = 0, GPS_NO_MODULE, GPS_SEARCHING, GPS_FIX, GPS_LOST };
  GpsState gpsState() const;
  bool  gpsFix() const { return gpsState() == GPS_FIX; }   // live satellite fix only
  uint32_t gpsLastFixMs() const { return _gps_fix_ms; }   // millis() of last valid fix, 0 = never
  bool  hasManualPos() const { return set.man_lat != 0 || set.man_lon != 0; }
  void  setManualPos(double lat, double lon);   // saves; applied now unless GPS has a live fix
  void  clearManualPos();

  // ---- map hand-off (GPS Info -> Map / NewMaps) ----
  enum MapReq : uint8_t { MAPREQ_NONE = 0, MAPREQ_CENTER, MAPREQ_PICK, MAPREQ_GOTO };
  void  openMap(MapReq req);                     // back to the map we came from, or the last map used
  void  openMapAt(double lat, double lon);       // same, centred on a point (MAPREQ_GOTO)
  MapReq takeMapRequest() { MapReq r = _map_req; _map_req = MAPREQ_NONE; return r; }
  void  mapGotoPoint(double& lat, double& lon) const { lat = _map_goto_lat; lon = _map_goto_lon; }

  // ---- map pins (Map / NewMaps -> Pins screen) ----
  void  dropPin(double lat, double lon);         // open the "new pin" editor for this spot
  void  openPin(int idx);                        // open one pin's actions
  void  noteMapScreen(ScreenId id) { _last_map = id; }
  const char* downloadMapPack(const char* name);   // fetch a .mdm over WiFi to SD; nullptr = ok
  const char* mapHostCheck(const char* what);   // nullptr if the map server's name resolves
  const char* mapHttpFail(const char* what, int code, WiFiClientSecure* tls = nullptr, uint32_t ms = 0);   // readable reason + Terminal log
  int mapGet(HTTPClient& http, WiFiClientSecure& client, const char* url, uint32_t& ms);   // GET, 15 s to connect, one retry
  const char* downloadMapIndex(char* buf, size_t sz, int& outlen);  // fetch maps/index.txt over WiFi
  const char* prepareSD();                          // create /meshdeck-maps on the SD card

  // chat actions
  bool sendDM(const uint8_t* pub_prefix, const char* text);       // to contact by 6-byte prefix
  bool sendChannel(uint8_t channel_idx, const char* text);
  void openThread(int thread_idx);                                // jumps to chat screen
  // delivery status (DeliveryTrack.cpp): live detail for recent sends, or nullptr
  DTEntry* delivery(const DeckMsg* m) { return dtrack.find(m); }
  bool deleteChatThread(int idx) {            // Chat > Delete this chat
    DeckThread* t = store.thread(idx);
    if (!t) return false;
    dtrack.threadRemoved(t, store.numThreads());
    reacts.dropThread(t);
    return store.removeThread(idx);
  }
  // emoji reactions (Reactions.h, saved in /meshdeck_react.bin)
  Reactions reacts;
  bool threadIsRoom(const DeckThread* t);
  // React to message msg_idx of t with emoji (bitmap index, Emoji.h): sends the
  // MeshCore One reaction text and shows it as a chip. Not for room servers.
  bool sendReaction(DeckThread* t, int msg_idx, int emoji_idx);
  bool deliveryLive(const DeckThread* t) { return dtrack.live(t); }
  bool resendDM(DeckThread* t, DeckMsg* m);                       // a Not delivered DM, in place
  // automatic DM retries after no ACK: 0 = off (default), up to DM_RETRIES_MAX
  static constexpr uint8_t DM_RETRIES_MAX = 3;
  uint8_t dmRetries() const { return _dm_retries; }
  void setDmRetries(uint8_t n);                                   // saved to /dmretry.cfg

  // channels (mesh slot indices; empty slots have blank name + zero secret)
  int  channelCount();                                            // occupied slots only
  int  channelSlotAt(int list_idx);                               // list row -> mesh index (-1)
  bool channelNameAt(int mesh_idx, char* out, size_t sz);
  bool channelKeyBase64(int mesh_idx, char* out, size_t sz);      // 16- or 32-byte secret as b64
  bool channelKeyHex(int mesh_idx, char* out, size_t sz);         // secret as lowercase hex
  // Official: meshcore://channel/add?name=...&secret=<hex>
  bool channelShareUrl(int mesh_idx, char* out, size_t sz);
  bool channelIsPublic(int mesh_idx);                             // default MeshCore Public PSK
  int  findChannelBySecret(const uint8_t* secret, int seclen);    // mesh idx or -1
  void openChannel(int channel_idx);                              // open that channel's chat thread
  // psk_base64 empty: hashtag (#name -> sha256) or random private key.
  // Returns mesh slot index, or -1 on failure.
  int addChannelNamed(const char* name, const char* psk_base64);
  // Join from official share (raw secret bytes). -1 fail; existing slot if already joined.
  int addChannelFromSecret(const char* name, const uint8_t* secret, int seclen);
  bool renameChannel(int mesh_idx, const char* name);
  bool rekeyChannel(int mesh_idx, const char* psk_base64);        // empty = new random key
  bool removeChannel(int mesh_idx);                               // clear slot (companion-compatible)
  // title: status bar text on the QR screen (nullptr = "QR link")
  void openQR(const char* url, const char* title = nullptr);

  // mute / block (roadmap #6, persisted in /mute.cfg)
  MuteList mutes;
  uint32_t channelMuteKey(int mesh_idx);          // 0 = no such channel
  bool channelMuted(int mesh_idx);
  void setChannelMuted(int mesh_idx, bool on);    // toasts the result
  bool threadMuted(DeckThread* t);                // muted channel thread
  bool contactBlocked(const uint8_t* pub6) const { return mutes.isBlocked(pub6, 6); }
  void setContactBlocked(const ContactInfo& c, bool on);  // toasts the result
  int  unreadBadgeCount();                        // unread, not counting muted channels
  int  pendingThread() const { return _pending_thread; }
  void clearPendingThread() { _pending_thread = -1; }
  const char* qrUrl() const { return _qr_url; }
  const char* qrTitle() const { return _qr_title; }
  // contacts extras: nicknames, list sort/filter, clean-up (/ctprefs.cfg)
  ContactPrefs cprefs;
  // Official: meshcore://contact/add?name=...&public_key=<hex>&type=<n>
  bool contactShareUrl(const uint8_t* pub_key, const char* name, uint8_t type, char* out, size_t sz);
  // A chat thread's name as shown: the contact's nickname if it has one
  const char* threadTitle(const DeckThread* t) const;

  // terminal
  void termLog(uint16_t color, const char* fmt, ...);
  TermLine* termLine(int i);           // 0 oldest
  int termCount() const { return _term_count; }
  void termClear() { _term_count = 0; _term_head = 0; }

  // last heard
  int heardCount() const { return _heard_count; }
  const HeardEntry* heardAt(int i) const;   // 0 = newest

  // noise
  const int8_t* noiseRing(int& head) const { head = _noise_head; return _noise; }
  int lastNoise() const { return _last_noise; }
  // channel activity ring: cur = bucket of the running minute, count = valid
  // buckets (incl. cur, max CHAN_MINUTES), cur_ms = time spent in the running minute
  const ChanMinute* chanRing(int& cur, int& count, uint32_t& cur_ms) const {
    cur = _chan_cur; count = _chan_count;
    cur_ms = _chan_count ? millis() - _chan_start : 0;
    return _chan;
  }
  float lastRxRssi() const { return _last_rx_rssi; }
  float lastRxSnr() const { return _last_rx_snr; }
  uint32_t lastRxMillis() const { return _last_rx_millis; }

  // trace / voice (contact-oriented actions)
  bool startTrace(const ContactInfo& target);
  bool startVoiceCall(const ContactInfo& to);   // Contacts -> Call... (beta PTT)
  // The speaker belongs to voice (beta): on the Voice screen, in or ringing a
  // call, or voice heard in the last few seconds. No notification sounds then.
  bool voiceBusy();
  void openTelemetry(const ContactInfo& c);      // Contacts -> Telemetry (sends a request)
  TraceResult trace;

  // repeater console (CLI responses from repeaters)
  // Local/system line for the open repeater console (from usually ">")
  void repLog(const char* from, const char* text);
  // Remote room/repeater line - only appears if console is open for that peer
  void repLogFrom(const ContactInfo& from, const char* text);

  // status helpers
  int batteryPercent() const;          // 0..100, -1 unknown (held while charging)
  bool batteryCharging() const;        // USB power detected
  int meshBars() const;                // 0..4 based on recent heard + snr
  bool ownPos(double& lat, double& lon) const;
  uint32_t epochNow() const;
  uint32_t localEpoch() const;                    // epochNow() + timezone offset
  int32_t utcOffsetAt(uint32_t utc) const;   // time zone offset (seconds) in force at that UTC time
  uint32_t toLocal(uint32_t utc) const;      // UTC epoch -> local wall-clock epoch
  void fmtClock(char* out, size_t sz) const;      // "14:05" (local)
  void fmtAgo(char* out, size_t sz, uint32_t epoch_then) const;
  // Contact out_path as "1a > 14 > 2b" (or "flood" / "direct")
  void fmtContactPath(char* out, size_t sz, const ContactInfo& ct) const;
  // One hop of a route: "a3  HillTop" when exactly one contact's key starts
  // with that hash, "a3  (2 matches)" when several do, else just "a3".
  void fmtRouteHop(char* out, size_t sz, const uint8_t* hash, uint8_t hash_size);
  void drawStatusBar(const char* title);

  // lock screen (roadmap #7): drawn over the current screen and given all input
  // while it shows; see LockScreen.h. Settings uses lock() for its rows.
  LockScreen* lock() { return _lock; }
  bool lockNow();                      // Home '0': lock now; false if the lock is off
  bool lockShowing() const;            // the lock is covering the current screen

  // number/symbol entry layer (works regardless of the keyboard chip's alt key)
  // Trackball in a text field (up = 123, down = letters). Switched on this way,
  // the layer ends with the field; Alt+C turns it on until Alt+C again.
  void toggleSym() { _sym_shift = !_sym_shift; _sym_field = _sym_shift; _dirty = true; }
  void symOff() { _sym_shift = false; _sym_field = false; _dirty = true; }
  bool symShift() const { return _sym_shift; }
  void drawSymBadge(int x, int y);   // "123" chip (21x12) while the layer is on

  // remote screen: mirror the display to a browser over WiFi and accept input
  void startRemoteScreen();
  void stopRemoteScreen();
  void remoteScreenPoll();      // sends the current frame a slice at a time (WebScreen.cpp)
  bool remoteScreenOn() const { return _remote_on; }
  void setRemoteScreenKept(bool on);       // WiFi > Remote screen: on stays on across restarts
  static bool loadBluetoothOn();      // /bluetooth.cfg (read at boot by main.cpp too)
  const char* remoteScreenURL();
  // input injected by the web client (consumed in dispatchInput)
  volatile uint8_t _inj_key = 0;
  uint8_t _dim_level = 0;          // last backlight level set by always-on-clock dimming (#1)
  volatile int     _inj_nav = 0;
  volatile bool    _inj_tap = false;
  volatile int16_t _inj_x = 0, _inj_y = 0;

  ContactInfo* contactByPrefix(const uint8_t* prefix6);

  // used by LastHeardScreen "Save contact"
  ContactInfo* findRecentContact(const uint8_t* prefix6);
  void rememberRecentContact(const ContactInfo& c);


private:
  void dispatchInput();
  bool quickSwipe(const TouchEvent& te);   // swipe down from the top edge -> Quick panel
  void drawAll();
  void notifyPopupDraw();
  void checkDim();

  Screen* _screens[SCR_COUNT];
  LockScreen* _lock = nullptr;
  ScreenId _cur = SCR_HOME;
  ScreenId _stack[8];
  int _stack_len = 0;
  bool _dirty = true;
  bool _booted = false;
  uint32_t _last_tick = 0;
  uint32_t _last_noise_sample = 0;
  uint32_t _last_settings_refresh = 0;
  uint32_t _last_select_ms = 0;     // for double-click-to-back detection

  // toast/notify popup
  char _toast[64];
  uint16_t _toast_color = C_ACCENT;
  uint32_t _toast_until = 0;

  // room/repeater saved logins
  RoomCred _room_creds[ROOM_CRED_MAX];
  int      _room_cred_n = 0;
  // Per-cred session flag: already successfully logged in this boot (not persisted)
  uint8_t  _room_session_ok[ROOM_CRED_MAX] = {0};
  // Per-cred auto-login TX attempts this boot (not persisted)
  uint8_t  _room_auto_tries[ROOM_CRED_MAX] = {0};
  uint8_t  _auto_login_wait_rounds = 0;  // contact-not-found reschedule budget
  uint8_t  _login_pending_prefix[6] = {0};
  char     _login_pending_pwd[16] = {0};
  bool     _login_pending_auto = true;   // save auto_login flag if this attempt succeeds
  bool     _login_pending_from_auto = false;  // true if boot auto-login started this attempt
  bool     _login_pending_valid = false;
  uint32_t _login_pending_ms = 0;  // millis when pending started (timeout stuck logins)
  uint32_t _auto_login_at = 0;   // millis when to run next auto-login (0 = idle)
  static constexpr uint32_t LOGIN_PENDING_TIMEOUT_MS = 20000;

  // Room backlog sync guard (half-duplex: TX mid-push drops server ACKs)
  static constexpr uint32_t ROOM_SYNC_MIN_MS   = 3000;   // min block after login
  static constexpr uint32_t ROOM_SYNC_QUIET_MS = 5000;   // no posts for this long
  static constexpr uint32_t ROOM_SYNC_MAX_MS   = 60000;  // hard cap
  static constexpr int      ROOM_SYNC_SLOTS    = 4;
  struct RoomSync {
    uint8_t  prefix[6];
    uint32_t login_ms;
    uint32_t last_rx_ms;
    bool     active;
  };
  RoomSync _room_sync[ROOM_SYNC_SLOTS] = {};

  int  roomCredIndex(const uint8_t* prefix6) const;
  void markRoomSessionOk(const uint8_t* prefix6);
  bool roomNeedsAutoLogin(int idx) const;
  void clearLoginPending(const char* why);
  void beginRoomSync(const uint8_t* prefix6);
  void noteRoomSyncRx(const uint8_t* prefix6);
  void endRoomSync(const uint8_t* prefix6, const char* why);
  int  roomSyncIndex(const uint8_t* prefix6) const;

  // pending nav
  int _pending_thread = -1;
  char _qr_url[256];               // a contact share URL is up to ~210 chars
  char _qr_title[32];

  // terminal ring
  TermLine* _term = nullptr;
  int _term_count = 0, _term_head = 0;

  // heard ring
  HeardEntry _heard[HEARD_MAX];
  int _heard_count = 0, _heard_head = 0;

  // recent full contacts seen via advert (so Last Heard -> Save works with auto-add off)
  static const int RECENT_CONTACTS = 16;
  ContactInfo _recent_ct[RECENT_CONTACTS];
  int _recent_ct_count = 0;
  int _recent_ct_head = 0;


  // noise ring
  int8_t _noise[NOISE_SAMPLES];
  int _noise_head = 0;
  int _last_noise = -120;
  // channel activity (Noise screen 10 min / 1 h views)
  ChanMinute _chan[CHAN_MINUTES];
  int _chan_cur = 0;
  int _chan_count = 0;               // 0 = not started yet
  uint32_t _chan_start = 0;          // millis() when the running minute began
  unsigned long _chan_tx_last = 0;   // mesh->getTotalAirTime() at last sample
  void chanSample(int noise_dbm);
  float _last_rx_rssi = -130, _last_rx_snr = 0;
  uint32_t _last_rx_millis = 0;
  uint32_t _rx_count = 0;            // total raw packets received (diagnostics)

  // auto-advert + SOS beacon
  uint32_t _last_auto_adv = 0;
  double   _adv_last_lat = 0, _adv_last_lon = 0;   // last move-advert position (#10)
  uint32_t _adv_move_ms = 0;                       // time of last move-triggered advert (#10)
  uint8_t  _cpu_mhz = 240;          // current CPU clock, for the power saver (#14)
  bool _sos_active = false;
  uint32_t _sos_last = 0;
  bool _sos_pin = false;                           // anchored to a pin (else own position)
  double _sos_lat = 0, _sos_lon = 0;
  char _sos_label[WP_NAME_MAX + 1] = "";
  int  _sos_chan = 0;                              // mesh channel index (0 = Public)
  bool _sos_drill = false;                         // practice beacon (#5)
  bool _sos_mecp = false;                          // MECP format, fixed when started
  uint16_t _sos_sends = 0;                         // beacons sent so far
  bool _sos_ended = false;                         // stopped; offer "I am OK" (SOS screen)
  char _sos_end_why[40] = "";                      // "Acknowledged by Sam" / "Stopped after 10 sends"
  int  _sos_end_chan = 0;
  bool _sos_end_drill = false, _sos_end_mecp = false;
  void stopSOS(const char* why);

  // GPS fix tracking + map hand-off
  uint32_t _gps_fix_ms = 0;                        // millis() of last valid fix (0 = never)
  double   _gps_fix_lat = 0, _gps_fix_lon = 0;     // position at that fix
  MapReq   _map_req = MAPREQ_NONE;
  double   _map_goto_lat = 0, _map_goto_lon = 0;   // MAPREQ_GOTO target
  ScreenId _last_map = SCR_MAP;

  // WiFi
  char _wifi_ssid[33] = "";
  char _wifi_pass[65] = "";
  bool _wifi_want = false;
  bool _remote_want = false;          // Remote screen kept on: restarts whenever WiFi connects (/wifi.cfg line 4)

  // number/symbol layer state (see dispatchInput)
  bool _sym_shift = false;
  bool _sym_field = false;          // the layer came from a text field's trackball
  int16_t _sym_badge_x = -1;        // status bar "123" badge (tap = letters), -1 = not shown

  // NTP clock sync over WiFi
  bool _ntp_started = false;
  bool _ntp_done = false;
  uint32_t _ntp_last_try = 0;

  // remote screen web server
  WebServer* _web = nullptr;
  bool _remote_on = false;
  char _remote_url[40] = "";

  // route of the packet being delivered to onContactMsg / onChannelMsg
  bool    _rx_route_ok = false;
  bool    _rx_route_flood = false;
  uint8_t _rx_route_len = 0;
  uint8_t _rx_route[MD_ROUTE_BYTES];
  void    attachRxRoute(DeckThread* t, DeckMsg* m);
  // incoming text that is a reaction: 1 = shown as a chip (or a repeat), 0 = not
  // a reaction, -1 = its message isn't here (fb = text to show as a line instead)
  // who: the reacting node (key for repeats), shown: its name for the popup
  int takeReaction(DeckThread* t, const char* body, const char* who, const char* shown, bool room,
                   bool quiet, char* fb, size_t fb_sz);

  // delivery status of our sends (DeliveryTrack.cpp)
  DeliveryTrack dtrack;
  void trackSent(DeckThread* t, DeckMsg* m, uint32_t pkt_ts, uint32_t ack,
                 uint32_t timeout_ms, uint8_t route);
  void deliveryTick();
  bool retryDM(DTEntry* e);
  uint8_t _dm_retries = 0;
  void loadDmRetries();
  uint32_t _voice_rx_ms = 0;           // last voice packet heard (beta), for voiceBusy()

  // serial terminal input
  char _ser_line[96];
  int _ser_len = 0;
};

// text helpers (implemented in UITask.cpp, used by screens)
// The screen canvas (DeckCanvas, Emoji.h) draws UTF-8: emoji as colour bitmaps,
// accented letters folded to ASCII, anything else as a placeholder box. UI
// labels in the source should still be plain ASCII.
int drawRichText(GFXcanvas16& cv, int x, int y, int max_w, const char* text,
                 uint16_t color, int text_size);   // returns height used; handles wrap + emoji
int measureRichTextHeight(GFXcanvas16& cv, int max_w, const char* text, int text_size);
// Copy src -> dst, keep printable ASCII (0x20-0x7E), fold accented letters,
// replace others with '?', then ellipsize. (Emo::fit keeps UTF-8 + emoji.)
void ellipsize(char* dst, size_t dst_sz, const char* src);
// In-place: keep only printable ASCII; accented letters fold (e-acute -> e),
// other multi-byte UTF-8 -> single '?'.
void sanitizeAscii(char* s);
