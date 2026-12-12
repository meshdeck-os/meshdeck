#include "Display.h"
#include <SPIFFS.h>
#include <string.h>

#define DISPLAY_CFG_FILE "/display.cfg"

// ---------------------------------------------------------------- palettes

#define PAL_RED(v) RGB565(v, 0, 0)

static constexpr Palette PALETTES[THEME_COUNT] = {
  // Default: the original MeshDeck dark theme (do not change these values)
  {
    RGB565(10, 12, 16), RGB565(22, 26, 34), RGB565(34, 40, 52),
    RGB565(230, 234, 240), RGB565(140, 148, 160), RGB565(80, 86, 98),
    RGB565(64, 156, 255), RGB565(28, 74, 130),
    RGB565(70, 200, 120), RGB565(240, 200, 70), RGB565(250, 150, 60), RGB565(240, 90, 90),
    RGB565(180, 120, 240), RGB565(80, 210, 220), RGB565(240, 120, 180),
    RGB565(38, 44, 58), RGB565(30, 90, 160), RGB565(235, 240, 248),
    RGB565(170, 195, 230),
    0xFFFF, 0xFFFF,
    RGB565(8, 10, 14), RGB565(60, 70, 88), RGB565(24, 28, 38), RGB565(120, 128, 142),
    { RGB565(80, 210, 220), RGB565(70, 200, 120), RGB565(240, 200, 70), RGB565(180, 120, 240),
      RGB565(240, 120, 180), RGB565(250, 150, 60), RGB565(120, 180, 255), RGB565(160, 220, 160) }
  },
  // Sunlight: black on white, strong dark colours that read in direct sun.
  // Selection fills are light tints so black text stays readable on them.
  {
    RGB565(255, 255, 255), RGB565(226, 231, 238), RGB565(196, 208, 224),
    RGB565(0, 0, 0), RGB565(50, 56, 66), RGB565(118, 124, 134),
    RGB565(0, 82, 214), RGB565(168, 200, 248),
    RGB565(0, 135, 50), RGB565(165, 105, 0), RGB565(215, 85, 0), RGB565(205, 0, 0),
    RGB565(118, 40, 190), RGB565(0, 120, 150), RGB565(195, 0, 115),
    RGB565(222, 228, 236), RGB565(0, 82, 200), RGB565(255, 255, 255),
    RGB565(205, 222, 255),
    0xFFFF, 0x0000,
    RGB565(250, 250, 246), RGB565(70, 80, 96), RGB565(214, 220, 228), RGB565(40, 44, 52),
    { RGB565(0, 120, 150), RGB565(0, 135, 50), RGB565(165, 105, 0), RGB565(118, 40, 190),
      RGB565(195, 0, 115), RGB565(215, 85, 0), RGB565(0, 82, 214), RGB565(40, 110, 40) }
  },
  // Night: only dim reds on black, to keep night vision. Roles differ by
  // brightness. Every value is pure red, so DeckHW's night filter (which
  // turns any other colour on screen red) leaves them as they are.
  {
    PAL_RED(0), PAL_RED(28), PAL_RED(52),
    PAL_RED(215), PAL_RED(150), PAL_RED(90),
    PAL_RED(255), PAL_RED(80),
    PAL_RED(185), PAL_RED(235), PAL_RED(200), PAL_RED(255),
    PAL_RED(165), PAL_RED(195), PAL_RED(175),
    PAL_RED(40), PAL_RED(88), PAL_RED(235),
    PAL_RED(165),
    0x0000, PAL_RED(255),                        // dark text on a red badge; focus
    PAL_RED(0), PAL_RED(120), PAL_RED(36), PAL_RED(150),
    { PAL_RED(195), PAL_RED(185), PAL_RED(235), PAL_RED(165),
      PAL_RED(175), PAL_RED(200), PAL_RED(220), PAL_RED(150) }
  },
};

// The live palette. Constant-initialised to Default, so screens and members
// built before begin() (UITask's toast colour) already see the right values.
Palette g_pal = PALETTES[THEME_DEFAULT];
uint8_t g_txt = TXT_NORMAL;

static uint8_t s_theme = THEME_DEFAULT;

