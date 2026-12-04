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
  CHECK(BusThru::kDefaultThruDisable == ((1 << 5) | (1 << 7)));
  CHECK((BusThru::kDefaultThruDisable & ~(BusThru::kBusMask | BusThru::kChoiceBit)) == 0);
  CHECK(BusThru::kDefaultNoBusThru == 1);

  // --- retroactive migration decision (pure) ---
  using namespace BusThru;
  // Quadrants: old save (no choice bit) -> bus off, other bits kept, bit set
  CHECK(MigrateThruDisable(0x00) == (kBusMask | kChoiceBit));          // old "all on"
  CHECK(MigrateThruDisable(0x03) == (0x03 | kBusMask | kChoiceBit));   // other offs kept
  // new save: respected both ways (choice bit present)
  CHECK(MigrateThruDisable(kChoiceBit) == kChoiceBit);                 // user chose bus ON
  CHECK(MigrateThruDisable(kChoiceBit | kBusMask) == (kChoiceBit | kBusMask));
  CHECK(MigrateThruDisable(MigrateThruDisable(0)) == MigrateThruDisable(0));  // idempotent
  // Captain profile: old word (bit 8 = 0, no choice bit) -> off
  CHECK(ProfileNoBusThru(0xA5ULL << 48) == 1);
  CHECK(ProfileNoBusThru((0xA5ULL << 48) | kProfileNoBusBit) == 1);
  // new word: ON sticks, OFF sticks
  CHECK(ProfileNoBusThru(ProfileBusBits(0)) == 0);
  CHECK(ProfileNoBusThru(ProfileBusBits(1)) == 1);

  // Captain per-device Bus row is authoritative for the bus bit
  CHECK((ThruExclude(0, kDefaultThruDisable, kBusMask) & kBusMask) == 0);                // device ON, global OFF -> sends to bus
  CHECK((ThruExclude(kBusMask, 0, kBusMask) & kBusMask) != 0);               // device OFF, global ON -> never
  CHECK((ThruExclude(0, kDefaultThruDisable, 0) & kBusMask) != 0);           // other sources follow global
  CHECK((ThruExclude(0, 0x03, kBusMask) & 0x03) == 0x03);                    // other global offs still apply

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

  // migration wiring: load goes through the helpers, save writes the choice bit
  const std::string quad = slurp("../src/apps/Quadrants.h");
  CHECK(has(quad, "midi_thru_disable = BusThru::MigrateThruDisable(midi_thru_disable);"));
  CHECK(has(cap, "profiles[i].no_bus_thru = BusThru::ProfileNoBusThru(data);"));
  CHECK(has(cap, "BusThru::ProfileBusBits(profiles[i].no_bus_thru)"));
  CHECK(!has(cap, "profiles[i].no_bus_thru = (data >> 8) & 1;"));
  CHECK(has(hs, "static_assert(BusThru::kChoiceBit == mMaskReserved2"));

  CHECK(has(cap, "midi_thru(msg, exclude, own);"));
  CHECK(has(cap, "BusThru::ThruExclude(exclude, HS::midi_thru_disable, own)"));

  printf("%d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}
