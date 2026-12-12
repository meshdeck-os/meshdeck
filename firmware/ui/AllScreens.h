#pragma once
/*
 * All MeshDeck screen classes.
 */
#include "UITask.h"
#include "MapOverlay.h"
#include "TouchScroll.h"
#include "QuickReplies.h"
#include <helpers/ContactInfo.h>

// ---------------------------------------------------------------- Home

class HomeScreen : public Screen {
public:
  HomeScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
private:
  void startEdit(int grab);
  void endEdit();
  void clampSel();
  // The app list, Home order and on-Home flags live in HomeScreen.cpp and are
  // shared with AppsScreen (#10, #28).
  int  _sel = 0;                // favourite slot; -1 = APPS button, -2 = EDIT button
  bool _edit = false;           // menu-edit mode
  int  _grab = -1;              // slot being moved in edit mode, -1 = none
  bool _drag = false;           // moving by touch (long-press + drag)
};

// "All apps": every app, always reachable, and where apps are added to or
// removed from Home (#28).
class AppsScreen : public Screen {
public:
  AppsScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
private:
  void toggle(int row);
  void scrollTo(int row);
  int _sel = 0;                 // row in the alphabetical list
  int _top = 0;                 // first visible row
  int _drag_acc = 0;            // touch-scroll remainder (px)
};

// ---------------------------------------------------------------- Chat

class ChatScreen : public Screen {
public:
  ChatScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void leave() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
  void tick1s() override;         // "Waiting 12s" counts up while a DM waits
private:
  // Open at the first unread message: "N new" divider + jump-to-newest pill
  void beginThreadView();         // after choosing a thread: divider, scroll, markRead
  void syncTracking();            // account for messages added since the last look
  void settleRead();              // on leaving: only never-seen arrivals stay unread
  void jumpNewest();
  int  newestHeight(DeckThread* t, int n);      // px of the newest n bubbles + gaps
  int  incomingInNewest(DeckThread* t, int n);  // received (not sent) among newest n
  DeckThread* _trk = nullptr;     // thread the counters below belong to
  uint16_t _trk_head = 0;         // its ring head when last synced
  bool _viewing = false;          // a thread view is active (cleared in leave())
  int  _div_k = 0;                // divider above the _div_k-th newest msg (0 = none)
  int  _new_n = 0;                // number shown on the divider
  int  _unseen = 0;               // newest msgs not yet fully on screen
  int  _ack_unseen = 0;           // _unseen as of the user's last key/nav/touch
  bool _pill_on = false;          // jump pill drawn this frame (for taps)
  int16_t _pill_x0 = 0, _pill_y0 = 0, _pill_x1 = 0, _pill_y1 = 0;

  void sendCompose();
  void sendCanned(int i);
  void switchTab(int dir);
  DeckThread* cur();
  void drawAddShareDialog();
  bool tryOfferContactShare(const char* text);
  bool tryOfferChannelShare(const char* text);
  bool confirmAddShare();

  // Long-press actions menu + contact share picker
  void openActions();
  void closeOverlays();
  void drawActionsMenu();
  void runAction(int which);
  void clearCompose();          // wipe the typed line (Shift+$ or actions menu)
  void openContactPicker();
  void rebuildContactPicker();
  void drawContactPicker();
  bool shareContactAt(int picker_i);
  bool shareCurrentChannel();

  int _tab = 0;              // index into sorted order
  int _order[MD_MAX_THREADS];
  int _norder = 0;
  int _scroll = 0;           // px from bottom
  char _compose[MD_TEXT_LEN];
  int _clen = 0;
  int _cur = 0;              // text cursor: byte offset in _compose (LineEdit.h)
  int _cview = 0;            // first byte shown in the message box
  int  composeLimit();       // bytes MeshCore can send in this chat
  int  insertCompose(const char* s, int n, bool toast_if_cut);   // at the cursor, within the limit
  void insertMention(int msg_idx, bool at_start);   // "@[Name] " for a message's sender
  bool senderFullName(DeckThread* t, DeckMsg* m, char* out, size_t sz);
  // backspace acceleration (#16): sustained fast deletes remove whole words
  uint32_t _bs_last = 0;
  int _bs_run = 0;
  // bubble hitboxes for tap-to-reply / QR / contact|channel share
  struct Hit { int16_t y0, y1; int msg_idx; uint8_t has_share; } _hits[24];
  int _nhits = 0;
  int _canned = -1;          // -1 = off, else index into the quick-message list

  // Pending "add shared contact/channel?" dialog
  enum ShareDlg : uint8_t { SHARE_NONE = 0, SHARE_CONTACT, SHARE_CHANNEL };
  ShareDlg _add_dlg = SHARE_NONE;
  uint8_t _add_pub[32] = {0};     // contact pubkey, or channel secret
  uint8_t _add_type = 1;          // contact type
  int     _add_seclen = 0;        // channel secret length (16 or 32)
  char    _add_name[32] = {0};

