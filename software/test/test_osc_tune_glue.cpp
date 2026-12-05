// Host tests for the Tune screen's pure parts (src/OscTuneGlue.h).
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <fstream>
#include <sstream>
#include <string>
#include "../src/OscTuneGlue.h"

using namespace OscTuneGlue;

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static ScopeFreq::Result result(ScopeFreq::Status st, double hz, double sigma) {
  ScopeFreq::Result r;
  r.status = st; r.hz = hz; r.cents_sigma = sigma;
  return r;
}

static void test_reading_needs_ok_and_low_sigma() {
  OscTune::Reading a = ToReading(result(ScopeFreq::Status::OK, 440.0, 0.1));
  CHECK(a.ok); CHECK(a.hz == 440.0);
  CHECK(ToReading(result(ScopeFreq::Status::OK, 440.0, 1.99)).ok);
  CHECK(!ToReading(result(ScopeFreq::Status::OK, 440.0, 2.0)).ok);   // the limit itself is out
  CHECK(!ToReading(result(ScopeFreq::Status::OK, 440.0, 50.0)).ok);
  // UNSTABLE carries an hz (shown dimmed by the Scope): it must not become a reading
  OscTune::Reading u = ToReading(result(ScopeFreq::Status::UNSTABLE, 440.0, 0.1));
  CHECK(!u.ok); CHECK(u.hz == 0.0);
  CHECK(!ToReading(result(ScopeFreq::Status::NO_SIGNAL, 0, 0)).ok);
  CHECK(!ToReading(result(ScopeFreq::Status::TOO_QUIET, 0, 0)).ok);
  CHECK(!ToReading(result(ScopeFreq::Status::WARMING, 0, 0)).ok);
}

static const uint32_t S = (uint32_t)OscTune::kSettleMs;

static void test_pacer_waits_for_settle_then_a_newer_result() {
  Pacer p;
  p.Restart(1000);
  // results arriving during the settle are never taken, however new
  CHECK(p.Step(1000, true, 5) == Pacer::Take::WAIT);
  CHECK(p.Step(1000 + S / 2, true, 6) == Pacer::Take::WAIT);
  CHECK(p.Step(1000 + S - 1, true, 7) == Pacer::Take::WAIT);
  // the settle ends: seq 7 is what was there, it is the baseline, not a reading
  CHECK(p.Step(1000 + S, true, 7) == Pacer::Take::WAIT);
  CHECK(p.Step(1000 + S + 50, true, 7) == Pacer::Take::WAIT);
  // seq 8's gate began before the settle ended: dropped
  CHECK(p.Step(1000 + S + 60, true, 8) == Pacer::Take::WAIT);
  CHECK(p.Step(1000 + S + 150, true, 8) == Pacer::Take::WAIT);
  CHECK(p.Step(1000 + S + 160, true, 9) == Pacer::Take::READING);
  // the same result is not taken twice; the next one is
  CHECK(p.Step(1000 + S + 161, true, 9) == Pacer::Take::WAIT);
  CHECK(p.Step(1000 + S + 260, true, 10) == Pacer::Take::READING);
}

// A 1 s gate: the first result after the settle was measured mostly at the
// previous code. It must not be taken however long after the settle it arrives.
static void test_pacer_drops_the_result_whose_gate_straddles_the_settle() {
  Pacer p;
  p.Restart(10000);
  CHECK(p.Step(10000 + S, true, 20) == Pacer::Take::WAIT);
  CHECK(p.Step(10001 + S, true, 21) == Pacer::Take::WAIT);   // straddles
  CHECK(p.Step(11000 + S, true, 21) == Pacer::Take::WAIT);
  CHECK(p.Step(11001 + S, true, 22) == Pacer::Take::READING);
  p.Restart(20000);
  CHECK(p.Step(20000 + S / 2, true, 25) == Pacer::Take::WAIT);
  CHECK(p.Step(20000 + S, true, 25) == Pacer::Take::WAIT);
  CHECK(p.Step(20000 + S + 50, true, 26) == Pacer::Take::WAIT);
  CHECK(p.Step(20000 + S + 150, true, 27) == Pacer::Take::READING);
}

