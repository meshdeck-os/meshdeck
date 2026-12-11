#include "AllScreens.h"
#include <WiFi.h>
#include <WebServer.h>
#include <SD.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <lwip/sockets.h>
#include <errno.h>
#include "ff.h"
#include "sd_diskio.h"

/*
 * Files (roadmap 36): the SD card, on the device and from a browser.
 *
 * On the device: free / total space, the current folder (folders first, then
 * files, by name, each file with its size), Enter opens a folder, Back goes
 * up, S measures the selected folder, D deletes the selected file or folder
 * after a confirmation (a second one for the node backups).
 *
 * From a browser (WiFi connected and the Remote screen on): http://<ip>/files
 * asks for the 6-digit code shown on this screen (a new one every time Files
 * opens), then lists folders, downloads, uploads and deletes. The /files API
 * answers only while this screen is open and the device isn't locked; 5 wrong
 * codes refuse every request for 30 s.
 *
 * SD rules: the card shares the SPI bus with the display, so every piece of
 * SD work here is one short session, sdBegin() ... sdEnd(), run from the UI
 * loop (poll() below, or a web request: handleClient() runs in the UI loop
 * too). Long work (reading a big folder, measuring, recursive delete,
 * streaming a download) is cut into slices of about FM_SLICE_MS, one session
 * per slice, so the screen and the mesh keep running.
 *
 * Map downloads (MapDownloadScreen) write to the card synchronously inside
 * the UI loop, and everything here runs from the UI loop only while Files is
 * the current screen, so the two can never overlap; no busy flag is needed.
 *
 * We use FatFs (f_opendir / f_readdir / f_unlink) directly rather than the
 * Arduino File API: openNextFile() stats and opens every entry, which gets
 * very slow in big folders, while f_readdir returns name, size and type in
 * one go. A folder walk survives the unmount between slices by keeping its
 * FF_DIR read position and putting it back after reopening (levelOpen()).
 */

#define FM_MAX_ENT   2000             // entries kept for one folder on the device
#define FM_POOL      (128 * 1024)     // their names
#define FM_PATH      256              // longest card path accepted (bytes, with NUL)
#define FM_WPATH     520              // FatFs path of a walk ("0:" + deep folders)
#define FM_DEPTH     32               // folder nesting a walk can follow
#define FM_SLICE_MS  40               // SD work per slice
#define FM_DLBUF     (16 * 1024)      // download read size per SD session
#define FM_JSON      (12 * 1024)      // list replies
#define FM_FILE_MAX  0xFFFFFFFFULL    // FAT32: a file is at most 4 GB - 1 byte
#define FM_BK_DIR    "/meshdeck/backup"
#define FM_PART      ".part"          // upload in progress; renamed when complete

#if FF_MAX_SS != FF_MIN_SS
#define FM_SS(fs) ((fs)->ssize)
#else
#define FM_SS(fs) FF_MAX_SS
#endif

// ---------------------------------------------------------------- state

struct FmEnt {
  uint64_t size;
  uint32_t name;          // offset in pool
  uint32_t files;         // folders: files inside (when measured)
  uint8_t  dir;
  uint8_t  sized;         // size known (files always, folders once measured)
};

enum FmKind : uint8_t { FJ_NONE = 0, FJ_SIZE, FJ_DEL };
enum FmEnd  : uint8_t { FE_NONE = 0, FE_DONE, FE_CANCEL, FE_ERROR };

// One open folder of a walk. The FF_DIR is only valid while gen matches the
// current mount; otherwise levelOpen() reopens the folder and resumes.
struct FmLevel {
  FF_DIR   d;
  uint32_t gen;           // mount it was opened in; 0 = never opened
  uint32_t nread;         // entries read so far (fallback resume)
  uint16_t plen;          // length of this folder's FatFs path
};

struct FmJob {
  FmKind   kind;
  bool     web;           // started from the browser
  bool     file;          // the target is a file
  char     root[FM_PATH]; // target, card path ("/a/b")
  char     path[FM_WPATH];// FatFs path being walked ("0:/a/b/c")
  FmLevel  lv[FM_DEPTH];
  int      depth;
  uint64_t bytes;
  uint32_t files, dirs;
  char     err[80];
};

struct FmResult {
  FmKind   kind;
  FmEnd    end;
  bool     web, unseen;   // a browser job whose result the page hasn't fetched
  uint32_t at;
  char     root[FM_PATH];
  uint64_t bytes;
  uint32_t files, dirs;
  char     err[80];
};

struct FmState {
  // device list
  char     cwd[FM_PATH];
  FmEnt    ent[FM_MAX_ENT];
  char     pool[FM_POOL];
  uint32_t pool_used;
  int      n;
  bool     capped;              // more entries than fit: the first FM_MAX_ENT shown
  bool     listing;             // reading the folder (time-sliced)
  bool     reload;              // read it again when idle
  bool     listed;              // a read just finished (poll() restores the selection)
  FmLevel  ld;                  // list read position
  char     list_err[48];
  char     want_sel[FM_PATH];   // name to select once the list is read
  // card
  bool     sd;                  // the card answered last time
  uint8_t  drv;                 // FatFs drive number of the card
  uint32_t gen;                 // bumped at every mount and unmount
  uint64_t total, freeb;
  bool     free_known, free_counted;
  // jobs
  FmJob    job;
  FmResult res;
  FILINFO  fno;
  char     p1[FM_WPATH], p2[FM_WPATH];  // scratch FatFs paths
  // delete confirmation (a copy: the list may be re-read meanwhile)
  char     cf_path[FM_PATH];
  bool     cf_dir, cf_sized, cf_bk;
  uint64_t cf_size;
  uint32_t cf_files;
  // browser
  char     code[8];
  uint8_t  wrong;
  uint32_t lock_until;
  // web list paging: where the last reply stopped
  char     wl_path[FM_PATH];
  long     wl_next;
  FF_DIR   wl_d;
  bool     wl_ok;
  // download, streamed from poll()
  bool     dl;
  char     dl_path[FM_PATH];
  uint64_t dl_size, dl_rd, dl_sent;
  uint32_t dl_bo, dl_bn, dl_ms;
  FIL      dl_f;
  uint8_t  dl_buf[FM_DLBUF];
  // upload: one piece per request
  bool     up_open;
  uint32_t up_ms;
  uint64_t up_off, up_total;
  char     up_path[FM_PATH];
  FIL      up_f;
  // replies
  char     json[FM_JSON];
};

static FmState*   g = nullptr;      // allocated while Files is open (PSRAM)
static UITask*    g_ui = nullptr;
static WebServer* g_web = nullptr;
static WiFiClient g_dl_client;      // the browser receiving a download

// ---------------------------------------------------------------- helpers

static bool isBackKey(uint8_t k) { return k == 0x1B || k == 0x08 || k == 0x7F || k == '`'; }