namespace Theme {

void set(uint8_t t) {
  if (t >= THEME_COUNT) t = THEME_DEFAULT;
  s_theme = t;
  g_pal = PALETTES[t];
}

uint8_t id() { return s_theme; }

const char* name(uint8_t t) {
  static const char* const N[THEME_COUNT] = { "Default", "Sunlight", "Night" };
  return N[t < THEME_COUNT ? t : 0];
}

uint16_t remap(uint16_t c) {
  const size_t n = sizeof(Palette) / sizeof(uint16_t);
  const uint16_t* cur = (const uint16_t*)&g_pal;
  for (size_t i = 0; i < n; i++) if (cur[i] == c) return c;   // already this theme's
  for (int t = 0; t < THEME_COUNT; t++) {
    if (t == s_theme) continue;
    const uint16_t* p = (const uint16_t*)&PALETTES[t];
    for (size_t i = 0; i < n; i++) if (p[i] == c) return cur[i];
  }
  return c;
}

}  // namespace Theme

// ---------------------------------------------------------------- config

namespace Display {

Cfg cfg = { 1, THEME_DEFAULT, TXT_NORMAL };

void loadCfg() {
  File f = SPIFFS.open(DISPLAY_CFG_FILE, "r");
  if (!f) return;                     // defaults: the original look
  Cfg c = cfg;
  f.read((uint8_t*)&c, sizeof(c));    // a shorter (older) file leaves the rest at defaults
  f.close();
  if (c.ver != 1) return;
  if (c.theme >= THEME_COUNT) c.theme = THEME_DEFAULT;
  if (c.txt >= TXT_COUNT) c.txt = TXT_NORMAL;
  cfg = c;
}

void saveCfg() {
  File f = SPIFFS.open(DISPLAY_CFG_FILE, "w");
  if (!f) return;
  f.write((const uint8_t*)&cfg, sizeof(cfg));
  f.close();
}

void apply(UITask& ui) {
  Theme::set(cfg.theme);
  ui.hw.setNightFilter(cfg.theme == THEME_NIGHT);
  g_txt = cfg.txt < TXT_COUNT ? cfg.txt : TXT_NORMAL;
  ui.requestDraw();
}

const char* sizeName(uint8_t s) {
  static const char* const N[TXT_COUNT] = { "Normal", "Large", "Huge" };
  return N[s < TXT_COUNT ? s : 0];
}

}  // namespace Display

// ---------------------------------------------------------------- Settings > Display

enum DRow : int { DR_THEME = 0, DR_SIZE, DR_BIGCHAT, DR_COUNT };

static const char* const DR_LABEL[DR_COUNT] = { "Theme", "Text size", "Large chat text" };

#define DR_TOP   (STATUS_H + 4)
#define DR_VAL_W 120                      // touch: value column on the right

int DisplayScreen::rowH() const { return 10 + 8 * txtList(); }   // 18 at Normal

void DisplayScreen::enter() {
  if (_sel < 0 || _sel >= DR_COUNT) _sel = 0;
  _armed = false;
}