static void test_pacer_restart_settles_again() {
  Pacer p;
  p.Restart(0);
  CHECK(p.Step(S, true, 1) == Pacer::Take::WAIT);
  CHECK(p.Step(S + 10, true, 2) == Pacer::Take::WAIT);
  CHECK(p.Step(S + 110, true, 3) == Pacer::Take::READING);
  p.Restart(S + 110);
  CHECK(p.Step(S + 150, true, 4) == Pacer::Take::WAIT);       // new, but inside the settle
  CHECK(p.Step(2 * S + 110, true, 4) == Pacer::Take::WAIT);   // baseline
  CHECK(p.Step(2 * S + 120, true, 5) == Pacer::Take::WAIT);   // dropped again
  CHECK(p.Step(2 * S + 220, true, 6) == Pacer::Take::READING);
}

static void test_pacer_first_result_ever() {
  Pacer p;
  p.Restart(0);
  CHECK(p.Step(S, false, 0) == Pacer::Take::WAIT);
  CHECK(p.Step(S + 50, false, 0) == Pacer::Take::WAIT);
  CHECK(p.Step(S + 110, true, 0) == Pacer::Take::WAIT);   // the first ever: dropped
  CHECK(p.Step(S + 111, true, 0) == Pacer::Take::WAIT);
  CHECK(p.Step(S + 210, true, 1) == Pacer::Take::READING);
}

static void test_pacer_times_out_and_keeps_going() {
  Pacer p;
  p.Restart(0);
  CHECK(p.Step(S, true, 4) == Pacer::Take::WAIT);
  CHECK(p.Step(S + kReadTimeoutMs - 1, true, 4) == Pacer::Take::WAIT);
  CHECK(p.Step(S + kReadTimeoutMs, true, 4) == Pacer::Take::TIMEOUT);
  CHECK(p.Step(S + 1 + kReadTimeoutMs, true, 4) == Pacer::Take::WAIT);   // one per period
  CHECK(p.Step(S + 2 * kReadTimeoutMs, true, 4) == Pacer::Take::TIMEOUT);
}

// Results keep coming (SLOW gate, one a second) but nothing is delivered: the
// point budget ends it.
static void test_pacer_point_budget() {
  Pacer p;
  p.Restart(0);
  p.Step(S, true, 1);
  uint32_t seq = 1, t = S;
  Pacer::Take last = Pacer::Take::WAIT;
  while (t < S + kPointTimeoutMs + 2000 && last != Pacer::Take::TIMEOUT) {
    t += 1000; ++seq;
    last = p.Step(t, true, seq);
    if (last == Pacer::Take::READING) last = Pacer::Take::WAIT;   // never delivered
  }
  CHECK(last == Pacer::Take::TIMEOUT);
  CHECK(t - S >= kPointTimeoutMs && t - S < kPointTimeoutMs + 1000);
  // Delivered() starts the next reading's budget afresh
  Pacer q;
  q.Restart(0);
  q.Step(S, true, 1);
  q.Step(S + 1000, true, 2);                       // straddle, dropped
  CHECK(q.Step(S + 2000, true, 3) == Pacer::Take::READING);
  q.Delivered(S + 2000);
  t = S + 2000; seq = 3;
  for (int i = 0; i < 8; ++i) { t += 1000; CHECK(q.Step(t, true, ++seq) == Pacer::Take::READING); }
}

static void test_pacer_survives_millis_wrap() {
  Pacer p;
  const uint32_t t0 = 0xFFFFFFF0u;
  p.Restart(t0);
  CHECK(p.Step(t0 + S / 2, true, 1) == Pacer::Take::WAIT);
  CHECK(p.Step(t0 + S, true, 1) == Pacer::Take::WAIT);
  CHECK(p.Step(t0 + S + 10, true, 2) == Pacer::Take::WAIT);
  CHECK(p.Step(t0 + S + 110, true, 3) == Pacer::Take::READING);
}

