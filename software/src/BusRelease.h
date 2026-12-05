#ifndef BUS_RELEASE_H_
#define BUS_RELEASE_H_
// ---------------------------------------------------------------------------
// 200e bus collision handling, pure logic (no hardware). PresetBus.cpp drives
// the pins and the LPI2C engines; host tests: test_bus_release.cpp.
//
// Why (bench 2026-12-03, docs/bench-evidence/busstuck3, 272e-collision-path.md):
// a 272e frame and a Xeno bus-MIDI frame START together, the Xeno loses
// arbitration, and the Xeno's old recovery then waited 6 s and "sent a STOP"
// by pulling SDA low while SCL was HIGH -- a START, then a STOP -- which cut
// frames in every module receiving at the time.
//
// GenerateStop(): a real STOP. SCL low first, then SDA low (data change while
// the clock is low is no condition), SCL high, then SDA high (SDA rising with
// SCL high = STOP). Open-drain only: "high" means release.
//
// GapOk(): the 272e (C8051 SMBus, bus-free timeout off) fires a pending START
// at the exact moment it sees a STOP, and its 0x04-length frames always beat
// our 0x08 frames. Waiting kStopGapUs after any STOP before our own START
// lets its START land first; we then see BBF and stay off the bus.
//
// Backoff(): after a lost arbitration, retry after a random 2..9 ms so we do
// not meet the same other master again in lockstep.
// ---------------------------------------------------------------------------
#include <stdint.h>

