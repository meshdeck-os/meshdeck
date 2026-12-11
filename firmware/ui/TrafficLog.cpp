#include "TrafficLog.h"
#include "UITask.h"
#include "../MyMesh.h"
#include <helpers/AdvertDataHelpers.h>
#include <helpers/TxtDataHelpers.h>
#include <helpers/ChannelDetails.h>
#include <esp_heap_caps.h>

TrafficLog g_traffic;

#define CTL_DISCOVER_REQ   0x80
#define CTL_DISCOVER_RESP  0x90

static void hexName(char* out, size_t sz, const uint8_t* h, int n) {
  if (!out || sz == 0) return;
  out[0] = 0;
  size_t used = 0;
  for (int i = 0; i < n && used + 3 <= sz; i++) {
    snprintf(out + used, sz - used, "%02x", h[i]);
    used += 2;
  }
}

int TrafficLog::resolveHash(UITask& ui, const uint8_t* h, int sz, bool prefer_repeater,
                            char* out, size_t out_sz) {
  if (out && out_sz) out[0] = 0;
  if (!h || sz <= 0 || !out || out_sz == 0) return 0;
  int matches = 0;
  bool have_rpt = false;
  if (ui.mesh) {
    if (memcmp(ui.mesh->self_id.pub_key, h, sz) == 0) {
      StrHelper::strncpy(out, "me", out_sz);
      matches++;
    }
    int n = ui.mesh->getNumContacts();
    ContactInfo c;
    for (int i = 0; i < n; i++) {
      if (!ui.mesh->getContactByIdx(i, c)) continue;
      if (memcmp(c.id.pub_key, h, sz) != 0) continue;
      matches++;
      bool rpt = c.type == ADV_TYPE_REPEATER || c.type == ADV_TYPE_ROOM;
      // keep the first name, but let a repeater win on a path hash
      if (out[0] == 0 || (prefer_repeater && rpt && !have_rpt)) {
        StrHelper::strncpy(out, c.name, out_sz);
        have_rpt = rpt;
      }
    }
  }
  if (matches == 0 && sz <= 6) {
    // not a contact: maybe a node from the Last heard list (auto-add off)
    for (int i = 0; i < ui.heardCount(); i++) {
      const HeardEntry* e = ui.heardAt(i);
      if (!e || memcmp(e->prefix, h, sz) != 0) continue;
      if (matches == 0) StrHelper::strncpy(out, e->name, out_sz);
      matches++;
    }
  }
  return matches;
}

// 'from' for a 1-byte source hash: name, "name?" when shared, else the hex hash
static void fromHash(UITask& ui, TrafficEntry& e, uint8_t hash) {
  e.src = hash;
  char nm[32];
  int m = TrafficLog::resolveHash(ui, &hash, 1, false, nm, sizeof(nm));
  if (m == 0) {
    hexName(e.from, sizeof(e.from), &hash, 1);
    e.flags |= TF_FROM_HASH;
    return;
  }
  if (strcmp(nm, "me") == 0 && m == 1) e.flags |= TF_FROM_SELF;
  if (m > 1) e.flags |= TF_FROM_AMBIG;
  ellipsize(e.from, sizeof(e.from), nm);
}

// 'from' for a full public key (or a long prefix of one)
static void fromKey(UITask& ui, TrafficEntry& e, const uint8_t* key, int klen) {
  e.src = key[0];
  if (ui.mesh && memcmp(ui.mesh->self_id.pub_key, key, klen) == 0) {
    StrHelper::strncpy(e.from, "me", sizeof(e.from));
    e.flags |= TF_FROM_SELF;
    return;
  }
  ContactInfo* c = ui.mesh ? ui.mesh->lookupContactByPubKey(key, klen > 6 ? 6 : klen) : nullptr;
  if (c) { ellipsize(e.from, sizeof(e.from), c->name); return; }
  char nm[32];
  if (TrafficLog::resolveHash(ui, key, klen > 6 ? 6 : klen, false, nm, sizeof(nm)) > 0) {
    ellipsize(e.from, sizeof(e.from), nm);
    return;
  }
  hexName(e.from, sizeof(e.from), key, 4);
  e.flags |= TF_FROM_HASH;
}

