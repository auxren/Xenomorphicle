// Pure logic of the Debug app's TEST page: the hold-to-start gesture and the
// frame sender's pacing / counting. No hardware and no clock of its own: the
// app feeds it time and button state and carries out the Action it returns, so
// test/test_debug_test_sender.cpp can drive every path. Text helpers (integer
// printf only: the module's snprintf prints nothing for %f) live here too.
// Spec: docs/superpowers/specs/2026-12-04-debug-app-ux.md section 6.
#pragma once
#include <stdint.h>
#include <stdio.h>

// Main-loop code, never the ISR: keep it out of ITCM on the module.
#ifdef FLASHMEM
#define DT_COLD FLASHMEM
#else
#define DT_COLD
#endif

namespace DebugTest {

constexpr uint32_t kHoldMs = 1000;                 // hold Y this long to start
constexpr uint16_t kCounts[3] = {100, 500, 2500};
constexpr uint8_t kDefaultCountIdx = 0;           // 100 frames
constexpr uint16_t kGapsMs[2] = {1500, 250};
constexpr uint32_t kReleaseMs = 25;                // all buttons up this long before a press can stop
constexpr uint8_t kCloseTries = 5;                 // closing note-off attempts
constexpr uint32_t kCloseRetryMs = 50;

// The ALF pulse level, in pitch units. On this hardware 1536 units reach the
// jack as 1.2 V (the calibration table steps 1.2 V per entry), so volts are
// mv * 1536 / 1200, not mv * 1.536.
constexpr int32_t kUnitsPerVolt12 = 1536;          // per 1.2 V
constexpr int32_t UnitsForMv(int32_t mv) { return mv * kUnitsPerVolt12 / 1200; }
constexpr int32_t kPulseUnits = UnitsForMv(5000);  // 5.000 V
static_assert(kPulseUnits == 6400, "the ALF pulse is 5 V = 6400 units");

struct Config {
  uint8_t count_idx = kDefaultCountIdx;   // into kCounts (100: a long run is a deliberate choice)
  uint8_t gap_idx = 0;     // into kGapsMs
  bool auto_arm = true;
  uint16_t Count() const { return kCounts[count_idx < 3 ? count_idx : kDefaultCountIdx]; }
  uint16_t GapMs() const { return kGapsMs[gap_idx < 2 ? gap_idx : 0]; }
};

enum State : uint8_t { kIdle, kHolding, kRunning, kDone };
enum Kind : uint8_t { kNone, kArm, kSendOn, kSendOff };

// What one SendTestFrame() return value means. -1: bus not quiet, nothing went
// out. 0: ACK. 4: arbitration lost / timeout, which is what an ALF is. Anything
// else (NAK 2, FIFO 5, ...) is "other".
struct Results {
  uint32_t ok = 0, alf = 0, other = 0, unsent = 0;
  uint32_t OnWire() const { return ok + alf + other; }
  DT_COLD uint32_t Attempts() const { return OnWire() + unsent; }
  uint32_t Failures() const { return alf + other; }
};

class Sender {
 public:
  void Configure(const Config& c) { cfg_ = c; }
  State state() const { return state_; }
  const Results& results() const { return res_; }
  const Config& config() const { return cfg_; }
  bool stopped() const { return stopped_; }
  // A closing note-off is still owed (a run just ended, or is running): the
  // last note-on must not be left held on the bus.
  bool ClosePending() const { return closing_ || state_ == kRunning; }          // DONE by a press, not by count
  uint32_t total() const { return total_; }
  uint32_t elapsed_ms(uint32_t now) const {
    return (state_ == kDone ? end_ms_ : now) - start_ms_;
  }
  // Held time while HOLDING, for the progress bar (clamped to kHoldMs).
  uint32_t held_ms(uint32_t now) const {
    if (state_ != kHolding) return 0;
    const uint32_t h = now - hold_ms_;
    return h > kHoldMs ? kHoldMs : h;
  }

  // Call every loop pass. y_down: Y by the deliberate read. any_down: any of
  // the six buttons (Y included). Returns what the app must do now; after a
  // kSendOn/kSendOff the app calls OnResult() with SendTestFrame()'s value
  // before the next Poll(). kArm is done by the app (disarm + arm), no reply.
  DT_COLD Kind Poll(uint32_t now, bool y_down, bool any_down) {
    switch (state_) {
      case kIdle:
        // A Y that was already down when we got here (the press that cleared a
        // result, a chord) never counts: it must be seen released first.
        if (!y_down) y_seen_up_ = true;
        else if (y_seen_up_) { state_ = kHolding; hold_ms_ = now; }
        return kNone;
      case kHolding:
        if (!y_down) { state_ = kIdle; y_seen_up_ = true; return kNone; }
        if (now - hold_ms_ >= kHoldMs) return Begin(now);
        return kNone;
      case kRunning:
        // Armed only after every button has read up for kReleaseMs without a
        // break: the pins are raw, and the starting Y bounces as it is let go.
        if (!any_down) {
          if (!up_valid_) { up_valid_ = true; up_since_ = now; }
          if (now - up_since_ >= kReleaseMs) released_ = true;
        } else {
          up_valid_ = false;
          if (released_) { Finish(now, true); return kNone; }   // any press stops
        }
        if (arm_pending_) { arm_pending_ = false; return kArm; }
        if (awaiting_result_) return kNone;
        if (int32_t(now - next_due_) < 0) return kNone;
        awaiting_result_ = true;
        return (res_.Attempts() & 1) ? kSendOff : kSendOn;       // on, off, on, ...
      case kDone:
        if (closing_ && !awaiting_result_ && int32_t(now - close_next_) >= 0) {
          awaiting_result_ = true;
          return kSendOff;
        }
        return kNone;
    }
    return kNone;
  }

