#pragma once
#include <stdint.h>

// RGB565 helpers
#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

/*
 * Colour themes (Settings > Display). The C_* names below read the live
 * palette, so every screen follows the theme without its own code. Default
 * is the original MeshDeck dark look, value for value. Sunlight is black on
 * white with strong colours, for reading outdoors. Night is dim reds on black
 * (DeckHW also turns anything else on screen, such as map tiles, into red).
 *
 * Rules for screen code: use the C_* names, not raw values, and never copy a
 * C_* value into a static or a table at start-up (it would keep the colour of
 * the theme at that moment): keep a pointer (&C_GREEN) or pick at draw time.
 * Text on a coloured fill uses C_BG (dark on bright in Default and Night,
 * white on strong colour in Sunlight), or C_ON_FILL where it was white.
 */
struct Palette {
  uint16_t bg, bg_alt, bg_raised;          // background, cards / rows, selected row / input bar
  uint16_t fg, fg_dim, fg_faint;           // primary, secondary text; hairlines / disabled
  uint16_t accent, accent_dk;              // brand blue; dark blue selection fill
  uint16_t green, yellow, orange, red, purple, cyan, pink;
  uint16_t bub_in, bub_out, bub_out_txt;   // chat bubbles
  uint16_t quote_out;                      // quote line on our own bubbles
  uint16_t on_fill;                        // light text on a red / coloured badge
  uint16_t hilite;                         // strongest contrast to bg: focus outlines
  uint16_t map_bg, map_land, map_grid, map_city;
  uint16_t names[8];                       // colour-coded usernames
};
extern Palette g_pal;

#define C_BG          (g_pal.bg)           // near-black background
#define C_BG_ALT      (g_pal.bg_alt)       // cards / list rows
#define C_BG_RAISED   (g_pal.bg_raised)    // selected row / input bar
#define C_FG          (g_pal.fg)           // primary text
#define C_FG_DIM      (g_pal.fg_dim)       // secondary text
#define C_FG_FAINT    (g_pal.fg_faint)     // hairlines, disabled
#define C_ACCENT      (g_pal.accent)       // brand blue
#define C_ACCENT_DK   (g_pal.accent_dk)
#define C_GREEN       (g_pal.green)
#define C_YELLOW      (g_pal.yellow)
#define C_ORANGE      (g_pal.orange)
#define C_RED         (g_pal.red)
#define C_PURPLE      (g_pal.purple)
#define C_CYAN        (g_pal.cyan)
#define C_PINK        (g_pal.pink)
#define C_ON_FILL     (g_pal.on_fill)      // white text on a coloured badge
#define C_HILITE      (g_pal.hilite)       // white focus outline (black in Sunlight)

// chat bubbles
#define C_BUB_IN      (g_pal.bub_in)       // incoming bubble
#define C_BUB_OUT     (g_pal.bub_out)      // outgoing bubble
#define C_BUB_OUT_TXT (g_pal.bub_out_txt)
#define C_QUOTE_OUT   (g_pal.quote_out)    // quote text on our own (blue) bubbles

// map
#define C_MAP_BG      (g_pal.map_bg)
#define C_MAP_LAND    (g_pal.map_land)     // coastline stroke
#define C_MAP_GRID    (g_pal.map_grid)
#define C_MAP_CITY    (g_pal.map_city)
#define C_MAP_SELF    C_GREEN
#define C_MAP_NODE    C_CYAN
#define C_MAP_RPT     C_ORANGE

// terminal colors
#define C_TERM_TX     C_CYAN
#define C_TERM_RX     C_GREEN
#define C_TERM_SYS    C_FG_DIM
#define C_TERM_ERR    C_RED
#define C_TERM_IN     C_YELLOW

// palette for colour-coded usernames
#define NAME_COLORS   (g_pal.names)

enum ThemeId : uint8_t { THEME_DEFAULT = 0, THEME_SUNLIGHT, THEME_NIGHT, THEME_COUNT };

namespace Theme {
void set(uint8_t id);              // switch the live palette (Display::apply does the rest)
uint8_t id();
const char* name(uint8_t id);
// A colour stored earlier (Terminal lines, a status message) in any theme's
// palette, as the same role in the current theme. Other colours pass through.
uint16_t remap(uint16_t c);
}

// ---- text size (Settings > Display) ----
// 0 Normal (the original 6x8 font), 1 Large, 2 Huge. The UI font is the GFX
// 6x8 font at a whole-number scale, so:
//   txtRead()  chat messages, compose box, toasts:  1 / 2 / 3
//   txtList()  list rows (names, labels):           1 / 2 / 2
//   txtSub()   second line of a list row:           1 / 1 / 2
enum TextSize : uint8_t { TXT_NORMAL = 0, TXT_LARGE, TXT_HUGE, TXT_COUNT };
extern uint8_t g_txt;
static inline int txtRead() { return g_txt + 1; }
static inline int txtList() { return g_txt ? 2 : 1; }
static inline int txtSub()  { return g_txt >= TXT_HUGE ? 2 : 1; }

// status bar
#define STATUS_H      18
#define SCREEN_W      320
#define SCREEN_H      240
