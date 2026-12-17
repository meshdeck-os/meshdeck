#include "AllScreens.h"
#include "../MyMesh.h"
#include <Wire.h>

#ifdef MESHDECK_BETA
#include "Codec2Engine.h"
#endif

/*
 * VoiceScreen - Codec2 1200 half-duplex PTT over MeshCore
 *
 * Entry: Contacts -> "Call..." -> prepareOutbound + auto INVITE.
 * Inbound: global Accept/Decline overlay; Accept opens this screen.
 *
 * Half-duplex walkie model:
 *   Only one side "holds the floor" at a time. ENTER toggles PTT.
 *   While TX: mic encode + mesh; speaker/decode stopped.
 *   While RX/listen: decode + speaker; PTT may barge-in (stops RX).
 *   Leaving the screen always hangs up and tears down workers.
 *
 * Airtime: buffer ~1 s of Codec2 1200 per LoRa request (24 frames x 6 B),
 * stop-and-wait (1 inflight) so ACKs can return on half-duplex radio.
 * Size limited by MeshCore sendRequest (data_len <= MAX_PACKET_PAYLOAD-16).
 *
 * Frame (v2): [flags][seq][payload...]
 * Control: flags |= 0x80, low nibble = INVITE/ACCEPT/DECLINE/END/BUSY.
 */

#define VOICE_HZ          16000
#define FRAME_SAMPLES_16K 640

#ifdef MESHDECK_BETA
#include <driver/i2s.h>
#include <esp_heap_caps.h>
#include <math.h>                     // voice self-test level meter
#include <helpers/TxtDataHelpers.h>   // StrHelper (voice self-test radio line)

#ifndef PCM16_SAMPLES
#define PCM16_SAMPLES 640
#endif

// -- Control flags (high bit = control) ------------------------
#define VOICE_FLAG_EOS     0x01
#define VOICE_FLAG_RETX    0x02
#define VOICE_FLAG_CTRL    0x80

#define VOICE_CTRL_INVITE  0x01
#define VOICE_CTRL_ACCEPT  0x02
#define VOICE_CTRL_DECLINE 0x03
#define VOICE_CTRL_END     0x04
#define VOICE_CTRL_BUSY    0x05

enum CallState : uint8_t {
  CALL_IDLE = 0,
  CALL_OUTGOING,   // we sent INVITE, waiting for ACCEPT
  CALL_INCOMING,   // remote INVITE received
  CALL_CONNECTED
};

static uint8_t g_es_addr = 0x40;

#define ES_MCLK        48
#define ES_SCK         47
#define ES_LRCK        21
#define ES_DIN         14
// Speaker pins: use TDECK_I2S_* from DeckHW.h (included via AllScreens/UITask)
#define BOARD_POWERON  10

static bool g_mic_started = false;

// Forward declarations
static bool mic_i2s_start();
static void mic_i2s_stop();
static bool es7210_config();
// ES7210 MIC3/4 PGA gain step (register low nibble). The LilyGo default,
// 37.5 dB (0x0E), clipped and hissed on a T-Deck Plus; 24 dB (0x08) sounded
// clearest in the self-test, so it is the default for calls and the
// self-test. G in the self-test steps it to compare; that applies from the
// next recording, to calls too, until restart.
static uint8_t g_mic_gain = 0x08;
static const char* micGainName(uint8_t g) {
  static const char* N[16] = { "0", "3", "6", "9", "12", "15", "18", "21",
                               "24", "27", "30", "33", "34.5", "36", "37.5", "37.5" };
  return N[g & 0x0F];
}
static void voiceWorkerTask(void* param);
static bool ensureVoiceWorker();
static bool ensureRxWorker();

static Codec2Engine g_c2;
static int16_t*     g_frame = nullptr;
static bool         g_ptt = false;
static uint32_t     g_ptt_start_ms = 0;
static int          g_packets_sent = 0;

// Call RX volume 1..10 (default 8). Applied on top of soft AGC at speaker.
static int          g_call_vol = 8;
// Last time we played peer audio - used for half-duplex UI / floor control
static uint32_t     g_last_rx_play_ms = 0;
static uint32_t     g_call_connected_ms = 0;
// True from PTT release until final EOS packet is queued/sent
static bool         g_tx_finishing = false;

static bool peerRecentlyTalking() {
  // Short window so UI returns to LISTEN soon after peer stops
  return g_last_rx_play_ms != 0 && (millis() - g_last_rx_play_ms) < 400;
}

static volatile CallState g_call_state = CALL_IDLE;
static volatile bool g_incoming = false;          // kept for draw compatibility
static char          g_incoming_name[32] = {0};
static float         g_incoming_snr = 0;
static uint32_t      g_call_start_ms = 0;
static constexpr uint32_t CALL_RING_TIMEOUT_MS = 30000; // 30 s

static ContactInfo  g_target{};
static bool         g_has_target = false;
static int          g_contact_idx = 0;

// Caller of an inbound ring (always prefer pubkey over name match)
static ContactInfo  g_caller{};
static bool         g_has_caller = false;

// Callee retransmits ACCEPT until caller is known connected (media/ctrl heard)
// or we give up. Without this, a lost ACCEPT leaves the caller stuck in RING.
static bool         g_accept_retx = false;
static uint32_t     g_accept_last_ms = 0;
static uint8_t      g_accept_retx_count = 0;
static constexpr uint32_t ACCEPT_RETX_MS = 2500;
static constexpr uint8_t  ACCEPT_RETX_MAX = 8;

static constexpr const char* REJECT_DM_TEXT = "Can't take a call right now";

static volatile bool g_c2_init_done = false;
static volatile bool g_c2_init_ok   = false;
static volatile bool g_c2_init_req  = false;

static StackType_t*  g_c2_stack = nullptr;
static StaticTask_t  g_c2_task_buf;
static TaskHandle_t  g_c2_task = nullptr;

static volatile bool g_voice_worker_run = false;
static StackType_t*  g_voice_stack = nullptr;  // alias of g_hd_stack while TX runs
static StaticTask_t  g_voice_task_buf;
static TaskHandle_t  g_voice_task = nullptr;

// Decode worker (codec2_decode + I2S). Large INTERNAL stack only.
// Half-duplex: not run at the same time as the TX encode worker.
static volatile bool g_dec_worker_run = false;
static StackType_t*  g_dec_stack = nullptr;  // alias of g_hd_stack while decode runs
static StaticTask_t  g_dec_task_buf;
static TaskHandle_t  g_dec_task = nullptr;

// One large INTERNAL stack shared by c2dec XOR c2work for the whole call.
// Allocated once at call connect (before small c2rx) so we grab the biggest
// free block before fragmentation from free/realloc thrash. Never free mid-call.
static StackType_t*  g_hd_stack = nullptr;
static bool          g_hd_reserved = false;   // reserved at boot: kept, never freed
static int           g_mic_err = 0;           // last i2s_driver_install error (self-test shows it)
static uint32_t      g_mic_dma_free = 0, g_mic_dma_big = 0;   // DMA-capable internal RAM at that moment
static bool selfTestBusy();                    // defined with the self-test below
static uint32_t      g_hd_stack_bytes = 0;

// Packet produced by worker, consumed by pollPTT on loopTask
static uint8_t         g_pending_pkt[256];
static volatile int    g_pending_len = 0;
static volatile bool   g_pending_eos = false;
static volatile bool   g_flush_req  = false;

// -- Receive side ----------------------------------------------
static constexpr int RX_QUEUE_DEPTH = 8;
static constexpr int RX_PKT_MAX     = 180;

struct RxVoicePkt {
  uint8_t  data[RX_PKT_MAX];
  uint16_t len;
  bool     eos;
  bool     from_contact;
  char     name[32];
};

static RxVoicePkt   g_rx_q[RX_QUEUE_DEPTH];
static volatile int g_rx_head = 0;
static volatile int g_rx_tail = 0;
static volatile int g_rx_count = 0;

static bool         g_spk_started = false;
static TaskHandle_t g_rx_task = nullptr;
static StackType_t* g_rx_stack = nullptr;
static StaticTask_t g_rx_task_buf;

static int16_t*     g_rx_pcm = nullptr;

static bool ensureDecWorker();
static void stopDecWorker();
static void stopVoiceWorker();
static bool ensureHdStack();
static void freeHdStack();
static void stopSelfTestWorker();   // voice self-test (end of file)

// ============================================================
// TX retransmit + RX jitter buffer
// ============================================================

static constexpr int VOICE_ACK_SLOTS      = 16;
// SF8 / BW62.5 media ~122 B can take ~1-2 s airtime each; ACKs need a quiet RX
// window. Old 4 s timeout fired mid-PTT and RETX tags never matched ACKs.
static constexpr uint32_t VOICE_ACK_TIMEOUT_MS = 12000;
static constexpr int VOICE_MAX_RETX       = 1;   // one retx for media
// Half-duplex: only 1 unacked media in flight so the radio can hear RESP ACKs.
static constexpr int VOICE_MAX_INFLIGHT   = 1;
static constexpr int JITTER_DEPTH         = 8;
// Stop-and-wait media is 1 inflight - rarely have 2 packets buffered. Play ASAP.
static constexpr int JITTER_PLAY_THRESH   = 1;
static constexpr uint32_t JITTER_WAIT_MS  = 400;   // brief reordering window only
static constexpr uint32_t JITTER_SKIP_MS  = 2500;  // skip hole if peer packet lost

struct VoiceAckSlot {
  uint32_t tag;
  uint32_t sent_ms;
  uint16_t len;
  uint8_t  seq;
  uint8_t  retx;
  bool     eos;
  bool     acked;
  bool     timed_out;
  uint8_t  data[180];
};

static VoiceAckSlot g_voice_acks[VOICE_ACK_SLOTS];
static int          g_voice_ack_idx = 0;
static int          g_packets_acked = 0;
static int          g_packets_lost  = 0;
static uint8_t      g_tx_seq        = 0;

static int countOpenVoiceAcks() {
  int n = 0;
  for (int i = 0; i < VOICE_ACK_SLOTS; i++) {
    if (g_voice_acks[i].tag && !g_voice_acks[i].acked && !g_voice_acks[i].timed_out)
      n++;
  }
  return n;
}

struct JitterSlot {
  bool     used;
  bool     eos;
  uint8_t  seq;
  uint16_t len;
  uint32_t rx_ms;
  uint8_t  data[180];
};

static JitterSlot   g_jitter[JITTER_DEPTH];
static uint8_t      g_rx_next_seq   = 0;
static bool         g_rx_seq_init   = false;
static uint32_t     g_rx_stream_ms  = 0;

// Missed-call / unreachable
static constexpr uint32_t MISSED_CALL_RETRY_MS   = 3UL * 60UL * 1000UL;
static constexpr int      MISSED_CALL_MAX_SENDS  = 3;

static bool     g_missed_pending   = false;
static uint8_t  g_missed_prefix[6] = {0};
static char     g_missed_name[32]  = {0};
static uint32_t g_missed_last_try  = 0;
static int      g_missed_sends     = 0;

static void missedCallClear() {
  g_missed_pending = false;
  g_missed_sends   = 0;
  g_missed_last_try = 0;
  memset(g_missed_prefix, 0, sizeof(g_missed_prefix));
  g_missed_name[0] = 0;
}

static void missedCallArmFromSession() {
  if (!g_has_target) return;
  if (g_packets_sent == 0) return;
  if (g_packets_acked > 0) {
    missedCallClear();
    return;
  }
  memcpy(g_missed_prefix, g_target.id.pub_key, 6);
  strncpy(g_missed_name, g_target.name, sizeof(g_missed_name) - 1);
  g_missed_name[sizeof(g_missed_name) - 1] = 0;
  g_missed_pending  = true;
  g_missed_sends    = 0;
  g_missed_last_try = 0;
  Serial.printf("[voice] missed-call armed for %s (sent=%d acked=0)\n",
                g_missed_name, g_packets_sent);
}

static bool missedCallSendOnce(UITask& ui) {
  if (!g_missed_pending || !ui.mesh) return false;
  if (g_missed_sends >= MISSED_CALL_MAX_SENDS) {
    missedCallClear();
    return false;
  }
  ContactInfo* c = ui.contactByPrefix(g_missed_prefix);
  if (!c) return false;

  char msg[64];
  const char* me = (ui.prefs && ui.prefs->node_name[0]) ? ui.prefs->node_name : "Someone";
  snprintf(msg, sizeof(msg), "Missed voice call from %s", me);
  bool ok = ui.sendDM(g_missed_prefix, msg);
  g_missed_last_try = millis();
  if (ok) {
    g_missed_sends++;
    Serial.printf("[voice] missed-call notify #%d -> %s\n", g_missed_sends, c->name);
  }
  return ok;
}

// Match DeckHW::i2sTone exactly (pins/rate/format) so beeps and voice share
// the same working speaker path. Codec2 PCM is often very quiet - we AGC it.
static bool spk_i2s_start() {
  if (g_spk_started) return true;

  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX);
  cfg.sample_rate = 16000;  // same as DeckHW beeps
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  cfg.intr_alloc_flags = 0;
  cfg.dma_buf_count = 8;
  cfg.dma_buf_len = 256;
  cfg.use_apll = false;     // DeckHW uses false; APLL can glitch T-Deck speaker
  cfg.tx_desc_auto_clear = true;

  esp_err_t err = i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL);
  if (err != ESP_OK) {
    Serial.printf("[voice] spk i2s_driver_install failed: %d\n", (int)err);
    return false;
  }

  i2s_pin_config_t pins = {};
  pins.mck_io_num   = I2S_PIN_NO_CHANGE;
  pins.bck_io_num   = TDECK_I2S_BCK;   // 7 - same as DeckHW.h
  pins.ws_io_num    = TDECK_I2S_WS;    // 5
  pins.data_out_num = TDECK_I2S_DOUT;  // 6
  pins.data_in_num  = I2S_PIN_NO_CHANGE;
  i2s_set_pin(I2S_NUM_0, &pins);
  i2s_zero_dma_buffer(I2S_NUM_0);

  g_spk_started = true;
  Serial.println("[voice] speaker I2S started (DeckHW-compatible stereo 16k)");
  // No test click - it was heard as a buzz/click every time I2S restarted
  // between ~1 s LoRa voice packets.
  return true;
}

static void spk_i2s_stop() {
  if (!g_spk_started) return;
  i2s_zero_dma_buffer(I2S_NUM_0);
  i2s_driver_uninstall(I2S_NUM_0);
  g_spk_started = false;
  Serial.println("[voice] speaker I2S stopped");
}

// Peak of mono buffer (for AGC + diagnostics)
static int pcm_peak(const int16_t* mono, int n) {
  int peak = 0;
  for (int i = 0; i < n; i++) {
    int a = mono[i];
    if (a < 0) a = -a;
    if (a > peak) peak = a;
  }
  return peak;
}

// Write stereo silence to keep I2S DMA fed across LoRa packet gaps (~1 s audio
// then airtime wait). Empty DMA + auto_clear was the periodic buzz/click.
static void spk_write_silence(int n_mono_samples) {
  if (!g_spk_started || n_mono_samples <= 0) return;
  if (g_ptt || g_tx_finishing) return;
  static const int16_t z[128] = {0};
  int i = 0;
  while (i < n_mono_samples) {
    int chunk = n_mono_samples - i;
    if (chunk > 64) chunk = 64;
    size_t wr = 0;
    // Short timeout - if DMA is full we are ahead of the clock, fine
    i2s_write(I2S_NUM_0, (const char*)z,
              (size_t)chunk * 2 * sizeof(int16_t),
              &wr, pdMS_TO_TICKS(20));
    i += chunk;
  }
}

// Expand mono -> stereo. Soft AGC x call volume (1-10).
static void spk_write_mono(const int16_t* mono, int n_samples) {
  if (!g_spk_started || !mono || n_samples <= 0) return;
  // Half-duplex: never play peer while we are transmitting
  if (g_ptt || g_tx_finishing) return;

  static int32_t agc_q8 = 256 * 4;
  int peak = pcm_peak(mono, n_samples);
  int32_t target_q8 = 256 * 4;
  if (peak > 120) {
    // Aim ~12000; slow AGC so packet edges don't pump volume
    target_q8 = (12000 * 256) / peak;
    if (target_q8 > 256 * 12) target_q8 = 256 * 12;
    if (target_q8 < 256) target_q8 = 256;
  } else if (peak > 30) {
    target_q8 = 256 * 6;
  } else {
    // Near-silent: hold last gain (don't dive and then slam back up)
    target_q8 = agc_q8;
  }
  // Very slow attack/release - packet gaps were AGC-pumping every ~1 s
  agc_q8 = (agc_q8 * 15 + target_q8) / 16;

  // Call volume: 1=0.4x ... 5=1.0x ... 10=2.0x relative to AGC
  int vol = g_call_vol;
  if (vol < 1) vol = 1;
  if (vol > 10) vol = 10;
  int32_t gain_q8 = (agc_q8 * vol) / 5;
  if (gain_q8 > 256 * 20) gain_q8 = 256 * 20;

  int16_t stereo[128];
  size_t total_wr = 0;
  int i = 0;
  while (i < n_samples) {
    int chunk = n_samples - i;
    if (chunk > 64) chunk = 64;
    for (int k = 0; k < chunk; k++) {
      int32_t g = ((int32_t)mono[i + k] * gain_q8) >> 8;
      if (g > 32767) g = 32767;
      if (g < -32768) g = -32768;
      int16_t s = (int16_t)g;
      stereo[k * 2]     = s;
      stereo[k * 2 + 1] = s;
    }
    size_t wr = 0;
    esp_err_t e = i2s_write(I2S_NUM_0, (const char*)stereo,
                            (size_t)chunk * 2 * sizeof(int16_t),
                            &wr, pdMS_TO_TICKS(500));
    if (e != ESP_OK) {
      Serial.printf("[voice] i2s_write err=%d at sample %d\n", (int)e, i);
      break;
    }
    total_wr += wr;
    i += chunk;
  }
  g_last_rx_play_ms = millis();
  static uint32_t last_spk_log;
  if (millis() - last_spk_log > 1500) {
    last_spk_log = millis();
    Serial.printf("[voice] spk n=%d peak=%d gain=%d/256 vol=%d wr=%u\n",
                  n_samples, peak, (int)gain_q8, vol, (unsigned)total_wr);
  }
}

static bool rx_enqueue(const uint8_t* data, size_t len, bool eos,
                       bool from_contact, const char* name) {
  if (len == 0 || len > RX_PKT_MAX) return false;
  if (g_rx_count >= RX_QUEUE_DEPTH) {
    g_rx_tail = (g_rx_tail + 1) % RX_QUEUE_DEPTH;
    g_rx_count--;
  }

  RxVoicePkt& p = g_rx_q[g_rx_head];
  memcpy(p.data, data, len);
  p.len = (uint16_t)len;
  p.eos = eos;
  p.from_contact = from_contact;
  if (name) {
    strncpy(p.name, name, sizeof(p.name) - 1);
    p.name[sizeof(p.name) - 1] = 0;
  } else {
    p.name[0] = 0;
  }

  g_rx_head = (g_rx_head + 1) % RX_QUEUE_DEPTH;
  g_rx_count++;
  return true;
}

static void jitterReset() {
  memset(g_jitter, 0, sizeof(g_jitter));
  g_rx_seq_init  = false;
  g_rx_next_seq  = 0;
  g_rx_stream_ms = 0;
}

static bool jitterInsert(uint8_t seq, const uint8_t* payload, uint16_t len, bool eos) {
  for (int i = 0; i < JITTER_DEPTH; i++) {
    if (g_jitter[i].used && g_jitter[i].seq == seq) return false;
  }
  int slot = -1;
  uint32_t oldest = UINT32_MAX;
  for (int i = 0; i < JITTER_DEPTH; i++) {
    if (!g_jitter[i].used) { slot = i; break; }
    if (g_jitter[i].rx_ms < oldest) {
      oldest = g_jitter[i].rx_ms;
      slot = i;
    }
  }
  if (slot < 0) return false;

  JitterSlot& j = g_jitter[slot];
  j.used  = true;
  j.eos   = eos;
  j.seq   = seq;
  j.len   = len;
  j.rx_ms = millis();
  if (len > sizeof(j.data)) len = sizeof(j.data);
  memcpy(j.data, payload, len);
  j.len = len;

  if (!g_rx_seq_init) {
    g_rx_next_seq  = seq;
    g_rx_seq_init  = true;
    g_rx_stream_ms = millis();
  }
  return true;
}

