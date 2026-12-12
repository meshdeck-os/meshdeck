#include "DeckHW.h"
#include "Theme.h"
#include "Emoji.h"
#include <math.h>
#include <string.h>
#include <esp_heap_caps.h>
#include <driver/i2s.h>
#include <SD.h>

volatile int16_t DeckHW::_tb_x = 0;
volatile int16_t DeckHW::_tb_y = 0;
volatile bool DeckHW::_click_edge = false;

void IRAM_ATTR DeckHW::isrUp()    { _tb_y--; }
void IRAM_ATTR DeckHW::isrDown()  { _tb_y++; }
void IRAM_ATTR DeckHW::isrLeft()  { _tb_x--; }
void IRAM_ATTR DeckHW::isrRight() { _tb_x++; }
void IRAM_ATTR DeckHW::isrClick() { _click_edge = true; }

// PSRAM-backed canvas: GFXcanvas16 allocates with malloc which lands in PSRAM
// for large blocks on this board (SPIRAM_USE_MALLOC), so we can use it directly.

bool DeckHW::begin(bool flip_display) {
  _flip = flip_display;

  // Backlight (GPIO42). The T-Deck's backlight chip is not PWM-dimmed: it has
  // 16 levels and steps down one level per short low pulse (see blApply). Hold
  // the pin low first so the chip starts from "off", then go to full.
  pinMode(TDECK_TFT_BL, OUTPUT);
  digitalWrite(TDECK_TFT_BL, LOW);
  delay(3);
  _bl_step = 0;
  blApply(16);

  // display on its own HSPI handle, same wiring pattern as stock MeshCore T-Deck build
  // (MISO is attached once here so the SD card can share the bus without re-routing
  //  pins later - re-routing would steal SCK/MOSI from the radio's SPI host)
  _spi = new SPIClass(HSPI);
  _spi->begin(TDECK_SPI_SCK, TDECK_SPI_MISO, TDECK_SPI_MOSI, TDECK_TFT_CS);
  _tft = new Adafruit_ST7789(_spi, TDECK_TFT_CS, TDECK_TFT_DC, -1);
  _tft->init(240, 320);           // panel is portrait native
  _tft->setRotation(_flip ? 1 : 3);
  _tft->setSPISpeed(40000000);
  _tft->fillScreen(0x0000);

  _canvas = new DeckCanvas(SCREEN_W, SCREEN_H);   // draws UTF-8 + emoji (Emoji.h)
  // Adafruit GFX starts with text wrap ON: a label printed near the right edge
  // carries on at x = 0 one line down, which leaves stray text ("ghosts") on the
  // left of the maps. Only chat/console turned it off, so it depended on which
  // screens had been opened since boot. Clip instead, everywhere.
  _canvas->setTextWrap(false);

  // NOTE: we deliberately do NOT touch the I2C bus here. MeshCore's radio_init()
  // calls Wire.begin() itself; calling Wire.begin() twice (here AND there) leaves
  // the ESP32 I2C driver wedged, which kills the keyboard and touch. All I2C
  // setup and device probing is done once, in initI2CDevices(), AFTER radio_init.

  // trackball
  pinMode(TDECK_TB_UP, INPUT_PULLUP);
  pinMode(TDECK_TB_DOWN, INPUT_PULLUP);
  pinMode(TDECK_TB_LEFT, INPUT_PULLUP);
  pinMode(TDECK_TB_RIGHT, INPUT_PULLUP);
  pinMode(TDECK_TB_PRESS, INPUT_PULLUP);
  // FALLING edge: one clean pulse per roll-detent (CHANGE double-counts and
  // cancels out on a mechanical trackball)
  attachInterrupt(TDECK_TB_UP, isrUp, FALLING);
  attachInterrupt(TDECK_TB_DOWN, isrDown, FALLING);
  attachInterrupt(TDECK_TB_LEFT, isrLeft, FALLING);
  attachInterrupt(TDECK_TB_RIGHT, isrRight, FALLING);
  _click_edge = false;
  attachInterrupt(TDECK_TB_PRESS, isrClick, FALLING);   // catch every click in hardware

  _last_activity = millis();
  return true;
}

