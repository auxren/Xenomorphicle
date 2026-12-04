// Persistence codec for the per-output autotune tables (oscillator Tune).
// Pure: no firmware dependencies, so it is host-testable.
//
// Per channel: one meta word and three point words (4 x 16 bits each, low
// first, the last word holds 3). meta: bits 0-7 magic 0xA7, bit 8 valid,
// bits 16-23 scale (1 = 1 V/oct, 2 = 1.2 V/oct), bits 32-39 format 1.
#pragma once
#include <stdint.h>

namespace TuneStore {

static constexpr uint8_t kMagic = 0xA7;
static constexpr uint8_t kFormat = 1;
static constexpr int kPoints = 11;

struct Words {
  uint64_t meta;
  uint64_t pts[3];
};

inline Words Pack(bool valid, uint8_t scale, const uint16_t pts[kPoints]) {
  Words w;
  w.meta = uint64_t(kMagic) | (uint64_t(valid ? 1 : 0) << 8) |
           (uint64_t(scale) << 16) | (uint64_t(kFormat) << 32);
  for (int i = 0; i < 3; ++i) w.pts[i] = 0;
  for (int i = 0; i < kPoints; ++i) w.pts[i >> 2] |= uint64_t(pts[i]) << ((i & 3) * 16);
  return w;
}

// False (outputs untouched) when the magic or format is wrong.
inline bool Unpack(const Words &w, bool *valid, uint8_t *scale, uint16_t pts[kPoints]) {
  if ((w.meta & 0xff) != kMagic) return false;
  if (((w.meta >> 32) & 0xff) != kFormat) return false;
  *valid = ((w.meta >> 8) & 1) != 0;
  *scale = uint8_t((w.meta >> 16) & 0xff);
  for (int i = 0; i < kPoints; ++i) pts[i] = uint16_t(w.pts[i >> 2] >> ((i & 3) * 16));
  return true;
}

}  // namespace TuneStore
