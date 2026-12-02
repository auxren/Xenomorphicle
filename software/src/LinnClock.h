// Clock bridge for the LinnStrument app: MIDI realtime -> Buchla pulse/run
// levels, and Buchla clock pulses -> MIDI clock/start/stop counts.
// Header-only, allocation-free, no Arduino includes (Tick/OnPulse run in the
// 16.6 kHz ISR; the loop compares the due counters to its own sent counts).
#pragma once
#include <stdint.h>
#include "LinnEngine.h"

namespace linn {

enum ClockMode : uint8_t { CLOCK_OFF, CLOCK_FROM_LINN, CLOCK_FROM_BUCHLA };

struct ClockSettings {
  ClockMode mode = CLOCK_OFF;
  uint8_t clock_out = 7;
  uint8_t run_out = 8;   // 8 = none
  uint8_t tr_in = 0;
  uint8_t tr_div = 2;    // 0=1/4 (24 clk), 1=1/8 (12), 2=1/16 (6)
  uint8_t linn_div = 2;  // From Linn: one pulse per 24 / 12 / 6 clocks, as tr_div
};

// MIDI clocks per pulse for a tr_div / linn_div value.
inline uint8_t ClocksPerPulse(uint8_t div) {
  return div == 0 ? 24 : div == 1 ? 12 : 6;
}

// The loop's sent count, moved up so no more than max_backlog clocks are still
// owed: a long stall must not end in a burst of stale clocks.
inline uint32_t ClampBacklog(uint32_t sent, uint32_t due, uint32_t max_backlog) {
  return (uint32_t)(due - sent) > max_backlog ? due - max_backlog : sent;
}

constexpr uint32_t kClockTimeoutTicks = 33334;  // 2 s at 16.667 kHz

// One pulse per N MIDI clocks (the first clock of each group, so the first
// clock after Start / Continue is a downbeat), plus a run level. The pulse is
// kPulseTicks long, or half the measured group period if that is shorter, so
// it always falls between pulses at fast tempos.
class ClockFromLinn {
public:
  void SetDiv(uint8_t div) { n_ = ClocksPerPulse(div); }
  void Reset() {
    run_ = false; pulse_valid_ = false; count_ = 0; len_ = kPulseTicks;
  }
  void OnRealtime(uint8_t status, uint32_t now) {
    switch (status) {
      case 0xF8:
        if (count_ == 0) {
          if (pulse_valid_) {
            const uint32_t half = (uint32_t)(now - pulse_t_) / 2;
            len_ = half < kPulseTicks ? half : kPulseTicks;
          }
          pulse_t_ = now; pulse_valid_ = true;
        }
        if (++count_ >= n_) count_ = 0;
        break;
      case 0xFA: case 0xFB: run_ = true; count_ = 0; break;
      case 0xFC: run_ = false; break;
      default: break;
    }
  }
  bool Pulse(uint32_t now) const {
    return pulse_valid_ && (uint32_t)(now - pulse_t_) < len_;
  }
  bool Run() const { return run_; }
private:
  uint32_t pulse_t_ = 0, len_ = kPulseTicks;
  uint8_t n_ = 6, count_ = 0;
  bool pulse_valid_ = false;
  bool run_ = false;
};

class ClockFromBuchla {
public:
  void SetDiv(uint8_t tr_div) { n_ = ClocksPerPulse(tr_div); }
  // Leave the mode: go idle without counting a Stop (the loop sends its own),
  // so the next pulse is a fresh Start. The due counters stay monotonic.
  void Reset() { idle_ = true; target_ = released_ = 0; }
  // First pulse after idle: Start + exactly 1 clock. Later pulses: N clocks
  // spread over the measured period, released by Tick. A pulse that arrives
  // before the previous period finished releases its remainder at once.
  void OnPulse(uint32_t now) {
    if (idle_) {
      idle_ = false;
      starts_ = starts_ + 1;
      clocks_ = clocks_ + 1;
      target_ = 1; released_ = 1; period_ = 0;
    } else {
      if (released_ < target_) clocks_ = clocks_ + (target_ - released_);
      period_ = now - pulse_t_;
      target_ = n_;
      released_ = 1;
      clocks_ = clocks_ + 1;
    }
    pulse_t_ = now;
  }
  void Tick(uint32_t now) {
    if (idle_) return;
    uint32_t el = now - pulse_t_;
    while (released_ < target_ &&
           el >= (uint32_t)(((uint64_t)released_ * period_) / target_)) {
      released_++;
      clocks_ = clocks_ + 1;
    }
    if (el >= kClockTimeoutTicks) {
      stops_ = stops_ + 1;
      idle_ = true;
    }
  }
  uint32_t ClocksDue() const { return clocks_; }
  uint32_t StartsDue() const { return starts_; }
  uint32_t StopsDue() const { return stops_; }
private:
  volatile uint32_t clocks_ = 0, starts_ = 0, stops_ = 0;  // ISR writes, loop reads
  uint32_t pulse_t_ = 0, period_ = 0;
  uint8_t n_ = 6, target_ = 0, released_ = 0;
  bool idle_ = true;
};

}  // namespace linn