  // Long-press UI
  enum Overlay : uint8_t { OV_NONE = 0, OV_ACTIONS, OV_PICK_CONTACT, OV_MSG_INFO, OV_DELETE, OV_QEDIT, OV_EMOJI };
  Overlay _overlay = OV_NONE;
  int _act_sel = 0;               // actions menu selection
  int _nactions = 0;              // active action count (channel-dependent)
  // actions menu as an ID list (order can shift with context, so dispatch by ID)
  enum ChatAct : uint8_t { CA_NEW_MSG, CA_SHARE_CONTACT, CA_QUICK, CA_SHARE_CHANNEL, CA_JUMP, CA_CLEAR, CA_INFO,
                          CA_MUTE, CA_SENT_INFO, CA_RESEND, CA_DELETE, CA_FILTER, CA_MARK_UNREAD, CA_ALL_READ,
                          CA_EMOJI };
  static const int CA_MAX = 15;
  uint8_t _act_ids[CA_MAX];
  int buildActionList(const char* labels[CA_MAX]);
  int _act_top = 0;               // first visible row when the menu scrolls
  int _act_drag = 0;              // touch-drag remainder (px)
  void actScroll(int n, int vis); // keep _act_sel inside the visible rows

  // Chat filter: which chats get a tab. Saved in /chatfilter.cfg.
  enum ChatFilter : uint8_t { CF_ALL = 0, CF_UNREAD, CF_DIRECT, CF_CHANNELS, CF_COUNT };
  uint8_t _filter = CF_ALL;
  bool _filter_loaded = false;
  int16_t _chip_x1 = 0;           // right edge of the filter chip on the tab bar (taps)
  void loadFilter();
  void cycleFilter();
  bool filterMatch(const DeckThread* t) const;
  void rebuildOrder(int keep);    // _order = threads passing the filter, plus thread `keep`
  uint32_t _allread_armed = 0;    // "Mark all chats read" asks for a second press
  bool _keep_unread = false;      // "Mark this chat unread": leaving must not settle it

  // Message info: long-press a message (or Chat actions > Message info) to see
  // its hops, signal and the repeaters it came through.
  int  _info_idx = -1;            // msg index in the current thread
  uint32_t _info_opened = 0;
  void openMsgInfo(int msg_idx);
  void drawMsgInfo();
  bool infoContact(ContactInfo& out);   // the sender, if they're a known contact
  bool infoHeard(ContactInfo& out);     // not a contact, but their advert was heard: can be saved
  void infoTrace();
  void infoSave();
  void drawDeleteConfirm();
  void deleteCurrent();
  void infoResend();                    // r: resend a Not delivered DM / unheard channel msg
  bool infoCanResend();
  void infoCopy();                      // c: copy the message text (paste from Quick messages)
  void infoStep(int dir);               // trackball: older (-1) / newer (+1) message
  // Emoji picker: the $ key (or Shift+Alt+E), the smiley in the message bar or Chat actions >
  // Insert emoji puts one in the message; e in Message info reacts with one.
  bool _emo_react = false;              // picking a reaction for _info_idx
  int  _emo_sel = 0;                    // selected cell
  int  _emo_top = 0;                    // first visible row
  void openEmoji(bool react);
  void closeEmoji();
  void drawEmojiPicker();
  int  emojiHead();                     // cells in the top row (recent / quick), 0 = none
  int  emojiCells();
  int  emojiAt(int cell);               // bitmap index, or -1 for an empty cell
  void emojiMove(int d);
  void emojiChoose(int cell, bool keep_open);
  bool insertEmoji(int idx);
  bool infoCanReact();
  int  cannedRows();                    // quick messages rows (+1 Paste row when copied)
  void pickCanned(int row);
  void drawCanned();
  // Quick message editor (picker: e = edit the highlighted one)
  int  _qe_slot = -1;
  char _qedit[QR_LEN];
  int  _qlen = 0, _qcur = 0, _qview = 0;
  void openQuickEdit(int row);
  void drawQuickEdit();
  void saveQuickEdit();
  int  newestOut(bool failed_only);     // newest outgoing msg index in this thread, or -1
  bool _pick_new_msg = false;     // contact picker mode: true = open DM, false = share
  bool openDMAt(int picker_i);    // open/create a DM thread for the picked contact (#6)
  void pickerChoose(int picker_i);
  static const int CMAP_MAX = 48;
  int _cmap[CMAP_MAX];            // contact indices for picker
  int _cn = 0;
  int _csel = 0, _ctop = 0;
};

// ---------------------------------------------------------------- Contacts

// ---------------------------------------------------------------- Contacts

class ContactsScreen : public Screen {
public:
  ContactsScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
private:
  // M_SELECT: tick several contacts, then remove them with one confirm.
  // The others are full-screen pages over the list.
  enum Mode : uint8_t { M_LIST = 0, M_SELECT, M_DETAILS, M_NICK, M_CONFIRM };
  enum MenuKind : uint8_t { MK_CONTACT = 0, MK_LIST, MK_SELECT };
  enum ConfirmKind : uint8_t { CF_ONE = 0, CF_MARKED, CF_STALE };
  struct SortRow;                   // ContactsScreen.cpp

  void action(int act);             // a menu entry (A_* in ContactsScreen.cpp)
  void rebuildFilter(bool keep_sel = true);
  int  filteredCount() const { return _fn; }
  int  _built_n = -1;               // contact count when the list was last built
  uint32_t _built_ms = 0;           // and when
  int  realIndex(int filtered_i) const;   // filtered row -> contact idx
  bool selContact(ContactInfo& ct) const; // the highlighted contact
  void resetFilter();

  // menus
  void openMenu(uint8_t kind);
  void closeMenu() { _menu = -1; }
  void menuStep(int act, int dir);  // left/right on a value row (sort, show, days)
  void menuLabel(int act, char* out, size_t n, bool fav, bool blocked) const;
  void menuRect(int& x, int& y, int& w, int& h, int& vis) const;
  void drawMenu();

