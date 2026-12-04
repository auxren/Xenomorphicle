#pragma once
// Defaults for forwarding incoming MIDI onto the 200e preset bus (cmd 0x0F).
// Bus MIDI thru defaults OFF: forwarded notes caused arbitration-loss faults
// on the 200e bus on the bench. Pure constants/helpers so a host test can pin
// them.
//
// Retroactive default-off, without a boot pass: the old saves carry no
// version, and the global value lives in many Quadrants bank/slot files that
// a boot-time GLOBALS.CFG pass cannot reach. So each stored value carries its
// own "choice recorded" bit, absent in every old save:
//   - Quadrants thru mask (HS::midi_thru_disable): bit 7 (mMaskReserved2).
//   - Captain DeviceProfile word: bit 9 (bit 8 is no_bus_thru).
// A stored value without the bit is read as "bus thru off" (migration on
// load); every save writes the bit, so a later user choice of ON sticks.
#include <stdint.h>

namespace BusThru {
// Equals HS::mMaskBus (static_assert'ed in HSUtils.cpp). Set in
// midi_thru_disable = thru to the bus disabled; other destinations stay on.
constexpr uint8_t kBusMask = 1 << 5;
// Equals HS::mMaskReserved2; no destination uses it.
constexpr uint8_t kChoiceBit = 1 << 7;
constexpr uint8_t kDefaultThruDisable = kBusMask | kChoiceBit;
// Captain per-USB-host-device "Bus" row: 1 = suppressed. A device with no
// stored profile, and a new DeviceProfile, start suppressed.
constexpr uint8_t kDefaultNoBusThru = 1;

// Quadrants: value read from a saved bank/slot.
constexpr uint8_t MigrateThruDisable(uint8_t stored) {
  return (stored & kChoiceBit) ? stored : uint8_t(stored | kBusMask | kChoiceBit);
}

// Captain: DeviceProfile bits in the stored profile word.
constexpr uint64_t kProfileNoBusBit = uint64_t(1) << 8;
constexpr uint64_t kProfileChoiceBit = uint64_t(1) << 9;
constexpr uint8_t ProfileNoBusThru(uint64_t word) {
  return (word & kProfileChoiceBit) ? uint8_t((word >> 8) & 1) : kDefaultNoBusThru;
}
constexpr uint64_t ProfileBusBits(uint8_t no_bus_thru) {
  return kProfileChoiceBit | (no_bus_thru ? kProfileNoBusBit : 0);
}

// Captain: the destinations a thru message is NOT sent to. `own` is the set of
// destinations the source's own setting already decided (Captain's per-device
// "Bus" row owns the bus bit for that device's traffic): the global thru mask
// does not apply to them, so a per-device ON sends to the bus even while the
// global default is OFF, and a per-device OFF (put into `exclude` by the
// caller) never sends.
constexpr uint8_t ThruExclude(uint8_t exclude, uint8_t global_disable, uint8_t own) {
  return uint8_t(exclude | (global_disable & ~own));
}
}
