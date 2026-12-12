#pragma once
/*
 * MeshDeck hardware layer for the LilyGo T-Deck:
 * ST7789 320x240 display (PSRAM framebuffer), I2C keyboard, trackball,
 * GT911 touch, backlight PWM, I2S speaker beeps, SD card firmware update.
 */
#include <Arduino.h>
#include <SPI.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>

// ---- T-Deck pins ----
#define TDECK_TFT_CS     12
#define TDECK_TFT_DC     11
#define TDECK_TFT_BL     42
#define TDECK_SPI_SCK    40
#define TDECK_SPI_MISO   38
#define TDECK_SPI_MOSI   41
#define TDECK_SD_CS      39
#define TDECK_KB_ADDR    0x55
#define TDECK_I2C_SDA    18
#define TDECK_I2C_SCL    8
#define TDECK_TOUCH_ADDR 0x5D   // GT911 (alt 0x14)
#define TDECK_TOUCH_INT  16
#define TDECK_TB_UP      3
#define TDECK_TB_DOWN    15
#define TDECK_TB_LEFT    1
#define TDECK_TB_RIGHT   2
#define TDECK_TB_PRESS   0
#define TDECK_I2S_BCK    7
#define TDECK_I2S_WS     5
#define TDECK_I2S_DOUT   6

// ---- input events ----
enum NavEvent : uint8_t {
  NAV_NONE = 0, NAV_UP, NAV_DOWN, NAV_LEFT, NAV_RIGHT, NAV_SELECT, NAV_BACK
};

struct TouchEvent {
  enum Kind : uint8_t { NONE = 0, TAP, DRAG, RELEASE, LONG, PINCH } kind;
  int16_t x, y;      // current position / pinch centroid
  int16_t dx, dy;    // DRAG: pixel delta. PINCH: dx=dist delta, dy=current dist
};

class DeckHW {
public:
  bool begin(bool flip_display);            // display + trackball (no I2C yet)
  void initI2CDevices();                    // call AFTER radio_init()'s Wire.begin()
  void setRotationFlip(bool flip);

  // -- display --
  GFXcanvas16& cv() { return *_canvas; }
  void push();                              // blit canvas to panel
  // Night theme: push() first turns every colour on the canvas that isn't
  // already pure red (map tiles, images, fixed colours) into a dim red.
  void setNightFilter(bool on) { _night = on; }
  void setBacklight(uint8_t level_0_255);
  uint8_t backlight() const { return _bl_level; }
  void displayOff();
  void displayOn();
  bool isDisplayOn() const { return _disp_on; }
  // Keyboard backlight (LilyGo keyboard firmware, I2C 0x55). 0 = off. Also sets
  // the level Alt+B turns on. Switched off while the display sleeps.
  void setKbLight(uint8_t duty_0_255);
  // Light the keys at duty now without changing the chosen level or the Alt+B
  // level (Find my T-Deck flashing). -1 = back to the chosen level.
  void kbLightOverride(int duty);

  // -- input --
  uint8_t readKey();                        // 0 = none, else ASCII (0x0D enter, 0x08 bksp)
  NavEvent readNav();                       // trackball + button (click = select, dbl = back)
  bool readTouch(TouchEvent& ev);
  void setTouchMap(uint8_t m) { _touch_map = m; }   // 0..3, see readTouch()
  bool hasTouch() const { return _touch_addr != 0; }
  int16_t touchStartY() const { return _t_start_y; }   // where the current/last touch began
  // Stuck-touch guard: how many times a touch point that never moved was
  // dropped since boot, and where the last one was (screen pixels).
  uint16_t touchGhosts() const { return _ghosts; }
  int16_t touchGhostX() const { return _ghost_sx; }
  int16_t touchGhostY() const { return _ghost_sy; }
  bool hasKeyboard() const { return _kb_present; }
  // Number of runtime I2C bus recoveries done by readKey() since boot
  // (UITask logs each new one to the Terminal).
  uint16_t i2cRecoveries() const { return _i2c_recoveries; }
  bool kbRecoveryPaused() const { return _kb_recover_tries >= KB_RECOVER_MAX; }
  void setTrackballStep(uint8_t pulses) { _tb_step = pulses < 1 ? 1 : pulses; }  // pulses per nav step
  uint32_t lastActivityMillis() const { return _last_activity; }
  void kickActivity() { _last_activity = millis(); }

  // -- sound --
  // When off (or volume 0), beep/chimeMessage/chimeError are silent.
  // applySettings() wires Settings -> Sound / Volume into setSound().
  void setSound(bool on, uint8_t volume_0_10) { _snd_on = on; _snd_vol = volume_0_10; }
  bool soundOn() const { return _snd_on; }
  uint8_t volume() const { return _snd_vol; }
  void beep(uint16_t freq, uint16_t ms);    // blocking, short; honors Sound setting
  void alarmTone(uint16_t freq, uint16_t ms);  // blocking; full volume even with Sounds off (Find my T-Deck)
  void chimeMessage();                      // incoming message; honors Sound
  void chimeBoot();                         // no-op (boot stays quiet)
  void chimeError();                        // honors Sound
  // Notification tones (Notify.cpp picks one per event). chimeMessage() is the
  // channel tone; DM and mention have their own. All honor Sound.
  void chimeDM();
  void chimeMention();

