#include "AsyncSave.h"
#include <Arduino.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP32
  #include <esp_heap_caps.h>
  #include <esp_system.h>
  #include <freertos/FreeRTOS.h>
  #include <freertos/semphr.h>
  #include <freertos/task.h>
#endif

namespace AsyncSave {

static const size_t CHUNK = 512;   // bytes per write; the task pauses 1 ms between them
static const uint32_t QUIET_MS = 1500;      // write only after this long without input
static const uint32_t MAX_WAIT_MS = 60000;  // ...but don't hold a file back longer than this
static volatile uint32_t s_active_at = 0;   // last key/trackball/touch (millis)
static volatile bool s_urgent = false;      // flush(): write now, don't wait for quiet

void userActiveAt(uint32_t ms) { s_active_at = ms; }

// Before each chunk in the background: wait while the user is busy.
static void waitForQuiet(uint32_t& waited) {
#ifdef ESP32
  while (!s_urgent && waited < MAX_WAIT_MS && millis() - s_active_at < QUIET_MS) {
    vTaskDelay(pdMS_TO_TICKS(50));
    waited += 50;
  }
#endif
}

static void tmpName(char* out, size_t n, const char* path) { snprintf(out, n, "%s.tmp", path); }

uint8_t* alloc(size_t len) {
  if (len == 0) len = 1;
#ifdef ESP32
  uint8_t* p = (uint8_t*)heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (p) return p;
#endif
  return (uint8_t*)malloc(len);
}

static bool writeFile(fs::FS& fs, const char* path, const uint8_t* buf, size_t len, bool pause) {
  char tmp[48];
  tmpName(tmp, sizeof(tmp), path);
  File f = fs.open(tmp, "w", true);
  if (!f) return false;
  bool ok = true;
  uint32_t waited = 0;
  for (size_t off = 0; off < len && ok; off += CHUNK) {
    if (pause) waitForQuiet(waited);
    const size_t n = (len - off) < CHUNK ? (len - off) : CHUNK;
    ok = (f.write(buf + off, n) == n);    // a full filesystem fails every write
#ifdef ESP32
    if (pause) vTaskDelay(1);             // let the idle task and others run
#endif
  }
  f.close();
  if (pause) waitForQuiet(waited);             // the swap writes to flash too
  if (!ok) { fs.remove(tmp); return false; }   // keep the old file
  fs.remove(path);                             // SPIFFS rename won't replace a file
  return fs.rename(tmp, path);
}

bool writeNow(fs::FS& fs, const char* path, const uint8_t* buf, size_t len) {
  return writeFile(fs, path, buf, len, false);
}

void recover(fs::FS& fs, const char* path) {
  char tmp[48];
  tmpName(tmp, sizeof(tmp), path);
  if (!fs.exists(tmp)) return;
  if (fs.exists(path)) fs.remove(tmp);   // cut short while writing: the old file is intact
  else fs.rename(tmp, path);             // cut short between remove and rename: tmp is complete
}

#ifdef ESP32

struct Job {
  fs::FS* fs;
  char path[40];
  uint8_t* buf;        // nullptr: slot free
  size_t len;
  bool optional;       // may be dropped when the queue is full
};

// One per file: contacts, chat history, unread counts, and the small advert
// copies (one file per contact heard, so several can wait at once).
static const int N_JOBS = 32;
static Job s_jobs[N_JOBS];
static Job s_cur = {};                     // the job being written (buf valid until done)
static SemaphoreHandle_t s_mx = nullptr;
static TaskHandle_t s_task = nullptr;
static volatile bool s_writing = false;    // the task holds a job (changed under s_mx)
static volatile bool s_hold = false;

static void saveTask(void*) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    for (;;) {
      Job job = {};
      xSemaphoreTake(s_mx, portMAX_DELAY);
      if (!s_hold) {
        // files that must be kept first, then the optional ones
        for (int pass = 0; pass < 2 && !job.buf; pass++) {
          for (int i = 0; i < N_JOBS; i++) {
            if (!s_jobs[i].buf || s_jobs[i].optional != (pass == 1)) continue;
            job = s_jobs[i];
            s_jobs[i].buf = nullptr;
            s_cur = job;
            s_writing = true;
            break;
          }
        }
      }
      xSemaphoreGive(s_mx);
      if (!job.buf) break;
      writeFile(*job.fs, job.path, job.buf, job.len, true);
      xSemaphoreTake(s_mx, portMAX_DELAY);
      s_cur.buf = nullptr;                     // peek() no longer reads it
      s_writing = false;
      xSemaphoreGive(s_mx);
      free(job.buf);
    }
  }
}

static void (*s_restart_hook)() = nullptr;
static bool start();
void setRestartHook(void (*fn)()) {
  s_restart_hook = fn;
  start();                                     // registers the shutdown handler now
}

static void onRestart() {
  if (s_restart_hook) s_restart_hook();
  flush(10000);
}

