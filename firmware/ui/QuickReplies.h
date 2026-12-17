#pragma once
/*
 * Quick messages (Chat: click the empty message box). Eight slots with
 * built-in texts; each can be changed from the picker (e = edit) and is kept
 * in its own small SPIFFS file, so DeckSettings stays as it is.
 *
 * /quick.txt: plain UTF-8 text, one line per slot in slot order (8 lines at
 * most). An empty line, or a missing file / line, means "use the built-in
 * text" for that slot. Lines are cut to QR_LEN - 1 bytes.
 */
#include <Arduino.h>

#define QR_SLOTS 8
#define QR_LEN   64      // bytes per slot incl. the NUL

namespace QuickReplies {
  const char* get(int i);              // the text to send for slot i ("" if i is out of range)
  const char* builtin(int i);          // the built-in text for slot i
  bool isCustom(int i);                // slot i was changed by the user
  void set(int i, const char* text);   // empty (or the built-in text) = back to built-in; saves
}
