#pragma once

#include <MeshCore.h>
#include <helpers/BaseSerialInterface.h>
#include <helpers/ContactInfo.h>
#include <Arduino.h>

#include "NodePrefs.h"

enum class UIEventType {
    none,
    contactMessage,
    channelMessage,
    roomMessage,
    newContactMessage,
    ack
};

/*
 * MeshDeck: extended UI hook interface.
 * The base methods match the stock companion_radio AbstractUITask so MyMesh.cpp
 * only needs light touch-ups; the on*() hooks below deliver the rich event data
 * that the standalone MeshDeck UI needs (full message routing, signal info,
 * trace results, raw RX activity for the noise/terminal screens, etc).
 */
class AbstractUITask {
protected:
  mesh::MainBoard* _board;
  BaseSerialInterface* _serial;
  bool _connected;

  AbstractUITask(mesh::MainBoard* board, BaseSerialInterface* serial) : _board(board), _serial(serial) {
    _connected = false;
  }

public:
  virtual void onVoicePacketSent(uint32_t tag, uint16_t len, bool eos) {}
  virtual void onVoicePacketAcked(uint32_t tag, bool eos) {}

  virtual void onVoiceRecv(const mesh::GroupChannel& channel,
                         const uint8_t* voice_data, size_t len,
                         bool end_of_stream, float snr) {}
  virtual void onVoiceRecvFromContact(const ContactInfo& from,
                                    const uint8_t* voice_data, size_t len,
                                    bool end_of_stream, float snr) {}
  void setHasConnection(bool connected) { _connected = connected; }
  bool hasConnection() const { return _connected; }
  uint16_t getBattMilliVolts() const { return _board->getBattMilliVolts(); }
  bool isSerialEnabled() const { return _serial->isEnabled(); }
  void enableSerial() { _serial->enable(); }
  void disableSerial() { _serial->disable(); }
  virtual void msgRead(int msgcount) = 0;
  virtual void newMsg(uint8_t path_len, const char* from_name, const char* text, int msgcount) = 0;
  virtual void notify(UIEventType t = UIEventType::none) = 0;
  virtual void loop() = 0;

  // ---- MeshDeck rich event hooks (default no-op) ----

  // direct message (txt_type TXT_TYPE_PLAIN / _SIGNED_PLAIN) from a known contact
  // Called just before onContactMsg / onChannelMsg with the route of the
  // packet the message arrived in. A flood packet lists the repeaters it
  // passed (path hashes, oldest first); a direct one doesn't.
  virtual void noteRxRoute(bool flood, uint8_t path_len, const uint8_t* path) {}
  virtual void onContactMsg(const ContactInfo& from, const char* text, uint32_t sender_ts,
                          uint8_t path_len, float snr,
                          const uint8_t* sender_prefix = nullptr) {}
  // CLI response data from a repeater/room we are logged into
  virtual void onCliResponse(const ContactInfo& from, const char* text) {}
  // Room/repeater login result (ANON_REQ login response)
  virtual void onLoginResult(const ContactInfo& from, bool ok) {}
  // group channel message; text is "SenderName: message" per MeshCore convention
  virtual void onChannelMsg(uint8_t channel_idx, const char* channel_name, const char* text,
                            uint32_t ts, uint8_t path_len, float snr) {}
  // delivery report: an expected ACK arrived (contact may be NULL)
  virtual void onAckDelivered(uint32_t ack, const ContactInfo* contact, uint32_t trip_ms) {}
  // an advert was received/updated (drives last-heard list + map)
  virtual void onAdvertSeen(const ContactInfo& contact, bool is_new, uint8_t path_len) {}
  // every raw LoRa packet received (drives activity LED/noise screen/terminal)
  virtual void onRawRx(float snr, float rssi, int len) {}
  // a node answered a zero-hop discover request (repeater scan). snr_in4 is how
  // well it heard us, snr_out4 how well we heard it (both dB x 4).
  virtual void onDiscoverResp(uint8_t node_type, const uint8_t* pub_key, int8_t snr_in4,
                              int8_t snr_out4, uint32_t tag) {}
  // reply to a repeater admin request (MyMesh::sendAdminRequest); data is the
  // reply body after the 4-byte tag
  virtual void onAdminResponse(const ContactInfo& from, uint32_t tag, const uint8_t* data, uint8_t len) {}
  // every packet MeshCore parsed, before routing (drives the Traffic log)
  virtual void onPacketRx(const mesh::Packet* pkt, int len, float rssi, uint32_t air_ms) {}
  // the same packet's bytes (header, path, payload), e.g. for the coverage log
  virtual void onRawRxBytes(float snr, float rssi, const uint8_t* raw, int len) {}
  // trace route result
  virtual void onTraceResult(uint32_t tag, uint8_t path_len, const uint8_t* path_hashes,
                             const uint8_t* path_snrs, uint8_t snr_count, float final_snr) {}
  // telemetry reply (CayenneLPP bytes, without the 4-byte tag) from a contact,
  // for a request made on the device or by the phone app
  virtual void onTelemetryResponse(const ContactInfo& from, const uint8_t* lpp, uint8_t len) {}
  // a send timed out with no ACK
  virtual void onSendTimeout() {}
  // a flood text packet heard while one of ours is recent: hash is its packet
  // hash, path the repeaters it passed (last = the one we heard it from)
  virtual void onOwnFloodEcho(const uint8_t* hash, uint8_t path_len, const uint8_t* path) {}
  // free-form log line for the terminal screen (also mirrored to USB serial)
  virtual void logF(const char* fmt, ...) {}
};