// Frees a wedged I2C bus and restarts Wire. Used once at boot (initI2CDevices)
// and again at runtime by readKey() when the keyboard stops answering. Takes
// well under a millisecond. Keyboard and GT911 touch share this bus, so this
// unsticks both.
void DeckHW::recoverI2CBus() {
  // Release the I2C driver so we can drive the pins by hand.
  Wire.end();
  pinMode(TDECK_I2C_SCL, OUTPUT_OPEN_DRAIN);
  pinMode(TDECK_I2C_SDA, INPUT_PULLUP);
  digitalWrite(TDECK_I2C_SCL, HIGH);
  delayMicroseconds(10);
  // Clock SCL until the slave releases SDA (max 16 pulses).
  for (int i = 0; i < 16 && digitalRead(TDECK_I2C_SDA) == LOW; i++) {
    digitalWrite(TDECK_I2C_SCL, LOW);  delayMicroseconds(10);
    digitalWrite(TDECK_I2C_SCL, HIGH); delayMicroseconds(10);
  }
  // Generate a STOP condition (SDA low->high while SCL high) to reset slaves.
  pinMode(TDECK_I2C_SDA, OUTPUT_OPEN_DRAIN);
  digitalWrite(TDECK_I2C_SDA, LOW);  delayMicroseconds(10);
  digitalWrite(TDECK_I2C_SCL, HIGH); delayMicroseconds(10);
  digitalWrite(TDECK_I2C_SDA, HIGH); delayMicroseconds(10);

  // Clean (re)start of the I2C bus.
  Wire.begin(TDECK_I2C_SDA, TDECK_I2C_SCL);
  Wire.setClock(100000);      // 100 kHz - reliable for these peripherals
  Wire.setTimeOut(20);        // 20 ms, not the 1000 ms default: an absent device
                              // must never stall the UI loop for a second
}

// Called ONCE from main, just before the sensor I2C scan. Recovers a wedged
// bus, (re)starts Wire cleanly, sets a sane clock/timeout, and probes the
// keyboard + touch. THE BUS-RECOVERY IS THE KEY FIX: a device left holding SDA
// low (e.g. interrupted mid-read on the previous boot) stalls every I2C
// transaction, which killed the keyboard AND touch AND hung boot for ~2 min.
void DeckHW::initI2CDevices() {
  recoverI2CBus();

  pinMode(TDECK_TOUCH_INT, INPUT);   // GT911 free-runs with INT as input

  // Probe the keyboard (ESP32-C3 at 0x55). It boots its own firmware after
  // peripheral power comes up, so retry for up to ~2 s.
  for (int attempt = 0; attempt < 20 && !_kb_present; attempt++) {
    Wire.beginTransmission((uint8_t)TDECK_KB_ADDR);
    if (Wire.endTransmission() == 0) { _kb_present = true; break; }
    delay(100);
  }

  // Probe GT911 touch at both addresses. If not found, _touch_addr stays 0 and
  // we never poll it (polling an absent device wastes bus time).
  const uint8_t addrs[2] = { 0x5D, 0x14 };
  for (int attempt = 0; attempt < 4 && _touch_addr == 0; attempt++) {
    for (int i = 0; i < 2; i++) {
      Wire.beginTransmission(addrs[i]);
      if (Wire.endTransmission() == 0) { _touch_addr = addrs[i]; break; }
    }
    if (_touch_addr == 0) delay(30);
  }
}

void DeckHW::setRotationFlip(bool flip) {
  _flip = flip;
  if (_tft) _tft->setRotation(flip ? 1 : 3);
}

// Night theme: any pixel with green or blue in it becomes red at ~70% of its
// brightest channel. Pure reds (the Night palette) are left alone, so running
// this again on the same canvas changes nothing.
static void nightFilter(uint16_t* px, size_t n) {
  for (size_t i = 0; i < n; i++) {
    const uint16_t p = px[i];
    if (!(p & 0x07FF)) continue;                 // already pure red (or black)
    uint16_t m = p >> 11;                        // 5-bit red
    const uint16_t g = (p >> 6) & 0x1F;          // green, top 5 of its 6 bits
    const uint16_t b = p & 0x1F;
    if (g > m) m = g;
    if (b > m) m = b;
    px[i] = (uint16_t)(((m * 11) >> 4) << 11);
  }
}

void DeckHW::push() {
  if (_tft && _canvas && _disp_on) {
    if (_night) nightFilter(_canvas->getBuffer(), (size_t)SCREEN_W * SCREEN_H);
    _tft->drawRGBBitmap(0, 0, _canvas->getBuffer(), SCREEN_W, SCREEN_H);
  }
}