// ---- a simulated counter driving Pacer + Averager, as the screen does ----
// The oscillator's pitch is a function of time since the code change; the counter
// publishes one result per gate (100 ms FAST, 1000 ms SLOW), each measuring the
// pitch at the middle of its gate.
struct SimCounter {
  double change_ms = 0;                 // when the code changed
  double hz_settled = 440.0;
  double drift_cents = 0;               // initial offset, decaying with tau_ms
  double tau_ms = 1;
  double noise_cents = 0;               // alternating +-noise per result
  bool flip = false;
  double gate_ms = 100;
  double gate_start = 0;
  uint32_t seq = 0;
  double HzAt(double t) const {
    const double dt = t - change_ms;
    const double c = dt < 0 ? 0 : drift_cents * std::exp(-dt / tau_ms);
    return hz_settled * std::pow(2.0, c / 1200.0);
  }
  bool Advance(double t, ScopeFreq::Result *r) {
    if (t - gate_start < gate_ms) return false;
    const double mid = gate_start + gate_ms / 2;
    flip = !flip;
    r->status = ScopeFreq::Status::OK;
    r->hz = HzAt(mid) * std::pow(2.0, (flip ? 1 : -1) * noise_cents / 1200.0);
    r->cents_sigma = 0.3;
    r->seq = ++seq;
    gate_start = t;
    return true;
  }
};

struct PointRun {
  OscTune::Reading reading{false, 0};
  uint32_t ms = 0;     // time from code change to the reading
  bool timeout = false;
};

// One point: code change at t=0, then 1 ms steps like the screen's Loop.
static PointRun RunPoint(SimCounter &c, double gate_ms = 100) {
  Pacer p; Averager a;
  c.change_ms = 0; c.gate_ms = gate_ms; c.gate_start = 0;
  p.Restart(0);
  PointRun out;
  ScopeFreq::Result last; bool have = false;
  for (uint32_t t = 0; t < 40000; ++t) {
    ScopeFreq::Result r;
    if (c.Advance((double)t, &r)) { last = r; have = true; }
    const Pacer::Take k = p.Step(t, have, have ? last.seq : 0);
    if (k == Pacer::Take::TIMEOUT) { out.timeout = true; out.ms = t; return out; }
    if (k != Pacer::Take::READING) continue;
    const Averager::Out o = a.Add(last);
    if (o == Averager::Out::MORE) continue;
    out.reading = a.reading(); out.ms = t;
    return out;
  }
  return out;
}

static double centsOff(double f, double ref) { return 1200.0 * std::log2(f / ref); }

// Run + the real Averager, no pacer: a perfect 1 octave per point oscillator
// above point 2; the points below it behave as the mode says.
enum class Low { SILENT, JITTERY, QUIET, TOO_FEW, ONE_DROPOUT };
static OscTune::Outcome RunThroughAverager(Low mode, OscTune::Phase *ph) {
  uint16_t plain[OscTune::kPoints];
  for (int k = 0; k < OscTune::kPoints; ++k) plain[k] = (uint16_t)(1000 + 6000 * k);
  OscTune::Run run; run.Start(plain, OscTune::Scale::V1_2);
  Averager avg; bool flip = false; int guard = 0, reads_here = 0; int last_code = -1;
  while ((run.phase() == OscTune::Phase::SCAN || run.phase() == OscTune::Phase::CONVERGE) && ++guard < 5000) {
    const int code = run.Next().code;
    if (code != last_code) { last_code = code; reads_here = 0; avg.Reset(); }
    const double p = ((double)code - 1000.0) / 6000.0;
    avg.Reset();
    Averager::Out o = Averager::Out::MORE;
    int n = 0;
    while (o == Averager::Out::MORE && ++n < 20) {
      ScopeFreq::Result r = result(ScopeFreq::Status::OK, 110.0 * std::pow(2.0, p), 0.3);
      if (p < 1.5) {
        flip = !flip;
        switch (mode) {
          case Low::SILENT: r = result(ScopeFreq::Status::NO_SIGNAL, 0, 0); break;
          case Low::TOO_FEW: r = result(ScopeFreq::Status::TOO_FEW, 0, 0); break;
          case Low::QUIET: r = result(ScopeFreq::Status::TOO_QUIET, 0, 0); break;
          case Low::JITTERY: r.hz *= std::pow(2.0, (flip ? 1 : -1) * 3.0 / 1200.0); break;
          case Low::ONE_DROPOUT:
            if (reads_here == 1) r = result(ScopeFreq::Status::NO_SIGNAL, 0, 0);
            break;
        }
      }
      o = avg.Add(r);
    }
    ++reads_here;
    run.OnReading(avg.reading());
  }
  *ph = run.phase();
  return run.outcome();
}

