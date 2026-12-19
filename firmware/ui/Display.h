#pragma once
/*
 * Settings > Display: colour theme (Default / Sunlight / Night) and text size
 * (Normal / Large / Huge). Palettes and the text-size helpers are in Theme.h.
 *
 * Both take effect at once and are kept in /display.cfg on SPIFFS (not in
 * DeckSettings). With no file the device looks exactly as before. The older
 * "Large chat text" switch still works on its own: chat uses at least 2x
 * text while it is on, whatever the text size.
 */
#include "UITask.h"

namespace Display {

struct Cfg {
  uint8_t ver;
  uint8_t theme;     // ThemeId
  uint8_t txt;       // TextSize
};
extern Cfg cfg;
void loadCfg();                    // read /display.cfg (defaults if missing)
void saveCfg();
void apply(UITask& ui);            // palette, night filter, text size from cfg
const char* sizeName(uint8_t s);

}  // namespace Display

class DisplayScreen : public Screen {
public:
  DisplayScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
private:
  void adjust(int dir);
  int rowH() const;
  int _sel = 0;
  bool _armed = false;      // touch: the highlighted row was tapped once
};
