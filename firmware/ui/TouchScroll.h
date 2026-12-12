#pragma once
/*
 * TouchScroll: finger drag-to-scroll for a list of fixed-height rows.
 *
 * One per list, kept as a screen member. Call touch() first in the screen's
 * own touch(), only while that list is showing (not over a menu, popup or
 * editor), and return true when it does:
 *
 *   if (_ts.touch(e, _top, _sel, rows, VIS, ROW_H)) return true;
 *   ...the screen's own TAP / LONG / RELEASE handling, unchanged...
 *
 * - DRAG moves `top` by whole rows (finger up = dy < 0 = later rows), clamped
 *   to [0, rows - vis], so a list that fits, or has no rows, stays put. The
 *   selection is then pulled into the visible rows, because most draw()s
 *   scroll `top` back to the selection. Returns true.
 * - A TAP that ends a drag (a short flick can still be reported as a TAP) is
 *   swallowed: returns true, so a drag never opens or picks a row.
 * - RELEASE only clears the drag state and returns false, so the screen and
 *   UITask still see it (UITask turns an unused right swipe into back).
 * - Everything else (a plain TAP, LONG, PINCH) returns false untouched.
 *
 * Without a selection (a log or a block of text), use the overload without
 * `sel`. Settings has its own copy of this logic (SettingsScreen::touch).
 */
#include <Arduino.h>
#include "DeckHW.h"

class TouchScroll {
public:
  bool touch(const TouchEvent& e, int& top, int& sel, int rows, int vis, int row_h) {
    return handle(e, top, &sel, rows, vis, row_h);
  }
  bool touch(const TouchEvent& e, int& top, int rows, int vis, int row_h) {
    return handle(e, top, nullptr, rows, vis, row_h);
  }
  void reset() { _acc = 0; _dragged = false; }

private:
  // A TAP only comes within 500 ms of the touch starting (DeckHW::readTouch),
  // so a drag older than this belongs to an earlier gesture that ended while
  // another screen had the input. It must not swallow a fresh tap.
  static constexpr uint32_t STALE_MS = 1000;

  bool handle(const TouchEvent& e, int& top, int* sel, int rows, int vis, int row_h) {
    const uint32_t now = millis();
    const bool live = _dragged && now - _ms < STALE_MS;
    switch (e.kind) {
      case TouchEvent::DRAG: {
        if (!live) _acc = 0;             // first move of a new gesture
        _dragged = true;
        _ms = now;
        if (vis < 1) vis = 1;
        if (row_h < 1) row_h = 1;
        int max_top = rows - vis;
        if (max_top < 0) max_top = 0;
        if (top > max_top) top = max_top;
        if (top < 0) top = 0;
        _acc += e.dy;
        // finger up (dy < 0) shows rows further down the list
        while (_acc <= -row_h && top < max_top) { top++; _acc += row_h; }
        while (_acc >= row_h && top > 0)        { top--; _acc -= row_h; }
        if (top == 0 && _acc > 0) _acc = 0;            // no build-up past either end
        if (top >= max_top && _acc < 0) _acc = 0;
        if (sel) {                       // keep the highlight on screen
          int last = top + vis - 1;
          if (last > rows - 1) last = rows - 1;
          if (*sel > last) *sel = last;
          if (*sel < top) *sel = top;
          if (*sel < 0) *sel = 0;
        }
        return true;
      }
      case TouchEvent::RELEASE:
        reset();
        return false;
      case TouchEvent::TAP:
        reset();
        return live;                     // true = this tap ends a drag: swallow it
      default:
        return false;
    }
  }

  int      _acc = 0;         // finger travel not yet turned into whole rows
  bool     _dragged = false; // this gesture has moved
  uint32_t _ms = 0;          // millis() of its last DRAG
};