static void test_low_hint_through_the_averager() {
  OscTune::Phase ph;
  OscTune::Outcome o = RunThroughAverager(Low::SILENT, &ph);
  CHECK(ph == OscTune::Phase::DONE && o.first == 2 && o.low_lost);       // silence: hint
  o = RunThroughAverager(Low::TOO_FEW, &ph);
  CHECK(ph == OscTune::Phase::DONE && o.first == 2 && o.low_lost);       // below the gate's floor: hint
  o = RunThroughAverager(Low::JITTERY, &ph);
  CHECK(ph == OscTune::Phase::DONE && o.first == 2 && !o.low_lost);      // present but unsteady: none
  o = RunThroughAverager(Low::QUIET, &ph);
  CHECK(ph == OscTune::Phase::DONE && o.first == 2 && !o.low_lost);      // present but too quiet: none
  o = RunThroughAverager(Low::ONE_DROPOUT, &ph);
  CHECK(!o.low_lost);                                                    // a dropout in a signal: none
}

static void test_low_hint_text() {
  OscTune::Outcome o = {};
  CHECK(!LowHintLine(o, 0) && !LowHintLine(o, 1));
  o.low_lost = true;
  CHECK(!strcmp(LowHintLine(o, 0), "LOW POINTS < 10 Hz"));
  CHECK(!strcmp(LowHintLine(o, 1), "TURN OSC UP 1-2 OCT"));
  CHECK(strlen(LowHintLine(o, 0)) <= (size_t)kLineChars && strlen(LowHintLine(o, 1)) <= (size_t)kLineChars);
}

static void test_constants_are_consistent() {
  CHECK(OscTune::kSettleMs == 400);
  CHECK(kWindow == 4 && kMaxResults == 8);
  CHECK(kMaxSpreadCents == 3.0);
  CHECK(kSlowBelowHz == 60.0);
  // the point budget covers the straddle result plus kMaxResults SLOW gates
  CHECK(kPointTimeoutMs >= (uint32_t)(kMaxResults + 1) * 1000u);
  CHECK(kReadTimeoutMs >= 3 * 1000u);   // three SLOW gates between results
}

static void test_settled_point_gives_the_mean() {
  SimCounter c;
  c.hz_settled = 440.0; c.noise_cents = 0.4;     // +-0.4 cent: spread 0.8
  PointRun r = RunPoint(c);
  CHECK(r.reading.ok);
  CHECK(std::fabs(centsOff(r.reading.hz, 440.0)) < 0.05);   // the +- cancel in the mean
  // settle 400, straddle result (<=100), 4 results of 100 ms
  CHECK(r.ms >= 400 + 400 && r.ms <= 400 + 100 + 400 + 110);
  printf("  settled FAST point: %u ms\n", r.ms);
}

// The oscillator is still sliding when the settle ends: 300 cents off at the
// change, tau 150 ms. At 400 ms that is 21 cents; the first windows' spread is
// too large, the sliding window waits it out and the mean is the settled
// pitch within a cent.
static void test_drifting_then_settled_gives_the_settled_mean() {
  SimCounter c;
  c.hz_settled = 220.0; c.drift_cents = 300.0; c.tau_ms = 150.0;
  PointRun r = RunPoint(c);
  CHECK(r.reading.ok);
  CHECK(std::fabs(centsOff(r.reading.hz, 220.0)) < 1.0);
  CHECK(r.ms > 400 + 500);                          // it had to slide at least once
  printf("  drifting point: %u ms, %.2f cents off\n", r.ms, centsOff(r.reading.hz, 220.0));
}

// The old behaviour: 150 ms settle, drop the straddle result, take one result.
// On the same drifting oscillator it reports a pitch tens of cents off, and the
// state machine would tune the point to that wrong pitch.
static void test_old_single_reading_fails_the_drift_test() {
  SimCounter c;
  c.hz_settled = 220.0; c.drift_cents = 300.0; c.tau_ms = 150.0;
  c.change_ms = 0; c.gate_ms = 100; c.gate_start = 0;
  double got = 0; bool dropped = false;
  for (uint32_t t = 0; t < 2000 && got == 0; ++t) {
    ScopeFreq::Result r;
    if (!c.Advance((double)t, &r) || t < 150) continue;
    if (!dropped) { dropped = true; continue; }
    got = ToReading(r).hz;
  }
  CHECK(got > 0);
  CHECK(std::fabs(centsOff(got, 220.0)) > 3.0);     // would be accepted as the pitch
  printf("  old single reading: %.1f cents off\n", centsOff(got, 220.0));
}

