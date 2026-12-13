#pragma once
/*
 * Find my T-Deck: make a misplaced T-Deck easy to find.
 *
 * Two ways to set it off:
 *   - Over LoRa: a direct message whose whole text is the code word set in
 *     Settings -> Find code word (case and surrounding spaces ignored). Only
 *     DMs from contacts count, never channels or rooms, so the word isn't
 *     broadcast. A blank code word (the default) turns this off. The T-Deck
 *     answers the sender with a short DM ("Find: alarm on, battery 78%").
 *   - Over Wi-Fi: the Find button on the remote screen page (GET /find).
 *   - Over Wi-Fi without the remote screen: while a code word is set and the
 *     T-Deck is on Wi-Fi, a tiny Find-only web server listens on port 80
 *     (http://<address>/). Its page asks for the code word and does nothing
 *     else; after FIND_WEB_TRIES wrong words it refuses for a minute. It makes
 *     way for the remote screen (same port), which has its own Find button.
 *
 * The alarm plays a loud two-tone pattern at full volume, even when Sounds is
 * off or the volume is 0, turns the screen on at full brightness, flashes the
 * screen and the keyboard light, and shows a full-screen "Find my T-Deck" page
 * over the lock screen. Any key, trackball move or touch stops it (it does not
 * unlock the lock screen), and it stops by itself after FIND_MAX_MS.
 *
 * The code word lives in /find.cfg on SPIFFS (not in DeckSettings).
 */
#include "UITask.h"

#define FIND_CODE_LEN 24          // code word + NUL
#define FIND_CODE_MIN 4           // shorter words are refused (too easy to guess)
#define FIND_MAX_MS   120000UL    // the alarm stops by itself after 2 minutes
#define FIND_WEB_TRIES 5          // wrong code words before the listener waits a minute

namespace Find {

struct Cfg {
  uint8_t ver;
  char code[FIND_CODE_LEN];       // "" = Find by DM off (default)
};
extern Cfg cfg;
void loadCfg();
void saveCfg();

// Sound the alarm (from the next loop()). who: shown on the page, e.g. a
// contact name or "remote screen".
void request(const char* who);
bool active();
void stop(UITask& ui);

// From UITask's DM handler. sender/body: ASCII-cleaned; key6: sender's public
// key prefix (for the reply). True if the message was the code word.
bool onDM(UITask& ui, const char* sender, const char* body, const uint8_t* key6);

void loop(UITask& ui);            // call every UI loop: starts, sounds, times out,
                                  // runs the Wi-Fi listener
void webStop();                   // free port 80 (before the remote screen starts)

// For FindScreen
bool flashPhase();
const char* who();

}  // namespace Find

class FindScreen : public Screen {
public:
  FindScreen(UITask& u) : Screen(u) {}
  void draw() override;
  bool key(uint8_t c) override { Find::stop(ui); return true; }
  bool nav(NavEvent e) override { Find::stop(ui); return true; }
  bool touch(const TouchEvent& e) override { Find::stop(ui); return true; }
};
