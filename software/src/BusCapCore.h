// Pure parts of the 200e bus capture: no hardware, host-tested by
// test/test_buscap_core.cpp. Task 1 holds the pad-read maths and the seam;
// the ring, freeze and dump formatter join it with the capture itself.
#pragma once
#include <stdint.h>

namespace BusCap {

constexpr uint32_t kVrefMv = 3300;  // pads sit on 3.3 V, ADC reference is 3.3 V

// Full-scale code for a conversion width; anything unknown means 12 bit.
constexpr uint16_t FullScale(uint8_t bits) {
  return bits == 8 ? 255 : bits == 10 ? 1023 : 4095;
}

// Pad level: a code strictly above half of full scale (1.65 V) reads 1.
constexpr uint8_t PadBit(uint16_t code, uint8_t bits) {
  return code > (FullScale(bits) >> 1) ? 1 : 0;
}

// Code to millivolts on the 3.3 V reference, rounded, clamped to full scale.
constexpr uint16_t CodeToMv(uint16_t code, uint8_t bits) {
  const uint32_t fs = FullScale(bits);
  const uint32_t c = code > fs ? fs : code;
  return uint16_t((c * kVrefMv + fs / 2) / fs);
}

// Seam for the capture (Task 2). While a capture owns the ADCs it installs a
// hook that returns the newest ring sample of a line (0 = SDA, 1 = SCL) as a
// 12-bit code; the pad reads then use it instead of converting. Null = no
// capture running, which is today's behaviour.
using NewestSampleFn = bool (*)(uint8_t line, uint16_t* code);
inline NewestSampleFn g_newest_sample = nullptr;

inline bool Running() { return g_newest_sample != nullptr; }
inline bool NewestSample(uint8_t line, uint16_t* code) {
  return g_newest_sample ? g_newest_sample(line, code) : false;
}

}  // namespace BusCap