void TrafficLog::add(UITask& ui, const mesh::Packet* pkt, int len, float rssi, uint32_t air_ms) {
  if (!pkt) return;
  if (!_ring) {
    if (_alloc_failed) return;
    size_t sz = sizeof(TrafficEntry) * TRAFFIC_MAX;
    _ring = (TrafficEntry*)heap_caps_malloc(sz, MALLOC_CAP_SPIRAM);
    if (!_ring) _ring = (TrafficEntry*)malloc(sz);
    if (!_ring) { _alloc_failed = true; return; }
    memset(_ring, 0, sz);
  }

  TrafficEntry& e = _ring[_head];
  memset(&e, 0, sizeof(e));
  e.seq = ++_seq;
  e.ms = millis();
  e.epoch = ui.epochNow();
  e.header = pkt->header;
  e.len = len > 255 ? 255 : (len < 0 ? 0 : (uint8_t)len);
  e.snr4 = pkt->_snr;
  e.rssi = (int16_t)rssi;
  e.air_ms = air_ms > 65535 ? 65535 : (uint16_t)air_ms;
  e.path_len = (uint8_t)pkt->path_len;
  e.copy = 1;

  uint8_t ph[MAX_HASH_SIZE];
  pkt->calculatePacketHash(ph);
  memcpy(&e.hash4, ph, 4);

  const uint8_t* p = pkt->payload;
  int plen = pkt->payload_len;
  uint8_t type = pkt->getPayloadType();

  if (type == PAYLOAD_TYPE_TRACE) {
    // TRACE: pkt->path holds the SNRs collected so far, the payload holds the route
    e.trace_done = (uint8_t)(pkt->path_len & 63);
    int ns = e.trace_done < TRAFFIC_TRACE_SNRS ? e.trace_done : TRAFFIC_TRACE_SNRS;
    for (int i = 0; i < ns && i < MAX_PATH_SIZE; i++) e.trace_snr[i] = (int8_t)pkt->path[i];
    e.path_len = 0;
    e.trace_hsz = 1;
    if (plen >= 9) {
      memcpy(&e.aux, p, 4);
      e.flags |= TF_HAS_AUX;
      e.trace_hsz = (uint8_t)(1 << (p[8] & 0x03));
      int hb = plen - 9;
      if (hb > MAX_PATH_SIZE) hb = MAX_PATH_SIZE;
      memcpy(e.path, p + 9, hb);
      e.path_len = (uint8_t)(hb / e.trace_hsz);
    }
  } else {
    int pb = pkt->getPathByteLen();
    if (pb > MAX_PATH_SIZE) pb = MAX_PATH_SIZE;
    memcpy(e.path, pkt->path, pb);
  }

  switch (type) {
    case PAYLOAD_TYPE_ADVERT: {
      const int APP_OFS = PUB_KEY_SIZE + 4 + SIGNATURE_SIZE;
      if (plen >= PUB_KEY_SIZE) {
        e.src = p[0];
        bool self = ui.mesh && memcmp(ui.mesh->self_id.pub_key, p, PUB_KEY_SIZE) == 0;
        if (self) {
          StrHelper::strncpy(e.from, "me", sizeof(e.from));
          e.flags |= TF_FROM_SELF;
        }
        if (plen > APP_OFS) {
          int alen = plen - APP_OFS;
          if (alen > MAX_ADVERT_DATA_SIZE) alen = MAX_ADVERT_DATA_SIZE;
          AdvertDataParser ad(p + APP_OFS, (uint8_t)alen);
          if (ad.isValid()) {
            e.sub = ad.getType();
            if (!self && ad.hasName()) ellipsize(e.from, sizeof(e.from), ad.getName());
          }
        }
        if (!e.from[0]) fromKey(ui, e, p, PUB_KEY_SIZE);
      }
      break;
    }
    case PAYLOAD_TYPE_TXT_MSG:
    case PAYLOAD_TYPE_REQ:
    case PAYLOAD_TYPE_RESPONSE:
    case PAYLOAD_TYPE_PATH:
      if (plen >= 2) {
        e.dest = p[0];
        e.flags |= TF_HAS_DEST;
        fromHash(ui, e, p[1]);
      }
      break;
    case PAYLOAD_TYPE_ANON_REQ:
      if (plen >= 1 + PUB_KEY_SIZE) {
        e.dest = p[0];
        e.flags |= TF_HAS_DEST;
        fromKey(ui, e, p + 1, PUB_KEY_SIZE);
      }
      break;
    case PAYLOAD_TYPE_GRP_TXT:
    case PAYLOAD_TYPE_GRP_DATA:
      if (plen >= 1 && ui.mesh) {
        char nm[32];
        int found = 0;
        for (int i = 0; i < MAX_GROUP_CHANNELS; i++) {
          if (!ui.channelNameAt(i, nm, sizeof(nm))) continue;
          ChannelDetails ch;
          if (!ui.mesh->getChannel(i, ch) || ch.channel.hash[0] != p[0]) continue;
          if (found++ == 0) {
            char tmp[36];
            snprintf(tmp, sizeof(tmp), "%s%s", nm[0] == '#' ? "" : "#", nm);
            ellipsize(e.from, sizeof(e.from), tmp);
          }
        }
        if (found > 1) e.flags |= TF_FROM_AMBIG;
        if (!found) {
          snprintf(e.from, sizeof(e.from), "chan %02x", p[0]);
          e.flags |= TF_FROM_HASH;
        }
        e.src = p[0];
      }
      break;
    case PAYLOAD_TYPE_ACK:
      if (plen >= 4) { memcpy(&e.aux, p, 4); e.flags |= TF_HAS_AUX; }
      break;
    case PAYLOAD_TYPE_CONTROL:
      if (plen >= 1) {
        e.sub = p[0];
        if ((p[0] & 0xF0) == CTL_DISCOVER_RESP && plen >= 6 + 8) {
          memcpy(&e.aux, p + 2, 4);
          e.flags |= TF_HAS_AUX;
          fromKey(ui, e, p + 6, (plen >= 6 + PUB_KEY_SIZE) ? PUB_KEY_SIZE : 8);
        } else if ((p[0] & 0xF0) == CTL_DISCOVER_REQ && plen >= 6) {
          memcpy(&e.aux, p + 2, 4);
          e.flags |= TF_HAS_AUX;
        }
      }
      break;
    default:
      break;
  }
  if (!e.from[0]) StrHelper::strncpy(e.from, "-", sizeof(e.from));

  // the same packet heard again (another repeater, or our own echo)?
  for (int i = 0; i < _count; i++) {
    int idx = (_head - 1 - i + TRAFFIC_MAX * 2) % TRAFFIC_MAX;
    const TrafficEntry& o = _ring[idx];
    if (o.seq && o.hash4 == e.hash4 && o.header == e.header) {
      e.copy = o.copy < 255 ? o.copy + 1 : 255;
      break;
    }
  }

  _head = (_head + 1) % TRAFFIC_MAX;
  if (_count < TRAFFIC_MAX) _count++;
  _total++;
}