// Brightness setting (0..255) to a backlight chip level (0 = off, 1..16).
static uint8_t blStepFor(uint8_t level) {
  if (level == 0) return 0;
  if (level <= 30) return 1;
  return (uint8_t)(1 + ((level - 30) * 15 + 112) / 225);   // 30 -> 1, 255 -> 16
}

// The backlight chip counts pulses: high turns it on at full (16), each short
// low pulse (well under 0.5 ms) steps it down one level, wrapping from 1 back
// to 16, and holding the pin low for over 2.5 ms turns it off. Driving it with
// PWM, as before, sends thousands of step pulses a second, so it ended up at
// whatever level the count happened to land on. That made brightness random
// and could leave the screen dim or dark until brightness was set again.
void DeckHW::blApply(uint8_t step) {
  if (step > 16) step = 16;
  if (step == _bl_step) return;
  if (step == 0) {
    digitalWrite(TDECK_TFT_BL, LOW);
    delay(3);
    _bl_step = 0;
    return;
  }
  if (_bl_step == 0) {
    digitalWrite(TDECK_TFT_BL, HIGH);
    delayMicroseconds(30);
    _bl_step = 16;
  }
  int pulses = (16 + _bl_step - step) % 16;
  static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
  portENTER_CRITICAL(&mux);      // an interrupt must not stretch a low pulse
  for (int i = 0; i < pulses; i++) {
    digitalWrite(TDECK_TFT_BL, LOW);
    delayMicroseconds(1);
    digitalWrite(TDECK_TFT_BL, HIGH);
    delayMicroseconds(1);
  }
  portEXIT_CRITICAL(&mux);
  _bl_step = step;
}

void DeckHW::setBacklight(uint8_t level) {
  _bl_level = level;
  if (_disp_on) blApply(blStepFor(level));
}

// Keyboard backlight. The keyboard's own firmware takes two commands:
// 0x01 <duty> sets the light now, 0x02 <duty> sets the level Alt+B turns on
// (it only accepts > 30). Alt+B keeps toggling the light on the keyboard itself.
#define KB_CMD_LIGHT      0x01
#define KB_CMD_ALTB_LEVEL 0x02

void DeckHW::kbWrite(uint8_t cmd, uint8_t val) {
  Wire.beginTransmission((uint8_t)TDECK_KB_ADDR);
  Wire.write(cmd);
  Wire.write(val);
  Wire.endTransmission();
}

void DeckHW::setKbLight(uint8_t duty) {
  _kb_duty = duty;
  if (duty > 30) kbWrite(KB_CMD_ALTB_LEVEL, duty);
  kbWrite(KB_CMD_LIGHT, _disp_on ? duty : 0);
  // At power-on the keyboard's own chip can still be starting up and switch its
  // light off after this first write, so send it again a few times.
  if (millis() < 20000) { _kb_resend = 4; _kb_resend_at = millis() + 1500; }
}

void DeckHW::kbLightOverride(int duty) {
  if (!_kb_present) return;
  kbWrite(KB_CMD_LIGHT, duty < 0 ? (_disp_on ? _kb_duty : 0) : (uint8_t)duty);
}

void DeckHW::displayOff() {
  if (_disp_on) {
    if (_kb_duty) kbWrite(KB_CMD_LIGHT, 0);   // don't leave the keys lit all night
    blApply(0);
    _tft->enableSleep(true);
    _disp_on = false;
  }
}

void DeckHW::displayOn() {
  if (!_disp_on) {
    _tft->enableSleep(false);
    delay(5);
    _disp_on = true;
    push();
    blApply(blStepFor(_bl_level));
    if (_kb_duty) kbWrite(KB_CMD_LIGHT, _kb_duty);
  }
}

// ---------------- keyboard ----------------

