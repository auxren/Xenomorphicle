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

int main() {
  test_linn_clock_pulse_and_run();
  test_buchla_first_pulse_sends_start();
  test_buchla_sixteenth_emits_6_clocks_per_pulse_evenly();
  test_buchla_new_pulse_flushes_remainder();
  test_buchla_divisions();
  test_buchla_stop_after_2s_silence();
  printf("test_linn_clock: %d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}