int TrafficLog::count() const {
  if (!_ring) return 0;
  uint32_t now = millis();
  int n = 0;
  for (int i = 0; i < _count; i++) {
    int idx = (_head - 1 - i + TRAFFIC_MAX * 2) % TRAFFIC_MAX;
    if (now - _ring[idx].ms > TRAFFIC_WINDOW_MS) break;   // older ones are older still
    n++;
  }
  return n;
}

const TrafficEntry* TrafficLog::at(int i) const {
  if (!_ring || i < 0 || i >= _count) return nullptr;
  const TrafficEntry* e = &_ring[(_head - 1 - i + TRAFFIC_MAX * 2) % TRAFFIC_MAX];
  if (millis() - e->ms > TRAFFIC_WINDOW_MS) return nullptr;
  return e;
}

const TrafficEntry* TrafficLog::bySeq(uint32_t seq) const {
  if (!_ring || seq == 0) return nullptr;
  for (int i = 0; i < _count; i++) {
    const TrafficEntry* e = &_ring[(_head - 1 - i + TRAFFIC_MAX * 2) % TRAFFIC_MAX];
    if (e->seq == seq) return (millis() - e->ms > TRAFFIC_WINDOW_MS) ? nullptr : e;
    if (e->seq < seq) break;   // ring is newest first: it was dropped
  }
  return nullptr;
}

int TrafficLog::pathHashSize(const TrafficEntry& e) {
  if (payloadType(e) == PAYLOAD_TYPE_TRACE) return e.trace_hsz ? e.trace_hsz : 1;
  return (e.path_len >> 6) + 1;
}

int TrafficLog::pathHashCount(const TrafficEntry& e) {
  if (payloadType(e) == PAYLOAD_TYPE_TRACE) return e.path_len;
  int n = e.path_len & 63;
  int sz = pathHashSize(e);
  if (n * sz > MAX_PATH_SIZE) n = MAX_PATH_SIZE / sz;
  return n;
}