uint8_t DeckHW::readKey() {
  // throttle to ~60 Hz - the keyboard's C3 returns each key once and can drop
  // presses if polled thousands of times a second
  uint32_t now = millis();
  if (now - _last_kb_read < 16) return 0;
  _last_kb_read = now;

  if (_kb_resend && (int32_t)(now - _kb_resend_at) >= 0) {
    _kb_resend--;
    _kb_resend_at = now + 1500;
    if (_kb_duty > 30) kbWrite(KB_CMD_ALTB_LEVEL, _kb_duty);
    kbWrite(KB_CMD_LIGHT, _disp_on ? _kb_duty : 0);
  }

  if (Wire.requestFrom((uint8_t)TDECK_KB_ADDR, (uint8_t)1) != 1) {
    // Runtime bus recovery. A keyboard that answers sends 0x00 when idle, so
    // ~30 failed reads in a row (about half a second) means the bus is wedged
    // (e.g. a device holding SDA low) and keys/backspace would stop working
    // until a reboot. Recover at most once every KB_RECOVER_GAP_MS, and only
    // KB_RECOVER_MAX times until a read succeeds again, so a T-Deck without a
    // keyboard does not keep resetting the bus forever.
    if (_kb_fail_streak < 0xFFFF) _kb_fail_streak++;
    if (_kb_fail_streak >= KB_FAIL_LIMIT &&
        _kb_recover_tries < KB_RECOVER_MAX &&
        (_kb_last_recover == 0 || now - _kb_last_recover >= KB_RECOVER_GAP_MS)) {
      recoverI2CBus();
      _kb_last_recover = millis();
      _kb_recover_tries++;
      _kb_fail_streak = 0;
      _i2c_recoveries++;              // UITask logs it to Terminal + serial
    }
    return 0;
  }
  _kb_fail_streak = 0;
  _kb_recover_tries = 0;              // keyboard answered: allow future recoveries
  if (Wire.available()) {
    uint8_t k = Wire.read();
    if (k != 0 && k != 0xFF) {      // 0x00 / 0xFF are idle values
      _kb_present = true;           // a real key proves the keyboard is alive
      _last_key = k;
      _last_activity = millis();
      return k;
    }
  }
  return 0;
}

// ---------------- trackball + button ----------------

NavEvent DeckHW::readNav() {
  uint32_t now = millis();

  // Button (GPIO0, active low). Debounced. Fire SELECT the moment a press is
  // confirmed (feels instant); a hold past 550 ms cancels the pending select
  // and fires BACK on release instead.
  // Trackball click model - read the SAME way the (reliable) directions are:
  // the press edge is caught by a hardware interrupt (isrClick sets _click_edge),
  // so a quick tap can never be missed even if this loop samples slowly. We then
  // poll the pin only to tell a tap from a hold:
  //   * quick tap  -> SELECT (on release)
  //   * hold >450ms -> BACK
  // A button already held at boot produces no falling edge, so it can't fire.
  bool low = digitalRead(TDECK_TB_PRESS) == LOW;

  if (_click_edge && !_btn_was_down) {            // fresh press detected in hardware
    _click_edge = false;
    _btn_was_down = true;
    _btn_down_at = now;
    _btn_long_fired = false;
    _btn_up_since = 0;
    _last_activity = now;
    noInterrupts(); _tb_x = 0; _tb_y = 0; interrupts();   // a click never scrolls
  }
  if (_btn_was_down) {
    if (low) {
      _btn_up_since = 0;
      if (!_btn_long_fired && now - _btn_down_at > 450) {
        _btn_long_fired = true;
        _last_activity = now;
        return NAV_BACK;                          // held -> back
      }
    } else {                                       // pin is high (released) - debounce it
      if (_btn_up_since == 0) _btn_up_since = now;
      if (now - _btn_up_since > 25) {
        _btn_was_down = false;
        _click_edge = false;                       // drop any bounce edge from the release
        _last_activity = now;
        if (!_btn_long_fired) return NAV_SELECT;   // quick tap -> select
      }
    }
  }

  // Trackball: a physical roll fires a burst of pulses. Emit one nav step once
  // _tb_step pulses accumulate on an axis, rate-limited so a fast roll doesn't
  // fly through the whole list but stays responsive.
  const int TH = _tb_step;
  if (now - _last_nav_ms < 25) return NAV_NONE;

  noInterrupts();
  int16_t x = _tb_x, y = _tb_y;
  interrupts();

  NavEvent ev = NAV_NONE;
  if (y <= -TH)      { noInterrupts(); _tb_y = 0; _tb_x = 0; interrupts(); ev = _flip ? NAV_DOWN : NAV_UP; }
  else if (y >=  TH) { noInterrupts(); _tb_y = 0; _tb_x = 0; interrupts(); ev = _flip ? NAV_UP : NAV_DOWN; }
  else if (x <= -TH) { noInterrupts(); _tb_x = 0; _tb_y = 0; interrupts(); ev = _flip ? NAV_RIGHT : NAV_LEFT; }
  else if (x >=  TH) { noInterrupts(); _tb_x = 0; _tb_y = 0; interrupts(); ev = _flip ? NAV_LEFT : NAV_RIGHT; }

  if (ev != NAV_NONE) { _last_nav_ms = now; _last_activity = now; }
  return ev;
}

