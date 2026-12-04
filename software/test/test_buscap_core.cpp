// Host tests for the pure parts of the bus capture (src/BusCapCore.h).
#include <cstdio>
#include "../src/BusCapCore.h"

using namespace BusCap;

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

int main() {
  // threshold: strictly above half of full scale reads 1
  CHECK(PadBit(0, 12) == 0);
  CHECK(PadBit(2047, 12) == 0);
  CHECK(PadBit(2048, 12) == 1);   // half of 4095 is 2047.5
  CHECK(PadBit(2049, 12) == 1);
  CHECK(PadBit(4095, 12) == 1);
  CHECK(PadBit(511, 10) == 0);
  CHECK(PadBit(512, 10) == 1);
  CHECK(PadBit(127, 8) == 0);
  CHECK(PadBit(128, 8) == 1);
  // 3.3 V rail: a 12-bit full-scale code is 3300 mV, mid code ~1650 mV
  CHECK(CodeToMv(0, 12) == 0);
  CHECK(CodeToMv(4095, 12) == 3300);
  CHECK(CodeToMv(2048, 12) == 1650);
  CHECK(CodeToMv(1023, 10) == 3300);
  CHECK(CodeToMv(255, 8) == 3300);
  CHECK(CodeToMv(40000, 12) == 3300);  // clamped, never overflows
  // the threshold and the voltage agree around 1.65 V
  CHECK(PadBit(2049, 12) == 1 && CodeToMv(2049, 12) > 1650);
  // bits out of range fall back to 12
  CHECK(FullScale(12) == 4095 && FullScale(10) == 1023 && FullScale(8) == 255);
  CHECK(FullScale(0) == 4095 && FullScale(99) == 4095);
  // the capture seam is a stub: never running, no sample
  uint16_t s = 7;
  CHECK(!Running());
  CHECK(!NewestSample(0, &s) && !NewestSample(1, &s));
  printf("%d checks, %d failed\n", checks, fails);
  return fails ? 1 : 0;
}
