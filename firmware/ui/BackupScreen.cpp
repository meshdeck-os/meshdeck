#include "AllScreens.h"
#include "../MyMesh.h"
#include "../AsyncSave.h"
#include <SPIFFS.h>
#include <SD.h>
#include <RTClib.h>
#include <helpers/TxtDataHelpers.h>
#include <string.h>

/*
 * Settings > Back up to SD card / Restore from SD card (roadmap #8).
 *
 * A backup is one folder, /meshdeck/backup/<YYYYMMDD-HHMM>/, holding plain
 * copies of the SPIFFS files below plus manifest.txt (date, MeshDeck version,
 * node name, and each file's size and CRC-32). The manifest is written last,
 * so a backup cut short has none and is shown as incomplete.
 *
 * Not copied: /wifi.cfg (the WiFi password), saved room logins and the
 * message history. The copies are NOT encrypted: they hold the private key
 * and channel keys, which the screens say plainly. Passphrase encryption is
 * a later step.
 *
 * Restore checks every file against the manifest, writes each one to
 * "<name>.tmp" on SPIFFS (DataStore::load* finish an interrupted swap), and only once all
 * of them are written and read back correctly swaps them in and restarts.
 * Backup files are only read or written by these two actions.
 */

#define BK_ROOT        "/meshdeck/backup"
#define BK_MANIFEST    "manifest.txt"
#define BK_SD_SETTINGS "/meshdeck/config.bin"   // SD mirror of the settings (SD_SETTINGS_FILE in UITask.cpp)
#define BK_MAN_MAX     1024                     // manifest size limit
#define BK_FREE_MARGIN 8192                     // SPIFFS head room kept free during a restore

struct BkItem {
  const char* spiffs;     // file on SPIFFS
  const char* sd;         // name inside the backup folder (FAT-friendly)
  const char* what;       // shown to the user
  bool clear_if_absent;   // restore: remove ours when the backup has none
};

// Restore swaps files in this order, so the identity goes last: if the power
// fails during the (milliseconds long) swap, the node keeps its old identity
// and the restore can simply be run again.
static const BkItem ITEMS[] = {
  { "/new_prefs",         "new_prefs",        "radio settings", false },
  { "/contacts3",         "contacts3",        "contacts",       true  },
  { "/channels2",         "channels2",        "channels",       true  },
  { "/meshdeck_set.bin",  "meshdeck_set.bin", "device settings", false },   // SETTINGS_FILE in UITask.cpp
  { WP_FILE,              "pins.csv",         "map pins",       false },
  // small per-feature settings files (missing ones are skipped). /wifi.cfg is
  // left out on purpose: it holds the WiFi password in plain text.
  { "/mute.cfg",          "mute.cfg",         "mutes and blocks", false },
  { "/lock.cfg",          "lock.cfg",         "lock screen",    false },
  { "/sos.cfg",           "sos.cfg",          "SOS options",    false },
  { "/dmretry.cfg",       "dmretry.cfg",      "DM retries",     false },
  { "/ctprefs.cfg",       "ctprefs.cfg",      "contact nicknames", false },
  { "/bluetooth.cfg",     "bluetooth.cfg",    "Bluetooth on/off", false },
  { "/coverage.cfg",      "coverage.cfg",     "coverage log",   false },
  { "/identity/_main.id", "identity.id",      "identity",       false },   // DataStore's identity file (keep last)
};
static const int N_ITEMS = sizeof(ITEMS) / sizeof(ITEMS[0]);
static const int ID_ITEM = N_ITEMS - 1;

static_assert(sizeof(ITEMS) / sizeof(ITEMS[0]) == BackupScreen::MAX_FILES, "MAX_FILES must match ITEMS");

// ---------------------------------------------------------------- helpers