  // per-contact actions
  void toggleFav(const uint8_t* pub);
  void startNick(const ContactInfo& ct);
  void showQR(const ContactInfo& ct);
  void showMyQR();
  void askRemove(uint8_t kind);
  void doRemove();

  // select mode (marks kept by public-key prefix, PSRAM)
  bool isMarked(const uint8_t* pub) const;
  void setMark(const uint8_t* pub, bool on);
  void markAllShown();
  void enterSelect();
  bool rowPub(int fi, uint8_t* pub6) const;   // key prefix of a filtered row

  // pages
  void drawRow(int fi, int y, bool sel);
  void drawDetails();
  void drawNick();
  void drawConfirm();
  void saveNick();

  Mode _mode = M_LIST;
  int _sel = 0;
  int _top = 0;
  int _menu = -1;                   // highlighted menu entry, -1 = closed
  int _mtop = 0;                    // first menu entry shown
  uint8_t _mkind = MK_CONTACT;
  static constexpr int MENU_MAX = 16;
  uint8_t _mact[MENU_MAX];          // A_* of each entry
  int _mn = 0;

  char _filter[20] = {0};   // MUST be zeroed - garbage here looks like a filter
  int  _flen = 0;
  // Index map: filtered row -> real contact index (size for MAX_CONTACTS)
  static constexpr int FMAP_MAX = 350;
  int  _fmap[FMAP_MAX];
  int  _fn = 0;
  SortRow* _rows = nullptr;         // FMAP_MAX sort keys, PSRAM (parallel to _fmap)
  TouchScroll _ts;          // finger drag scrolls the list
  TouchScroll _mts;         // and the menu, when it is longer than the screen

  uint8_t* _marks = nullptr;        // FMAP_MAX x 6-byte key prefixes, PSRAM
  int  _nmark = 0;

  uint8_t _pub[PUB_KEY_SIZE];       // contact the details / nickname / remove page is about
  char _nick[CT_NICK_LEN + 1] = {0};
  int  _nlen = 0;
  uint8_t _cf_kind = CF_ONE;
  int  _cf_count = 0;
  int  _cf_favs = 0;                // favourites among them
  int  _cf_btn = 0;                 // 0 = Cancel (default), 1 = Remove
  uint32_t _cf_ms = 0;              // when the confirm page opened (ignore a double tap)
  uint8_t _stale_days = 30;         // List menu "Remove not heard for N days"
  Mode _back = M_LIST;              // where the nickname / confirm page returns to
  bool _resume = false;             // back from the QR screen: keep the page and highlight
};
// ---------------------------------------------------------------- Map (classic)

class MapScreen : public Screen {
public:
  MapScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
private:
  void project(double lat, double lon, int& x, int& y) const;
  void drawNodes();
  double _clat = 54.5, _clon = -3.0;   // UK default centre
  float _scale = 12.0f;                // px per degree lon
  bool _centered_once = false;
  MapOverlay _ov;                      // map menu + "set my position" pick mode
};

// ---------------------------------------------------------------- NewMaps (OSM multi-layer vector)

struct NewMapPack;  // from NewMap.h

class NewMapsScreen : public Screen {
public:
  NewMapsScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void leave() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
  void project(double lat, double lon, int& x, int& y) const;
private:
  void drawFeatList(const NewMapPack* pk, const NewMapPt* pts, uint32_t n_pts,
                    const NewMapFeat* feats, uint32_t n_feats, uint8_t phase);
  void drawAllLists(const NewMapPack* pk, uint8_t phase);
  void drawPack(const NewMapPack* pk);
  void drawPackLabels(const NewMapPack* pk);
  void drawNodes();
  void drawChrome(bool have);
  void identifyAt(int x, int y);
  void drawInfoCard();
  void screenToLatLon(int x, int y, double& lat, double& lon) const;
  void captureSnap();
  bool blitPanPreview();
  double _clat = 47.68, _clon = -116.78;  // N. Idaho default
  float  _scale = 256.0f;
  bool   _centered_once = false;
  bool   _tiles_pending = false;
  int    _pack_i = -1;
  bool   _panning = false;
  uint16_t* _snap = nullptr;
  bool   _snap_ok = false;
  double _snap_clat = 0, _snap_clon = 0;
  float  _snap_scale = 0;
  uint32_t _last_tap_ms = 0;
  int16_t _last_tap_x = 0, _last_tap_y = 0;
  bool   _pinching = false;
  int    _pinch_anchor = 0;
  bool   _info_on = false;
  char   _info_title[24] = {0};
  char   _info_sub[24] = {0};
  char   _info_kind[28] = {0};
  char   _info_place[24] = {0};
  char   _info_coord[32] = {0};
  uint32_t _info_opened = 0;
  int    _info_pin = -1;                  // pin under the long-press, -1 = a map spot
  double _info_lat = 0, _info_lon = 0;    // the long-pressed spot ("Drop pin" puts it here)
  void   infoPinAction();                 // the card's Drop pin / Open pin button
  MapOverlay _ov;                      // map menu + "set my position" pick mode
  bool zoomBy(int dir);
};

// ---------------------------------------------------------------- Last heard

// ---------------------------------------------------------------- Last heard

