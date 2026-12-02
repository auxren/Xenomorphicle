// Host tests for the LinnStrument app's voice/expression tracker
// (src/LinnEngine.h). Pure and allocation-free, so it runs here unchanged.
#include <cstdio>
#include <cstdint>

#include "../src/LinnEngine.h"

using namespace linn;

static int checks = 0, fails = 0;
#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { fails++; printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
  } while (0)

static void rpn(Tracker& t, uint8_t ch, uint8_t msb, uint8_t lsb, uint8_t val) {
  t.OnMessage(0xB0 | ch, 101, msb);
  t.OnMessage(0xB0 | ch, 100, lsb);
  t.OnMessage(0xB0 | ch, 6, val);
}

static void test_note_on_off_tracks_held() {
  Tracker t; t.Reset(48);
  t.OnMessage(0x91, 60, 100);
  CHECK(t.HeldCount() == 1);
  CHECK(t.HeldAt(0).ch == 1);
  CHECK(t.HeldAt(0).note == 60);
  t.OnMessage(0x81, 60, 0);
  CHECK(t.HeldCount() == 0);
}

static void test_velocity_zero_is_note_off() {
  Tracker t; t.Reset(48);
  t.OnMessage(0x91, 60, 100);
  t.OnMessage(0x91, 60, 0);
  CHECK(t.HeldCount() == 0);
}

static void test_same_note_two_channels_independent() {
  Tracker t; t.Reset(48);
  t.OnMessage(0x91, 60, 100);
  t.OnMessage(0x92, 60, 100);
  t.OnMessage(0x81, 60, 0);
  CHECK(t.HeldCount() == 1);
  CHECK(t.HeldAt(0).ch == 2);
}

static void test_expression_before_note_on_applies() {
  Tracker t; t.Reset(48);
  t.OnMessage(0xE2, 0x00, 0x60);
  t.OnMessage(0xD2, 90, 0);
  t.OnMessage(0x92, 64, 100);
  CHECK(t.Chan(2).bend == 4096);
  CHECK(t.Chan(2).pressure == 90);
}

static void test_rpn0_sets_channel_range() {
  Tracker t; t.Reset(48);
  rpn(t, 3, 0, 0, 24);
  CHECK(t.Chan(3).range == 24);
  CHECK(t.Chan(4).range == 48);
}

static void test_mcm_resets_member_ranges() {
  Tracker t; t.Reset(48);
  rpn(t, 3, 0, 0, 24);
  rpn(t, 0, 0, 6, 15);
  CHECK(t.Chan(3).range == 48);
}

static void test_faders_cc1_to_8() {
  Tracker t; t.Reset(48);
  t.OnMessage(0xB0, 1, 127);
  t.OnMessage(0xB0, 8, 64);
  t.OnMessage(0xB0, 9, 99);
  CHECK(t.Fader(0) == 127);
  CHECK(t.Fader(7) == 64);
  for (uint8_t i = 1; i < 7; ++i) CHECK(t.Fader(i) == 0);
}

static void test_held_overflow_drops_newest() {
  Tracker t; t.Reset(48);
  for (uint8_t n = 0; n < 17; ++n) t.OnMessage(0x90, 40 + n, 100);
  CHECK(t.HeldCount() == 16);
  CHECK(t.HeldAt(15).note == 55);
}

static void test_release_velocity_recorded() {
  Tracker t; t.Reset(48);
  t.OnMessage(0x91, 60, 100);
  t.OnMessage(0x81, 60, 77);
  CHECK(t.LastReleaseVel() == 77);
}

static void test_cc74_y_and_note_on_count() {
  Tracker t; t.Reset(48);
  t.OnMessage(0xB5, 74, 33);
  CHECK(t.Chan(5).y == 33);
  t.OnMessage(0x95, 60, 100);
  t.OnMessage(0x95, 62, 100);
  CHECK(t.NoteOnCount() == 2);
  t.OnMessage(0xE0, 0x00, 0x00);
  CHECK(t.Chan(0).bend == -8192);
}

static void test_set_default_range() {
  Tracker t; t.Reset(48);
  t.SetDefaultRange(12);
  CHECK(t.Chan(7).range == 12);
}

int main() {
  test_note_on_off_tracks_held();
  test_velocity_zero_is_note_off();
  test_same_note_two_channels_independent();
  test_expression_before_note_on_applies();
  test_rpn0_sets_channel_range();
  test_mcm_resets_member_ranges();
  test_faders_cc1_to_8();
  test_held_overflow_drops_newest();
  test_release_velocity_recorded();
  test_cc74_y_and_note_on_count();
  test_set_default_range();
  printf("test_linn_engine: %d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}
