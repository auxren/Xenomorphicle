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
// No new counter result this long after the last one (or the settle): taken as
// "no signal", so a counter that publishes nothing cannot hang the run. The
// longest gate used is SLOW, 1 s (ScopeFreqService.h), so 3 s is three gates.
constexpr uint32_t kReadTimeoutMs = 3000;
// A reading is the average of kWindow consecutive OK counter results (4 is the
// fewest that give a spread worth testing and still cost only 0.4 s at the FAST
// gate); the window slides over up to kMaxResults results (kWindow more than
// the first window) before the point is given up as unstable.
constexpr int kWindow = 4;
constexpr int kMaxResults = 8;
// The window is accepted when max-min of its results is within this. The
// counter's own limit is 2 cents (1 sigma, kMaxSigmaCents). A 2 hour bench run
// on a 258 (SLOW gate, docs/bench-evidence/unattended-1204) measured the
// reading-to-reading jitter of a healthy oscillator at median 0.42 cent, p95
// 1.16 cents; the max-min of 4 such readings therefore passed 2 cents now and
// then and healthy points were called unstable. 3 cents clears that p95 spread
// while the mean (of 4) still lands well inside the 1 cent convergence
// tolerance (OscTune::kTolCents), and a still-drifting oscillator (tens of
// cents) fails.
constexpr double kMaxSpreadCents = 3.0;
// A point's whole budget from the end of the settle: the straddle result and
// kMaxResults results at the SLOW gate (1 s each) is 9 s, plus margin.
constexpr uint32_t kPointTimeoutMs = 12000;
// Below this the FAST gate (0.1 s, ScopeFreqService.h) holds fewer than six
// cycles, too coarse for the counter's sigma limit; the SLOW gate (1 s) then
// holds at least 60. IN L cannot count below 10 Hz at all (max_period 4800).
constexpr double kSlowBelowHz = 60.0;
// The spacing of the DAC table's points on the Xenomorpher: point k is k x 1.2 V
// (CalRoutineMath.h kNodeMv; the calibration record's octave_mv). Handed to the
// run and used for the voltages in the texts.
constexpr int kPointMv = 1200;
constexpr int kLineChars = 21;  // 128 px of 6 px characters
constexpr int kOutputs = 8;

// Counter statuses that mean "nothing to count": silence, or below what the gate
// can count. TOO_QUIET, LOST, UNSTABLE etc. say there is a signal.
inline bool IsSilentStatus(ScopeFreq::Status st) {
  return st == ScopeFreq::Status::NO_SIGNAL || st == ScopeFreq::Status::TOO_FEW;
}

inline OscTune::Reading ToReading(const ScopeFreq::Result &r) {
  const bool ok = r.status == ScopeFreq::Status::OK && r.cents_sigma < kMaxSigmaCents;
  return OscTune::Reading{ok, ok ? r.hz : 0.0};
}

