// Host tests for the oscillator Tune state machine (src/OscTune.h).
#include <cstdio>
#include <cmath>
#include <cstdlib>
#include "../src/OscTune.h"

using namespace OscTune;

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static uint16_t kPlain[kPoints];

// A simulated oscillator behind one DAC code. The plain points are point_v volts
// apart (1.2 on the Xenomorpher); the oscillator keeps its own V/oct (vpo).
// vmin, vmax and noisy_point are in points, so a test names the points it means.
struct Sim {
  double vpo = 1.2, gain = 1.0, curve = 0.0, f0 = 110.0;
  double point_v = 1.2;
  double vmin = -1e9, vmax = 1e9;
  int noisy_point = -1; double noise_cents = 0; bool flip = false;
  bool stuck = false; long silent_after = -1; long reads = 0;
  // Reads drop_from .. drop_from + drop_n - 1 (1-based) are not ok: a dropout.
  long drop_from = -1, drop_n = 0;
  // Codes within 0.6 point of stuck_point give one fixed pitch, 60 cents sharp.
  int stuck_point = -1;
  // Off-plain codes (what CONVERGE moves to) within 0.4 point of bad_point read not ok (not silent).
  int bad_point = -1;
  // Codes below 0.25 point read low_oct octaves off the line (a bad base).
  double low_oct = 0;
  double Point(uint16_t code) const { return ((double)code - 1000.0) / 6000.0; }
  double Volts(uint16_t code) const { return Point(code) * point_v; }
  Reading Read(uint16_t code) {
    ++reads;
    const double p = Point(code);
    const double v = Volts(code);
    if (p < vmin || p > vmax || (silent_after >= 0 && reads > silent_after)) return Reading{false, 0, true};
    if (bad_point >= 0 && p != std::floor(p) && std::fabs(p - bad_point) < 0.4) return Reading{false, 0};
    if (drop_from >= 0 && reads >= drop_from && reads < drop_from + drop_n) return Reading{false, 0};
    if (stuck) return Reading{true, f0};
    if (stuck_point >= 0 && std::fabs(p - stuck_point) < 0.6)
      return Reading{true, f0 * std::pow(2.0, stuck_point * point_v * gain / vpo + 0.05)};
    double oct = v * gain / vpo + curve * v * v;
    if (p < 0.25) oct += low_oct;
    if (noisy_point >= 0 && std::fabs(p - noisy_point) < 0.02) {
      flip = !flip;
      oct += (flip ? 0.5 : -0.5) * noise_cents / 1200.0;
    }
    return Reading{true, f0 * std::pow(2.0, oct)};
  }
};

static void Drive(Run &r, Sim &s) {
  for (int guard = 0; guard < 5000 && r.phase() != Phase::DONE && r.phase() != Phase::FAILED; ++guard)
    r.OnReading(s.Read(r.Next().code));
}

// opp: the octaves each point must be above the one before.
static double CentsOff(Sim &s, const Outcome &o, int k, int base_k, double opp) {
  const double base = std::log2(s.Read(o.table[base_k]).hz);
  const double want = base + (double)(k - base_k) * opp;
  return 1200.0 * (std::log2(s.Read(o.table[k]).hz) - want);
}

static void AllWithin1Cent(Sim &s, const Outcome &o, double opp) {
  for (int k = o.first; k <= o.last; ++k) CHECK(std::fabs(CentsOff(s, o, k, o.first, opp)) < 1.0);
}

static void test_perfect_oscillator_keeps_plain_table() {
  Sim s; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
  CHECK(r.phase() == Phase::DONE);
  for (int k = 0; k < kPoints; ++k) CHECK(std::abs((int)r.outcome().table[k] - (int)kPlain[k]) <= 2);
}

static void test_wide_octaves_corrected() {
  Sim s; s.gain = 1.03; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
  CHECK(r.phase() == Phase::DONE);
  CHECK(r.outcome().first == 0 && r.outcome().last == 10);
  CHECK(r.outcome().table[10] != kPlain[10]);
  AllWithin1Cent(s, r.outcome(), 1.0);   // 1.2 V points, 1.2 V/oct: whole octaves
  const double ratio = s.Read(r.outcome().table[10]).hz / s.Read(r.outcome().table[0]).hz;
  CHECK(std::fabs(std::log2(ratio) - 10.0) < 0.001);
}

static void test_curved_top_corrected() {
  Sim s; s.curve = 0.002; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
  CHECK(r.phase() == Phase::DONE);
  AllWithin1Cent(s, r.outcome(), 1.0);
}

static void test_span_found_and_extrapolated() {
  Sim s; s.vmin = 2.0; s.vmax = 8.0; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
  const Outcome &o = r.outcome();
  CHECK(r.phase() == Phase::DONE);
  CHECK(o.first == 2 && o.last == 8);
  CHECK((int)o.table[1] == (int)o.table[2] - ((int)o.table[3] - (int)o.table[2]));
  CHECK((int)o.table[9] == (int)o.table[8] + ((int)o.table[8] - (int)o.table[7]));
  CHECK((int)o.table[0] == (int)o.table[2] - 2 * ((int)o.table[3] - (int)o.table[2]));
  CHECK(o.low_lost);   // points 0 and 1 read no signal: below the counter floor
}