  DT_COLD void OnResult(int rc, uint32_t now) {
    if (state_ == kDone && closing_ && awaiting_result_) {
      awaiting_result_ = false;
      // not sent (-1) or lost (4): the bus was busy, try again a few times
      if ((rc == -1 || rc == 4) && ++close_tries_ < kCloseTries) close_next_ = now + kCloseRetryMs;
      else closing_ = false;
      return;
    }
    if (state_ != kRunning || !awaiting_result_) return;
    awaiting_result_ = false;
    if (rc == 0) ++res_.ok;
    else if (rc == 4) ++res_.alf;
    else if (rc == -1) ++res_.unsent;
    else ++res_.other;
    // Fixed schedule; a loop that fell more than a gap behind does not burst.
    next_due_ += cfg_.GapMs();
    if (int32_t(now - next_due_) > int32_t(cfg_.GapMs())) next_due_ = now + cfg_.GapMs();
    if (res_.Attempts() >= total_) Finish(now, false);
  }

  // Suspend, or the app is leaving: stop, forget the result.
  // The app sends the closing note-off itself first if ClosePending().
  DT_COLD void Abort() {
    state_ = kIdle; stopped_ = false; res_ = Results(); y_seen_up_ = false;
    awaiting_result_ = false; closing_ = false;
  }
  // Y on a finished result; waits for the closing note-off (well under a second).
  DT_COLD void Clear() { if (state_ == kDone && !closing_) Abort(); }

 private:
  DT_COLD Kind Begin(uint32_t now) {
    state_ = kRunning;
    res_ = Results();
    stopped_ = false;
    total_ = cfg_.Count();
    start_ms_ = now;
    next_due_ = now;
    released_ = false;              // the Y that started it is still down
    up_valid_ = false;
    closing_ = false;
    awaiting_result_ = false;
    arm_pending_ = cfg_.auto_arm;
    return kNone;
  }
  DT_COLD void Finish(uint32_t now, bool by_press) {
    state_ = kDone;
    stopped_ = by_press;
    end_ms_ = now;
    awaiting_result_ = false;
    closing_ = true;                // one note-off, whatever went out last
    close_tries_ = 0;
    close_next_ = now + 20;
  }

  Config cfg_;
  Results res_;
  State state_ = kIdle;
  bool stopped_ = false, y_seen_up_ = false, released_ = false;
  bool awaiting_result_ = false, arm_pending_ = false, up_valid_ = false, closing_ = false;
  uint8_t close_tries_ = 0;
  uint32_t up_since_ = 0, close_next_ = 0, total_ = 0, start_ms_ = 0, end_ms_ = 0, hold_ms_ = 0, next_due_ = 0;
};

// ---- text ---------------------------------------------------------------------
// 5 columns, right aligned: n < 100000 as is, then 123k, then 99M style.
DT_COLD inline void FmtCount5(char out[8], uint32_t n) {
  if (n < 100000u) snprintf(out, 8, "%5lu", (unsigned long)n);
  else if (n < 10000000u) snprintf(out, 8, "%4luk", (unsigned long)(n / 1000u));
  else snprintf(out, 8, "%4luM", (unsigned long)(n / 1000000u > 999u ? 999u : n / 1000000u));
}

// The start line (row 44) always names how many frames the hold will send.
// Idle: "HOLD Y: SEND 2500" (17 cols max). Holding: "SEND 2500" (9 cols), beside the bar.
DT_COLD inline void FmtStartLine(char out[24], uint32_t count, bool holding) {
  if (holding) snprintf(out, 24, "SEND %lu", (unsigned long)count);
  else snprintf(out, 24, "HOLD Y: SEND %lu", (unsigned long)count);
}

// m:ss under an hour (12m34s), h:mm over (1h02m); long: always h m s.
DT_COLD inline void FmtDuration(char out[16], uint32_t secs, bool with_hms = false) {
  const unsigned long h = secs / 3600u, m = (secs / 60u) % 60u, s = secs % 60u;
  if (with_hms && h) snprintf(out, 16, "%luh%02lum%02lus", h, m, s);
  else if (h) snprintf(out, 16, "%luh%02lum", h, m);
  else snprintf(out, 16, "%lum%02lus", (unsigned long)(secs / 60u), s);
}

// Failure rate as tenths or hundredths of a percent (failures * 100 / wire).
inline uint32_t RateHundredths(uint32_t failures, uint32_t on_wire) {
  return on_wire ? uint32_t((uint64_t(failures) * 10000u) / on_wire) : 0;
}

}  // namespace DebugTest