// A point that never settles inside the tolerance: +-3 cents alternating.
static void test_noisy_point_beyond_tolerance_is_not_ok() {
  SimCounter c;
  c.hz_settled = 440.0; c.noise_cents = 4.0;      // spread 8 cents on every window
  PointRun r = RunPoint(c);
  CHECK(!r.reading.ok);
  CHECK(!r.timeout);
  // after the 8th result: 400 + straddle + 8 x 100 ms
  CHECK(r.ms >= 400 + 800 && r.ms <= 400 + 100 + 800 + 110);
  // just inside the tolerance passes: +-1.4 cents is a 2.8 cent spread
  SimCounter d; d.noise_cents = 1.4;
  CHECK(RunPoint(d).reading.ok);
  // just over the bound: +-1.6 cents is a 3.2 cent spread and fails
  SimCounter f; f.noise_cents = 1.6;
  CHECK(!RunPoint(f).reading.ok);
  // a 2.5 cent spread (a healthy p95 case, over the old 2 cents) passes too
  SimCounter e; e.noise_cents = 1.25;
  CHECK(RunPoint(e).reading.ok);
}

static void test_averager_window_and_failures() {
  auto res = [](double hz, ScopeFreq::Status st = ScopeFreq::Status::OK, double sg = 0.2) {
    return result(st, hz, sg);
  };
  Averager a;
  // 3 results are not enough; the 4th completes the window
  CHECK(a.Add(res(100)) == Averager::Out::MORE);
  CHECK(a.Add(res(100)) == Averager::Out::MORE);
  CHECK(a.Add(res(100)) == Averager::Out::MORE);
  CHECK(a.Add(res(100)) == Averager::Out::READING);
  CHECK(a.reading().ok); CHECK(std::fabs(a.reading().hz - 100.0) < 1e-9);
  // the mean is in the log domain
  a.Add(res(100.0)); a.Add(res(100.05)); a.Add(res(100.05));
  CHECK(a.Add(res(100.10)) == Averager::Out::READING);
  const double want = std::pow(2.0, (std::log2(100.0) + 2 * std::log2(100.05) + std::log2(100.10)) / 4);
  CHECK(std::fabs(a.reading().hz - want) < 1e-9);
  // a non-OK result breaks the run: the window starts again
  a.Add(res(100)); a.Add(res(100));
  CHECK(a.Add(res(0, ScopeFreq::Status::UNSTABLE)) == Averager::Out::MORE);
  a.Add(res(100)); a.Add(res(100)); a.Add(res(100));
  CHECK(a.Add(res(100)) == Averager::Out::READING);
  // a result over the sigma limit is not OK either
  a.Add(res(100)); a.Add(res(100)); a.Add(res(100));
  CHECK(a.Add(res(100, ScopeFreq::Status::OK, 5.0)) == Averager::Out::MORE);
  // silence: three non-OK in a row give up at once, without waiting for 8
  Averager s;
  CHECK(s.Add(res(0, ScopeFreq::Status::NO_SIGNAL)) == Averager::Out::MORE);
  CHECK(s.Add(res(0, ScopeFreq::Status::NO_SIGNAL)) == Averager::Out::MORE);
  CHECK(s.Add(res(0, ScopeFreq::Status::NO_SIGNAL)) == Averager::Out::BAD);
  CHECK(!s.reading().ok);
  // the sliding window: 100, then 4 settled at 110
  Averager w;
  w.Add(res(100)); w.Add(res(110)); w.Add(res(110)); w.Add(res(110));  // spread large
  CHECK(w.Add(res(110)) == Averager::Out::READING);   // the last 4 are 110
  CHECK(std::fabs(w.reading().hz - 110.0) < 1e-9);
  // 8 results without an acceptable window: BAD on the 8th
  Averager u;
  for (int i = 0; i < 7; ++i) CHECK(u.Add(res(i % 2 ? 100 : 110)) == Averager::Out::MORE);
  CHECK(u.Add(res(110)) == Averager::Out::BAD);
}

