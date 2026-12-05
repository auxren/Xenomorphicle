// Pure parts of the BusDebug API (BusDebug.h): the counter snapshot, the ALF
// event sequence and the pulse gate an app derives from it, the two test
// frames, and the holder-level helper. No hardware: host-tested by
// test/test_bus_debug.cpp. Spec: docs/superpowers/specs/2026-12-04-debug-app-design.md.
#pragma once
#include <stdint.h>

#include "BusCapCore.h"

// HolderMv is main-loop code and not small: out of ITCM on the module.
#ifdef FLASHMEM
#define BUSDEBUG_COLD FLASHMEM
#else
#define BUSDEBUG_COLD
#endif

namespace BusDebug {

// ---- counters and pads --------------------------------------------------------
struct Snapshot {
  uint32_t etx_ok, etx_nack, etx_alf, etx_tmo, etx_fef, etx_other, fef_stale;
  uint32_t bus_stuck, bus_recovered;
  uint16_t sda_mv, scl_mv;     // pad levels, ADC read on the 3.3 V reference
  uint8_t sda, scl;            // 0/1 (above 1.65 V reads 1; a failed read reads 1, as the bus code does)
  bool pads_ok;                // false: a pad read failed (mv 0, level 1)
};

// ---- ALF event sequence --------------------------------------------------------
// Bumped on every ALF (the ALF branch of etx()) and at the start of every
// stuck-recovery. Written from the main loop only (both call sites are loop
// context), read from anywhere including the core ISR; the write is one store
// and nothing else: no DAC, no Serial, no FLASHMEM call.
inline volatile uint32_t g_alf_seq = 0;
inline void NoteAlf() { g_alf_seq = g_alf_seq + 1; }
inline uint32_t AlfSeq() { return g_alf_seq; }

// True when seq has moved past *seen, and *seen is brought up to it (several
// events since the last look count as one).
inline bool SeqAdvanced(uint32_t seq, uint32_t* seen) {
  if (seq == *seen) return false;
  *seen = seq;
  return true;
}

// The 1 ms scope pulse, as a pure gate for the app's own ISR / output path:
//   AlfPulse p;  p.Reset(BusDebug::AlfSeq());          // on Resume: old events never pulse
//   in the ~60 us output pass:  high = p.Tick(BusDebug::AlfSeq(), micros());
// An event while a pulse is high restarts it. Latency is the pass period.
constexpr uint32_t kPulseUs = 1000;
struct AlfPulse {
  uint32_t seen = 0, start_us = 0;
  bool high = false;
  void Reset(uint32_t seq) { seen = seq; high = false; }
  bool Tick(uint32_t seq, uint32_t now_us) {
    if (SeqAdvanced(seq, &seen)) { start_us = now_us; high = true; }
    else if (high && uint32_t(now_us - start_us) >= kPulseUs) high = false;
    return high;
  }
};

// ---- the two test frames --------------------------------------------------------
// General call, [nBytes=8][dest 00][src 22][cmd 0F][98|88][00][3C][64|00][00].
constexpr uint8_t kTestFrameLen = 9;
inline const uint8_t* TestFrame(bool note_on) {
  static const uint8_t kOn[kTestFrameLen]  = {0x08, 0x00, 0x22, 0x0F, 0x98, 0x00, 0x3C, 0x64, 0x00};
  static const uint8_t kOff[kTestFrameLen] = {0x08, 0x00, 0x22, 0x0F, 0x88, 0x00, 0x3C, 0x00, 0x00};
  return note_on ? kOn : kOff;
}

// ---- holder level ---------------------------------------------------------------
// The median SDA level of the hold after the trigger: the lowest stable SDA
// level in the post-trigger window [trig, n). Stable = a run of at least
// kHoldMinRun consecutive samples whose spread (max - min) is within
// kHoldBandMv; the window is cut into such runs left to right. Of the runs
// long enough, the one with the lowest mean wins, and its median is returned
// (mV, 3.3 V reference). A bus that never leaves idle returns the idle level;
// kNoHolder only when no run is long enough (empty, or all noise / edges).
// packed: the record's samples (BusCap::Unpack), r.n pairs.
constexpr int32_t kNoHolder = -1;
constexpr uint16_t kHoldBandMv = 150;
constexpr uint16_t kHoldMinRun = 8;   // samples; 8 us at 1 MHz

BUSDEBUG_COLD inline int32_t HolderMv(const BusCap::Record& r, const uint8_t* packed) {
  if (!r.filled || !packed || r.trig >= r.n) return kNoHolder;
  const uint8_t bits = r.bits;
  uint32_t best_start = 0, best_len = 0, best_sum = 0;   // best run: lowest mean
  uint32_t i = r.trig;
  while (i < r.n) {
    uint16_t sda = 0, scl = 0;
    BusCap::Unpack(packed + BusCap::kPackedBytes * i, &sda, &scl);
    uint16_t lo = BusCap::CodeToMv(sda, bits), hi = lo;
    uint32_t sum = sda, j = i + 1;
    for (; j < r.n; ++j) {
      BusCap::Unpack(packed + BusCap::kPackedBytes * j, &sda, &scl);
      const uint16_t mv = BusCap::CodeToMv(sda, bits);
      const uint16_t nlo = mv < lo ? mv : lo, nhi = mv > hi ? mv : hi;
      if (nhi - nlo > kHoldBandMv) break;
      lo = nlo;
      hi = nhi;
      sum += sda;
    }
    const uint32_t len = j - i;
    // lower mean wins: sum/len < best_sum/best_len, cross-multiplied
    if (len >= kHoldMinRun && (best_len == 0 || uint64_t(sum) * best_len < uint64_t(best_sum) * len)) {
      best_start = i;
      best_len = len;
      best_sum = sum;
    }
    i = j;
  }
  if (!best_len) return kNoHolder;

  // median code of the best run, by histogram on a 10-bit scale (exact for the
  // 10-bit capture; a 12-bit record loses its two low bits)
  const uint8_t shift = bits > 10 ? uint8_t(bits - 10) : 0;
  uint16_t hist[1024] = {};
  for (uint32_t k = 0; k < best_len; ++k) {
    uint16_t sda = 0, scl = 0;
    BusCap::Unpack(packed + BusCap::kPackedBytes * (best_start + k), &sda, &scl);
    ++hist[(sda >> shift) & 1023];
  }
  uint32_t seen = 0, bin = 0;
  const uint32_t mid = (best_len + 1) / 2;   // the lower median of an even run
  for (; bin < 1024; ++bin) {
    seen += hist[bin];
    if (seen >= mid) break;
  }
  const uint16_t code = uint16_t((bin << shift) | (shift ? (1u << (shift - 1)) : 0));
  return BusCap::CodeToMv(code, bits);
}

// The last frozen record, for the UI.
struct CaptureInfo {
  bool armed;        // the ring is running (the hardware is held)
  bool valid;        // a record exists
  BusCap::Cause cause;
  uint32_t age_ms;   // since its trigger
  int32_t holder_mv; // HolderMv() of it, kNoHolder if none (or not asked for)
  uint32_t stamp;    // the record's trigger time (ms): changes when the record does
};

}  // namespace BusDebug
