// Host tests for the 200e bus collision helpers (src/BusRelease.h).
#include <cstdio>
#include <vector>
#include "../src/BusRelease.h"

using namespace BusRelease;

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

// Open-drain wire model: records every START/STOP a receiver would see.
struct Wire {
  bool scl = true, sda = true;
  bool slave_holds_sda = false;
  int slave_release_after = 0;      // SCL rising edges until the slave lets go
  int hold_from_fall = -1, hold_until_fall = -1;  // a device driving SDA low
                                    // from SCL fall #from until fall #until
                                    // (an ACK bit, or data bits of a sender)
  int starts = 0, stops = 0, rising = 0, falls = 0;
  // time and clock stretching: a receiver holding SCL low after a fall
  uint32_t t = 0, stretch_until = 0;
  int stretch_at_fall = -1; uint32_t stretch_us = 0;
  // another master that STARTs this many us after a STOP (0 = none)
  uint32_t other_start_after_stop_us = 0, last_stop_t = 0; bool other_holds = false;
  bool line_scl() const { return scl && t >= stretch_until; }
  void tick(uint32_t us) {
    for (uint32_t i = 0; i < us; ++i) {
      const bool before = line_sda(); const bool sclb = line_scl();
      ++t;
      if (other_start_after_stop_us && stops && !other_holds &&
          t - last_stop_t >= other_start_after_stop_us) other_holds = true;
      if (sclb && line_scl() && before && !line_sda()) ++starts;
    }
  }
  std::vector<char> log;            // 'c'/'C' scl low/high, 'd'/'D' sda low/high
  bool dev_holds() const { return falls >= hold_from_fall && falls < hold_until_fall; }
  bool line_sda() const { return sda && !slave_holds_sda && !dev_holds() && !other_holds; }
  void scl_(bool h) {
    if (h && !scl) {
      ++rising;
      if (slave_holds_sda && rising >= slave_release_after) slave_holds_sda = false;
    }
    if (!h && scl) {                  // devices change SDA only while SCL is low
      ++falls;
      if (falls == stretch_at_fall) stretch_until = t + stretch_us;
    }
    scl = h; log.push_back(h ? 'C' : 'c');
  }
  void sda_(bool h) {
    const bool before = line_sda();
    sda = h;
    const bool after = line_sda();
    if (line_scl() && before && !after) ++starts;
    if (line_scl() && !before && after) { ++stops; last_stop_t = t; }
    log.push_back(h ? 'D' : 'd');
  }
};
struct Pins {
  Wire &w;
  void scl(bool h) { w.scl_(h); }
  void sda(bool h) { w.sda_(h); }
  void wait_us(uint32_t us) { w.tick(us); }
  bool read_sda() { return w.line_sda(); }
  bool read_scl() { return w.line_scl(); }
};

static int idx(const std::vector<char> &v, char c) {
  for (size_t i = 0; i < v.size(); ++i) if (v[i] == c) return (int)i;
  return -1;
}

static void test_stop_is_a_real_stop() {
  Wire w; Pins p{w};
  GenerateStop(p);
  CHECK(w.starts == 0);           // the old recovery made a START here
  CHECK(w.stops == 1);
  CHECK(idx(w.log, 'c') < idx(w.log, 'd'));   // SCL low before SDA low
  CHECK(idx(w.log, 'C') < idx(w.log, 'D'));   // SCL high before SDA high
  CHECK(w.scl && w.sda);          // bus left released
}

static void test_release_does_nothing_on_free_sda() {
  Wire w; Pins p{w};
  CHECK(ReleaseSda(p) == 0);
  CHECK(w.rising == 0);           // no phantom clock into a receiver
}

static void test_release_frees_a_held_sda() {
  Wire w; Pins p{w};
  w.slave_holds_sda = true; w.slave_release_after = 3;
  CHECK(ReleaseSda(p) == 3);
  CHECK(w.line_sda());
  CHECK(w.starts == 0 && w.stops == 0);
}

static void test_release_gives_up_after_nine() {
  Wire w; Pins p{w};
  w.slave_holds_sda = true; w.slave_release_after = 1000;
  CHECK(ReleaseSda(p) == 9);
}

static void test_gap() {
  CHECK(GapOk(1000, 0));                         // no STOP seen yet
  CHECK(!GapOk(1000, 900));
  CHECK(!GapOk(1000 + kStopGapUs - 1, 1000));
  CHECK(GapOk(1000 + kStopGapUs, 1000));
}

