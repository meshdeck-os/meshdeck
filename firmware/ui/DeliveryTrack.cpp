#include "DeliveryTrack.h"
#include "UITask.h"
#include "../MyMesh.h"

// ---------------------------------------------------------------- DeliveryTrack

bool DeliveryTrack::valid(DTEntry& e) {
  if (!e.used) return false;
  int ti = _store ? _store->indexOf(e.t) : -1;
  bool ok = ti >= 0 && ti < _store->numThreads() && e.t->msgs &&
            e.m >= e.t->msgs && e.m < e.t->msgs + MD_THREAD_MSGS &&
            e.m->ts == e.ts && (e.m->flags & MF_OUT);
  if (!ok) e.used = false;               // message gone (ring wrapped, history cleared)
  return ok;
}

DTEntry* DeliveryTrack::at(int i) {
  if (i < 0 || i >= DT_SLOTS) return nullptr;
  return valid(_e[i]) ? &_e[i] : nullptr;
}

DTEntry* DeliveryTrack::find(const DeckMsg* m) {
  if (!m) return nullptr;
  for (int i = 0; i < DT_SLOTS; i++)
    if (_e[i].used && _e[i].m == m && valid(_e[i])) return &_e[i];
  return nullptr;
}

DTEntry* DeliveryTrack::findAck(uint32_t ack) {
  if (!ack) return nullptr;
  for (int i = 0; i < DT_SLOTS; i++) {
    DTEntry& e = _e[i];
    if (!e.used) continue;
    for (int a = 0; a < e.nacks; a++)
      if (e.acks[a] == ack) return valid(e) ? &e : nullptr;
  }
  return nullptr;
}

DTEntry* DeliveryTrack::track(DeckThread* t, DeckMsg* m) {
  if (!t || !m) return nullptr;
  DTEntry* e = find(m);
  if (!e) {
    // a free slot first, else the one sent longest ago
    for (int i = 0; i < DT_SLOTS && !e; i++)
      if (!_e[i].used || !valid(_e[i])) e = &_e[i];
    if (!e) {
      e = &_e[0];
      for (int i = 1; i < DT_SLOTS; i++)
        if (millis() - _e[i].first_ms > millis() - e->first_ms) e = &_e[i];
    }
  }
  memset(e, 0, sizeof(*e));
  e->used = true;
  e->t = t;
  e->m = m;
  e->ts = m->ts;
  e->first_ms = e->sent_ms = millis();
  e->route = 0xFF;
  return e;
}

void DeliveryTrack::addAck(DTEntry* e, uint32_t ack) {
  if (!e || !ack) return;
  if (e->nacks < DT_ATTEMPTS) e->acks[e->nacks++] = ack;
  else e->acks[DT_ATTEMPTS - 1] = ack;
}

void DeliveryTrack::addHash(DTEntry* e, const uint8_t* hash) {
  if (!e || !hash) return;
  uint8_t i = e->nhashes < DT_ATTEMPTS ? e->nhashes++ : DT_ATTEMPTS - 1;
  memcpy(e->hashes[i], hash, DT_HASH_LEN);
}

bool DeliveryTrack::noteEcho(const uint8_t* hash, uint8_t path_len, const uint8_t* path) {
  const uint8_t hops = path_len & 63, hsz = (path_len >> 6) + 1;
  if (!hash || !path || hops == 0) return false;     // zero-hop copy: not a repeat
  const uint8_t* last = path + (hops - 1) * hsz;     // the repeater we heard it from
  uint32_t id = (uint32_t)hsz << 24;
  for (uint8_t b = 0; b < hsz && b < 3; b++) id |= (uint32_t)last[b] << (16 - 8 * b);
  for (int i = 0; i < DT_SLOTS; i++) {
    DTEntry& e = _e[i];
    if (!e.used) continue;
    bool match = false;
    for (int h = 0; h < e.nhashes && !match; h++)
      match = memcmp(e.hashes[h], hash, DT_HASH_LEN) == 0;
    if (!match || !valid(e)) continue;
    for (int k = 0; k < e.nechoes && k < DT_ECHO_IDS; k++)
      if (e.echo_ids[k] == id) return false;       // already counted this repeater
    if (e.nechoes < DT_ECHO_IDS) e.echo_ids[e.nechoes] = id;
    if (e.nechoes < 255) e.nechoes++;
    return true;
  }
  return false;
}

bool DeliveryTrack::live(const DeckThread* t) {
  for (int i = 0; i < DT_SLOTS; i++) {
    DTEntry& e = _e[i];
    if (!e.used || e.t != t || !valid(e)) continue;
    if (e.timeout_ms && !(e.m->flags & (MF_DELIVERED | MF_FAILED))) return true;   // waiting DM
    if (millis() - e.sent_ms < DT_LIVE_MS) return true;                           // fresh send
  }
  return false;
}

// ---------------------------------------------------------------- UITask side

void UITask::trackSent(DeckThread* t, DeckMsg* m, uint32_t pkt_ts, uint32_t ack,
                       uint32_t timeout_ms, uint8_t route) {
  DTEntry* e = dtrack.track(t, m);
  if (!e) return;
  e->pkt_ts = pkt_ts;
  e->timeout_ms = timeout_ms;
  e->route = route;
  e->retries = (t && t->kind == TK_CONTACT && timeout_ms) ? _dm_retries : 0;
  dtrack.addAck(e, ack);
  uint8_t hash[DT_HASH_LEN];
  if (mesh && mesh->takeOwnTextFlood(hash)) dtrack.addHash(e, hash);
}

