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
  double Point(uint16_t code) const { return ((double)code - 1000.0) / 6000.0; }
  double Volts(uint16_t code) const { return Point(code) * point_v; }
  Reading Read(uint16_t code) {
    ++reads;
    const double p = Point(code);
    const double v = Volts(code);
    if (p < vmin || p > vmax || (silent_after >= 0 && reads > silent_after)) return Reading{false, 0};
    if (stuck) return Reading{true, f0};
    double oct = v * gain / vpo + curve * v * v;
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

static void test_stuck_oscillator_fails_no_converge() {
  Sim s; s.stuck = true; Run r; r.Start(kPlain, Scale::V1_2); Drive(r, s);
  CHECK(r.phase() == Phase::FAILED);
  CHECK(r.outcome().fail == Fail::NO_CONVERGE);
  CHECK(r.outcome().point == r.outcome().first + 1);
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
  test_scale_1v_targets_1v2_octaves_per_point();
  test_point_mv_1000();
  test_unstable_point_splits_span();
  test_one_usable_point_fails_no_range();
  test_stuck_oscillator_fails_no_converge();
  test_silence_mid_run_fails_cleanly();
  test_abort_stops();
  printf("%d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}
