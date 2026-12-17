#include "LineEdit.h"
#include "Emoji.h"
#include <string.h>

int LineEdit::chars(const char* s, int from, int to) {
  int n = 0;
  for (int i = from; i < to; i++)
    if (!isCont(s[i])) n++;
  return n;
}

void LineEdit::fixup() {
  if (len < 0) len = 0;
  if (len > cap - 1) len = cap - 1;
  buf[len] = 0;
  if (cur < 0) cur = 0;
  if (cur > len) cur = len;
  while (cur > 0 && isCont(buf[cur])) cur--;
  if (view < 0 || view > cur) view = cur;
  while (view > 0 && isCont(buf[view])) view--;
}

int LineEdit::insert(const char* s, int n, int max_bytes) {
  if (!s || n <= 0) return 0;
  fixup();
  int lim = max_bytes < cap - 1 ? max_bytes : cap - 1;
  int take = lim - len;
  if (take <= 0) return 0;
  if (take > n) take = n;
  // stopped inside a character: leave that whole character out
  while (take > 0 && take < n && isCont(s[take])) take--;
  if (take <= 0) return 0;
  memmove(buf + cur + take, buf + cur, len - cur + 1);
  memcpy(buf + cur, s, take);
  len += take;
  cur += take;
  return take;
}

// Left / right / Backspace step over a whole character as drawn: an emoji
// with its U+FE0F, skin tone or joined parts, or a flag, is one step.
bool LineEdit::left() {
  if (cur <= 0) return false;
  cur = Emo::prevCluster(buf, cur);
  return true;
}

bool LineEdit::right() {
  if (cur >= len) return false;
  int px;
  const int n = Emo::cluster(buf + cur, 1, &px);
  cur += n > 0 ? n : 1;
  if (cur > len) cur = len;
  while (cur < len && isCont(buf[cur])) cur++;
  return true;
}

// next / previous display unit from byte offset p (within buf[0..len))
static int nextAt(const char* buf, int len, int p, int* px) {
  const int n = Emo::cluster(buf + p, 1, px);
  int q = p + (n > 0 ? n : 1);
  return q > len ? len : q;
}

bool LineEdit::backspace() {
  fixup();
  const int e = cur;
  if (!left()) return false;
  memmove(buf + cur, buf + e, len - e + 1);
  len -= e - cur;
  return true;
}

void LineEdit::deleteWordBack() {
  fixup();
  const int e = cur;
  while (cur > 0 && buf[cur - 1] == ' ') cur--;   // spaces before the cursor
  while (cur > 0 && buf[cur - 1] != ' ') cur--;   // then the word
  if (cur == e) return;
  memmove(buf + cur, buf + e, len - e + 1);
  len -= e - cur;
}

void LineEdit::clear() {
  len = cur = view = 0;
  buf[0] = 0;
}

void LineEdit::set(const char* s) {
  clear();
  if (s) insert(s, (int)strlen(s), cap - 1);
  view = 0;
}

void LineEdit::draw(Adafruit_GFX& g, int x, int y, int w, uint16_t fg, uint16_t caret_col,
                    uint16_t mark_col, bool caret) {
  fixup();
  if (w < 6) w = 6;
  // Widths are in px (an emoji is wider than a letter): the canvas draws UTF-8
  // with colour emoji (DeckCanvas), and Emo::cluster measures the same widths.
  // keep the cursor inside the window...
  while (view < cur && Emo::widthN(buf + view, cur - view) > w) {
    int px;
    view = nextAt(buf, len, view, &px);
  }
  // ...and don't leave empty room on the right while text is hidden on the left
  while (view > 0) {
    const int p = Emo::prevCluster(buf, view);
    if (Emo::widthN(buf + p, len - p) > w) break;
    view = p;
  }

  g.setTextSize(1);
  g.setTextWrap(false);
  g.setTextColor(fg);
  g.setCursor(x, y);
  int px_used = 0, p = view;
  while (p < len) {
    int px;
    const int q = nextAt(buf, len, p, &px);
    if (px_used + px > w) break;
    for (int i = p; i < q; i++) {
      const uint8_t ch = (uint8_t)buf[i];
      g.write(ch < 0x20 ? ' ' : ch);
    }
    px_used += px;
    p = q;
  }
  g.setTextColor(mark_col);
  if (view > 0) { g.setCursor(x - 7, y); g.write('<'); }
  if (p < len)  { g.setCursor(x + w + 1, y); g.write('>'); }

  if (caret) {
    // I-beam in the 1 px gap between characters; the serifs sit above and
    // below the glyph rows so they never cover a letter.
    const int cx = x + Emo::widthN(buf + view, cur - view) - 1;
    g.drawFastVLine(cx, y - 2, 12, caret_col);
    g.drawFastHLine(cx - 1, y - 2, 3, caret_col);
    g.drawFastHLine(cx - 1, y + 9, 3, caret_col);
  }
}

int LineEdit::hit(int x0, int x) const {
  // the character boundary nearest to the tap
  int p = view, at = x0;
  while (p < len) {
    int px;
    const int q = nextAt(buf, len, p, &px);
    if (x < at + px / 2) break;
    at += px;
    p = q;
  }
  return p;
}
