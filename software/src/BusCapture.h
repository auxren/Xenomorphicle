// 200e bus capture: ADC1 samples SDA (pin 18) and ADC2 samples SCL (pin 19) on
// one QTimer4 trigger through ADC_ETC, DMA writes the pairs into a ring, and
// the ring is stopped shortly after a trigger and copied into a slot the
// console dumps. Spec: docs/superpowers/specs/2026-12-04-bus-capture-design.md.
// Pure parts and the dump format: BusCapCore.h. Hardware: BusCapture.cpp.
//
// Compiled into every T41 PRESET_BUS build (BUSCAP_ENABLED). Only the '~'
// console and its Serial output are console-only (BUSCAP_CONSOLE, PRINT_DEBUG).
// An app arms it through BusDebug (BusDebug.h) and reads the records with
// SlotRecord(). Disarmed (the state at every boot) nothing here has touched a
// register and no memory is held; the hooks are one byte compare each.
#pragma once
#include <stdint.h>

#include "BusCapCore.h"

#if defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)
#define BUSCAP_ENABLED 1
#if defined(PRINT_DEBUG)
#define BUSCAP_CONSOLE 1
#endif
#endif

namespace BusCap {

#ifdef BUSCAP_ENABLED

enum Phase : uint8_t {
  kIdle = 0,   // disarmed: hardware untouched
  kRunning,    // ring running, waiting for a trigger
  kPost,       // triggered: the ring stops when the post time is up
  kStopped,    // timer stopped; Service() copies the record out
};
extern volatile uint8_t g_phase;

void PollSlow();
void TriggerSlow(Cause c);
void TxStartSlow(uint8_t addr7, const uint8_t* f, uint8_t n);
void TxEndSlow();
void ServiceSlow();

// Stops the ring once the post-trigger time is up. Called from the core timer
// ISR (every 60 us), from the wait loops of etx() and of the bit-banged
// recovery, and from Service(). Never FLASHMEM; nothing to do unless triggered.
inline void Poll() {
  if (__builtin_expect(g_phase == kPost, 0)) PollSlow();
}
// A trigger. Ignored unless the ring is running and armed for this cause.
inline void Trigger(Cause c) {
  if (__builtin_expect(g_phase == kRunning, 0)) TriggerSlow(c);
}
// Our master transmit is about to start: address, then the payload (may be null).
inline void TxStart(uint8_t addr7, const uint8_t* f, uint8_t n) {
  if (__builtin_expect(g_phase == kRunning, 0)) TxStartSlow(addr7, f, n);
}
// Wire.endTransmission() has returned: the end of the window that holds our START.
inline void TxEnd() {
  if (__builtin_expect(g_phase == kRunning || g_phase == kPost, 0)) TxEndSlow();
}
// Main loop: copies a stopped ring into its slot, re-arms for the recovery
// after an ALF record, gives the hardware back when the capture is over.
inline void Service() {
  if (__builtin_expect(g_phase != kIdle, 0)) ServiceSlow();
}

// App API (main loop only; all of it is FLASHMEM, none of it is a hot path).
// Arm: take the hardware and start the ring for an ALF (and the recovery after
// it). false = refused (hardware busy, no memory, no DMA channel). Arming again
// while armed restarts the ring and discards nothing the app has not read.
bool AppArm();
bool IsArmed();   // the ring is acquired (any phase but idle)
// Disarm: stop and give the hardware and the ring memory back. keep_records
// false also frees the two record slots, so nothing at all is held (the state
// at boot).
void AppDisarm(bool keep_records);
// A frozen record and its packed samples (Unpack, kPackedBytes each); null if
// the slot is empty (slot 0 = ALF / OWNTX / MANUAL, 1 = the RECOVER after an ALF).
const Record* SlotRecord(uint8_t slot, const uint8_t** packed);

#ifdef BUSCAP_CONSOLE
// Console: one of a o t x s d (p is the pad read, in PresetBus.cpp).
void Console(char c);
#endif

#else

inline void Poll() {}
inline void Trigger(Cause) {}
inline void TxStart(uint8_t, const uint8_t*, uint8_t) {}
inline void TxEnd() {}
inline void Service() {}
inline bool AppArm() { return false; }
inline bool IsArmed() { return false; }
inline void AppDisarm(bool) {}
inline const Record* SlotRecord(uint8_t, const uint8_t** packed) { if (packed) *packed = nullptr; return nullptr; }

#endif

}  // namespace BusCap
