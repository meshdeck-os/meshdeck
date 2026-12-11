#pragma once
/*
 * Battery history and time-left estimate (roadmap item 3).
 *
 * Once a minute, while on battery, the fractional state of charge
 * (Battery::percentF) and the share of that minute the screen was on are
 * kept for the last hour. The drain rate is the least-squares slope over
 * that hour, so a few minutes of screen-on use don't swing it; time left is
 * the current percent divided by that rate. Plugging in or unplugging starts
 * the hour again, since the old samples no longer describe the battery.
 *
 * Every 5 minutes the level is also stored for the graph (7 days, in RAM, so
 * it starts again after a restart).
 */
#include <Arduino.h>

namespace BattLog {
  // Call from the UI loop. screen_on: is the display on right now.
  void tick(bool screen_on);

  // Drain in % per hour over the last hour on battery; -1 until there is an hour.
  float drainPerHour();
  // Estimated time left in tenths of an hour (145 = 14.5 h), capped at 999
  // (for "more than 99 h"); -1 while charging or until there is an hour of data.
  int hoursLeftX10();
  // Minutes of on-battery samples collected towards the estimate (0..60).
  int estimateMinutes();
  // Minutes since the T-Deck was unplugged (or since boot); -1 while charging.
  int minutesOnBattery();
  // Share of the last hour on battery that the screen was on, 0..100; -1 if unknown.
  int screenOnPct();

  // 5-minute history, newest first. Each entry: bit 7 = on USB power,
  // bits 0..6 = percent, or 0x7F if unknown.
  const int HIST_N = 7 * 24 * 12;   // 7 days
  const uint8_t HIST_UNKNOWN = 0x7F;
  int historyCount();
  uint8_t historyAt(int i);
}
