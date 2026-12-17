#include "Emoji.h"
#include "EmojiData.h"
#include <SPIFFS.h>
#include <string.h>

#define RECENT_FILE  "/emoji_recent.cfg"
#define RECENT_MAGIC 0x4D44454Du   // "MDEM"

namespace Emo {

int decode(const char* s, uint32_t& cp) {
  const uint8_t* p = (const uint8_t*)s;
  const uint8_t c = p[0];
  if (c == 0) { cp = 0; return 0; }
  if (c < 0x80) { cp = c; return 1; }
  int need;
  if (c >= 0xC2 && c <= 0xDF)      { need = 1; cp = c & 0x1F; }
  else if (c >= 0xE0 && c <= 0xEF) { need = 2; cp = c & 0x0F; }
  else if (c >= 0xF0 && c <= 0xF4) { need = 3; cp = c & 0x07; }
  else { cp = 0xFFFD; return 1; }                 // not a lead byte
  for (int k = 1; k <= need; k++) {
    if ((p[k] & 0xC0) != 0x80) { cp = 0xFFFE; return 1; }   // cut short
    cp = (cp << 6) | (p[k] & 0x3F);
  }
  return need + 1;
}

int encode(uint32_t cp, char* out) {
  uint8_t* o = (uint8_t*)out;
  if (cp < 0x80)    { o[0] = (uint8_t)cp; return 1; }
  if (cp < 0x800)   { o[0] = 0xC0 | (cp >> 6); o[1] = 0x80 | (cp & 0x3F); return 2; }
  if (cp < 0x10000) { o[0] = 0xE0 | (cp >> 12); o[1] = 0x80 | ((cp >> 6) & 0x3F); o[2] = 0x80 | (cp & 0x3F); return 3; }
  o[0] = 0xF0 | (cp >> 18); o[1] = 0x80 | ((cp >> 12) & 0x3F);
  o[2] = 0x80 | ((cp >> 6) & 0x3F); o[3] = 0x80 | (cp & 0x3F);
  return 4;
}

static int bsearch32(const uint32_t* a, int n, uint32_t v) {
  int lo = 0, hi = n - 1;
  while (lo <= hi) {
    int mid = (lo + hi) >> 1;
    if (a[mid] == v) return mid;
    if (a[mid] < v) lo = mid + 1; else hi = mid - 1;
  }
  return -1;
}

int find(uint32_t cp) {
  if (cp < 0x2000) return -1;
  return bsearch32(EMOJI_CP, EMOJI_N, cp);
}
int count() { return EMOJI_N; }
uint32_t cpAt(int idx) { return (idx >= 0 && idx < EMOJI_N) ? EMOJI_CP[idx] : 0; }
bool needsVS16(uint32_t cp) { return bsearch32(EMOJI_VS16, EMOJI_VS16_N, cp) >= 0; }

const char* fold(uint32_t cp) {
  if (cp >= 0xA0 && cp < 0x180) {
    const char* f = FOLD_LATIN[cp - 0xA0];
    return f[0] ? f : nullptr;
  }
  switch (cp) {
    case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2015:
    case 0x2212: return "-";
    case 0x2018: case 0x2019: case 0x201A: case 0x201B: case 0x2032: return "'";
    case 0x201C: case 0x201D: case 0x201E: case 0x201F: case 0x2033: return "\"";
    case 0x2020: return "+";
    case 0x2022: case 0x2027: return "*";
    case 0x2024: return ".";
    case 0x2026: return "...";
    case 0x2039: return "<";
    case 0x203A: return ">";
    case 0x2044: return "/";
    case 0x20AC: return "EUR";
    case 0x2122: return "TM";
    case 0x2190: return "<-";
    case 0x2192: return "->";
    case 0x2191: return "^";
    case 0x2193: return "v";
    case 0x2194: return "<>";
    case 0x2260: return "!=";
    case 0x2264: return "<=";
    case 0x2265: return ">=";
    case 0x2248: return "~";
    default: return nullptr;
  }
}

bool invisible(uint32_t cp) {
  return (cp >= 0xFE00 && cp <= 0xFE0F) ||       // variation selectors
         (cp >= 0x1F3FB && cp <= 0x1F3FF) ||     // skin tones
         (cp >= 0xE0020 && cp <= 0xE007F) ||     // tag characters (subdivision flags)
         cp == 0x20E3 ||                         // combining keycap
         cp == 0x200B || cp == 0x200C || cp == 0x200E || cp == 0x200F ||
         cp == 0x2060 || cp == 0xFEFF || cp == 0xFFFE;   // FFFE: a cut-short sequence (drawn as nothing)
}

bool emojiLike(uint32_t cp) {
  return (cp >= 0x1F000 && cp <= 0x1FAFF) ||
         (cp >= 0x2600 && cp <= 0x27BF) ||
         (cp >= 0x2300 && cp <= 0x23FF) ||
         (cp >= 0x2B00 && cp <= 0x2BFF) ||
         cp == 0x3030 || cp == 0x303D || cp == 0x3297 || cp == 0x3299;
}

int size(int ts) {
  if (ts <= 1) return EMOJI_SM;
  if (ts == 2) return EMOJI_LG;
  return EMOJI_LG * ts / 2;
}

static int cpWidth(uint32_t cp, int ts) {
  if (cp == '\n' || cp == '\r' || cp == 0x200D || invisible(cp)) return 0;
  if (cp < 0x80) return 6 * ts;
  if (find(cp) >= 0 || isRI(cp) || emojiLike(cp)) return advance(ts);
  const char* f = fold(cp);
  if (f) return (int)strlen(f) * 6 * ts;
  return 6 * ts;                                  // placeholder box (or '?' for bad bytes)
}

int cluster(const char* s, int ts, int* px) {
  uint32_t cp;
  int i = decode(s, cp);
  if (i == 0) { if (px) *px = 0; return 0; }
  int w = 0;
  bool join = cp == 0x200D;
  if (!join) {
    w = cpWidth(cp, ts);
    if (isRI(cp)) {                               // flag: two letters, one symbol
      uint32_t c2;
      int m = decode(s + i, c2);
      if (m && isRI(c2)) i += m;
    }
  }
  for (;;) {
    uint32_t c2;
    if (join) {
      // after a ZWJ the next non-ASCII code point is part of this emoji
      int m = decode(s + i, c2);
      while (m && invisible(c2)) { i += m; m = decode(s + i, c2); }
      if (m && c2 >= 0x80 && c2 != 0x200D) i += m;
      join = false;
      continue;
    }
    int m = decode(s + i, c2);
    if (!m) break;
    if (c2 == 0x200D) { i += m; join = true; continue; }
    if (invisible(c2)) { i += m; continue; }    // selectors, skin tones, keycap mark
    break;
  }
  if (px) *px = w;
  return i;
}

int widthN(const char* s, int n, int ts) {
  int px = 0, i = 0;
  while (i < n && s[i]) {
    int w;
    int k = cluster(s + i, ts, &w);
    if (k <= 0) break;
    px += w;
    i += k;
  }
  return px;
}

int width(const char* s, int ts) { return s ? widthN(s, 0x7FFFFFFF, ts) : 0; }

static inline uint16_t blend565(uint16_t s, uint16_t d, uint8_t a) {
  const int ia = 15 - a;
  const int r = (((s >> 11) & 31) * a + ((d >> 11) & 31) * ia) / 15;
  const int g = (((s >> 5) & 63) * a + ((d >> 5) & 63) * ia) / 15;
  const int b = ((s & 31) * a + (d & 31) * ia) / 15;
  return (uint16_t)((r << 11) | (g << 5) | b);
}

void draw(GFXcanvas16& c, int x, int y, int idx, int px) {
  if (idx < 0 || idx >= EMOJI_N || px <= 0) return;
  uint16_t* buf = c.getBuffer();
  if (!buf) return;
  const int W = c.width(), H = c.height();
  const int sp = px <= EMOJI_SM ? EMOJI_SM : EMOJI_LG;
  const uint16_t* rgb = sp == EMOJI_SM ? EMOJI_SM_RGB + (size_t)idx * EMOJI_SM * EMOJI_SM
                                       : EMOJI_LG_RGB + (size_t)idx * EMOJI_LG * EMOJI_LG;
  const uint8_t* al = sp == EMOJI_SM ? EMOJI_SM_A + (size_t)idx * EMOJI_SM * EMOJI_SM / 2
                                     : EMOJI_LG_A + (size_t)idx * EMOJI_LG * EMOJI_LG / 2;
  for (int yy = 0; yy < px; yy++) {
    const int dy = y + yy;
    if (dy < 0 || dy >= H) continue;
    const int sy = yy * sp / px;
    for (int xx = 0; xx < px; xx++) {
      const int dx = x + xx;
      if (dx < 0 || dx >= W) continue;
      const int k = sy * sp + xx * sp / px;
      const uint8_t a = (al[k >> 1] >> ((k & 1) * 4)) & 15;
      if (!a) continue;
      uint16_t& d = buf[dy * W + dx];
      d = a == 15 ? rgb[k] : blend565(rgb[k], d, a);
    }
  }
}

void drawStr(GFXcanvas16& c, int x, int y, const char* utf8, int px, uint16_t box_col) {
  uint32_t cp = 0;
  if (!utf8 || !decode(utf8, cp)) return;
  const int idx = find(cp);
  if (idx >= 0) draw(c, x, y, idx, px);
  else c.drawRoundRect(x + 1, y + 1, px - 2, px - 2, 2, box_col);
}

int fit(char* dst, size_t dst_sz, const char* src, int max_px, int ts) {
  if (!dst || dst_sz == 0) return 0;
  dst[0] = 0;
  if (!src) return 0;
  const int dots = 12 * ts;
  size_t w = 0, cut_w = 0;
  int px = 0, cut_px = 0;
  const char* p = src;
  while (*p) {
    int n, cpx;
    const bool ctl = (uint8_t)*p < 0x20;
    if (ctl) { n = 1; cpx = 6 * ts; }
    else n = cluster(p, ts, &cpx);
    if (n <= 0) break;
    if (px + cpx > max_px || w + n >= dst_sz) {   // the rest doesn't fit: cut + ".."
      w = cut_w;
      px = cut_px;
      if (w + 2 < dst_sz && px + dots <= max_px) { dst[w++] = '.'; dst[w++] = '.'; px += dots; }
      dst[w] = 0;
      return px;
    }
    if (ctl) dst[w] = ' ';
    else memcpy(dst + w, p, n);
    w += n;
    px += cpx;
    p += n;
    if (px + dots <= max_px && w + 2 < dst_sz) { cut_w = w; cut_px = px; }
  }
  dst[w] = 0;
  return px;
}

int tailFrom(const char* s, int len, int max_px, int ts) {
  int total = widthN(s, len, ts);
  if (total <= max_px) return 0;
  const int dots = 12 * ts;
  int i = 0;
  while (i < len && total + dots > max_px) {
    int w;
    int k = cluster(s + i, ts, &w);
    if (k <= 0) break;
    total -= w;
    i += k;
  }
  return i;
}

int prevCluster(const char* s, int len) {
  int i = 0, last = 0;
  while (i < len) {
    int k = cluster(s + i, 1, nullptr);
    if (k <= 0) break;
    if (i + k > len) break;
    last = i;
    i += k;
  }
  return last;
}

void clean(char* s) {
  if (!s) return;
  const uint8_t* r = (const uint8_t*)s;
  char* w = s;
  while (*r) {
    const uint8_t c = *r;
    if (c < 0x80) {
      if (c == '\n' || c == '\t' || c == '\r') *w++ = ' ';
      else if (c >= 0x20 && c != 0x7F) *w++ = (char)c;
      r++;
      continue;
    }
    int need = (c >= 0xC2 && c <= 0xDF) ? 1 : (c >= 0xE0 && c <= 0xEF) ? 2 : (c >= 0xF0 && c <= 0xF4) ? 3 : -1;
    if (need < 0) { *w++ = '?'; r++; continue; }
    bool ok = true, at_end = false;
    for (int k = 1; k <= need; k++) {
      if (r[k] == 0) { at_end = true; break; }
      if ((r[k] & 0xC0) != 0x80) { ok = false; break; }
    }
    if (at_end) break;                            // cut off mid-character: drop it
    if (ok && ((c == 0xE0 && r[1] < 0xA0) || (c == 0xED && r[1] >= 0xA0) ||
               (c == 0xF0 && r[1] < 0x90) || (c == 0xF4 && r[1] >= 0x90))) ok = false;
    if (!ok) { *w++ = '?'; r++; continue; }
    for (int k = 0; k <= need; k++) *w++ = (char)r[k];
    r += need + 1;
  }
  *w = 0;
}

void copy(char* dst, size_t dst_sz, const char* src) {
  if (!dst || dst_sz == 0) return;
  if (!src) { dst[0] = 0; return; }
  size_t n = strnlen(src, dst_sz - 1);
  if (src[n] != 0)
    while (n > 0 && ((uint8_t)src[n] & 0xC0) == 0x80) n--;   // don't split a character
  memcpy(dst, src, n);
  dst[n] = 0;
}

bool isSingleEmoji(const char* s) {
  if (!s || !s[0]) return false;
  const int n = cluster(s, 1, nullptr);
  if (n <= 0 || s[n] != 0) return false;
  uint32_t cp;
  decode(s, cp);
  if (cp >= 0x2000) return true;
  // keycaps and (c)/(R): only with the emoji variation selector or keycap mark
  return strstr(s, "\xEF\xB8\x8F") != nullptr || strstr(s, "\xE2\x83\xA3") != nullptr;
}

void normKey(char* dst, size_t dst_sz, const char* src) {
  if (!dst || dst_sz == 0) return;
  size_t w = 0;
  while (src && *src && w + 1 < dst_sz) {
    uint32_t cp;
    int n = decode(src, cp);
    if (n <= 0) break;
    if (cp != 0xFE0F) {
      if (w + n >= dst_sz) break;
      memcpy(dst + w, src, n);
      w += n;
    }
    src += n;
  }
  dst[w] = 0;
}

void foldKey(char* dst, size_t dst_sz, const char* src) {
  if (!dst || dst_sz == 0) return;
  size_t w = 0;
  while (src && *src && w + 1 < dst_sz) {
    uint32_t cp;
    int n = decode(src, cp);
    if (n <= 0) break;
    const char* f = cp >= 0x80 ? fold(cp) : nullptr;
    if (f) {                                  // accented letter / punctuation: ASCII
      size_t fl = strlen(f);
      if (w + fl >= dst_sz) break;
      memcpy(dst + w, f, fl);
      w += fl;
    } else if (cp < 0x20) {
      dst[w++] = ' ';
    } else if (!invisible(cp)) {              // emoji and other scripts as they are
      if (w + n >= dst_sz) break;
      memcpy(dst + w, src, n);
      w += n;
    }
    src += n;
  }
  dst[w] = 0;
}

// ---- picker data
int pickCount() { return EMOJI_PICK_N; }
int pickAt(int i) { return (i >= 0 && i < EMOJI_PICK_N) ? EMOJI_PICK[i] : -1; }
int catCount() { return EMOJI_CAT_N; }
const char* catName(int c) { return (c >= 0 && c < EMOJI_CAT_N) ? EMOJI_CAT_NAME[c] : ""; }
int catStart(int c) { return (c >= 0 && c < EMOJI_CAT_N) ? EMOJI_CAT_START[c] : 0; }
int catOf(int pick_i) {
  int c = 0;
  for (int k = 0; k < EMOJI_CAT_N; k++) if (pick_i >= EMOJI_CAT_START[k]) c = k;
  return c;
}
int quickCount() { return EMOJI_QUICK_N; }
int quickAt(int i) { return (i >= 0 && i < EMOJI_QUICK_N) ? EMOJI_QUICK[i] : -1; }
const char* mcoReact(int i) { return (i >= 0 && i < MCO_REACT_N) ? MCO_REACT[i] : nullptr; }

// ---- recently used
static int16_t s_recent[EMO_RECENT_MAX];
static int s_nrecent = 0;

void recentLoad() {
  s_nrecent = 0;
  File f = SPIFFS.open(RECENT_FILE, "r");
  if (!f) return;
  uint32_t magic = 0;
  uint8_t n = 0;
  if (f.read((uint8_t*)&magic, 4) == 4 && magic == RECENT_MAGIC && f.read(&n, 1) == 1) {
    for (int i = 0; i < n && s_nrecent < EMO_RECENT_MAX; i++) {
      uint32_t cp = 0;
      if (f.read((uint8_t*)&cp, 4) != 4) break;
      const int idx = find(cp);
      if (idx >= 0) s_recent[s_nrecent++] = (int16_t)idx;
    }
  }
  f.close();
}

static void recentSave() {
  File f = SPIFFS.open(RECENT_FILE, "w");
  if (!f) return;
  uint32_t magic = RECENT_MAGIC;
  uint8_t n = (uint8_t)s_nrecent;
  f.write((uint8_t*)&magic, 4);
  f.write(&n, 1);
  for (int i = 0; i < s_nrecent; i++) {
    uint32_t cp = cpAt(s_recent[i]);
    f.write((uint8_t*)&cp, 4);
  }
  f.close();
}

void recentPush(int idx) {
  if (idx < 0 || idx >= EMOJI_N) return;
  if (s_nrecent > 0 && s_recent[0] == idx) return;   // already first: no flash write
  int at = s_nrecent < EMO_RECENT_MAX ? s_nrecent : EMO_RECENT_MAX - 1;
  for (int i = 0; i < s_nrecent; i++) if (s_recent[i] == idx) { at = i; break; }
  for (int i = at; i > 0; i--) s_recent[i] = s_recent[i - 1];
  s_recent[0] = (int16_t)idx;
  if (at == s_nrecent && s_nrecent < EMO_RECENT_MAX) s_nrecent++;
  recentSave();
}

int recentCount() { return s_nrecent; }
int recentAt(int i) { return (i >= 0 && i < s_nrecent) ? s_recent[i] : -1; }

}  // namespace Emo