static bool inRect(int x, int y, int rx, int ry, int rw, int rh) {
  return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static void fmtSize(char* out, size_t n, uint64_t b) {
  if (b < 1024) { snprintf(out, n, "%u B", (unsigned)b); return; }
  static const char* const U[] = { "KB", "MB", "GB", "TB" };
  double v = (double)b / 1024.0;
  int i = 0;
  while (v >= 1024.0 && i < 3) { v /= 1024.0; i++; }
  if (v < 10.0) snprintf(out, n, "%.1f %s", v, U[i]);
  else snprintf(out, n, "%u %s", (unsigned)(v + 0.5), U[i]);
}

static const char* plural(uint32_t n) { return n == 1 ? "" : "s"; }

static const char* baseName(const char* p) {
  const char* s = strrchr(p, '/');
  return s ? s + 1 : p;
}

// p is top, or inside top (FAT names: case does not matter)
static bool sameOrUnder(const char* p, const char* top) {
  size_t n = strlen(top);
  if (n == 1 && top[0] == '/') return true;
  return strncasecmp(p, top, n) == 0 && (p[n] == 0 || p[n] == '/');
}

// deleting p would delete node backups (p is the backup folder, inside it, or holds it)
static bool touchesBackups(const char* p) {
  return sameOrUnder(p, FM_BK_DIR) || sameOrUnder(FM_BK_DIR, p);
}

// why p must not be deleted now, or nullptr
static const char* delBlocked(const char* p) {
  if (!p[0] || strcmp(p, "/") == 0) return "The SD card itself can't be deleted";
  if (g_ui && g_ui->trails.recording()) {
    char live[FM_PATH];
    snprintf(live, sizeof(live), TRK_DIR "/%s", g_ui->trails.recName());
    if (sameOrUnder(live, p)) return "A trail is recording there - stop it first";
  }
  return nullptr;
}

// Check a path from the browser and copy it, without a trailing '/'.
// Must start with '/', no "..", no backslash, nothing FAT can't store.
static bool normPath(const char* in, char* out) {
  size_t n = strlen(in);
  if (n == 0 || n >= FM_PATH - sizeof(FM_PART) || in[0] != '/') return false;
  if (strstr(in, "..") || strstr(in, "//")) return false;
  for (const unsigned char* s = (const unsigned char*)in; *s; s++)
    if (*s < 0x20 || *s == 0x7F || strchr("\\:*?\"<>|", *s)) return false;
  memcpy(out, in, n + 1);
  if (n > 1 && out[n - 1] == '/') out[n - 1] = 0;
  return true;
}

static void joinPath(char* out, size_t n, const char* dir, const char* name) {
  snprintf(out, n, "%s/%s", strcmp(dir, "/") == 0 ? "" : dir, name);
}

// ---------------------------------------------------------------- SD sessions

static bool fmMount() {
  if (!g_ui->hw.sdBegin()) { g_ui->hw.sdEnd(); g->sd = false; return false; }
  int drv = -1;                                  // which FatFs drive the SD library used
  for (int p = 0; p < FF_VOLUMES; p++)
    if (sdcard_type((uint8_t)p) != CARD_NONE) { drv = p; break; }
  if (drv < 0) { g_ui->hw.sdEnd(); g->sd = false; return false; }
  g->drv = (uint8_t)drv;
  g->gen++;
  g->sd = true;
  return true;
}

static void fmUnmount() {
  g_ui->hw.sdEnd();
  g->gen++;
}

// card path -> FatFs path ("0:/a/b")
static char* fp(char* out, const char* p) {
  snprintf(out, FM_WPATH, "%u:%s", (unsigned)g->drv, p);
  return out;
}

// read free / total from the mounted volume without scanning the FAT
static void readSpace(FATFS* fs) {
  if (!fs || fs->n_fatent < 3) return;
  const uint64_t cl = (uint64_t)fs->csize * FM_SS(fs);
  g->total = (uint64_t)(fs->n_fatent - 2) * cl;
  if (fs->free_clst <= fs->n_fatent - 2) {        // FSINFO had a valid count
    g->freeb = (uint64_t)fs->free_clst * cl;
    g->free_known = true;
    g->free_counted = false;
  } else if (!g->free_counted) {
    g->free_known = false;                        // unknown until counted (F)
  }
}

static FRESULT unlinkForce(const char* p) {
  FRESULT r = f_unlink(p);
  if (r == FR_DENIED && f_chmod(p, 0, AM_RDO) == FR_OK) r = f_unlink(p);   // read-only flag
  return r;
}

// Put a saved read position back into a freshly opened FF_DIR of the same
// folder. FatFs keeps its place as (dptr, clust, sect) plus a pointer into the
// volume's sector window; folders don't move on the card (deleting entries
// only marks them), so those carry over to the new mount.
static void dirRestore(FF_DIR& d, const FF_DIR& old) {
  d.dptr = old.dptr;
  d.clust = old.clust;
  d.sect = old.sect;
#if FF_USE_LFN
  d.blk_ofs = old.blk_ofs;
#endif
  memcpy(d.fn, old.fn, sizeof(d.fn));
  d.dir = d.obj.fs->win + (d.dptr % FM_SS(d.obj.fs));
}

// Make sure level L is open in this mount; reopen and resume if not. If the
// folder changed (different start cluster), a measuring walk skips what it
// already counted, a delete walk starts over (what it deleted is gone).
static FRESULT levelOpen(FmLevel& L, char* path, bool skip_ok) {
  if (L.gen && L.gen == g->gen) return FR_OK;
  FF_DIR old = L.d;
  const bool had = L.gen != 0;
  char c = path[L.plen];
  path[L.plen] = 0;
  FRESULT r = f_opendir(&L.d, path);
  path[L.plen] = c;
  if (r != FR_OK) return r;
  L.gen = g->gen;
  if (!had) return FR_OK;
  if (old.obj.sclust == L.d.obj.sclust) {
    dirRestore(L.d, old);
  } else if (skip_ok) {
    for (uint32_t i = 0; i < L.nread; i++)
      if (f_readdir(&L.d, &g->fno) != FR_OK || !g->fno.fname[0]) break;
  } else {
    L.nread = 0;
  }
  return FR_OK;
}

// ---------------------------------------------------------------- jobs (measure / delete)

static void jobStart(FmKind kind, const char* root, bool is_file, bool web) {
  FmJob& j = g->job;
  memset(&j, 0, sizeof(j));
  j.kind = kind;
  j.web = web;
  j.file = is_file;
  snprintf(j.root, sizeof(j.root), "%s", root);
  g->res.unseen = false;
}

static int jobFail(const char* fmt, const char* name = nullptr) {
  char nm[40];
  ellipsize(nm, sizeof(nm), name ? name : "");
  snprintf(g->job.err, sizeof(g->job.err), fmt, nm);
  return -1;
}

// One directory entry of work. 0 = more to do, 1 = finished, -1 = error.
static int jobStep() {
  FmJob& j = g->job;
  FRESULT r;
  if (j.depth == 0) {                            // first step: the target itself
    fp(j.path, j.root);
    if (j.file) {
      r = f_stat(j.path, &g->fno);
      if (r != FR_OK) return jobFail("Not found");
      j.bytes = g->fno.fsize;
      j.files = 1;
      if (j.kind == FJ_DEL && unlinkForce(j.path) != FR_OK) return jobFail("Can't delete %s", baseName(j.root));
      return 1;
    }
    memset(&j.lv[0], 0, sizeof(j.lv[0]));
    j.lv[0].plen = (uint16_t)strlen(j.path);
    j.depth = 1;
  }
  FmLevel& L = j.lv[j.depth - 1];
  r = levelOpen(L, j.path, j.kind == FJ_SIZE);
  if (r != FR_OK) { j.path[L.plen] = 0; return jobFail("Can't open folder %s", baseName(j.path)); }
  r = f_readdir(&L.d, &g->fno);
  if (r != FR_OK) return jobFail("SD card read error");

  if (!g->fno.fname[0]) {                        // this folder is done
    j.path[L.plen] = 0;
    if (j.kind == FJ_DEL) {
      if (unlinkForce(j.path) != FR_OK) return jobFail("Can't delete folder %s", baseName(j.path));
      j.dirs++;
    } else if (j.depth > 1) {
      j.dirs++;                                  // measuring: count subfolders
    }
    j.depth--;
    if (j.depth == 0) return 1;
    j.path[j.lv[j.depth - 1].plen] = 0;          // back to the parent's path
    return 0;
  }

  L.nread++;
  const size_t nl = strlen(g->fno.fname);
  if (L.plen + 1 + nl >= FM_WPATH) return jobFail("Path too long at %s", g->fno.fname);
  j.path[L.plen] = '/';
  memcpy(j.path + L.plen + 1, g->fno.fname, nl + 1);
  if (g->fno.fattrib & AM_DIR) {                 // go into it (depth first)
    if (j.depth >= FM_DEPTH) return jobFail("Folders nested too deep at %s", g->fno.fname);
    FmLevel& C = j.lv[j.depth++];
    memset(&C, 0, sizeof(C));
    C.plen = (uint16_t)(L.plen + 1 + nl);
    return 0;
  }
  j.files++;
  j.bytes += g->fno.fsize;
  if (j.kind == FJ_DEL && unlinkForce(j.path) != FR_OK) return jobFail("Can't delete %s", g->fno.fname);
  j.path[L.plen] = 0;
  return 0;
}

static void jobEnd(FmEnd how, const char* err) {
  FmJob& j = g->job;
  FmResult& r = g->res;
  r.kind = j.kind;
  r.end = how;
  r.web = j.web;
  r.unseen = j.web;
  r.at = millis();
  snprintf(r.root, sizeof(r.root), "%s", j.root);
  r.bytes = j.bytes;
  r.files = j.files;
  r.dirs = j.dirs;
  snprintf(r.err, sizeof(r.err), "%s", err ? err : "");
  j.kind = FJ_NONE;

  char nm[24], sz[16], msg[64];
  ellipsize(nm, sizeof(nm), baseName(r.root));
  if (r.kind == FJ_DEL) {
    g->reload = true;
    if (g->free_counted) g->freeb += r.bytes;
    if (how == FE_DONE) {
      if (j.file) snprintf(msg, sizeof(msg), "%s %s", r.web ? "Browser deleted" : "Deleted", nm);
      else snprintf(msg, sizeof(msg), "%s %lu file%s, %lu folder%s", r.web ? "Browser deleted" : "Deleted",
                    (unsigned long)r.files, plural(r.files), (unsigned long)r.dirs, plural(r.dirs));
      g_ui->toast(msg, C_GREEN);
    } else if (how == FE_CANCEL) {
      snprintf(msg, sizeof(msg), "Stopped: %lu file%s deleted", (unsigned long)r.files, plural(r.files));
      g_ui->toast(msg, C_YELLOW);
    } else {
      g_ui->toast(r.err, C_RED);
    }
    return;
  }
  // measured
  if (how == FE_DONE) {
    char parent[FM_PATH];
    snprintf(parent, sizeof(parent), "%s", r.root);
    char* s = strrchr(parent, '/');
    if (s) { if (s == parent) s[1] = 0; else *s = 0; }
    if (strcmp(parent, g->cwd) == 0) {
      const char* b = baseName(r.root);
      for (int i = 0; i < g->n; i++) {
        FmEnt& e = g->ent[i];
        if (e.dir && strcmp(g->pool + e.name, b) == 0) { e.size = r.bytes; e.files = r.files; e.sized = 1; break; }
      }
    }
    fmtSize(sz, sizeof(sz), r.bytes);
    snprintf(msg, sizeof(msg), "%s: %s, %lu file%s", nm, sz, (unsigned long)r.files, plural(r.files));
    g_ui->toast(msg, C_GREEN);
  } else if (how == FE_CANCEL) {
    g_ui->toast("Measuring stopped", C_FG_DIM);
  } else {
    g_ui->toast(r.err, C_RED);
  }
}

static void jobSlice(uint32_t budget) {
  FmJob& j = g->job;
  if (j.kind == FJ_NONE) return;
  if (!fmMount()) { jobEnd(FE_ERROR, "No SD card"); return; }
  const uint32_t t0 = millis();
  int st;
  do { st = jobStep(); } while (st == 0 && millis() - t0 < budget);
  fmUnmount();
  if (st > 0) jobEnd(FE_DONE, nullptr);
  else if (st < 0) jobEnd(FE_ERROR, j.err);
}

// ---------------------------------------------------------------- device list

static int entCmp(const void* a, const void* b) {
  const FmEnt* x = (const FmEnt*)a;
  const FmEnt* y = (const FmEnt*)b;
  if (x->dir != y->dir) return x->dir ? -1 : 1;
  return strcasecmp(g->pool + x->name, g->pool + y->name);
}

static void listStart() {
  g->n = 0;
  g->pool_used = 0;
  g->capped = false;
  g->listing = true;
  g->reload = false;
  g->listed = false;
  g->list_err[0] = 0;
  memset(&g->ld, 0, sizeof(g->ld));
}

static void listSlice(uint32_t budget) {
  if (!fmMount()) {
    g->listing = false;
    g->listed = true;
    snprintf(g->list_err, sizeof(g->list_err), "No SD card");
    return;
  }
  fp(g->p1, g->cwd);
  g->ld.plen = (uint16_t)strlen(g->p1);
  FRESULT r = levelOpen(g->ld, g->p1, true);
  if (r == FR_OK) readSpace(g->ld.d.obj.fs);
  const uint32_t t0 = millis();
  while (r == FR_OK && millis() - t0 < budget) {
    r = f_readdir(&g->ld.d, &g->fno);
    if (r != FR_OK) break;
    if (!g->fno.fname[0]) { g->listing = false; break; }
    g->ld.nread++;
    const size_t nl = strlen(g->fno.fname) + 1;
    if (g->n >= FM_MAX_ENT || g->pool_used + nl > FM_POOL) { g->capped = true; g->listing = false; break; }
    FmEnt& e = g->ent[g->n++];
    e.name = g->pool_used;
    memcpy(g->pool + g->pool_used, g->fno.fname, nl);
    g->pool_used += nl;
    e.dir = (g->fno.fattrib & AM_DIR) ? 1 : 0;
    e.size = e.dir ? 0 : g->fno.fsize;
    e.sized = !e.dir;
    e.files = 0;
  }
  fmUnmount();
  if (r != FR_OK) {
    g->listing = false;
    if ((r == FR_NO_PATH || r == FR_NO_FILE) && strcmp(g->cwd, "/") != 0) {
      strcpy(g->cwd, "/");                       // folder gone (deleted from the browser?)
      listStart();
      return;
    }
    snprintf(g->list_err, sizeof(g->list_err), "Can't read this folder (error %d)", (int)r);
  }
  if (!g->listing) {
    qsort(g->ent, g->n, sizeof(FmEnt), entCmp);
    g->listed = true;
  }
}

// ---------------------------------------------------------------- download (streamed from poll())

static void dlEnd(const char* err) {
  g_dl_client.stop();
  g->dl = false;
  char nm[28], msg[64];
  ellipsize(nm, sizeof(nm), baseName(g->dl_path));
  if (err) { g_ui->toast(err, C_YELLOW); return; }
  snprintf(msg, sizeof(msg), "Sent %s to the browser", nm);
  g_ui->toast(msg, C_GREEN);
}

static bool dlRead() {
  if (!fmMount()) return false;
  UINT got = 0;
  FRESULT r = f_open(&g->dl_f, fp(g->p1, g->dl_path), FA_READ);
  if (r == FR_OK) {
    r = f_lseek(&g->dl_f, (FSIZE_t)g->dl_rd);
    uint64_t left = g->dl_size - g->dl_rd;
    if (r == FR_OK) r = f_read(&g->dl_f, g->dl_buf, left < FM_DLBUF ? (UINT)left : FM_DLBUF, &got);
    f_close(&g->dl_f);
  }
  fmUnmount();
  if (r != FR_OK || got == 0) return false;
  g->dl_rd += got;
  g->dl_bo = 0;
  g->dl_bn = got;
  return true;
}

// Push buffered data without blocking (the socket takes ~5 KB at a time), and
// read the next block from the card when the buffer is empty and may_read.
// Returns true if it used the SD card.
static bool dlStep(bool may_read) {
  if (!g_dl_client.connected() || !g_ui->remoteScreenOn()) { dlEnd("Download stopped (browser gone)"); return false; }
  bool used = false;
  const int fd = g_dl_client.fd();
  const uint32_t t0 = millis();
  while (millis() - t0 < FM_SLICE_MS) {
    if (g->dl_bo == g->dl_bn) {
      if (g->dl_rd >= g->dl_size) { dlEnd(nullptr); return used; }
      if (used || !may_read) break;
      used = true;
      if (!dlRead()) { dlEnd("Download stopped (SD read error)"); return used; }
    }
    int w = send(fd, g->dl_buf + g->dl_bo, g->dl_bn - g->dl_bo, MSG_DONTWAIT);
    if (w > 0) { g->dl_bo += w; g->dl_sent += w; g->dl_ms = millis(); continue; }
    if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) { dlEnd("Download stopped (connection lost)"); return used; }
    break;                                       // socket full: next pass
  }
  if (millis() - g->dl_ms > 30000) dlEnd("Download stopped (no progress)");
  return used;
}