  // -- WAV clips from the SD card (DeckWav.cpp) --
  // 8/16-bit PCM, mono or stereo, 8..48 kHz; longer clips are cut at
  // WAV_MAX_MS. wavPlay() checks the header in one short SD session and
  // returns false (reason in err) if it can't be played. The clip is then
  // read into PSRAM in short SD sessions and fed to the speaker without
  // blocking, from soundPoll() (call it every UI loop). Honors Sound / Volume;
  // any beep() or chime stops a clip that is still playing.
  bool wavPlay(const char* path, char* err = nullptr, size_t errsz = 0);
  void wavStop();
  bool wavBusy() const { return _wav != nullptr; }
  void soundPoll();

  // -- SD card (shared SPI bus; call sdBegin, use SD, then sdEnd) --
  bool sdBegin();
  void sdEnd();

private:
  void recoverI2CBus();                     // unstick SDA, STOP, restart Wire
  void tbISRUpdate();
  bool gt911Read(uint8_t* buf, uint8_t nbytes);
  void mapRawTouch(int16_t rx, int16_t ry, int16_t& sx, int16_t& sy) const;
  void i2sTone(uint16_t freq, uint16_t ms);
  struct WavPlay* _wav = nullptr;           // clip being played (PSRAM), nullptr = none
  bool wavFeed();                           // false = done

  SPIClass* _spi = nullptr;                 // HSPI shared bus (display + SD)
  Adafruit_ST7789* _tft = nullptr;
  GFXcanvas16* _canvas = nullptr;
  bool _night = false;             // setNightFilter()
  uint8_t _touch_addr = 0;
  uint8_t _touch_map = 0;
  bool _kb_present = false;        // keyboard 0x55 ACKed at boot
  uint8_t _last_key = 0;           // last key byte read (for input test)
  uint32_t _last_kb_read = 0;      // keyboard poll throttle
  // runtime I2C recovery (see readKey)
  static const uint16_t KB_FAIL_LIMIT = 30;        // failed reads in a row (~0.5 s)
  static const uint32_t KB_RECOVER_GAP_MS = 5000;  // min time between recoveries
  static const uint8_t  KB_RECOVER_MAX = 3;        // then wait for a good read
  uint16_t _kb_fail_streak = 0;
  uint8_t  _kb_recover_tries = 0;  // recoveries since the last good read
  uint32_t _kb_last_recover = 0;
  uint16_t _i2c_recoveries = 0;    // total since boot
  uint8_t _tb_step = 3;            // trackball pulses required per nav step
  uint32_t _last_nav_ms = 0;       // rate-limit timestamp
  bool _flip = false;
  bool _disp_on = true;
  uint8_t _bl_level = 255;         // brightness setting, 0..255
  uint8_t _bl_step = 0;            // level the backlight chip is at now, 0 (off)..16
  void blApply(uint8_t step);      // move the backlight chip to step 0..16
  uint8_t _kb_duty = 0;            // keyboard backlight duty chosen in Settings
  uint8_t _kb_resend = 0;          // boot re-sends left (the keyboard may reset its light after us)
  uint32_t _kb_resend_at = 0;
  void kbWrite(uint8_t cmd, uint8_t val);
  bool _snd_on = true;
  uint8_t _snd_vol = 6;
  uint32_t _last_activity = 0;

  // trackball state
  volatile static int16_t _tb_x, _tb_y;
  volatile static bool _click_edge;   // set by isrClick on every press edge
  static void IRAM_ATTR isrUp();
  static void IRAM_ATTR isrDown();
  static void IRAM_ATTR isrLeft();
  static void IRAM_ATTR isrRight();
  static void IRAM_ATTR isrClick();
  bool _btn_was_down = false;      // currently tracking a press
  bool _btn_long_fired = false;    // BACK already emitted for this hold
  uint32_t _btn_down_at = 0;       // when the press began
  uint32_t _btn_up_since = 0;      // when the pin first read high (release debounce)

public:
  // live input state for the on-screen input test (Settings)
  void inputDebug(bool& btn, int& px, int& py, uint8_t& lastKey, bool& touch) {
    btn = digitalRead(TDECK_TB_PRESS) == LOW;
    noInterrupts(); px = _tb_x; py = _tb_y; interrupts();
    lastKey = _last_key;
    touch = _touch_addr != 0;
  }
private:

  // touch state
  bool _touching = false;
  bool _t_long_fired = false;   // LONG already emitted for this press
  int16_t _tx = 0, _ty = 0, _t_start_x = 0, _t_start_y = 0;
  uint32_t _t_start_ms = 0;
  bool _t_moved = false;
  bool _pinch = false;
  int16_t _pinch_dist = 0;

  // stuck-touch guard (see ghostFilter() in DeckHW.cpp)
  uint8_t ghostFilter(uint8_t* buf, uint8_t n);
  bool _ghost = false;                 // a stuck point is being dropped
  int16_t _ghost_rx = 0, _ghost_ry = 0;  // its raw position
  int16_t _gc_rx = 0, _gc_ry = 0;      // candidate: a point that hasn't moved...
  uint32_t _gc_ms = 0;                 // ...since this time (0 = none)
  uint16_t _ghosts = 0;
  int16_t _ghost_sx = 0, _ghost_sy = 0;
};
