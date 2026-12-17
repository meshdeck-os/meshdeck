/*
 * WAV clips from the SD card for notification sounds (DeckHW::wavPlay).
 *
 * The SD card shares the SPI bus with the display, so (as in FilesScreen)
 * every piece of card work is one short session: sdBegin(), open, seek, read,
 * close, sdEnd(). wavPlay() reads the header and the first slice; soundPoll()
 * then reads the rest of the clip into a PSRAM buffer a slice at a time and
 * keeps the I2S DMA buffers topped up with non-blocking writes, so the mesh
 * and the UI keep running while a clip plays. Nothing big is static: the
 * player state and the clip live in PSRAM only while a clip plays.
 *
 * Supported: RIFF/WAVE, PCM (format 1, or WAVE_FORMAT_EXTENSIBLE with a PCM
 * sub-format), 8- or 16-bit, mono or stereo (mixed down: one speaker),
 * 8000..48000 Hz. The I2S clock is set to the file's own rate, so nothing is
 * resampled.
 */
#include "DeckHW.h"
#include <SD.h>
#include <driver/i2s.h>
#include <esp_heap_caps.h>

#define WAV_MAX_MS     4000           // longer clips are cut here
#define WAV_SLICE      (16 * 1024)    // bytes read per SD session
#define WAV_SLICE_MS   25             // and at most this long per session
#define WAV_STAGE      256            // frames converted per I2S write
#define WAV_DMA_COUNT  8
#define WAV_DMA_LEN    512            // frames per DMA buffer (8 x 512 x 4 B = 16 KB)

struct WavPlay {
  char     path[64];
  uint32_t data_off;                  // file offset of the PCM data
  uint32_t data_len;                  // bytes to play (capped)
  uint32_t loaded;                    // bytes read into buf so far
  uint32_t played;                    // bytes converted for the speaker so far
  uint32_t rate;
  uint8_t  ch, bits, block;           // channels, bits per sample, bytes per frame
  bool     i2s;                       // I2S driver installed by us
  uint32_t tail;                      // silent frames still to send after the clip
  uint16_t st_bytes, st_pos;          // staged bytes, next byte to write
  int16_t  stage[WAV_STAGE * 2];      // stereo 16-bit frames waiting for the DMA
  uint8_t* buf;                       // the clip's PCM bytes (PSRAM)
};

static uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool failWith(char* err, size_t errsz, const char* why) {
  if (err && errsz) { strncpy(err, why, errsz - 1); err[errsz - 1] = 0; }
  return false;
}

// Read up to WAV_SLICE bytes (and WAV_SLICE_MS) of the clip from an open file.
// A read error or a short file ends the clip where it is.
static void wavLoadSlice(WavPlay* w, File& f) {
  if (w->loaded >= w->data_len) return;
  if (!f.seek(w->data_off + w->loaded)) { w->data_len = w->loaded; return; }
  const uint32_t t0 = millis();
  uint32_t budget = WAV_SLICE;
  while (w->loaded < w->data_len && budget && millis() - t0 < WAV_SLICE_MS) {
    uint32_t n = w->data_len - w->loaded;
    if (n > 4096) n = 4096;
    if (n > budget) n = budget;
    int r = f.read(w->buf + w->loaded, n);
    if (r <= 0) { w->data_len = w->loaded; break; }
    w->loaded += (uint32_t)r;
    budget -= (uint32_t)r;
  }
}