static void test_gap_wrap() {
  // last stop 0xFFFFFF00, now 0x40: elapsed 0x140 = 320 us >= 300
  CHECK(GapOk(0x40, 0xFFFFFF00u));
  CHECK(!GapOk(0x10, 0xFFFFFF00u));              // 272 us
}

static void test_backoff_range_and_spread() {
  uint32_t s = 12345;
  int seen[16] = {};
  for (int i = 0; i < 2000; ++i) {
    const uint32_t b = Backoff(s);
    CHECK(b >= kBackoffMinMs && b < kBackoffMinMs + kBackoffSpanMs);
    if (b < 16) seen[b]++;
  }
  for (uint32_t v = kBackoffMinMs; v < kBackoffMinMs + kBackoffSpanMs; ++v) CHECK(seen[v] > 100);
  uint32_t z = 0;
  CHECK(Backoff(z) >= kBackoffMinMs && z != 0);  // zero seed recovers
}

static void test_window() {
  Window w;
  CHECK(!w.Active(0));
  CHECK(!w.Active(0x80000000u));                // never started: never blocks (old bug: 24.8 days)
  w.Start(1000, 5);
  CHECK(w.Active(1000) && w.Active(1004));
  CHECK(!w.Active(1005));
  CHECK(!w.Active(1001));                       // cleared once expired
  w.Start(0xFFFFFFFEu, 5);                      // across the millis() wrap
  CHECK(w.Active(0xFFFFFFFFu) && w.Active(2));
  CHECK(!w.Active(3));
  w.Start(10, 5);
  CHECK(!w.Active(10 + 0x80000000u));           // far future: expired, not "negative"
}

// The 2026-12-03 flaw: after the release pulses, the first clock of the old
// STOP sequence is a receiver's ACK slot. It pulls SDA low on that falling
// edge and holds it through SCL high, so "SDA high" never forms a STOP.
static void test_old_stop_fails_on_ack_slot() {
  Wire w; Pins p{w};
  w.hold_from_fall = 1; w.hold_until_fall = 2;   // ACK on the next clock
  GenerateStop(p);
  CHECK(w.stops == 0);                           // the bug, pinned
}

static void test_clear_to_stop_through_ack() {
  Wire w; Pins p{w};
  w.hold_from_fall = 1; w.hold_until_fall = 2;
  const ClearResult r = ClearToStop(p);
  CHECK(r.stop);
  CHECK(w.stops == 1 && w.starts == 0);
  CHECK(r.clocks == 1);                          // one extra clock for the ACK
  CHECK(w.scl && w.line_sda());
}

static void test_clear_to_stop_through_data_bits() {
  // a device driving 0 bits for three more clocks (the bench "pulses=3")
  Wire w; Pins p{w};
  w.hold_from_fall = 1; w.hold_until_fall = 4;
  const ClearResult r = ClearToStop(p);
  CHECK(r.stop && w.stops == 1 && w.starts == 0);
  CHECK(r.clocks == 3);
}

static void test_clear_to_stop_held_sda_then_ack() {
  // SDA already low (mid-byte), released after 3 pulses, then the ACK slot
  Wire w; Pins p{w};
  w.slave_holds_sda = true; w.slave_release_after = 3;
  w.hold_from_fall = 4; w.hold_until_fall = 5;
  const ClearResult r = ClearToStop(p);
  CHECK(r.stop && w.stops == 1 && w.starts == 0);
  CHECK(r.clocks == 4);
}

static void test_clear_to_stop_clean_bus() {
  Wire w; Pins p{w};
  const ClearResult r = ClearToStop(p);
  CHECK(r.stop && r.clocks == 0 && w.stops == 1 && w.starts == 0);
}

static void test_clear_to_stop_gives_up() {
  Wire w; Pins p{w};
  w.slave_holds_sda = true; w.slave_release_after = 1000;
  const ClearResult r = ClearToStop(p);
  CHECK(!r.stop);
  CHECK(r.clocks <= kMaxClearClocks);
  CHECK(w.starts == 0);
}

static void test_alf_pause() {
  uint32_t seed = 7;
  CHECK(kAlfPauseDefaultMs == 200 && kAlfPauseChoicesMs[kAlfPauseDefaultIdx] == 200);
  for (int c = 0; c < kAlfPauseChoices; ++c) {
    const uint32_t base = kAlfPauseChoicesMs[c];
    for (int i = 0; i < 200; ++i) {
      const uint32_t ms = AlfPauseMs(seed, base);
      CHECK(ms >= base + kBackoffMinMs && ms < base + kBackoffMinMs + kBackoffSpanMs);
    }
  }
  // the window math at the default: held for the pause, then clear, across millis() wrap
  Window w;
  const uint32_t t0 = 0xFFFFFF00u;
  w.Start(t0, AlfPauseMs(seed, kAlfPauseDefaultMs));
  CHECK(w.Active(t0 + 150));
  CHECK(w.Active(t0 + 199));
  CHECK(!w.Active(t0 + 200 + kBackoffMinMs + kBackoffSpanMs));
  CHECK(!w.Active(t0 + 5));   // len cleared itself
  // backoff stays small against the pause
  CHECK(kBackoffMinMs + kBackoffSpanMs <= kAlfPauseDefaultMs / 10);
}