// ---------------- GT911 touch ----------------

static bool gt911RegRead(uint8_t addr, uint16_t reg, uint8_t* dst, uint8_t n) {
  Wire.beginTransmission(addr);
  Wire.write((uint8_t)(reg >> 8));
  Wire.write((uint8_t)(reg & 0xFF));
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(addr, n) != n) return false;
  for (uint8_t i = 0; i < n; i++) dst[i] = Wire.read();
  return true;
}

bool DeckHW::gt911Read(uint8_t* buf, uint8_t nbytes) {
  // 0x814E status, then 8-byte points at 0x814F, 0x8157, ...
  // Read status + each point as separate transactions -- one 17-byte
  // request often comes back short on this bus and killed 2-finger pinch.
  memset(buf, 0, nbytes);
  uint8_t st = 0;
  if (!gt911RegRead(_touch_addr, 0x814E, &st, 1)) return false;
  buf[0] = st;
  uint8_t n = st & 0x0F;
  if (n > 2) n = 2;
  for (uint8_t i = 0; i < n && (1 + (i + 1) * 8) <= nbytes; i++) {
    if (!gt911RegRead(_touch_addr, (uint16_t)(0x814F + i * 8), buf + 1 + i * 8, 8))
      break;
  }
  if (st & 0x80) {
    Wire.beginTransmission(_touch_addr);
    Wire.write(0x81); Wire.write(0x4E); Wire.write(0x00);
    Wire.endTransmission();
    return true;
  }
  return false;
}

void DeckHW::mapRawTouch(int16_t rx, int16_t ry, int16_t& sx, int16_t& sy) const {
  switch (_touch_map) {
    default:
    case 0: sx = rx;       sy = ry;       break;
    case 1: sx = 320 - rx; sy = 240 - ry; break;
    case 2: sx = ry;       sy = 240 - rx; break;
    case 3: sx = 320 - ry; sy = rx;       break;
  }
  if (_flip) { sx = 320 - sx; sy = 240 - sy; }
  if (sx < 0) sx = 0; if (sx >= SCREEN_W) sx = SCREEN_W - 1;
  if (sy < 0) sy = 0; if (sy >= SCREEN_H) sy = SCREEN_H - 1;
}

// Stuck-touch guard. Now and then the GT911 keeps reporting a touch that
// isn't there (it calibrates at power-on, so something resting on the glass
// then can leave a "ghost"). The ghost never lifts, so every real touch
// arrives as a second finger, a pinch, and taps and drags stop working until
// the T-Deck is switched off and on. A point that stays within GHOST_R raw
// pixels of one spot for GHOST_MS is taken as stuck: it is dropped from every
// report, and the real finger is handled as a single touch again. The guard
// clears as soon as the chip reports no touch at all. The only cost: a finger
// held perfectly still for GHOST_MS is ignored until it lifts, and a tap on
// the ghost's exact spot does nothing while the ghost is there.
#define GHOST_MS 10000
#define GHOST_R  8

uint8_t DeckHW::ghostFilter(uint8_t* buf, uint8_t n) {
  if (n == 0) {                        // nothing on the glass: no ghost
    _ghost = false;
    _gc_ms = 0;
    return 0;
  }
  int16_t rx[2], ry[2];
  for (uint8_t i = 0; i < n; i++) {
    rx[i] = buf[2 + i * 8] | (buf[3 + i * 8] << 8);
    ry[i] = buf[4 + i * 8] | (buf[5 + i * 8] << 8);
  }
  if (!_ghost) {
    // follow the oldest point that hasn't moved; start over if none is near
    uint32_t now = millis();
    bool near = false;
    for (uint8_t i = 0; i < n && _gc_ms; i++)
      if (abs(rx[i] - _gc_rx) <= GHOST_R && abs(ry[i] - _gc_ry) <= GHOST_R) near = true;
    if (!near) { _gc_rx = rx[0]; _gc_ry = ry[0]; _gc_ms = now ? now : 1; }
    else if (now - _gc_ms >= GHOST_MS) {
      _ghost = true;
      _ghost_rx = _gc_rx; _ghost_ry = _gc_ry;
      mapRawTouch(_ghost_rx, _ghost_ry, _ghost_sx, _ghost_sy);
      _ghosts++;
      Serial.printf("touch: dropping a stuck point at %d,%d\n", _ghost_sx, _ghost_sy);
    }
    if (!_ghost) return n;
  }
  // drop the ghost; move a remaining point into the first slot
  uint8_t kept = 0;
  for (uint8_t i = 0; i < n; i++) {
    if (abs(rx[i] - _ghost_rx) <= GHOST_R && abs(ry[i] - _ghost_ry) <= GHOST_R) continue;
    if (kept != i) memcpy(buf + 1 + kept * 8, buf + 1 + i * 8, 8);
    kept++;
  }
  buf[0] = (buf[0] & 0xF0) | kept;
  return kept;
}