bool DeckHW::wavPlay(const char* path, char* err, size_t errsz) {
  if (!_snd_on || _snd_vol == 0) return failWith(err, errsz, "Sounds are off");
  if (!path || !path[0] || strlen(path) >= sizeof(((WavPlay*)0)->path))
    return failWith(err, errsz, "bad path");
  if (_wav) wavStop();

  if (!sdBegin()) { sdEnd(); return failWith(err, errsz, "no SD card"); }
  File f = SD.open(path, FILE_READ);
  if (!f) { sdEnd(); return failWith(err, errsz, "file not found"); }
  const uint32_t fsize = f.size();

  const char* why = nullptr;
  uint8_t h[40];
  uint16_t fmt = 0, ch = 0, bits = 0, align = 0;
  uint32_t rate = 0, data_off = 0, data_len = 0;
  bool have_fmt = false, have_data = false;
  if (f.read(h, 12) != 12 || memcmp(h, "RIFF", 4) != 0 || memcmp(h + 8, "WAVE", 4) != 0) {
    why = "not a WAV file";
  } else {
    uint32_t pos = 12;
    for (int i = 0; i < 24 && pos + 8 <= fsize && !have_data; i++) {
      if (!f.seek(pos) || f.read(h, 8) != 8) break;
      const uint32_t sz = rd32(h + 4);
      if (memcmp(h, "fmt ", 4) == 0) {
        uint32_t n = sz < sizeof(h) ? sz : sizeof(h);
        if (n < 16 || f.read(h, n) != (int)n) break;
        fmt = rd16(h); ch = rd16(h + 2); rate = rd32(h + 4); align = rd16(h + 12); bits = rd16(h + 14);
        // WAVE_FORMAT_EXTENSIBLE: the real format is the first 2 bytes of the sub-format GUID
        if (fmt == 0xFFFE && n >= 26) fmt = rd16(h + 24);
        have_fmt = true;
      } else if (memcmp(h, "data", 4) == 0) {
        data_off = pos + 8;
        data_len = sz;
        have_data = true;
      }
      pos += 8 + sz + (sz & 1);           // chunks are padded to an even size
    }
    if (!have_fmt || !have_data) why = "no fmt/data chunk";
    else if (fmt != 1) why = "not PCM (compressed/float)";
    else if (bits != 8 && bits != 16) why = "only 8/16-bit supported";
    else if (ch < 1 || ch > 2) why = "only mono/stereo supported";
    else if (rate < 8000 || rate > 48000) why = "rate not 8-48 kHz";
    else if (align != ch * bits / 8) why = "odd block size";
  }
  if (!why) {
    if (data_off >= fsize) data_len = 0;
    else if (data_len == 0 || data_len > fsize - data_off) data_len = fsize - data_off;   // streamed files
    const uint32_t cap = rate * align * (WAV_MAX_MS / 1000);
    if (data_len > cap) data_len = cap;
    data_len -= data_len % align;
    if (data_len == 0) why = "no audio data";
  }
  WavPlay* w = nullptr;
  if (!why) {
    w = (WavPlay*)heap_caps_calloc(1, sizeof(WavPlay), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t* buf = w ? (uint8_t*)heap_caps_malloc(data_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : nullptr;
    if (!w || !buf) {
      if (w) heap_caps_free(w);
      w = nullptr;
      why = "out of memory";
    } else {
      strcpy(w->path, path);
      w->buf = buf;
      w->data_off = data_off;
      w->data_len = data_len;
      w->rate = rate;
      w->ch = (uint8_t)ch;
      w->bits = (uint8_t)bits;
      w->block = (uint8_t)align;
      wavLoadSlice(w, f);                 // first slice now, so it starts at once
    }
  }
  f.close();
  sdEnd();
  if (why) return failWith(err, errsz, why);
  _wav = w;
  return true;
}

void DeckHW::wavStop() {
  WavPlay* w = _wav;
  if (!w) return;
  _wav = nullptr;
  if (w->i2s) {
    i2s_zero_dma_buffer(I2S_NUM_0);
    i2s_driver_uninstall(I2S_NUM_0);
  }
  if (w->buf) heap_caps_free(w->buf);
  heap_caps_free(w);
}

// Convert the next run of loaded PCM into stereo 16-bit frames at the volume.
static void wavStage(WavPlay* w, uint8_t vol) {
  uint32_t avail = (w->loaded - w->played) / w->block;
  if (avail > WAV_STAGE) avail = WAV_STAGE;
  const uint8_t* p = w->buf + w->played;
  for (uint32_t i = 0; i < avail; i++) {
    // the T-Deck has one speaker: stereo is mixed down, both slots get the same sample
    int32_t v;
    if (w->bits == 16) v = w->ch == 2 ? ((int32_t)(int16_t)rd16(p) + (int16_t)rd16(p + 2)) / 2 : (int16_t)rd16(p);
    else v = w->ch == 2 ? (((int32_t)p[0] + p[1]) / 2 - 128) << 8 : ((int32_t)p[0] - 128) << 8;
    p += w->block;
    w->stage[i * 2] = w->stage[i * 2 + 1] = (int16_t)(v * vol / 10);
  }
  w->played += avail * w->block;
  w->st_bytes = (uint16_t)(avail * 4);
  w->st_pos = 0;
}

bool DeckHW::wavFeed() {
  WavPlay* w = _wav;
  if (!w->i2s) {
    i2s_config_t cfg = {};
    cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX);
    cfg.sample_rate = w->rate;
    cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
    cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
    cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
    cfg.intr_alloc_flags = 0;
    cfg.dma_buf_count = WAV_DMA_COUNT;
    cfg.dma_buf_len = WAV_DMA_LEN;
    cfg.use_apll = false;
    cfg.tx_desc_auto_clear = true;        // a late refill plays silence, not a buzz
    if (i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL) != ESP_OK) return false;   // speaker busy (voice)
    w->i2s = true;
    i2s_pin_config_t pins = {};
    pins.mck_io_num = I2S_PIN_NO_CHANGE;
    pins.bck_io_num = TDECK_I2S_BCK;
    pins.ws_io_num = TDECK_I2S_WS;
    pins.data_out_num = TDECK_I2S_DOUT;
    pins.data_in_num = I2S_PIN_NO_CHANGE;
    i2s_set_pin(I2S_NUM_0, &pins);
    i2s_zero_dma_buffer(I2S_NUM_0);
  }
  for (int guard = 0; guard < 64; guard++) {
    if (w->st_pos >= w->st_bytes) {
      if (w->played + w->block <= w->loaded) {
        wavStage(w, _snd_vol);
      } else if (w->played < w->data_len) {
        return true;                      // waiting for the next SD slice
      } else {
        // clip done: push a DMA's worth of silence so the end isn't cut off
        if (w->tail == 0) w->tail = WAV_DMA_COUNT * WAV_DMA_LEN + 1;
        if (w->tail == 1) return false;
        uint32_t n = w->tail - 1;
        if (n > WAV_STAGE) n = WAV_STAGE;
        memset(w->stage, 0, n * 4);
        w->tail -= n;
        w->st_bytes = (uint16_t)(n * 4);
        w->st_pos = 0;
      }
    }
    size_t wr = 0;
    i2s_write(I2S_NUM_0, (const uint8_t*)w->stage + w->st_pos, w->st_bytes - w->st_pos, &wr, 0);
    if (wr == 0) return true;             // DMA full: come back next loop
    w->st_pos += (uint16_t)wr;
  }
  return true;
}

void DeckHW::soundPoll() {
  WavPlay* w = _wav;
  if (!w) return;
  if (!_snd_on || _snd_vol == 0) { wavStop(); return; }
  if (w->loaded < w->data_len) {
    if (sdBegin()) {
      File f = SD.open(w->path, FILE_READ);
      if (f) { wavLoadSlice(w, f); f.close(); }
      else w->data_len = w->loaded;       // card pulled / file gone: play what we have
    } else {
      w->data_len = w->loaded;
    }
    sdEnd();
    w->data_len -= w->data_len % w->block;
  }
  if (!wavFeed()) wavStop();
}
