#include "QuickReplies.h"
#include <SPIFFS.h>
#include <string.h>

#define QR_FILE "/quick.txt"

static const char* const BUILTIN[QR_SLOTS] = {
  "On my way", "OK", "Received", "Yes", "No",
  "At location", "Call me", "SOS - need help",
};

static char g_custom[QR_SLOTS][QR_LEN];   // "" = built-in
static bool g_loaded = false;

// cut s to at most max bytes without splitting a UTF-8 character
static void cutUtf8(char* s, int max) {
  int n = (int)strlen(s);
  if (n <= max) return;
  while (max > 0 && (((uint8_t)s[max]) & 0xC0) == 0x80) max--;
  s[max] = 0;
}

// one line of the file -> a slot: drop control characters, trim the ends
static void cleanLine(char* s) {
  char* w = s;
  for (const char* r = s; *r; r++)
    if ((uint8_t)*r >= 0x20 && *r != 0x7F) *w++ = *r;
  *w = 0;
  while (w > s && w[-1] == ' ') *--w = 0;
  char* p = s;
  while (*p == ' ') p++;
  if (p != s) memmove(s, p, strlen(p) + 1);
}

static void load() {
  g_loaded = true;
  memset(g_custom, 0, sizeof(g_custom));
  File f = SPIFFS.open(QR_FILE, "r");
  if (!f) return;
  char line[QR_LEN * 2];
  for (int i = 0; i < QR_SLOTS && f.available(); i++) {
    int n = 0;
    while (f.available()) {
      int c = f.read();
      if (c < 0 || c == '\n') break;
      if (n < (int)sizeof(line) - 1) line[n++] = (char)c;
    }
    line[n] = 0;
    cleanLine(line);
    cutUtf8(line, QR_LEN - 1);
    strcpy(g_custom[i], line);
  }
  f.close();
}

static void save() {
  bool any = false;
  for (int i = 0; i < QR_SLOTS; i++) if (g_custom[i][0]) any = true;
  if (!any) { SPIFFS.remove(QR_FILE); return; }   // all built-in: no file
  File f = SPIFFS.open(QR_FILE, "w");
  if (!f) return;
  for (int i = 0; i < QR_SLOTS; i++) {
    f.print(g_custom[i]);
    f.print('\n');
  }
  f.close();
}

namespace QuickReplies {

const char* builtin(int i) {
  return (i >= 0 && i < QR_SLOTS) ? BUILTIN[i] : "";
}

bool isCustom(int i) {
  if (!g_loaded) load();
  return i >= 0 && i < QR_SLOTS && g_custom[i][0];
}

const char* get(int i) {
  if (i < 0 || i >= QR_SLOTS) return "";
  if (!g_loaded) load();
  return g_custom[i][0] ? g_custom[i] : BUILTIN[i];
}

void set(int i, const char* text) {
  if (i < 0 || i >= QR_SLOTS) return;
  if (!g_loaded) load();
  char t[QR_LEN * 2];
  strncpy(t, text ? text : "", sizeof(t) - 1);
  t[sizeof(t) - 1] = 0;
  cleanLine(t);
  cutUtf8(t, QR_LEN - 1);
  if (strcmp(t, BUILTIN[i]) == 0) t[0] = 0;       // same as built-in: no custom text
  if (strcmp(t, g_custom[i]) == 0) return;
  strcpy(g_custom[i], t);
  save();
}

}  // namespace QuickReplies
