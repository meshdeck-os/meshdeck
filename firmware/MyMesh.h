#pragma once

#include <Arduino.h>
#include <Mesh.h>
#include "AbstractUITask.h"

/*------------ Frame Protocol --------------*/
#define FIRMWARE_VER_CODE 13

#ifndef FIRMWARE_BUILD_DATE
#define FIRMWARE_BUILD_DATE "6 Jun 2026"
#endif

#ifndef FIRMWARE_VERSION
#define FIRMWARE_VERSION "v1.16.0"
#endif

#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
#include <InternalFileSystem.h>
#elif defined(RP2040_PLATFORM)
#include <LittleFS.h>
#elif defined(ESP32)
#include <SPIFFS.h>
#endif

#include "DataStore.h"
#include "NodePrefs.h"

#include <RTClib.h>
#include <helpers/ArduinoHelpers.h>
#include <helpers/BaseSerialInterface.h>
#include <helpers/IdentityStore.h>
#include <helpers/SimpleMeshTables.h>
#include <helpers/StaticPoolPacketManager.h>
#include <target.h>

/* ---------------------------------- CONFIGURATION ------------------------------------- */

#ifndef LORA_FREQ
#define LORA_FREQ 915.0
#endif
#ifndef LORA_BW
#define LORA_BW 250
#endif
#ifndef LORA_SF
#define LORA_SF 10
#endif
#ifndef LORA_CR
#define LORA_CR 5
#endif
#ifndef LORA_TX_POWER
#define LORA_TX_POWER 20
#endif
#ifndef MAX_LORA_TX_POWER
#define MAX_LORA_TX_POWER LORA_TX_POWER
#endif

#ifndef MAX_CONTACTS
#define MAX_CONTACTS 100
#endif

#ifndef OFFLINE_QUEUE_SIZE
#define OFFLINE_QUEUE_SIZE 16
#endif

#ifndef BLE_NAME_PREFIX
#define BLE_NAME_PREFIX "MeshCore-"
#endif

#include <helpers/BaseChatMesh.h>
#include <helpers/TransportKeyStore.h>

/* -------------------------------------------------------------------------------------- */

#define REQ_TYPE_GET_STATUS             0x01 // same as _GET_STATS
#define REQ_TYPE_KEEP_ALIVE             0x02
#define REQ_TYPE_GET_TELEMETRY_DATA     0x03
#define REQ_TYPE_VOICE_CODEC2        0xC2

#define DATA_TYPE_VOICE_CODEC2_700  0xC270


struct AdvertPath {
  uint8_t pubkey_prefix[7];
  uint8_t path_len;
  char    name[32];
  uint32_t recv_timestamp;
  uint8_t path[MAX_PATH_SIZE];
};

class MyMesh : public BaseChatMesh, public DataStoreHost {
public:
  MyMesh(mesh::Radio &radio, mesh::RNG &rng, mesh::RTCClock &rtc, SimpleMeshTables &tables, DataStore& store, AbstractUITask* ui=NULL);

  void begin(bool has_display);
  void startInterface(BaseSerialInterface &serial);

  const char *getNodeName();
  NodePrefs *getNodePrefs();
  uint32_t getBLEPin();

  void loop();
  void handleCmdFrame(size_t len);
  bool advert();
  void enterCLIRescue();

  int  getRecentlyHeard(AdvertPath dest[], int max_num);

