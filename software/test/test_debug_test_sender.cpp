// Host tests for the Debug app's TEST page state machine (src/DebugTestSender.h).
#include <cstdio>
#include <cstring>
#include "../src/DebugTestSender.h"

using namespace DebugTest;

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

// Hold Y from t0 until it starts; returns the time it started.
static uint32_t StartIt(Sender& s, uint32_t t0 = 100) {
  s.Poll(t0 - 10, false, false);            // seen released
  for (uint32_t t = t0; t < t0 + 3000; t += 10) {
    s.Poll(t, true, true);
    if (s.state() == kRunning) return t;
  }
  return 0;
}

static Config Cfg(uint8_t c, uint8_t g, bool a) { Config k; k.count_idx = c; k.gap_idx = g; k.auto_arm = a; return k; }

int main() {
  // config mapping
  CHECK(Cfg(0, 0, false).Count() == 100 && Cfg(1, 1, false).Count() == 500 && Cfg(2, 1, false).GapMs() == 250);
  CHECK(Cfg(9, 9, false).Count() == 2500 && Cfg(9, 9, false).GapMs() == 1500);   // out of range is safe

  // hold-to-start: needs the full second, release cancels, bar clamps
  {
    Sender s; s.Configure(Cfg(0, 1, false));
    s.Poll(0, false, false);
    s.Poll(10, true, true);
    CHECK(s.state() == kHolding);
    CHECK(s.held_ms(510) == 500);
    CHECK(s.held_ms(5000) == kHoldMs);
    s.Poll(1009, true, true);
    CHECK(s.state() == kHolding);            // 999 ms
    s.Poll(1010, true, true);
    CHECK(s.state() == kRunning);            // exactly 1000 ms
  }
  {
    Sender s; s.Configure(Cfg(0, 1, false));
    s.Poll(0, false, false);
    s.Poll(10, true, true);
    s.Poll(900, false, false);               // released early
    CHECK(s.state() == kIdle && s.held_ms(900) == 0);
    s.Poll(910, true, true);                 // a new press restarts the clock
    s.Poll(1500, true, true);
    CHECK(s.state() == kHolding);
    s.Poll(1910, true, true);
    CHECK(s.state() == kRunning);
  }
  {   // a Y already down on entry (the press that cleared a result) never starts
    Sender s; s.Configure(Cfg(0, 1, false));
    for (uint32_t t = 0; t < 5000; t += 10) s.Poll(t, true, true);
    CHECK(s.state() == kIdle);
    s.Poll(5010, false, false);
    s.Poll(5020, true, true);
    CHECK(s.state() == kHolding);
  }

  // pacing and counting: one frame per due tick, on/off alternate, gap respected
  {
    Sender s; s.Configure(Cfg(0, 1, false));            // 100 frames, 250 ms
    const uint32_t t0 = StartIt(s);
    CHECK(t0 != 0);
    uint32_t t = t0;
    // the starting Y is still held: nothing is stopped, but the first frame is due
    Kind k = s.Poll(t, true, true);
    CHECK(k == kSendOn);
    CHECK(s.Poll(t, true, true) == kNone);              // waits for the result
    s.OnResult(0, t);
    CHECK(s.Poll(t + 249, false, false) == kNone);      // gap not over
    CHECK(s.Poll(t + 250, false, false) == kSendOff);
    s.OnResult(0, t + 250);
    CHECK(s.Poll(t + 500, false, false) == kSendOn);
    s.OnResult(2, t + 500);                             // NAK
    CHECK(s.results().ok == 2 && s.results().other == 1);
    CHECK(s.state() == kRunning);
  }

  // result classes, run to the end, no arm without auto_arm
  {
    Sender s; s.Configure(Cfg(0, 1, false));
    uint32_t t = StartIt(s);
    int rcs[5] = {0, 4, -1, 5, 2};
    for (int i = 0; i < 100; ++i) {
      Kind k = s.Poll(t, false, false);
      CHECK(k == kSendOn || k == kSendOff);
      CHECK(k != kArm);
      s.OnResult(rcs[i % 5], t);
      t += 250;
    }
    const Results& r = s.results();
    CHECK(s.state() == kDone && !s.stopped());
    CHECK(r.ok == 20 && r.alf == 20 && r.unsent == 20 && r.other == 40);
    CHECK(r.OnWire() == 80 && r.Attempts() == 100 && r.Failures() == 60);
    CHECK(s.Poll(t, false, false) == kNone);            // done sends nothing
    CHECK(s.elapsed_ms(t + 99999) == s.elapsed_ms(t));  // elapsed freezes
    CHECK(RateHundredths(r.Failures(), r.OnWire()) == 7500);
    s.Clear();
    CHECK(s.state() == kIdle && s.results().Attempts() == 0);
  }

  // auto-arm: exactly one kArm, before the first frame, once
  {
    Sender s; s.Configure(Cfg(0, 1, true));
    uint32_t t = StartIt(s);
    CHECK(s.Poll(t, true, true) == kArm);
    CHECK(s.Poll(t, true, true) == kSendOn);
    s.OnResult(0, t);
    int arms = 0;
    for (uint32_t u = t; u < t + 2000; u += 10) {
      Kind k = s.Poll(u, false, false);
      if (k == kArm) ++arms;
      if (k == kSendOn || k == kSendOff) s.OnResult(0, u);
    }
    CHECK(arms == 0);
  }

  // stop on any press, but not the starting Y and not before all were released
  {
    Sender s; s.Configure(Cfg(1, 0, false));
    uint32_t t = StartIt(s);
    for (uint32_t u = t; u < t + 4000; u += 10) {       // Y still held: no stop
      Kind k = s.Poll(u, true, true);
      if (k != kNone) s.OnResult(0, u);
    }
    CHECK(s.state() == kRunning);
    t += 4000;
    s.Poll(t, false, false);                            // released
    Kind k = s.Poll(t + 10, false, false);
    if (k != kNone) s.OnResult(0, t + 10);
    uint32_t sent = s.results().Attempts();
    CHECK(s.Poll(t + 20, false, true) == kNone);        // any button, e.g. an encoder push
    CHECK(s.state() == kDone && s.stopped());
    CHECK(s.results().Attempts() == sent);
    CHECK(s.Poll(t + 5000, false, false) == kNone);     // nothing more goes out
    s.OnResult(0, t + 5000);                            // a late result is ignored
    CHECK(s.results().Attempts() == sent);
  }
  {   // a different button also held at the start: its release counts, then a press stops
    Sender s; s.Configure(Cfg(1, 0, false));
    uint32_t t = StartIt(s);
    s.Poll(t + 10, false, true);                        // Y up, another still down: not yet "all released"
    CHECK(s.state() == kRunning);
    s.Poll(t + 20, false, true);
    CHECK(s.state() == kRunning);
    s.Poll(t + 30, false, false);
    s.Poll(t + 40, false, true);
    CHECK(s.state() == kDone && s.stopped());
  }

  // a result outstanding when stopped, and Abort (Suspend)
  {
    Sender s; s.Configure(Cfg(1, 0, false));
    uint32_t t = StartIt(s);
    Kind k = s.Poll(t, false, false);
    CHECK(k == kSendOn);                                // a frame is out, result owed
    s.Abort();
    CHECK(s.state() == kIdle && s.results().Attempts() == 0 && !s.stopped());
    s.OnResult(0, t + 20);
    CHECK(s.results().Attempts() == 0);
    CHECK(s.Poll(t + 5000, false, false) == kNone);
  }

  // a stalled loop does not burst
  {
    Sender s; s.Configure(Cfg(1, 1, false));
    uint32_t t = StartIt(s);
    s.Poll(t, false, false);
    s.Poll(t, false, false);
    s.OnResult(0, t);
    const uint32_t late = t + 10000;
    CHECK(s.Poll(late, false, false) == kSendOff);
    s.OnResult(0, late);
    CHECK(s.Poll(late + 100, false, false) == kNone);
    CHECK(s.Poll(late + 250, false, false) == kSendOn);
  }

  // millis() wrap
  {
    Sender s; s.Configure(Cfg(0, 1, false));
    uint32_t t = 0xFFFFFF00u;
    s.Poll(t - 10, false, false);
    for (int i = 0; i < 200 && s.state() != kRunning; ++i, t += 10) s.Poll(t, true, true);
    CHECK(s.state() == kRunning);
    int sends = 0;
    for (int i = 0; i < 100; ++i, t += 5) {
      Kind k = s.Poll(t, false, false);
      if (k == kSendOn || k == kSendOff) { ++sends; s.OnResult(0, t); }
    }
    CHECK(sends >= 2 && sends <= 3);                    // 500 ms / 250 ms across the wrap
  }

  // text
  {
    char b[8], d[16];
    FmtCount5(b, 0); CHECK(!strcmp(b, "    0"));
    FmtCount5(b, 99999); CHECK(!strcmp(b, "99999"));
    FmtCount5(b, 123456); CHECK(!strcmp(b, " 123k"));
    FmtCount5(b, 12345678); CHECK(!strcmp(b, "  12M"));
    FmtCount5(b, 4000000000u); CHECK(!strcmp(b, " 999M"));
    FmtDuration(d, 754); CHECK(!strcmp(d, "12m34s"));
    FmtDuration(d, 3720); CHECK(!strcmp(d, "1h02m"));
    FmtDuration(d, 3754, true); CHECK(!strcmp(d, "1h02m34s"));
    FmtDuration(d, 25); CHECK(!strcmp(d, "0m25s"));
    CHECK(RateHundredths(0, 0) == 0 && RateHundredths(3, 2500) == 12);
  }

  printf("%d checks, %d failed\n", checks, fails);
  return fails ? 1 : 0;
}