// When to take a counter result at all. After the held code changes (Restart), nothing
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
  // A reading (or a timeout) was handed to the run: the next one at the same
  // code starts its own budget. No settle, no skip.
  void Delivered(uint32_t now_ms) { t_wait_ = now_ms; t_pt_ = now_ms; }

  // have/seq: ScopeFreqSvc::Read()'s return and the result's seq.
  Take Step(uint32_t now_ms, bool have, uint32_t seq) {
    if (!settled_) {
      if (now_ms - t_code_ < (uint32_t)OscTune::kSettleMs) return Take::WAIT;
      settled_ = true;
      have_base_ = have; base_seq_ = seq; t_wait_ = now_ms; t_pt_ = now_ms;
      return Take::WAIT;
    }
    // The point's budget holds even while results keep arriving.
    if (now_ms - t_pt_ >= kPointTimeoutMs) {
      if (have) { have_base_ = true; base_seq_ = seq; }
      t_wait_ = now_ms; t_pt_ = now_ms; return Take::TIMEOUT;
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
  uint32_t t_code_ = 0, t_wait_ = 0, t_pt_ = 0, base_seq_ = 0;
  bool settled_ = false, have_base_ = false, skip_ = true;
};

// Which gate to measure with: SLOW while the last good frequency is unknown or
// below kSlowBelowHz. The scan climbs from the lowest point, so the lowest
// frequency is measured with SLOW from the start.
inline bool WantSlowGate(bool have_hz, double last_hz) {
  return !have_hz || last_hz < kSlowBelowHz;
}

// The frequency the gate for `point` is chosen from: what that very point was
// last heard at (hz[point] > 0; the scan heard every point, and CONVERGE and a
// re-base return to points it heard), else the last good frequency anywhere.
// Not the last one alone: the scan ends at the top, so the first CONVERGE point
// at the bottom would otherwise be measured with the FAST gate.
inline double GateHz(const double *hz, int n, int point, double last_hz) {
  return (point >= 0 && point < n && hz[point] > 0) ? hz[point] : last_hz;
}

// 2^d for |d| < 0.01 octave (a window spread is at most a few cents): the
// series to the fourth term is good to 1e-12 there, without libm's exp2.
inline double Exp2Small(double d) {
  const double x = d * 0.69314718055994531;
  return 1.0 + x * (1.0 + x * (1.0 / 2 + x * (1.0 / 6 + x * (1.0 / 24))));
}

// Turns a stream of counter results into one Reading: the mean of kWindow
// consecutive OK results (mean taken in the log domain) when their spread is
// within kMaxSpreadCents. A result that is not OK breaks the run of OK ones; the
// window then starts again. After kMaxResults results, or three results in a
// row that are not OK (nothing to wait for: silence), the point is given up.
class Averager {
 public:
  enum class Out : uint8_t { MORE, READING, BAD };

  void Reset() { n_ = 0; total_ = 0; bad_run_ = 0; only_silent_ = true; }

  Out Add(const ScopeFreq::Result &r) {
    ++total_;
    const OscTune::Reading rd = ToReading(r);
    if (rd.ok || !IsSilentStatus(r.status)) only_silent_ = false;
    if (!rd.ok || !(rd.hz > 0)) {
      n_ = 0;
      if (++bad_run_ >= 3) return Fail();
    } else {
      bad_run_ = 0;
      if (n_ == kWindow) { for (int i = 1; i < kWindow; ++i) hz_[i - 1] = hz_[i]; n_ = kWindow - 1; }
      hz_[n_++] = rd.hz;
      if (n_ == kWindow) {
        double lo = hz_[0], hi = hz_[0], ref = hz_[0], sum = 0;
        for (int i = 0; i < kWindow; ++i) {
          if (hz_[i] < lo) lo = hz_[i];
          if (hz_[i] > hi) hi = hz_[i];
        }
        if (ScopeFreq::kCentsPerOctave * ScopeFreq::Log2(hi / lo) <= kMaxSpreadCents) {
          for (int i = 0; i < kWindow; ++i) sum += ScopeFreq::Log2(hz_[i] / ref);
          mean_ = OscTune::Reading{true, ref * Exp2Small(sum / kWindow)};
          Reset();
          return Out::READING;
        }
      }
    }
    return total_ >= kMaxResults ? Fail() : Out::MORE;
  }

  // Valid after Add() returned READING (ok) or BAD (not ok).
  const OscTune::Reading &reading() const { return mean_; }

 private:
  Out Fail() { const bool sil = only_silent_; mean_ = OscTune::Reading{false, 0.0, sil}; Reset(); return Out::BAD; }
  double hz_[kWindow] = {};
  OscTune::Reading mean_ = {false, 0.0};
  int n_ = 0, total_ = 0, bad_run_ = 0;
  bool only_silent_ = true;  // every result since Reset was a silent status
};

inline char OutLetter(int label) {
  return (char)('A' + (label < 0 ? 0 : label >= kOutputs ? kOutputs - 1 : label));
}

// autotune_scale code -> text; nullptr for 0 (none) and anything unknown.
inline const char *ScaleText(uint8_t scale) {
  return scale == (uint8_t)OscTune::Scale::V1_2 ? "1.2 V/oct"
       : scale == (uint8_t)OscTune::Scale::V1 ? "1 V/oct" : nullptr;
}

// The result screen's two-line hint when the bottom of the span was lost to
// "no signal" (OscTune::Outcome::low_lost): nullptr when there is none to give.
inline const char *LowHintLine(const OscTune::Outcome &o, int line) {
  if (!o.low_lost) return nullptr;
  return line == 0 ? "LOW POINTS < 10 Hz" : "TURN OSC UP 1-2 OCT";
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

}  // namespace OscTuneGlue