static void test_low_frequency_selects_the_slow_gate() {
  CHECK(WantSlowGate(false, 0));          // nothing heard yet: the lowest point
  CHECK(WantSlowGate(true, 16.0));
  CHECK(WantSlowGate(true, 59.9));
  CHECK(!WantSlowGate(true, 60.0));
  CHECK(!WantSlowGate(true, 440.0));
}

// A low point on the SLOW gate: 20 Hz settles, and is read to the mean.
static void test_slow_gate_point_timing() {
  SimCounter c;
  c.hz_settled = 20.0; c.noise_cents = 0.3;
  PointRun r = RunPoint(c, 1000);
  CHECK(r.reading.ok);
  CHECK(std::fabs(centsOff(r.reading.hz, 20.0)) < 0.05);
  // settle 400, straddle result (<=1000), 4 x 1000 ms
  CHECK(r.ms >= 400 + 4000 && r.ms <= 400 + 1000 + 4000 + 1010);
  CHECK(r.ms < kPointTimeoutMs);
  printf("  settled SLOW point: %u ms\n", r.ms);
  // a noisy SLOW point fails inside the point budget, by the 8th result
  SimCounter n; n.hz_settled = 20.0; n.noise_cents = 3.0;
  PointRun f = RunPoint(n, 1000);
  CHECK(!f.reading.ok && !f.timeout);
  CHECK(f.ms <= kPointTimeoutMs + S);
}

static bool eq(const char *a, const char *b) { return strcmp(a, b) == 0; }

static void test_texts() {
  char b[32];
  CHECK(kPointMv == 1200);                                   // the Xenomorpher's table
  SpanText(b, sizeof b, 2, 8);  CHECK(eq(b, "Tuned 2.4-9.6 V"));
  SpanText(b, sizeof b, 0, 10); CHECK(eq(b, "Tuned 0.0-12.0 V"));
  CHECK((int)strlen(b) <= kLineChars);

  Lines l;
  FailLines(OscTune::Fail::NO_SIGNAL, 6, &l);
  CHECK(eq(l.a, "No signal at 7.2 V")); CHECK(eq(l.b, ""));
  FailLines(OscTune::Fail::NO_SIGNAL, 5, &l);
  CHECK(eq(l.a, "No signal at 6.0 V")); CHECK(eq(l.b, ""));   // always a tenth
  FailLines(OscTune::Fail::NO_SIGNAL, 9, &l);
  CHECK(eq(l.a, "No signal at 10.8 V")); CHECK(eq(l.b, ""));
  FailLines(OscTune::Fail::NO_CONVERGE, 3, &l);
  CHECK(eq(l.a, "No lock at 3.6 V")); CHECK(eq(l.b, ""));
  FailLines(OscTune::Fail::NO_CONVERGE, 9, &l);
  CHECK(eq(l.a, "No lock at 10.8 V")); CHECK(eq(l.b, ""));
  FailLines(OscTune::Fail::NO_CONVERGE, 10, &l);
  CHECK(eq(l.a, "No lock at 12.0 V")); CHECK(eq(l.b, ""));
  FailLines(OscTune::Fail::NO_RANGE, -1, &l);
  CHECK(eq(l.a, "No usable range")); CHECK(eq(l.b, ""));
  FailLines(OscTune::Fail::ABORTED, 4, &l);
  CHECK(eq(l.a, "Stopped")); CHECK(eq(l.b, ""));

  // every failure at every point fits the screen, on the first line alone
  const OscTune::Fail all[] = {OscTune::Fail::NO_RANGE, OscTune::Fail::NO_SIGNAL,
                               OscTune::Fail::NO_CONVERGE, OscTune::Fail::ABORTED};
  for (OscTune::Fail f : all)
    for (int k = -1; k < OscTune::kPoints; ++k) {
      FailLines(f, k, &l);
      CHECK((int)strlen(l.a) <= kLineChars); CHECK(l.b[0] == 0);
      CHECK(l.a[0] != 0);
    }

  StateText(b, sizeof b, 0, true, 2);  CHECK(eq(b, "A tuned at 1.2 V/oct"));
  StateText(b, sizeof b, 7, true, 1);  CHECK(eq(b, "H tuned at 1 V/oct"));
  StateText(b, sizeof b, 2, true, 0);  CHECK(eq(b, "C tuned"));
  StateText(b, sizeof b, 2, false, 2); CHECK(eq(b, "C not tuned"));
  for (int o = 0; o < kOutputs; ++o)
    for (int s = 0; s < 3; ++s) {
      StateText(b, sizeof b, o, true, (uint8_t)s);
      CHECK((int)strlen(b) <= kLineChars);
    }

  CHECK(OutLetter(0) == 'A'); CHECK(OutLetter(7) == 'H');
  CHECK(OutLetter(-1) == 'A'); CHECK(OutLetter(8) == 'H');
  CHECK(ScaleText(0) == nullptr); CHECK(ScaleText(3) == nullptr);
  CHECK(eq(ScaleText((uint8_t)OscTune::Scale::V1), "1 V/oct"));
  CHECK(eq(ScaleText((uint8_t)OscTune::Scale::V1_2), "1.2 V/oct"));
}

