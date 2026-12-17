#pragma once
/*
 * Message notifications: @mentions, a sound per event, waking the screen,
 * and quiet hours.
 *
 *  - Mentions: a channel line or room post that names us, as "@[Name]" (how
 *    the MeshCore phone apps write a mention) or our node name as a whole
 *    word (any case), is flagged MF_MENTION and highlighted in chat. It
 *    alerts even in a muted channel (option, on by default). Blocked senders
 *    never alert.
 *  - Sounds: direct message, channel message and mention each have their own
 *    built-in tone, can play a WAV from the SD card instead
 *    (SOUND_DIR/dm.wav, channel.wav, mention.wav) or be off. A file that is
 *    missing or can't be played falls back to the built-in tone, with a note
 *    in the Terminal. Sounds / Volume still apply to all of them.
 *  - Wake: a message turns the screen on as before ("on"), only for a few
 *    seconds ("10 s"), or not at all ("off"). A locked device wakes to the
 *    lock screen, which shows the latest message.
 *  - Quiet hours (a daily local-time window) and Quiet now (until turned
 *    off): no message sounds and no wake-ups. Optionally DMs and mentions
 *    still get through. Incoming SOS alerts are never silenced: they have
 *    their own alarm (SosAlerts.cpp), which this module does not touch.
 *  - No notification sound plays during a voice call (beta build).
 *
 * Options live in /notify.cfg on SPIFFS (not in DeckSettings). With no file
 * every message behaves as before, except DMs get their own built-in tone.
 */
#include "UITask.h"

#define SOUND_DIR "/meshdeck/sounds"

namespace Notify {

enum Event : uint8_t { EV_DM = 0, EV_CHANNEL, EV_MENTION, EV_COUNT };
enum Src   : uint8_t { SRC_BUILTIN = 0, SRC_SD, SRC_OFF, SRC_COUNT };
enum Wake  : uint8_t { WAKE_ON = 0, WAKE_SHORT, WAKE_OFF, WAKE_COUNT };

struct Cfg {
  uint8_t  ver;
  uint8_t  mention_muted;   // 1 = a mention alerts even in a muted channel (default)
  uint8_t  snd[EV_COUNT];   // Src per event (default built-in)
  uint8_t  wake;            // Wake (default WAKE_ON, the old behaviour)
  uint8_t  quiet_on;        // quiet hours schedule (default off)
  uint8_t  quiet_dms;       // DMs and mentions still alert while quiet (default off)
  uint8_t  quiet_now;       // quiet until turned off (default off)
  uint16_t q_start, q_end;  // quiet hours, minutes after local midnight
};
extern Cfg cfg;
void loadCfg();
void saveCfg();

// Does this text (UTF-8, as stored) name us? my_name: our node name, raw.
bool isMention(const char* text, const char* my_name);

bool inQuietHours(UITask& ui);       // the schedule is on and it's inside the window now
bool quietActive(UITask& ui);        // Quiet now, or quiet hours in force

// A stored, non-blocked incoming message: toast, sound and wake as set.
// muted: it's in a muted channel. ev: EV_MENTION for a mention anywhere but a DM.
void onMessage(UITask& ui, Event ev, bool muted, const char* toast, uint16_t col);
// Play the sound for ev now (preview from Settings, ignoring quiet hours).
void play(UITask& ui, Event ev, bool preview);
// Screen woken by a message for a short look (Wake = 10 s) and not touched since.
bool shortWakeOver(DeckHW& hw);
const char* sdPath(Event ev);
// Look at the SD sound files and say in the Terminal which ones will play.
void checkFiles(UITask& ui);

}  // namespace Notify

// Settings > Notifications
class NotifyScreen : public Screen {
public:
  NotifyScreen(UITask& u) : Screen(u) {}
  void enter() override;
  void draw() override;
  bool key(uint8_t c) override;
  bool nav(NavEvent e) override;
  bool touch(const TouchEvent& e) override;
  void tick1s() override { ui.requestDraw(); }
private:
  void adjust(int dir);
  void activate();
  int _sel = 0;
  bool _armed = false;      // touch: the highlighted row was tapped once
};
