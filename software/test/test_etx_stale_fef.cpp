// Stale LPI2C FEF: the mask helper (src/BusRelease.h) and a source check that
// etx() in PresetBus.cpp applies it before Wire.endTransmission().
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include "../src/BusRelease.h"

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

int main() {
  using namespace BusRelease;
  CHECK(StaleMsrClearMask(0x00001001) == 0x1000);   // bench1204b `b`: msr=00001001
  CHECK(StaleMsrClearMask(0x00000000) == 0);
  CHECK(StaleMsrClearMask(0x00007F00) == 0x1000);   // only FEF of the W1C set
  CHECK(StaleMsrClearMask(0xFFFFFFFF) == 0x1000);   // never ALF/NDF/PLTF/BBF/MBF
  CHECK(StaleMsrClearMask(0x00000C00 | 0x01000000 | 0x02000000) == 0);  // ALF/NDF-ish, BBF, MBF untouched

  std::ifstream f("../src/PresetBus.cpp");
  CHECK(f.good());
  std::stringstream ss; ss << f.rdbuf();
  const std::string src = ss.str();
  const size_t b = src.find("static uint8_t etx(");
  CHECK(b != std::string::npos);
  const size_t e = b == std::string::npos ? b : src.find("\n}\n", b);
  const std::string body = (b == std::string::npos || e == std::string::npos) ? "" : src.substr(b, e - b);
  const size_t call = body.find("r = Wire.endTransmission()");
  const size_t helper = body.find("BusRelease::StaleMsrClearMask(LPI2C1_MSR)");
  const size_t write = body.find("LPI2C1_MSR = ");
  CHECK(call != std::string::npos);
  CHECK(helper != std::string::npos && helper < call);
  CHECK(write != std::string::npos && write < call);
  printf("test_etx_stale_fef: %d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}
