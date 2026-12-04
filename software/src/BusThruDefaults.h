#pragma once
// Defaults for forwarding incoming MIDI onto the 200e preset bus (cmd 0x0F).
// Bus MIDI thru defaults OFF: forwarded notes caused arbitration-loss faults
// on the 200e bus on the bench. Pure constants so a host test can pin them.
#include <stdint.h>

namespace BusThru {
// Equals HS::mMaskBus (static_assert'ed in HSUtils.cpp). Set in
// midi_thru_disable = thru to the bus disabled; other destinations stay on.
constexpr uint8_t kBusMask = 1 << 5;
constexpr uint8_t kDefaultThruDisable = kBusMask;
// Captain per-USB-host-device "Bus" row: 1 = suppressed. A device with no
// stored profile, and a new DeviceProfile, start suppressed.
constexpr uint8_t kDefaultNoBusThru = 1;
}