bool DeckHW::readTouch(TouchEvent& ev) {
  ev.kind = TouchEvent::NONE;
  if (_touch_addr == 0) return false;

  uint8_t buf[17];
  bool fresh = gt911Read(buf, 17);
  uint8_t n = fresh ? (buf[0] & 0x0F) : 0;
  if (n > 2) n = 2;
  if (fresh) n = ghostFilter(buf, n);

  if (n >= 2) {
    int16_t ax, ay, bx, by;
    mapRawTouch(buf[2] | (buf[3] << 8), buf[4] | (buf[5] << 8), ax, ay);
    mapRawTouch(buf[10] | (buf[11] << 8), buf[12] | (buf[13] << 8), bx, by);
    int ddx = (int)bx - ax, ddy = (int)by - ay;
    int dist = (int)sqrtf((float)(ddx * ddx + ddy * ddy));
    if (dist < 1) dist = 1;
    _last_activity = millis();
    _touching = true;
    _t_moved = true;
    _t_long_fired = true;
    if (!_pinch) {
      _pinch = true;
      _pinch_dist = (int16_t)dist;
      return false;
    }
    ev.kind = TouchEvent::PINCH;
    ev.x = (int16_t)((ax + bx) / 2);
    ev.y = (int16_t)((ay + by) / 2);
    ev.dx = (int16_t)(dist - _pinch_dist);
    ev.dy = (int16_t)dist;
    _pinch_dist = (int16_t)dist;
    _tx = ev.x; _ty = ev.y;
    return ev.dx != 0;
  }

  if (_pinch) {
    _pinch = false;
    if (n == 0 && fresh) {
      _touching = false;
      ev.kind = TouchEvent::RELEASE;
      ev.x = _tx; ev.y = _ty;
      ev.dx = 0; ev.dy = 0;
      return true;
    }
    if (n == 1) {
      int16_t sx, sy;
      mapRawTouch(buf[2] | (buf[3] << 8), buf[4] | (buf[5] << 8), sx, sy);
      _t_start_x = _tx = sx; _t_start_y = _ty = sy;
      _t_start_ms = millis();
      _t_moved = true;
      return false;
    }
  }

  if (n > 0) {
    int16_t sx, sy;
    mapRawTouch(buf[2] | (buf[3] << 8), buf[4] | (buf[5] << 8), sx, sy);

    _last_activity = millis();
    if (!_touching) {
      _touching = true;
      _t_start_x = _tx = sx; _t_start_y = _ty = sy;
      _t_start_ms = millis();
      _t_moved = false;
      _t_long_fired = false;
      Serial.printf("touch raw=%d,%d  map%d-> %d,%d\n",
                    buf[2] | (buf[3] << 8), buf[4] | (buf[5] << 8),
                    _touch_map, sx, sy);
      return false;
    }
    int16_t ddx = sx - _tx, ddy = sy - _ty;
    // 18px slop so a slightly messy tap is still a TAP (needed for double-tap)
    if (abs(sx - _t_start_x) > 18 || abs(sy - _t_start_y) > 18) _t_moved = true;
    _tx = sx; _ty = sy;
    if (_t_moved && (ddx || ddy)) {
      ev.kind = TouchEvent::DRAG;
      ev.x = sx; ev.y = sy; ev.dx = ddx; ev.dy = ddy;
      return true;
    }
    if (!_t_long_fired && !_t_moved && (millis() - _t_start_ms) >= 550) {
      _t_long_fired = true;
      ev.kind = TouchEvent::LONG;
      ev.x = _tx; ev.y = _ty; ev.dx = 0; ev.dy = 0;
      return true;
    }
    return false;
  }

  if (_touching && fresh) {
    _touching = false;
    bool was_pinch = _pinch;
    _pinch = false;
    int travel = abs(_tx - _t_start_x);
    int travely = abs(_ty - _t_start_y);
    if (travely > travel) travel = travely;
    if (!was_pinch && !_t_long_fired && travel < 22 &&
        millis() - _t_start_ms < 500) {
      ev.kind = TouchEvent::TAP;
      ev.x = _tx; ev.y = _ty; ev.dx = 0; ev.dy = 0;
    } else {
      ev.kind = TouchEvent::RELEASE;
      ev.x = _tx; ev.y = _ty;
      ev.dx = _tx - _t_start_x; ev.dy = _ty - _t_start_y;
    }
    _t_long_fired = false;
    return true;
  }
  return false;
}

