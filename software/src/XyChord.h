#ifndef XYCHORD_H_
#define XYCHORD_H_
// ---------------------------------------------------------------------------
// Front-panel chord X+Y (held together kHoldMs), a TOGGLE for all remotes.
// Enable leg: send the 200e bus "polling complete" frame (0x14), then ~kGapMs
// later the "remote enable" frame (0x16), so modules come up when the Xeno was
// already powered over USB before the case was switched on (a module acts on
// bus SAVE/RECALL/BACKUP only after a 0x14 since ITS boot, and its remote stays
// off until a 0x16). Disable leg: the "remote disable" general call (0x17)
// alone, no 0x14. The tracker remembers (RAM only) the last direction it
// actually put on the wire, boots as "off/unknown" so the first hold after
// boot enables, and each further hold alternates. A refused or failed send
// leaves the remembered state, so the next hold retries the same direction.
// (Bench 2026-12-05: every module obeys 0x17 except the 272e, which ignores
// it until its firmware is fixed, hence "ALL BUT 272E (?)" on the OFF message (<= 20 cols: the box text starts at x=6).)
//
// DELIBERATE MANUAL ACTION. Remote-enable makes a module restore its saved
// preset, and can switch on modules whose remote the user turned off at the
// panel. That is why the firmware never sends 0x16 on its own (see
// PresetBus.cpp, pump_boot_poll) and why this needs a 600 ms two-button hold.
// (The disable leg is harmless by comparison but shares the same gesture.)
//
// Pure logic: no hardware, no bus, no heap, no graphics. Main.cpp feeds it the
// raw button state and the refusal conditions, performs the sends the tracker
// asks for, and reports each result back. Host tests: test_xy_chord.cpp.
//
// The tracker does NOT hide X or Y from the running app: X alone and Y alone
// reach the app exactly as before, and so does X+Y (except in Quadrants, where
// the chord is inactive because X+Y is its Audio Setup shortcut).
//
// Flow, per hold:  both down kHoldMs -> check refusals -> ENABLE: ask for
// POLL_DONE (retry every kRetryMs, up to kMaxTries, bus busy = not sent) ->
// kGapMs after it went out -> ask for REMOTE_ENABLE (same retries) -> message.
// DISABLE: ask for REMOTE_DISABLE only (same retries) -> message.
// One hold fires once; either button released re-arms.
// ---------------------------------------------------------------------------
#include <stdint.h>
#include <string.h>

namespace XyChord {

static constexpr uint32_t kHoldMs   = 600;    // X and Y together, so no accident fires it
static constexpr uint32_t kGapMs    = 300;    // POLL_DONE out -> REMOTE_ENABLE
static constexpr uint32_t kRetryMs  = 250;    // bus not quiet: try again
static constexpr uint8_t  kMaxTries = 12;     // ~3 s per frame, then give up
static constexpr uint32_t kMsgMs    = 2000;   // how long the message stays up
static constexpr int kCols = 21;

enum Action : uint8_t { NONE, SEND_POLL_DONE, SEND_REMOTE_ENABLE, SEND_REMOTE_DISABLE };

enum Refusal : uint8_t { OK = 0, FW_CARD, CAL_RUN, MASTER_BUSY };

enum Msg : uint8_t {
  MSG_NONE, MSG_SENT, MSG_BUS_BUSY, MSG_PARTIAL,
  MSG_REF_FW, MSG_REF_CAL, MSG_REF_MASTER,
  MSG_OFF_SENT, MSG_OFF_BUSY,
};

struct Inputs {
  bool x = false, y = false;     // raw panel buttons
  bool app_ok = true;            // false while Quadrants is the active app
  Refusal refusal = OK;          // fw_mode / Cal Routine run / master busy
};

class Tracker {
 public:
  // Call every main-loop pass. Returns the send the caller must attempt now
  // (then calls Sent()); NONE otherwise.
  Action Update(uint32_t now_ms, const Inputs &in) {
    expire(now_ms);
    const bool held = in.x && in.y;
    const bool both = held && in.app_ok;
    if (!held) fired_ = false;                 // a release re-arms
    if (stage_ == IDLE) {
      if (!both || fired_) return NONE;        // fired_: still the same hold
      stage_ = WAIT_HOLD;
      down_ms_ = now_ms;
    }
    switch (stage_) {
      case WAIT_HOLD:
        if (!both) { stage_ = IDLE; return NONE; }
        if (now_ms - down_ms_ < kHoldMs) return NONE;
        fired_ = true;
        if (in.refusal != OK) { show(refusal_msg(in.refusal), now_ms); stage_ = IDLE; return NONE; }
        tries_ = 0; first_ = true;
        if (remote_on_) { stage_ = REMOTE; return want(now_ms, SEND_REMOTE_DISABLE); }
        stage_ = POLL;
        return want(now_ms, SEND_POLL_DONE);
      case POLL:
        if (in.refusal != OK) { show(refusal_msg(in.refusal), now_ms); stage_ = IDLE; return NONE; }
        return want(now_ms, SEND_POLL_DONE);
      case GAP:
        if (now_ms - gap_ms_ < kGapMs) return NONE;
        stage_ = REMOTE; tries_ = 0; first_ = true;
        // fallthrough
      case REMOTE:
        if (in.refusal != OK) {
          // disable: nothing went out yet, so say why; enable: the poll did.
          show(remote_on_ ? refusal_msg(in.refusal) : MSG_PARTIAL, now_ms);
          stage_ = IDLE; return NONE;
        }
        return want(now_ms, remote_on_ ? SEND_REMOTE_DISABLE : SEND_REMOTE_ENABLE);
      default:
        return NONE;
    }
  }

