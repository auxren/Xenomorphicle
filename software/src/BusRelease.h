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

// Pulses SCL (SDA released) until a slave lets SDA go, at most 9 times. Only
// for a bus whose SDA reads low; with SDA already high it does nothing, so no
// receiver gets clocked a phantom bit. read_sda() returns the line level.
template <typename Pins>
uint8_t ReleaseSda(Pins &p) {
  p.sda(true);
  uint8_t n = 0;
  while (!p.read_sda() && n < 9) {
    p.scl(false); p.wait_us(kHalfBitUs);
    p.scl(true);  p.wait_us(kHalfBitUs);
    ++n;
  }
  return n;
}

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

}  // namespace BusRelease
#endif  // BUS_RELEASE_H_