const char* TrafficLog::shortType(const TrafficEntry& e) {
  switch (payloadType(e)) {
    case PAYLOAD_TYPE_REQ:        return "REQ";
    case PAYLOAD_TYPE_RESPONSE:   return "RESP";
    case PAYLOAD_TYPE_TXT_MSG:    return "MSG";
    case PAYLOAD_TYPE_ACK:        return "ACK";
    case PAYLOAD_TYPE_ADVERT:     return "ADV";
    case PAYLOAD_TYPE_GRP_TXT:    return "GRP";
    case PAYLOAD_TYPE_GRP_DATA:   return "GDAT";
    case PAYLOAD_TYPE_ANON_REQ:   return "ANON";
    case PAYLOAD_TYPE_PATH:       return "PATH";
    case PAYLOAD_TYPE_TRACE:      return "TRC";
    case PAYLOAD_TYPE_MULTIPART:  return "MULT";
    case PAYLOAD_TYPE_CONTROL:    return "CTRL";
    case PAYLOAD_TYPE_RAW_CUSTOM: return "RAW";
    default:                      return "?";
  }
}

const char* TrafficLog::longType(const TrafficEntry& e) {
  switch (payloadType(e)) {
    case PAYLOAD_TYPE_REQ:        return "Request";
    case PAYLOAD_TYPE_RESPONSE:   return "Response";
    case PAYLOAD_TYPE_TXT_MSG:    return "Direct message";
    case PAYLOAD_TYPE_ACK:        return "Delivery ack";
    case PAYLOAD_TYPE_ADVERT:     return "Advert";
    case PAYLOAD_TYPE_GRP_TXT:    return "Channel message";
    case PAYLOAD_TYPE_GRP_DATA:   return "Channel data";
    case PAYLOAD_TYPE_ANON_REQ:   return "Anonymous request (login)";
    case PAYLOAD_TYPE_PATH:       return "Path return";
    case PAYLOAD_TYPE_TRACE:      return "Trace";
    case PAYLOAD_TYPE_MULTIPART:  return "Multipart";
    case PAYLOAD_TYPE_CONTROL:
      if ((e.sub & 0xF0) == CTL_DISCOVER_REQ)  return "Control: discover request";
      if ((e.sub & 0xF0) == CTL_DISCOVER_RESP) return "Control: discover reply";
      return "Control";
    case PAYLOAD_TYPE_RAW_CUSTOM: return "Custom raw";
    default:                      return "Unknown";
  }
}

uint16_t TrafficLog::typeColor(const TrafficEntry& e) {
  switch (payloadType(e)) {
    case PAYLOAD_TYPE_ADVERT:     return C_ORANGE;
    case PAYLOAD_TYPE_TXT_MSG:    return C_CYAN;
    case PAYLOAD_TYPE_GRP_TXT:
    case PAYLOAD_TYPE_GRP_DATA:   return C_PINK;
    case PAYLOAD_TYPE_ACK:        return C_GREEN;
    case PAYLOAD_TYPE_REQ:
    case PAYLOAD_TYPE_RESPONSE:
    case PAYLOAD_TYPE_ANON_REQ:   return C_YELLOW;
    case PAYLOAD_TYPE_PATH:       return C_ACCENT;
    case PAYLOAD_TYPE_TRACE:      return C_PURPLE;
    default:                      return C_FG_DIM;
  }
}

bool TrafficLog::matches(const TrafficEntry& e, uint8_t filter) {
  uint8_t t = payloadType(e);
  switch (filter) {
    case TFILT_ALL:    return true;
    case TFILT_ADVERT: return t == PAYLOAD_TYPE_ADVERT;
    case TFILT_DM:     return t == PAYLOAD_TYPE_TXT_MSG;
    case TFILT_GROUP:  return t == PAYLOAD_TYPE_GRP_TXT || t == PAYLOAD_TYPE_GRP_DATA;
    case TFILT_ACK:    return t == PAYLOAD_TYPE_ACK;
    case TFILT_REQ:    return t == PAYLOAD_TYPE_REQ || t == PAYLOAD_TYPE_RESPONSE || t == PAYLOAD_TYPE_ANON_REQ;
    case TFILT_PATH:   return t == PAYLOAD_TYPE_PATH;
    case TFILT_TRACE:  return t == PAYLOAD_TYPE_TRACE;
    case TFILT_OTHER:  return t == PAYLOAD_TYPE_CONTROL || t == PAYLOAD_TYPE_MULTIPART ||
                              t == PAYLOAD_TYPE_RAW_CUSTOM || t > PAYLOAD_TYPE_CONTROL;
    default:           return true;
  }
}

const char* TrafficLog::filterName(uint8_t filter) {
  static const char* N[TFILT_COUNT] = {
    "All", "Adverts", "DMs", "Channels", "Acks", "Req/Resp", "Path", "Trace", "Other"
  };
  return filter < TFILT_COUNT ? N[filter] : "All";
}