  // ---- MeshDeck additions ----
  void registerExpectedAck(uint32_t expected_ack, ContactInfo* contact);
  // hashes: path_len bytes of 1-byte (flags 0) or 2-byte (flags 1) hop hashes
  uint32_t sendTracePath(const uint8_t* path, uint8_t path_len, uint8_t flags = 0);   // returns tag (0 on fail)
  // Route to a contact: its stored out_path, or else the reverse of the path
  // its last advert took to us. path_len is encoded (hash size + count).
  bool getRouteTo(const ContactInfo& c, uint8_t* path, uint8_t& path_len);
  int getNoiseFloorNow() const;
  float getLastRSSI() const;
  float getLastSNR() const;
  bool advertFlood();
  void applyRadioPrefs();   // push _prefs radio params to the radio driver
  // Voice is short-range by design: direct path only, max 1 hop (own repeater).
  // Never flood-forwards multi-hop via the wider mesh.
  static constexpr uint8_t VOICE_MAX_HOPS = 1;
  // Hop count from ContactInfo.out_path_len (0xFF = unknown / no path yet).
  static uint8_t voiceHopCount(uint8_t out_path_len);
  // true if contact is call-eligible (known path with hops <= VOICE_MAX_HOPS,
  // or unknown path → will be forced to zero-hop).
  bool canVoiceCallContact(const ContactInfo& to) const;
  // out_tag: optional; filled with MeshCore request tag used for ACK matching.
  // is_retx: skip media ACK-slot registration (caller updates the existing slot).
  bool sendVoiceToContact(const ContactInfo& to, const uint8_t* data, size_t len,
                        bool eos, bool is_retx = false, uint32_t* out_tag = nullptr);
  bool sendVoiceToChannel(const mesh::GroupChannel& ch, const uint8_t* data, size_t len, bool eos);
#ifdef MESHDECK_BETA
  // Voice self-test: MeshCore's own time-on-air estimate (ms) for a raw packet
  // of raw_len bytes at the radio's current SF/BW/CR/preamble.
  uint32_t estAirtimeMs(int raw_len) { return _radio ? _radio->getEstAirtimeFor(raw_len) : 0; }
#endif

  // Room/repeater login: sendLogin + track pending so UI gets onLoginResult
  int loginWithPassword(const ContactInfo& recipient, const char* password,
                        uint32_t& est_timeout);
  // Drop in-flight mesh login so a different peer can be attempted (manual preempt)
  void clearPendingLogin() { pending_login = 0; }
  bool hasPendingLogin() const { return pending_login != 0; }
  // Public wrappers (BaseChatMesh marks these protected)
  bool isLoggedInto(const uint8_t* pub_key) { return hasConnectionTo(pub_key); }
  // Repeater scan: one zero-hop discover request; every repeater in direct
  // range answers with its key and how well it heard us. Returns the tag the
  // replies carry, or 0 if no packet could be made.
  uint32_t sendRepeaterScan();
  void endServerSession(const uint8_t* pub_key) { stopConnection(pub_key); }
  // Complete a pending login (OK/FAIL). Safe no-op if not pending for this peer.
  void completePendingLogin(const ContactInfo& contact, bool ok);
  // Ensure keep-alive connection slot exists (e.g. after room history without RESPONSE).
  void ensureServerSession(const ContactInfo& contact);
  // Zero sync_since and persist so next login re-requests full room backlog
  bool resetRoomSyncSince(ContactInfo& contact);
  // Telemetry request made on the device (Contacts -> Telemetry). The reply is
  // delivered to AbstractUITask::onTelemetryResponse(); it is tracked apart
  // from the phone app's pending_telemetry so neither cancels the other.
  // Returns the request tag, or 0 if it could not be sent.
  uint32_t sendTelemetryRequest(const ContactInfo& to, uint32_t& est_timeout, bool& flood);
  // Repeater admin screen: send a request (status, neighbours) to a server we
  // are logged in to. Returns the tag its reply carries (0 = not sent); the
  // reply goes to the UI's onAdminResponse(). A few can be in flight at once.
  uint32_t sendAdminRequest(const ContactInfo& to, const uint8_t* req, uint8_t len, uint32_t& est_timeout);
  // What the last OK login reply from this server said: its clock, and when
  // we got it (our clock), and whether we are admin (1), guest (0) or the
  // reply didn't say (-1). false if no reply seen this boot.
  bool getLoginInfo(const uint8_t* prefix6, uint32_t& their_clock, uint32_t& our_clock, int8_t& is_admin) const;
  // Packet hash of the text message (DM or channel) we just flooded, if one
  // went out since the last call. Repeats of it come back via onOwnFloodEcho.
  bool takeOwnTextFlood(uint8_t* hash_out);


protected:
  float getAirtimeBudgetFactor() const override;
  int getInterferenceThreshold() const override;
  int calcRxDelay(float score, uint32_t air_time) const override;
  uint32_t getRetransmitDelay(const mesh::Packet *packet) override;
  uint32_t getDirectRetransmitDelay(const mesh::Packet *packet) override;
  uint8_t getExtraAckTransmitCount() const override;
  bool filterRecvFloodPacket(mesh::Packet* packet) override;
  bool allowPacketForward(const mesh::Packet* packet) override;
  void sendFloodScoped(const TransportKey& scope, mesh::Packet* pkt, uint32_t delay_millis);
  void sendFloodScoped(const ContactInfo& recipient, mesh::Packet* pkt, uint32_t delay_millis=0) override;
  void sendFloodScoped(const mesh::GroupChannel& channel, mesh::Packet* pkt, uint32_t delay_millis=0) override;

