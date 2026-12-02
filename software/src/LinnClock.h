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
};

constexpr uint32_t kClockTimeoutTicks = 33334;  // 2 s at 16.667 kHz

class ClockFromLinn {
public:
  void OnRealtime(uint8_t status, uint32_t now) {
    switch (status) {
      case 0xF8: pulse_t_ = now; pulse_valid_ = true; break;
      case 0xFA: case 0xFB: run_ = true; break;
      case 0xFC: run_ = false; break;
      default: break;
    }
  }
  bool Pulse(uint32_t now) const {
    return pulse_valid_ && (uint32_t)(now - pulse_t_) < kPulseTicks;
  }
  bool Run() const { return run_; }
private:
  uint32_t pulse_t_ = 0;
  bool pulse_valid_ = false;
  bool run_ = false;
};

class ClockFromBuchla {
public:
  void SetDiv(uint8_t tr_div) {
    n_ = tr_div == 0 ? 24 : tr_div == 1 ? 12 : 6;
  }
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