// ---------------- sound (I2S speaker) ----------------

void DeckHW::i2sTone(uint16_t freq, uint16_t ms) {
  if (!_snd_on || _snd_vol == 0 || freq == 0) return;
  if (_wav) wavStop();                // a tone (SOS alarm, key click) wins over a clip

  const int RATE = 16000;
  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX);
  cfg.sample_rate = RATE;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  cfg.intr_alloc_flags = 0;
  cfg.dma_buf_count = 4;
  cfg.dma_buf_len = 256;
  if (i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL) != ESP_OK) return;

  i2s_pin_config_t pins = {};
  pins.mck_io_num = I2S_PIN_NO_CHANGE;
  pins.bck_io_num = TDECK_I2S_BCK;
  pins.ws_io_num = TDECK_I2S_WS;
  pins.data_out_num = TDECK_I2S_DOUT;
  pins.data_in_num = I2S_PIN_NO_CHANGE;
  i2s_set_pin(I2S_NUM_0, &pins);

  int16_t amp = 1500 * _snd_vol;      // vol 0..10
  int total = RATE * ms / 1000;
  int half = RATE / freq / 2;
  if (half < 1) half = 1;
  int16_t sample[2];
  int level = amp;
  int cnt = 0;
  size_t written;
  for (int i = 0; i < total; i++) {
    if (++cnt >= half) { cnt = 0; level = -level; }
    sample[0] = sample[1] = level;
    if (i2s_write(I2S_NUM_0, sample, sizeof(sample), &written, pdMS_TO_TICKS(50)) != ESP_OK) break;
  }
  i2s_zero_dma_buffer(I2S_NUM_0);
  i2s_driver_uninstall(I2S_NUM_0);
}

// All UI tones go through i2sTone(), which no-ops when Sound is off or volume is 0.
void DeckHW::beep(uint16_t f, uint16_t ms) { i2sTone(f, ms); }
void DeckHW::alarmTone(uint16_t f, uint16_t ms) {
  const bool on = _snd_on;
  const uint8_t vol = _snd_vol;
  _snd_on = true;
  _snd_vol = 10;
  i2sTone(f, ms);
  _snd_on = on;
  _snd_vol = vol;
}
void DeckHW::chimeMessage() {
  if (!_snd_on || _snd_vol == 0) return;
  i2sTone(1319, 60);
  i2sTone(1760, 90);
}
// Direct message: three rising notes. Mention: high-low-high.
void DeckHW::chimeDM() {
  if (!_snd_on || _snd_vol == 0) return;
  i2sTone(1175, 60);
  i2sTone(1568, 60);
  i2sTone(2093, 100);
}
void DeckHW::chimeMention() {
  if (!_snd_on || _snd_vol == 0) return;
  i2sTone(1976, 70);
  i2sTone(1480, 70);
  i2sTone(1976, 110);
}
void DeckHW::chimeBoot() {
  // Kept for API compatibility; boot is intentionally silent.
  (void)0;
}
void DeckHW::chimeError() {
  if (!_snd_on || _snd_vol == 0) return;
  i2sTone(220, 120);
}

// ---------------- SD card ----------------
// The bus already has MISO attached (see begin()), so no pin re-routing is
// needed - that would break the radio, which shares these pins on another host.

bool DeckHW::sdBegin() {
  return SD.begin(TDECK_SD_CS, *_spi, 10000000);
}

void DeckHW::sdEnd() {
  SD.end();
}