  void logRxRaw(float snr, float rssi, const uint8_t raw[], int len) override;
  void logRx(mesh::Packet* pkt, int len, float score) override;
  bool isAutoAddEnabled() const override;
  bool shouldAutoAddContactType(uint8_t type) const override;
  bool shouldOverwriteWhenFull() const override;
  uint8_t getAutoAddMaxHops() const override;
  void onContactsFull() override;
  void onContactOverwrite(const uint8_t* pub_key) override;
  bool onContactPathRecv(ContactInfo& from, uint8_t* in_path, uint8_t in_path_len, uint8_t* out_path, uint8_t out_path_len, uint8_t extra_type, uint8_t* extra, uint8_t extra_len) override;
  void onDiscoveredContact(ContactInfo &contact, bool is_new, uint8_t path_len, const uint8_t* path) override;
  void onContactPathUpdated(const ContactInfo &contact) override;
  ContactInfo* processAck(const uint8_t *data) override;
  void queueMessage(const ContactInfo &from, uint8_t txt_type, mesh::Packet *pkt, uint32_t sender_timestamp,
                    const uint8_t *extra, int extra_len, const char *text);

  void onMessageRecv(const ContactInfo &from, mesh::Packet *pkt, uint32_t sender_timestamp,
                     const char *text) override;
  void onCommandDataRecv(const ContactInfo &from, mesh::Packet *pkt, uint32_t sender_timestamp,
                         const char *text) override;
  void onSignedMessageRecv(const ContactInfo &from, mesh::Packet *pkt, uint32_t sender_timestamp,
                           const uint8_t *sender_prefix, const char *text) override;
  void onChannelMessageRecv(const mesh::GroupChannel &channel, mesh::Packet *pkt, uint32_t timestamp,
                            const char *text) override;
  void onChannelDataRecv(const mesh::GroupChannel &channel, mesh::Packet *pkt, uint16_t data_type,
                         const uint8_t *data, size_t data_len) override;

  uint8_t onContactRequest(const ContactInfo &contact, uint32_t sender_timestamp, const uint8_t *data,
                           uint8_t len, uint8_t *reply) override;
  void onContactResponse(const ContactInfo &contact, const uint8_t *data, uint8_t len) override;
  void onControlDataRecv(mesh::Packet *packet) override;
  void onRawDataRecv(mesh::Packet *packet) override;
  void onTraceRecv(mesh::Packet *packet, uint32_t tag, uint32_t auth_code, uint8_t flags,
                   const uint8_t *path_snrs, const uint8_t *path_hashes, uint8_t path_len) override;

  uint32_t calcFloodTimeoutMillisFor(uint32_t pkt_airtime_millis) const override;
  uint32_t calcDirectTimeoutMillisFor(uint32_t pkt_airtime_millis, uint8_t path_len) const override;
  void onSendTimeout() override;

  // DataStoreHost methods
  bool onContactLoaded(const ContactInfo& contact) override { return addContact(contact); }
  bool getContactForSave(uint32_t idx, ContactInfo& contact) override { return getContactByIdx(idx, contact); }
  bool onChannelLoaded(uint8_t channel_idx, const ChannelDetails& ch) override { return setChannel(channel_idx, ch); }
  bool getChannelForSave(uint8_t channel_idx, ChannelDetails& ch) override { return getChannel(channel_idx, ch); }

  void clearPendingReqs() {
    pending_login = pending_status = pending_telemetry = pending_discovery = pending_req = 0;
  }

public:
  void savePrefs() { _store->savePrefs(_prefs, sensors.node_lat, sensors.node_lon); }
  void saveChannels() { _store->saveChannels(this); }   // persist group channels (used by the Channels UI)
  // helpers, short-cuts
  void saveContacts();

#if ENV_INCLUDE_GPS == 1
  void applyGpsPrefs() {
    sensors.setSettingValue("gps", _prefs.gps_enabled ? "1" : "0");
    if (_prefs.gps_interval > 0) {
      // Power-save mode (interval >= GPS_CYCLE_MIN_SECS): the UI wakes and
      // sleeps the module itself, so read it promptly while it is awake.
      uint32_t iv = _prefs.gps_interval >= GPS_CYCLE_MIN_SECS ? 5 : _prefs.gps_interval;
      char interval_str[12];  // Max: 24 hours = 86400 seconds (5 digits + null)
      sprintf(interval_str, "%u", iv);
      sensors.setSettingValue("gps_interval", interval_str);
    }
  }
#endif