void DisplayScreen::draw() {
  using namespace Display;
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Display");

  const int ls = txtList(), rh = rowH();
  c.setTextSize(ls);
  for (int r = 0; r < DR_COUNT; r++) {
    const int y = DR_TOP + r * rh;
    const bool sel = r == _sel;
    if (sel) c.fillRoundRect(2, y - 1, SCREEN_W - 4, rh - 1, 4, C_BG_RAISED);
    c.setTextColor(sel ? C_FG : C_FG_DIM);
    c.setCursor(8, y + 4);
    c.print(DR_LABEL[r]);

    char v[24] = "";
    switch (r) {
      case DR_THEME:   strcpy(v, Theme::name(cfg.theme)); break;
      case DR_SIZE:    strcpy(v, sizeName(cfg.txt)); break;
      case DR_BIGCHAT: strcpy(v, (ui.set.ui_flags & UIF_BIGTEXT) ? "on" : "off"); break;
    }
    if (sel && r != DR_BIGCHAT) {
      char t[28];
      snprintf(t, sizeof(t), "< %s >", v);
      strcpy(v, t);
    }
    c.setTextColor(sel ? C_ACCENT : C_FG_FAINT);
    c.setCursor(SCREEN_W - 8 - (int)strlen(v) * 6 * ls, y + 4);
    c.print(v);
  }

  // preview: a chat bubble pair at the chat text size, and a colour strip
  const int py = DR_TOP + DR_COUNT * rh + 6;
  c.drawFastHLine(0, py - 3, SCREEN_W, C_FG_FAINT);
  int cs = txtRead();
  if ((ui.set.ui_flags & UIF_BIGTEXT) && cs < 2) cs = 2;
  c.setTextSize(cs);
  const char* in_txt = "Hi, how is it?";   // short enough to fit at Huge (no wrap here)
  const char* out_txt = "All good here";
  int iw = (int)strlen(in_txt) * 6 * cs + 12, ow = (int)strlen(out_txt) * 6 * cs + 12;
  if (iw > SCREEN_W - 16) iw = SCREEN_W - 16;
  if (ow > SCREEN_W - 16) ow = SCREEN_W - 16;
  const int bh = 8 * cs + 10;
  c.fillRoundRect(6, py, iw, bh, 6, C_BUB_IN);
  c.setTextColor(C_FG);
  c.setCursor(12, py + 5);
  for (const char* p = in_txt; *p && c.getCursorX() + 6 * cs <= 6 + iw - 4; p++) c.write(*p);
  const int oy = py + bh + 4;
  c.fillRoundRect(SCREEN_W - 6 - ow, oy, ow, bh, 6, C_BUB_OUT);
  c.setTextColor(C_BUB_OUT_TXT);
  c.setCursor(SCREEN_W - ow, oy + 5);
  for (const char* p = out_txt; *p && c.getCursorX() + 6 * cs <= SCREEN_W - 10; p++) c.write(*p);

  const int sy = oy + bh + 6;
  const uint16_t strip[] = { C_ACCENT, C_GREEN, C_YELLOW, C_ORANGE, C_RED, C_PURPLE, C_CYAN, C_PINK };
  if (sy + 8 < SCREEN_H - 14) {
    for (int i = 0; i < 8; i++) c.fillRoundRect(8 + i * 38, sy, 32, 8, 3, strip[i]);
  }

  c.setTextSize(1);
  const char* h;
  switch (_sel) {
    case DR_THEME: h = cfg.theme == THEME_NIGHT ? "red only, keeps night vision; lower brightness too"
                     : cfg.theme == THEME_SUNLIGHT ? "black on white, for bright daylight"
                     : "the standard dark look"; break;
    case DR_SIZE:  h = "chat, lists, Settings, Home and pop-ups"; break;
    default:       h = "chat at least 2x, even at Normal size"; break;
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, SCREEN_H - 11);
  c.print(h);
}

void DisplayScreen::adjust(int dir) {
  using namespace Display;
  switch (_sel) {
    case DR_THEME: cfg.theme = (uint8_t)((cfg.theme + THEME_COUNT + dir) % THEME_COUNT); break;
    case DR_SIZE:  cfg.txt = (uint8_t)((cfg.txt + TXT_COUNT + dir) % TXT_COUNT); break;
    case DR_BIGCHAT:
      ui.set.ui_flags ^= UIF_BIGTEXT;
      ui.saveSettings();
      ui.requestDraw();
      return;
    default: return;
  }
  saveCfg();
  apply(ui);
}

bool DisplayScreen::key(uint8_t k) {
  if (k == 0x0D || k == ' ') { adjust(1); return true; }
  return false;                           // backspace = back
}

bool DisplayScreen::nav(NavEvent e) {
  switch (e) {
    case NAV_UP:     if (_sel > 0) _sel--; _armed = false; return true;
    case NAV_DOWN:   if (_sel < DR_COUNT - 1) _sel++; _armed = false; return true;
    case NAV_LEFT:   adjust(-1); return true;
    case NAV_RIGHT:  adjust(1); return true;
    case NAV_SELECT: adjust(1); return true;
    default:         return false;
  }
}

// A tap highlights a row; a second tap changes it. On a highlighted row the
// left part of the value steps back and the rest steps forward.
bool DisplayScreen::touch(const TouchEvent& e) {
  if (e.kind != TouchEvent::TAP) return false;   // swipe right = back
  const int rh = rowH();
  if (e.y < DR_TOP || e.y >= DR_TOP + DR_COUNT * rh) return true;
  const int r = (e.y - DR_TOP) / rh;
  if (r != _sel || !_armed) { _sel = r; _armed = true; ui.requestDraw(); return true; }
  if (r != DR_BIGCHAT && e.x >= SCREEN_W - DR_VAL_W) adjust(e.x < SCREEN_W - DR_VAL_W * 2 / 3 ? -1 : 1);
  else adjust(1);
  return true;
}
