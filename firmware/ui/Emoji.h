#pragma once
/*
 * MeshDeck UTF-8 text + colour emoji.
 *
 * The 5x7 GFX font only has ASCII. Message text, sender and contact names are
 * kept as UTF-8 and drawn through DeckCanvas, which decodes UTF-8 as it is
 * printed:
 *   - emoji from the built-in set (EmojiData.h, Twemoji, CC-BY 4.0) are drawn
 *     as small colour bitmaps sized to the text (10 px at size 1, 18 px at 2)
 *   - accented Latin letters and common punctuation fold to ASCII (e-acute -> e)
 *   - variation selectors, skin tones and ZWJ joins are skipped (the base emoji shows)
 *   - anything else is a neutral placeholder box (no more '?')
 *
 * Emo::cluster() gives the same widths the canvas draws, so layout code can
 * measure UTF-8 text without drawing it.
 */
#include <Arduino.h>
#include <Adafruit_GFX.h>

namespace Emo {

// Decode one UTF-8 code point. Returns bytes used (0 at the end of the string).
// Invalid or incomplete bytes give cp = 0xFFFD and use 1 byte.
int decode(const char* s, uint32_t& cp);
int encode(uint32_t cp, char* out);          // UTF-8 bytes written (1..4), no NUL

int find(uint32_t cp);                       // bitmap index, or -1
int count();                                 // emoji in the set
uint32_t cpAt(int idx);
bool needsVS16(uint32_t cp);                 // text-style by default: send with U+FE0F
const char* fold(uint32_t cp);               // ASCII stand-in for a Latin letter / punctuation, or nullptr
bool invisible(uint32_t cp);                 // variation selectors, skin tones, tags, keycap mark
bool emojiLike(uint32_t cp);                 // drawn emoji-sized (bitmap or placeholder)
inline bool isRI(uint32_t cp) { return cp >= 0x1F1E6 && cp <= 0x1F1FF; }   // flag letters

int size(int ts);                            // emoji px at text size ts
inline int advance(int ts) { return size(ts) + 1; }

// One display unit at s (a character, or an emoji with its modifiers / ZWJ
// parts / flag pair). Returns bytes used; *px = width at text size ts.
int cluster(const char* s, int ts, int* px);
int width(const char* s, int ts = 1);        // px of a one-line string
int widthN(const char* s, int n, int ts = 1);

// Draw bitmap idx with its top-left at x,y, px tall (EMOJI_SM / EMOJI_LG, others scale)
void draw(GFXcanvas16& c, int x, int y, int idx, int px);
// Draw the first emoji of a UTF-8 string (placeholder box if not in the set)
void drawStr(GFXcanvas16& c, int x, int y, const char* utf8, int px, uint16_t box_col);

// Copy src into dst (dst_sz bytes) as whole clusters that fit max_px at text
// size ts; ".." when cut. Control chars become spaces. Returns px used.
int fit(char* dst, size_t dst_sz, const char* src, int max_px, int ts = 1);
// Byte offset into s[0..len) so that the tail from there fits max_px.
int tailFrom(const char* s, int len, int max_px, int ts = 1);
// Start of the last cluster in s[0..len) (for backspace).
int prevCluster(const char* s, int len);

// In place: keep valid UTF-8, \n \t -> space, drop other controls and an
// incomplete sequence at the end, other invalid bytes -> '?'.
void clean(char* s);
// Copy at most dst_sz-1 bytes without splitting a code point.
void copy(char* dst, size_t dst_sz, const char* src);
// One grapheme-like emoji cluster and nothing else? (reaction check)
bool isSingleEmoji(const char* s);
// Emoji key for comparing reactions: copy without U+FE0F, at most dst_sz-1 bytes.
void normKey(char* dst, size_t dst_sz, const char* src);
// Name / mention key: accented Latin folded to ASCII, emoji and other
// characters kept as UTF-8, variation selectors and skin tones dropped, so a
// name with an e-acute, the same name typed with a plain e, and either with
// an emoji sent with or without U+FE0F all compare alike.
void foldKey(char* dst, size_t dst_sz, const char* src);

// Emoji picker data
int pickCount();
int pickAt(int i);                           // bitmap index of picker cell i
int catCount();
const char* catName(int c);
int catStart(int c);                         // first picker cell of category c
int catOf(int pick_i);
int quickCount();
int quickAt(int i);                          // bitmap index
const char* mcoReact(int i);                 // MeshCore Open reaction emoji i (UTF-8) or nullptr

// Recently picked emoji, persisted in /emoji_recent.cfg
#define EMO_RECENT_MAX 14
void recentLoad();
void recentPush(int idx);
int  recentCount();
int  recentAt(int i);                        // bitmap index

}  // namespace Emo

// The screen canvas: GFXcanvas16 that draws UTF-8 (see above).
class DeckCanvas : public GFXcanvas16 {
public:
  DeckCanvas(uint16_t w, uint16_t h) : GFXcanvas16(w, h) {}
  size_t write(uint8_t c) override;
  using Print::write;
private:
  void emit(uint32_t cp);
  uint32_t _cp = 0;
  uint8_t _need = 0;       // continuation bytes still expected
  bool _join = false;      // after a ZWJ: the next emoji is part of the previous one
  bool _ri = false;        // after a flag letter: the next one completes the flag
};