// EndRun must put back exactly the gate the user had (FAST or SLOW) on every
// exit path; they all go through EndRun. Checked as source text.
static void test_end_run_restores_either_gate() {
  std::ifstream f("../src/OscTuneScreen.cpp");
  std::stringstream ss; ss << f.rdbuf();
  const std::string src = ss.str();
  CHECK(!src.empty());
  CHECK(src.find("SetGate(slow_gate_ ? ScopeFreqSvc::Gate::SLOW : ScopeFreqSvc::Gate::FAST)") != std::string::npos);
  CHECK(src.find("if (slow_gate_) ScopeFreqSvc::SetGate") == std::string::npos);  // the old SLOW-only restore
  // every way out of a run goes through EndRun: Close, Abort (L), FAILED/IDLE, Commit
  size_t n = 0;
  for (size_t p = 0; (p = src.find("EndRun();", p)) != std::string::npos; ++p) ++n;
  CHECK(n >= 4);
}

// The gate follows the point being held: the scan ends at the top (kHz), but
// the first CONVERGE point (and a re-base) is low and must still get SLOW.
static void test_gate_follows_the_held_point() {
  double hz[11] = {};
  hz[0] = 27.5; hz[1] = 55.0; hz[2] = 110.0; hz[10] = 28160.0;
  const double last = 28160.0;   // the scan's last reading
  CHECK(WantSlowGate(true, GateHz(hz, 11, 1, last)));    // 55 Hz: SLOW despite last_hz
  CHECK(!WantSlowGate(true, GateHz(hz, 11, 2, last)));   // 110 Hz: FAST
  CHECK(GateHz(hz, 11, 5, 440.0) == 440.0);              // unknown point: the last one heard
  CHECK(GateHz(hz, 11, -1, 440.0) == 440.0);
  CHECK(GateHz(hz, 11, 11, 440.0) == 440.0);
  CHECK(!WantSlowGate(true, GateHz(hz, 11, 5, last)));
  // the screen records each good reading under the held point and uses GateHz
  std::ifstream f("../src/OscTuneScreen.cpp");
  std::stringstream ss; ss << f.rdbuf();
  const std::string src = ss.str();
  CHECK(src.find("point_hz_[point_] = last_hz_") != std::string::npos);
  CHECK(src.find("GateHz(point_hz_, OscTune::kPoints, point_, last_hz_)") != std::string::npos);
  CHECK(src.find("WantSlowGate(have_hz_, last_hz_)") == std::string::npos);
}

int main() {
  test_reading_needs_ok_and_low_sigma();
  test_pacer_waits_for_settle_then_a_newer_result();
  test_pacer_drops_the_result_whose_gate_straddles_the_settle();
  test_pacer_restart_settles_again();
  test_pacer_first_result_ever();
  test_pacer_times_out_and_keeps_going();
  test_pacer_point_budget();
  test_pacer_survives_millis_wrap();
  test_constants_are_consistent();
  test_low_hint_text();
  test_low_hint_through_the_averager();
  test_settled_point_gives_the_mean();
  test_drifting_then_settled_gives_the_settled_mean();
  test_old_single_reading_fails_the_drift_test();
  test_noisy_point_beyond_tolerance_is_not_ok();
  test_averager_window_and_failures();
  test_end_run_restores_either_gate();
  test_gate_follows_the_held_point();
  test_low_frequency_selects_the_slow_gate();
  test_slow_gate_point_timing();
  test_texts();
  printf("osc_tune_glue: %d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}
