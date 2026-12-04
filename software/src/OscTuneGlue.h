// The pure parts of the oscillator Tune screen (OscTuneScreen.cpp): the mapping
// of a counter result to a reading, the pacing of readings after a code change,
// and the screen's texts. No hardware, no Arduino headers: host-tested by
// test/test_osc_tune_glue.cpp.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "OscTune.h"
#include "ScopeFreq.h"

namespace OscTuneGlue {

// A counter result is a reading when it is OK and steadier than this (1 sigma).
constexpr double kMaxSigmaCents = 2.0;
// No new counter result this long after the settle: taken as "no signal", so a
// counter that publishes nothing cannot hang the run.
constexpr uint32_t kReadTimeoutMs = 3000;
// The spacing of the DAC table's points on the Xenomorpher: point k is k x 1.2 V
// (CalRoutineMath.h kNodeMv; the calibration record's octave_mv). Handed to the
// run and used for the voltages in the texts.
constexpr int kPointMv = 1200;
constexpr int kLineChars = 21;  // 128 px of 6 px characters
constexpr int kOutputs = 8;

inline OscTune::Reading ToReading(const ScopeFreq::Result &r) {
  const bool ok = r.status == ScopeFreq::Status::OK && r.cents_sigma < kMaxSigmaCents;
  return OscTune::Reading{ok, ok ? r.hz : 0.0};
}

// When to hand the run a reading. After the held code changes (Restart), nothing
// is taken for OscTune::kSettleMs, and the counter's sequence number is noted at
// that moment. A result describes the gate BEFORE its publication, so the first
// result newer than that one is dropped as well: its gate, whatever its length,
// may have begun before the settle ended or even before the code changed. The
// counter's gates follow one another, so the second newer result was measured
// entirely after the settle; that one is the reading. Further readings at the
// same code (the scan takes two per point) are simply the next newer results.
// Times are millis(): unsigned differences, so a wrap is harmless.
class Pacer {
 public:
  enum class Take : uint8_t { WAIT, READING, TIMEOUT };

  void Restart(uint32_t now_ms) { t_code_ = now_ms; settled_ = false; skip_ = true; }

  // have/seq: ScopeFreqSvc::Read()'s return and the result's seq.
  Take Step(uint32_t now_ms, bool have, uint32_t seq) {
    if (!settled_) {
      if (now_ms - t_code_ < (uint32_t)OscTune::kSettleMs) return Take::WAIT;
      settled_ = true;
      have_base_ = have; base_seq_ = seq; t_wait_ = now_ms;
      return Take::WAIT;
    }
    if (have && (!have_base_ || seq != base_seq_)) {
      have_base_ = true; base_seq_ = seq; t_wait_ = now_ms;
      if (skip_) { skip_ = false; return Take::WAIT; }  // its gate straddles the settle
      return Take::READING;
    }
    if (now_ms - t_wait_ >= kReadTimeoutMs) { t_wait_ = now_ms; return Take::TIMEOUT; }
    return Take::WAIT;
  }

 private:
  uint32_t t_code_ = 0, t_wait_ = 0, base_seq_ = 0;
  bool settled_ = false, have_base_ = false, skip_ = true;
};

inline char OutLetter(int label) {
  return (char)('A' + (label < 0 ? 0 : label >= kOutputs ? kOutputs - 1 : label));
}

// autotune_scale code -> text; nullptr for 0 (none) and anything unknown.
inline const char *ScaleText(uint8_t scale) {
  return scale == (uint8_t)OscTune::Scale::V1_2 ? "1.2 V/oct"
       : scale == (uint8_t)OscTune::Scale::V1 ? "1 V/oct" : nullptr;
}

inline int ClampPoint(int point) {
  return point < 0 ? 0 : point >= OscTune::kPoints ? OscTune::kPoints - 1 : point;
}

// The voltage of a table point: "6.0", "7.2"; without tenths forced, "6".
inline void PointVolts(char *out, size_t n, int point, bool tenths) {
  const int t = (ClampPoint(point) * kPointMv + 50) / 100;
  if (tenths || t % 10) snprintf(out, n, "%d.%d", t / 10, t % 10);
  else snprintf(out, n, "%d", t / 10);
}

// "Tuned 2.4-9.6 V"
inline void SpanText(char *out, size_t n, int first, int last) {
  char a[8], b[8];
  PointVolts(a, sizeof a, first, true);
  PointVolts(b, sizeof b, last, true);
  snprintf(out, n, "Tuned %s-%s V", a, b);
}

// A failed run in lines of at most kLineChars: the reason, and the point where
// it has one ("No signal at 7.2 V", "No lock at 10.8 V"). Every text fits the
// first line today; the second line is the safety net for a longer wording.
struct Lines { char a[32]; char b[32]; };
inline void FailLines(OscTune::Fail f, int point, Lines *o) {
  const char *reason = "";
  bool placed = false;
  switch (f) {
    case OscTune::Fail::NONE: break;
    case OscTune::Fail::NO_RANGE: reason = "No usable range"; break;
    case OscTune::Fail::NO_SIGNAL: reason = "No signal"; placed = true; break;
    case OscTune::Fail::NO_CONVERGE: reason = "No lock"; placed = true; break;
    case OscTune::Fail::ABORTED: reason = "Stopped"; break;
  }
  o->b[0] = 0;
  if (!placed || point < 0) { snprintf(o->a, sizeof o->a, "%s", reason); return; }
  char v[8], where[16];
  PointVolts(v, sizeof v, point, true);
  snprintf(where, sizeof where, "at %s V", v);
  if ((int)(strlen(reason) + 1 + strlen(where)) <= kLineChars) {
    snprintf(o->a, sizeof o->a, "%s %s", reason, where);
  } else {
    snprintf(o->a, sizeof o->a, "%s", reason);
    snprintf(o->b, sizeof o->b, "%s", where);
  }
}

// What the output carries now: "A tuned at 1.2 V/oct", "A tuned" (a table with
// no recorded scale, e.g. from the References autotuner), "A not tuned".
inline void StateText(char *out, size_t n, int label, bool valid, uint8_t scale) {
  const char *s = ScaleText(scale);
  if (!valid) snprintf(out, n, "%c not tuned", OutLetter(label));
  else if (s) snprintf(out, n, "%c tuned at %s", OutLetter(label), s);
  else snprintf(out, n, "%c tuned", OutLetter(label));
}

// How a Tune screen interaction ended, as reported to its host.
enum class RunEnd : uint8_t { DONE, FAILED, ABORTED, CLEARED };

// What the host app's per-output "Tuning" I/O setting becomes. A stored tune
// switches that output's correction on, Clear switches it off (spec: "a
// successful Tune switches that output's autotune on; Clear switches it off");
// a failed or stopped run stored nothing and leaves the setting alone.
// kAuto/kOff are the setting's values (OC_io_settings.h autotune_enable_strings:
// 0 = Off, 1 = Auto).
constexpr int kTuningOff = 0;
constexpr int kTuningAuto = 1;
struct TuningChange { bool apply; int value; };
inline TuningChange TuningAfter(RunEnd e) {
  switch (e) {
    case RunEnd::DONE: return TuningChange{true, kTuningAuto};
    case RunEnd::CLEARED: return TuningChange{true, kTuningOff};
    default: return TuningChange{false, 0};
  }
}

}  // namespace OscTuneGlue
