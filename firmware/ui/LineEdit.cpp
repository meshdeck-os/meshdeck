#include "LineEdit.h"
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

bool LineEdit::left() {
  if (cur <= 0) return false;
  cur--;
  while (cur > 0 && isCont(buf[cur])) cur--;
  return true;
}

bool LineEdit::right() {
  if (cur >= len) return false;
  cur++;
  while (cur < len && isCont(buf[cur])) cur++;
  return true;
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
  int vis = w / 6;
  if (vis < 1) vis = 1;
  // keep the cursor inside the window...
  while (chars(buf, view, cur) > vis) {
    view++;
    while (view < len && isCont(buf[view])) view++;
  }
  // ...and don't leave empty room on the right while text is hidden on the left
  while (view > 0) {
    int p = view - 1;
    while (p > 0 && isCont(buf[p])) p--;
    if (chars(buf, p, len) > vis) break;
    view = p;
  }

  g.setTextSize(1);
  g.setTextWrap(false);
  g.setTextColor(fg);
  int k = 0, p = view;
  while (p < len && k < vis) {
    uint8_t ch = (uint8_t)buf[p++];
    if (ch >= 0x80) {                         // any other UTF-8 character: one '?'
      while (p < len && isCont(buf[p])) p++;
      ch = '?';
    } else if (ch < 0x20 || ch > 0x7E) {
      ch = ' ';
    }
    g.setCursor(x + k * 6, y);
    g.write(ch);
    k++;
  }
  g.setTextColor(mark_col);
  if (view > 0) { g.setCursor(x - 7, y); g.write('<'); }
  if (p < len)  { g.setCursor(x + w + 1, y); g.write('>'); }

  if (caret) {
    // I-beam in the 1 px gap between characters; the serifs sit above and
    // below the glyph rows so they never cover a letter.
    const int cx = x + chars(buf, view, cur) * 6 - 1;
    g.drawFastVLine(cx, y - 2, 12, caret_col);
    g.drawFastHLine(cx - 1, y - 2, 3, caret_col);
    g.drawFastHLine(cx - 1, y + 9, 3, caret_col);
  }
}

int LineEdit::hit(int x0, int x) const {
  int k = (x - x0 + 3) / 6;
  if (k < 0) k = 0;
  int p = view;
  while (k > 0 && p < len) {
    p++;
    while (p < len && isCont(buf[p])) p++;
    k--;
  }
  return p;
}