static void test_low_lost_only_for_no_signal_below() {
  {  // whole span usable: nothing lost
    Sim s; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
    CHECK(r.phase() == Phase::DONE && !r.outcome().low_lost);
  }
  {  // bottom points unstable (noisy, not silent): no hint
    Sim s; s.noisy_point = 1; s.noise_cents = 10; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
    CHECK(r.phase() == Phase::DONE && r.outcome().first == 2 && !r.outcome().low_lost);
  }
  {  // top lost to silence, bottom intact: no hint
    Sim s; s.vmax = 8.0; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
    CHECK(r.phase() == Phase::DONE && r.outcome().first == 0 && !r.outcome().low_lost);
  }
  {  // a failed run carries no hint
    Sim s; s.stuck = true; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
    CHECK(r.phase() == Phase::FAILED && !r.outcome().low_lost);
  }
}

// A 1 V/oct oscillator on the Xenomorpher's 1.2 V points: 1.2 octaves per point.
static void test_scale_1v_targets_1v2_octaves_per_point() {
  Sim s; s.vpo = 1.0; s.gain = 1.02; s.f0 = 20.0; Run r; r.Start(kPlain, Scale::V1); Drive(r, s);
  CHECK(r.phase() == Phase::DONE);
  AllWithin1Cent(s, r.outcome(), 1.2);
  const double ratio = s.Read(r.outcome().table[10]).hz / s.Read(r.outcome().table[0]).hz;
  CHECK(std::fabs(std::log2(ratio) - 12.0) < 0.001);
}

// The spacing is a parameter: on 1 V points a 1 V/oct oscillator gets whole
// octaves and a 1.2 V/oct one gets 1/1.2 octave per point.
static void test_point_mv_1000() {
  {
    Sim s; s.point_v = 1.0; s.vpo = 1.0; s.gain = 1.02;
    Run r; r.Start(kPlain, Scale::V1, 1000); Drive(r, s);
    CHECK(r.phase() == Phase::DONE);
    AllWithin1Cent(s, r.outcome(), 1.0);
    const double ratio = s.Read(r.outcome().table[10]).hz / s.Read(r.outcome().table[0]).hz;
    CHECK(std::fabs(std::log2(ratio) - 10.0) < 0.001);
  }
  {
    Sim s; s.point_v = 1.0; s.gain = 1.03;
    Run r; r.Start(kPlain, Scale::V1_2, 1000); Drive(r, s);
    CHECK(r.phase() == Phase::DONE);
    AllWithin1Cent(s, r.outcome(), 1.0 / 1.2);
    CHECK(r.outcome().table[10] != kPlain[10]);
  }
  {  // a perfect oscillator for that spacing keeps the plain table
    Sim s; s.point_v = 1.0; Run r; r.Start(kPlain, Scale::V1_2, 1000); Drive(r, s);
    CHECK(r.phase() == Phase::DONE);
    for (int k = 0; k < kPoints; ++k) CHECK(std::abs((int)r.outcome().table[k] - (int)kPlain[k]) <= 2);
  }
  {  // the wrong spacing for the hardware does move the table: the parameter is live
    Sim s; Run r; r.Start(kPlain, Scale::V1_2, 1000); Drive(r, s);
    CHECK(r.phase() == Phase::DONE);
    CHECK(std::abs((int)r.outcome().table[10] - (int)kPlain[10]) > 1000);
  }
}

static void test_unstable_point_splits_span() {
  {  // tie between 0..4 and 6..10: the first run wins
    Sim s; s.noisy_point = 5; s.noise_cents = 10; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
    CHECK(r.phase() == Phase::DONE);
    CHECK(r.outcome().first == 0 && r.outcome().last == 4);
  }
  {  // 0..2 against 4..10: the longer side
    Sim s; s.noisy_point = 3; s.noise_cents = 10; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
    CHECK(r.phase() == Phase::DONE);
    CHECK(r.outcome().first == 4 && r.outcome().last == 10);
    AllWithin1Cent(s, r.outcome(), 1.0);
  }
}

static void test_one_usable_point_fails_no_range() {
  Sim s; s.vmin = 3.0; s.vmax = 3.0; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
  CHECK(r.phase() == Phase::FAILED);
  CHECK(r.outcome().fail == Fail::NO_RANGE);
}

// Stuck everywhere: every bottom edge is dropped in turn until under 2 points
// are left.
static void test_stuck_oscillator_shrinks_to_no_range() {
  Sim s; s.stuck = true; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
  CHECK(r.phase() == Phase::FAILED);
  CHECK(r.outcome().fail == Fail::NO_RANGE);
}

// A point inside the span that cannot converge still fails the run.
static void test_mid_span_stuck_point_fails_no_converge() {
  Sim s; s.stuck_point = 5; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
  CHECK(r.phase() == Phase::FAILED);
  CHECK(r.outcome().fail == Fail::NO_CONVERGE);
  CHECK(r.outcome().point == 5);
  CHECK(r.outcome().first == 0 && r.outcome().last == 10);
}

