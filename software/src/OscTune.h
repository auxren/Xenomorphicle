// Oscillator Tune core: a pure state machine, no hardware, no Arduino headers.
//
// The glue holds one CV output at Next().code, waits kSettleMs, takes a
// frequency reading and hands it to OnReading(). The run scans the 11 per-octave
// points to find the span where the oscillator sounds, then walks each span
// point's DAC code until the measured pitch sits on the line through the first
// span point, and extrapolates the rest.
//
// The table points are point_mv apart (1200 on the Xenomorpher, whose pitch path
// is natively 1.2 V/oct). The oscillator takes 1200 mV (Scale::V1_2) or 1000 mV
// (Scale::V1) per octave, so each point is point_mv / that many octaves above the
// one before: whole octaves for a 1.2 V/oct oscillator on the Xenomorpher.
//
// An edge of the span that cannot be tuned is dropped rather than failing the
// run (the top point may need a code past 65535): when the last point, or the
// point just above the base, cannot converge or its code would clamp at 0 or
// 65535, or its CONVERGE readings stay not ok after one retry, the span shrinks
// by that edge and the run goes on; under 2 points left is NO_RANGE (NO_SIGNAL
// for readings). A point inside the span that cannot converge still fails.
#pragma once
#include <stdint.h>
#include "ScopeFreq.h"  // ScopeFreq::Log2, libm-free

namespace OscTune {

constexpr int kPoints = 11;
constexpr double kTolCents = 1.0;
constexpr int kMaxPasses = 8;
constexpr int kScanReads = 2;
constexpr double kScanSpreadCents = 5.0;
// Per code change, before any counter result counts. The oscillator's tune
// lag and the DAC's slew need to die away to well under the 3 cent spread the
// glue then demands (OscTuneGlue kMaxSpreadCents); bench runs on a 258 showed
// 150 ms was too short (owner request 2026-12-04).
constexpr int kSettleMs = 400;

enum class Scale : uint8_t { V1 = 1, V1_2 = 2 };
enum class Phase : uint8_t { IDLE, SCAN, CONVERGE, DONE, FAILED };
enum class Fail : uint8_t { NONE, NO_RANGE, NO_SIGNAL, NO_CONVERGE, ABORTED };

// silent: only meaningful when !ok; true when the glue saw nothing but silence
// (no crossings, or too low for the gate) and no sign of a signal, as opposed to
// an unstable, too quiet or timed-out reading.
struct Reading { bool ok; double hz; bool silent = false; };
struct Request { uint16_t code; };
struct Outcome {
  Fail fail;
  int8_t point;
  int8_t first, last;
  uint16_t table[kPoints];
  // DONE only: every point below the span read no signal at all in the scan
  // (and there is at least one), i.e. the oscillator ran below the counter's
  // floor there. Not set for points lost to instability or to a failed tune.
  bool low_lost;
};

class Run {
 public:
  void Start(const uint16_t plain[kPoints], Scale s, uint16_t point_mv = 1200) {
    for (int k = 0; k < kPoints; ++k) { plain_[k] = plain[k]; out_.table[k] = plain[k]; usable_[k] = false; scan_log_[k] = 0; nosig_[k] = false; }
    oct_per_point_ = (double)(point_mv ? point_mv : 1200) / ((s == Scale::V1) ? 1000.0 : 1200.0);
    out_.fail = Fail::NONE; out_.point = 0; out_.first = -1; out_.last = -1; out_.low_lost = false;
    retried_ = false;
    phase_ = Phase::SCAN;
    pt_ = 0; code_ = plain_[0];
    ResetScanPoint();
  }
  Phase phase() const { return phase_; }
  int point() const { return pt_; }
  Request Next() const { return Request{code_}; }
  const Outcome &outcome() const { return out_; }

  void Abort() {
    if (phase_ == Phase::SCAN || phase_ == Phase::CONVERGE) Fail_(Fail::ABORTED, pt_);
  }

  void OnReading(const Reading &r) {
    if (phase_ == Phase::SCAN) OnScan(r);
    else if (phase_ == Phase::CONVERGE) OnConverge(r);
  }

 private:
  void Fail_(Fail f, int point) { out_.fail = f; out_.point = (int8_t)point; phase_ = Phase::FAILED; }

  void ResetScanPoint() { reads_ = 0; sum_ = 0; lo_ = 0; hi_ = 0; bad_ = false; }

  void OnScan(const Reading &r) {
    if (!r.ok || !(r.hz > 0)) {
      bad_ = true;
      // Silent only when the very first read at the point was: a signal that
      // read fine and then dropped out is not "below the floor".
      if (reads_ == 0 && r.silent) nosig_[pt_] = true;
    } else {
      if (reads_ == 0 || r.hz < lo_) lo_ = r.hz;
      if (reads_ == 0 || r.hz > hi_) hi_ = r.hz;
      sum_ += r.hz;
    }
    ++reads_;
    if (!bad_ && reads_ < kScanReads) return;  // more readings at this point
    if (!bad_) {
      usable_[pt_] = ScopeFreq::kCentsPerOctave * ScopeFreq::Log2(hi_ / lo_) <= kScanSpreadCents;
      scan_log_[pt_] = ScopeFreq::Log2(sum_ / reads_);
    }
    if (pt_ + 1 < kPoints) {
      ++pt_; code_ = plain_[pt_]; ResetScanPoint();
      return;
    }
    EndScan();
  }

