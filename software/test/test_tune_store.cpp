// Host tests for the autotune table codec (src/TuneStore.h).
#include <cstdio>
#include <cstdint>
#include "../src/TuneStore.h"

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static void fill(uint16_t p[11]) {
  p[0] = 0x1234; for (int i = 1; i < 10; ++i) p[i] = uint16_t(i * 0x1111); p[10] = 0xFFFF;
}

static void test_round_trip() {
  uint16_t in[11], out[11] = {0}; fill(in);
  TuneStore::Words w = TuneStore::Pack(true, 2, in);
  bool valid = false; uint8_t scale = 0;
  CHECK(TuneStore::Unpack(w, &valid, &scale, out));
  CHECK(valid); CHECK(scale == 2);
  for (int i = 0; i < 11; ++i) CHECK(out[i] == in[i]);
  CHECK((w.pts[0] & 0xffff) == 0x1234);       // low first
  CHECK((w.pts[2] >> 48) == 0);               // last word holds 3
}
static void test_invalid_round_trip() {
  uint16_t in[11], out[11]; fill(in);
  TuneStore::Words w = TuneStore::Pack(false, 1, in);
  bool valid = true; uint8_t scale = 0;
  CHECK(TuneStore::Unpack(w, &valid, &scale, out));
  CHECK(!valid);
}
static void test_bad_magic_rejected() {
  uint16_t in[11], out[11]; fill(in);
  for (int i = 0; i < 11; ++i) out[i] = 7;
  TuneStore::Words w = TuneStore::Pack(true, 1, in);
  w.meta &= ~uint64_t(0xff);
  bool valid = false; uint8_t scale = 9;
  CHECK(!TuneStore::Unpack(w, &valid, &scale, out));
  CHECK(!valid); CHECK(scale == 9);
  for (int i = 0; i < 11; ++i) CHECK(out[i] == 7);
}
static void test_bad_version_rejected() {
  uint16_t in[11], out[11]; fill(in);
  TuneStore::Words w = TuneStore::Pack(true, 1, in);
  w.meta = (w.meta & ~(uint64_t(0xff) << 32)) | (uint64_t(2) << 32);
  bool valid = false; uint8_t scale = 9;
  CHECK(!TuneStore::Unpack(w, &valid, &scale, out));
  CHECK(scale == 9);
}
static void test_scale_kept() {
  uint16_t in[11], out[11]; fill(in);
  for (uint8_t s = 1; s <= 2; ++s) {
    TuneStore::Words w = TuneStore::Pack(true, s, in);
    bool valid; uint8_t scale = 0;
    CHECK(TuneStore::Unpack(w, &valid, &scale, out));
    CHECK(scale == s);
  }
}

int main() {
  test_round_trip(); test_invalid_round_trip(); test_bad_magic_rejected();
  test_bad_version_rejected(); test_scale_kept();
  printf("%d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}