void UITask::onOwnFloodEcho(const uint8_t* hash, uint8_t path_len, const uint8_t* path) {
  if (dtrack.noteEcho(hash, path_len, path) && _cur == SCR_CHAT) _dirty = true;
}

// Automatic retry (Settings > DM retries): the same message again, with the
// same timestamp and the next attempt number, which is how MeshCore retries.
// The attempt number changes the packet (so repeaters don't drop it as seen)
// and its ACK; the unchanged timestamp lets the receiver spot a repeat when
// the first copy did arrive and only its ACK was lost.
bool UITask::retryDM(DTEntry* e) {
  if (!mesh || !e || e->attempt >= e->retries || e->attempt >= DT_ATTEMPTS - 1) return false;
  ContactInfo* c = contactByPrefix(e->t->pub_prefix);
  if (!c) return false;
  if (!allowSendToContact(*c, false)) {    // room still pushing its backlog: try again shortly
    e->sent_ms = millis() - e->timeout_ms + 2000;
    return true;
  }
  mesh->takeOwnTextFlood(nullptr);
  uint32_t ack = 0, est = 0;
  int res = mesh->sendMessage(*c, e->pkt_ts, e->attempt + 1, e->m->text, ack, est);
  if (res == MSG_SEND_FAILED) return false;
  mesh->registerExpectedAck(ack, c);
  e->attempt++;
  e->sent_ms = millis();
  e->timeout_ms = est;
  e->route = res == MSG_SEND_SENT_FLOOD ? 0xFF : c->out_path_len;
  e->m->ack = ack;
  e->m->hops = e->route;
  dtrack.addAck(e, ack);
  uint8_t hash[DT_HASH_LEN];
  if (mesh->takeOwnTextFlood(hash)) dtrack.addHash(e, hash);
  store.save();
  termLog(C_TERM_TX, "[DM->%s] retry %u/%u: %s", c->name, (unsigned)e->attempt,
          (unsigned)e->retries, e->m->text);
  if (_cur == SCR_CHAT) _dirty = true;
  return true;
}

// Per-message ACK timer. MeshCore keeps only one send timer, so a second DM
// sent before the first was answered used to leave the first one on "..."
// forever; each tracked DM now times out on its own.
void UITask::deliveryTick() {
  for (int i = 0; i < DT_SLOTS; i++) {
    DTEntry* e = dtrack.at(i);
    if (!e || !e->timeout_ms) continue;
    if (e->m->flags & (MF_DELIVERED | MF_FAILED)) continue;
    if (millis() - e->sent_ms < e->timeout_ms) continue;
    if (e->attempt < e->retries && retryDM(e)) continue;
    e->m->flags |= MF_FAILED;
    store.save();
    termLog(C_TERM_ERR, "DM not delivered (no ack): %.30s", e->m->text);
    if (_cur == SCR_CHAT) _dirty = true;
  }
}

// Resend a "Not delivered" DM in place: the same bubble goes back to Waiting.
// It is a fresh send (new timestamp), as if typed again.
bool UITask::resendDM(DeckThread* t, DeckMsg* m) {
  if (!t || !m || !mesh || t->kind != TK_CONTACT) return false;
  if (!(m->flags & MF_OUT) || !(m->flags & MF_FAILED) || (m->flags & MF_VOICE) || !m->text[0])
    return false;
  ContactInfo* c = contactByPrefix(t->pub_prefix);
  if (!c) { toast("Contact not found", C_RED); return false; }
  if (!allowSendToContact(*c, true)) return false;
  mesh->takeOwnTextFlood(nullptr);               // drop any stale hash before this send
  const uint32_t now = epochNow();
  uint32_t ack = 0, est = 0;
  int res = mesh->sendMessage(*c, now, 0, m->text, ack, est);
  if (res == MSG_SEND_FAILED) { toast("Send failed", C_RED); hw.chimeError(); return false; }
  mesh->registerExpectedAck(ack, c);
  const uint8_t route = res == MSG_SEND_SENT_FLOOD ? 0xFF : c->out_path_len;
  m->ack = ack;
  m->ts = now;
  m->hops = route;
  m->flags &= ~MF_FAILED;
  t->last_ts = now;
  store.save();
  trackSent(t, m, now, ack, est, route);
  termLog(C_TERM_TX, "[DM->%s] resend: %s", c->name, m->text);
  _dirty = true;
  return true;
}

void DeliveryTrack::threadRemoved(const DeckThread* gone, int num_threads_before) {
  if (!gone || !_store) return;
  const DeckThread* first = _store->thread(0);
  if (!first) return;
  const DeckThread* end = first + num_threads_before;
  for (int i = 0; i < DT_SLOTS; i++) {
    DTEntry& e = _e[i];
    if (!e.used || !e.t) continue;
    if (e.t == gone) { memset(&e, 0, sizeof(e)); continue; }
    if (e.t > gone && e.t < end) e.t = e.t - 1;   // its tab slides down one place
  }
}