namespace BusRelease {

static constexpr uint32_t kStopGapUs   = 300;   // after any STOP, before our START
static constexpr uint32_t kAlfWaitUs   = 3000;  // after ALF: wait this long for the winner's STOP
static constexpr uint32_t kBackoffMinMs = 2;
static constexpr uint32_t kBackoffSpanMs = 8;   // 2..9 ms
static constexpr uint32_t kHalfBitUs   = 5;     // 100 kHz

// Pins: anything with scl(bool high), sda(bool high), wait_us(uint32_t).
template <typename Pins>
void GenerateStop(Pins &p) {
  p.scl(false); p.wait_us(kHalfBitUs);
  p.sda(false); p.wait_us(kHalfBitUs);
  p.scl(true);  p.wait_us(kHalfBitUs);
  p.sda(true);  p.wait_us(kHalfBitUs);
}

// Releases SCL and waits until it really reads high: a C8051 receiver holds
// SCL low (clock stretching) while its SMBus interrupt is pending, which is
// exactly the ACK slot recovery runs into. Bounded; false = still held low.
static constexpr uint32_t kStretchMaxUs = 25000;
template <typename Pins>
bool RaiseScl(Pins &p) {
  p.scl(true);
  for (uint32_t us = 0; us < kStretchMaxUs; ++us) {
    if (p.read_scl()) return true;
    p.wait_us(1);
  }
  return false;
}

// Pulses SCL (SDA released) until a slave lets SDA go, at most 9 times. Only
// for a bus whose SDA reads low; with SDA already high it does nothing, so no
// receiver gets clocked a phantom bit. read_sda() returns the line level.
template <typename Pins>
uint8_t ReleaseSda(Pins &p) {
  p.sda(true);
  uint8_t n = 0;
  while (!p.read_sda() && n < 9) {
    p.scl(false); p.wait_us(kHalfBitUs);
    if (!RaiseScl(p)) break;
    p.wait_us(kHalfBitUs);
    ++n;
  }
  return n;
}

// A STOP that is verified, not assumed (bench 2026-12-03, 259e-byte4-fault.md,
// review of c6036e99): after the release pulses the next clock can be a
// receiver's ACK slot (or a sender's next 0 bit), and the receiver may also
// stretch that clock. One attempt: SCL low, SDA low, SCL released and seen
// HIGH, SDA released; the STOP is the first read with SCL high and SDA high.
// That first read ends the attempt, so a START another master fires right
// after our STOP is left alone. SDA is only pulled while SCL is low and only
// released while SCL may be high, so no attempt can make a START. If a device
// still holds SDA, the attempt's clock moved it on one bit: try again.
static constexpr uint8_t kMaxClearClocks = 18;   // two bytes plus ACKs
static constexpr uint32_t kSettleUs = 10;        // SDA rise through the shifter
struct ClearResult { bool stop; uint8_t clocks; };

template <typename Pins>
ClearResult ClearToStop(Pins &p) {
  ClearResult r{false, ReleaseSda(p)};
  for (;;) {
    p.scl(false); p.wait_us(kHalfBitUs);
    p.sda(false); p.wait_us(kHalfBitUs);
    if (!RaiseScl(p)) { p.sda(true); return r; }  // clock held low: no STOP possible
    p.wait_us(kHalfBitUs);
    p.sda(true);
    for (uint32_t us = 0; us <= kSettleUs; ++us) {
      if (!p.read_scl()) break;                   // stretched again: not a STOP
      if (p.read_sda()) { r.stop = true; return r; }
      p.wait_us(1);
    }
    if (r.clocks >= kMaxClearClocks) return r;
    ++r.clocks;
  }
}

// After an arbitration loss, keep bus MIDI off for a pause (default 200 ms,
// runtime setting, choices below): a 259e that just mis-parsed a cut frame as
// a command (slot exchange, flash write) may ignore the bus for a while, and
// anything sent meanwhile lands in a stale ring. It was a fixed 1.5 s until
// the 2026-12-05 bench: a CSR early ACK cuts ~2% of bus-MIDI frames, and 1.5 s
// of silence was an audible hung note about once per ALF while the 128-entry
// TX ring filled. The cut frame stays at the ring head (pump_midi_tx pops only
// on success), so it is the first one sent when the pause ends.
// Bus MIDI only: queries, broadcasts, the X+Y chord, Cal Routine and master
// jobs keep the short Backoff() (their give-up budgets are 1-3 s).
static constexpr uint32_t kAlfPauseChoicesMs[] = {50, 100, 200, 500, 1500};
static constexpr uint8_t kAlfPauseChoices = 5;
static constexpr uint8_t kAlfPauseDefaultIdx = 2;
static constexpr uint32_t kAlfPauseDefaultMs = 200;

inline uint8_t AlfPauseIdxClamp(int i) {
  return uint8_t(i < 0 ? 0 : i >= kAlfPauseChoices ? kAlfPauseChoices - 1 : i);
}
inline uint32_t AlfPauseMsForIdx(uint8_t idx) { return kAlfPauseChoicesMs[AlfPauseIdxClamp(idx)]; }
// Not one of the choices (never stored by us): the default.
inline uint8_t AlfPauseIdxForMs(uint32_t ms) {
  for (uint8_t i = 0; i < kAlfPauseChoices; ++i)
    if (kAlfPauseChoicesMs[i] == ms) return i;
  return kAlfPauseDefaultIdx;
}
// App-data nibble: idx + 1, 0 = "never stored" (an older save) = default.
inline uint8_t AlfPauseStore(uint8_t idx) { return uint8_t(AlfPauseIdxClamp(idx) + 1); }
inline uint8_t AlfPauseIdxFromStore(uint8_t nib) {
  return (nib >= 1 && nib <= kAlfPauseChoices) ? uint8_t(nib - 1) : kAlfPauseDefaultIdx;
}
inline uint32_t AlfPauseMs(uint32_t &seed, uint32_t base_ms);

inline bool GapOk(uint32_t now_us, uint32_t last_stop_us) {
  return last_stop_us == 0 || uint32_t(now_us - last_stop_us) >= kStopGapUs;
}

// A backoff window that survives millis() wrap: active while fewer than len
// ms have passed since t0, then it clears itself (len = 0 = none).
struct Window {
  uint32_t t0 = 0, len = 0;
  void Start(uint32_t now, uint32_t ms) { t0 = now; len = ms; }
  bool Active(uint32_t now) {
    if (len && uint32_t(now - t0) < len) return true;
    len = 0;
    return false;
  }
};

// xorshift32; state must be nonzero (0 is replaced).
inline uint32_t Backoff(uint32_t &state) {
  uint32_t x = state ? state : 0x9E3779B9u;
  x ^= x << 13; x ^= x >> 17; x ^= x << 5;
  state = x;
  return kBackoffMinMs + x % kBackoffSpanMs;
}

// The Backoff (2..9 ms) stays on top of the pause: it de-synchronises two
// masters that lost to each other at the same instant, so they do not retry
// in lockstep. At 200 ms it is at most 4.5%, noise next to the pause.
inline uint32_t AlfPauseMs(uint32_t &seed, uint32_t base_ms) { return base_ms + Backoff(seed); }

// Stale LPI2C master FIFO-error flag (MSR bit 12, write-1-to-clear).
// Diagnostic only (no behaviour change): etx() counts how often a stale FEF is
// found between calls (fef_stale). Wire's wait_idle() already clears 0x7F00
// before endTransmission()'s loop, so the flag could not have caused a return
// of 5 on its own. Only FEF is cleared here: ALF/NDF/PLTF are left alone
// because etx() classifies the result from them after the call and the
// diagnostics (`b`) show them. BBF/MBF are read-only status.
static constexpr uint32_t kMsrFef = 1u << 12;
inline uint32_t StaleMsrClearMask(uint32_t msr) { return msr & kMsrFef; }

}  // namespace BusRelease
#endif  // BUS_RELEASE_H_
