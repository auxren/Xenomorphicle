// Pins the "bus MIDI thru defaults OFF" decision (src/BusThruDefaults.h).
// The firmware sources are not host-compilable, so the wiring is checked as
// source text: each default must come from the constants, and the constants
// must say OFF.
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include "../src/BusThruDefaults.h"

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static std::string slurp(const char *p) {
  std::ifstream f(p);
  std::stringstream s; s << f.rdbuf();
  return s.str();
}
static bool has(const std::string &s, const char *t) { return s.find(t) != std::string::npos; }

int main() {
  // constants: bus bit set by default, nothing else; devices start suppressed
  CHECK(BusThru::kDefaultThruDisable == (1 << 5));
  CHECK((BusThru::kDefaultThruDisable & ~BusThru::kBusMask) == 0);
  CHECK(BusThru::kDefaultNoBusThru == 1);

  const std::string hs = slurp("../src/HSUtils.cpp");
  const std::string cap = slurp("../src/apps/CaptainMIDI.h");
  const std::string hsh = slurp("../src/HSUtils.h");
  CHECK(!hs.empty() && !cap.empty() && !hsh.empty());

  // mask matches the real enum
  CHECK(has(hsh, "mMaskBus = (1 << 5)"));
  CHECK(has(hs, "static_assert(BusThru::kBusMask == mMaskBus"));

  // global default
  CHECK(has(hs, "uint8_t midi_thru_disable = BusThru::kDefaultThruDisable;"));
  CHECK(!has(hs, "uint8_t midi_thru_disable = 0;"));

  // Captain: new profile, per-port live copy, departure reset, no-profile arrival
  CHECK(has(cap, "uint8_t no_bus_thru = BusThru::kDefaultNoBusThru;"));
  CHECK(has(cap, "port_no_bus_thru[2] = {BusThru::kDefaultNoBusThru, BusThru::kDefaultNoBusThru};"));
  CHECK(has(cap, "port_no_bus_thru[port] = BusThru::kDefaultNoBusThru;"));
  CHECK(has(cap, ": BusThru::kDefaultNoBusThru;"));
  CHECK(!has(cap, "uint8_t no_bus_thru = 0;"));
  CHECK(!has(cap, "port_no_bus_thru[2] = {0, 0};"));
  CHECK(!has(cap, "profiles[i].no_bus_thru : 0;"));

  // stored profiles still load verbatim (no migration): bit 8 -> no_bus_thru
  CHECK(has(cap, "profiles[i].no_bus_thru = (data >> 8) & 1;"));

  printf("%d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}