// ---------------------------------------------------------------- web: page

static const char FILES_PAGE[] PROGMEM = R"HTML(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>MeshDeck files</title>
<style>
body{background:#0d0f12;color:#cdd6de;font-family:system-ui,sans-serif;margin:0 auto;padding:12px;max-width:860px}
h3{font-weight:600;margin:8px 0}
[hidden]{display:none!important}
button,input{font-size:15px;padding:7px 12px;border:0;border-radius:7px;background:#222a31;color:#e6edf3}
button{cursor:pointer}button:hover{background:#3a4650}button:disabled{opacity:.4}
#code{border:1px solid #333;background:#11151a;width:7em;letter-spacing:4px;font-size:20px}
table{width:100%;border-collapse:collapse;margin-top:10px}
td{padding:6px;border-bottom:1px solid #1d2329;word-break:break-all}
td.sz{text-align:right;white-space:nowrap;color:#8a949c;width:6em}
td.act{text-align:right;width:5em}
a{color:#cdd6de}a.dir{color:#409cff;font-weight:600;cursor:pointer;text-decoration:none}
button.del{background:#4a2026;padding:4px 10px;font-size:13px}
#msg{min-height:1.3em;margin:10px 0;color:#f0c846}
#path{color:#e6edf3;font-weight:600;word-break:break-all;margin:8px 0}
.hint{color:#8a949c;font-size:13px}
</style></head><body>
<h3>MeshDeck &middot; SD card files</h3>
<div id="login"><p>Type the 6-digit code shown in the Files app on the device.</p>
<input id="code" inputmode="numeric" maxlength="6" autocomplete="off"> <button id="go">Open</button></div>
<div id="main" hidden>
<div class="hint" id="space"></div>
<div id="path"></div>
<button id="up">Up</button> <button id="ref">Refresh</button>
<input id="file" type="file" multiple> <button id="upl">Upload here</button>
<table><tbody id="tb"></tbody></table>
<p class="hint">Works while the Files app is open on the device. Leaving it, or the device locking, ends access.</p>
</div>
<div id="msg"></div>
<script>
const CH=1436*23; /* upload piece: a multiple of the server's 1436-byte read */
const $=id=>document.getElementById(id);
let code='',cwd='/',items=[],busy=0;
function say(t){$('msg').textContent=t||''}
function fmt(n){if(n<1024)return n+' B';const u=['KB','MB','GB','TB'];let i=-1;do{n/=1024;i++}while(n>=1024&&i<3);return(n<10?n.toFixed(1):Math.round(n))+' '+u[i]}
function qs(o){let s='code='+code;for(const k in o)s+='&'+k+'='+encodeURIComponent(o[k]);return s}
function join(d,n){return(d=='/'?'':d)+'/'+n}
function wait(ms){return new Promise(r=>setTimeout(r,ms))}
function login(t){$('main').hidden=true;$('login').hidden=false;say(t);try{sessionStorage.removeItem('c')}catch(e){}}
async function api(ep,o,opt){
 const r=await fetch('/files/api/'+ep+'?'+qs(o),opt);
 let j={};try{j=await r.json()}catch(e){}
 if(r.ok)return j;
 const e=new Error(j.err||('Error '+r.status));e.st=r.status;e.j=j;
 if(r.status==401||r.status==403||r.status==429)login(e.message);
 throw e}
async function load(p){
 busy=1;say('Reading '+p+' ...');
 try{let st=0,all=[],j;
  do{j=await api('list',{path:p,start:st});all=all.concat(j.items);st=j.next;if(st>=0)say('Reading '+p+' ... '+all.length)}while(st>=0);
  all.sort((a,b)=>(b[1]-a[1])||a[0].localeCompare(b[0],undefined,{sensitivity:'base'}));
  cwd=p;items=all;
  $('space').textContent='SD card: '+(j.free>=0?fmt(j.free)+' free of ':'')+fmt(j.total);
  show();say(all.length?all.length+' items':'Empty folder');
 }catch(e){say(e.message)}
 busy=0}
function show(){
 $('path').textContent=cwd;$('up').disabled=cwd=='/';
 const tb=$('tb');tb.textContent='';
 for(const it of items){
  const p=join(cwd,it[0]),tr=tb.insertRow(),a=document.createElement('a');
  a.textContent=it[0]+(it[1]?'/':'');
  if(it[1]){a.className='dir';a.onclick=()=>{if(!busy)load(p)}}
  else{a.href='/files/api/get?'+qs({path:p});a.download=it[0]}
  tr.insertCell().appendChild(a);
  const s=tr.insertCell();s.className='sz';s.textContent=it[1]?'folder':fmt(it[2]);
  const b=document.createElement('button');b.textContent='Delete';b.className='del';b.onclick=()=>del(p,it[1]);
  const c=tr.insertCell();c.className='act';c.appendChild(b)}}
async function del(p,dir){
 if(busy)return;
 if(!confirm('Delete '+p+(dir?' and everything in it':'')+'?\n\nThis cannot be undone.'))return;
 busy=1;const o={path:p};let m='';
 try{for(;;){let j;
   try{j=await api('del',o,{method:'POST'})}
   catch(e){if(e.j&&e.j.need=='backup'&&!o.backup&&confirm(e.message+'\n\nWithout a backup you cannot restore this node. Delete anyway?')){o.backup=1;continue}throw e}
   m=(j.done?(j.cancelled?'Stopped on the device: ':'Deleted: '):'Deleting: ')+j.files+' files, '+j.dirs+' folders';
   if(j.done&&!dir&&!j.cancelled)m='Deleted '+p;say(m);
   if(j.done)break;
   await wait(300)}
 }catch(e){m=e.message}
 await load(cwd);say(m)}
async function upload(){
 const fl=$('file').files;if(busy||!fl.length)return;
 busy=1;let m='Upload finished';
 try{for(const f of fl){
   const p=join(cwd,f.name);let over=0;
   if(items.some(i=>i[0].toLowerCase()==f.name.toLowerCase())){if(!confirm(f.name+' is already here. Replace it?'))continue;over=1}
   let off=0;
   do{const end=Math.min(off+CH,f.size);
    for(let t=1;;t++){
     try{await api('up',{},{method:'POST',headers:{'Content-Type':'application/octet-stream','X-Code':code,'X-Path':encodeURIComponent(p),'X-Off':''+off,'X-Total':''+f.size,'X-Over':''+over},body:f.slice(off,end)});break}
     catch(e){if(t>=3||(e.st&&e.st<500))throw e;await wait(1500)}}
    off=end;say('Uploading '+f.name+': '+(f.size?Math.floor(off*100/f.size):100)+'% of '+fmt(f.size))
   }while(off<f.size)}
 }catch(e){m='Upload stopped: '+e.message}
 $('file').value='';await load(cwd);say(m)}
async function go(){
 code=$('code').value.trim();
 if(!/^[0-9]{6}$/.test(code)){say('The code has 6 digits');return}
 $('login').hidden=true;$('main').hidden=false;await load('/');
 if(!$('main').hidden){try{sessionStorage.setItem('c',code)}catch(e){}}}
$('go').onclick=go;$('code').onkeydown=e=>{if(e.key=='Enter')go()};
$('up').onclick=()=>{if(!busy&&cwd!='/')load(cwd.slice(0,cwd.lastIndexOf('/'))||'/')};
$('ref').onclick=()=>{if(!busy)load(cwd)};
$('upl').onclick=upload;
try{const c=sessionStorage.getItem('c');if(c){$('code').value=c;go()}}catch(e){}
</script></body></html>)HTML";

// ---------------------------------------------------------------- web: JSON

struct Js { char* b; size_t n, cap; };

static void jsRaw(Js& j, const char* s) {
  while (*s && j.n + 1 < j.cap) j.b[j.n++] = *s++;
  j.b[j.n] = 0;
}

static void jsStr(Js& j, const char* s) {
  jsRaw(j, "\"");
  for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
    char esc[8];
    if (*p == '"' || *p == '\\') { esc[0] = '\\'; esc[1] = (char)*p; esc[2] = 0; }
    else if (*p < 0x20) snprintf(esc, sizeof(esc), "\\u%04x", *p);
    else { esc[0] = (char)*p; esc[1] = 0; }
    jsRaw(j, esc);
  }
  jsRaw(j, "\"");
}

static void jsU64(Js& j, uint64_t v) {
  char t[24];
  int i = 0;
  do { t[i++] = (char)('0' + v % 10); v /= 10; } while (v);
  char o[24];
  int k = 0;
  while (i) o[k++] = t[--i];
  o[k] = 0;
  jsRaw(j, o);
}

static void jsI(Js& j, long v) {
  char t[16];
  snprintf(t, sizeof(t), "%ld", v);
  jsRaw(j, t);
}

static void sendJson(int st, const char* body, size_t len) {
  g_web->sendHeader("Cache-Control", "no-store");
  g_web->send_P(st, "application/json", body, len);
}

// {"err":"...","need":"..."}; the message may hold a file name, so escape it
static void sendErr(int st, const char* msg, const char* need = nullptr) {
  char buf[256];
  Js j{buf, 0, sizeof(buf)};
  buf[0] = 0;
  jsRaw(j, "{\"err\":");
  jsStr(j, msg);
  if (need) { jsRaw(j, ",\"need\":"); jsStr(j, need); }
  jsRaw(j, "}");
  sendJson(st, buf, j.n);
}

// 0 = allowed, else the HTTP status to refuse with (and why)
// hdr_only: an upload's raw body is handed over before the server reads the
// query string, so arg() still holds the previous request's values there.
static int authCheck(const char** why, bool hdr_only = false) {
  if (!g || !g_ui || g_ui->current() != SCR_FILES || !g->code[0]) {
    *why = "Open the Files app on the device first";
    return 403;
  }
  if (g_ui->lockShowing()) { *why = "The device is locked - unlock it first"; return 423; }
  if (g->lock_until) {
    if ((int32_t)(millis() - g->lock_until) < 0) { *why = "Too many wrong codes - wait 30 seconds"; return 429; }
    g->lock_until = 0;
  }
  String c = g_web->header("X-Code");
  if (!c.length() && !hdr_only) c = g_web->arg("code");
  if (c.length() != 6 || strcmp(c.c_str(), g->code) != 0) {
    if (++g->wrong >= 5) {
      g->wrong = 0;
      g->lock_until = millis() + 30000;
      if (!g->lock_until) g->lock_until = 1;
      g_ui->toast("Files: 5 wrong codes, browser blocked 30 s", C_YELLOW);
    }
    *why = "Wrong code";
    return 401;
  }
  g->wrong = 0;
  g_ui->hw.kickActivity();                       // in use: don't sleep (and lock) under the browser
  return 0;
}

static bool auth() {
  const char* why = "";
  int st = authCheck(&why);
  if (st) { sendErr(st, why); return false; }
  return true;
}

static bool argPath(char* out) {
  if (!normPath(g_web->arg("path").c_str(), out)) { sendErr(400, "Bad path"); return false; }
  return true;
}

// ---------------------------------------------------------------- web: list

// GET /files/api/list?path=/x&start=N -> {"path","free","total","items":[[name,dir,size]...],"next"}
// A reply holds what fits in ~FM_SLICE_MS / FM_JSON; "next" >= 0 asks for more.
static void apiList() {
  if (!auth()) return;
  char path[FM_PATH];
  if (!argPath(path)) return;
  long start = g_web->arg("start").toInt();
  if (start < 0) start = 0;
  if (!fmMount()) { sendErr(503, "No SD card"); return; }
  FF_DIR d;
  FRESULT r = f_opendir(&d, fp(g->p1, path));
  if (r != FR_OK) { fmUnmount(); sendErr(404, "Folder not found"); return; }
  readSpace(d.obj.fs);
  long idx = 0;
  // the page asks for the pages in order: continue where the last reply stopped
  if (start > 0 && g->wl_ok && start == g->wl_next && strcmp(path, g->wl_path) == 0 &&
      g->wl_d.obj.sclust == d.obj.sclust) {
    dirRestore(d, g->wl_d);
    idx = start;
  }
  g->wl_ok = false;

  Js j{g->json, 0, FM_JSON};
  g->json[0] = 0;
  jsRaw(j, "{\"path\":");
  jsStr(j, path);
  jsRaw(j, ",\"free\":");
  if (g->free_known) jsU64(j, g->freeb); else jsRaw(j, "-1");
  jsRaw(j, ",\"total\":");
  jsU64(j, g->total);
  jsRaw(j, ",\"items\":[");
  const uint32_t t0 = millis();
  long next = -1;
  int cnt = 0;
  for (;;) {
    if (idx >= start && (j.n > FM_JSON - 700 || cnt >= 500 || millis() - t0 > FM_SLICE_MS)) { next = idx; break; }
    r = f_readdir(&d, &g->fno);
    if (r != FR_OK || !g->fno.fname[0]) break;
    if (idx++ < start) continue;
    jsRaw(j, cnt ? ",[" : "[");
    jsStr(j, g->fno.fname);
    if (g->fno.fattrib & AM_DIR) jsRaw(j, ",1,0]");
    else { jsRaw(j, ",0,"); jsU64(j, g->fno.fsize); jsRaw(j, "]"); }
    cnt++;
  }
  if (next >= 0) {                               // remember where we stopped
    snprintf(g->wl_path, sizeof(g->wl_path), "%s", path);
    g->wl_next = next;
    g->wl_d = d;
    g->wl_ok = true;
  }
  fmUnmount();
  if (r != FR_OK) { sendErr(500, "SD card read error"); return; }
  jsRaw(j, "],\"next\":");
  jsI(j, next);
  jsRaw(j, "}");
  sendJson(200, g->json, j.n);
}

// ---------------------------------------------------------------- web: download

static void pctEncode(String& out, const char* s) {
  static const char HEX_[] = "0123456789ABCDEF";
  for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
    if (isalnum(*p) || strchr("-._~", *p)) out += (char)*p;
    else { out += '%'; out += HEX_[*p >> 4]; out += HEX_[*p & 15]; }
  }
}

// GET /files/api/get?path=/x/file -> the file. The headers go out here; the
// body is streamed from poll() a slice at a time.
static void apiGet() {
  if (!auth()) return;
  char path[FM_PATH];
  if (!argPath(path)) return;
  if (g->dl) { sendErr(409, "One download at a time - wait for the other one"); return; }
  if (g->job.kind == FJ_DEL) { sendErr(409, "The device is deleting - try again when it's done"); return; }
  if (!fmMount()) { sendErr(503, "No SD card"); return; }
  FRESULT r = f_stat(fp(g->p1, path), &g->fno);
  fmUnmount();
  if (r != FR_OK) { sendErr(404, "File not found"); return; }
  if (g->fno.fattrib & AM_DIR) { sendErr(400, "That is a folder"); return; }

  const char* base = baseName(path);
  String disp = "attachment; filename=\"";
  for (const unsigned char* p = (const unsigned char*)base; *p; p++)
    disp += (*p >= 0x20 && *p < 0x7F && *p != '"' && *p != '\\') ? (char)*p : '_';
  disp += "\"; filename*=UTF-8''";
  pctEncode(disp, base);
  g_web->sendHeader("Content-Disposition", disp);
  g_web->sendHeader("Cache-Control", "no-store");
  g_web->setContentLength((size_t)g->fno.fsize);
  g_web->send(200, "application/octet-stream", "");

  snprintf(g->dl_path, sizeof(g->dl_path), "%s", path);
  g->dl_size = g->fno.fsize;
  g->dl_rd = g->dl_sent = 0;
  g->dl_bo = g->dl_bn = 0;
  g->dl_ms = millis();
  g_dl_client = g_web->client();                 // keeps the socket open after this handler
  g->dl = true;
}

// ---------------------------------------------------------------- web: upload

// POST /files/api/up?path=/x/name&off=N&total=T[&over=1], body = raw bytes of
// one piece. Pieces are written to "<name>.part", which is renamed to <name>
// when the last one arrives. Each piece is one request and one SD session.
static int  s_up_st = 0;
static char s_up_err[96];
static bool s_up_done = false;
static uint64_t s_up_have = 0;

static void upErr(int st, const char* msg) {
  if (s_up_st) return;                           // keep the first error
  s_up_st = st;
  snprintf(s_up_err, sizeof(s_up_err), "%s", msg);
}

// g->p2 = g->p1 + ".part" (p1 comes from a checked path, well under FM_WPATH)
static void partPath() {
  size_t n = strnlen(g->p1, FM_WPATH - sizeof(FM_PART));
  memcpy(g->p2, g->p1, n);
  memcpy(g->p2 + n, FM_PART, sizeof(FM_PART));
}

static void upClose() {
  if (!g || !g->up_open) return;
  f_close(&g->up_f);
  fmUnmount();
  g->up_open = false;
}

// %XX decoding for the X-Path header (the page sends encodeURIComponent)
static bool pctDecode(const String& in, char* out, size_t n) {
  size_t o = 0;
  for (size_t i = 0; i < in.length(); i++) {
    char ch = in[i];
    if (ch == '%') {
      if (i + 2 >= in.length()) return false;          // needs two hex digits
      const char hx[3] = { in[i + 1], in[i + 2], 0 };
      if (!isxdigit((unsigned char)hx[0]) || !isxdigit((unsigned char)hx[1])) return false;
      ch = (char)strtol(hx, nullptr, 16);
      if (!ch) return false;                           // no %00 cutting the name short
      i += 2;
    }
    if (o + 1 >= n) return false;
    out[o++] = ch;
  }
  out[o] = 0;
  return true;
}

static void upStart() {
  s_up_st = 0;
  s_up_err[0] = 0;
  s_up_done = false;
  s_up_have = 0;
  const char* why = "";
  // everything comes from headers: see authCheck()
  int st = authCheck(&why, true);
  if (st) { upErr(st, why); return; }
  if (g->up_open) upClose();
  char raw_path[FM_PATH], path[FM_PATH];
  if (!pctDecode(g_web->header("X-Path"), raw_path, sizeof(raw_path)) || !normPath(raw_path, path)) {
    upErr(400, "Bad path");
    return;
  }
  const char* base = baseName(path);
  if (!base[0]) { upErr(400, "Bad file name"); return; }
  const uint64_t off = strtoull(g_web->header("X-Off").c_str(), nullptr, 10);
  const uint64_t total = strtoull(g_web->header("X-Total").c_str(), nullptr, 10);
  const bool over = g_web->header("X-Over") == "1";
  if (off > total) { upErr(400, "Bad offset"); return; }
  if (total > FM_FILE_MAX) { upErr(413, "The SD card (FAT32) can't hold files of 4 GB or more"); return; }
  if (g->job.kind == FJ_DEL) { upErr(409, "The device is deleting - try again when it's done"); return; }
  if (g->dl && strcasecmp(g->dl_path, path) == 0) { upErr(409, "That file is being downloaded"); return; }
  if (!fmMount()) { upErr(503, "No SD card"); return; }

  fp(g->p1, path);                                // target
  partPath();                                     // piece file
  FRESULT r = f_stat(g->p1, &g->fno);
  const bool exists = r == FR_OK;
  const uint64_t old_size = exists ? g->fno.fsize : 0;
  if (exists && (g->fno.fattrib & AM_DIR)) { fmUnmount(); upErr(409, "A folder has that name"); return; }
  if (off == 0) {
    if (exists && !over) { fmUnmount(); upErr(409, "A file with that name is already there"); return; }
    // the folder must exist; check the space while we have it open
    char* s = strrchr(g->p1, '/');             // "0:/a/name" -> "0:/a", "0:/name" -> "0:/"
    char* cut = (s == strchr(g->p1, '/')) ? s + 1 : s;
    char keep = *cut;
    *cut = 0;
    FF_DIR d;
    r = f_opendir(&d, g->p1);
    *cut = keep;
    if (r != FR_OK) { fmUnmount(); upErr(404, "Folder not found"); return; }
    readSpace(d.obj.fs);
    if (g->free_known && total > g->freeb + old_size) { fmUnmount(); upErr(507, "Not enough free space on the SD card"); return; }
    r = f_open(&g->up_f, g->p2, FA_WRITE | FA_CREATE_ALWAYS);
  } else {
    r = f_open(&g->up_f, g->p2, FA_WRITE | FA_OPEN_EXISTING);
    if (r == FR_OK) {
      const uint64_t have = f_size(&g->up_f);
      if (have < off) { f_close(&g->up_f); fmUnmount(); upErr(409, "Upload out of step - start it again"); return; }
      r = f_lseek(&g->up_f, (FSIZE_t)off);
      if (r == FR_OK && have > off) r = f_truncate(&g->up_f);   // a piece sent again
    }
  }
  if (r != FR_OK) { fmUnmount(); upErr(500, "Can't write to the SD card"); return; }
  g->up_open = true;
  g->up_ms = millis();
  g->up_off = off;
  g->up_total = total;
  snprintf(g->up_path, sizeof(g->up_path), "%s", path);
}

static void upWrite(const uint8_t* buf, size_t n) {
  if (!g || !g->up_open || !n) return;
  UINT bw = 0;
  FRESULT r = f_write(&g->up_f, buf, (UINT)n, &bw);
  g->up_ms = millis();
  if (r != FR_OK || bw != n) { upClose(); upErr(507, "SD card full or write failed"); }
}

static void upEnd(uint64_t got) {
  if (!g || !g->up_open) return;
  FRESULT r = f_close(&g->up_f);
  g->up_open = false;
  const uint64_t have = g->up_off + got;
  s_up_have = have;
  if (r != FR_OK) { fmUnmount(); upErr(500, "SD card write failed"); return; }
  if (have > g->up_total) { fmUnmount(); upErr(400, "More data than the file size"); return; }
  if (have == g->up_total) {                     // last piece: put it in place
    fp(g->p1, g->up_path);
    partPath();
    if (f_stat(g->p1, &g->fno) == FR_OK) r = unlinkForce(g->p1);
    if (r == FR_OK) r = f_rename(g->p2, g->p1);
    if (r != FR_OK) { fmUnmount(); upErr(500, "Can't finish the file on the SD card"); return; }
    s_up_done = true;
    g->reload = true;
    char nm[28], sz[16], msg[64];
    ellipsize(nm, sizeof(nm), baseName(g->up_path));
    fmtSize(sz, sizeof(sz), have);
    snprintf(msg, sizeof(msg), "Received %s (%s)", nm, sz);
    g_ui->toast(msg, C_GREEN);
  }
  fmUnmount();
}

static void apiUpRaw() {
  // only raw bodies: a multipart form would arrive through upload(), not raw()
  if (g_web->header("Content-Type").startsWith("multipart/")) return;
  HTTPRaw& raw = g_web->raw();
  switch (raw.status) {
    case RAW_START:   upStart(); break;
    case RAW_WRITE:   upWrite(raw.buf, raw.currentSize); break;
    case RAW_END:     upEnd(raw.totalSize); break;
    case RAW_ABORTED: upClose(); upErr(400, "Upload cut off"); break;
  }
}

static void apiUpDone() {
  if (g_web->header("Content-Type").startsWith("multipart/")) { sendErr(415, "Send the file as raw data"); return; }
  if (s_up_st) { sendErr(s_up_st, s_up_err); s_up_st = 0; return; }
  char buf[80];
  Js j{buf, 0, sizeof(buf)};
  buf[0] = 0;
  jsRaw(j, "{\"have\":");
  jsU64(j, s_up_have);
  jsRaw(j, s_up_done ? ",\"done\":1}" : ",\"done\":0}");
  sendJson(200, buf, j.n);
}

// ---------------------------------------------------------------- web: delete

static void delReply(const FmResult* fin) {
  char buf[200];
  Js j{buf, 0, sizeof(buf)};
  buf[0] = 0;
  const FmJob& jb = g->job;
  if (fin && fin->end == FE_ERROR) { sendErr(500, fin->err[0] ? fin->err : "Delete failed"); return; }
  jsRaw(j, fin ? "{\"done\":1" : "{\"done\":0");
  if (fin && fin->end == FE_CANCEL) jsRaw(j, ",\"cancelled\":1");
  jsRaw(j, ",\"files\":");
  jsU64(j, fin ? fin->files : jb.files);
  jsRaw(j, ",\"dirs\":");
  jsU64(j, fin ? fin->dirs : jb.dirs);
  jsRaw(j, "}");
  sendJson(200, buf, j.n);
}

// POST /files/api/del?path=/x[&backup=1]. Starts the delete (run in slices
// from poll(), like one started on the device) and reports progress; the page
// repeats the same call until "done".
static void apiDel() {
  if (!auth()) return;
  char path[FM_PATH];
  if (!argPath(path)) return;
  FmJob& j = g->job;
  FmResult& r = g->res;
  if (j.kind == FJ_DEL && j.web && strcmp(j.root, path) == 0) { delReply(nullptr); return; }
  if (j.kind != FJ_NONE) { sendErr(409, "The device is busy measuring or deleting - try again when it's done"); return; }
  if (r.unseen && r.kind == FJ_DEL && strcmp(r.root, path) == 0 && millis() - r.at < 60000) {
    r.unseen = false;
    delReply(&r);
    return;
  }
  if (const char* why = delBlocked(path)) { sendErr(409, why); return; }
  if (g->dl) { sendErr(409, "Wait for the download to finish"); return; }
  if (touchesBackups(path) && g_web->arg("backup") != "1") {
    sendErr(409, "This is, or holds, the node backups (" FM_BK_DIR "). Backups contain this node's private key.", "backup");
    return;
  }
  if (!fmMount()) { sendErr(503, "No SD card"); return; }
  FRESULT fr = f_stat(fp(g->p1, path), &g->fno);
  fmUnmount();
  if (fr != FR_OK) { sendErr(404, "Not found"); return; }
  jobStart(FJ_DEL, path, !(g->fno.fattrib & AM_DIR), true);
  jobSlice(FM_SLICE_MS);
  if (j.kind == FJ_NONE) { r.unseen = false; delReply(&r); }
  else delReply(nullptr);
}

void filesWebRoutes(UITask& ui, WebServer& web) {
  g_ui = &ui;
  g_web = &web;
  web.on("/files", HTTP_GET, []() { g_web->send_P(200, "text/html", FILES_PAGE); });
  web.on("/files/api/list", HTTP_GET, apiList);
  web.on("/files/api/get", HTTP_GET, apiGet);
  web.on("/files/api/del", HTTP_POST, apiDel);
  web.on("/files/api/up", HTTP_POST, apiUpDone, apiUpRaw);
}

// ---------------------------------------------------------------- screen

#define FL_SPACE_Y (STATUS_H + 4)
#define FL_WEB_Y   (STATUS_H + 15)
#define FL_PATH_Y  (STATUS_H + 26)
#define FL_TOP     (STATUS_H + 37)
#define FL_RH      16
#define FL_FOOT    14
#define FL_ROWS    ((SCREEN_H - FL_TOP - FL_FOOT) / FL_RH)
#define FC_BTN_Y   (SCREEN_H - FL_FOOT - 34)
#define FC_BTN_H   26
#define FC_BTN_W   120
#define FC_OK_X    8
#define FC_CAN_X   (SCREEN_W - 8 - FC_BTN_W)

void FilesScreen::enter() {
  g_ui = &ui;
  _mode = LIST;
  _sel = _top = _drag_acc = 0;
  _dragged = _armed = false;
  if (!g) {
    g = (FmState*)heap_caps_malloc(sizeof(FmState), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!g) return;                              // draw() says "not enough memory"
  }
  memset(g, 0, sizeof(FmState));
  strcpy(g->cwd, "/");
  snprintf(g->code, sizeof(g->code), "%06u", (unsigned)(esp_random() % 1000000UL));
  listStart();
}

void FilesScreen::leave() {
  if (!g) return;
  if (g->job.kind != FJ_NONE) jobEnd(FE_CANCEL, nullptr);   // what's deleted stays deleted
  if (g->dl) { g_dl_client.stop(); g->dl = false; }
  upClose();
  g->code[0] = 0;                                // the /files API refuses from now on
  heap_caps_free(g);
  g = nullptr;
}

bool FilesScreen::hasUp() const { return g && strcmp(g->cwd, "/") != 0; }

int FilesScreen::rows() const { return g ? (hasUp() ? 1 : 0) + g->n : 0; }

void FilesScreen::poll() {
  if (!g) return;
  const uint32_t now = millis();
  if (g->up_open && now - g->up_ms > 3000) upClose();   // never leave a session open
  // at most one SD session per pass: the download reads every other pass
  // while something else needs the card
  static uint8_t turn = 0;
  turn++;
  const bool other = g->job.kind != FJ_NONE || g->listing;
  bool used = false;
  if (g->dl) { used = dlStep(!other || (turn & 1)); ui.hw.kickActivity(); }
  if (!used) {
    if (g->job.kind != FJ_NONE) { jobSlice(FM_SLICE_MS); ui.hw.kickActivity(); }
    else if (g->listing) listSlice(FM_SLICE_MS);
    else if (g->reload) {
      const int up = hasUp() ? 1 : 0;
      if (_sel >= up && _sel - up < g->n) snprintf(g->want_sel, sizeof(g->want_sel), "%s", g->pool + g->ent[_sel - up].name);
      listStart();
    }
  }
  if (g->listed) {                               // a read finished: keep the selection
    g->listed = false;
    const int up = hasUp() ? 1 : 0;
    if (g->want_sel[0]) {
      for (int i = 0; i < g->n; i++)
        if (strcmp(g->pool + g->ent[i].name, g->want_sel) == 0) { _sel = i + up; break; }
      g->want_sel[0] = 0;
    }
    if (_sel >= rows()) _sel = rows() > 0 ? rows() - 1 : 0;
    ui.requestDraw();
  }
  if ((g->job.kind != FJ_NONE || g->listing || g->dl) && now - _last_draw > 300) {
    _last_draw = now;
    ui.requestDraw();
  }
}

void FilesScreen::tick1s() { ui.requestDraw(); }   // WiFi / remote screen state

void FilesScreen::open(int row) {
  if (!g || g->listing) return;
  const int up = hasUp() ? 1 : 0;
  if (up && row == 0) { goUp(); return; }
  const int i = row - up;
  if (i < 0 || i >= g->n) return;
  const FmEnt& e = g->ent[i];
  const char* nm = g->pool + e.name;
  if (!e.dir) {
    char shown[28], sz[16], msg[64];
    ellipsize(shown, sizeof(shown), nm);
    fmtSize(sz, sizeof(sz), e.size);
    snprintf(msg, sizeof(msg), "%s: %s", shown, sz);
    ui.toast(msg, C_FG_DIM);
    return;
  }
  char next[FM_PATH];
  if (strlen(g->cwd) + 1 + strlen(nm) >= FM_PATH - sizeof(FM_PART)) { ui.toast("Path too long", C_RED); return; }
  joinPath(next, sizeof(next), g->cwd, nm);
  strcpy(g->cwd, next);
  _sel = _top = 0;
  _armed = false;
  listStart();
}

void FilesScreen::goUp() {
  if (!hasUp()) return;
  char* s = strrchr(g->cwd, '/');
  snprintf(g->want_sel, sizeof(g->want_sel), "%s", s + 1);   // select where we came from
  if (s == g->cwd) s[1] = 0; else *s = 0;
  _sel = _top = 0;
  _armed = false;
  listStart();
}

void FilesScreen::askDelete() {
  if (!g || g->listing) return;
  const int i = _sel - (hasUp() ? 1 : 0);
  if (i < 0 || i >= g->n) return;
  if (g->dl) { ui.toast("Wait for the download to finish", C_YELLOW); return; }
  const FmEnt& e = g->ent[i];
  joinPath(g->cf_path, sizeof(g->cf_path), g->cwd, g->pool + e.name);
  if (const char* why = delBlocked(g->cf_path)) { ui.toast(why, C_YELLOW); return; }
  g->cf_dir = e.dir;
  g->cf_sized = e.sized;
  g->cf_size = e.size;
  g->cf_files = e.files;
  g->cf_bk = touchesBackups(g->cf_path);
  _mode = CONFIRM;
}

void FilesScreen::startDelete() {
  _mode = LIST;
  if (!g || g->job.kind != FJ_NONE) return;
  jobStart(FJ_DEL, g->cf_path, !g->cf_dir, false);
}

void FilesScreen::startSize() {
  if (!g || g->listing || g->job.kind != FJ_NONE) return;
  const int i = _sel - (hasUp() ? 1 : 0);
  if (i < 0 || i >= g->n || !g->ent[i].dir) { ui.toast("Select a folder to measure", C_FG_DIM); return; }
  char p[FM_PATH];
  joinPath(p, sizeof(p), g->cwd, g->pool + g->ent[i].name);
  jobStart(FJ_SIZE, p, false, false);
}

void FilesScreen::startRemote() {
  if (ui.wifiState() != 2) { ui.toast("Connect WiFi first (WiFi app)", C_YELLOW); return; }
  if (ui.remoteScreenOn()) { ui.toast("Remote screen is already on", C_ACCENT); return; }
  ui.startRemoteScreen();                        // same as WiFi > Remote screen
}

void FilesScreen::countFree() {
  if (!g || g->free_known) return;
  GFXcanvas16& c = ui.cv();
  c.fillRect(0, SCREEN_H / 2 - 14, SCREEN_W, 28, C_BG_ALT);
  c.setTextSize(1);
  c.setTextColor(C_YELLOW);
  const char* m = "Counting free space - this can take a while";
  c.setCursor((SCREEN_W - (int)strlen(m) * 6) / 2, SCREEN_H / 2 - 4);
  c.print(m);
  ui.hw.push();
  if (!fmMount()) { ui.toast("No SD card", C_RED); return; }
  char drv[8];
  snprintf(drv, sizeof(drv), "%u:", (unsigned)g->drv);
  DWORD nc = 0;
  FATFS* fs = nullptr;
  if (f_getfree(drv, &nc, &fs) == FR_OK && fs) {
    g->freeb = (uint64_t)nc * fs->csize * FM_SS(fs);
    g->free_known = g->free_counted = true;
  }
  fmUnmount();
}

// ---------------------------------------------------------------- drawing

void FilesScreen::draw() {
  if (!g) {
    GFXcanvas16& c = ui.cv();
    c.fillScreen(C_BG);
    ui.drawStatusBar("Files");
    c.setTextSize(1);
    c.setTextColor(C_FG);
    c.setCursor(20, 60);
    c.print("Not enough memory.");
    c.setTextColor(C_FG_FAINT);
    c.setCursor(8, SCREEN_H - 11);
    c.print("back=close");
    return;
  }
  _last_draw = millis();
  if (g->job.kind != FJ_NONE) { drawJob(); return; }
  if (_mode == CONFIRM || _mode == CONFIRM_BK) { drawConfirm(); return; }
  drawList();
}

void FilesScreen::drawList() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Files");
  c.setTextSize(1);
  char line[64], a[16], b[16];

  // free / total
  c.setCursor(8, FL_SPACE_Y);
  if (!g->sd && !g->listing) {
    c.setTextColor(C_RED);
    c.print("No SD card");
  } else if (g->total == 0) {
    c.setTextColor(C_FG_DIM);
    c.print("SD card");
  } else if (g->free_known) {
    fmtSize(a, sizeof(a), g->freeb);
    fmtSize(b, sizeof(b), g->total);
    snprintf(line, sizeof(line), "SD: %s free of %s", a, b);
    c.setTextColor(C_FG_DIM);
    c.print(line);
  } else {
    fmtSize(b, sizeof(b), g->total);
    snprintf(line, sizeof(line), "SD: %s, free space unknown (F=count)", b);
    c.setTextColor(C_FG_DIM);
    c.print(line);
  }

  // browser access
  c.setCursor(8, FL_WEB_Y);
  if (g->dl) {
    char nm[24];
    ellipsize(nm, sizeof(nm), baseName(g->dl_path));
    unsigned pct = g->dl_size ? (unsigned)(g->dl_sent * 100 / g->dl_size) : 100;
    snprintf(line, sizeof(line), "Sending %s to browser: %u%%", nm, pct);
    c.setTextColor(C_CYAN);
    c.print(line);
  } else if (ui.wifiState() != 2) {
    c.setTextColor(C_FG_FAINT);
    c.print("Browser: connect WiFi (WiFi app)");
  } else if (!ui.remoteScreenOn()) {
    c.setTextColor(C_FG_FAINT);
    c.print("Browser: W = turn on Remote screen");
  } else {
    snprintf(line, sizeof(line), "http://%s/files", WiFi.localIP().toString().c_str());
    c.setTextColor(C_ACCENT);
    c.print(line);
    c.setTextColor(C_FG_DIM);
    c.print("  code ");
    c.setTextColor(C_YELLOW);
    c.print(g->code);
  }

  // folder
  {
    char tail[FM_PATH];
    const char* p = g->cwd;
    const int maxc = g->capped ? 30 : 50;
    size_t n = strlen(p);
    if ((int)n > maxc) snprintf(tail, sizeof(tail), "...%s", p + n - (maxc - 3));
    else snprintf(tail, sizeof(tail), "%s", p);
    ellipsize(line, maxc + 1, tail);
    c.setTextColor(C_FG);
    c.setCursor(8, FL_PATH_Y);
    c.print(line);
    if (g->capped) {
      snprintf(line, sizeof(line), "  (first %d shown)", g->n);
      c.setTextColor(C_ORANGE);
      c.print(line);
    }
  }
  c.drawFastHLine(4, FL_TOP - 3, SCREEN_W - 8, C_BG_RAISED);

  const int nr = rows();
  const int vis = FL_ROWS;
  if (g->listing) {
    c.setTextColor(C_FG_DIM);
    c.setCursor(20, FL_TOP + 20);
    snprintf(line, sizeof(line), "Reading folder... %d", g->n);
    c.print(line);
  } else if (g->list_err[0]) {
    c.setTextColor(C_RED);
    c.setCursor(20, FL_TOP + 20);
    c.print(g->list_err);
    c.setTextColor(C_FG_DIM);
    c.setCursor(20, FL_TOP + 36);
    c.print("R = try again");
  } else {
    if (_sel >= nr) _sel = nr > 0 ? nr - 1 : 0;
    if (_sel < _top) _top = _sel;
    if (_sel >= _top + vis) _top = _sel - vis + 1;
    if (_top > nr - vis) _top = nr - vis > 0 ? nr - vis : 0;
    const int up = hasUp() ? 1 : 0;
    for (int r = 0; r < vis && _top + r < nr; r++) {
      const int row = _top + r;
      const int ry = FL_TOP + r * FL_RH;
      const bool on = row == _sel;
      if (on) {
        c.fillRoundRect(2, ry, SCREEN_W - 6, FL_RH - 1, 3, C_BG_RAISED);
        if (_armed) c.drawRoundRect(2, ry, SCREEN_W - 6, FL_RH - 1, 3, C_ACCENT);
      }
      c.setCursor(8, ry + 4);
      if (up && row == 0) {
        c.setTextColor(on ? C_FG : C_FG_DIM);
        c.print(".. (up)");
        continue;
      }
      const FmEnt& e = g->ent[row - up];
      char nm[44];
      ellipsize(nm, e.dir ? 41 : 42, g->pool + e.name);
      if (e.dir) {
        c.setTextColor(C_ACCENT);
        c.print(nm);
        c.print("/");
      } else {
        c.setTextColor(on ? C_FG : C_FG_DIM);
        c.print(nm);
      }
      if (e.sized) {
        fmtSize(a, sizeof(a), e.size);
        c.setTextColor(on ? C_FG_DIM : C_FG_FAINT);
        c.setCursor(SCREEN_W - 8 - (int)strlen(a) * 6, ry + 4);
        c.print(a);
      }
    }
    if (nr == 0 || (nr == up && g->n == 0)) {
      c.setTextColor(C_FG_FAINT);
      c.setCursor(20, FL_TOP + up * FL_RH + 6);
      c.print("(empty folder)");
    }
    if (nr > vis) {                              // scroll position
      int th = (vis * FL_RH) * vis / nr;
      if (th < 6) th = 6;
      int ty = FL_TOP + (vis * FL_RH - th) * _top / (nr - vis);
      c.fillRect(SCREEN_W - 3, ty, 2, th, C_FG_FAINT);
    }
  }
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print(hasUp() ? "enter=open  S=size  D=delete  back=up"
                  : "enter=open  S=size  D=delete  back=close");
}

void FilesScreen::drawConfirm() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar("Delete");
  c.setTextSize(1);
  char line[64], nm[52], sz[16];
  int y = STATUS_H + 12;
  if (_mode == CONFIRM_BK) {
    c.setTextSize(2);
    c.setTextColor(C_RED);
    c.setCursor(10, y);
    c.print("Node backups!");
    c.setTextSize(1);
    y += 24;
    c.setTextColor(C_FG);
    const char* msg[] = {
      "This is, or holds, " FM_BK_DIR ".",
      "Backups contain this node's PRIVATE KEY.",
      "Without a backup you can't restore this",
      "node's identity after a reset or on a new",
      "device.",
      "",
      "Delete it anyway?",
    };
    for (const char* m : msg) { c.setCursor(10, y); c.print(m); y += 12; }
  } else {
    c.setTextColor(C_FG);
    c.setCursor(10, y);
    c.print(g->cf_dir ? "Delete this folder and everything in it?" : "Delete this file?");
    y += 16;
    ellipsize(nm, sizeof(nm), baseName(g->cf_path));
    c.setTextColor(C_YELLOW);
    c.setCursor(10, y);
    c.print(nm);
    y += 14;
    c.setTextColor(C_FG_DIM);
    c.setCursor(10, y);
    if (g->cf_sized) {
      fmtSize(sz, sizeof(sz), g->cf_size);
      if (g->cf_dir) snprintf(line, sizeof(line), "Size: %s in %lu file%s", sz, (unsigned long)g->cf_files, plural(g->cf_files));
      else snprintf(line, sizeof(line), "Size: %s", sz);
    } else {
      snprintf(line, sizeof(line), "Size: not measured (S on the list)");
    }
    c.print(line);
    y += 16;
    if (g->cf_dir) {
      c.setCursor(10, y); c.print("Back stops the delete, but what is deleted"); y += 12;
      c.setCursor(10, y); c.print("by then stays deleted."); y += 12;
    }
    c.setTextColor(C_ORANGE);
    c.setCursor(10, y);
    c.print("This cannot be undone.");
    if (g->cf_bk) {
      y += 12;
      c.setTextColor(C_RED);
      c.setCursor(10, y);
      c.print("Holds node backups: a second check follows.");
    }
  }
  c.fillRoundRect(FC_OK_X, FC_BTN_Y, FC_BTN_W, FC_BTN_H, 5, C_RED);
  c.setTextColor(C_BG);
  c.setCursor(FC_OK_X + (FC_BTN_W - 6 * 6) / 2, FC_BTN_Y + 9);
  c.print("Delete");
  c.drawRoundRect(FC_CAN_X, FC_BTN_Y, FC_BTN_W, FC_BTN_H, 5, C_FG_DIM);
  c.setTextColor(C_FG_DIM);
  c.setCursor(FC_CAN_X + (FC_BTN_W - 6 * 6) / 2, FC_BTN_Y + 9);
  c.print("Cancel");
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print("enter=delete  back=cancel");
}

void FilesScreen::drawJob() {
  GFXcanvas16& c = ui.cv();
  const FmJob& j = g->job;
  const bool del = j.kind == FJ_DEL;
  c.fillScreen(C_BG);
  ui.drawStatusBar(del ? "Deleting" : "Measuring");
  char nm[26], line[64], sz[16];
  ellipsize(nm, sizeof(nm), baseName(j.root));
  c.setTextSize(2);
  c.setTextColor(del ? C_RED : C_ACCENT);
  c.setCursor(10, STATUS_H + 14);
  c.print(nm);
  c.setTextSize(1);
  int y = STATUS_H + 42;
  if (j.web) {
    c.setTextColor(C_CYAN);
    c.setCursor(10, y);
    c.print("Started from the browser");
    y += 14;
  }
  fmtSize(sz, sizeof(sz), j.bytes);
  if (del) snprintf(line, sizeof(line), "Deleted %lu file%s, %lu folder%s (%s)", (unsigned long)j.files,
                    plural(j.files), (unsigned long)j.dirs, plural(j.dirs), sz);
  else snprintf(line, sizeof(line), "%lu file%s, %lu folder%s so far", (unsigned long)j.files,
                plural(j.files), (unsigned long)j.dirs, plural(j.dirs));
  c.setTextColor(C_FG);
  c.setCursor(10, y);
  c.print(line);
  y += 14;
  if (!del) {
    c.setTextSize(2);
    c.setCursor(10, y);
    c.print(sz);
    c.setTextSize(1);
    y += 22;
  }
  if (j.depth > 1) {                             // where it is now
    char where[FM_PATH], shown[52];
    const char* p = strchr(j.path, ':');
    snprintf(where, sizeof(where), "%s", p ? p + 1 : j.path);
    size_t n = strlen(where);
    ellipsize(shown, sizeof(shown), n > 50 ? where + n - 50 : where);
    c.setTextColor(C_FG_FAINT);
    c.setCursor(10, y);
    c.print(shown);
    y += 14;
  }
  c.setTextColor(C_FG_DIM);
  c.setCursor(10, SCREEN_H - 40);
  c.print(del ? "Back stops it. What is deleted stays deleted." : "Back stops measuring.");
  c.setTextColor(C_FG_FAINT);
  c.setCursor(8, SCREEN_H - 11);
  c.print("back=stop");
}

// ---------------------------------------------------------------- input

bool FilesScreen::key(uint8_t k) {
  if (!g) return false;
  if (g->job.kind != FJ_NONE) {                  // a job: only Back (stop)
    if (isBackKey(k)) jobEnd(FE_CANCEL, nullptr);
    return true;
  }
  if (_mode == CONFIRM || _mode == CONFIRM_BK) {
    if (k == 0x0D || k == 'y' || k == 'Y') {
      if (_mode == CONFIRM && g->cf_bk) _mode = CONFIRM_BK;
      else startDelete();
      return true;
    }
    if (isBackKey(k) || k == 'n' || k == 'N') _mode = LIST;
    return true;
  }
  switch (k) {
    case 0x0D: _armed = false; open(_sel); return true;
    case 's': case 'S': startSize(); return true;
    case 'd': case 'D': askDelete(); return true;
    case 'w': case 'W': startRemote(); return true;
    case 'f': case 'F': countFree(); return true;
    case 'r': case 'R': if (!g->listing) { g->reload = true; } return true;
  }
  if (isBackKey(k) && hasUp()) { goUp(); return true; }
  return false;                                  // i/k nav fallback; back at root = leave
}

bool FilesScreen::nav(NavEvent e) {
  if (!g) return false;
  if (g->job.kind != FJ_NONE) {
    if (e == NAV_BACK || e == NAV_LEFT) jobEnd(FE_CANCEL, nullptr);
    return true;
  }
  if (_mode == CONFIRM || _mode == CONFIRM_BK) {
    if (e == NAV_SELECT) return key(0x0D);
    if (e == NAV_BACK || e == NAV_LEFT) _mode = LIST;
    return true;
  }
  _armed = false;
  switch (e) {
    case NAV_UP:   if (_sel > 0) _sel--; return true;
    case NAV_DOWN: if (_sel < rows() - 1) _sel++; return true;
    case NAV_SELECT:
    case NAV_RIGHT: open(_sel); return true;
    case NAV_BACK:
    case NAV_LEFT:  if (hasUp()) { goUp(); return true; } return false;
    default: return false;
  }
}

bool FilesScreen::touch(const TouchEvent& e) {
  if (!g) return false;
  if (g->job.kind != FJ_NONE) {
    if (e.kind == TouchEvent::RELEASE && e.dx > 90 && abs(e.dy) < 60) jobEnd(FE_CANCEL, nullptr);
    return true;
  }
  if (_mode == CONFIRM || _mode == CONFIRM_BK) {
    if (e.kind == TouchEvent::TAP) {
      if (inRect(e.x, e.y, FC_OK_X, FC_BTN_Y, FC_BTN_W, FC_BTN_H)) return key(0x0D);
      if (inRect(e.x, e.y, FC_CAN_X, FC_BTN_Y, FC_BTN_W, FC_BTN_H)) _mode = LIST;
    }
    if (e.kind == TouchEvent::RELEASE && e.dx > 90 && abs(e.dy) < 60) _mode = LIST;
    return true;
  }
  if (e.kind == TouchEvent::RELEASE) {
    _dragged = false;
    _drag_acc = 0;
    if (e.dx > 90 && abs(e.dy) < 60 && hasUp()) { goUp(); return true; }   // swipe right = up
    return false;                                // at the top: swipe right leaves
  }
  if (g->listing) return true;
  const int nr = rows();
  if (e.kind == TouchEvent::DRAG) {
    _dragged = true;
    _armed = false;
    int maxTop = nr - FL_ROWS;
    if (maxTop < 0) maxTop = 0;
    if (_top > maxTop) _top = maxTop;
    _drag_acc += e.dy;
    // finger up (dy < 0) shows rows further down
    while (_drag_acc <= -FL_RH && _top < maxTop) { _top++; _drag_acc += FL_RH; }
    while (_drag_acc >= FL_RH && _top > 0)       { _top--; _drag_acc -= FL_RH; }
    if (_sel < _top) _sel = _top;
    if (_sel > _top + FL_ROWS - 1) _sel = _top + FL_ROWS - 1;
    if (_sel > nr - 1) _sel = nr > 0 ? nr - 1 : 0;
    return true;
  }
  if (e.kind != TouchEvent::TAP) return true;
  if (_dragged) { _dragged = false; _drag_acc = 0; return true; }   // a drag can end as a TAP
  _drag_acc = 0;
  if (e.y < FL_TOP || e.y >= FL_TOP + FL_ROWS * FL_RH) return true;
  const int row = _top + (e.y - FL_TOP) / FL_RH;
  if (row < 0 || row >= nr) return true;
  if (row != _sel || !_armed) { _sel = row; _armed = true; return true; }   // first tap: select
  _armed = false;
  open(row);                                     // second tap: open
  return true;
}
