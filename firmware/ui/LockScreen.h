#pragma once
/*
 * Lock screen (roadmap item 7).
 *
 * Not a normal screen in the navigation stack: UITask draws it over whatever
 * screen is current and sends it all input while it is showing, so unlocking
 * returns to exactly where you were. It appears when the display goes to
 * sleep (or dims, with Always-on clock), at boot, and from Home with '0'.
 *
 * Settings live in /lock.cfg (mode + 4-digit PIN), not in DeckSettings.
 * Default is off, so nothing changes until the user turns it on.
 */
#include "UITask.h"

#define LOCK_OFF 0
#define LOCK_ON  1    // click or swipe up to unlock
#define LOCK_PIN 2    // ... then a 4-digit PIN

class LockScreen : public Screen {
public:
  LockScreen(UITask& u) : Screen(u) {}

  void load();                          // read /lock.cfg (call once at boot)
  uint8_t mode() const { return _mode; }
  bool hasPin() const { return _pin[0] != 0; }
  // Off / on / on with PIN. Asking for PIN with no PIN saved opens Set PIN
  // instead; the mode changes once a PIN has been entered twice.
  void setMode(uint8_t m);
  void startSetPin();                   // keypad: new PIN, then repeat it

  bool lockNow();                       // show the lock; false when the lock is off
  void onSleep();                       // the screen is going dark / dimming
  void unlockNow();
  bool showing() const { return _phase != PH_NONE; }

  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
  void tick1s() override;

private:
  enum Phase : uint8_t { PH_NONE = 0, PH_FACE, PH_PIN, PH_NEW, PH_REPEAT };
  void save();
  void drawFace();
  void drawPad();
  void tryUnlock();                     // click / swipe on the face
  void padPress(int idx);               // keypad button 0..11
  void addDigit(char d);
  void submit();
  void cancelPad();
  int  waitLeft() const;                // seconds of the wrong-PIN wait left, 0 = none

  uint8_t  _mode = LOCK_OFF;
  char     _pin[5] = "";                // saved PIN, "" = none
  Phase    _phase = PH_NONE;
  char     _entry[5] = "";              // digits typed so far
  char     _first[5] = "";              // Set PIN: the first entry
  int      _kp = 4;                     // keypad button under the trackball (4 = "5")
  uint8_t  _fails = 0;                  // wrong PINs since the last wait
  uint32_t _wait_until = 0;             // millis() when the wrong-PIN wait ends, 0 = none
  char     _msg[40] = "";               // line under the PIN dots
  uint16_t _msg_col = 0;
};