// ---------------------------------------------------------------- DeckCanvas

size_t DeckCanvas::write(uint8_t b) {
  if (_need) {
    if ((b & 0xC0) == 0x80) {
      _cp = (_cp << 6) | (b & 0x3F);
      if (--_need == 0) emit(_cp);
      return 1;
    }
    _need = 0;                                    // cut short: drop it, take b fresh
  }
  if (b < 0x80) {
    _join = false;
    _ri = false;
    return Adafruit_GFX::write(b);
  }
  if (b >= 0xC2 && b <= 0xDF)      { _need = 1; _cp = b & 0x1F; }
  else if (b >= 0xE0 && b <= 0xEF) { _need = 2; _cp = b & 0x0F; }
  else if (b >= 0xF0 && b <= 0xF4) { _need = 3; _cp = b & 0x07; }
  else emit(0xFFFD);                              // stray byte
  return 1;
}

void DeckCanvas::emit(uint32_t cp) {
  if (cp == 0x200D) { _join = true; return; }
  if (Emo::invisible(cp)) return;
  if (_join) { _join = false; return; }           // the joined part of a ZWJ emoji
  const bool ri = Emo::isRI(cp);
  if (ri && _ri) { _ri = false; return; }         // second letter of a flag
  _ri = ri;
  const int ts = textsize_x ? textsize_x : 1;
  const int idx = Emo::find(cp);
  const bool big = idx >= 0 || ri || Emo::emojiLike(cp);
  if (!big) {
    const char* f = Emo::fold(cp);
    if (f) { while (*f) Adafruit_GFX::write((uint8_t)*f++); return; }
    if (cp == 0xFFFD) { Adafruit_GFX::write('?'); return; }
  }
  const int w = big ? Emo::advance(ts) : 6 * ts;
  if (wrap && cursor_x + w > _width) {
    cursor_x = 0;
    cursor_y += textsize_y * 8;
  }
  const int sz = Emo::size(ts);
  const int ey = cursor_y + (8 * textsize_y - sz) / 2;
  if (idx >= 0) Emo::draw(*this, cursor_x, ey, idx, sz);
  else if (big) drawRoundRect(cursor_x + 1, ey + 1, sz - 2, sz - 2, 2, textcolor);
  else drawRect(cursor_x + ts / 2, cursor_y + ts, 5 * ts - 1, 7 * ts - 1, textcolor);
  cursor_x += w;
}
