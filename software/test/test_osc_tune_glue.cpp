// Host tests for the Tune screen's pure parts (src/OscTuneGlue.h).
#include <cstdio>
#include <cstdint>
#include <cstring>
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

static void test_pacer_waits_for_settle_then_a_newer_result() {
  Pacer p;
  p.Restart(1000);
  // results arriving during the settle are never taken, however new
  CHECK(p.Step(1000, true, 5) == Pacer::Take::WAIT);
  CHECK(p.Step(1100, true, 6) == Pacer::Take::WAIT);
  CHECK(p.Step(1149, true, 7) == Pacer::Take::WAIT);
  // the settle ends: seq 7 is what was there, it is the baseline, not a reading
  CHECK(p.Step(1150, true, 7) == Pacer::Take::WAIT);
  CHECK(p.Step(1200, true, 7) == Pacer::Take::WAIT);
  // seq 8's gate began before the settle ended: dropped
  CHECK(p.Step(1210, true, 8) == Pacer::Take::WAIT);
  CHECK(p.Step(1300, true, 8) == Pacer::Take::WAIT);
  CHECK(p.Step(1310, true, 9) == Pacer::Take::READING);
  // the same result is not taken twice; the next one is (second scan reading,
  // same code: nothing is dropped)
  CHECK(p.Step(1311, true, 9) == Pacer::Take::WAIT);
  CHECK(p.Step(1410, true, 10) == Pacer::Take::READING);
}

// A 1 s gate (the console can leave the counter SLOW): the first result after
// the settle was measured mostly at the previous code. It must not be taken
// however long after the settle it arrives; only the one after it is.
static void test_pacer_drops_the_result_whose_gate_straddles_the_settle() {
  Pacer p;
  p.Restart(10000);                                    // code changed; a gate began at 9150
  CHECK(p.Step(10150, true, 20) == Pacer::Take::WAIT);  // settle over, baseline
  CHECK(p.Step(10151, true, 21) == Pacer::Take::WAIT);  // gate 9150..10150: 85% old code
  CHECK(p.Step(11150, true, 21) == Pacer::Take::WAIT);
  CHECK(p.Step(11151, true, 22) == Pacer::Take::READING);  // gate 10150..11150
  // and again after the next code change
  p.Restart(11151);
  CHECK(p.Step(11301, true, 22) == Pacer::Take::WAIT);
  CHECK(p.Step(12151, true, 23) == Pacer::Take::WAIT);  // gate 11150..12150 began before the change
  CHECK(p.Step(13151, true, 24) == Pacer::Take::READING);
  // a result that arrives during the settle is never the dropped one: the drop
  // is counted from the settle, so one more still goes
  p.Restart(20000);
  CHECK(p.Step(20100, true, 25) == Pacer::Take::WAIT);
  CHECK(p.Step(20150, true, 25) == Pacer::Take::WAIT);
  CHECK(p.Step(20200, true, 26) == Pacer::Take::WAIT);
  CHECK(p.Step(20300, true, 27) == Pacer::Take::READING);
}

static void test_pacer_restart_settles_again() {
  Pacer p;
  p.Restart(0);
  CHECK(p.Step(150, true, 1) == Pacer::Take::WAIT);
  CHECK(p.Step(160, true, 2) == Pacer::Take::WAIT);
  CHECK(p.Step(260, true, 3) == Pacer::Take::READING);
  p.Restart(260);                                   // the code changed
  CHECK(p.Step(300, true, 4) == Pacer::Take::WAIT);  // new, but inside the settle
  CHECK(p.Step(410, true, 4) == Pacer::Take::WAIT);  // baseline
  CHECK(p.Step(420, true, 5) == Pacer::Take::WAIT);  // dropped again after a restart
  CHECK(p.Step(520, true, 6) == Pacer::Take::READING);
}

static void test_pacer_first_result_ever() {
  Pacer p;
  p.Restart(0);
  CHECK(p.Step(150, false, 0) == Pacer::Take::WAIT);   // nothing published yet
  CHECK(p.Step(200, false, 0) == Pacer::Take::WAIT);
  CHECK(p.Step(260, true, 0) == Pacer::Take::WAIT);    // the first ever: newer than none, dropped
  CHECK(p.Step(261, true, 0) == Pacer::Take::WAIT);
  CHECK(p.Step(360, true, 1) == Pacer::Take::READING);
}

static void test_pacer_times_out_and_keeps_going() {
  Pacer p;
  p.Restart(0);
  CHECK(p.Step(150, true, 4) == Pacer::Take::WAIT);
  CHECK(p.Step(150 + kReadTimeoutMs - 1, true, 4) == Pacer::Take::WAIT);
  CHECK(p.Step(150 + kReadTimeoutMs, true, 4) == Pacer::Take::TIMEOUT);
  CHECK(p.Step(151 + kReadTimeoutMs, true, 4) == Pacer::Take::WAIT);       // one per period
  CHECK(p.Step(150 + 2 * kReadTimeoutMs, true, 4) == Pacer::Take::TIMEOUT);
}

static void test_pacer_survives_millis_wrap() {
  Pacer p;
  const uint32_t t0 = 0xFFFFFFF0u;
  p.Restart(t0);
  CHECK(p.Step(t0 + 100, true, 1) == Pacer::Take::WAIT);   // wrapped, still settling
  CHECK(p.Step(t0 + 150, true, 1) == Pacer::Take::WAIT);
  CHECK(p.Step(t0 + 160, true, 2) == Pacer::Take::WAIT);
  CHECK(p.Step(t0 + 260, true, 3) == Pacer::Take::READING);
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

static void test_tuning_after_run_end() {
  // DONE switches the output's Tuning to Auto, Clear back to Off; a failed or
  // stopped run changes nothing.
  TuningChange d = TuningAfter(RunEnd::DONE);
  CHECK(d.apply && d.value == kTuningAuto);
  TuningChange c = TuningAfter(RunEnd::CLEARED);
  CHECK(c.apply && c.value == kTuningOff);
  CHECK(!TuningAfter(RunEnd::FAILED).apply);
  CHECK(!TuningAfter(RunEnd::ABORTED).apply);
  // the setting's values: 0 = Dflt (off), 1 = Auto (range 0..1)
  CHECK(kTuningOff == 0 && kTuningAuto == 1);
}

int main() {
  test_tuning_after_run_end();
  test_reading_needs_ok_and_low_sigma();
  test_pacer_waits_for_settle_then_a_newer_result();
  test_pacer_drops_the_result_whose_gate_straddles_the_settle();
  test_pacer_restart_settles_again();
  test_pacer_first_result_ever();
  test_pacer_times_out_and_keeps_going();
  test_pacer_survives_millis_wrap();
  test_texts();
  printf("osc_tune_glue: %d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}
