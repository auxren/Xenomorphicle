// Host tests for the LinnStrument app's clock bridge (src/LinnClock.h).
#include <cstdio>
#include <cstdint>
#include <vector>

#include "../src/LinnClock.h"

using namespace linn;

static int checks = 0, fails = 0;
#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { fails++; printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
  } while (0)

static void test_linn_clock_pulse_and_run() {
  ClockFromLinn c;
  CHECK(!c.Run());
  CHECK(!c.Pulse(0));
  c.OnRealtime(0xF8, 100);
  CHECK(c.Pulse(100));
  CHECK(c.Pulse(100 + kPulseTicks - 1));
  CHECK(!c.Pulse(100 + kPulseTicks));
  c.OnRealtime(0xFA, 200);
  CHECK(c.Run());
  c.OnRealtime(0xFC, 300);
  CHECK(!c.Run());
  c.OnRealtime(0xFB, 400);
  CHECK(c.Run());
  c.OnRealtime(0xFC, 500);
  CHECK(!c.Run());
}

static void test_buchla_first_pulse_sends_start() {
  ClockFromBuchla b;
  CHECK(b.StartsDue() == 0);
  b.OnPulse(1000);
  CHECK(b.StartsDue() == 1);
  CHECK(b.ClocksDue() == 1);
  b.Tick(1000);
  CHECK(b.ClocksDue() == 1);
  b.OnPulse(2000);
  CHECK(b.StartsDue() == 1);
}

static void test_buchla_sixteenth_emits_6_clocks_per_pulse_evenly() {
  ClockFromBuchla b;
  b.OnPulse(0);
  std::vector<uint32_t> t;
  uint32_t last = b.ClocksDue();
  for (uint32_t now = 0; now <= 10000; now++) {
    if (now % 1000 == 0 && now > 0) b.OnPulse(now);
    b.Tick(now);
    while (last < b.ClocksDue()) { t.push_back(now); last++; }
  }
  // From the 3rd pulse (t=2000) on, 6 clocks per period, spacing 166-167.
  std::vector<uint32_t> s;
  for (uint32_t x : t) if (x >= 2000) s.push_back(x);
  CHECK(s.size() == 49);
  for (size_t i = 1; i < s.size(); i++) {
    uint32_t d = s[i] - s[i - 1];
    CHECK(d >= 166 && d <= 167);
  }
  uint32_t n = 0;
  for (uint32_t x : t) if (x >= 3000 && x < 4000) n++;
  CHECK(n == 6);
}

static void test_buchla_new_pulse_flushes_remainder() {
  ClockFromBuchla b;
  b.OnPulse(0);
  b.OnPulse(1000);          // period 1000, 1 clock out so far this period
  uint32_t before = b.ClocksDue();
  b.OnPulse(1001);          // early pulse: remainder of previous period released
  CHECK(b.ClocksDue() - before == 6);  // 5 remainder + the new pulse's own
}

static void test_buchla_divisions() {
  ClockFromBuchla b; b.SetDiv(0);
  b.OnPulse(0); b.OnPulse(1000);
  for (uint32_t n = 1000; n < 2000; n++) b.Tick(n);
  b.OnPulse(2000);
  CHECK(b.ClocksDue() == 1 + 24 + 1);
}

static void test_buchla_stop_after_2s_silence() {
  ClockFromBuchla b;
  b.OnPulse(0);
  b.OnPulse(1000);
  b.Tick(1000 + 33333);
  CHECK(b.StopsDue() == 0);
  b.Tick(1000 + 33334);
  CHECK(b.StopsDue() == 1);
  b.Tick(1000 + 40000);
  CHECK(b.StopsDue() == 1);
  b.OnPulse(1000 + 50000);
  CHECK(b.StartsDue() == 2);
}

// ---- Final review I6: Linn -> CV clock division ----
static void test_linn_div_sixteenth_pulses_every_6() {
  ClockFromLinn c;              // default 1/16
  for (int i = 0; i < 13; i++) {
    const uint32_t t = 1000 + 400 * i;   // clocks far apart: no overlap
    c.OnRealtime(0xF8, t);
    CHECK(c.Pulse(t) == ((i % 6) == 0));
  }
}

static int count_pulse_edges(ClockFromLinn &c, int n_f8, uint32_t spacing) {
  int edges = 0; bool prev = false; uint32_t t = 5000;
  for (int i = 0; i < n_f8; i++) {
    for (uint32_t k = 0; k < spacing; k++, t++) {
      if (k == 0) c.OnRealtime(0xF8, t);
      const bool p = c.Pulse(t);
      if (p && !prev) edges++;
      prev = p;
    }
  }
  return edges;
}