class LastHeardScreen : public Screen {
public:
  LastHeardScreen(UITask& u) : Screen(u) {}
  void enter() override { _top = 0; _sel = 0; }
  void draw() override;
  bool nav(NavEvent e) override;
  bool key(uint8_t k) override;
  bool touch(const TouchEvent& e) override;
private:
  void addSelected();
  int _top = 0;
  int _sel = 0;
  TouchScroll _ts;          // finger drag scrolls the list
};
// ---------------------------------------------------------------- Repeaters / rooms

class RepeatersScreen : public Screen {
public:
  RepeatersScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  // Local UI lines (">") always go to the open console.
  void onCliResponse(const char* from, const char* text);
  // Remote traffic: only shown if console is open for this peer (prefix match).
  void onPeerLine(const uint8_t* prefix6, const char* from, const char* text);
  void onLoginFinished(const char* name, bool ok);
  // Repeater scan reply; true if it belongs to our scan (redraw)
  bool onScanReply(const uint8_t* pub_key, int8_t snr_in4, int8_t snr_out4, uint32_t tag);
  // Reply to an admin request (status / neighbours); true if it was ours (redraw)
  bool onAdminReply(const uint8_t* pub_key, uint32_t tag, const uint8_t* data, uint8_t len);
  void tick1s() override;
  bool touch(const TouchEvent& e) override;
private:
  enum Mode : uint8_t { MODE_LIST = 0, MODE_LOGIN, MODE_CONSOLE, MODE_SCAN, MODE_ADMIN };
  void rebuild();
  void sendLine();
  void openLogin();
  void submitLogin();
  void openConsole();
  void toggleAuto();
  void resyncSelected(bool full_history);
  ContactInfo* selContact();
  void replaceWaitingLine(const char* from, const char* text);
  bool consoleIsFor(const uint8_t* prefix6) const;
  void ensureConsoleFor(const uint8_t* prefix6);

  uint8_t _prefixes[24][6];
  char _names[24][28];
  uint8_t _types[24];
  uint32_t _last_adv[24];
  int _n = 0;
  int _sel = 0, _top = 0;
  Mode _mode = MODE_LIST;
  char _line[80];
  int _llen = 0;
  bool _login_auto = true;   // remember + auto-login after success
  bool _show_pwd = false;     // reveal password while typing
  bool _awaiting_login = false;
  struct CLine { char from[12]; char text[70]; };
  CLine _clines[14];
  int _cn = 0;
  uint8_t _console_prefix[6] = {0};  // which peer the console buffer belongs to
  bool _console_bound = false;

  // Repeater scan (s): who answered, and the signal both ways
  enum HitKind : uint8_t { HIT_CONTACT = 0, HIT_HEARD, HIT_NEW };
  struct ScanHit { uint8_t prefix[6]; char name[24]; int8_t snr_in4, snr_out4; uint8_t kind; };
  void startScan();
  void drawScan();
  bool scanKey(uint8_t k);
  void openHit();
  void nameHit(ScanHit& h);
  ScanHit _hits[16];
  int _nh = 0, _hsel = 0, _htop = 0;
  uint32_t _scan_tag = 0;
  uint32_t _scan_ms = 0;              // millis() of the last scan, 0 = none yet

  // Repeater admin (after logging in to a repeater): Status, Neighbours and
  // Actions tabs, plus the console. See RepeatersScreen.cpp.
  enum AdminTab : uint8_t { TAB_STATUS = 0, TAB_NEIGH, TAB_ACTIONS, TAB_CONSOLE, TAB_COUNT };
  void addLine(const char* from, const char* text);
  void openAdmin(uint8_t tab);
  void adminTab(uint8_t tab);
  ContactInfo* adminContact();
  void drawAdmin();
  bool adminKey(uint8_t k);
  bool adminNav(NavEvent e);
  void adminTick();
  void requestStatus();
  void requestNeighbours(bool more);
  void runAction(int idx);
  void adminCliLine(const char* text);
  void parseStatus(const uint8_t* d, uint8_t len);
  void parseNeighbours(const uint8_t* d, uint8_t len);
  struct RptStatus {
    uint16_t batt_mv, queue;
    int16_t noise, rssi, snr4;
    uint32_t rx, tx, air_tx, up, air_rx, rx_err;
    bool has_snr, has_air_rx, has_rx_err;
  };
  struct Neighbour { uint8_t prefix[6]; char name[20]; int8_t snr4; uint32_t ago; };
  uint8_t _admin_prefix[6] = {0};
  bool _admin_bound = false;
  bool _admin_after_login = false;     // repeater login from this screen: open Status on OK
  bool _console_from_admin = false;    // console's BACK returns to the admin tabs
  uint8_t _tab = TAB_STATUS;
  // Status
  RptStatus _st;
  bool _st_valid = false;
  uint32_t _st_tag = 0, _st_sent_ms = 0, _st_timeout_ms = 0, _st_ms = 0;
  bool _st_late = false;               // timed out (a late reply is still taken)
  char _st_err[52] = {0};
  // Clock from a "clock" / "clock sync" reply (minute resolution)
  uint32_t _clk_their = 0, _clk_our = 0;
  // Neighbours
  static constexpr int NB_MAX = 30;
  Neighbour _nb[NB_MAX];
  int _nbn = 0, _nb_total = 0, _nbsel = 0, _nbtop = 0;
  bool _nb_valid = false;
  uint32_t _nb_tag = 0, _nb_sent_ms = 0, _nb_timeout_ms = 0, _nb_ms = 0;
  int _nb_req_off = 0;
  bool _nb_late = false;
  char _nb_err[52] = {0};
  // Actions
  int _asel = 0;
  int _aconfirm = -1;                  // action waiting for its second ENTER
  uint32_t _aconfirm_ms = 0;
  int _cli_act = -1;                   // action whose reply we wait for
  uint32_t _cli_sent_ms = 0, _cli_timeout_ms = 0;
  char _act_reply[96] = {0};
  uint16_t _act_col = 0;
  TouchScroll _ts;                     // finger drag: list, scan hits, neighbours
};