static bool start() {
  if (s_task) return true;
  if (!s_mx) s_mx = xSemaphoreCreateMutex();
  if (!s_mx) return false;
  // core 0 (the main loop runs on core 1), lowest priority above idle
  if (xTaskCreatePinnedToCore(saveTask, "filesave", 6144, nullptr, 1, &s_task, 0) != pdPASS) {
    s_task = nullptr;
    return false;
  }
  esp_register_shutdown_handler(onRestart);
  return true;
}

static bool pending() {
  bool p = s_writing;
  for (int i = 0; i < N_JOBS && !p; i++) p = (s_jobs[i].buf != nullptr);
  return p;
}

bool submit(fs::FS& fs, const char* path, uint8_t* buf, size_t len, bool optional) {
  if (!buf) return false;
  if (strlen(path) >= sizeof(s_jobs[0].path) || !start()) {
    writeNow(fs, path, buf, len);
    free(buf);
    return false;
  }
  xSemaphoreTake(s_mx, portMAX_DELAY);
  if (s_hold) {                                // a restore is taking over: drop it
    xSemaphoreGive(s_mx);
    free(buf);
    return true;
  }
  int slot = -1;
  for (int i = 0; i < N_JOBS; i++)             // a waiting copy of the same file?
    if (s_jobs[i].buf && s_jobs[i].fs == &fs && strcmp(s_jobs[i].path, path) == 0) { slot = i; break; }
  if (slot >= 0) {
    free(s_jobs[slot].buf);                    // the newer copy replaces it
  } else {
    for (int i = 0; i < N_JOBS; i++) if (!s_jobs[i].buf) { slot = i; break; }
  }
  if (slot < 0 && optional) {                  // queue full: a copy we can do without
    xSemaphoreGive(s_mx);
    free(buf);
    return false;
  }
  if (slot < 0) {                              // queue full of other files (very rare)
    xSemaphoreGive(s_mx);
    flush();                                   // so two writers never share "<path>.tmp"
    writeNow(fs, path, buf, len);
    free(buf);
    return false;
  }
  s_jobs[slot].fs = &fs;
  snprintf(s_jobs[slot].path, sizeof(s_jobs[slot].path), "%s", path);
  s_jobs[slot].len = len;
  s_jobs[slot].optional = optional;
  s_jobs[slot].buf = buf;
  xSemaphoreGive(s_mx);
  xTaskNotifyGive(s_task);
  return true;
}

static bool same(const Job& j, fs::FS& fs, const char* path) {
  return j.buf && j.fs == &fs && strcmp(j.path, path) == 0;
}

int peek(fs::FS& fs, const char* path, uint8_t* dest, size_t max) {
  if (!s_mx) return -1;
  int n = -1;
  xSemaphoreTake(s_mx, portMAX_DELAY);
  const Job* j = nullptr;
  for (int i = 0; i < N_JOBS && !j; i++) if (same(s_jobs[i], fs, path)) j = &s_jobs[i];
  if (!j && same(s_cur, fs, path)) j = &s_cur;
  if (j) {
    n = (int)(j->len < max ? j->len : max);
    memcpy(dest, j->buf, n);
  }
  xSemaphoreGive(s_mx);
  return n;
}

void cancel(fs::FS& fs, const char* path) {
  if (!s_mx) return;
  for (;;) {
    xSemaphoreTake(s_mx, portMAX_DELAY);
    for (int i = 0; i < N_JOBS; i++)
      if (same(s_jobs[i], fs, path)) { free(s_jobs[i].buf); s_jobs[i].buf = nullptr; }
    const bool busy = same(s_cur, fs, path);
    if (busy) s_urgent = true;                 // let it finish without waiting for quiet
    xSemaphoreGive(s_mx);
    if (!busy) { s_urgent = false; return; }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

void flush(uint32_t timeout_ms) {
  if (!s_mx) return;
  s_urgent = true;                             // the writer stops waiting for quiet
  const uint32_t t0 = millis();
  for (;;) {
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const bool p = pending() && !s_hold;
    const bool w = s_writing;
    xSemaphoreGive(s_mx);
    if ((!p && !w) || millis() - t0 > timeout_ms) break;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  s_urgent = false;
}

void hold() {
  if (!s_mx) { s_hold = true; return; }
  xSemaphoreTake(s_mx, portMAX_DELAY);
  s_hold = true;
  for (int i = 0; i < N_JOBS; i++)
    if (s_jobs[i].buf) { free(s_jobs[i].buf); s_jobs[i].buf = nullptr; }
  xSemaphoreGive(s_mx);
  flush();                                     // wait for the one being written
}

void release() { s_hold = false; }

#else  // no RTOS task: write straight away

bool submit(fs::FS& fs, const char* path, uint8_t* buf, size_t len, bool) {
  if (!buf) return false;
  writeNow(fs, path, buf, len);
  free(buf);
  return false;
}
void setRestartHook(void (*)()) {}
int peek(fs::FS&, const char*, uint8_t*, size_t) { return -1; }
void cancel(fs::FS&, const char*) {}
void flush(uint32_t) {}
void hold() {}
void release() {}

#endif

}  // namespace AsyncSave