  // To check if there is pending work
  bool hasPendingWork() const;

private:
  void writeOKFrame();
  void writeErrFrame(uint8_t err_code);
  void writeDisabledFrame();
  void writeContactRespFrame(uint8_t code, const ContactInfo &contact);
  void updateContactFromFrame(ContactInfo &contact, uint32_t& last_mod, const uint8_t *frame, int len);
  void addToOfflineQueue(const uint8_t frame[], int len);
  int getFromOfflineQueue(uint8_t frame[]);
  int getBlobByKey(const uint8_t key[], int key_len, uint8_t dest_buf[]) override { 
    return _store->getBlobByKey(key, key_len, dest_buf);
  }
  bool putBlobByKey(const uint8_t key[], int key_len, const uint8_t src_buf[], int len) override {
    return _store->putBlobByKey(key, key_len, src_buf, len);
  }

  void checkCLIRescueCmd();
  void checkSerialInterface();
  bool isValidClientRepeatFreq(uint32_t f) const;

  DataStore* _store;
  NodePrefs _prefs;
  uint32_t pending_login;
  uint32_t pending_status;
  uint32_t pending_telemetry, pending_discovery;   // pending _TELEMETRY_REQ
  uint32_t pending_req;   // pending _BINARY_REQ
  uint32_t ui_pending_telemetry = 0;   // telemetry request sent from the device UI
  // Repeater admin requests in flight (matched by tag + key prefix)
  struct AdminReq { uint32_t tag; uint8_t prefix[4]; };
  AdminReq admin_reqs[4];
  uint8_t next_admin_req;
  // Last OK login reply per server (repeater admin screen: clock, role)
  struct LoginInfo { uint8_t prefix[6]; uint32_t their_clock, our_clock; int8_t is_admin; };
  LoginInfo login_info[4];
  uint8_t next_login_info;
  void noteLoginInfo(const ContactInfo& contact, uint32_t their_clock, int8_t is_admin);
  BaseSerialInterface *_serial;
  AbstractUITask* _ui;

  ContactsIterator _iter;
  uint32_t _iter_filter_since;
  uint32_t _most_recent_lastmod;
  uint32_t _active_ble_pin;
  bool _iter_started;
  bool _cli_rescue;
  bool send_unscoped;   // force un-scoped flood (instead of using send_scope)
  char cli_command[80];
  uint8_t app_target_ver;
  uint8_t *sign_data;
  uint32_t sign_data_len;
  unsigned long dirty_contacts_expiry;

  TransportKey send_scope;

  uint8_t cmd_frame[MAX_FRAME_SIZE + 1];
  uint8_t out_frame[MAX_FRAME_SIZE + 1];
  CayenneLPP telemetry;

  struct Frame {
    uint8_t len;
    uint8_t buf[MAX_FRAME_SIZE];

    bool isChannelMsg() const;
  };
  int offline_queue_len;
  Frame offline_queue[OFFLINE_QUEUE_SIZE];

  struct AckTableEntry {
    unsigned long msg_sent;
    uint32_t ack;
    ContactInfo* contact;
  };
  // MeshDeck: our own flood text packets, for "heard xN" (see filterRecvFloodPacket)
  void noteOwnFlood(const mesh::Packet* pkt);
  uint8_t _own_flood_hash[MAX_HASH_SIZE] = {0};
  bool _own_flood_new = false;
  unsigned long _echo_watch_until = 0;

  #define EXPECTED_ACK_TABLE_SIZE 8
  AckTableEntry expected_ack_table[EXPECTED_ACK_TABLE_SIZE]; // circular table
  int next_ack_idx;

  #define ADVERT_PATH_TABLE_SIZE   16
  AdvertPath advert_paths[ADVERT_PATH_TABLE_SIZE]; // circular table
};

extern MyMesh the_mesh;