  void EndScan() {
    int best_first = -1, best_len = 0;
    for (int k = 0; k < kPoints;) {
      if (!usable_[k]) { ++k; continue; }
      int e = k;
      while (e + 1 < kPoints && usable_[e + 1]) ++e;
      if (e - k + 1 > best_len) { best_len = e - k + 1; best_first = k; }
      k = e + 1;
    }
    if (best_len < 2) { Fail_(Fail::NO_RANGE, -1); return; }
    first_ = best_first; last_ = best_first + best_len - 1;
    out_.first = (int8_t)first_; out_.last = (int8_t)last_;
    base_log_ = scan_log_[first_];
    out_.table[first_] = plain_[first_];
    phase_ = Phase::CONVERGE;
    BeginPoint(first_ + 1);
  }

  // Start converging point k from plain[k], taking its scan reading as the first
  // measurement (it was a real reading at that very code).
  void BeginPoint(int k) {
    pt_ = k; code_ = plain_[k]; passes_ = 0; retried_ = false;
    Evaluate(scan_log_[k]);
  }

  int DcodePerPoint(int k) const {
    return k < kPoints - 1 ? (int)plain_[k + 1] - (int)plain_[k]
                           : (int)plain_[k] - (int)plain_[k - 1];
  }

  void OnConverge(const Reading &r) {
    if (!r.ok || !(r.hz > 0)) {
      // One bad reading (a dropout, a missed gate) gets one more try at the
      // same code; two in a row is no signal.
      if (!retried_) { retried_ = true; return; }
      // At an edge of a span with points to spare this is a point that cannot
      // be tuned, like one that will not converge: drop the edge and go on.
      if (last_ - first_ + 1 > 2 && (pt_ == last_ || pt_ == first_ + 1)) { CannotTune(); return; }
      Fail_(Fail::NO_SIGNAL, pt_);
      return;
    }
    retried_ = false;
    Evaluate(ScopeFreq::Log2(r.hz));
  }

  // pt_ cannot be tuned (no convergence, or its code would clamp). At an edge
  // of the span, drop that edge and carry on; inside the span, fail.
  void CannotTune() {
    if (last_ - first_ + 1 <= 2) { Fail_(Fail::NO_RANGE, pt_); return; }
    if (pt_ == last_) {
      // Every point below the top is already tuned.
      --last_; out_.last = (int8_t)last_;
      Finish();
      return;
    }
    if (pt_ == first_ + 1) {
      // The base and the point above it cannot be made a step apart: drop the
      // base, re-base on the next point (still at its plain code) and start
      // the convergence over from there.
      ++first_; out_.first = (int8_t)first_;
      base_log_ = scan_log_[first_];
      out_.table[first_] = plain_[first_];
      BeginPoint(first_ + 1);
      return;
    }
    Fail_(Fail::NO_CONVERGE, pt_);
  }

  void Evaluate(double measured_log) {
    for (;;) {
      const double target = base_log_ + (double)(pt_ - first_) * oct_per_point_;
      const double err = target - measured_log;
      const double cents = err * ScopeFreq::kCentsPerOctave;
      if (cents < kTolCents && cents > -kTolCents) {
        out_.table[pt_] = code_;
        if (pt_ >= last_) { Finish(); return; }
        ++pt_; code_ = plain_[pt_]; passes_ = 0; retried_ = false;
        measured_log = scan_log_[pt_];
        continue;
      }
      if (passes_ >= kMaxPasses) { CannotTune(); return; }
      ++passes_;
      // err octaves are err / oct_per_point_ points
      const double c = (double)code_ + err / oct_per_point_ * (double)DcodePerPoint(pt_);
      if (c < 0 || c > 65535) { CannotTune(); return; }
      code_ = (uint16_t)(c + 0.5);
      return;
    }
  }

  static uint16_t Clamp(long v) { return (uint16_t)(v < 0 ? 0 : v > 65535 ? 65535 : v); }

  void Finish() {
    const long lo_step = (long)out_.table[first_ + 1] - (long)out_.table[first_];
    for (int k = 0; k < first_; ++k)
      out_.table[k] = Clamp((long)out_.table[first_] - (long)(first_ - k) * lo_step);
    const long hi_step = (long)out_.table[last_] - (long)out_.table[last_ - 1];
    for (int k = last_ + 1; k < kPoints; ++k)
      out_.table[k] = Clamp((long)out_.table[last_] + (long)(k - last_) * hi_step);
    bool lost = first_ > 0;
    for (int k = 0; k < first_; ++k) lost = lost && nosig_[k];
    out_.low_lost = lost;
    phase_ = Phase::DONE;
  }

  uint16_t plain_[kPoints] = {};
  bool usable_[kPoints] = {};
  bool nosig_[kPoints] = {};  // SCAN: the point's reading was silent (no signal at all)
  double scan_log_[kPoints] = {};
  Outcome out_ = {};
  Phase phase_ = Phase::IDLE;
  double oct_per_point_ = 1.0;
  int pt_ = 0, first_ = 0, last_ = 0, passes_ = 0, reads_ = 0;
  uint16_t code_ = 0;
  double base_log_ = 0, sum_ = 0, lo_ = 0, hi_ = 0;
  bool bad_ = false;
  bool retried_ = false;  // CONVERGE: this point already had one bad reading
};

}  // namespace OscTune
