#pragma once
#include <FS.h>

/*
 * Background file saves.
 *
 * Writing to the internal flash (SPIFFS) is slow: the ~50 KB contacts file
 * takes 3-6 s, and while it was written from the main loop the keyboard,
 * screen and radio all waited. Now the caller builds the whole file in a RAM
 * buffer (a few ms) and hands it over; a low-priority task on the other core
 * writes it to "<path>.tmp" and swaps it in, the same safe-save scheme
 * DataStore uses (a reset part-way keeps the old file).
 *
 * If a newer copy of a file arrives while an older one is still waiting, only
 * the newer one is written. Saves still waiting at a restart are finished
 * first (shutdown handler), so ESP.restart() loses nothing.
 */
namespace AsyncSave {

// A buffer for a file image of len bytes (PSRAM when there is some).
// Returns nullptr if there's no memory: save the old, direct way then.
uint8_t* alloc(size_t len);

// Hand a file image over. AsyncSave owns buf from here on (it frees it),
// whether or not it was queued. Returns false if it couldn't be queued; the
// file was then written right away instead.
// optional: a file that may be skipped if the queue is full (the advert
// copies; the next advert brings it again) instead of written right away.
bool submit(fs::FS& fs, const char* path, uint8_t* buf, size_t len, bool optional = false);

// A copy of path that is queued or being written: copies up to max bytes to
// dest and returns the length, or -1 if there's none (read the file then).
int peek(fs::FS& fs, const char* path, uint8_t* dest, size_t max);

// Before removing path: drop a queued copy, and wait for one being written.
void cancel(fs::FS& fs, const char* path);

// Write a file image now, through "<path>.tmp". Returns true if it was saved.
bool writeNow(fs::FS& fs, const char* path, const uint8_t* buf, size_t len);

// Before loading a file: finish or drop a save that a reset cut short.
void recover(fs::FS& fs, const char* path);

// Tell the writer when the user last pressed a key, moved the trackball or
// touched the screen (call every loop pass). Flash writes pause both CPU cores
// for a moment, so the writer waits for a quiet spell and stops between
// chunks while someone is typing (but no longer than a minute per file).
void userActiveAt(uint32_t ms);

// Called first at a restart, so saves that are scheduled but not yet handed
// over (e.g. MyMesh's lazy contacts save) can still be queued.
void setRestartHook(void (*fn)());

// Wait (up to timeout_ms) until every queued save is on flash.
void flush(uint32_t timeout_ms = 10000);

// Drop queued saves, wait for one in progress, and ignore new ones until the
// restart. Used by Restore, which swaps the files itself and then restarts.
void hold();
void release();   // a restore that failed: carry on saving

}  // namespace AsyncSave