// ---------------------------------------------------------------- Trace

class TraceScreen : public Screen {
public:
  TraceScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
private:
  void rebuild();
  uint8_t _prefixes[24][6];
  char _names[24][28];
  uint8_t _hops[24];
  int _n = 0;
  int _sel = 0, _top = 0;   // target picker (12 rows show, up to 24 listed)
  bool _picking = true;
  TouchScroll _ts;          // finger drag scrolls the picker
};

// ---------------------------------------------------------------- Noise floor

class NoiseScreen : public Screen {
public:
  NoiseScreen(UITask& u) : Screen(u) {}
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
private:
  void drawLive();
  void drawStats(int minutes);
  int _view = 0;   // 0 = live 80 s, 1 = 10 min, 2 = 1 h
};

// ---------------------------------------------------------------- Traffic log

// Received packets of the last hour (see TrafficLog.h). List newest first,
// left/right filters by type, Enter opens the details of one packet.
class TrafficScreen : public Screen {
public:
  TrafficScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
  void tick1s() override { ui.requestDraw(); }   // keep ages fresh
private:
  void rebuild();                    // filtered list of seqs, newest first
  int  selIndex();                   // index of the selected packet in _seqs
  void moveSel(int delta);
  void openDetails();
  void stepDetails(int delta);       // previous / next packet while in details
  void drawList();
  void drawDetails();
  uint32_t _seqs[100];
  int _n = 0;
  uint32_t _sel_seq = 0;             // 0 = follow the newest packet
  int _top = 0;
  uint8_t _filter = 0;
  bool _details = false;
  uint32_t _det_seq = 0;
  int _det_scroll = 0;
  int _det_lines = 0;                // total detail lines at last draw
  TouchScroll _ts;                   // finger drag scrolls the list / details
};

// ---------------------------------------------------------------- Terminal

class TerminalScreen : public Screen {
public:
  TerminalScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
  void execCommand(const char* line);
private:
  ContactInfo* findByName(const char* name);
  char _line[96];
  int _llen = 0;
  int _scroll = 0;   // lines up from newest
  TouchScroll _ts;   // finger drag scrolls the log
};

// ---------------------------------------------------------------- Settings

class SettingsScreen : public Screen {
public:
  bool textFieldOpen() const override { return _editing; }
  SettingsScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
private:
  void adjust(int dir);
  void select();
  void applyEdit();
  void rebuildFilter();
  int  realItem() const;     // filtered row -> SI_* index
  int  filteredCount() const { return _fn; }

  int _sel = 0, _top = 0;    // selection is in filtered list space
  bool _editing = false;
  char _edit[68];            // large enough for a WiFi WPA password
  int _elen = 0;

  // Type-to-filter (same idea as Contacts)
  char _filter[20] = {0};
  int  _flen = 0;
  static constexpr int FMAP_MAX = 64;  // SI_COUNT fits with headroom
  int  _fmap[FMAP_MAX];
  int  _fn = 0;

  // Touch: a tap only acts on a row that an earlier tap highlighted, so a
  // stray tap (or one after scrolling) never changes a setting.
  bool _armed = false;       // highlighted row was picked by a tap
  bool _touch_hint = false;  // last input was touch -> show touch hints
  bool _dragged = false;     // this touch gesture scrolled the list
  int  _drag_acc = 0;        // finger travel not yet turned into rows
};

// ---------------------------------------------------------------- QR viewer

class QRScreen : public Screen {
public:
  QRScreen(UITask& u) : Screen(u) {}
  void draw() override;
};

// ---------------------------------------------------------------- Onboarding (first boot)

class OnboardScreen : public Screen {
public:
  OnboardScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
private:
  void choose(int i);
  int _phase = 0;            // 0 = enter node name, 1 = pick radio preset
  char _name[32];
  int _nlen = 0;
  int _sel = 0, _top = 0;
  int _drag_acc = 0;         // finger travel not yet turned into a row scroll
  bool _dragged = false;     // this touch has moved, so its release is not a tap
};

// ---------------------------------------------------------------- Radio diagnostics

class DiagScreen : public Screen {
public:
  DiagScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
private:
  void refreshStorage();               // sample flash + SD usage (page 2) (#3)
  uint8_t _page = 0;                    // 0 = radio diagnostics, 1 = storage/perf
  uint32_t _flash_used_kb = 0, _flash_tot_kb = 0;
  bool _sd_present = false;
  int _ram_head = 0;                    // free-RAM graph ring head (#3)
  uint32_t _sd_free_mb = 0, _sd_tot_mb = 0;
};

// ---------------------------------------------------------------- SOS beacon

class GpsInfoScreen : public Screen {
public:
  GpsInfoScreen(UITask& u) : Screen(u) {}
  void enter() override { _sel = 0; }
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
  void tick1s() override { ui.requestDraw(); }   // live satellite count / fix age
private:
  int  nActions() const;
  void runAction(int i);
  int  _sel = 0;
};