// Choice mapping and the Debug app's app-data nibble.
static void test_alf_pause_choices() {
  CHECK(AlfPauseMsForIdx(0) == 50 && AlfPauseMsForIdx(4) == 1500);
  CHECK(AlfPauseMsForIdx(200) == 1500);                       // clamped
  CHECK(AlfPauseIdxClamp(-3) == 0 && AlfPauseIdxClamp(2) == 2 && AlfPauseIdxClamp(9) == 4);
  for (uint8_t i = 0; i < kAlfPauseChoices; ++i) {
    CHECK(AlfPauseIdxForMs(AlfPauseMsForIdx(i)) == i);
    CHECK(AlfPauseIdxFromStore(AlfPauseStore(i)) == i);
    CHECK(AlfPauseStore(i) >= 1 && AlfPauseStore(i) <= 0x0F);  // fits the high nibble of the gap byte
  }
  CHECK(AlfPauseIdxForMs(0) == kAlfPauseDefaultIdx && AlfPauseIdxForMs(123) == kAlfPauseDefaultIdx);
  CHECK(AlfPauseIdxFromStore(0) == kAlfPauseDefaultIdx);      // an older save: default
  CHECK(AlfPauseIdxFromStore(6) == kAlfPauseDefaultIdx && AlfPauseIdxFromStore(15) == kAlfPauseDefaultIdx);
  // the old gap byte (0 or 1, high nibble 0) must still decode to a valid gap and the default pause
  for (uint8_t g = 0; g < 2; ++g) CHECK((g & 0x0F) == g && AlfPauseIdxFromStore(g >> 4) == kAlfPauseDefaultIdx);
}

// Review c6036e99 (High): a C8051 receiver stretches SCL at the ACK slot.
// The STOP must wait for SCL to really rise, or it releases SDA under a low
// clock (no STOP) and still reports success.
static void test_clear_to_stop_waits_out_stretch() {
  Wire w; Pins p{w};
  w.stretch_at_fall = 1; w.stretch_us = 40;      // ISR latency on the ACK clock
  w.hold_from_fall = 1; w.hold_until_fall = 2;   // then it ACKs
  const ClearResult r = ClearToStop(p);
  CHECK(r.stop && w.stops == 1 && w.starts == 0);
  CHECK(w.line_scl() && w.line_sda());
}

static void test_clear_to_stop_stretch_forever_fails() {
  Wire w; Pins p{w};
  w.stretch_at_fall = 1; w.stretch_us = 1000000;
  const ClearResult r = ClearToStop(p);
  CHECK(!r.stop);                                // never claims a STOP it can't see
  CHECK(w.stops == 0 && w.starts == 0);
}

// Review c6036e99 (Medium): the 272e STARTs right after our STOP. The first
// SDA-high with SCL high is the STOP; we must stop there and not cut it.
static void test_clear_to_stop_leaves_a_fast_start_alone() {
  Wire w; Pins p{w};
  w.other_start_after_stop_us = 1;
  const ClearResult r = ClearToStop(p);
  CHECK(r.stop && r.clocks == 0);
  CHECK(w.stops == 1);
}

int main() {
  test_clear_to_stop_waits_out_stretch();
  test_clear_to_stop_stretch_forever_fails();
  test_clear_to_stop_leaves_a_fast_start_alone();
  test_old_stop_fails_on_ack_slot();
  test_clear_to_stop_through_ack();
  test_clear_to_stop_through_data_bits();
  test_clear_to_stop_held_sda_then_ack();
  test_clear_to_stop_clean_bus();
  test_clear_to_stop_gives_up();
  test_alf_pause();
  test_alf_pause_choices();
  test_window();
  test_stop_is_a_real_stop();
  test_release_does_nothing_on_free_sda();
  test_release_frees_a_held_sda();
  test_release_gives_up_after_nine();
  test_gap();
  test_gap_wrap();
  test_backoff_range_and_spread();
  printf("test_bus_release: %d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}
