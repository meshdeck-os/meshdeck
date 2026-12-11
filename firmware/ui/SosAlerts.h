#pragma once
/*
 * Received SOS alerts (roadmap item 4).
 *
 * Every incoming channel message and DM is checked for an emergency:
 *   - MeshDeck's own SOS text: "SOS! <name> needs help @ lat,lon",
 *     "SOS! Help needed at <pin> @ lat,lon" (optionally starting "DRILL - ");
 *   - MECP (public CC0 spec, https://github.com/mecp-org/MECP):
 *     "MECP/<severity 0-3>/<codes> [free text]", e.g. "MECP/0/B01 P05 54.5,-3.0 ...".
 *     B01 = beacon active, B02 = acknowledged, B03 = cancelled / I am OK,
 *     D01 = drill. Unknown codes are kept and shown as they are.
 *
 * An SOS sounds an alarm (Sounds setting + "SOS alerts" setting), wakes the
 * screen and opens a full-screen alert with the sender, decoded meaning,
 * position, distance and bearing, and Show on map / Acknowledge / Silence.
 * Repeats from the same sender in the same channel or DM update one alert.
 * The last SOS_ALERTS_MAX alerts are kept in RAM (gone after a restart) and
 * listed from the SOS screen.
 *
 * Sending (roadmap item 5, UITask::sendSOSNow): the beacon stays in MeshDeck's
 * own text unless Settings -> SOS format is MECP, can stop itself after N sends,
 * stops when someone acknowledges it (MECP B02, or "SOS received" / "ack"
 * naming us in that channel or a DM), and offers "I am OK" (B03) afterwards.
 *
 * Options live in /sos.cfg on SPIFFS (not in DeckSettings).
 */
#include "UITask.h"

#define SOS_ALERTS_MAX 8

namespace Sos {

enum Kind : uint8_t { K_NONE = 0, K_SOS, K_ACK, K_CANCEL };

// What one message says, if it is about an SOS.
struct Parsed {
  Kind kind;
  bool mecp;
  bool drill;               // MECP D01/D02, or plain text starting "DRILL"
  int8_t sev;               // MECP severity 0..3; -1 for plain text
  char codes[40];           // MECP codes as sent, "B01 P05"
  const char* text;         // readable part: MECP free text, or the whole plain text
  bool has_pos;
  double lat, lon;
};
bool parse(const char* text, Parsed& p);   // false = not about an SOS
// First "lat,lon" pair in s (MECP decode rule: "[+-]d.d, ?[+-]d.d"), range-checked.
bool findLatLon(const char* s, double& lat, double& lon);
// Case-insensitive substring search; nullptr if absent.
const char* findNoCase(const char* hay, const char* needle);

enum Status : uint8_t { ST_ACTIVE = 0, ST_ACKED, ST_CANCELLED };

struct Alert {
  uint16_t id;              // never 0
  char from[MD_SENDER_LEN];
  char place[24];           // "#Public", "DM", "room HillTop"
  bool dm;
  uint8_t chan;             // channel index (channel alerts)
  uint8_t key[6];           // contact/room pub key prefix (DM alerts)
  bool mecp, drill;
  int8_t sev;
  uint8_t status;           // Status
  char text[100];
  char codes[40];
  char meaning[64];
  char ack_by[MD_SENDER_LEN];
  bool acked_by_me;
  bool silenced;
  bool has_pos;
  double lat, lon;
  uint32_t first_ms, last_ms;
  uint16_t count;
};
int    count();
Alert* at(int i);                     // 0 = newest
Alert* byId(uint16_t id);

// ---- options (/sos.cfg) ----
enum Format : uint8_t { FMT_MESHDECK = 0, FMT_MECP = 1 };
struct Cfg {
  uint8_t ver;
  uint8_t alerts;           // 1 = alarm + full-screen alert for incoming SOS (default)
  uint8_t format;           // Format of our own beacon; MeshDeck text by default
  uint8_t auto_stop;        // stop our beacon after this many sends; 0 = never (default)
};
extern Cfg cfg;
void loadCfg();
void saveCfg();

// ---- hooks from UITask ----
// After a message has been stored. sender/body: ASCII-cleaned. ts: sender time.
void onMessage(UITask& ui, const char* sender, const char* body, bool dm, uint8_t chan,
               const char* place, const uint8_t* key6, uint32_t ts);
void loop(UITask& ui);                // alarm, pop-up (call every UI loop)
void openList(UITask& ui);            // SOS screen -> list of received alerts
// Red markers for open alerts with a position (both maps, via MapOverlay::drawPins).
void drawOnMap(UITask& ui, double clat, double clon, float scale);

// "2.4 km NE" from our position to (lat, lon); false if we have no position.
bool fmtDistance(UITask& ui, char* out, size_t n, double lat, double lon);
// "just now", "45 s ago", "12 min ago"
void fmtAge(char* out, size_t n, uint32_t since_ms);

}  // namespace Sos

// Full-screen alert (one alert) and the list of received alerts.
class SosAlertScreen : public Screen {
public:
  SosAlertScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void leave() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
  void tick1s() override { ui.requestDraw(); }   // ages
private:
  void drawDetail(Sos::Alert& a);
  void drawList();
  void press(Sos::Alert& a, int button);
  bool closeDetail();                  // true if handled (back to the list)
};