// Files (roadmap 36): the SD card's folders and files. Measure (S) and delete
// (D) on the device; with WiFi + Remote screen on, also list, download,
// upload and delete from a browser at http://<ip>/files with the code shown.
// SD work is time-sliced from poll(), called by UITask::loop while Files is
// the current screen. Everything lives in FilesScreen.cpp.
class FilesScreen : public Screen {
public:
  FilesScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void leave() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
  void tick1s() override;
  void poll();                    // one slice of SD work / download streaming
private:
  enum Mode : uint8_t { LIST = 0, CONFIRM, CONFIRM_BK };
  bool hasUp() const;             // not at the card's root: row 0 is ".."
  int  rows() const;
  void open(int row);
  void goUp();
  void askDelete();
  void startDelete();
  void startSize();
  void startRemote();
  void countFree();
  void drawList();
  void drawConfirm();
  void drawJob();
  Mode _mode = LIST;
  int  _sel = 0, _top = 0, _drag_acc = 0;
  bool _dragged = false, _armed = false;   // touch: first tap selects, second opens
  uint32_t _last_draw = 0;
};
// Adds the /files page and API to the remote screen's web server (WebScreen.cpp).
void filesWebRoutes(UITask& ui, WebServer& web);

// Update firmware (Settings): install a MeshDeck update without a cable, from
// a browser at http://<ip>/update (WiFi + Remote screen, with the code shown)
// or from /firmware.bin on the SD card. Written to the other app slot and
// switched to only when complete and verified. Everything lives in
// UpdateScreen.cpp; poll() is called by UITask::loop while it's on screen.
class UpdateScreen : public Screen {
public:
  UpdateScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void leave() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  void tick1s() override;
  void poll();                    // restart when installed, SD slices, browser timeout
private:
  void askSD();
  void startSD();
  void sdSlice();
  void cancel();
  void startRemote();
  void drawIdle();
  void drawConfirm();
  void drawBusy();
  bool _confirm = false;          // "Install from SD?"
  uint32_t _sd_size = 0;
  uint32_t _last_draw = 0;
};
// Adds the /update page and API to the remote screen's web server (WebScreen.cpp).
void updateWebRoutes(UITask& ui, WebServer& web);


// Map pins (#25 phase 2): list, per-pin actions, and the name/type editor.
// Opened from the map menu ("Pins..."), by dropping a pin, or by long-pressing one.
class PinsScreen : public Screen {
public:
  PinsScreen(UITask& u) : Screen(u) {}
  void requestNew(double lat, double lon);   // next enter(): editor for a new pin here
  void requestPin(int idx);                  // next enter(): that pin's actions
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
private:
  enum Mode : uint8_t { LIST = 0, ACTIONS, EDIT, CHANNEL, CONFIRM_DEL, CONFIRM_POS };
  enum Req  : uint8_t { REQ_NONE = 0, REQ_NEW, REQ_PIN };
  void sortList();
  int  cur() const;                          // pins index of the selected row, -1 none
  void openActions(int idx);
  void runAction(int a);
  void startEdit(int idx);                   // -1 = the new pin at _new_lat/_new_lon
  void saveEdit();
  void cancelEdit();
  void setType(uint8_t t);
  void setMyPos();
  void shareTo(int mesh_idx);
  void closeSub();                           // leave a sub-mode (or the screen, if we came for one pin)
  void drawList();
  void drawActions();
  void drawEdit();
  void drawChannels();
  void drawConfirm(const char* title, const char* line1, const char* line2, const char* ok);
  int  listRows() const;

  Mode   _mode = LIST;
  Req    _req = REQ_NONE;
  int    _req_idx = -1;
  bool   _direct = false;                    // opened for one pin: back returns to the map
  bool   _swallow_release = false;           // ignore the lift of the long-press that opened us
  int    _ord[WP_MAX];                       // display order -> pins index
  int    _sel = 0, _top = 0, _drag_acc = 0;
  int    _act = 0;                           // ACTIONS / CHANNEL selection
  int    _pin = -1;                          // pin being acted on / edited (-1 = new)
  double _new_lat = 0, _new_lon = 0;
  char   _name[WP_NAME_MAX + 1];
  uint8_t _type = WP_PIN;
  bool   _fresh = false;                     // name is still the default: typing replaces it
};

// Trails (roadmap 14): past GPS trails on the SD card. Show one on the map, or
// delete it. Opened from the map menu ("Trails...").
class TrailsScreen : public Screen {
public:
  TrailsScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void leave() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
private:
  enum Mode : uint8_t { LIST = 0, ACTIONS, CONFIRM_DEL };
  static constexpr int MAX = 40;
  void reload();
  const TrailInfo* cur() const { return (_list && _sel >= 0 && _sel < _n) ? &_list[_sel] : nullptr; }
  bool isLive(const TrailInfo* t) const;
  bool isShown(const TrailInfo* t) const;
  int  nActions() const { return 2; }
  const char* actionLabel(int i) const;
  void runAction(int i);
  void doDelete();
  void drawList();
  void drawActions();
  void drawConfirm();
  int  listRows() const;
  Mode _mode = LIST;
  TrailInfo* _list = nullptr;              // allocated while the screen is open
  int  _n = 0;
  bool _sd = true;
  int  _sel = 0, _top = 0, _act = 0, _drag_acc = 0;
};

