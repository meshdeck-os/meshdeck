#pragma once
#include <stdint.h>

/*
 * GPS serial speed auto-detect. GPS modules fitted to T-Decks differ: the
 * T-Deck Plus module talks at 38400 baud, while add-on modules often use 9600.
 * At the wrong speed the module still looks "detected" (bytes arrive) but no
 * NMEA sentence ever parses, so there is never a fix.
 *
 * Call once in setup(), after sensors.begin() and before the main loop starts
 * reading the GPS. Returns the baud rate a valid NMEA sentence was seen at, or
 * 0 if none was seen at either speed (the build's GPS_BAUD_RATE is kept).
 */
uint32_t gpsBaudAutodetect();

// Result of the boot check: the baud in use (0 = unknown) and whether it
// differs from the build's GPS_BAUD_RATE.
uint32_t gpsBaudDetected();
bool     gpsBaudSwitched();