static int jitterCount() {
  int n = 0;
  for (int i = 0; i < JITTER_DEPTH; i++) if (g_jitter[i].used) n++;
  return n;
}

static bool jitterTakeNext(JitterSlot& out) {
  for (int i = 0; i < JITTER_DEPTH; i++) {
    if (g_jitter[i].used && g_jitter[i].seq == g_rx_next_seq) {
      out = g_jitter[i];
      g_jitter[i].used = false;
      g_rx_next_seq++;
      return true;
    }
  }
  return false;
}

static bool rx_dequeue(RxVoicePkt& out) {
  if (g_rx_count <= 0) return false;
  out = g_rx_q[g_rx_tail];
  g_rx_tail = (g_rx_tail + 1) % RX_QUEUE_DEPTH;
  g_rx_count--;
  return true;
}

// ============================================================
// RX path (half-duplex):
//   c2rx  - jitter only, small stack (~4-6 KB)
//   c2dec - codec2_decode + speaker, large stack (~20-24 KB INTERNAL)
//   c2work- encode while PTT; not concurrent with c2dec (share internal RAM)
// Loop never runs codec2_decode (overflowed at 24 KB with UI overhead).
// ============================================================

static void voiceRxTask(void* /*param*/) {
  Serial.println("[voice] RX task started (jitter only, no codec2)");

  while (true) {
    RxVoicePkt pkt;
    bool any = false;
    while (rx_dequeue(pkt)) {
      any = true;
      if (pkt.len < 2) continue;
      uint8_t flags = pkt.data[0];
      uint8_t seq   = pkt.data[1];
      bool eos      = (flags & VOICE_FLAG_EOS) != 0;
      const uint8_t* payload = pkt.data + 2;
      uint16_t plen = pkt.len - 2;
      jitterInsert(seq, payload, plen, eos);
      Serial.printf("[voice] jitter insert seq=%u len=%u eos=%d depth=%d\n",
                    seq, plen, eos ? 1 : 0, jitterCount());
    }
    vTaskDelay(pdMS_TO_TICKS(any ? 5 : 15));
  }
}