// SOS beacon. Idle: choose where (my position or a map pin) and which channel,
// see the exact message, then press Start (or Drill). Active: any press stops
// it. Ended: offer "I am OK". (#25, roadmap #5)
class SOSScreen : public Screen {
public:
  SOSScreen(UITask& u) : Screen(u) {}
  void request(int pin_idx) { _req_pin = pin_idx; _has_req = true; }   // preset "Where"
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
private:
  enum Mode : uint8_t { FORM = 0, PICK_WHERE, PICK_CHAN };
  bool target(double& lat, double& lon, const char*& pin_name) const;   // false = no position
  void activate(int field);
  void start(bool drill = false);
  void endPress(int button);
  void pick(int list_idx);
  int  listCount() const;
  void drawActive();
  void drawEnded();
  void drawForm();
  void drawList();
  Mode _mode = FORM;
  int  _sel = 0;                // FORM focus: where / channel / received / start / drill
  int  _end_sel = 0;            // ended panel: 0 = send "I am OK", 1 = done
  int  _where = -1;             // -1 = my position, else a pin index
  int  _chan = 0;               // mesh channel index (0 = Public)
  int  _req_pin = -1;
  bool _has_req = false;
  int  _lsel = 0, _top = 0, _drag_acc = 0;   // pickers
};

// ---------------------------------------------------------------- Map download (WiFi)

#define MAPDL_MAX 128
class MapDownloadScreen : public Screen {
public:
  MapDownloadScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
private:
  void loadIndex();
  void rebuildFilter();
  void downloadSel();
  char _codes[MAPDL_MAX][8];
  char _names[MAPDL_MAX][28];
  int  _n = 0;               // total regions loaded
  int  _filt[MAPDL_MAX];     // indices matching the filter
  int  _nf = 0;              // number matching
  int  _sel = 0, _top = 0;
  char _filter[20];          // type-to-search text
  int  _flen = 0;
  const char* _status = nullptr;   // e.g. "Connect WiFi first"
  char _err[48] = {0};       // last download error, shown until the next input
  int  _confirm = -1;        // row waiting for a second press to download (-1 = none)
  TouchScroll _ts;           // finger drag scrolls the list
};

// ---------------------------------------------------------------- Battery

class BatteryScreen : public Screen {
public:
  BatteryScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
  void tick1s() override;
private:
  int _range = 0;            // graph: 0 = 6 h, 1 = 24 h, 2 = 7 days
};

// ---------------------------------------------------------------- Time zone picker

class TimeZoneScreen : public Screen {
public:
  TimeZoneScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
  void tick1s() override;
private:
  int rows() const;
  void choose();
  int _sel = 0, _top = 0;
  TouchScroll _ts;           // finger drag scrolls the list
};

// ---------------------------------------------------------------- Quick panel (#19)

class QuickScreen : public Screen {
public:
  QuickScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void leave() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
  void tick1s() override;
private:
  void activate(int tile);
  void setSlider(int which, int value, bool save_now);
  int  sliderValue(int which) const;
  void flushSave();
  int  _sel = 0;               // 0..7 tiles, 8 = brightness, 9 = volume
  int  _col = 0;               // tile column to return to from the sliders
  int  _drag = -1;             // slider being dragged by touch, -1 = none
  uint32_t _save_at = 0;       // millis() when a pending slider change gets saved, 0 = none
};

// ---------------------------------------------------------------- SD backup / restore (#8)

class BackupScreen : public Screen {
public:
  // restore=false: "Back up to SD card"; restore=true: "Restore from SD card"
  BackupScreen(UITask& u, bool restore) : Screen(u), _restore(restore) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
  static constexpr int MAX_BK = 20;      // backups listed (the newest ones)
  static constexpr int MAX_FILES = 12;   // files in one backup
private:
  enum Mode : uint8_t { ASK, DONE, LIST, DETAIL, CONFIRM1, CONFIRM2 };
  enum FileSt : uint8_t { FS_OK = 0, FS_MISSING, FS_SIZE, FS_CRC };
  struct Entry { char dir[20]; char date[24]; char node[33]; bool complete; };
  struct FileChk { int8_t item; uint8_t st; uint32_t size, crc; };
  static constexpr int RES_MAX = MAX_FILES;
  static constexpr uint32_t CONFIRM_GAP_MS = 600;   // ignore a confirm this soon after the last step

  const char* doBackup();
  const char* doRestore();
  void loadList();
  void openDetail(int idx);
  void activate();
  bool cancel();
  void busy(const char* msg);
  void addRes(const char* fmt, ...);
  void drawButtons(const char* ok, uint16_t ok_col);
  void hint(const char* h);

  const bool _restore;
  Mode _mode = ASK;
  int  _btn = 0;                         // 0 = action button, 1 = Cancel
  uint32_t _shown_ms = 0;                // when the current step appeared
  char _err[48] = "";
  // backup result
  char _folder[20] = "";
  char _res[RES_MAX][40];
  int  _nres = 0;
  // restore list + the backup being looked at
  Entry _e[MAX_BK];
  int  _n = 0, _sel = 0, _top = 0, _cur = -1;
  const char* _list_msg = nullptr;
  FileChk _f[MAX_FILES];
  int  _nfiles = 0;
  bool _ok = false;                      // every file checks out: restore allowed
  char _ver[24] = "";
  char _pk[17] = "";
  TouchScroll _ts;                       // finger drag scrolls the restore list
};

// ---------------------------------------------------------------- WiFi (join a network)