// Narrow octaves: the top point needs a code above 65535, so the span loses its
// top point and the run still finishes; the dropped point is extrapolated.
static void test_top_point_past_full_scale_shrinks_span() {
  Sim s; s.gain = 0.9; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
  const Outcome &o = r.outcome();
  CHECK(r.phase() == Phase::DONE);
  CHECK(o.first == 0 && o.last == 9);
  AllWithin1Cent(s, o, 1.0);
  CHECK(o.table[10] == 65535);  // extrapolated past full scale: clamped
}

// The base reads 1.5 octaves low, so the point above it would need a code
// below 0: the base is dropped and the next point becomes the base.
static void test_bottom_point_clamp_drops_base() {
  Sim s; s.low_oct = -1.5; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
  const Outcome &o = r.outcome();
  CHECK(r.phase() == Phase::DONE);
  CHECK(o.first == 1 && o.last == 10);
  AllWithin1Cent(s, o, 1.0);
  CHECK((int)o.table[0] == (int)o.table[1] - ((int)o.table[2] - (int)o.table[1]));
}

// The scan takes kPoints * kScanReads readings; the next is the first CONVERGE one.
static void test_one_bad_converge_reading_recovers() {
  Sim s; s.gain = 1.03; s.drop_from = kPoints * kScanReads + 1; s.drop_n = 1;
  Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
  CHECK(r.phase() == Phase::DONE);
  CHECK(r.outcome().first == 0 && r.outcome().last == 10);
  AllWithin1Cent(s, r.outcome(), 1.0);
}

// Bench 2026-12-05: the top point scans fine but reads not ok while converging.
static void test_unreadable_top_point_shrinks_span() {
  Sim s; s.gain = 1.03; s.bad_point = 10; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
  const Outcome &o = r.outcome();
  CHECK(r.phase() == Phase::DONE);
  CHECK(o.first == 0 && o.last == 9);
  CHECK(!o.low_lost);
  AllWithin1Cent(s, o, 1.0);
}

static void test_unreadable_point_above_base_drops_base() {
  Sim s; s.gain = 1.03; s.bad_point = 1; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
  const Outcome &o = r.outcome();
  CHECK(r.phase() == Phase::DONE);
  CHECK(o.first == 1 && o.last == 10);
  CHECK(!o.low_lost);  // the dropped base read fine in the scan
}

static void test_unreadable_interior_point_fails_no_signal() {
  Sim s; s.gain = 1.03; s.bad_point = 5; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
  CHECK(r.phase() == Phase::FAILED);
  CHECK(r.outcome().fail == Fail::NO_SIGNAL);
  CHECK(r.outcome().point == 5);
}

// With only two points left an unreadable one is NO_SIGNAL, not a shrink.
static void test_unreadable_edge_keeps_two_point_floor() {
  Sim s; s.gain = 1.03; s.vmin = 4.0; s.vmax = 5.0; s.bad_point = 5; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
  CHECK(r.phase() == Phase::FAILED);
  CHECK(r.outcome().fail == Fail::NO_SIGNAL);
  CHECK(r.outcome().point == 5);
}

static void test_silence_mid_run_fails_cleanly() {
  Sim s; s.gain = 1.03; s.silent_after = kPoints * kScanReads + 3; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
  CHECK(r.phase() == Phase::FAILED);
  CHECK(r.outcome().fail == Fail::NO_SIGNAL);
  CHECK(r.outcome().point > r.outcome().first && r.outcome().point <= r.outcome().last);
}

static void test_abort_stops() {
  Sim s; Run r; r.Start(kPlain, Scale::V1_2);
  r.OnReading(s.Read(r.Next().code));
  CHECK(r.phase() == Phase::SCAN);
  r.Abort();
  CHECK(r.phase() == Phase::FAILED);
  CHECK(r.outcome().fail == Fail::ABORTED);
  r.OnReading(s.Read(r.Next().code));  // ignored once failed
  CHECK(r.phase() == Phase::FAILED);
}

int main() {
  for (int k = 0; k < kPoints; ++k) kPlain[k] = (uint16_t)(1000 + k * 6000);
  test_perfect_oscillator_keeps_plain_table();
  test_wide_octaves_corrected();
  test_curved_top_corrected();
  test_span_found_and_extrapolated();
  test_low_lost_only_for_no_signal_below();
  test_scale_1v_targets_1v2_octaves_per_point();
  test_point_mv_1000();
  test_unstable_point_splits_span();
  test_one_usable_point_fails_no_range();
  test_stuck_oscillator_shrinks_to_no_range();
  test_mid_span_stuck_point_fails_no_converge();
  test_top_point_past_full_scale_shrinks_span();
  test_bottom_point_clamp_drops_base();
  test_one_bad_converge_reading_recovers();
  test_unreadable_top_point_shrinks_span();
  test_unreadable_point_above_base_drops_base();
  test_unreadable_interior_point_fails_no_signal();
  test_unreadable_edge_keeps_two_point_floor();
  test_silence_mid_run_fails_cleanly();
  test_abort_stops();
  printf("%d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}
