#pragma once
// Plain single-producer / single-consumer MIDI message queue for the
// LinnStrument app. BSP-free and host-tested (test/test_linn_rxring.cpp).
//
// Deliberately NOT MidiTxRing: that one merges a queued controller with the
// same status+data1 in place, which is right for a bus transmit queue where
// only the newest level matters, and wrong here. An RPN burst is
// CC101=0, CC100=0, CC6=24, CC101=127, CC100=127; coalescing folds the
// trailing null-RPN into the first two slots, so the engine sees "RPN null"
// before CC6 and takes the data entry for Fader 6. Order is the message.
//
// The producer (Loop) masks interrupts around push(); the consumer is the
// ISR, which needs no mask. A full ring drops the NEWEST message and counts it.
#include <stdint.h>

struct LinnRxRing {
  static const uint8_t kSize = 128;   // power of two, <= 128 for uint8 indices

  uint32_t q[kSize];
  volatile uint8_t w, r;
  uint32_t dropped, high_water;

  void reset() {
    w = r = 0;
    dropped = high_water = 0;
    for (uint8_t i = 0; i < kSize; ++i) q[i] = 0;
  }
  uint8_t pending() const { return (uint8_t)(w - r); }

  bool push(uint8_t status, uint8_t d1, uint8_t d2) {
    if (pending() >= kSize) { ++dropped; return false; }
    q[w & (kSize - 1)] = (uint32_t)status | ((uint32_t)d1 << 8) | ((uint32_t)d2 << 16);
    w = (uint8_t)(w + 1);
    const uint8_t d = pending();
    if (d > high_water) high_water = d;
    return true;
  }
  bool peek(uint32_t &out) const {
    if (r == w) return false;
    out = q[r & (kSize - 1)];
    return true;
  }
  void pop() { if (r != w) r = (uint8_t)(r + 1); }
};
