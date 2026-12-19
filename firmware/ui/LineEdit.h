#pragma once
/*
 * One-line text editor with a cursor, for the chat message box and the quick
 * message editor. It works on a caller-owned buffer and caller-owned length /
 * cursor / scroll variables, so a screen keeps its own fields and just wraps
 * them when it needs to edit or draw:
 *
 *   LineEdit ed{_compose, sizeof(_compose), _clen, _cur, _cview};
 *   ed.insert("abc", 3, limit);
 *
 * Text is UTF-8: the cursor only stops on character boundaries, Backspace
 * removes a whole character (an emoji with its modifiers is one), and every
 * limit is in bytes (what goes on air). draw() needs the screen canvas
 * (DeckCanvas, Emoji.h), which draws emoji in colour and accents as letters.
 */
#include <Arduino.h>
#include <Adafruit_GFX.h>

struct LineEdit {
  char* buf;      // NUL-terminated text
  int   cap;      // buffer size in bytes (incl. the NUL)
  int&  len;      // bytes used
  int&  cur;      // cursor: byte offset 0..len, always on a character boundary
  int&  view;     // first byte shown (horizontal scroll), kept up by draw()

  // Insert up to n bytes of s at the cursor, keeping the text within
  // max_bytes (and the buffer). Never splits a UTF-8 character. Returns the
  // bytes inserted (less than n when it had to stop at the limit).
  int  insert(const char* s, int n, int max_bytes);
  bool left();                 // one character; false at the start
  bool right();                // one character; false at the end
  void home() { cur = 0; }
  void end()  { cur = len; }
  bool backspace();            // the character before the cursor
  void deleteWordBack();       // spaces, then the word before the cursor
  void clear();
  void set(const char* s);     // replace all text, cursor at the end
  void fixup();                // clamp len/cur/view after outside changes

  // Draw the line in a w px wide box at (x, y) (y = top of the 8 px text),
  // scrolled so the cursor stays in view. "<" / ">" in the margins show text
  // hidden on either side. caret = draw the cursor bar. scale = text size
  // (the text is then 8 * scale px tall; the margin marks stay small).
  void draw(Adafruit_GFX& g, int x, int y, int w, uint16_t fg, uint16_t caret_col,
            uint16_t mark_col, bool caret, int scale = 1);
  // The cursor offset for a tap at px x (as laid out by the last draw at x0).
  int  hit(int x0, int x, int scale = 1) const;

  static bool isCont(char c) { return ((uint8_t)c & 0xC0) == 0x80; }
  static int  chars(const char* s, int from, int to);   // characters in [from, to)
};
