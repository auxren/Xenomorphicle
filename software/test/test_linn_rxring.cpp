// Host test for src/LinnRxRing.h: order is preserved (no coalescing), so an
// RPN burst queued behind a note reaches the engine intact.
#include <cstdio>
#include "../src/LinnRxRing.h"
#include "../src/LinnEngine.h"

static int checks = 0, fails = 0;
#define CHECK(cond) do { checks++; if (!(cond)) { fails++; \
  printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)

static LinnRxRing ring;

static void test_rpn_burst_order() {
  ring.reset();
  const uint8_t msgs[6][3] = {
    {0x91, 60, 100}, {0xB1, 101, 0}, {0xB1, 100, 0},
    {0xB1, 6, 24}, {0xB1, 101, 127}, {0xB1, 100, 127}};
  for (auto &m : msgs) CHECK(ring.push(m[0], m[1], m[2]));
  CHECK(ring.pending() == 6);
  linn::Tracker t; t.Reset(48);
  for (auto &m : msgs) {
    uint32_t v = 0; CHECK(ring.peek(v));
    CHECK((uint8_t)v == m[0] && (uint8_t)(v >> 8) == m[1] && (uint8_t)(v >> 16) == m[2]);
    ring.pop();
    t.OnMessage((uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16));
  }
  CHECK(ring.pending() == 0);
  CHECK(t.Chan(1).range == 24);   // data entry took effect as range
  CHECK(t.Fader(5) == 0);         // and was not read as Fader 6
}

static void test_same_stream_not_merged() {
  ring.reset();
  ring.push(0xB1, 74, 1); ring.push(0xB1, 74, 2); ring.push(0xB1, 74, 3);
  CHECK(ring.pending() == 3);
}

static void test_overflow_and_wrap() {
  ring.reset();
  for (int i = 0; i < 128; ++i) CHECK(ring.push(0x90, (uint8_t)i, 1));
  CHECK(!ring.push(0x90, 0, 1));
  CHECK(ring.dropped == 1);
  uint32_t v = 0; CHECK(ring.peek(v)); CHECK(((v >> 8) & 0xFF) == 0);   // newest dropped
  for (int i = 0; i < 300; ++i) { ring.pop(); ring.push(0x90, (uint8_t)i, 1); }
  CHECK(ring.pending() == 128);
}

int main() {
  test_rpn_burst_order();
  test_same_stream_not_merged();
  test_overflow_and_wrap();
  printf("test_linn_rxring: %d checks, %d failures\n", checks, fails);
  return fails != 0;
}