  // Report the result of the send Update() asked for: err 0 = on the wire.
  void Sent(uint32_t now_ms, Action a, int err) {
    if (a == SEND_POLL_DONE && stage_ == POLL) {
      if (err == 0) { stage_ = GAP; gap_ms_ = now_ms; }
      else if (++tries_ >= kMaxTries) { show(MSG_BUS_BUSY, now_ms); stage_ = IDLE; }
    } else if (a == SEND_REMOTE_ENABLE && stage_ == REMOTE) {
      if (err == 0) { show(MSG_SENT, now_ms); logged_ = true; remote_on_ = true; stage_ = IDLE; }
      else if (++tries_ >= kMaxTries) { show(MSG_PARTIAL, now_ms); stage_ = IDLE; }
    } else if (a == SEND_REMOTE_DISABLE && stage_ == REMOTE) {
      if (err == 0) { show(MSG_OFF_SENT, now_ms); logged_ = true; remote_on_ = false; stage_ = IDLE; }
      else if (++tries_ >= kMaxTries) { show(MSG_OFF_BUSY, now_ms); stage_ = IDLE; }
    }
  }

  bool MessageActive(uint32_t now_ms) const { return msg_ != MSG_NONE && now_ms - msg_ms_ < kMsgMs; }
  Msg Message() const { return msg_; }
  // True once after the leg's frame(s) went out (the Serial line; see RemoteOn()).
  bool TakeLogged() { const bool l = logged_; logged_ = false; return l; }
  // Last remote state actually commanded: true = enabled, false = off/unknown (boot).
  bool RemoteOn() const { return remote_on_; }
  bool Busy() const { return stage_ == POLL || stage_ == GAP || stage_ == REMOTE; }

  void Rows(char out[2][kCols + 1]) const {
    out[0][0] = out[1][0] = 0;
    switch (msg_) {
      case MSG_SENT:       cp(out[0], "REMOTE ON"); cp(out[1], "ALL MODULES"); break;
      case MSG_OFF_SENT:   cp(out[0], "REMOTE OFF"); cp(out[1], "ALL BUT 272E (?)"); break;
      case MSG_OFF_BUSY:   cp(out[0], "NOT SENT: bus busy"); cp(out[1], "remote off not sent"); break;
      case MSG_BUS_BUSY:   cp(out[0], "NOT SENT: bus busy"); cp(out[1], "poll done not sent"); break;
      case MSG_PARTIAL:    cp(out[0], "REMOTE NOT SENT"); cp(out[1], "poll done sent only"); break;
      case MSG_REF_FW:     cp(out[0], "NOT SENT"); cp(out[1], "firmware card mode"); break;
      case MSG_REF_CAL:    cp(out[0], "NOT SENT"); cp(out[1], "Cal Routine running"); break;
      case MSG_REF_MASTER: cp(out[0], "NOT SENT"); cp(out[1], "bus job running"); break;
      default: break;
    }
  }

 private:
  enum Stage : uint8_t { IDLE, WAIT_HOLD, POLL, GAP, REMOTE };
  Stage stage_ = IDLE;
  bool fired_ = false, first_ = true, logged_ = false, remote_on_ = false;
  uint8_t tries_ = 0;
  uint32_t down_ms_ = 0, gap_ms_ = 0, try_ms_ = 0, msg_ms_ = 0;
  Msg msg_ = MSG_NONE;

  static void cp(char *d, const char *s) {
    size_t i = 0;
    for (; i < kCols && s[i]; ++i) d[i] = s[i];
    d[i] = 0;
  }
  static Msg refusal_msg(Refusal r) {
    return r == FW_CARD ? MSG_REF_FW : r == CAL_RUN ? MSG_REF_CAL : MSG_REF_MASTER;
  }
  void show(Msg m, uint32_t now_ms) { msg_ = m; msg_ms_ = now_ms; }
  void expire(uint32_t now_ms) { if (msg_ != MSG_NONE && now_ms - msg_ms_ >= kMsgMs) msg_ = MSG_NONE; }
  Action want(uint32_t now_ms, Action a) {
    if (!first_ && now_ms - try_ms_ < kRetryMs) return NONE;
    first_ = false;
    try_ms_ = now_ms;
    return a;
  }
};

}  // namespace XyChord
#endif  // XYCHORD_H_