// PCM for decode lives in PSRAM (not on task stack)
static bool ensureRxPcm() {
  if (g_rx_pcm) return true;
  g_rx_pcm = (int16_t*)heap_caps_malloc(
      40 * PCM16_SAMPLES * sizeof(int16_t),
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!g_rx_pcm) {
    g_rx_pcm = (int16_t*)heap_caps_malloc(
        40 * PCM16_SAMPLES * sizeof(int16_t),
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  }
  if (!g_rx_pcm) {
    Serial.println("[voice] RX PCM alloc failed");
    return false;
  }
  Serial.printf("[voice] RX PCM buffer %u B @ %p\n",
                (unsigned)(40 * PCM16_SAMPLES * sizeof(int16_t)), (void*)g_rx_pcm);
  return true;
}

// One packet of decode+play; called only from c2dec task
static void decPlayOne() {
  // Half-duplex: never decode/play while local TX holds the floor
  if (g_call_state != CALL_CONNECTED || g_ptt || g_tx_finishing || !g_c2.ready())
    return;

  bool can_play = false;
  if (jitterCount() >= JITTER_PLAY_THRESH) can_play = true;
  if (g_rx_seq_init && (millis() - g_rx_stream_ms) > JITTER_WAIT_MS &&
      jitterCount() > 0)
    can_play = true;
  if (!can_play) return;

  JitterSlot next;
  if (!jitterTakeNext(next)) {
    // Hole in sequence: wait longer before skip (LoRa loss is common)
    if (g_rx_seq_init && (millis() - g_rx_stream_ms) > JITTER_SKIP_MS &&
        jitterCount() > 0) {
      Serial.printf("[voice] jitter skip missing seq=%u (have %d buffered)\n",
                    g_rx_next_seq, jitterCount());
      g_rx_next_seq++;
      g_rx_stream_ms = millis();  // reset skip timer for next hole
    }
    return;
  }
  g_rx_stream_ms = millis();  // activity keeps skip timer calm

  if (!ensureRxPcm()) return;
  if (!spk_i2s_start()) {
    Serial.println("[voice] RX: speaker start failed");
    return;
  }

  // Decode + play one Codec2 frame at a time (lower peak stack than whole packet)
  const int bpf = g_c2.bytesPerFrame();
  if (bpf <= 0 || !next.data || next.len < (uint16_t)bpf) {
    Serial.println("[voice] RX: bad frame size");
    return;
  }
  int frames = (int)next.len / bpf;
  int played = 0;
  for (int f = 0; f < frames; f++) {
    if (g_ptt || g_tx_finishing || g_call_state != CALL_CONNECTED) break;
    int samples = g_c2.decodeFrame(next.data + f * bpf, g_rx_pcm);
    if (samples <= 0) continue;
    spk_write_mono(g_rx_pcm, samples);
    played += samples;
    // Rare yield only - frequent vTaskDelay caused I2S underrun ticks mid-packet
    if ((f & 15) == 15) vTaskDelay(1);
  }

  {
    static bool logged_hwm = false;
    if (!logged_hwm && played > 0) {
      logged_hwm = true;
      UBaseType_t hwm = uxTaskGetStackHighWaterMark(nullptr);
      Serial.printf(
          "[voice] c2dec after 1st decode: stack_hwm=%u words (~%u B free) "
          "- if <200 words, need bigger stack\n",
          (unsigned)hwm, (unsigned)(hwm * sizeof(StackType_t)));
    }
  }

  if (played > 0) {
    Serial.printf("[voice] RX played seq=%u samples=%d frames=%d eos=%d\n",
                  next.seq, played, frames, next.eos ? 1 : 0);
  }

  if (next.eos) {
    // Drain a little silence then stop - end of talk burst only
    spk_write_silence(320);
    vTaskDelay(pdMS_TO_TICKS(40));
    spk_i2s_stop();
    jitterReset();
    g_last_rx_play_ms = 0;  // leave HEARING promptly after talk-burst end
  }
}

static void voiceDecTask(void* /*param*/) {
  Serial.println("[voice] c2dec started (codec2_decode + speaker)");
  if (!ensureRxPcm()) {
    Serial.println("[voice] c2dec: no PCM buffer, exiting");
    g_dec_worker_run = false;
    g_dec_task = nullptr;
    vTaskDelete(nullptr);
    return;
  }

  while (g_dec_worker_run) {
    if (g_call_state == CALL_CONNECTED && !g_ptt && !g_tx_finishing &&
        g_c2.ready())
      decPlayOne();

    // Between LoRa media packets (~0.96 s audio, then airtime+ACK gap): keep
    // DMA fed with silence so underrun doesn't click. Only stop after a long
    // idle (lost EOS / peer done), not after every packet.
    if (g_spk_started && g_last_rx_play_ms &&
        g_call_state == CALL_CONNECTED && !g_ptt && !g_tx_finishing) {
      uint32_t idle = millis() - g_last_rx_play_ms;
      if (jitterCount() == 0) {
        if (idle < 3000) {
          // ~20 ms of mono silence per loop (~10 ms task period)
          spk_write_silence(320);
        } else {
          spk_i2s_stop();
          g_last_rx_play_ms = 0;
          Serial.println("[voice] c2dec: long idle - speaker off");
        }
      }
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }

  Serial.println("[voice] c2dec exit");
  g_dec_task = nullptr;
  vTaskDelete(nullptr);
}

static StackType_t* allocInternalStack(uint32_t bytes, const char* tag);

// Heap / stack budget dump. Use before/after any heavy alloc so serial logs
// answer: "is internal RAM the bottleneck?" vs "need lower codec mode?".
static void voiceMem(const char* tag) {
  multi_heap_info_t ii{}, is{};
  heap_caps_get_info(&ii, MALLOC_CAP_INTERNAL);
  heap_caps_get_info(&is, MALLOC_CAP_SPIRAM);

  // FreeRTOS task stacks must be INTERNAL (not PSRAM).
  // Half-duplex: one shared HD stack (~18-24 KB) for c2dec XOR c2work; c2rx ~3-4 KB.
  const size_t largest = ii.largest_free_block;
  const size_t budget  = largest;
  const uint32_t need_rx  = 3072;
  const uint32_t need_tx  = 12288;
  const uint32_t need_dec = 18432;
  (void)need_tx;

  UBaseType_t hwm = uxTaskGetStackHighWaterMark(nullptr);
  Serial.printf(
    "[voice-mem] %s\n"
    "  free_heap=%u min_ever=%u\n"
    "  INTERNAL free=%u largest=%u min_ever=%u\n"
    "  SPIRAM   free=%u largest=%u\n"
    "  int_stack_budget=%u  need_c2rx>=%u need_hd>=%u  hd=%u B @ %p  %s\n"
    "  stacks c2=%p voice=%p rx=%p dec=%p  ptt=%d ready=%d state=%d\n"
    "  this_task_hwm=%u words (~%u bytes free on this task stack)\n",
    tag,
    (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(),
    (unsigned)ii.total_free_bytes, (unsigned)largest,
    (unsigned)ii.minimum_free_bytes,
    (unsigned)is.total_free_bytes, (unsigned)is.largest_free_block,
    (unsigned)budget, need_rx, need_dec,
    (unsigned)g_hd_stack_bytes, (void*)g_hd_stack,
    g_hd_stack ? "HD stack held"
               : ((budget >= need_dec) ? "OK to alloc HD"
                                       : "SHORT for HD stack"),
    (void*)g_c2_stack, (void*)g_voice_stack, (void*)g_rx_stack, (void*)g_dec_stack,
    g_ptt ? 1 : 0, g_c2.ready() ? 1 : 0, (int)g_call_state,
    (unsigned)hwm, (unsigned)(hwm * sizeof(StackType_t)));
}

// Try each candidate size; log every skip/fail so serial shows the ceiling.
static StackType_t* allocInternalStackFromList(const uint32_t* cands, int ncand,
                                               size_t budget, const char* tag,
                                               uint32_t* out_bytes) {
  Serial.printf("[voice] %s: pick INTERNAL stack  budget=%u largest_int=%u\n",
                tag, (unsigned)budget,
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  for (int i = 0; i < ncand; i++) {
    uint32_t cand = cands[i] & ~0xFu;
    if (cand > budget) {
      Serial.printf("[voice] %s: skip %u B (>%u budget)\n",
                    tag, (unsigned)cand, (unsigned)budget);
      continue;
    }
    StackType_t* p = allocInternalStack(cand, tag);
    if (p) {
      if (out_bytes) *out_bytes = cand;
      Serial.printf("[voice] %s: chose %u B  remaining_largest=%u\n",
                    tag, (unsigned)cand,
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
      return p;
    }
    Serial.printf("[voice] %s: alloc %u B failed (frag?)\n", tag, (unsigned)cand);
  }
  Serial.printf("[voice] %s: ALL candidates failed  budget=%u\n",
                tag, (unsigned)budget);
  if (out_bytes) *out_bytes = 0;
  return nullptr;
}

static StackType_t* allocTaskStack(uint32_t bytes, const char* tag) {
  StackType_t* p = (StackType_t*)heap_caps_malloc(
      bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (p) {
    Serial.printf("[voice] %s stack %u B in SPIRAM @ %p\n",
                  tag, (unsigned)bytes, (void*)p);
    return p;
  }
  p = (StackType_t*)heap_caps_malloc(
      bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (p) {
    Serial.printf("[voice] %s stack %u B FALLBACK internal @ %p\n",
                  tag, (unsigned)bytes, (void*)p);
  } else {
    Serial.printf("[voice] %s stack ALLOC FAILED (%u B)\n", tag, (unsigned)bytes);
  }
  return p;
}

static void codec2InitTask(void* /*param*/) {
  voiceMem("c2init: before begin");
  bool ok = g_c2.begin();
  voiceMem(ok ? "c2init: after begin OK" : "c2init: after begin FAIL");
  Serial.printf("[voice] codec2 init %s ready=%d heap=%u\n",
                ok ? "OK" : "FAIL", g_c2.ready() ? 1 : 0,
                (unsigned)ESP.getFreeHeap());
  {
    UBaseType_t hwm = uxTaskGetStackHighWaterMark(nullptr);
    Serial.printf("[voice] c2init stack_hwm=%u words (~%u B free)\n",
                  (unsigned)hwm, (unsigned)(hwm * sizeof(StackType_t)));
  }
  // Mark done first; clear task handle last so freeCodec2InitStack never races
  g_c2_init_ok = ok;
  g_c2_init_done = true;
  g_c2_task = nullptr;
  vTaskDelete(nullptr);
}

static StackType_t* allocInternalStack(uint32_t bytes, const char* tag) {
  // Task stacks for codec2 MUST be internal DRAM (not PSRAM).
  StackType_t* p = (StackType_t*)heap_caps_malloc(
      bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (p) {
    Serial.printf("[voice] %s stack %u B INTERNAL @ %p  (after: largest_int=%u)\n",
                  tag, (unsigned)bytes, (void*)p,
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  } else {
    Serial.printf(
        "[voice] %s stack ALLOC FAILED (%u B)  largest_int=%u free_int=%u\n",
        tag, (unsigned)bytes,
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  }
  return p;
}

static void freeCodec2InitStack() {
  // NEVER free the stack under a live c2init task (causes canary/reboot).
  if (g_c2_task) {
    Serial.println("[voice] freeCodec2InitStack: skip - c2init still running");
    return;
  }
  if (g_c2_stack && g_c2_stack == g_hd_stack) {   // borrowed the reserved HD stack
    g_c2_stack = nullptr;
    return;
  }
  if (g_c2_stack) {
    heap_caps_free(g_c2_stack);
    g_c2_stack = nullptr;
  }
}

static bool ensureRxWorker() {
  if (g_rx_task) return true;

  // Do not allocate / free stacks while codec2_create is using c2init stack
  if (g_c2_task) {
    Serial.println("[voice] ensureRxWorker: defer - c2init still running");
    return false;
  }
  if (g_c2_stack) {
    Serial.println("[voice] ensureRxWorker: free idle c2init stack");
    freeCodec2InitStack();
  }
  // Grab large HD stack before small c2rx so we never fragment the big block
  if (g_call_state == CALL_CONNECTED && g_c2.ready() && !g_hd_stack) {
    ensureHdStack();  // may recreate RX if it had to free it - re-check below
  }
  if (g_rx_task) return true;
  voiceMem("ensureRxWorker: before stack alloc (jitter-only c2rx)");

  size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
  size_t budget  = largest;  // jitter task is tiny - leave max free for c2dec later

  // Prefer small RX stacks so half-duplex turnaround can still fit c2dec
  const uint32_t candidates[] = { 4096, 3584, 3072 };
  uint32_t stack_bytes = 0;
  g_rx_stack = allocInternalStackFromList(
      candidates, (int)(sizeof(candidates) / sizeof(candidates[0])),
      budget, "voice-rx", &stack_bytes);

  if (!g_rx_stack) {
    voiceMem("ensureRxWorker: FAILED - no internal stack for c2rx");
    return false;
  }

  g_rx_task = xTaskCreateStaticPinnedToCore(
      voiceRxTask, "c2rx", stack_bytes / sizeof(StackType_t),
      nullptr, 1, g_rx_stack, &g_rx_task_buf, 1);
  if (!g_rx_task) {
    heap_caps_free(g_rx_stack);
    g_rx_stack = nullptr;
    Serial.printf("[voice] c2rx xTaskCreateStatic FAILED (stack %u B)\n",
                  (unsigned)stack_bytes);
    return false;
  }
  Serial.printf("[voice] c2rx started stack=%u B (jitter only)\n",
                (unsigned)stack_bytes);
  voiceMem("ensureRxWorker: OK after create");
  return true;
}

static void stopRxWorker() {
  if (!g_rx_task && !g_rx_stack) return;
  Serial.println("[voice] stopRxWorker");
  // RX task has no run flag - delete and free stack (jitter queue stays)
  if (g_rx_task) {
    vTaskDelete(g_rx_task);
    g_rx_task = nullptr;
  }
  if (g_rx_stack) {
    heap_caps_free(g_rx_stack);
    g_rx_stack = nullptr;
  }
}

// codec2_decode needs a large INTERNAL stack. 16 KB overflows (canary).
// Shared HD pool: ~18 KB min; prefer ~20-24 KB. NEVER take the whole free
// heap - I2S mic/spk DMA also needs contiguous INTERNAL (was 42 KB HD ->
// free_heap~4 KB -> i2s_alloc_dma_buffer failed, no TX audio).
static constexpr uint32_t C2DEC_STACK_MIN  = 18432;  // 18 KB hard floor
static constexpr uint32_t C2DEC_STACK_PREF = 20480;  // 20 KB is enough + leaves DMA room
static constexpr uint32_t C2DEC_STACK_MAX  = 24576;  // hard cap; never larger
static constexpr uint32_t C2TX_STACK_MIN   = 10240;
// Leave room for I2S DMA (mic + spk ~8-16 KB) + small c2rx + heap slack
static constexpr uint32_t INTERNAL_DMA_RESERVE = 16384;
static uint32_t g_dec_fail_until_ms = 0;  // backoff so we don't thrash RX/dec

// Stop decode task only - keep g_hd_stack for the rest of the call.
static void stopDecWorker() {
  if (!g_dec_task) {
    g_dec_stack = nullptr;
    return;
  }
  Serial.println("[voice] stopDecWorker (keep HD stack)");
  g_dec_worker_run = false;
  for (int i = 0; i < 50 && g_dec_task; i++)
    vTaskDelay(pdMS_TO_TICKS(10));
  if (g_dec_task) {
    vTaskDelete(g_dec_task);
    g_dec_task = nullptr;
  }
  g_dec_stack = nullptr;  // alias only; g_hd_stack stays allocated
}

// Stop TX task only - keep g_hd_stack for reverse decode.
static void stopVoiceWorker() {
  if (!g_voice_task) {
    g_voice_stack = nullptr;
    if (g_mic_started) {
      mic_i2s_stop();
      g_mic_started = false;
    }
    return;
  }
  Serial.println("[voice] stopVoiceWorker (keep HD stack)");
  g_voice_worker_run = false;
  // Do NOT clear g_ptt here - that was killing PTT when ensureDecWorker ran
  for (int i = 0; i < 50 && g_voice_task; i++)
    vTaskDelay(pdMS_TO_TICKS(10));
  if (g_voice_task) {
    vTaskDelete(g_voice_task);
    g_voice_task = nullptr;
  }
  g_voice_stack = nullptr;
  if (g_mic_started) {
    mic_i2s_stop();
    g_mic_started = false;
  }
}

static void freeHdStack() {
  // Must only run when neither TX nor decode task is using the buffer.
  stopSelfTestWorker();  // self-test worker also runs on the HD stack (no-op if idle)
  if (g_dec_task || g_voice_task) {
    Serial.println("[voice] freeHdStack: tasks still alive - stop first");
    stopDecWorker();
    stopVoiceWorker();
  }
  if (g_hd_stack && !g_hd_reserved) {   // a boot-reserved stack stays for the next call
    Serial.printf("[voice] freeHdStack %u B @ %p\n",
                  (unsigned)g_hd_stack_bytes, (void*)g_hd_stack);
    heap_caps_free(g_hd_stack);
    g_hd_stack = nullptr;
    g_hd_stack_bytes = 0;
  }
  g_dec_stack = nullptr;
  g_voice_stack = nullptr;
}

// Allocate the shared half-duplex stack once. Call at connect (before c2rx)
// so the largest free INTERNAL block is still intact.
static bool ensureHdStack() {
  if (g_c2_task && g_c2_stack && g_c2_stack == g_hd_stack) {
    Serial.println("[voice] ensureHdStack: codec init is using the reserved stack - defer");
    return false;
  }
  if (g_hd_stack && g_hd_stack_bytes >= C2DEC_STACK_MIN)
    return true;

  // Wait for codec2 init - do not steal its stack or race heap under it
  if (g_c2_task || (g_c2_init_req && !g_c2_init_done)) {
    Serial.println("[voice] ensureHdStack: defer until c2init finishes");
    return false;
  }
  freeCodec2InitStack();

  // Temporarily drop small jitter task so its 3-4 KB can coalesce if adjacent.
  bool had_rx = (g_rx_task != nullptr || g_rx_stack != nullptr);
  if (had_rx) {
    Serial.println("[voice] ensureHdStack: free c2rx for contiguous RAM");
    stopRxWorker();
  }
  // Neither worker may hold the buffer while we (re)alloc
  stopDecWorker();
  stopVoiceWorker();
  vTaskDelay(pdMS_TO_TICKS(5));
  voiceMem("ensureHdStack: before alloc");

  size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
  // Cap budget: leave DMA headroom + never exceed HD max
  size_t budget = largest;
  if (budget > INTERNAL_DMA_RESERVE)
    budget -= INTERNAL_DMA_RESERVE;
  else
    budget = 0;
  if (budget > C2DEC_STACK_MAX)
    budget = C2DEC_STACK_MAX;

  Serial.printf(
      "[voice] ensureHdStack: largest=%u reserve=%u budget=%u (max HD=%u)\n",
      (unsigned)largest, (unsigned)INTERNAL_DMA_RESERVE, (unsigned)budget,
      (unsigned)C2DEC_STACK_MAX);

  uint32_t candidates[8];
  int nc = 0;
  // Fixed sizes only (descending). Do NOT floor(largest) - that ate 42 KB.
  const uint32_t prefs[] = {
      C2DEC_STACK_MAX, C2DEC_STACK_PREF, 19456, 19200, C2DEC_STACK_MIN
  };
  for (unsigned pi = 0; pi < sizeof(prefs) / sizeof(prefs[0]); pi++) {
    uint32_t s = prefs[pi] & ~0xFu;
    if (s > budget || s < C2DEC_STACK_MIN || s > C2DEC_STACK_MAX) continue;
    bool dup = false;
    for (int j = 0; j < nc; j++) if (candidates[j] == s) { dup = true; break; }
    if (!dup) candidates[nc++] = s;
  }
  // Only when RAM is tight (budget < PREF): try largest usable under budget
  if (budget >= C2DEC_STACK_MIN && budget < C2DEC_STACK_PREF) {
    uint32_t floor_sz = ((uint32_t)budget) & ~0xFu;
    if (floor_sz > 64) floor_sz -= 64;
    floor_sz &= ~0xFu;
    if (floor_sz >= C2DEC_STACK_MIN && floor_sz <= budget &&
        floor_sz <= C2DEC_STACK_MAX) {
      bool dup = false;
      for (int j = 0; j < nc; j++) if (candidates[j] == floor_sz) { dup = true; break; }
      if (!dup && nc < 8) candidates[nc++] = floor_sz;
    }
  }
  for (int i = 0; i < nc; i++) {
    for (int j = i + 1; j < nc; j++) {
      if (candidates[j] > candidates[i]) {
        uint32_t t = candidates[i];
        candidates[i] = candidates[j];
        candidates[j] = t;
      }
    }
  }

  uint32_t stack_bytes = 0;
  g_hd_stack = (nc > 0)
      ? allocInternalStackFromList(candidates, nc, budget, "voice-hd", &stack_bytes)
      : nullptr;

  if (!g_hd_stack || stack_bytes < C2DEC_STACK_MIN) {
    if (g_hd_stack) {
      heap_caps_free(g_hd_stack);
      g_hd_stack = nullptr;
    }
    g_hd_stack_bytes = 0;
    if (had_rx) ensureRxWorker();
    g_dec_fail_until_ms = millis() + 2000;
    static uint32_t last_fail_log;
    if (millis() - last_fail_log > 2000) {
      last_fail_log = millis();
      voiceMem("ensureHdStack: FAILED");
      Serial.printf(
          "[voice] DIAG: need >=%u B contiguous INTERNAL for shared HD stack; "
          "largest=%u\n",
          (unsigned)C2DEC_STACK_MIN, (unsigned)largest);
    }
    return false;
  }

  g_hd_stack_bytes = stack_bytes;
  g_dec_fail_until_ms = 0;
  Serial.printf("[voice] HD stack held %u B @ %p (shared c2dec/c2work)\n",
                (unsigned)g_hd_stack_bytes, (void*)g_hd_stack);
  if (had_rx) ensureRxWorker();
  voiceMem("ensureHdStack: OK");
  return true;
}

// Large-stack decode task. Half-duplex: never steals the TX path while PTT.
static bool ensureDecWorker() {
  if (g_dec_task) return true;

  // Talking / finishing TX: leave HD stack for encode
  if (g_ptt || g_tx_finishing || g_voice_task) {
    return false;
  }
  if (g_dec_fail_until_ms && (int32_t)(millis() - g_dec_fail_until_ms) < 0)
    return false;

  freeCodec2InitStack();
  stopVoiceWorker();  // task only; HD buffer retained

  if (!ensureHdStack()) {
    return false;
  }

  g_dec_stack = g_hd_stack;
  g_dec_worker_run = true;
  g_dec_task = xTaskCreateStaticPinnedToCore(
      voiceDecTask, "c2dec", g_hd_stack_bytes / sizeof(StackType_t),
      nullptr, 1, g_dec_stack, &g_dec_task_buf, 1);
  if (!g_dec_task) {
    g_dec_worker_run = false;
    g_dec_stack = nullptr;
    g_dec_fail_until_ms = millis() + 2000;
    Serial.printf("[voice] c2dec xTaskCreateStatic FAILED (stack %u B)\n",
                  (unsigned)g_hd_stack_bytes);
    return false;
  }

  Serial.printf("[voice] c2dec started stack=%u B internal (shared HD)\n",
                (unsigned)g_hd_stack_bytes);
  ensureRxWorker();
  voiceMem("ensureDecWorker: OK after create");
  return true;
}

static bool ensureVoiceWorker() {
  if (g_voice_task) return true;

  freeCodec2InitStack();
  // Half-duplex: stop decode (same HD buffer reused for encode)
  stopDecWorker();
  spk_i2s_stop();
  voiceMem("ensureVoiceWorker: before HD reuse");

  if (!ensureHdStack()) {
    voiceMem("ensureVoiceWorker: FAILED - no HD stack");
    return false;
  }
  if (g_hd_stack_bytes < C2TX_STACK_MIN) {
    voiceMem("ensureVoiceWorker: FAILED - HD stack too small for TX");
    return false;
  }

  uint32_t stack_bytes = g_hd_stack_bytes;
  g_voice_stack = g_hd_stack;

  uint32_t words = stack_bytes / sizeof(StackType_t);
  g_voice_worker_run = true;
  g_voice_task = xTaskCreateStaticPinnedToCore(
      voiceWorkerTask, "c2work", words,
      nullptr, 1,
      g_voice_stack, &g_voice_task_buf, 1);

  if (!g_voice_task) {
    g_voice_worker_run = false;
    g_voice_stack = nullptr;  // HD buffer retained for retry / decode
    Serial.printf("[voice] c2work xTaskCreateStatic FAILED (stack %u B)\n",
                  (unsigned)stack_bytes);
    return false;
  }
  Serial.printf("[voice] c2work started stack=%u B (shared HD)\n",
                (unsigned)stack_bytes);
  voiceMem("ensureVoiceWorker: OK after create");
  return true;
}

// Mic bring-up shared by the call TX worker and the voice self-test:
// MCLK must be running before ES7210 register config, then drain the
// settle / DC transient. Runs on a worker task (blocking ~0.5 s).
static bool mic_bringup(int* settle_peak_out) {
  if (!mic_i2s_start()) return false;

  vTaskDelay(pdMS_TO_TICKS(50));
  es7210_config();
  vTaskDelay(pdMS_TO_TICKS(50));

  // Flush settle / DC transient (mono ALL_LEFT frames)
  static int16_t settle[512];
  size_t junk = 0;
  int settle_peak = 0;
  for (int i = 0; i < 12; i++) {
    if (i2s_read(I2S_NUM_1, (char*)settle, sizeof(settle),
                 &junk, pdMS_TO_TICKS(50)) == ESP_OK) {
      int n = (int)(junk / sizeof(int16_t));
      for (int j = 0; j < n; j++) {
        int a = settle[j];
        if (a < 0) a = -a;
        if (a > settle_peak) settle_peak = a;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
  if (settle_peak_out) *settle_peak_out = settle_peak;
  return true;
}

// DC block + soft clip in place (what the call does to every mic frame before
// Codec2). dc_acc is the caller's one-pole DC state. Returns frame peak.
static int mic_dc_block_clip(int16_t* buf, int n, int32_t* dc_acc) {
  int peak = 0;
  for (int i = 0; i < n; i++) {
    int32_t x = buf[i];
    // one-pole DC estimate
    *dc_acc += (x - (*dc_acc >> 8));
    x -= (*dc_acc >> 8);
    if (x > 30000) x = 30000;
    if (x < -30000) x = -30000;
    buf[i] = (int16_t)x;
    int a = (int)x;
    if (a < 0) a = -a;
    if (a > peak) peak = a;
  }
  return peak;
}

static void voiceWorkerTask(void* /*param*/) {
  Serial.printf("[voice] worker start  heap=%u  largest_int=%u\n",
                (unsigned)ESP.getFreeHeap(),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

  while (g_voice_worker_run) {
    if (!g_c2.ready()) {
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }

    // Only encode while we are CONNECTED and PTT is held
    if (g_call_state != CALL_CONNECTED || !g_ptt) {
      if (g_mic_started) {
        mic_i2s_stop();
        g_mic_started = false;
        Serial.println("[voice] mic stopped (not connected or PTT released)");
      }
      if (g_flush_req) {
        g_flush_req = false;
        if (g_pending_len == 0 && g_c2.flush()) {
          int n = (int)g_c2.packetLen();
          if (n > 0 && n <= (int)sizeof(g_pending_pkt)) {
            memcpy(g_pending_pkt, g_c2.packetData(), n);
            g_pending_eos = true;
            g_pending_len = n;
          }
          g_c2.clearPacket();
        }
      }
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }

    // Final flush requested from key() on PTT release
    if (g_flush_req) {
      g_flush_req = false;
      if (g_pending_len == 0 && g_c2.flush()) {
        int n = (int)g_c2.packetLen();
        if (n > 0 && n <= (int)sizeof(g_pending_pkt)) {
          memcpy(g_pending_pkt, g_c2.packetData(), n);
          g_pending_eos = true;
          g_pending_len = n;
        }
        g_c2.clearPacket();
      }
      vTaskDelay(pdMS_TO_TICKS(5));
      continue;
    }

    // First time we see PTT while CONNECTED: start I2S + ES7210
    if (!g_mic_started) {
      Serial.printf("[voice] starting mic I2S  to=%s\n", g_target.name);

      int settle_peak = 0;
      if (!mic_bringup(&settle_peak)) {
        Serial.println("[voice] mic_i2s_start failed");
        g_ptt = false;
        vTaskDelay(pdMS_TO_TICKS(50));
        continue;
      }
      Serial.printf("[voice] mic settle peak=%d (want >> 100 if mic live)\n",
                    settle_peak);

      if (!g_frame) {
        Serial.println("[voice] FATAL: g_frame is null");
        g_ptt = false;
        mic_i2s_stop();
        continue;
      }

      g_mic_started = true;
      Serial.println("[voice] mic ready");
      continue;
    }

    if (!g_frame) {
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }

    if (g_pending_len != 0) {
      vTaskDelay(pdMS_TO_TICKS(5));
      continue;
    }

    size_t br = 0;
    const size_t need = FRAME_SAMPLES_16K * sizeof(int16_t);
    esp_err_t err = i2s_read(I2S_NUM_1, (char*)g_frame, need,
                             &br, pdMS_TO_TICKS(80));

    if (err != ESP_OK || br < need) {
      static uint32_t last_rd_err;
      if (millis() - last_rd_err > 1000) {
        last_rd_err = millis();
        Serial.printf("[voice] mic i2s_read err=%d br=%u need=%u\n",
                      (int)err, (unsigned)br, (unsigned)need);
      }
      continue;
    }

    // DC block + soft clip. Hardware PGA is already high; avoid extra xgain
    // that clips and wrecks Codec2 (sounds like static).
    {
      static int32_t dc_acc = 0;
      int peak = mic_dc_block_clip(g_frame, FRAME_SAMPLES_16K, &dc_acc);
      static uint32_t last_pk;
      if (millis() - last_pk > 500) {
        last_pk = millis();
        Serial.printf("[voice] mic peak=%d\n", peak);
      }
    }

    if (g_c2.encode16k(g_frame, FRAME_SAMPLES_16K)) {
      int n = (int)g_c2.packetLen();
      if (n > 0 && n <= (int)sizeof(g_pending_pkt)) {
        memcpy(g_pending_pkt, g_c2.packetData(), n);
        g_pending_eos = false;
        g_pending_len = n;
        Serial.printf("[voice] packet ready %d bytes\n", n);
      }
      g_c2.clearPacket();
    }
  }

  if (g_mic_started) {
    mic_i2s_stop();
    g_mic_started = false;
  }
  g_voice_task = nullptr;
  vTaskDelete(nullptr);
}

static void es_w(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(g_es_addr);
  Wire.write(reg); Wire.write(val);
  Wire.endTransmission();
}
static uint8_t es_r(uint8_t reg) {
  Wire.beginTransmission(g_es_addr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return 0xFF;
  if (Wire.requestFrom((uint8_t)g_es_addr, (uint8_t)1) != 1) return 0xFF;
  return Wire.read();
}

static void i2c_scan() {
  Serial.println("[voice] I2C scan:");
  for (uint8_t a = 1; a < 0x77; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) {
      Serial.printf("[voice]   0x%02X ACK\n", a);
    }
  }
}

static bool es7210_probe() {
  pinMode(BOARD_POWERON, OUTPUT);
  digitalWrite(BOARD_POWERON, HIGH);
  delay(50);
  i2c_scan();
  for (uint8_t a = 0x40; a <= 0x43; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) { g_es_addr = a; return true; }
  }
  return false;
}

// T-Deck / CYPHER-M8K ES7210 bring-up (ESP-ADF es7210.c + LilyGo Microphone.ino).
//
// Bug we hit: reg01=0x34 leaves ADC34 clocks gated off. ESP-ADF mic_select for
// MIC3|MIC4 does update_reg_bit(CLOCK_OFF, mask=0x15, 0) - without that, MIC3/4
// power/gain can look correct on I2C but SDOUT stays digital silence (peak=0).
// Physical dual MEMS on T-Deck family need MIC3|MIC4 clocks + power.
static bool es7210_config() {
  // --- es7210_adc_init ---
  es_w(0x00, 0xFF); es_w(0x00, 0x41);          // reset
  es_w(0x01, 0x3F);                             // all clocks off
  es_w(0x09, 0x30); es_w(0x0A, 0x30);           // time control
  es_w(0x23, 0x2A); es_w(0x22, 0x0A);           // ADC12 HPF
  es_w(0x20, 0x0A); es_w(0x21, 0x2A);           // ADC34 HPF
  es_w(0x08, 0x14);                             // slave (clear master bit)
  es_w(0x40, 0x43);                             // analog / VMID
  es_w(0x41, 0x70); es_w(0x42, 0x70);           // MIC12 + MIC34 bias 2.87 V
  es_w(0x07, 0x20);                             // OSR
  // 16 kHz @ MCLK=4.096 MHz (256xfs): coeff row {4096000,16000,...} -> reg02=0xC1
  es_w(0x02, 0xC1);
  es_w(0x04, 0x01); es_w(0x05, 0x00);           // LRCK div

  // 16-bit I2S normal
  es_w(0x11, 0x60);
  es_w(0x12, 0x00);

  // --- es7210_start + mic_select(MIC1|2|3|4) ---
  // CLOCK_OFF: clear 0x0B (MIC12) and 0x15 (MIC34) from 0x3F -> 0x20
  // (0x34 left bit2+bit4 set -> ADC34 stayed off -> silence)
  es_w(0x01, 0x20);
  es_w(0x06, 0x00);                             // power-down off
  es_w(0x40, 0x43);
  es_w(0x47, 0x08); es_w(0x48, 0x08);           // MIC1/2 power
  es_w(0x49, 0x08); es_w(0x4A, 0x08);           // MIC3/4 power

  // Power domains then enable PGA (bit4) + gain nibble
  es_w(0x4B, 0xFF); es_w(0x4C, 0xFF);
  es_w(0x4B, 0x00);                             // MIC12 up
  es_w(0x4C, 0x00);                             // MIC34 up
  // LilyGo: MIC1|2 @ 0 dB, MIC3|4 @ 37.5 dB (GAIN_37_5DB ~ 0x0E)
  es_w(0x43, 0x10);
  es_w(0x44, 0x10);
  es_w(0x45, 0x10 | (g_mic_gain & 0x0F));       // PGA on + gain (G in the self-test)
  es_w(0x46, 0x10 | (g_mic_gain & 0x0F));

  es_w(0x14, 0x00); es_w(0x15, 0x00);           // unmute
  es_w(0x12, 0x00);                             // SDOUT active
  es_w(0x01, 0x20);                             // clocks stay enabled

  uint8_t r01 = es_r(0x01), r45 = es_r(0x45), r4c = es_r(0x4C);
  Serial.printf(
      "[voice] ES7210 cfg @0x%02X reg01=0x%02X (want 0x20) reg45=0x%02X reg4C=0x%02X\n",
      g_es_addr, r01, r45, r4c);
  if (r01 != 0x20)
    Serial.printf("[voice] WARN: reg01=0x%02X - ADC clocks may still be gated\n", r01);
  return true;
}

// Mic I2S: true mono 16 kHz. ALL_LEFT on ESP32 legacy I2S still packs stereo
// slots (L,L,L,L...) so a 640-sample read is only ~20 ms of real time while
// Codec2 expects 40 ms -> half-speed / garbled decode on the far end.
// ONLY_LEFT delivers one sample per period = correct 16 kHz mono.
// Pins match LilyGo BOARD_ES7210_* (CYPHER-M8K same).
static bool mic_i2s_start() {
  // Ignore "not installed" on first call
  i2s_driver_uninstall(I2S_NUM_1);

  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX);
  cfg.sample_rate = 16000;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  cfg.channel_format = I2S_CHANNEL_FMT_ONLY_LEFT;
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  cfg.dma_buf_count = 8;
  cfg.dma_buf_len = 256;
  cfg.use_apll = false;
  cfg.tx_desc_auto_clear = true;
  cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
  cfg.bits_per_chan = I2S_BITS_PER_CHAN_16BIT;

  esp_err_t err = i2s_driver_install(I2S_NUM_1, &cfg, 0, NULL);
  if (err != ESP_OK) {
    g_mic_err = (int)err;
    g_mic_dma_free = heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    g_mic_dma_big  = heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    Serial.printf("[voice] mic i2s_driver_install failed: %d (%s) dma free %u largest %u\n", (int)err,
                  esp_err_to_name(err), (unsigned)g_mic_dma_free, (unsigned)g_mic_dma_big);
    return false;
  }

  i2s_pin_config_t pins = {};
  pins.mck_io_num = ES_MCLK;   // 48 - BOARD_ES7210_MCLK
  pins.bck_io_num = ES_SCK;    // 47 - BOARD_ES7210_SCK
  pins.ws_io_num = ES_LRCK;    // 21 - BOARD_ES7210_LRCK
  pins.data_out_num = I2S_PIN_NO_CHANGE;
  pins.data_in_num = ES_DIN;   // 14 - BOARD_ES7210_DIN
  i2s_set_pin(I2S_NUM_1, &pins);
  i2s_zero_dma_buffer(I2S_NUM_1);
  Serial.println("[voice] mic I2S started (16k ONLY_LEFT mono, T-Deck/CYPHER-M8K)");
  return true;
}

static void mic_i2s_stop() { i2s_driver_uninstall(I2S_NUM_1); }

// -- Control helpers -------------------------------------------

bool VoiceScreen::sendVoiceControl(UITask& ui, const ContactInfo& to, uint8_t ctrl) {
  if (!ui.mesh) return false;
  uint8_t framed[4];
  framed[0] = VOICE_FLAG_CTRL | (ctrl & 0x0F);
  framed[1] = 0; // seq unused for control
  bool ok = ui.mesh->sendVoiceToContact(to, framed, 2, false);
  Serial.printf("[voice] CTRL %u -> %s ok=%d\n", ctrl, to.name, ok ? 1 : 0);
  return ok;
}

void VoiceScreen::endCall(UITask& ui, bool send_end) {
  if (g_call_state == CALL_IDLE && !g_ptt && !g_incoming) {
    // Still tear down any leftover workers (safe re-entry)
    stopVoiceWorker();
    stopDecWorker();
    freeHdStack();
    spk_i2s_stop();
    return;
  }

  if (send_end && g_has_target &&
      (g_call_state == CALL_CONNECTED || g_call_state == CALL_OUTGOING)) {
    sendVoiceControl(ui, g_target, VOICE_CTRL_END);
  }

  g_ptt = false;
  g_tx_finishing = false;
  g_flush_req = false;
  g_call_state = CALL_IDLE;
  g_incoming = false;
  g_incoming_name[0] = 0;
  g_has_caller = false;
  g_accept_retx = false;
  g_accept_retx_count = 0;
  g_accept_last_ms = 0;
  g_packets_sent = g_packets_acked = g_packets_lost = 0;
  g_tx_seq = 0;
  g_voice_ack_idx = 0;
  g_last_rx_play_ms = 0;
  g_call_connected_ms = 0;
  memset(g_voice_acks, 0, sizeof(g_voice_acks));
  g_pending_len = 0;
  g_pending_eos = false;
  _auto_invite = false;
  jitterReset();
  // Drain RX queue
  g_rx_head = g_rx_tail = g_rx_count = 0;
  stopVoiceWorker();
  stopDecWorker();
  freeHdStack();
  stopRxWorker();
  if (g_mic_started) {
    mic_i2s_stop();
    g_mic_started = false;
  }
  spk_i2s_stop();
  if (g_c2.ready()) g_c2.clearPacket();
  strcpy(_status, "Call ended");
  Serial.println("[voice] call ended (cleanup done)");
}

// Private helpers (beta block only - non-beta stubs after #endif below)
bool VoiceScreen::startCodec2Init(const char* status_while) {
  if (g_c2.ready()) return true;
  if (g_c2_init_req) return true; // already spinning

  g_c2_init_req  = true;
  g_c2_init_done = false;
  g_c2_init_ok   = false;
  voiceMem("startCodec2Init: before c2init stack");
  // codec2_create is stack-heavy (FFT tables / mode setup); 12 KB can overflow.
  const uint32_t stack_bytes = 16384;
  if (!g_c2_stack && g_hd_reserved && g_hd_stack && g_hd_stack_bytes >= stack_bytes &&
      !g_dec_task && !g_voice_task && !selfTestBusy()) {
    g_c2_stack = g_hd_stack;          // idle boot-reserved stack: no second 16 KB block needed
    Serial.println("[voice] c2init borrows the reserved HD stack");
  }
  if (!g_c2_stack)
    g_c2_stack = allocInternalStack(stack_bytes, "c2init");
  if (!g_c2_stack) {
    strcpy(_status, "No internal stack");
    g_c2_init_req = false;
    voiceMem("startCodec2Init: FAILED c2init stack");
    Serial.println(
        "[voice] DIAG: cannot alloc 16 KB INTERNAL for codec2_create task.\n"
        "  Codec2 object can live in PSRAM; the *init task stack* cannot.");
    return false;
  }
  g_c2_task = xTaskCreateStaticPinnedToCore(
      codec2InitTask, "c2init",
      stack_bytes / sizeof(StackType_t),
      nullptr, 1, g_c2_stack, &g_c2_task_buf, 1);
  if (!g_c2_task) {
    strcpy(_status, "Init task failed");
    g_c2_init_req = false;
    return false;
  }
  if (status_while) {
    strncpy(_status, status_while, sizeof(_status) - 1);
    _status[sizeof(_status) - 1] = 0;
  }
  return true;
}

void VoiceScreen::onConnectedMedia() {
  // Order matters for INTERNAL RAM:
  //  1) finish codec2 init (temp stack, free only after task exits)
  //  2) grab large HD stack once (c2dec XOR c2work for whole call)
  //  3) small c2rx last so it cannot fragment the big block
  // Do NOT free/alloc other stacks while c2init is running.
  g_call_connected_ms = millis();
  g_tx_finishing = false;
  g_ptt = false;
  if (!g_c2.ready()) {
    startCodec2Init("Preparing audio...");
    // tick1s: free c2init stack -> HD -> c2rx after init completes
    return;
  }
  freeCodec2InitStack();  // safe: no live c2init task
  if (!ensureHdStack()) {
    Serial.println("[voice] onConnected: HD stack delayed - will retry on media");
  }
  ensureRxWorker();
  strcpy(_status, "Listening - ENTER to talk");
}

void VoiceScreen::handleCallControl(UITask& ui, uint8_t ctrl,
                                    const char* from_name, float snr,
                                    const ContactInfo* from) {
  Serial.printf("[voice] CTRL RX %u from=%s state=%d\n",
                ctrl, from_name ? from_name : "?", (int)g_call_state);

  switch (ctrl) {
  case VOICE_CTRL_INVITE:
    // Already busy with a call - BUSY the inviter (not our peer target)
    if (g_call_state == CALL_CONNECTED || g_call_state == CALL_OUTGOING ||
        g_call_state == CALL_INCOMING) {
      if (from)
        sendVoiceControl(ui, *from, VOICE_CTRL_BUSY);
      return;
    }
    // A real call wins over the voice self-test: stop it (mic/speaker/worker
    // released) before ringing so the normal Accept/Decline flow takes over.
    if (_selftest) selfTestEndForCall();
    g_call_state = CALL_INCOMING;
    g_incoming = true;
    g_incoming_snr = snr;
    strncpy(g_incoming_name, from_name ? from_name : "?", sizeof(g_incoming_name) - 1);
    g_incoming_name[sizeof(g_incoming_name) - 1] = 0;
    g_call_start_ms = millis();
    if (from) {
      g_caller = *from;
      g_has_caller = true;
      g_target = *from;
      g_has_target = true;
    } else {
      g_has_caller = false;
    }
    snprintf(_status, sizeof(_status), "Incoming: %s", g_incoming_name);
    if (!ui.hw.isDisplayOn()) ui.hw.displayOn();
    ui.hw.kickActivity();
    ui.hw.beep(1400, 80);
    // Stay on current screen - UITask draws global Accept/Decline overlay
    ui.requestDraw();
    break;

  case VOICE_CTRL_ACCEPT:
    // Idempotent: OUTGOING -> CONNECTED; ignore if already connected
    Serial.printf("[voice] ACCEPT rx state=%d from=%s\n",
                  (int)g_call_state, from_name ? from_name : "?");
    if (g_call_state == CALL_OUTGOING) {
      g_call_state = CALL_CONNECTED;
      g_incoming = false;
      g_accept_retx = false;
      g_call_connected_ms = millis();
      g_packets_sent = g_packets_acked = g_packets_lost = 0;
      g_tx_seq = 0;
      memset(g_voice_acks, 0, sizeof(g_voice_acks));
      if (from) {
        g_target = *from;
        g_has_target = true;
      }
      onConnectedMedia();
      ui.hw.beep(1800, 40);
      strcpy(_status, "Listening - ENTER to talk");
      ui.requestDraw();
      Serial.println("[voice] remote ACCEPTED - media enabled");
    } else if (g_call_state == CALL_CONNECTED) {
      // Peer retransmitting ACCEPT (or we already connected) - stop our retx
      g_accept_retx = false;
      ui.requestDraw();
    } else {
      Serial.printf("[voice] ACCEPT ignored (state=%d)\n", (int)g_call_state);
    }
    break;

  case VOICE_CTRL_DECLINE:
  case VOICE_CTRL_BUSY:
  case VOICE_CTRL_END:
    if (g_call_state != CALL_IDLE) {
      endCall(ui, false);
      if (ctrl == VOICE_CTRL_BUSY)
        strcpy(_status, "Busy");
      else if (ctrl == VOICE_CTRL_DECLINE)
        strcpy(_status, "Declined");
      else
        strcpy(_status, "Remote ended");
      ui.requestDraw();
    }
    break;
  }
}

#endif // MESHDECK_BETA

#ifndef MESHDECK_BETA
// Stubs so stable builds link when UITask / Contacts reference the API
bool VoiceScreen::startCodec2Init(const char* status_while) {
  (void)status_while; return false;
}
void VoiceScreen::onConnectedMedia() {}
void VoiceScreen::onPacketSent(uint32_t tag, uint16_t len, bool eos) {
  (void)tag; (void)len; (void)eos;
}
void VoiceScreen::onPacketAcked(uint32_t tag, bool eos) {
  (void)tag; (void)eos;
}
void VoiceScreen::checkVoiceAcks() {}
#endif

void VoiceScreen::enter() {
#ifdef MESHDECK_BETA
  g_ptt = false;
  g_tx_finishing = false;
  _hwok = es7210_probe();
  if (_selftest) {
    selfTestEnter();
    return;
  }

  if (g_has_target && ui.mesh) {
    ContactInfo c;
    if (ui.mesh->getContactByIdx((uint32_t)g_contact_idx, c) &&
        memcmp(c.id.pub_key, g_target.id.pub_key, 6) == 0) {
      g_target = c;
    }
  }

  if (_auto_invite && g_call_state == CALL_IDLE && g_has_target) {
    _auto_invite = false;
    beginOutboundInvite();
  } else if (g_call_state == CALL_INCOMING) {
    snprintf(_status, sizeof(_status), "Incoming: %s", g_incoming_name);
  } else if (g_call_state == CALL_CONNECTED) {
    if (g_c2.ready())
      strcpy(_status, "Listening - ENTER to talk");
    else
      strcpy(_status, "Preparing audio...");
  } else if (g_call_state == CALL_OUTGOING) {
    snprintf(_status, sizeof(_status), "Calling %s...", g_target.name);
  } else if (!g_has_target) {
    strcpy(_status, "Start from Contacts > Call");
  } else if (!_hwok) {
    snprintf(_status, sizeof(_status), "To: %s (no mic)", g_target.name);
  } else {
    snprintf(_status, sizeof(_status), "Ready - ENTER to redial");
  }

  Serial.printf("[voice] enter hwok=%d target=%s state=%d ready=%d auto=%d vol=%d\n",
                _hwok ? 1 : 0,
                g_has_target ? g_target.name : "(none)",
                (int)g_call_state,
                g_c2.ready() ? 1 : 0,
                _auto_invite ? 1 : 0,
                g_call_vol);
#else
  strcpy(_status, "beta build only");
#endif
}

void VoiceScreen::leave() {
#ifdef MESHDECK_BETA
  // Leaving the call UI always hangs up so the next call starts clean.
  Serial.printf("[voice] leave state=%d ptt=%d\n",
                (int)g_call_state, g_ptt ? 1 : 0);
  if (_selftest) selfTestLeave();  // stop worker, free PSRAM; HD stack freed below
  if (g_call_state != CALL_IDLE || g_incoming || g_ptt) {
    endCall(ui, true);
  } else {
    stopVoiceWorker();
    stopDecWorker();
    freeHdStack();
    stopRxWorker();
    spk_i2s_stop();
  }
  _auto_invite = false;
#else
  (void)0;
#endif
}

void VoiceScreen::draw() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
#ifdef MESHDECK_BETA
  if (_selftest) {
    selfTestDraw(c);
    return;
  }
#endif
  ui.drawStatusBar("Voice Call");

#ifndef MESHDECK_BETA
  c.setTextColor(C_YELLOW);
  c.setCursor(12, 70);
  c.print("Experimental - flash the beta");
  c.setCursor(12, 86);
  c.print("build to enable voice calls.");
  return;
#else
  if (g_call_state == CALL_INCOMING || g_incoming) {
    drawIncomingOverlay(c);
    return;
  }

  const int left = 12;
  int y = STATUS_H + 6;

  // Peer name
  c.setTextColor(C_FG_DIM);
  c.setCursor(left, y);
  c.print("With");
  c.setTextSize(2);
  c.setTextColor(g_has_target ? C_ACCENT : C_RED);
  c.setCursor(left, y + 14);
  if (g_has_target) {
    char name[18];
    ellipsize(name, sizeof(name), g_target.name);
    c.print(name);
  } else {
    c.print("(none)");
  }
  c.setTextSize(1);
  y += 36;

  // Big half-duplex state
  c.setTextSize(2);
  if (g_call_state == CALL_OUTGOING) {
    c.setTextColor(C_YELLOW);
    c.setCursor(left, y);
    c.print("RINGING");
  } else if (g_ptt) {
    c.setTextColor(C_RED);
    c.setCursor(left, y);
    c.print("TALKING");
  } else if (g_tx_finishing) {
    c.setTextColor(C_ORANGE);
    c.setCursor(left, y);
    c.print("SENDING");
  } else if (peerRecentlyTalking()) {
    // Do not use g_spk_started - I2S can stay open briefly; HEARING is play-window only
    c.setTextColor(C_GREEN);
    c.setCursor(left, y);
    c.print("HEARING");
  } else if (g_call_state == CALL_CONNECTED) {
    c.setTextColor(C_GREEN);
    c.setCursor(left, y);
    c.print("LISTEN");
  } else {
    c.setTextColor(C_FG);
    c.setCursor(left, y);
    c.print("IDLE");
  }
  c.setTextSize(1);
  y += 22;

  c.setTextColor(C_FG);
  c.setCursor(left, y);
  {
    char st[sizeof(_status)];
    ellipsize(st, sizeof(st), _status);  // ASCII-only + truncate for GFX font
    c.print(st);
  }
  y += 16;

  // Volume bar (RX)
  if (g_call_state == CALL_CONNECTED || g_call_state == CALL_OUTGOING) {
    c.setTextColor(C_FG_DIM);
    c.setCursor(left, y);
    c.print("Vol");
    int bar_x = 48;
    int bar_w = SCREEN_W - bar_x - 40;
    c.drawRect(bar_x, y - 1, bar_w, 12, C_FG_FAINT);
    int fill = (bar_w - 2) * g_call_vol / 10;
    if (fill > 0)
      c.fillRect(bar_x + 1, y, fill, 10, C_ACCENT);
    c.setTextColor(C_FG);
    c.setCursor(bar_x + bar_w + 6, y);
    c.printf("%d", g_call_vol);
    y += 16;
  }

  // Call timer + stats
  if (g_call_state == CALL_CONNECTED && g_call_connected_ms) {
    uint32_t sec = (millis() - g_call_connected_ms) / 1000;
    c.setTextColor(C_FG_DIM);
    c.setCursor(left, y);
    c.print("Call");
    c.setTextColor(C_FG);
    c.setCursor(70, y);
    c.printf("%lu:%02lu", (unsigned long)(sec / 60), (unsigned long)(sec % 60));
    y += 13;
  }
  if (g_ptt && g_ptt_start_ms) {
    uint32_t sec = (millis() - g_ptt_start_ms) / 1000;
    c.setTextColor(C_FG_DIM);
    c.setCursor(left, y);
    c.print("PTT");
    c.setTextColor(C_RED);
    c.setCursor(70, y);
    c.printf("%lu s  (release ENTER)", (unsigned long)sec);
    y += 13;
  }
  if (g_packets_sent > 0) {
    c.setTextColor(C_FG_DIM);
    c.setCursor(left, y);
    c.print("Pkts");
    c.setTextColor(g_packets_lost ? C_YELLOW : C_GREEN);
    c.setCursor(70, y);
    c.printf("%d ok / %d sent", g_packets_acked, g_packets_sent);
    if (g_packets_lost) c.printf("  lost %d", g_packets_lost);
    y += 13;
  }

  c.setTextColor(C_FG_DIM);
  c.setCursor(left, y);
  c.print("Mode");
  c.setTextColor(C_FG);
  c.setCursor(70, y);
  c.print("Half-duplex PTT  Codec2 1200");
  y += 13;

  // Help footer
  const int helpY = SCREEN_H - 48;
  c.drawFastHLine(0, helpY - 4, SCREEN_W, C_FG_FAINT);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, helpY);
  if (g_call_state == CALL_CONNECTED) {
    if (g_ptt)
      c.print("ENTER  stop talking  (then waits to send)");
    else if (g_tx_finishing)
      c.print("Sending buffered speech over LoRa...");
    else
      c.print("ENTER  talk   +/-  volume");
  } else if (g_call_state == CALL_OUTGOING) {
    c.print("ENTER or BACK  cancel ring");
  } else {
    c.print("Contacts > Call... to dial");
  }
  c.setCursor(6, helpY + 12);
  c.print("BACK  hang up & leave");
  c.setCursor(6, helpY + 24);
  c.print("One talks at a time ~1s LoRa bursts");
#endif
}

bool VoiceScreen::key(uint8_t k) {
#ifdef MESHDECK_BETA
  if (_selftest) return selfTestKey(k);

  // Decline (also handled globally by UITask overlay)
  if ((g_call_state == CALL_INCOMING || g_incoming) &&
      (k == 'n' || k == 'N' || k == 0x1B)) {
    rejectInbound(true);
    return true;
  }

  // Accept (also handled globally by UITask overlay)
  if ((g_call_state == CALL_INCOMING || g_incoming) &&
      (k == 0x0D || k == ' ')) {
    acceptInbound();
    return true;
  }

  // RX volume anytime on call screen
  if (k == '+' || k == '=' || k == ']') {
    if (g_call_vol < 10) g_call_vol++;
    snprintf(_status, sizeof(_status), "Volume %d/10", g_call_vol);
    ui.requestDraw();
    return true;
  }
  if (k == '-' || k == '_' || k == '[') {
    if (g_call_vol > 1) g_call_vol--;
    snprintf(_status, sizeof(_status), "Volume %d/10", g_call_vol);
    ui.requestDraw();
    return true;
  }

  // ESC / N hang up (stay on screen with status - BACK leaves)
  if ((k == 0x1B || k == 'n' || k == 'N') &&
      (g_call_state == CALL_OUTGOING || g_call_state == CALL_CONNECTED)) {
    if (g_ptt) {
      g_ptt = false;
      g_tx_finishing = true;
      g_flush_req = true;
    }
    endCall(ui, true);
    strcpy(_status, "Call ended");
    ui.requestDraw();
    return true;
  }

  // Main ENTER / Space / T - PTT toggle
  if (k == 0x0D || k == ' ' || k == 't' || k == 'T') {
    if (g_call_state == CALL_INCOMING) return true;

    if (g_call_state == CALL_OUTGOING) {
      endCall(ui, true);
      strcpy(_status, "Call cancelled");
      ui.requestDraw();
      return true;
    }

    if (g_call_state == CALL_IDLE) {
      if (!g_has_target) {
        strcpy(_status, "Start from Contacts > Call");
        ui.requestDraw();
        return true;
      }
      if (!beginOutboundInvite()) {
        ui.requestDraw();
        return true;
      }
      ui.requestDraw();
      return true;
    }

    if (g_call_state == CALL_CONNECTED) {
      if (!g_c2.ready()) {
        startCodec2Init("Preparing audio...");
        ui.requestDraw();
        return true;
      }
      if (!g_ptt) {
        // Wait for previous burst to finish sending
        if (g_tx_finishing || g_pending_len > 0 || countOpenVoiceAcks() > 0) {
          strcpy(_status, "Wait - still sending...");
          ui.requestDraw();
          return true;
        }
        if (!_hwok) {
          strcpy(_status, "No mic - RX only");
          ui.requestDraw();
          return true;
        }
        if (!g_frame) {
          g_frame = (int16_t*)heap_caps_malloc(
              FRAME_SAMPLES_16K * sizeof(int16_t),
              MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
          if (!g_frame) {
            strcpy(_status, "No audio buffer");
            ui.requestDraw();
            return true;
          }
        }

        // Half-duplex: seize floor - stop speaker/decode immediately
        stopDecWorker();
        spk_i2s_stop();
        g_last_rx_play_ms = 0;

        g_c2.clearPacket();
        g_pending_len  = 0;
        g_pending_eos  = false;
        g_flush_req    = false;
        g_tx_finishing = false;
        g_ptt_start_ms = millis();
        g_ptt = true;

        if (!ensureVoiceWorker()) {
          g_ptt = false;
          strcpy(_status, "Voice worker failed");
          ui.requestDraw();
          return true;
        }
        strcpy(_status, "Talking - ENTER when done");
        Serial.println("[voice] PTT ON (half-duplex floor)");
        ui.hw.beep(1400, 25);
      } else {
        // Release floor: stop capture, flush remaining frames as EOS packet
        Serial.println("[voice] PTT OFF -> buffer & send");
        g_ptt = false;
        g_tx_finishing = true;
        g_flush_req = true;
        strcpy(_status, "Sending...");
      }
      ui.requestDraw();
      return true;
    }
  }
#endif
  return false;
}

bool VoiceScreen::nav(NavEvent e) {
#ifdef MESHDECK_BETA
  if (e == NAV_SELECT) {
    return key(0x0D);
  }
  if (_selftest && (e == NAV_LEFT || e == NAV_RIGHT))   // Codec2 mode chooser
    return selfTestPickMode((int)_st_sel + (e == NAV_RIGHT ? 1 : -1));
  if (e == NAV_UP) {
    if (g_call_vol < 10) g_call_vol++;
    snprintf(_status, sizeof(_status), "Volume %d/10", g_call_vol);
    ui.requestDraw();
    return true;
  }
  if (e == NAV_DOWN) {
    if (g_call_vol > 1) g_call_vol--;
    snprintf(_status, sizeof(_status), "Volume %d/10", g_call_vol);
    ui.requestDraw();
    return true;
  }
  if (e == NAV_BACK) {
    // Hang up and leave screen (leave() also cleans up if go/back path)
    if (g_ptt) {
      g_ptt = false;
      g_tx_finishing = false;
      g_flush_req = false;
    }
    if (g_call_state != CALL_IDLE || g_incoming)
      endCall(ui, true);
    return false;  // let UITask::back() run (leave + previous screen)
  }
#endif
  return false;
}

void VoiceScreen::tick1s() {
#ifdef MESHDECK_BETA
  // Self-test reaps its own Codec2 init first (no c2rx needed for a local test)
  if (_selftest) pollSelfTest();

  // Wait until c2init task has fully exited (handle cleared) before freeing stack
  if (g_c2_init_req && g_c2_init_done && !g_c2_task) {
    freeCodec2InitStack();
    g_c2_init_req = false;

    if (g_c2_init_ok && g_c2.ready()) {
      // Prefer HD stack while free blocks are still large, then jitter task
      if (g_call_state == CALL_CONNECTED)
        ensureHdStack();
      ensureRxWorker();  // may already be running
      if (g_call_state == CALL_CONNECTED) {
        // Lazy c2dec: only if listening (not PTT) and jitter already has data
        if (!g_ptt && jitterCount() > 0)
          ensureDecWorker();
        strcpy(_status, "Listening - ENTER to talk");
      } else if (g_call_state == CALL_OUTGOING) {
        // keep ringing status
      } else {
        strcpy(_status, "Ready");
      }
      ui.requestDraw();
    } else {
      strcpy(_status, "Codec2 init failed");
      ui.requestDraw();
    }
  }

  // Ring timeout
  if (g_call_state == CALL_OUTGOING &&
      (millis() - g_call_start_ms) > CALL_RING_TIMEOUT_MS) {
    Serial.println("[voice] ring timeout");
    endCall(ui, true);
    strcpy(_status, "No answer");
    ui.requestDraw();
  }
  if (g_call_state == CALL_INCOMING &&
      (millis() - g_call_start_ms) > CALL_RING_TIMEOUT_MS) {
    // Missed: clear overlay, no reject DM (saves airtime)
    Serial.println("[voice] incoming ring timeout");
    endCall(ui, false);
    strcpy(_status, "Missed call");
    ui.toast("Missed voice call", C_YELLOW);
    ui.requestDraw();
  }

  // Callee: retransmit ACCEPT until peer is clearly up (media heard) or max tries.
  // Stop once we are listening and codec is ready + a few seconds elapsed.
  if (g_accept_retx && g_call_state == CALL_CONNECTED &&
      g_call_connected_ms &&
      (millis() - g_call_connected_ms) > 8000) {
    g_accept_retx = false;
  }
  if (g_accept_retx && g_call_state == CALL_CONNECTED && g_has_target &&
      g_accept_retx_count < ACCEPT_RETX_MAX &&
      (millis() - g_accept_last_ms) >= ACCEPT_RETX_MS) {
    g_accept_last_ms = millis();
    g_accept_retx_count++;
    Serial.printf("[voice] ACCEPT retx %u/%u -> %s\n",
                  (unsigned)g_accept_retx_count, (unsigned)ACCEPT_RETX_MAX,
                  g_target.name);
    sendVoiceControl(ui, g_target, VOICE_CTRL_ACCEPT);
    if (g_accept_retx_count >= ACCEPT_RETX_MAX) {
      g_accept_retx = false;
      Serial.println("[voice] ACCEPT retx exhausted");
    }
  }

  checkVoiceAcks();

  // Only arm "missed" if a talk burst fully failed (0 acks) - not after good calls
  if (!g_ptt && !g_tx_finishing && g_pending_len == 0 &&
      g_packets_sent > 0 && g_packets_acked == 0 && !g_missed_pending &&
      g_call_state == CALL_CONNECTED) {
    bool any_open = false;
    for (int i = 0; i < VOICE_ACK_SLOTS; i++) {
      if (g_voice_acks[i].tag && !g_voice_acks[i].acked && !g_voice_acks[i].timed_out)
        any_open = true;
    }
    if (!any_open)
      missedCallArmFromSession();
  }

  if (g_missed_pending &&
      g_missed_sends < MISSED_CALL_MAX_SENDS &&
      (g_missed_last_try == 0 ||
       millis() - g_missed_last_try >= MISSED_CALL_RETRY_MS)) {
    missedCallSendOnce(ui);
    ui.requestDraw();
  }
#endif
}

// -- Call lifecycle (Contacts -> Call... / global ring UI) --
void VoiceScreen::prepareOutbound(const ContactInfo& to) {
#ifdef MESHDECK_BETA
  g_target = to;
  g_has_target = true;
  g_contact_idx = 0;
  if (ui.mesh) {
    for (int i = 0; i < ui.mesh->getNumContacts(); i++) {
      ContactInfo c;
      if (ui.mesh->getContactByIdx(i, c) &&
          memcmp(c.id.pub_key, to.id.pub_key, 6) == 0) {
        g_target = c;
        g_contact_idx = i;
        break;
      }
    }
  }
  _auto_invite = true;
  snprintf(_status, sizeof(_status), "Calling %s...", g_target.name);
#else
  (void)to;
#endif
}

bool VoiceScreen::beginOutboundInvite() {
#ifdef MESHDECK_BETA
  if (g_call_state != CALL_IDLE) return false;
  if (!g_has_target) {
    strcpy(_status, "No contact");
    return false;
  }
  // Refresh path; refuse multi-hop mesh (voice max 1 hop)
  if (ui.mesh) {
    if (ContactInfo* live =
            ui.mesh->lookupContactByPubKey(g_target.id.pub_key, 6)) {
      g_target = *live;
    }
    if (!ui.mesh->canVoiceCallContact(g_target)) {
      uint8_t hops = MyMesh::voiceHopCount(g_target.out_path_len);
      snprintf(_status, sizeof(_status), "Too far (%u hops, max %u)",
               (unsigned)hops, (unsigned)MyMesh::VOICE_MAX_HOPS);
      ui.toast("Call limited to 1 hop", C_YELLOW);
      return false;
    }
  }
  // INVITE is 2 bytes - no Codec2 / workers / DMA yet
  if (!sendVoiceControl(ui, g_target, VOICE_CTRL_INVITE)) {
    strcpy(_status, "Invite failed");
    return false;
  }
  g_call_state = CALL_OUTGOING;
  g_call_start_ms = millis();
  g_packets_sent = g_packets_acked = g_packets_lost = 0;
  memset(g_voice_acks, 0, sizeof(g_voice_acks));
  snprintf(_status, sizeof(_status), "Calling %s...", g_target.name);
  ui.hw.beep(1200, 30);
  Serial.println("[voice] INVITE sent - waiting for ACCEPT");
  return true;
#else
  strcpy(_status, "beta build only");
  return false;
#endif
}

void VoiceScreen::acceptInbound() {
#ifdef MESHDECK_BETA
  if (g_call_state != CALL_INCOMING && !g_incoming) return;

  if (g_has_caller) {
    g_target = g_caller;
    g_has_target = true;
  } else if (!g_has_target && ui.mesh && g_incoming_name[0]) {
    for (int i = 0; i < ui.mesh->getNumContacts(); i++) {
      ContactInfo c;
      if (ui.mesh->getContactByIdx(i, c) &&
          strncmp(c.name, g_incoming_name, 31) == 0) {
        g_target = c;
        g_has_target = true;
        g_contact_idx = i;
        break;
      }
    }
  }

  g_incoming = false;
  if (!g_has_target) {
    Serial.println("[voice] ACCEPT not sent - no target contact!");
    strcpy(_status, "Accept failed (no contact)");
    ui.requestDraw();
    return;
  }

  // Refresh live path/secret before signaling (snapshot from INVITE can be stale)
  if (ui.mesh) {
    if (ContactInfo* live =
            ui.mesh->lookupContactByPubKey(g_target.id.pub_key, 6)) {
      g_target = *live;
    }
  }

  // Send ACCEPT, space on air, then again. Do NOT start Codec2 yet - heavy
  // init can starve the radio TX queue right when the caller needs this packet.
  bool ok1 = sendVoiceControl(ui, g_target, VOICE_CTRL_ACCEPT);
  vTaskDelay(pdMS_TO_TICKS(200));
  bool ok2 = sendVoiceControl(ui, g_target, VOICE_CTRL_ACCEPT);
  Serial.printf("[voice] ACCEPT TX to %s ok=%d/%d\n", g_target.name, ok1 ? 1 : 0, ok2 ? 1 : 0);

  g_call_state = CALL_CONNECTED;
  g_call_start_ms = millis();
  g_call_connected_ms = millis();
  g_packets_sent = g_packets_acked = g_packets_lost = 0;
  g_tx_seq = 0;
  memset(g_voice_acks, 0, sizeof(g_voice_acks));
  g_accept_retx = true;
  g_accept_retx_count = 0;
  g_accept_last_ms = millis();

  // Let mesh TX drain before codec2 stacks / workers compete for RAM/CPU
  vTaskDelay(pdMS_TO_TICKS(100));
  onConnectedMedia();
  ui.hw.beep(1800, 40);
  Serial.printf("[voice] ACCEPT -> CONNECTED with %s\n", g_target.name);
  ui.requestDraw();
#else
  (void)0;
#endif
}

void VoiceScreen::rejectInbound(bool send_dm) {
#ifdef MESHDECK_BETA
  const ContactInfo* who = nullptr;
  if (g_has_caller) who = &g_caller;
  else if (g_has_target) who = &g_target;

  if (who) {
    sendVoiceControl(ui, *who, VOICE_CTRL_DECLINE);
    if (send_dm)
      ui.sendDM(who->id.pub_key, REJECT_DM_TEXT);
  }
  endCall(ui, false);
  strcpy(_status, "Declined");
  ui.requestDraw();
#else
  (void)send_dm;
#endif
}

bool VoiceScreen::hasIncomingCall() const {
#ifdef MESHDECK_BETA
  return g_call_state == CALL_INCOMING || g_incoming;
#else
  return false;
#endif
}

bool VoiceScreen::isInCall() const {
#ifdef MESHDECK_BETA
  return g_call_state != CALL_IDLE;
#else
  return false;
#endif
}

void VoiceScreen::drawIncomingOverlay(GFXcanvas16& c) {
#ifdef MESHDECK_BETA
  const int mw = SCREEN_W - 24;
  const int mh = 120;
  const int mx = 12;
  const int my = (SCREEN_H - mh) / 2;

  // dim full screen
  c.fillRect(0, 0, SCREEN_W, SCREEN_H, (uint16_t)((C_BG >> 1) & 0x7BEF));

  c.fillRoundRect(mx, my, mw, mh, 10, C_BG_RAISED);
  c.drawRoundRect(mx, my, mw, mh, 10, C_GREEN);

  c.setTextSize(1);
  c.setTextColor(C_GREEN);
  c.setCursor(mx + 14, my + 12);
  c.print("Incoming call");

  c.setTextSize(2);
  c.setTextColor(C_FG);
  c.setCursor(mx + 14, my + 36);
  {
    char lab[22];
    ellipsize(lab, sizeof(lab), g_incoming_name[0] ? g_incoming_name
                       : (g_has_caller ? g_caller.name : "?"));
    c.print(lab);
  }

  c.setTextSize(1);
  c.setTextColor(C_FG_DIM);
  c.setCursor(mx + 14, my + 68);
  c.printf("SNR %.1f dB", g_incoming_snr);

  c.setTextColor(C_ACCENT);
  c.setCursor(mx + 14, my + 88);
  c.print("ENTER Accept   N Decline");
#else
  (void)c;
#endif
}

void VoiceScreen::pushRxVoice(const uint8_t* data, size_t len, bool eos,
                              const char* from_name, float snr,
                              const ContactInfo* from) {
#ifdef MESHDECK_BETA
  if (!data || len == 0 || len > RX_PKT_MAX) return;

  const char* who = (from_name && from_name[0]) ? from_name
                    : (from ? from->name : "?");

  // Control packets are handled immediately (no jitter)
  if (len >= 2 && (data[0] & VOICE_FLAG_CTRL)) {
    uint8_t ctrl = data[0] & 0x0F;
    handleCallControl(ui, ctrl, who, snr, from);
    return;
  }

  // Media while we are still RINGING: peer accepted / is talking but ACCEPT
  // control was lost - complete the handshake so we leave RING.
  if (g_call_state == CALL_OUTGOING) {
    Serial.println("[voice] media while OUTGOING - treating as ACCEPT");
    handleCallControl(ui, VOICE_CTRL_ACCEPT, who, snr, from);
  }

  // Media packets only accepted while CONNECTED
  if (g_call_state != CALL_CONNECTED) {
    // Treat first media packet while idle as an implicit INVITE
    // (backward compatibility with pure-PTT peers)
    if (g_call_state == CALL_IDLE && !g_ptt) {
      handleCallControl(ui, VOICE_CTRL_INVITE, who, snr, from);
    }
    // Still buffer nothing until accepted
    return;
  }

  // Hearing peer media means the handshake completed both ways - stop ACCEPT retx
  g_accept_retx = false;

  if (!ensureRxWorker()) {
    Serial.printf("[voice] RX worker unavailable - drop len=%u from=%s\n",
                  (unsigned)len, who);
    return;
  }

  if (!rx_enqueue(data, len, eos, true, who)) {
    Serial.printf("[voice] RX queue full - drop len=%u from=%s\n",
                  (unsigned)len, who);
    return;
  }

  // First inbound media while listening: start decode worker (lazy, half-duplex)
  if (!g_ptt && !g_tx_finishing && g_c2.ready())
    ensureDecWorker();

  Serial.printf("[voice] RX queued len=%u eos=%d from=%s snr=%.1f depth=%d\n",
                (unsigned)len, eos ? 1 : 0, who, snr, g_rx_count);

  static uint32_t last_draw_ms = 0;
  if (eos || millis() - last_draw_ms > 300) {
    last_draw_ms = millis();
    if (!g_ptt) {
      snprintf(_status, sizeof(_status), "RX %s%s", who, eos ? " (end)" : "");
    }
    ui.requestDraw();
  }
#else
  (void)data; (void)len; (void)eos; (void)from_name; (void)snr; (void)from;
#endif
}

#ifdef MESHDECK_BETA

void VoiceScreen::onPacketAcked(uint32_t tag, bool eos) {
  if (tag == 0) return;

  for (int i = 0; i < VOICE_ACK_SLOTS; i++) {
    VoiceAckSlot& s = g_voice_acks[i];
    if (s.tag != tag) continue;

    // Late ACK after we already timed out - still count delivery
    if (s.acked) return;
    if (s.timed_out) {
      s.timed_out = false;
      if (g_packets_lost > 0) g_packets_lost--;
    }
    s.acked = true;
    g_packets_acked++;
    uint32_t rtt = millis() - s.sent_ms;
    Serial.printf("[voice] ACK tag=%u seq=%u rtt=%u ms eos=%d acked=%d lost=%d\n",
                  tag, s.seq, rtt, eos ? 1 : 0,
                  g_packets_acked, g_packets_lost);
    ui.requestDraw();
    if (g_missed_pending && g_has_target &&
        memcmp(g_missed_prefix, g_target.id.pub_key, 6) == 0) {
      missedCallClear();
    }
    return;
  }
  // Control INVITE/ACCEPT also get mesh ACKs but never register slots - quiet.
  Serial.printf("[voice] ACK untracked tag=%u (ctrl or recycled slot)\n", tag);
}

void VoiceScreen::checkVoiceAcks() {
  uint32_t now = millis();
  bool changed = false;

  for (int i = 0; i < VOICE_ACK_SLOTS; i++) {
    VoiceAckSlot& s = g_voice_acks[i];
    if (s.tag == 0 || s.acked || s.timed_out) continue;
    if (now - s.sent_ms < VOICE_ACK_TIMEOUT_MS) continue;

    // Defer RETX while user still holds PTT (keeps air free for original TX + ACK)
    if (g_ptt && s.retx < VOICE_MAX_RETX) {
      s.sent_ms = now;  // extend wait until PTT ends
      continue;
    }

    // One retx - MeshCore assigns a *new* tag; must store it or ACK never matches
    if (s.retx < VOICE_MAX_RETX && ui.mesh && g_has_target) {
      s.data[0] |= VOICE_FLAG_RETX;
      s.retx++;
      uint32_t new_tag = 0;
      bool ok = ui.mesh->sendVoiceToContact(g_target, s.data, s.len, s.eos,
                                            true, &new_tag);
      if (ok && new_tag) {
        s.tag = new_tag;
        s.sent_ms = now;
      }
      Serial.printf("[voice] RETX seq=%u tag=%u eos=%d ok=%d\n",
                    s.seq, s.tag, s.eos ? 1 : 0, ok ? 1 : 0);
      continue;
    }

    s.timed_out = true;
    g_packets_lost++;
    Serial.printf("[voice] TIMEOUT seq=%u tag=%u acked=%d lost=%d\n",
                  s.seq, s.tag, g_packets_acked, g_packets_lost);
    changed = true;
  }

  if (changed) {
    snprintf(_status, sizeof(_status), "Lost %d / sent %d", g_packets_lost, g_packets_sent);
    ui.requestDraw();
  }
}

void VoiceScreen::pollPTT() {
  if (!ui.mesh || !g_has_target) return;
  if (g_call_state != CALL_CONNECTED) return;

  int n = g_pending_len;
  if (n <= 0) {
    // Finished flushing: return to listen mode (half-duplex)
    if (g_tx_finishing && !g_ptt && countOpenVoiceAcks() == 0) {
      g_tx_finishing = false;
      stopVoiceWorker();  // stop TX task; HD stack reused by c2dec
      freeCodec2InitStack();
      strcpy(_status, "Listening - ENTER to talk");
      // Prefer starting decode promptly if peer already sent
      if (jitterCount() > 0 && g_c2.ready())
        ensureDecWorker();
      ui.requestDraw();
    }
    return;
  }

  // Stop-and-wait: 1 media datagram in flight (ACK needs quiet RX)
  if (countOpenVoiceAcks() >= VOICE_MAX_INFLIGHT)
    return;

  bool eos = g_pending_eos;

  // Codec payload cap: req = 4 + n must be <= 168 -> n <= 164 (see Codec2Engine)
  uint8_t framed[182];
  if (n > 162) n = 162;  // 27x6 max theoretical; engine uses 24x6=144
  framed[0] = eos ? VOICE_FLAG_EOS : 0x00;
  framed[1] = g_tx_seq++;
  memcpy(framed + 2, g_pending_pkt, n);
  uint16_t framed_len = (uint16_t)(2 + n);

  bool ok = ui.mesh->sendVoiceToContact(g_target, framed, framed_len, eos);
  static uint8_t fail_streak = 0;

  if (ok) {
    fail_streak = 0;
    g_packets_sent++;
    int idx = (g_voice_ack_idx + VOICE_ACK_SLOTS - 1) % VOICE_ACK_SLOTS;
    VoiceAckSlot& s = g_voice_acks[idx];
    s.seq = framed[1];
    s.len = framed_len;
    s.eos = eos;
    s.retx = 0;
    memcpy(s.data, framed, framed_len);

    Serial.printf("[voice] packet #%d %u B eos=%d seq=%u inflight=%d\n",
                  g_packets_sent, (unsigned)n, eos ? 1 : 0, framed[1],
                  countOpenVoiceAcks());
    g_pending_len = 0;

    if (eos) {
      // Floor released: stop TX task; shared HD stack ready for peer decode
      stopVoiceWorker();
      g_ptt = false;
      g_tx_finishing = true;
      strcpy(_status, "Sent - listening...");
      ui.requestDraw();
    }
  } else {
    Serial.println("[voice] sendVoiceToContact failed");
    g_tx_seq--;
    // Avoid infinite "SENDING" if packet is still too big or radio rejects
    if (++fail_streak >= 5) {
      fail_streak = 0;
      g_pending_len = 0;
      g_ptt = false;
      g_tx_finishing = false;
      stopVoiceWorker();
      strcpy(_status, "Send failed - try again");
      ui.requestDraw();
    }
  }
}

// Light kick from the UI loop - real decode is on c2dec.
// Never start c2dec while TX holds the floor.
void VoiceScreen::pollRxPlayback() {
  if (g_call_state != CALL_CONNECTED || g_ptt || g_tx_finishing) return;
  ensureRxWorker();
  if (g_c2.ready() && jitterCount() > 0)
    ensureDecWorker();
}

void VoiceScreen::onPacketSent(uint32_t tag, uint16_t len, bool eos) {
  VoiceAckSlot& s = g_voice_acks[g_voice_ack_idx];
  s.tag       = tag;
  s.sent_ms   = millis();
  s.len       = len;
  s.eos       = eos;
  s.acked     = false;
  s.timed_out = false;
  s.retx      = 0;
  g_voice_ack_idx = (g_voice_ack_idx + 1) % VOICE_ACK_SLOTS;
  Serial.printf("[voice] registered tag=%u len=%u eos=%d\n", tag, len, eos ? 1 : 0);
}

void VoiceScreen::onTargetAdvert(const ContactInfo& contact) {
  if (!g_missed_pending) return;
  if (memcmp(contact.id.pub_key, g_missed_prefix, 6) != 0) return;
  if (g_missed_sends < MISSED_CALL_MAX_SENDS) {
    if (g_missed_last_try != 0 && millis() - g_missed_last_try < 15000)
      return;
    missedCallSendOnce(ui);
    ui.requestDraw();
  }
}
#endif

#ifdef MESHDECK_BETA
// ============================================================
// Voice self-test (Settings -> Voice self-test), single device.
//
// Record ~3 s of 16 kHz mono from the ES7210 mic exactly like PTT does
// (mic_bringup + DC block/clip), Codec2-encode it into the same packets a
// call sends (encode16k / flush / packetData, FRAMES_PER_PKT per packet),
// decode those packets (decodePacket) and play them through the call's
// speaker path (spk_i2s_start / spk_write_mono, call volume + AGC).
// Nothing is transmitted. Work runs on one worker task using the call's
// shared HD stack (ensureHdStack); the UI only polls volatile progress.
//
// Mode chooser: once a recording exists, the same recording can be re-encoded
// in the other compiled-in Codec2 modes (700C .. 3200) to compare sound and
// airtime. 1200 (what calls use) always goes through the call's own engine
// (g_c2, FRAMES_PER_PKT per packet). The other modes use a temporary Codec2
// instance (state in PSRAM) created and destroyed by the worker for each run,
// fed through the call's 16 <-> 8 kHz conversion, packed as many whole frames
// as fit in a call packet's codec payload. Stack (xtensa -fstack-usage plus
// the VLAs, deepest path): 2400/3200 ~15 KB, 1200/1300/1600 ~17.6 KB, 700C
// ~18 KB (its decoder's phase synthesis), codec2_create ~12.5 KB. So all but
// 700C need no more than a call's 1200 decoder; 700C only runs when the HD
// stack is the full 20 KB boot reserve (normal case), not an 18-19 KB fallback.
//
// Task lifetime: the worker parks itself with vTaskSuspend once done (mic
// and speaker already released). The UI deletes it from the same core while
// it is suspended, so FreeRTOS frees it immediately and the HD stack / TCB
// can be reused or freed right away.
// ============================================================

static constexpr int ST_FRAMES   = 3000 / Codec2Engine::FRAME_MS;         // 75 x 40 ms
static constexpr int ST_SAMPLES  = ST_FRAMES * FRAME_SAMPLES_16K;        // 48000 @ 16 kHz
static constexpr int ST_MIN_FRAMES = 5;                                  // 0.2 s before early stop
static constexpr int ST_MAX_PKTS = (ST_FRAMES + Codec2Engine::FRAMES_PER_PKT - 1) /
                                   Codec2Engine::FRAMES_PER_PKT;         // 4
static constexpr int ST_PKT_MAX  = Codec2Engine::FRAMES_PER_PKT * 8;     // bpf <= 8 (begin())

// Mode chooser. A call packet carries at most 164 codec bytes (Codec2Engine.h:
// sendRequest data_len <= 168, minus the 4-byte voice header).
static constexpr int ST_C2_PAYLOAD_MAX = 164;
static constexpr int ST_BPF_MAX  = 8;                  // largest frame: 3200 / 1600
static constexpr int ST_SPF_MAX  = Codec2Engine::PCM8_SAMPLES;   // 320 @ 8 kHz (40 ms)
// Codec bytes for one take in any mode: 20 ms modes give 2 x ST_FRAMES frames
static constexpr int ST_C2_BYTES = 2 * ST_FRAMES * ST_BPF_MAX;   // 1200
static constexpr int ST_PKT_SLOTS =                    // 3200: 150 frames / 20 = 8
    (2 * ST_FRAMES + ST_C2_PAYLOAD_MAX / ST_BPF_MAX - 1) / (ST_C2_PAYLOAD_MAX / ST_BPF_MAX);
static_assert(ST_C2_BYTES >= ST_MAX_PKTS * ST_PKT_MAX, "1200 packet layout must fit");
static_assert(ST_PKT_SLOTS >= ST_MAX_PKTS, "packet length slots");

// spf = 8 kHz samples per frame, bits = bits per frame (Codec2's own figures;
// the worker checks them against codec2_samples/bits_per_frame).
struct StMode { int c2mode; const char* name; uint32_t min_stack; int spf; int bits; };
// Keys 1-7 pick these, left/right steps through them. "Raw" is not a codec:
// it plays the recording back uncompressed (16 kHz), to tell the microphone
// and speaker apart from Codec2 when judging the sound.
static constexpr StMode ST_MODES[] = {
  { CODEC2_MODE_700C, "700C", C2DEC_STACK_PREF, 320, 28 }, { CODEC2_MODE_1200, "1200", 0, 320, 48 },
  { CODEC2_MODE_1300, "1300", 0, 320, 52 }, { CODEC2_MODE_1600, "1600", 0, 320, 64 },
  { CODEC2_MODE_2400, "2400", 0, 160, 48 }, { CODEC2_MODE_3200, "3200", 0, 160, 64 },
  { -1, "Raw", 0, 320, 0 },
};
static constexpr int ST_NMODES    = sizeof(ST_MODES) / sizeof(ST_MODES[0]);
static constexpr int ST_MODE_CALL = 1;                 // the mode calls use
static constexpr int ST_MODE_RAW  = ST_NMODES - 1;     // no codec: the recording as captured
static_assert(ST_MODES[ST_MODE_CALL].c2mode == Codec2Engine::MODE, "calls use 1200");

// A mode's packing, known before anything is recorded (same rule as the
// worker: 1200 packs like a call, the others as many frames as fit).
static void stModeSpec(int i, int& fms, int& bits, int& bpf, int& fpp) {
  const StMode& m = ST_MODES[i];
  fms  = m.spf / 8;
  bits = m.bits;
  bpf  = (m.bits + 7) / 8;
  if (bpf <= 0) { fpp = 0; return; }   // Raw: not packed or sent
  fpp  = (i == ST_MODE_CALL) ? Codec2Engine::FRAMES_PER_PKT : ST_C2_PAYLOAD_MAX / bpf;
}

// RECORD = record, code in the chosen mode, play. RECODE = code the same
// recording in the chosen mode, play. PLAY = replay the decoded audio.
enum : uint8_t { ST_JOB_NONE = 0, ST_JOB_RECORD, ST_JOB_PLAY, ST_JOB_RECODE };
enum : uint8_t {
  ST_IDLE = 0, ST_PREP, ST_MIC, ST_RECORD, ST_ENCODE, ST_DECODE, ST_PLAY, ST_DONE, ST_ERROR
};
enum : uint8_t {
  ST_ERR_NONE = 0, ST_ERR_NOMIC, ST_ERR_CODEC, ST_ERR_CODEC_RAM, ST_ERR_NOMEM,
  ST_ERR_STACK, ST_ERR_TASK, ST_ERR_MIC_I2S, ST_ERR_MIC_DATA, ST_ERR_ENCODE, ST_ERR_SPK,
  ST_ERR_MODE, ST_ERR_MODE_STACK
};

static volatile uint8_t g_st_phase    = ST_IDLE;
static volatile uint8_t g_st_err      = ST_ERR_NONE;
static volatile bool    g_st_abort    = false;   // UI -> worker: stop now
static volatile bool    g_st_stop_rec = false;   // UI -> worker: end recording early
static volatile bool    g_st_done     = false;   // worker -> UI: finished and parked
static volatile int     g_st_level    = 0;       // live peak (record / playback)
static volatile int     g_st_progress = 0;       // frames recorded / coded / played
static volatile int     g_st_frames   = 0;       // frames recorded this take
static volatile bool    g_st_mic_on   = false;   // mic I2S installed by the worker
static uint8_t          g_st_job      = ST_JOB_NONE;
static TaskHandle_t     g_st_task     = nullptr;
static bool selfTestBusy() { return g_st_task != nullptr; }
static StaticTask_t*    g_st_tcb      = nullptr; // internal heap, only while a task exists

static volatile bool    g_st_take_ok  = false;   // worker -> UI: g_st_pcm holds a recording
static volatile bool    g_st_coded    = false;   // worker -> UI: g_st_out + results ready
static volatile int     g_st_prog_total = 0;     // frames to encode / decode (progress bar)
static uint8_t          g_st_job_mode = ST_MODE_CALL;  // UI -> worker, set before launch only
static struct CODEC2*   g_st_cx       = nullptr; // worker's temporary instance (non-1200)

// PSRAM, allocated on first record, freed on leave
static int16_t* g_st_pcm  = nullptr;  // mic PCM (kept, so every mode codes the same take)
static int16_t* g_st_out  = nullptr;  // decoded PCM of the last coded mode
static uint8_t* g_st_c2   = nullptr;  // codec bytes (1200: packets at ST_PKT_MAX stride)
static int16_t* g_st_tmp8 = nullptr;  // one 8 kHz frame (non-1200 modes)

// Results: written by the worker before g_st_coded, read by the UI after
static int      g_st_out_samples = 0;
static int      g_st_npkts       = 0;
static uint16_t g_st_pkt_len[ST_PKT_SLOTS];
static int      g_st_c2_bytes    = 0;
static int      g_st_rec_peak    = 0;
static uint8_t  g_st_take_gain   = 0x08;   // mic gain the current take was recorded at
static uint8_t  g_st_res_mode    = ST_MODE_CALL;  // index into ST_MODES
static int      g_st_res_spf = 0, g_st_res_bpf = 0, g_st_res_bits = 0;
static int      g_st_res_fpp = 0, g_st_res_frames = 0;  // frames per packet / in the take
// UI side, from the results above
static bool     g_st_have_result = false;
static uint32_t g_st_air_full_ms = 0, g_st_air_total_ms = 0;
static uint32_t g_st_air_per_s_ms = 0;   // airtime per second of speech

// -- worker side ---------------------------------------------------------

static bool stRecord() {
  g_st_phase = ST_MIC;
  int settle_peak = 0;
  if (!mic_bringup(&settle_peak)) {
    g_st_err = ST_ERR_MIC_I2S;
    return false;
  }
  g_st_mic_on = true;
  Serial.printf("[voice-test] mic settle peak=%d\n", settle_peak);

  g_st_phase = ST_RECORD;
  const size_t need = FRAME_SAMPLES_16K * sizeof(int16_t);
  int32_t dc_acc = 0;
  int frames = 0, peak_all = 0;
  bool stalled = false;
  while (frames < ST_FRAMES && !g_st_abort &&
         !(g_st_stop_rec && frames >= ST_MIN_FRAMES)) {
    int16_t* dst = g_st_pcm + frames * FRAME_SAMPLES_16K;
    size_t got = 0;
    int dry = 0;
    while (got < need && !g_st_abort) {
      size_t br = 0;
      esp_err_t e = i2s_read(I2S_NUM_1, (char*)dst + got, need - got,
                             &br, pdMS_TO_TICKS(100));
      if (e != ESP_OK || br == 0) {
        if (++dry >= 10) { stalled = true; break; }   // ~1 s without samples
        continue;
      }
      got += br;
    }
    if (got < need) break;
    int pk = mic_dc_block_clip(dst, FRAME_SAMPLES_16K, &dc_acc);
    if (pk > peak_all) peak_all = pk;
    frames++;
    g_st_level = pk;
    g_st_progress = frames;
  }
  mic_i2s_stop();
  g_st_mic_on = false;
  g_st_level = 0;
  g_st_frames = frames;
  g_st_rec_peak = peak_all;
  Serial.printf("[voice-test] recorded %d frames peak=%d stalled=%d\n",
                frames, peak_all, stalled ? 1 : 0);
  if (g_st_abort) return false;
  if (stalled || frames < ST_MIN_FRAMES) {
    g_st_err = ST_ERR_MIC_DATA;
    return false;
  }
  g_st_take_ok = true;
  return true;
}

static bool stTakePacket() {
  int n = (int)g_c2.packetLen();
  if (n <= 0 || n > ST_PKT_MAX || g_st_npkts >= ST_MAX_PKTS) {
    Serial.printf("[voice-test] bad packet len=%d n=%d\n", n, g_st_npkts);
    g_st_err = ST_ERR_ENCODE;
    return false;
  }
  memcpy(g_st_c2 + g_st_npkts * ST_PKT_MAX, g_c2.packetData(), n);
  g_st_pkt_len[g_st_npkts++] = (uint16_t)n;
  g_st_c2_bytes += n;
  g_c2.clearPacket();
  return true;
}

// 1200: the call's own engine and packet sequence
static bool stCodeCall() {
  if (!g_c2.ready()) {
    g_st_err = ST_ERR_CODEC;
    return false;
  }
  // Encode: 40 ms frames, a packet every FRAMES_PER_PKT, final partial via
  // flush() - the same sequence the call's c2work task uses.
  const int frames = g_st_frames;
  g_st_prog_total = frames;
  g_st_progress = 0;
  g_st_phase = ST_ENCODE;
  g_c2.clearPacket();
  for (int f = 0; f < frames && !g_st_abort; f++) {
    if (g_c2.encode16k(g_st_pcm + f * FRAME_SAMPLES_16K, FRAME_SAMPLES_16K)) {
      if (!stTakePacket()) { g_c2.clearPacket(); return false; }
    }
    g_st_progress = f + 1;
    if ((f & 3) == 3) vTaskDelay(1);
  }
  // Never leave a partial packet in the call's engine (a mode switch aborts here)
  if (g_st_abort || (g_c2.flush() && !stTakePacket())) {
    g_c2.clearPacket();
    return false;
  }
  g_c2.clearPacket();

  // Decode each packet as the receiver would (the recording stays intact)
  g_st_progress = 0;
  g_st_phase = ST_DECODE;
  int out = 0;
  for (int p = 0; p < g_st_npkts && !g_st_abort; p++) {
    int n = g_c2.decodePacket(g_st_c2 + p * ST_PKT_MAX, g_st_pkt_len[p],
                              g_st_out + out, (size_t)(ST_SAMPLES - out));
    if (n > 0) out += n;
    g_st_progress = out / FRAME_SAMPLES_16K;
    vTaskDelay(1);
  }
  g_st_out_samples = out;
  Serial.printf("[voice-test] %d frames -> %d pkts %d B -> %d samples\n",
                frames, g_st_npkts, g_st_c2_bytes, out);
  if (g_st_abort) return false;
  if (out <= 0) {
    g_st_err = ST_ERR_ENCODE;
    return false;
  }
  g_st_res_spf    = Codec2Engine::PCM8_SAMPLES;
  g_st_res_bpf    = g_c2.bytesPerFrame();
  g_st_res_bits   = g_c2.bitsPerFrame();
  g_st_res_fpp    = Codec2Engine::FRAMES_PER_PKT;
  g_st_res_frames = frames;
  return true;
}

// Any other compiled-in mode: a temporary instance, frames of 160 (20 ms) or
// 320 (40 ms) samples at 8 kHz, as many whole frames per packet as fit in
// ST_C2_PAYLOAD_MAX. Frame bytes are stored back to back; packets are only
// counted (for airtime), decoding goes frame by frame like decodePacket.
static bool stCodeOther(int idx) {
  const StMode& m = ST_MODES[idx];
  g_st_prog_total = 0;
  g_st_progress = 0;
  g_st_phase = ST_ENCODE;
  g_st_cx = Codec2Engine::createInPsram(m.c2mode);
  struct CODEC2* c2 = g_st_cx;
  if (!c2) {
    Serial.printf("[voice-test] codec2_create(%s) failed\n", m.name);
    g_st_err = ST_ERR_MODE;
    return false;
  }
  const int spf  = codec2_samples_per_frame(c2);
  const int bpf  = codec2_bytes_per_frame(c2);
  const int bits = codec2_bits_per_frame(c2);
  const int n16  = spf * 2;                                // 16 kHz samples per frame
  const int nfr  = (spf > 0) ? g_st_frames * FRAME_SAMPLES_16K / n16 : 0;
  bool ok = (spf == ST_SPF_MAX || spf == ST_SPF_MAX / 2) && bpf > 0 && bpf <= ST_BPF_MAX &&
            nfr > 0 && nfr * bpf <= ST_C2_BYTES && nfr * n16 <= ST_SAMPLES;
  if (spf != m.spf || bits != m.bits)
    Serial.printf("[voice-test] %s: table says spf=%d bits=%d, codec2 says %d/%d\n",
                  m.name, m.spf, m.bits, spf, bits);
  const int fpp = ok ? ST_C2_PAYLOAD_MAX / bpf : 1;
  const int npk = ok ? (nfr + fpp - 1) / fpp : 0;
  if (ok && npk > ST_PKT_SLOTS) ok = false;
  if (!ok) {
    Serial.printf("[voice-test] %s: bad sizes spf=%d bpf=%d frames=%d\n", m.name, spf, bpf, nfr);
    g_st_err = ST_ERR_MODE;
  }
  if (ok) {
    g_st_prog_total = nfr;
    for (int f = 0; f < nfr && !g_st_abort; f++) {
      Codec2Engine::downsample16to8(g_st_pcm + f * n16, n16, g_st_tmp8);
      codec2_encode(c2, g_st_c2 + f * bpf, g_st_tmp8);
      g_st_progress = f + 1;
      if ((f & 3) == 3) vTaskDelay(1);
    }
    g_st_npkts = npk;
    for (int p = 0; p < npk; p++) {
      int fr = nfr - p * fpp;
      if (fr > fpp) fr = fpp;
      g_st_pkt_len[p] = (uint16_t)(fr * bpf);
    }
    g_st_c2_bytes = nfr * bpf;

    g_st_progress = 0;
    g_st_phase = ST_DECODE;
    for (int f = 0; f < nfr && !g_st_abort; f++) {
      codec2_decode(c2, g_st_tmp8, g_st_c2 + f * bpf);
      Codec2Engine::upsample8to16(g_st_tmp8, spf, g_st_out + f * n16);
      g_st_progress = f + 1;
      if ((f & 3) == 3) vTaskDelay(1);
    }
    g_st_out_samples = g_st_abort ? 0 : nfr * n16;
    Serial.printf("[voice-test] %s: %d x %d ms frames -> %d pkts %d B (%d/pkt) stack_hwm=%u\n",
                  m.name, nfr, spf / 8, npk, g_st_c2_bytes, fpp,
                  (unsigned)uxTaskGetStackHighWaterMark(nullptr));
  }
  g_st_cx = nullptr;
  codec2_destroy(c2);
  if (!ok || g_st_abort) return false;
  g_st_res_spf    = spf;
  g_st_res_bpf    = bpf;
  g_st_res_bits   = bits;
  g_st_res_fpp    = fpp;
  g_st_res_frames = nfr;
  return true;
}

// Raw: the recording as captured, 16 kHz 16-bit, no codec and no packets.
static bool stCodeRaw() {
  const int n = g_st_frames * FRAME_SAMPLES_16K;
  if (n <= 0 || n > ST_SAMPLES) { g_st_err = ST_ERR_ENCODE; return false; }
  memcpy(g_st_out, g_st_pcm, (size_t)n * sizeof(int16_t));
  g_st_out_samples = n;
  g_st_npkts = 0;
  g_st_c2_bytes = n * (int)sizeof(int16_t);
  g_st_res_spf = 320; g_st_res_bpf = 0; g_st_res_bits = 0; g_st_res_fpp = 0;
  g_st_res_frames = g_st_frames;
  Serial.printf("[voice-test] Raw: %d samples, no codec\n", n);
  return true;
}

static bool stCodeMode(uint8_t idx) {
  if (idx >= ST_NMODES) idx = ST_MODE_CALL;
  g_st_res_mode = idx;
  const bool ok = (idx == ST_MODE_RAW)  ? stCodeRaw()
                : (idx == ST_MODE_CALL) ? stCodeCall() : stCodeOther(idx);
  if (ok) {
    __sync_synchronize();   // results visible before the flag
    g_st_coded = true;
  }
  return ok;
}

static void stPlay() {
  g_st_phase = ST_PLAY;
  g_st_progress = 0;
  const int n = g_st_out_samples;
  if (n <= 0 || !g_st_out) return;

  // A UI beep (DeckHW::i2sTone) can hold I2S0 for a moment - retry briefly.
  bool spk = false;
  for (int i = 0; i < 20 && !g_st_abort; i++) {
    if (spk_i2s_start()) { spk = true; break; }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  if (!spk) {
    if (!g_st_abort) g_st_err = ST_ERR_SPK;
    return;
  }
  int f = 0;
  for (int off = 0; off + FRAME_SAMPLES_16K <= n && !g_st_abort;
       off += FRAME_SAMPLES_16K, f++) {
    g_st_level = pcm_peak(g_st_out + off, FRAME_SAMPLES_16K);
    spk_write_mono(g_st_out + off, FRAME_SAMPLES_16K);
    g_st_progress = f + 1;
    if ((f & 15) == 15) vTaskDelay(1);
  }
  // ~150 ms of silence pushes the last audio out of the 8x256 DMA ring
  // before the driver is removed (otherwise the tail gets cut).
  if (!g_st_abort) spk_write_silence(2400);
  vTaskDelay(pdMS_TO_TICKS(40));
  spk_i2s_stop();
  g_last_rx_play_ms = 0;
  g_st_level = 0;
}

static void selfTestTask(void* /*param*/) {
  bool ok = true;
  if (g_st_job == ST_JOB_RECORD) ok = stRecord();
  if (ok && (g_st_job == ST_JOB_RECORD || g_st_job == ST_JOB_RECODE))
    ok = stCodeMode(g_st_job_mode);
  if (ok && !g_st_abort) stPlay();
  // Belt and braces: never leave a driver installed behind us
  if (g_st_mic_on) {
    mic_i2s_stop();
    g_st_mic_on = false;
  }
  if (g_spk_started) spk_i2s_stop();
  {
    UBaseType_t hwm = uxTaskGetStackHighWaterMark(nullptr);
    Serial.printf("[voice-test] worker done err=%u stack_hwm=%u words\n",
                  (unsigned)g_st_err, (unsigned)hwm);
  }
  __sync_synchronize();   // results visible before the done flag
  g_st_done = true;
  // Park: the UI deletes this task (same core, suspended -> freed at once)
  for (;;) vTaskSuspend(nullptr);
}

// -- UI side --------------------------------------------------------------

// Delete a parked (or, after a timeout, stuck) worker and release its TCB.
static void stReapTask() {
  if (g_st_task) {
    UBaseType_t before = uxTaskGetNumberOfTasks();
    vTaskDelete(g_st_task);
    g_st_task = nullptr;
    // Expected to be immediate (same core, task not running). If FreeRTOS
    // ever defers cleanup to the idle task, give it a moment; never free a
    // TCB that may still sit on the termination list (leak ~350 B instead).
    for (int i = 0; i < 20 && uxTaskGetNumberOfTasks() >= before; i++)
      vTaskDelay(pdMS_TO_TICKS(5));
    if (uxTaskGetNumberOfTasks() >= before) {
      Serial.println("[voice-test] task cleanup deferred - keeping TCB");
      g_st_tcb = nullptr;
      return;
    }
  }
  if (g_st_tcb) {
    heap_caps_free(g_st_tcb);
    g_st_tcb = nullptr;
  }
}

static bool stWorkerParked() {
  return g_st_task && g_st_done && eTaskGetState(g_st_task) == eSuspended;
}

// Stop the worker and make sure mic + speaker are released. Blocks the UI
// briefly (normally < 100 ms; worst case an i2s_write timeout).
static void stopSelfTestWorker() {
  if (!g_st_task) return;
  g_st_abort = true;
  for (int i = 0; i < 300 && !stWorkerParked(); i++)
    vTaskDelay(pdMS_TO_TICKS(10));
  bool clean = stWorkerParked();
  if (!clean) Serial.println("[voice-test] worker did not park - forcing delete");
  stReapTask();
  if (!clean) {
    if (g_st_mic_on) {
      mic_i2s_stop();
      g_st_mic_on = false;
    }
    spk_i2s_stop();
    if (g_st_cx) {                          // killed mid-way through another mode
      codec2_destroy(g_st_cx);
      g_st_cx = nullptr;
    }
    heap_caps_malloc_extmem_enable(16 * 1024);   // in case it died inside createInPsram
  }
  g_st_abort = false;
  g_st_level = 0;
}

static void stFreeBuffers() {
  if (g_st_pcm)  { heap_caps_free(g_st_pcm);  g_st_pcm  = nullptr; }
  if (g_st_out)  { heap_caps_free(g_st_out);  g_st_out  = nullptr; }
  if (g_st_c2)   { heap_caps_free(g_st_c2);   g_st_c2   = nullptr; }
  if (g_st_tmp8) { heap_caps_free(g_st_tmp8); g_st_tmp8 = nullptr; }
  g_st_take_ok = false;
  g_st_coded = false;
  g_st_have_result = false;
  g_st_out_samples = 0;
  g_st_npkts = 0;
  g_st_c2_bytes = 0;
  g_st_frames = 0;
}

static void stReapCodec2Init() {
  if (g_c2_init_req && g_c2_init_done && !g_c2_task) {
    freeCodec2InitStack();
    g_c2_init_req = false;
  }
}

// Bytes on air for one voice media packet carrying codec_bytes of Codec2:
// MeshCore REQ = [header][path_len] + dest/src hash + MAC + AES blocks of
// [tag 4][type][ver][flags][seq][codec...]. Direct, zero-hop (no path bytes).
static int stRawLen(int codec_bytes) {
  int plain = 4 + 2 + 2 + codec_bytes;
  int enc = (plain + CIPHER_BLOCK_SIZE - 1) / CIPHER_BLOCK_SIZE * CIPHER_BLOCK_SIZE;
  return 2 + 2 * PATH_HASH_SIZE + CIPHER_MAC_SIZE + enc;
}

static void stFmtMs(char* b, size_t n, uint32_t ms) {
  if (ms < 1000) snprintf(b, n, "%u ms", (unsigned)ms);
  else snprintf(b, n, "%u.%02u s", (unsigned)(ms / 1000), (unsigned)((ms % 1000) / 10));
}

void VoiceScreen::selfTestEnter() {
  _st_pending_job = ST_JOB_NONE;
  _st_last_draw = 0;
  _st_sel = ST_MODE_CALL;
  g_st_have_result = false;
  g_st_err = _hwok ? ST_ERR_NONE : ST_ERR_NOMIC;
  g_st_phase = _hwok ? ST_IDLE : ST_ERROR;
  strcpy(_status, _hwok ? "Ready" : "No microphone found");
  Serial.printf("[voice-test] enter hwok=%d ready=%d\n", _hwok ? 1 : 0,
                g_c2.ready() ? 1 : 0);
}

void VoiceScreen::selfTestLeave() {
  stopSelfTestWorker();
  stFreeBuffers();
  _selftest = false;
  _st_pending_job = ST_JOB_NONE;
  g_st_phase = ST_IDLE;
  g_st_err = ST_ERR_NONE;
  Serial.println("[voice-test] leave (worker stopped, buffers freed)");
}

void VoiceScreen::selfTestEndForCall() {
  Serial.println("[voice-test] incoming call - ending self-test");
  selfTestLeave();
  freeHdStack();          // the call allocates its own at connect
  strcpy(_status, "Self-test stopped for call");
}

void VoiceScreen::selfTestFail(uint8_t err) {
  g_st_err = err;
  g_st_phase = ST_ERROR;
  _st_pending_job = ST_JOB_NONE;
  strcpy(_status, "Self-test failed");
  ui.requestDraw();
}

void VoiceScreen::selfTestRecord() {
  if (g_st_task || g_st_phase == ST_PREP) return;
  if (!_hwok) {
    _hwok = es7210_probe();   // retry: I2C can be flaky at boot
    if (!_hwok) { selfTestFail(ST_ERR_NOMIC); return; }
  }
  if (!g_st_pcm)
    g_st_pcm = (int16_t*)heap_caps_malloc(ST_SAMPLES * sizeof(int16_t),
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!g_st_out)
    g_st_out = (int16_t*)heap_caps_malloc(ST_SAMPLES * sizeof(int16_t),
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!g_st_c2)
    g_st_c2 = (uint8_t*)heap_caps_malloc(ST_C2_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!g_st_tmp8)
    g_st_tmp8 = (int16_t*)heap_caps_malloc(ST_SPF_MAX * sizeof(int16_t),
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!g_st_pcm || !g_st_out || !g_st_c2 || !g_st_tmp8) {
    stFreeBuffers();
    selfTestFail(ST_ERR_NOMEM);
    return;
  }
  g_st_take_ok = false;        // a new take replaces the old one
  g_st_coded = false;
  g_st_have_result = false;
  stReapCodec2Init();
  if (!g_c2.ready()) {
    // Same async init a call uses (c2init task); pollSelfTest launches after
    if (!startCodec2Init("Preparing codec...")) {
      selfTestFail(ST_ERR_CODEC_RAM);
      return;
    }
    g_st_err = ST_ERR_NONE;
    g_st_phase = ST_PREP;
    _st_pending_job = ST_JOB_RECORD;
    ui.requestDraw();
    return;
  }
  selfTestLaunch(ST_JOB_RECORD);
}

void VoiceScreen::selfTestLaunch(uint8_t job) {
  if (g_st_task) return;
  if (job == ST_JOB_PLAY && (!g_st_out || g_st_out_samples <= 0)) return;
  if (job == ST_JOB_RECODE && (!g_st_take_ok || g_st_frames <= 0)) return;
  if ((job == ST_JOB_RECORD || job == ST_JOB_RECODE) &&
      (!g_st_pcm || !g_st_out || !g_st_c2 || !g_st_tmp8)) {
    selfTestFail(ST_ERR_NOMEM);
    return;
  }
  stReapCodec2Init();
  if ((job == ST_JOB_RECORD || (job == ST_JOB_RECODE && _st_sel == ST_MODE_CALL)) &&
      !g_c2.ready()) {
    selfTestFail(ST_ERR_CODEC);
    return;
  }
  // Same shared large INTERNAL stack the call's c2work / c2dec use
  if (!ensureHdStack() || !g_hd_stack) {
    selfTestFail(ST_ERR_STACK);
    return;
  }
  if ((job == ST_JOB_RECORD || job == ST_JOB_RECODE) &&
      g_hd_stack_bytes < ST_MODES[_st_sel].min_stack) {
    g_st_job_mode = _st_sel;     // for the error text
    selfTestFail(ST_ERR_MODE_STACK);
    return;
  }
  if (!g_st_tcb)
    g_st_tcb = (StaticTask_t*)heap_caps_malloc(sizeof(StaticTask_t),
                                               MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!g_st_tcb) {
    selfTestFail(ST_ERR_STACK);
    return;
  }

  g_st_job = job;
  g_st_abort = false;
  g_st_stop_rec = false;
  g_st_done = false;
  g_st_err = ST_ERR_NONE;
  g_st_level = 0;
  g_st_progress = 0;
  if (job == ST_JOB_RECORD) {
    g_st_take_ok = false;
    g_st_frames = 0;
    g_st_rec_peak = 0;
    g_st_take_gain = g_mic_gain;
  }
  if (job == ST_JOB_RECORD || job == ST_JOB_RECODE) {
    g_st_job_mode = _st_sel;     // the worker codes in this mode
    g_st_coded = false;
    g_st_have_result = false;
    g_st_out_samples = 0;
    g_st_npkts = 0;
    g_st_c2_bytes = 0;
    g_st_prog_total = 0;
  }
  g_st_phase = (job == ST_JOB_RECORD) ? ST_MIC : (job == ST_JOB_RECODE) ? ST_ENCODE : ST_PLAY;
  __sync_synchronize();

  // Pin to the UI's own core: deleting the parked worker from here is then
  // immediate (never deferred to the idle task), so TCB/stack free is safe.
  g_st_task = xTaskCreateStaticPinnedToCore(
      selfTestTask, "c2test", g_hd_stack_bytes / sizeof(StackType_t),
      nullptr, 1, g_hd_stack, g_st_tcb, xPortGetCoreID());
  if (!g_st_task) {
    heap_caps_free(g_st_tcb);
    g_st_tcb = nullptr;
    selfTestFail(ST_ERR_TASK);
    return;
  }
  if (job == ST_JOB_RECODE)
    snprintf(_status, sizeof(_status), _st_sel == ST_MODE_RAW ? "%s (no codec)%s" : "Codec2 %s%s", ST_MODES[_st_sel].name,
             _st_sel == ST_MODE_CALL ? " (calls)" : "");
  else
    strcpy(_status, job == ST_JOB_RECORD ? "Speak now" : "Playing back");
  Serial.printf("[voice-test] worker started job=%u stack=%u B\n",
                (unsigned)job, (unsigned)g_hd_stack_bytes);
  ui.requestDraw();
}

void VoiceScreen::pollSelfTest() {
  if (!_selftest) return;

  // Safety net (normally handled synchronously in handleCallControl)
  if (hasIncomingCall()) {
    selfTestEndForCall();
    ui.requestDraw();
    return;
  }

  if (g_st_phase == ST_PREP) {
    if (g_c2_init_req && g_c2_init_done && !g_c2_task) {
      stReapCodec2Init();
      if (g_c2_init_ok && g_c2.ready()) {
        uint8_t job = _st_pending_job ? _st_pending_job : ST_JOB_RECORD;
        _st_pending_job = ST_JOB_NONE;
        selfTestLaunch(job);
      } else {
        selfTestFail(ST_ERR_CODEC);
      }
    } else if (!g_c2_init_req) {
      // Init reaped elsewhere
      if (g_c2.ready()) {
        _st_pending_job = ST_JOB_NONE;
        selfTestLaunch(ST_JOB_RECORD);
      } else {
        selfTestFail(ST_ERR_CODEC);
      }
    }
  }

  // Results show as soon as the mode is coded (also while it plays)
  if (g_st_coded && !g_st_have_result) selfTestResults();

  if (stWorkerParked()) {
    __sync_synchronize();
    const uint8_t err = g_st_err;
    stReapTask();
    if (g_st_coded && !g_st_have_result) selfTestResults();
    const bool ok = (err == ST_ERR_NONE || err == ST_ERR_SPK);
    if (_st_pending_job == ST_JOB_RECODE) {
      // A mode was picked while busy: the worker stopped, now code that mode
      _st_pending_job = ST_JOB_NONE;
      if (ok && g_st_take_ok) {
        selfTestLaunch(ST_JOB_RECODE);
        if (g_st_task) return;
      }
    }
    if (g_st_phase == ST_ERROR) {
      // selfTestLaunch above failed and already says why
    } else if (ok) {
      g_st_phase = ST_DONE;
      // a mode pick stopped playback: keep its "ENTER to record" status
      if (!g_st_abort)
        strcpy(_status, err == ST_ERR_SPK ? "Speaker busy - P to retry" : "Done");
    } else {
      g_st_phase = ST_ERROR;
      strcpy(_status, "Self-test failed");
    }
    ui.requestDraw();
  }

  // Live meter / countdown while busy; keep the display awake
  if (g_st_task || g_st_phase == ST_PREP) {
    ui.hw.kickActivity();
    if (millis() - _st_last_draw >= 100) {
      _st_last_draw = millis();
      ui.requestDraw();
    }
  }
}

// UI loop, once per coded mode: airtime from MeshCore's own estimator at the
// current radio settings (direct, no ACKs), for a full packet of this mode,
// for each packet of this take, and per second of speech.
void VoiceScreen::selfTestResults() {
  __sync_synchronize();
  const int fms = g_st_res_spf / 8;                       // 20 or 40 ms
  const int fpp = g_st_res_fpp, bpf = g_st_res_bpf;
  uint32_t total = 0;
  for (int p = 0; p < g_st_npkts && p < ST_PKT_SLOTS; p++)
    total += ui.mesh ? ui.mesh->estAirtimeMs(stRawLen(g_st_pkt_len[p])) : 0;
  g_st_air_total_ms = total;
  g_st_air_full_ms = (ui.mesh && fpp > 0) ? ui.mesh->estAirtimeMs(stRawLen(fpp * bpf)) : 0;
  g_st_air_per_s_ms = (fpp > 0 && fms > 0)
      ? (uint32_t)((uint64_t)g_st_air_full_ms * 1000 / (uint32_t)(fpp * fms)) : 0;
  g_st_have_result = true;
  Serial.printf("[voice-test] %s: %d bit/s, %d B/frame, %d frames/pkt, air %u ms/pkt, "
                "%u ms per s of speech\n", ST_MODES[g_st_res_mode].name,
                fms ? g_st_res_bits * 1000 / fms : 0, bpf, fpp,
                (unsigned)g_st_air_full_ms, (unsigned)g_st_air_per_s_ms);
  ui.requestDraw();
}

// Choose the Codec2 mode (quality) first; ENTER then records in it. Not while
// a take is being recorded or coded (the worker codes in the mode it started).
bool VoiceScreen::selfTestPickMode(int idx) {
  if (!_selftest || idx < 0 || idx >= ST_NMODES) return true;   // ends: no wrap
  const uint8_t ph = g_st_phase;
  if (ph == ST_PREP || ph == ST_MIC || ph == ST_RECORD ||
      ph == ST_ENCODE || ph == ST_DECODE) return true;
  if (idx == _st_sel) return true;
  if (g_st_task) g_st_abort = true;          // stop playback of the old mode
  _st_sel = (uint8_t)idx;
  snprintf(_status, sizeof(_status), idx == ST_MODE_RAW ? "%s (no codec)%s - ENTER to record" : "Codec2 %s%s - ENTER to record", ST_MODES[idx].name,
           idx == ST_MODE_CALL ? " (calls)" : "");
  ui.requestDraw();
  return true;
}

bool VoiceScreen::selfTestKey(uint8_t k) {
  const bool busy = g_st_task != nullptr || g_st_phase == ST_PREP;

  if (k >= '1' && k < '1' + ST_NMODES) return selfTestPickMode(k - '1');

  if (k == '+' || k == '=' || k == ']' || k == '-' || k == '_' || k == '[') {
    bool up = (k == '+' || k == '=' || k == ']');
    if (up && g_call_vol < 10) g_call_vol++;
    if (!up && g_call_vol > 1) g_call_vol--;
    snprintf(_status, sizeof(_status), "Volume %d/10", g_call_vol);
    ui.requestDraw();
    return true;
  }
  if (k == 0x0D || k == ' ') {
    if (g_st_phase == ST_RECORD) {
      g_st_stop_rec = true;      // keep what we have (min 0.2 s), then encode
      strcpy(_status, "Stopping early");
    } else if (!busy) {
      selfTestRecord();                         // a new take in the chosen mode
    }
    ui.requestDraw();
    return true;
  }
  if (k == 'p' || k == 'P') {                   // replay the last take as coded
    if (!busy && g_st_have_result && g_st_res_mode == _st_sel) selfTestLaunch(ST_JOB_PLAY);
    ui.requestDraw();
    return true;
  }
  if (k == 'g' || k == 'G') {                   // mic gain: next lower step, wraps to 37.5 dB
    static const uint8_t STEPS[] = { 0x0E, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x04 };
    const int ns = sizeof(STEPS) / sizeof(STEPS[0]);
    int at = 0;
    for (int i = 0; i < ns; i++) if (STEPS[i] == g_mic_gain) at = i;
    g_mic_gain = STEPS[(at + 1) % ns];
    snprintf(_status, sizeof(_status), "Mic gain %s dB - ENTER to record", micGainName(g_mic_gain));
    Serial.printf("[voice-test] mic gain -> %s dB (0x%X)\n", micGainName(g_mic_gain), g_mic_gain);
    ui.requestDraw();
    return true;
  }
  if (k == 'c' || k == 'C') {                   // compare: last take in this mode
    if (!busy && g_st_take_ok && g_st_pcm) selfTestLaunch(ST_JOB_RECODE);
    ui.requestDraw();
    return true;
  }
  // Backspace / Esc / ` fall through to UITask::back() -> leave()
  return false;
}

static void stBar(GFXcanvas16& c, int x, int y, int w, int h, int num, int den,
                  uint16_t col) {
  c.drawRect(x, y, w, h, C_FG_FAINT);
  if (den <= 0) return;
  if (num > den) num = den;
  if (num < 0) num = 0;
  int fill = (w - 2) * num / den;
  if (fill > 0) c.fillRect(x + 1, y + 1, fill, h - 2, col);
}

// Peak -> 0..60 (dBFS + 60) for a readable meter
static int stLevelDb60(int peak) {
  if (peak <= 32) return 0;
  float db = 20.0f * log10f((float)peak / 32767.0f) + 60.0f;
  if (db < 0) db = 0;
  if (db > 60) db = 60;
  return (int)db;
}

void VoiceScreen::selfTestDraw(GFXcanvas16& c) {
  ui.drawStatusBar("Voice self-test");
  const int left = 12;
  const int val = 84;
  int y = STATUS_H + 6;
  const uint8_t ph = g_st_phase;

  // Big state word
  const char* word = "READY";
  uint16_t col = C_FG;
  switch (ph) {
    case ST_PREP:   word = "PREPARING"; col = C_YELLOW; break;
    case ST_MIC:    word = "MIC ON";    col = C_YELLOW; break;
    case ST_RECORD: word = "RECORDING"; col = C_RED;    break;
    case ST_ENCODE: word = "ENCODING";  col = C_ORANGE; break;
    case ST_DECODE: word = "DECODING";  col = C_ORANGE; break;
    case ST_PLAY:   word = "PLAYING";   col = C_GREEN;  break;
    case ST_DONE:   word = "DONE";      col = C_GREEN;  break;
    case ST_ERROR:  word = g_st_err == ST_ERR_NOMIC ? "NO MIC" : "ERROR"; col = C_RED; break;
    default: break;
  }
  c.setTextSize(2);
  c.setTextColor(col);
  c.setCursor(left, y);
  c.print(word);
  c.setTextSize(1);
  c.setTextColor(C_FG_DIM);
  c.setCursor(SCREEN_W - 8 - 9 * 6, y + 4);
  c.printf("Vol %2d/10", g_call_vol);
  {
    char mg[16];
    snprintf(mg, sizeof(mg), "Mic %sdB", micGainName(g_mic_gain));
    c.setCursor(SCREEN_W - 8 - 9 * 6 - 6 - (int)strlen(mg) * 6, y + 4);
    c.print(mg);
  }
  y += 22;

  c.setTextColor(C_FG);
  c.setCursor(left, y);
  {
    char st[sizeof(_status)];
    ellipsize(st, sizeof(st), _status);
    c.print(st);
  }
  y += 16;

  const int bar_x = val, bar_w = SCREEN_W - val - 12;
  switch (ph) {
    case ST_IDLE:
      c.setTextColor(C_FG_DIM);
      c.setCursor(left, y);      c.print("Pick a quality, then ENTER records 3 s and");
      c.setCursor(left, y + 12); c.print("plays it back as a call would sound in that");
      c.setCursor(left, y + 24); c.print("mode. Nothing is transmitted.");
      y += 40;
      break;
    case ST_PREP:
      c.setTextColor(C_FG_DIM);
      c.setCursor(left, y); c.print("Loading Codec2 (first use after boot)...");
      break;
    case ST_MIC:
      c.setTextColor(C_FG_DIM);
      c.setCursor(left, y); c.print("Starting microphone...");
      break;
    case ST_RECORD: {
      int done = g_st_progress;
      uint32_t left_ms = (uint32_t)(ST_FRAMES - done) * Codec2Engine::FRAME_MS;
      c.setTextColor(C_FG_DIM);
      c.setCursor(left, y + 2); c.print("Time");
      stBar(c, bar_x, y, bar_w, 12, done, ST_FRAMES, C_RED);
      y += 16;
      c.setTextColor(C_FG);
      c.setCursor(bar_x, y);
      c.printf("%u.%u s left - speak now", (unsigned)(left_ms / 1000),
               (unsigned)((left_ms % 1000) / 100));
      y += 14;
      int lv = g_st_level;
      int db = stLevelDb60(lv);
      c.setTextColor(C_FG_DIM);
      c.setCursor(left, y + 2); c.print("Level");
      stBar(c, bar_x, y, bar_w, 12, db, 60,
            lv >= 29000 ? C_RED : (db >= 54 ? C_YELLOW : C_GREEN));
      break;
    }
    case ST_ENCODE:
    case ST_DECODE: {
      int total = g_st_prog_total;
      c.setTextColor(C_FG_DIM);
      c.setCursor(left, y + 2); c.print(ph == ST_ENCODE ? "Encode" : "Decode");
      stBar(c, bar_x, y, bar_w, 12, g_st_progress, total, C_ORANGE);
      c.setCursor(bar_x, y + 16);
      c.printf("Codec2 %s", ST_MODES[g_st_job_mode < ST_NMODES ? g_st_job_mode : ST_MODE_CALL].name);
      break;
    }
    case ST_PLAY: {
      c.setTextColor(C_FG_DIM);
      c.setCursor(left, y + 2); c.print("Play");
      stBar(c, bar_x, y, bar_w, 12, g_st_progress,
            g_st_out_samples / FRAME_SAMPLES_16K, C_GREEN);
      y += 16;
      c.setCursor(left, y + 2); c.print("Level");
      stBar(c, bar_x, y, bar_w, 12, stLevelDb60(g_st_level), 60, C_GREEN);
      break;
    }
    case ST_ERROR: {
      const char* l1 = "Something went wrong.";
      const char* l2 = "";
      switch (g_st_err) {
        case ST_ERR_NOMIC:     l1 = "ES7210 mic codec not found on I2C.";
                               l2 = "This T-Deck may have no microphone."; break;
        case ST_ERR_CODEC:     l1 = "Codec2 init failed.";
                               l2 = "Try again, or reboot."; break;
        case ST_ERR_CODEC_RAM: l1 = "Not enough internal RAM to start";
                               l2 = "Codec2 (needs a 16 KB task stack)."; break;
        case ST_ERR_NOMEM:     l1 = "Out of memory (PSRAM buffers).";
                               l2 = "Needs about 200 KB of PSRAM."; break;
        case ST_ERR_STACK:     l1 = "Not enough internal RAM for the";
                               l2 = "codec worker (needs ~18-24 KB)."; break;
        case ST_ERR_TASK:      l1 = "Could not start the codec worker."; break;
        case ST_ERR_MIC_I2S: {
          static char l2buf[52];
          snprintf(l2buf, sizeof(l2buf), "%s, DMA %uK free, %uK block",
                   esp_err_to_name((esp_err_t)g_mic_err), (unsigned)(g_mic_dma_free / 1024),
                   (unsigned)(g_mic_dma_big / 1024));
          l1 = "Microphone I2S start failed:"; l2 = l2buf; break;
        }
        case ST_ERR_MIC_DATA:  l1 = "Microphone gave no audio data."; break;
        case ST_ERR_ENCODE:    l1 = "Codec2 produced no packets."; break;
        case ST_ERR_MODE: {
          static char l1buf[40];
          snprintf(l1buf, sizeof(l1buf), "Codec2 %s could not start",
                   ST_MODES[g_st_job_mode < ST_NMODES ? g_st_job_mode : ST_MODE_CALL].name);
          l1 = l1buf; l2 = "(not built in, or out of memory)."; break;
        }
        case ST_ERR_MODE_STACK: {
          const StMode& sm = ST_MODES[g_st_job_mode < ST_NMODES ? g_st_job_mode : ST_MODE_CALL];
          static char l1buf[44], l2buf[44];
          snprintf(l1buf, sizeof(l1buf), "%s needs the %u KB codec stack;", sm.name,
                   (unsigned)(sm.min_stack / 1024));
          snprintf(l2buf, sizeof(l2buf), "this boot only got %u KB. Try another.",
                   (unsigned)(g_hd_stack_bytes / 1024));
          l1 = l1buf; l2 = l2buf; break;
        }
        default: break;
      }
      c.setTextColor(C_RED);
      c.setCursor(left, y);      c.print(l1);
      c.setCursor(left, y + 12); c.print(l2);
      break;
    }
    default:
      break;
  }

  // Results for the coded mode (kept on screen while it plays). Rows go in
  // order of importance and stop above the footer (PLAY has two bars above).
  if (ph == ST_IDLE || ph == ST_DONE || ph == ST_PLAY) {
    int ry = (ph == ST_PLAY) ? y + 20 : y;
    const int ry_max = SCREEN_H - 36 - 4 - 10;   // last row clear of the footer rule
    const int rm = _st_sel < ST_NMODES ? _st_sel : ST_MODE_CALL;
    // take rows only for a take coded in the chosen mode
    const bool take = g_st_have_result && g_st_res_mode == rm;
    int fms, bits, bpf, fpp;
    stModeSpec(rm, fms, bits, bpf, fpp);
    const bool is_raw = (rm == ST_MODE_RAW);
    const uint32_t air_full = (ui.mesh && fpp > 0) ? ui.mesh->estAirtimeMs(stRawLen(fpp * bpf)) : 0;
    const uint32_t aps = (fpp > 0 && fms > 0)
        ? (uint32_t)((uint64_t)air_full * 1000 / (uint32_t)(fpp * fms)) : 0;
    const int nfr = g_st_res_frames;
    const uint32_t pkt_ms = (uint32_t)fpp * fms;          // speech per full packet
    char a[16], b[16];

    // Mode chooser: chosen one highlighted
    c.setTextColor(C_FG_DIM); c.setCursor(left, ry); c.print("Mode");
    for (int i = 0; i < ST_NMODES; i++) {
      const int mx = val + i * 30;
      if (i == _st_sel) {
        c.fillRect(mx - 3, ry - 2, 4 * 6 + 5, 11, C_ACCENT_DK);
        c.setTextColor(C_FG);
      } else {
        c.setTextColor(C_FG_DIM);
      }
      c.setCursor(mx, ry);
      c.print(ST_MODES[i].name);
    }
    ry += 12;

    if (is_raw) {
      // No codec: what the microphone captured, for comparison only
      if (ry <= ry_max) {
        c.setTextColor(C_FG_DIM); c.setCursor(left, ry); c.print("Rate");
        c.setTextColor(C_FG);     c.setCursor(val, ry);
        c.print("256 kbit/s (16 kHz, 16-bit, no codec)");
      }
      ry += 12;
      if (ry <= ry_max) {
        c.setTextColor(C_FG_DIM); c.setCursor(left, ry);
        c.print("The recording as the mic captured it. If this");
      }
      ry += 12;
      if (ry <= ry_max) {
        c.setCursor(left, ry);
        c.print("sounds clean, the roughness comes from Codec2.");
      }
      ry += 12;
      if (ry <= ry_max) {
        c.setTextColor(C_FG_DIM); c.setCursor(left, ry);
        c.print("Verdict: reference only, far too big to send");
      }
      ry += 12;
    }
    if (!is_raw) {
      if (ry <= ry_max) {
        c.setTextColor(C_FG_DIM); c.setCursor(left, ry); c.print("Rate");
        c.setTextColor(C_FG);     c.setCursor(val, ry);
        c.printf("%d bit/s, %d B/s of speech%s", bits * 1000 / fms,
                 bpf * 1000 / fms, rm == ST_MODE_CALL ? " (calls)" : "");
      }
      ry += 12;
      if (ry <= ry_max) {
        const uint32_t pps = (100000u + pkt_ms / 2) / pkt_ms;   // packets/s x 100
        c.setTextColor(C_FG_DIM); c.setCursor(left, ry); c.print("Packets");
        c.setTextColor(C_FG);     c.setCursor(val, ry);
        c.printf("%d x %d ms = %u.%02u s/pkt, %u.%02u pkt/s", fpp, fms,
                 (unsigned)(pkt_ms / 1000), (unsigned)((pkt_ms % 1000) / 10),
                 (unsigned)(pps / 100), (unsigned)(pps % 100));
      }
      ry += 12;
      if (ry <= ry_max) {
        c.setTextColor(C_FG_DIM); c.setCursor(left, ry); c.print("Airtime");
        c.setTextColor(C_FG);     c.setCursor(val, ry);
        if (air_full) {
          stFmtMs(a, sizeof(a), air_full);
          c.printf("~%s/pkt, ~%u.%02u s per s of speech", a, (unsigned)(aps / 1000),
                   (unsigned)((aps % 1000) / 10));
        } else {
          c.print("n/a");
        }
      }
      ry += 12;
      if (ry <= ry_max) {
        // < 0.8 s of air per 1 s of speech leaves room for ACKs and the reply
        const char* v = "n/a (no radio)";
        uint16_t vc = C_FG_DIM;
        if (air_full) {
          if (aps < 800)        { v = "fits a live call"; vc = C_GREEN; }
          else if (aps <= 1000) { v = "tight";            vc = C_YELLOW; }
          else { v = "too slow for live calls - voice notes only"; vc = C_RED; }
        }
        c.setTextColor(vc); c.setCursor(left, ry);
        c.printf("Verdict: %s", v);
      }
      ry += 12;
    }
    if (ui.prefs && ry <= ry_max) {
      c.setTextColor(C_FG_DIM); c.setCursor(left, ry); c.print("Radio");
      c.setTextColor(C_FG);     c.setCursor(val, ry);
      c.printf("SF%d BW%s CR%d, direct, no ACKs", (int)ui.prefs->sf,
               StrHelper::ftoa(ui.prefs->bw), (int)ui.prefs->cr);
    }
    if (ui.prefs) ry += 12;
    if (!take) ry = ry_max + 1;                 // no take in this mode yet
    if (ry <= ry_max) {
      const uint32_t ms = (uint32_t)nfr * fms;
      c.setTextColor(C_FG_DIM); c.setCursor(left, ry); c.print("Recorded");
      c.setTextColor(C_FG);     c.setCursor(val, ry);
      c.printf("%u.%u s  (%d x %d ms frames)", (unsigned)(ms / 1000),
               (unsigned)((ms % 1000) / 100), nfr, fms);
    }
    ry += 12;
    if (ry <= ry_max) {
      const int raw = g_st_frames * FRAME_SAMPLES_16K * (int)sizeof(int16_t);
      const int c2b = g_st_c2_bytes;
      c.setTextColor(C_FG_DIM); c.setCursor(left, ry); c.print("Size");
      c.setTextColor(C_FG);     c.setCursor(val, ry);
      c.printf("%d.%d KB -> %d bytes", raw / 1000, (raw % 1000) / 100, c2b);
      if (c2b > 0) c.printf(" (%dx)", raw / c2b);
    }
    ry += 12;
    if (ry <= ry_max) {
      c.setTextColor(C_FG_DIM); c.setCursor(left, ry); c.print("On air");
      c.setTextColor(C_FG);     c.setCursor(val, ry);
      if (g_st_air_total_ms) {
        stFmtMs(b, sizeof(b), g_st_air_total_ms);
        c.printf("%d pkts, ~%s for this take", g_st_npkts, b);
      } else {
        c.printf("%d pkts", g_st_npkts);
      }
    }
    ry += 12;
    if (ry <= ry_max) {
      c.setTextColor(C_FG_DIM); c.setCursor(left, ry); c.print("Mic peak");
      const bool clip = g_st_rec_peak >= 29500;   // frames are limited at 30000
      c.setTextColor(clip ? C_RED : (g_st_rec_peak < 300 ? C_YELLOW : C_FG));
      c.setCursor(val, ry);
      c.printf("%d at %s dB", g_st_rec_peak, micGainName(g_st_take_gain));
      if (clip) c.print("  clipping - G lowers gain");
      else if (g_st_rec_peak < 300) c.print("  very quiet - mic working?");
    }
  }

  // Help footer
  const int helpY = SCREEN_H - 36;
  c.drawFastHLine(0, helpY - 4, SCREEN_W, C_FG_FAINT);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, helpY);
  if (ph == ST_RECORD)
    c.print("ENTER  stop early and play back");
  else if (ph == ST_PLAY)
    c.print("Playing...  </> or 1-7 pick another mode");
  else if (g_st_task || ph == ST_PREP)
    c.print("Working...  BACK cancels");
  else if (g_st_have_result && g_st_res_mode == _st_sel)
    c.print("</> 1-7 mode  ENTER record  P replay");
  else if (g_st_take_ok)
    c.print("</> 1-7 mode  ENTER record  C last take");
  else
    c.print("</> or 1-7 pick mode   ENTER record 3 s");
  c.setCursor(6, helpY + 12);
  c.print("+/- volume   G mic gain   BACK leave");
}


// Reserve the half-duplex voice stack once, very early at boot, while internal
// RAM is still one piece. Later, with Bluetooth and WiFi running, a 20 KB
// contiguous block plus the 16 KB DMA headroom is rarely left, and calls and
// the self-test failed with "Not enough internal RAM". The reserved buffer is
// kept for the life of the device (freeHdStack leaves it alone) and codec
// setup borrows it while idle, so voice needs no other large internal block.
void voiceReserveStackAtBoot() {
  if (g_hd_stack) return;
  const uint32_t sizes[] = { C2DEC_STACK_PREF, C2DEC_STACK_MIN };
  for (uint32_t sz : sizes) {
    g_hd_stack = allocInternalStack(sz, "voice-hd (boot reserve)");
    if (g_hd_stack) { g_hd_stack_bytes = sz; g_hd_reserved = true; return; }
  }
}

#endif // MESHDECK_BETA