// Standard CRC-32 (the zlib / zip one), so a PC can check the files too.
static uint32_t crc32Add(uint32_t crc, const uint8_t* p, size_t n) {
  crc = ~crc;
  while (n--) {
    crc ^= *p++;
    for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return ~crc;
}

static uint8_t s_buf[512];

// Copy in -> out (either may be NULL for "just read"), returning size and CRC.
static bool copyStream(File& in, File* out, uint32_t& size, uint32_t& crc) {
  size = 0;
  crc = 0;
  for (;;) {
    int n = in.read(s_buf, sizeof(s_buf));
    if (n < 0) return false;
    if (n == 0) break;
    if (out && out->write(s_buf, n) != (size_t)n) return false;
    crc = crc32Add(crc, s_buf, n);
    size += n;
  }
  return true;
}

static bool fileCrc(fs::FS& fs, const char* path, uint32_t& size, uint32_t& crc) {
  File f = fs.open(path, FILE_READ);
  if (!f || f.isDirectory()) { if (f) f.close(); return false; }
  bool ok = copyStream(f, nullptr, size, crc);
  f.close();
  return ok;
}

static int itemBySdName(const char* name) {
  for (int i = 0; i < N_ITEMS; i++) if (strcmp(ITEMS[i].sd, name) == 0) return i;
  return -1;
}

static void tmpName(char* out, size_t n, const char* path) { snprintf(out, n, "%s.tmp", path); }

static void sdPath(char* out, size_t n, const char* dir, const char* file) {
  if (file) snprintf(out, n, BK_ROOT "/%s/%s", dir, file);
  else      snprintf(out, n, BK_ROOT "/%s", dir);
}

// Newest first: dated folders (YYYYMMDD-HHMM) by name descending, then any others.
static bool newerThan(const char* a, const char* b) {
  bool da = a[0] >= '0' && a[0] <= '9', db = b[0] >= '0' && b[0] <= '9';
  if (da != db) return da;
  return strcmp(a, b) > 0;
}

static const char* baseName(const char* p) {
  const char* s = strrchr(p, '/');
  return s ? s + 1 : p;
}

// Copy a value, keeping printable ASCII only.
static void copyValue(char* out, size_t n, const char* v, size_t vlen) {
  size_t j = 0;
  for (size_t i = 0; i < vlen && j + 1 < n; i++) {
    char ch = v[i];
    out[j++] = (ch >= 32 && ch < 127) ? ch : '?';
  }
  out[j] = 0;
}

static void fmtSize(char* out, size_t n, uint32_t sz) {
  if (sz < 10000) snprintf(out, n, "%u B", (unsigned)sz);
  else snprintf(out, n, "%u KB", (unsigned)((sz + 512) / 1024));
}

// Read manifest.txt into buf (NUL terminated). Returns length, -1 if missing.
static int readManifest(const char* dir, char* buf, size_t cap) {
  char path[80];
  sdPath(path, sizeof(path), dir, BK_MANIFEST);
  File f = SD.open(path, FILE_READ);
  if (!f) return -1;
  int n = 0;
  while ((size_t)n < cap - 1) {
    int r = f.read((uint8_t*)buf + n, cap - 1 - n);
    if (r <= 0) break;
    n += r;
  }
  f.close();
  buf[n] = 0;
  return n;
}

// Walk "key=value" lines; calls fn for each. Lines starting with # are skipped.
template <typename F>
static void eachLine(const char* buf, F fn) {
  const char* p = buf;
  while (*p) {
    const char* e = strchr(p, '\n');
    size_t len = e ? (size_t)(e - p) : strlen(p);
    size_t l = len;
    if (l && p[l - 1] == '\r') l--;
    const char* eq = (const char*)memchr(p, '=', l);
    if (p[0] != '#' && eq) fn(p, (size_t)(eq - p), eq + 1, l - (size_t)(eq - p) - 1);
    p += len;
    if (*p == '\n') p++;
  }
}

static bool keyIs(const char* k, size_t kl, const char* want) {
  return strlen(want) == kl && strncmp(k, want, kl) == 0;
}

// ---------------------------------------------------------------- screen

#define BK_ROW_H  18
#define BK_TOP    (STATUS_H + 6)
#define BK_VIS    ((SCREEN_H - BK_TOP - 30) / BK_ROW_H)
#define BTN_Y     196
#define BTN_H     24
#define BTN_W     136
#define BTN_OK_X  16
#define BTN_CAN_X (SCREEN_W - 16 - BTN_W)

static bool isBackKey(uint8_t k) { return k == 0x1B || k == 0x08 || k == 0x7F || k == '`'; }

void BackupScreen::enter() {
  _btn = 0;
  _nres = 0;
  _err[0] = 0;
  if (_restore) {
    _mode = LIST;
    loadList();
  } else {
    _mode = ASK;
  }
}

void BackupScreen::busy(const char* msg) {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar(_restore ? "Restore from SD" : "Back up to SD");
  c.setTextSize(1);
  c.setTextColor(C_YELLOW);
  c.setCursor((SCREEN_W - (int)strlen(msg) * 6) / 2, 110);
  c.print(msg);
  ui.hw.push();
}

void BackupScreen::addRes(const char* fmt, ...) {
  if (_nres >= RES_MAX) return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(_res[_nres], sizeof(_res[0]), fmt, ap);
  va_end(ap);
  _nres++;
}

// ---------------------------------------------------------------- backup

// Returns nullptr on success, else a short reason (also in _err).
const char* BackupScreen::doBackup() {
  _nres = 0;
  AsyncSave::flush();   // contacts/history saves still being written in the background
  if (!ui.hw.sdBegin()) { ui.hw.sdEnd(); return "No SD card found"; }

  SD.mkdir("/meshdeck");
  SD.mkdir(BK_ROOT);

  // folder name from the local date and time; numbered if the clock isn't set
  char dir[24] = "";
  char path[80];
  const bool clock_ok = ui.epochNow() >= 1000000000;
  char date[24];
  if (clock_ok) {
    DateTime dt(ui.localEpoch());
    snprintf(date, sizeof(date), "%04d-%02d-%02d %02d:%02d", dt.year(), dt.month(), dt.day(), dt.hour(), dt.minute());
    for (int i = 1; i <= 9; i++) {
      if (i == 1) snprintf(dir, sizeof(dir), "%04d%02d%02d-%02d%02d", dt.year(), dt.month(), dt.day(), dt.hour(), dt.minute());
      else snprintf(dir, sizeof(dir), "%04d%02d%02d-%02d%02d-%d", dt.year(), dt.month(), dt.day(), dt.hour(), dt.minute(), i);
      sdPath(path, sizeof(path), dir, nullptr);
      if (!SD.exists(path)) break;
      dir[0] = 0;
    }
  } else {
    snprintf(date, sizeof(date), "unknown (clock not set)");
    for (int i = 1; i <= 99; i++) {
      snprintf(dir, sizeof(dir), "noclock-%02d", i);
      sdPath(path, sizeof(path), dir, nullptr);
      if (!SD.exists(path)) break;
      dir[0] = 0;
    }
  }
  if (!dir[0]) { ui.hw.sdEnd(); return "Too many backups this minute"; }
  sdPath(path, sizeof(path), dir, nullptr);
  if (!SD.mkdir(path)) { ui.hw.sdEnd(); return "Can't create the folder on SD"; }
  snprintf(_folder, sizeof(_folder), "%s", dir);

  char* man = (char*)malloc(BK_MAN_MAX);
  if (!man) { SD.rmdir(path); ui.hw.sdEnd(); return "Out of memory"; }

  // manifest header
  char node[33] = "";
  if (ui.prefs) copyValue(node, sizeof(node), ui.prefs->node_name, strnlen(ui.prefs->node_name, sizeof(ui.prefs->node_name)));
  char pk[17] = "";
  if (ui.mesh) mesh::Utils::toHex(pk, ui.mesh->self_id.pub_key, 8);
  int ml = snprintf(man, BK_MAN_MAX,
      "# MeshDeck backup. It holds this node's PRIVATE KEY and channel keys:\n"
      "# anyone with these files can impersonate the node. Keep them safe.\n"
      "# Not included: /wifi.cfg (WiFi password), room logins, messages.\n"
      "format=1\ndate=%s\nversion=%s\nnode=%s\npubkey=%s\n",
      date, MESHDECK_VERSION, node, pk);

  const char* err = nullptr;
  bool wrote[N_ITEMS] = {};
  int nfiles = 0;
  for (int i = 0; i < N_ITEMS && !err; i++) {
    const BkItem& it = ITEMS[i];
    if (!SPIFFS.exists(it.spiffs)) {
      if (i == ID_ITEM) err = "No identity file to back up";
      continue;                                   // e.g. no pins yet
    }
    File in = SPIFFS.open(it.spiffs, FILE_READ);
    if (!in) { err = "Can't read flash"; break; }
    sdPath(path, sizeof(path), dir, it.sd);
    File out = SD.open(path, FILE_WRITE);
    if (!out) { in.close(); err = "Can't write to SD"; break; }
    wrote[i] = true;
    uint32_t sz = 0, crc = 0;
    bool ok = copyStream(in, &out, sz, crc);
    in.close();
    out.close();
    uint32_t sz2 = 0, crc2 = 0;                   // read it back from the card
    if (!ok || !fileCrc(SD, path, sz2, crc2) || sz2 != sz || crc2 != crc) { err = "SD write failed - card full?"; break; }
    if (ml < BK_MAN_MAX)
      ml += snprintf(man + ml, BK_MAN_MAX - ml, "file=%s,%u,%08x\n", it.sd, (unsigned)sz, (unsigned)crc);
    char s[12];
    fmtSize(s, sizeof(s), sz);
    addRes("%-15s %8s", it.what, s);
    nfiles++;
  }

  if (!err) {
    if (ml < BK_MAN_MAX) ml += snprintf(man + ml, BK_MAN_MAX - ml, "end=%d\n", nfiles);
    if (ml >= BK_MAN_MAX) err = "Manifest too long";
  }
  if (!err) {
    sdPath(path, sizeof(path), dir, BK_MANIFEST);
    File mf = SD.open(path, FILE_WRITE);
    bool ok = mf && mf.write((const uint8_t*)man, ml) == (size_t)ml;
    if (mf) mf.close();
    if (!ok) { SD.remove(path); err = "SD write failed - card full?"; }
  }
  free(man);

  if (err) {
    // clean up this action's own half-written folder
    for (int i = 0; i < N_ITEMS; i++) {
      if (!wrote[i]) continue;
      sdPath(path, sizeof(path), dir, ITEMS[i].sd);
      SD.remove(path);
    }
    sdPath(path, sizeof(path), dir, nullptr);
    SD.rmdir(path);
    _nres = 0;
  }
  ui.hw.sdEnd();
  if (!err) ui.termLog(C_TERM_SYS, "backup: %d files to " BK_ROOT "/%s", nfiles, dir);
  else ui.termLog(C_TERM_ERR, "backup failed: %s", err);
  return err;
}

// ---------------------------------------------------------------- restore list

void BackupScreen::loadList() {
  _n = 0; _sel = 0; _top = 0;
  _list_msg = nullptr;
  if (!ui.hw.sdBegin()) { ui.hw.sdEnd(); _list_msg = "No SD card found"; return; }

  // pass 1: folder names, keeping the newest MAX_BK
  File root = SD.open(BK_ROOT);
  if (root && root.isDirectory()) {
    File f = root.openNextFile();
    while (f) {
      if (f.isDirectory()) {
        const char* nm = baseName(f.name());
        if (nm[0] && nm[0] != '.' && strlen(nm) < sizeof(_e[0].dir)) {
          int slot = -1;
          if (_n < MAX_BK) slot = _n++;
          else {                                   // full: replace the oldest if this one is newer
            int old = 0;
            for (int i = 1; i < _n; i++) if (newerThan(_e[old].dir, _e[i].dir)) old = i;
            if (newerThan(nm, _e[old].dir)) slot = old;
          }
          if (slot >= 0) {
            memset(&_e[slot], 0, sizeof(_e[slot]));
            strcpy(_e[slot].dir, nm);
          }
        }
      }
      f.close();
      f = root.openNextFile();
    }
  }
  if (root) root.close();

  // pass 2: date and node name from each manifest
  char* man = (char*)malloc(BK_MAN_MAX);
  for (int i = 0; i < _n; i++) {
    Entry& e = _e[i];
    snprintf(e.date, sizeof(e.date), "%s", e.dir);
    e.complete = false;
    if (!man || readManifest(e.dir, man, BK_MAN_MAX) < 0) continue;
    bool fmt = false, end = false;
    eachLine(man, [&](const char* k, size_t kl, const char* v, size_t vl) {
      if (keyIs(k, kl, "format")) fmt = vl == 1 && v[0] == '1';
      else if (keyIs(k, kl, "date")) copyValue(e.date, sizeof(e.date), v, vl);
      else if (keyIs(k, kl, "node")) copyValue(e.node, sizeof(e.node), v, vl);
      else if (keyIs(k, kl, "end")) end = true;
    });
    e.complete = fmt && end;
  }
  free(man);
  ui.hw.sdEnd();

  // newest first (insertion sort, at most MAX_BK entries)
  for (int i = 1; i < _n; i++) {
    Entry t = _e[i];
    int j = i - 1;
    while (j >= 0 && newerThan(t.dir, _e[j].dir)) { _e[j + 1] = _e[j]; j--; }
    _e[j + 1] = t;
  }
  if (_n == 0) _list_msg = "No backups on this SD card";
}

// ---------------------------------------------------------------- restore detail

// Read the manifest of _e[idx] and check every file against it.
void BackupScreen::openDetail(int idx) {
  _cur = idx;
  _nfiles = 0;
  _ok = false;
  _err[0] = 0;
  _ver[0] = 0;
  _pk[0] = 0;
  _mode = DETAIL;
  const Entry& e = _e[idx];

  if (!ui.hw.sdBegin()) { ui.hw.sdEnd(); snprintf(_err, sizeof(_err), "No SD card found"); return; }
  char* man = (char*)malloc(BK_MAN_MAX);
  if (!man) { ui.hw.sdEnd(); snprintf(_err, sizeof(_err), "Out of memory"); return; }
  if (readManifest(e.dir, man, BK_MAN_MAX) < 0) {
    free(man);
    ui.hw.sdEnd();
    snprintf(_err, sizeof(_err), "Incomplete: no manifest.txt");
    return;
  }

  bool fmt = false, end = false, unknown = false;
  int end_n = -1;
  eachLine(man, [&](const char* k, size_t kl, const char* v, size_t vl) {
    if (keyIs(k, kl, "format")) fmt = vl == 1 && v[0] == '1';
    else if (keyIs(k, kl, "version")) copyValue(_ver, sizeof(_ver), v, vl);
    else if (keyIs(k, kl, "pubkey")) copyValue(_pk, sizeof(_pk), v, vl);
    else if (keyIs(k, kl, "end")) {
      char num[8];
      copyValue(num, sizeof(num), v, vl);
      end = true;
      end_n = atoi(num);
    }
    else if (keyIs(k, kl, "file")) {
      // file=<name>,<size>,<crc hex>
      char line[48];
      copyValue(line, sizeof(line), v, vl);
      char* c1 = strchr(line, ',');
      char* c2 = c1 ? strchr(c1 + 1, ',') : nullptr;
      if (!c1 || !c2) { unknown = true; return; }
      *c1 = 0; *c2 = 0;
      int item = itemBySdName(line);
      if (item < 0 || _nfiles >= MAX_FILES) { unknown = true; return; }
      for (int j = 0; j < _nfiles; j++) if (_f[j].item == item) { unknown = true; return; }
      FileChk& fc = _f[_nfiles++];
      fc.item = (int8_t)item;
      fc.size = strtoul(c1 + 1, nullptr, 10);
      fc.crc = strtoul(c2 + 1, nullptr, 16);
      fc.st = FS_OK;
    }
  });
  free(man);

  // check each listed file on the card
  bool has_id = false, all_ok = true;
  char path[80];
  for (int j = 0; j < _nfiles; j++) {
    FileChk& fc = _f[j];
    if (fc.item == ID_ITEM) has_id = true;
    sdPath(path, sizeof(path), e.dir, ITEMS[fc.item].sd);
    uint32_t sz = 0, crc = 0;
    if (!SD.exists(path) || !fileCrc(SD, path, sz, crc)) fc.st = FS_MISSING;
    else if (sz != fc.size) fc.st = FS_SIZE;
    else if (crc != fc.crc) fc.st = FS_CRC;
    if (fc.st != FS_OK) all_ok = false;
  }
  ui.hw.sdEnd();

  if (!fmt) snprintf(_err, sizeof(_err), "Unknown backup format");
  else if (!end || end_n != _nfiles) snprintf(_err, sizeof(_err), "Incomplete: manifest cut short");
  else if (unknown) snprintf(_err, sizeof(_err), "Manifest lists an unknown file");
  else if (!has_id) snprintf(_err, sizeof(_err), "No identity file in this backup");
  else if (!all_ok) snprintf(_err, sizeof(_err), "Damaged: a file is missing or changed");
  else _ok = true;
}

// ---------------------------------------------------------------- restore

// Only returns on failure (with the reason); on success the T-Deck restarts.
const char* BackupScreen::doRestore() {
  if (!_ok || _cur < 0 || _cur >= _n) return "Nothing to restore";
  const Entry& e = _e[_cur];
  if (!ui.hw.sdBegin()) { ui.hw.sdEnd(); return "No SD card found"; }

  uint32_t need = BK_FREE_MARGIN;
  for (int j = 0; j < _nfiles; j++) need += _f[j].size;
  size_t total = SPIFFS.totalBytes(), used = SPIFFS.usedBytes();
  if (used >= total || total - used < need) { ui.hw.sdEnd(); return "Not enough free flash"; }

  // Background saves use the same "<name>.tmp" files and must not undo the
  // restore before the restart: stop them (released again if this fails).
  AsyncSave::hold();

  // 1. copy every file to "<name>.tmp" and read it back. Nothing live changes yet.
  char path[80], tmp[40];
  const char* err = nullptr;
  int done = 0;
  for (; done < _nfiles && !err; done++) {
    const FileChk& fc = _f[done];
    const BkItem& it = ITEMS[fc.item];
    sdPath(path, sizeof(path), e.dir, it.sd);
    tmpName(tmp, sizeof(tmp), it.spiffs);
    File in = SD.open(path, FILE_READ);
    if (!in) { err = "Can't read the backup"; break; }
    File out = SPIFFS.open(tmp, FILE_WRITE);
    if (!out) { in.close(); err = "Can't write to flash"; break; }
    uint32_t sz = 0, crc = 0;
    bool ok = copyStream(in, &out, sz, crc);
    in.close();
    out.close();
    uint32_t sz2 = 0, crc2 = 0;
    if (!ok || sz != fc.size || crc != fc.crc) err = "Backup file changed - not restored";
    else if (!fileCrc(SPIFFS, tmp, sz2, crc2) || sz2 != sz || crc2 != crc) err = "Flash write failed";
  }
  if (err) {
    for (int j = 0; j < done; j++) {      // includes the one that failed
      tmpName(tmp, sizeof(tmp), ITEMS[_f[j].item].spiffs);
      SPIFFS.remove(tmp);
    }
    ui.hw.sdEnd();
    AsyncSave::release();
    ui.termLog(C_TERM_ERR, "restore failed: %s (nothing changed)", err);
    return err;
  }

  // 2. keep the SD mirrors of the settings and pins in step, so a boot that
  //    falls back to them gets the restored copies too.
  for (int j = 0; j < _nfiles; j++) {
    const BkItem& it = ITEMS[_f[j].item];
    const char* mirror = strcmp(it.spiffs, WP_FILE) == 0 ? WP_SD_FILE
                       : strcmp(it.sd, "meshdeck_set.bin") == 0 ? BK_SD_SETTINGS : nullptr;
    if (!mirror) continue;
    sdPath(path, sizeof(path), e.dir, it.sd);
    File in = SD.open(path, FILE_READ);
    File out = in ? SD.open(mirror, FILE_WRITE) : File();
    uint32_t sz, crc;
    if (in && out) copyStream(in, &out, sz, crc);
    if (out) out.close();
    if (in) in.close();
  }
  ui.hw.sdEnd();

  // 3. swap in (identity last, see ITEMS), and drop contacts/channels the backup didn't have
  for (int i = 0; i < N_ITEMS; i++) {
    bool listed = false;
    for (int j = 0; j < _nfiles; j++) if (_f[j].item == i) listed = true;
    if (!listed) {
      if (ITEMS[i].clear_if_absent) SPIFFS.remove(ITEMS[i].spiffs);
      continue;
    }
    tmpName(tmp, sizeof(tmp), ITEMS[i].spiffs);
    SPIFFS.remove(ITEMS[i].spiffs);      // SPIFFS rename won't replace a file
    SPIFFS.rename(tmp, ITEMS[i].spiffs); // if this fails, DataStore finishes it at boot
  }

  ui.termLog(C_TERM_SYS, "restore: %d files from " BK_ROOT "/%s, restarting", _nfiles, e.dir);
  busy("Restored. Restarting...");
  delay(1500);
  ESP.restart();
  return nullptr;
}

// ---------------------------------------------------------------- drawing

void BackupScreen::drawButtons(const char* ok, uint16_t ok_col) {
  GFXcanvas16& c = ui.cv();
  bool on_ok = _btn == 0;
  if (on_ok) c.fillRoundRect(BTN_OK_X, BTN_Y, BTN_W, BTN_H, 5, ok_col);
  else c.drawRoundRect(BTN_OK_X, BTN_Y, BTN_W, BTN_H, 5, ok_col);
  c.setTextColor(on_ok ? C_BG : ok_col);
  c.setCursor(BTN_OK_X + (BTN_W - (int)strlen(ok) * 6) / 2, BTN_Y + 8);
  c.print(ok);
  if (!on_ok) c.fillRoundRect(BTN_CAN_X, BTN_Y, BTN_W, BTN_H, 5, C_FG_DIM);
  else c.drawRoundRect(BTN_CAN_X, BTN_Y, BTN_W, BTN_H, 5, C_FG_DIM);
  c.setTextColor(on_ok ? C_FG_DIM : C_BG);
  c.setCursor(BTN_CAN_X + (BTN_W - 6 * 6) / 2, BTN_Y + 8);
  c.print("Cancel");
}

void BackupScreen::hint(const char* h) {
  GFXcanvas16& c = ui.cv();
  c.setTextSize(1);
  c.setTextColor(C_FG_FAINT);
  c.setCursor(6, SCREEN_H - 11);
  c.print(h);
}

void BackupScreen::draw() {
  GFXcanvas16& c = ui.cv();
  c.fillScreen(C_BG);
  ui.drawStatusBar(_restore ? "Restore from SD" : "Back up to SD");
  c.setTextSize(1);
  const int W = SCREEN_W - 20;

  switch (_mode) {
    case ASK: {
      int y = STATUS_H + 8;
      c.setTextSize(2);
      c.setTextColor(C_FG);
      c.setCursor(10, y);
      c.print("Back up to SD card");
      y += 24;
      y += drawRichText(c, 10, y, W,
          "Saves identity, contacts, channels, radio settings, MeshDeck settings, "
          "map pins, mutes/blocks, lock, SOS and other options to a new folder in "
          "/meshdeck/backup/. Not the WiFi password.", C_FG_DIM, 1) + 6;
      y += drawRichText(c, 10, y, W,
          "This file contains your private key and channel keys. Anyone with the "
          "SD card can impersonate this node.", C_YELLOW, 1) + 6;
      drawRichText(c, 10, y, W,
          "Not saved: WiFi password, room logins, messages. There is no "
          "passphrase yet, so keep the card safe.", C_FG_FAINT, 1);
      drawButtons("Back up", C_GREEN);
      hint("L/R=choose  enter=ok  back=cancel");
      break;
    }

    case DONE: {
      int y = STATUS_H + 8;
      if (_err[0]) {
        c.setTextSize(2);
        c.setTextColor(C_RED);
        c.setCursor(10, y);
        c.print("Backup failed");
        y += 26;
        drawRichText(c, 10, y, W, _err, C_FG, 1);
        y += 20;
        drawRichText(c, 10, y, W, "Nothing was saved. Check the card and try again.", C_FG_DIM, 1);
      } else {
        c.setTextSize(2);
        c.setTextColor(C_GREEN);
        c.setCursor(10, y);
        c.print("Backup saved");
        y += 24;
        c.setTextSize(1);
        c.setTextColor(C_FG);
        c.setCursor(10, y);
        c.printf(BK_ROOT "/%s/", _folder);
        y += 14;
        c.setTextColor(C_FG_DIM);
        for (int i = 0; i < _nres; i++, y += 11) {
          c.setCursor(16, y);
          c.print(_res[i]);
        }
        y += 6;
        drawRichText(c, 10, y, W,
            "It holds your private key and channel keys: keep the card safe.", C_YELLOW, 1);
      }
      hint("enter/back=done");
      break;
    }

    case LIST: {
      if (_list_msg) {
        c.setTextColor(_n ? C_FG_DIM : C_YELLOW);
        c.setCursor((SCREEN_W - (int)strlen(_list_msg) * 6) / 2, 100);
        c.print(_list_msg);
        c.setTextColor(C_FG_FAINT);
        const char* sub = "Use Settings > Back up to SD card first";
        if (strcmp(_list_msg, "No SD card found") == 0) sub = "Insert the card and open this again";
        c.setCursor((SCREEN_W - (int)strlen(sub) * 6) / 2, 116);
        c.print(sub);
        hint("back");
        break;
      }
      if (_sel < _top) _top = _sel;
      if (_sel >= _top + BK_VIS) _top = _sel - BK_VIS + 1;
      for (int r = _top; r < _n && r < _top + BK_VIS; r++) {
        const Entry& e = _e[r];
        int y = BK_TOP + (r - _top) * BK_ROW_H;
        bool sel = r == _sel;
        if (sel) c.fillRoundRect(2, y - 1, SCREEN_W - 4, BK_ROW_H - 1, 4, C_BG_RAISED);
        char d[17], nm[24];
        ellipsize(d, sizeof(d), e.date);
        c.setTextColor(sel ? C_FG : C_FG_DIM);
        c.setCursor(8, y + 4);
        c.print(d);
        if (e.complete) {
          ellipsize(nm, 24, e.node[0] ? e.node : "(no name)");
          c.setTextColor(sel ? C_ACCENT : C_FG_FAINT);
          c.setCursor(112, y + 4);
          c.print(nm);
        } else {
          c.setTextColor(C_RED);
          c.setCursor(112, y + 4);
          c.print("incomplete");
        }
      }
      c.setTextColor(C_FG_FAINT);
      c.setCursor(6, SCREEN_H - 24);
      c.printf("%d backup%s in " BK_ROOT, _n, _n == 1 ? "" : "s");
      hint("up/down  enter=open  back");
      break;
    }

    case DETAIL: {
      const Entry& e = _e[_cur];
      int y = STATUS_H + 6;
      char d[24], nm[34];
      ellipsize(d, sizeof(d), e.date);
      c.setTextColor(C_FG);
      c.setCursor(10, y);
      c.printf("Backup %s", d);
      y += 12;
      ellipsize(nm, 28, e.node[0] ? e.node : "(no name)");
      c.setTextColor(C_ACCENT);
      c.setCursor(10, y);
      c.print(nm);
      if (_ver[0]) {
        char v[20];
        snprintf(v, sizeof(v), "v%s", _ver);
        c.setTextColor(C_FG_FAINT);
        c.setCursor(SCREEN_W - 10 - (int)strlen(v) * 6, y);
        c.print(v);
      }
      y += 12;
      if (_pk[0] && ui.mesh) {
        char mine[17];
        mesh::Utils::toHex(mine, ui.mesh->self_id.pub_key, 8);
        bool same = strncasecmp(mine, _pk, 16) == 0;
        char pk8[9];
        snprintf(pk8, sizeof(pk8), "%s", _pk);
        c.setTextColor(same ? C_FG_DIM : C_YELLOW);
        c.setCursor(10, y);
        c.printf("ID %s  %s", pk8, same ? "(this node)" : "(a different identity)");
      }
      y += 16;
      for (int j = 0; j < _nfiles; j++, y += 11) {
        const FileChk& fc = _f[j];
        char s[12];
        fmtSize(s, sizeof(s), fc.size);
        static const char* const ST[] = { "ok", "missing", "size differs", "damaged" };
        c.setTextColor(fc.st == FS_OK ? C_FG_DIM : C_RED);
        c.setCursor(16, y);
        c.printf("%-15s %8s  %s", ITEMS[fc.item].what, s, ST[fc.st]);
      }
      y += 6;
      if (_ok) {
        drawRichText(c, 10, y, W, "All files check out.", C_GREEN, 1);
        hint("enter=restore...  back");
      } else {
        drawRichText(c, 10, y, W, _err[0] ? _err : "Can't restore this backup", C_RED, 1);
        hint("back");
      }
      break;
    }

    case CONFIRM1:
    case CONFIRM2: {
      const Entry& e = _e[_cur];
      int y = STATUS_H + 8;
      c.setTextSize(2);
      c.setTextColor(C_RED);
      c.setCursor(10, y);
      c.print(_mode == CONFIRM1 ? "Restore this backup?" : "Are you sure?");
      y += 26;
      char msg[160];
      if (_mode == CONFIRM1) {
        char nm[24];
        ellipsize(nm, sizeof(nm), e.node[0] ? e.node : "no name");
        snprintf(msg, sizeof(msg),
                 "This replaces this node's identity, contacts and channels with the "
                 "backup from %s (%s).", e.date, nm);
        y += drawRichText(c, 10, y, W, msg, C_FG, 1) + 6;
        drawRichText(c, 10, y, W,
            "Its radio settings, MeshDeck settings, map pins and options (mutes, lock, SOS...) are restored too.", C_FG_DIM, 1);
        drawButtons("Restore", C_RED);
      } else {
        y += drawRichText(c, 10, y, W,
            "The current identity is gone for good unless you backed it up. "
            "Messages already on this T-Deck stay.", C_FG, 1) + 6;
        drawRichText(c, 10, y, W, "The T-Deck restarts when the restore is done.", C_FG_DIM, 1);
        drawButtons("Restore + restart", C_RED);
      }
      if (_err[0]) {
        c.setTextColor(C_RED);
        c.setCursor(10, BTN_Y - 14);
        c.print(_err);
      }
      hint("L/R=choose  enter=ok  back=cancel");
      break;
    }
  }
}

// ---------------------------------------------------------------- input

void BackupScreen::activate() {
  const Mode was = _mode;
  switch (_mode) {
    case ASK:
      if (_btn != 0) { ui.back(); return; }
      busy("Backing up...");
      {
        const char* err = doBackup();
        snprintf(_err, sizeof(_err), "%s", err ? err : "");
      }
      _mode = DONE;
      break;
    case DONE:
      ui.back();
      return;
    case LIST:
      if (_n > 0 && _sel < _n) {
        busy("Checking backup...");
        openDetail(_sel);
      }
      break;
    case DETAIL:
      if (_ok) { _mode = CONFIRM1; _btn = 1; _err[0] = 0; }   // Cancel is highlighted first
      break;
    case CONFIRM1:
      if (_btn != 0) { _mode = DETAIL; break; }
      if (millis() - _shown_ms < CONFIRM_GAP_MS) return;      // double tap / key repeat
      _mode = CONFIRM2;
      _btn = 1;
      break;
    case CONFIRM2: {
      if (_btn != 0) { _mode = DETAIL; break; }
      if (millis() - _shown_ms < CONFIRM_GAP_MS) return;
      busy("Restoring...");
      const char* err = doRestore();          // only returns on failure
      snprintf(_err, sizeof(_err), "%s", err ? err : "Restore failed");
      _btn = 1;                               // nothing changed; Cancel goes back
      break;
    }
  }
  if (_mode != was) _shown_ms = millis();
  ui.requestDraw();
}

bool BackupScreen::cancel() {
  switch (_mode) {
    case DETAIL:   _mode = LIST; ui.requestDraw(); return true;
    case CONFIRM1:
    case CONFIRM2: _mode = DETAIL; ui.requestDraw(); return true;
    default:       return false;                // leave the screen
  }
}

bool BackupScreen::nav(NavEvent e) {
  switch (e) {
    case NAV_SELECT: activate(); return true;
    case NAV_BACK:   return cancel();
    case NAV_UP: case NAV_DOWN:
      if (_mode == LIST) {
        if (e == NAV_UP && _sel > 0) _sel--;
        if (e == NAV_DOWN && _sel < _n - 1) _sel++;
        return true;
      }
      if (_mode == ASK || _mode == CONFIRM1 || _mode == CONFIRM2) { _btn ^= 1; return true; }
      return true;
    case NAV_LEFT: case NAV_RIGHT:
      if (_mode == ASK || _mode == CONFIRM1 || _mode == CONFIRM2) _btn = e == NAV_LEFT ? 0 : 1;
      return true;
    default: return false;
  }
}

bool BackupScreen::key(uint8_t k) {
  if (k == 0x0D) { activate(); return true; }
  if (isBackKey(k)) return cancel();            // false = global back leaves the screen
  return false;                                 // i/k/j/l/space fall back to nav
}

bool BackupScreen::touch(const TouchEvent& e) {
  // drag scrolls the restore list (no other step has one)
  if (_mode == LIST && _ts.touch(e, _top, _sel, _n, BK_VIS, BK_ROW_H)) return true;
  if (e.kind != TouchEvent::TAP) return false;
  if (_mode == ASK || _mode == CONFIRM1 || _mode == CONFIRM2) {
    if (e.y < BTN_Y || e.y >= BTN_Y + BTN_H) return false;
    if (e.x >= BTN_OK_X && e.x < BTN_OK_X + BTN_W) { _btn = 0; activate(); return true; }
    if (e.x >= BTN_CAN_X && e.x < BTN_CAN_X + BTN_W) { _btn = 1; activate(); return true; }
    return false;
  }
  if (_mode == LIST && _n > 0 && e.y >= BK_TOP && e.y < BK_TOP + BK_VIS * BK_ROW_H) {
    int r = _top + (e.y - BK_TOP) / BK_ROW_H;
    if (r < 0 || r >= _n) return false;
    _sel = r;
    activate();
    return true;
  }
  if (_mode == DONE || _mode == DETAIL) { activate(); return true; }
  return false;
}