static void test_linn_div_counts() {
  ClockFromLinn a; a.SetDiv(0);
  CHECK(count_pulse_edges(a, 48, 300) == 2);    // 1/4: every 24
  ClockFromLinn b; b.SetDiv(1);
  CHECK(count_pulse_edges(b, 48, 300) == 4);    // 1/8: every 12
  ClockFromLinn c; c.SetDiv(2);
  CHECK(count_pulse_edges(c, 48, 300) == 8);    // 1/16: every 6
}

static void test_linn_start_continue_reset_count() {
  ClockFromLinn c; c.SetDiv(2);
  c.OnRealtime(0xF8, 0);
  c.OnRealtime(0xF8, 1000);
  c.OnRealtime(0xF8, 2000);
  CHECK(!c.Pulse(2000));
  c.OnRealtime(0xFA, 3000);
  c.OnRealtime(0xF8, 3001);
  CHECK(c.Pulse(3001));          // first clock after Start is a downbeat
  c.OnRealtime(0xF8, 4000);
  c.OnRealtime(0xFB, 5000);
  c.OnRealtime(0xF8, 5001);
  CHECK(c.Pulse(5001));          // and after Continue
}

static void test_linn_pulse_length_half_group_period() {
  ClockFromLinn c; c.SetDiv(2);
  // First group: no period measured yet, full pulse.
  c.OnRealtime(0xF8, 0);
  CHECK(c.Pulse(kPulseTicks - 1));
  CHECK(!c.Pulse(kPulseTicks));
  for (int i = 1; i < 6; i++) c.OnRealtime(0xF8, 20 * i);
  // Second group 120 ticks later: half of 120 = 60 < kPulseTicks.
  c.OnRealtime(0xF8, 120);
  CHECK(c.Pulse(120 + 59));
  CHECK(!c.Pulse(120 + 60));
  // A slow group: capped at kPulseTicks.
  for (int i = 1; i < 6; i++) c.OnRealtime(0xF8, 120 + 1000 * i);
  c.OnRealtime(0xF8, 120 + 6000);
  CHECK(c.Pulse(120 + 6000 + kPulseTicks - 1));
  CHECK(!c.Pulse(120 + 6000 + kPulseTicks));
}

static void test_linn_reset() {
  ClockFromLinn c;
  c.OnRealtime(0xFA, 0);
  c.OnRealtime(0xF8, 1);
  c.OnRealtime(0xF8, 2);
  CHECK(c.Run() && c.Pulse(2));
  c.Reset();
  CHECK(!c.Run());
  CHECK(!c.Pulse(3));
  c.OnRealtime(0xF8, 10);
  CHECK(c.Pulse(10));             // count restarted: next clock is a downbeat
}

static void test_buchla_reset_goes_idle_without_stop() {
  ClockFromBuchla b;
  b.OnPulse(0); b.OnPulse(1000);
  const uint32_t stops = b.StopsDue(), starts = b.StartsDue();
  b.Reset();
  b.Tick(1000 + 40000);
  CHECK(b.StopsDue() == stops);   // the app sends its own Stop on leaving the mode
  b.OnPulse(50000);
  CHECK(b.StartsDue() == starts + 1);
}

static void test_backlog_clamp() {
  CHECK(ClampBacklog(10, 20, 48) == 10);
  CHECK(ClampBacklog(10, 58, 48) == 10);
  CHECK(ClampBacklog(10, 59, 48) == 11);
  CHECK(ClampBacklog(0, 1000, 48) == 952);
  CHECK(ClampBacklog(0xFFFFFFF0u, 100, 48) == 52);   // wraps
}

int main() {
  test_linn_clock_pulse_and_run();
  test_buchla_first_pulse_sends_start();
  test_buchla_sixteenth_emits_6_clocks_per_pulse_evenly();
  test_buchla_new_pulse_flushes_remainder();
  test_buchla_divisions();
  test_buchla_stop_after_2s_silence();
  test_linn_div_sixteenth_pulses_every_6();
  test_linn_div_counts();
  test_linn_start_continue_reset_count();
  test_linn_pulse_length_half_group_period();
  test_linn_reset();
  test_buchla_reset_goes_idle_without_stop();
  test_backlog_clamp();
  printf("test_linn_clock: %d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}