class WifiScreen : public Screen {
public:
  bool textFieldOpen() const override { return _editing; }
  WifiScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
private:
  void select();
  void applyEdit();
  void doScan();             // scan nearby networks -> pick list
  void pickSelect();
  int  _sel = 0;             // 0 = SSID, 1 = password, 2 = connect, 3 = remote screen
  bool _editing = false;
  char _edit[68];
  int  _elen = 0;
  // network scan / picker
  bool _picking = false;
  int  _nscan = 0;
  char _scan[16][33];
  int8_t _scan_rssi[16];
  int  _psel = 0, _ptop = 0;
  TouchScroll _ts;           // finger drag scrolls the network picker
};

// ---------------------------------------------------------------- Channels

class ChannelsScreen : public Screen {
public:
  bool textFieldOpen() const override {
    return _mode == ADD_NAME || _mode == ADD_KEY || _mode == RENAME || _mode == REKEY;
  }
  ChannelsScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
private:
  enum Mode : uint8_t {
    LIST = 0,
    MENU,
    ADD_NAME,
    ADD_KEY,
    RENAME,
    REKEY,
    SHOW_KEY,
    CONFIRM_DEL,
  };
  void refreshCount();
  int  meshIndex() const;          // selected list row -> mesh slot
  void openMenu();
  void runAction(int which);
  void beginAdd();
  void applyEdit();
  void drawEditor(const char* title, const char* hint);
  void drawShowKey();
  void drawConfirmDel();

  int  _n = 0;               // occupied channel count
  int  _sel = 0, _top = 0;   // list selection (includes "+ Add" row at _n)
  int  _menu = 0;            // action index when Mode::MENU
  Mode _mode = LIST;
  int  _edit_slot = -1;      // mesh index for rename/rekey/show/delete
  char _newname[32];
  char _edit[68];
  int  _elen = 0;
  char _show_key[48];        // base64 for SHOW_KEY
  char _show_name[32];
  TouchScroll _ts;           // finger drag scrolls the list
};

// ---------------------------------------------------------------- Voice call (beta, Contacts -> Call...)

class VoiceScreen : public Screen {
public:
  VoiceScreen(UITask& u) : Screen(u) {}

  // Screen lifecycle
  void enter() override;
  void leave() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  void tick1s() override;

  // Call entry / global ring UI (Contacts + UITask)
  void prepareOutbound(const ContactInfo& to);
  bool beginOutboundInvite();
  void acceptInbound();
  void rejectInbound(bool send_dm);
  bool hasIncomingCall() const;
  bool isInCall() const;          // OUTGOING / INCOMING / CONNECTED
  void drawIncomingOverlay(GFXcanvas16& c);

  // Mesh / media hooks (UITask -> VoiceScreen)
  void pushRxVoice(const uint8_t* data, size_t len, bool eos,
                   const char* from_name, float snr,
                   const ContactInfo* from = nullptr);
  void onPacketSent(uint32_t tag, uint16_t len, bool eos);
  void onPacketAcked(uint32_t tag, bool eos);
  void checkVoiceAcks();
#ifdef MESHDECK_BETA
  void pollPTT();          // TX: drain encode worker -> mesh
  void pollRxPlayback();   // ensure c2dec alive while listening (decode not on loop)
  void onTargetAdvert(const ContactInfo& contact);

  // Call control plane (INVITE / ACCEPT / DECLINE / END / BUSY)
  bool sendVoiceControl(UITask& ui, const ContactInfo& to, uint8_t ctrl);
  void endCall(UITask& ui, bool send_end);
  void handleCallControl(UITask& ui, uint8_t ctrl, const char* from_name, float snr,
                         const ContactInfo* from = nullptr);
#endif

private:
  bool startCodec2Init(const char* status_while);
  void onConnectedMedia();

  bool _hwok = false;
  bool _auto_invite = false;
  char _status[48] = "Call from Contacts";
};


// ---------------------------------------------------------------- Telemetry

// Contacts -> Telemetry: asks one contact for its sensor readings (battery,
// position, temperature...) and shows the decoded CayenneLPP reply.
class TelemetryScreen : public Screen {
public:
  TelemetryScreen(UITask& u) : Screen(u) {}
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
  void tick1s() override;

  void open(const ContactInfo& c);      // pick the contact + send a request
  void onResponse(const ContactInfo& from, const uint8_t* lpp, uint8_t len);

private:
  enum State : uint8_t { ST_IDLE = 0, ST_WAIT, ST_GOT, ST_TIMEOUT, ST_FAIL };
  void request();
  void checkTimeout();
  void togglePick(uint8_t perm);        // per-contact "may read mine" flag

  uint8_t  _prefix[6] = {0};
  char     _name[32] = "";
  bool     _has_target = false;
  State    _state = ST_IDLE;
  char     _err[40] = "";
  uint32_t _sent_ms = 0;
  uint32_t _timeout_ms = 20000;
  bool     _flood = false;
  uint32_t _got_ms = 0;                 // millis() when the last reply arrived
  uint32_t _got_epoch = 0;              // local epoch of that reply (0 = clock unset)
  uint8_t  _lpp[184];                   // last reply (MAX_PACKET_PAYLOAD)
  uint8_t  _lpp_len = 0;
  bool     _have_data = false;
  int      _scroll = 0;                 // first reading row shown
  int      _nrows = 0;                  // reading rows at the last draw (for touch)
  TouchScroll _ts;                      // finger drag scrolls the readings
};
