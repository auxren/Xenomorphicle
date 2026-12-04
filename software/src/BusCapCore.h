// Pure parts of the 200e bus capture: no hardware, host-tested by
// test/test_buscap_core.cpp. The pad-read maths and the seam to the pad reads,
// then the ring arithmetic, freeze bookkeeping, slot rules, timing plan, dump
// formatter (format version 1) and console prefix of the capture itself
// (BusCapture.cpp). Spec: docs/superpowers/specs/2026-12-04-bus-capture-design.md.
#pragma once
#include <stdint.h>

namespace BusCap {

constexpr uint32_t kVrefMv = 3300;  // pads sit on 3.3 V, ADC reference is 3.3 V

// Full-scale code for a conversion width; anything unknown means 12 bit.
constexpr uint16_t FullScale(uint8_t bits) {
  return bits == 8 ? 255 : bits == 10 ? 1023 : 4095;
}

// Pad level: a code strictly above half of full scale (1.65 V) reads 1.
constexpr uint8_t PadBit(uint16_t code, uint8_t bits) {
  return code > (FullScale(bits) >> 1) ? 1 : 0;
}

// Code to millivolts on the 3.3 V reference, rounded, clamped to full scale.
constexpr uint16_t CodeToMv(uint16_t code, uint8_t bits) {
  const uint32_t fs = FullScale(bits);
  const uint32_t c = code > fs ? fs : code;
  return uint16_t((c * kVrefMv + fs / 2) / fs);
}

// Seam to the capture (BusCapture.cpp). While the capture owns the ADCs it
// installs a hook that returns the newest ring sample of a line (0 = SDA,
// 1 = SCL) as a 12-bit code; the pad reads then use it and must not convert
// themselves (the ADCs are in hardware-trigger mode). Null = no capture owns
// them, which is today's behaviour.
using NewestSampleFn = bool (*)(uint8_t line, uint16_t* code);
inline NewestSampleFn g_newest_sample = nullptr;

inline bool Running() { return g_newest_sample != nullptr; }
inline bool NewestSample(uint8_t line, uint16_t* code) {
  return g_newest_sample ? g_newest_sample(line, code) : false;
}

// ---- ring ------------------------------------------------------------------
// The DMA writes sample pairs into a ring of n positions (n a power of two).
// A "write position" is where the next sample will land.
constexpr uint32_t kRingN = 4096;       // samples per line in the DMA ring
constexpr uint32_t kRecoverCap = 2304;  // RECOVER slot: 200 before, 2000 after, some margin
constexpr uint32_t kMinPreUs = 200;     // every record keeps at least this before its trigger

constexpr uint32_t RingDist(uint32_t from, uint32_t to, uint32_t n) {
  return (to - from) & (n - 1);
}

// Samples written between an event (write position ev_w then) and the stop
// (write position end_w). The positions give it modulo n; `est`, an
// independent estimate (elapsed time x rate), tells the whole laps.
constexpr uint32_t SamplesSince(uint32_t ev_w, uint32_t end_w, uint32_t est, uint32_t n) {
  const uint32_t d = RingDist(ev_w, end_w, n);
  return est <= d ? d : d + ((est - d + n / 2) / n) * n;
}

// The stopped ring, oldest first: n samples starting at ring position first.
// A ring that never wrapped started at position 0.
struct Frozen { uint32_t first, n; };
constexpr Frozen Freeze(uint32_t end_w, bool wrapped, uint32_t n) {
  return wrapped ? Frozen{end_w, n} : Frozen{0, end_w};
}

// Index, oldest first, of the sample taken `since` samples before the stop
// (1 = the newest). -1: never taken (0) or no longer / not yet in the ring.
constexpr int32_t IndexOf(uint32_t since, uint32_t count) {
  return (since >= 1 && since <= count) ? int32_t(count - since) : -1;
}

// The part of a frozen record a slot of cap samples keeps: all of it if it
// fits; else the newest cap samples, moved back if that would leave fewer
// than min_pre before the trigger (a late stop loses its tail, not its trigger).
struct Window { uint32_t start, count; };
constexpr Window Keep(uint32_t n, int32_t trig, uint32_t cap, uint32_t min_pre) {
  if (n <= cap) return Window{0, n};
  const uint32_t want = trig > int32_t(min_pre) ? uint32_t(trig) - min_pre : 0;
  return Window{want < n - cap ? want : n - cap, cap};
}
constexpr int32_t Rebase(int32_t idx, Window w) {
  return (idx >= int32_t(w.start) && idx < int32_t(w.start + w.count)) ? idx - int32_t(w.start) : -1;
}

// ---- causes, arming, slots ---------------------------------------------------
enum Cause : uint8_t { kCauseNone = 0, kCauseAlf, kCauseRecover, kCauseOwnTx, kCauseManual };
enum Arm : uint8_t { kArmOff = 0, kArmAlf, kArmOwnTx, kArmManual, kArmRecover };

constexpr const char* CauseName(Cause c) {
  return c == kCauseAlf ? "ALF" : c == kCauseRecover ? "RECOVER"
       : c == kCauseOwnTx ? "OWNTX" : c == kCauseManual ? "MANUAL" : "NONE";
}
constexpr const char* ArmName(Arm a) {
  return a == kArmAlf ? "ALF" : a == kArmOwnTx ? "OWNTX" : a == kArmManual ? "MANUAL"
       : a == kArmRecover ? "RECOVER" : "off";
}
// Which trigger an arming takes. "Trigger now" works on either console arming;
// the wait for the recovery takes only the recovery.
constexpr bool Accepts(Arm a, Cause c) {
  return a == kArmAlf     ? (c == kCauseAlf || c == kCauseManual)
       : a == kArmOwnTx   ? (c == kCauseOwnTx || c == kCauseManual)
       : a == kArmManual  ? c == kCauseManual
       : a == kArmRecover ? c == kCauseRecover
       : false;
}
// Two slots: 0 = ALF / OWNTX / MANUAL, 1 = the RECOVER that follows an ALF.
constexpr uint8_t kSlots = 2;
constexpr uint8_t SlotOf(Cause c) { return c == kCauseRecover ? 1 : 0; }
constexpr uint32_t SlotCap(uint8_t slot) { return slot ? kRecoverCap : kRingN; }
// After an ALF record the capture re-arms once, for our recovery.
constexpr Arm NextArm(Cause frozen) { return frozen == kCauseAlf ? kArmRecover : kArmOff; }
// The ring stops this long after its trigger.
constexpr uint32_t PostUs(Cause c) { return c == kCauseRecover ? 2000 : 1000; }
// The recovery must start within this of the ALF record.
constexpr uint32_t kRecoverWindowMs = 10000;
constexpr bool RecoverWindowOpen(uint32_t now_ms, uint32_t alf_ms) {
  return uint32_t(now_ms - alf_ms) < kRecoverWindowMs;
}

// ---- timing plan ---------------------------------------------------------------
// ADC clock = bus clock / 2^adiv, the fastest at or under 40 MHz (ADLPC=0,
// ADHSC=1). One 10-bit conversion with ADSTS=1, no averaging:
//   4 (first conversion) + 21 (10 bit) + 5 (sample) + 2 (high speed) = 32 ADC
//   clocks, plus 2 bus clocks.
// The trigger is a QTimer output that toggles every comp+1 bus clocks; one
// rising edge, so one sample pair, every 2*(comp+1). The period is the target
// (1 us) or, if the conversion would not fit with 5 % to spare, longer.
constexpr uint32_t kAdcMaxHz = 40000000;
constexpr uint32_t kConvAdcClocks = 32;
constexpr uint32_t kConvBusClocks = 2;
constexpr uint8_t kCaptureBits = 10;
struct Timing {
  uint8_t adiv;       // ADC_CFG ADIV code
  uint16_t comp;      // QTimer COMP1
  uint32_t adck_hz, conv_ns, rate_hz;
};
constexpr Timing PlanTiming(uint32_t f_bus, uint32_t target_hz = 1000000) {
  uint8_t adiv = 0;
  while (adiv < 3 && (f_bus >> adiv) > kAdcMaxHz) ++adiv;
  const uint32_t adck = f_bus >> adiv;
  const uint32_t conv_ns =
      uint32_t((uint64_t(kConvAdcClocks) * 1000000000u + adck - 1) / adck) +
      uint32_t((uint64_t(kConvBusClocks) * 1000000000u + f_bus - 1) / f_bus);
  const uint32_t need_ns = conv_ns + conv_ns / 20;
  uint32_t half = (f_bus + target_hz) / (2 * target_hz);   // ticks per toggle, rounded
  const uint32_t min_half = uint32_t((uint64_t(need_ns) * f_bus + 1999999999u) / 2000000000u);
  if (half < min_half) half = min_half;
  if (half < 1) half = 1;
  if (half > 65536) half = 65536;
  return Timing{adiv, uint16_t(half - 1), adck, conv_ns, f_bus / (2 * half)};
}

// ---- slot storage: one sample pair (two codes of up to 12 bits) in 3 bytes ------
constexpr uint32_t kPackedBytes = 3;
inline void Pack(uint8_t* p, uint16_t sda, uint16_t scl) {
  p[0] = uint8_t(sda);
  p[1] = uint8_t(((sda >> 8) & 0x0F) | ((scl & 0x0F) << 4));
  p[2] = uint8_t(scl >> 4);
}
inline void Unpack(const uint8_t* p, uint16_t* sda, uint16_t* scl) {
  *sda = uint16_t(p[0] | ((p[1] & 0x0F) << 8));
  *scl = uint16_t((p[1] >> 4) | (p[2] << 4));
}

// ---- a frozen record and its dump (format version 1) ------------------------------
constexpr uint8_t kTxMax = 32;   // our frame: address byte, then payload
struct Record {
  bool filled;
  bool late;           // the stop came after the ring had overwritten the trigger (trig is then 0)
  Cause cause;
  uint8_t bits;        // 8, 10 or 12
  uint8_t tx_len;      // 0 = no frame ("tx=-")
  uint16_t n, trig;    // samples per line; index of the sample at the trigger
  int16_t tx_start;    // index of the sample at the start of our transmit, -1 = outside
  int16_t tx_end;      // index when Wire.endTransmission() returned, -1 = not yet / outside
  uint32_t rate_hz, t_ms, msr, overruns;
  uint8_t tx[kTxMax];
};

using SinkFn = void (*)(void* ctx, const char* s, uint32_t len);

namespace detail {
struct Out {
  SinkFn sink;
  void* ctx;
  char buf[72];
  uint32_t len;
  void flush() { if (len) sink(ctx, buf, len); len = 0; }
  void ch(char c) { if (len >= sizeof(buf)) flush(); buf[len++] = c; }
  void str(const char* s) { while (*s) ch(*s++); }
  void hex(uint32_t v, uint8_t digits) {
    while (digits--) ch("0123456789ABCDEF"[(v >> (4 * digits)) & 0xF]);
  }
  void dec(uint32_t v) {
    char t[10];
    uint8_t k = 0;
    do { t[k++] = char('0' + v % 10); v /= 10; } while (v);
    while (k) ch(t[--k]);
  }
  void sdec(int32_t v) { if (v < 0) { ch('-'); dec(uint32_t(-v)); } else dec(uint32_t(v)); }
};
}  // namespace detail

// Writes one block, "BUSCAP 1" to "END n". packed: n sample pairs (Pack()),
// oldest first. Hex is upper case; msr is 8 digits; tx bytes run together.
// One key beyond the spec's, only on a damaged record: late=1.
inline void Dump(const Record& r, const uint8_t* packed, SinkFn sink, void* ctx) {
  detail::Out o{sink, ctx, {}, 0};
  o.str("BUSCAP 1\n");
  o.str("rate_hz="); o.dec(r.rate_hz);
  o.str(" bits="); o.dec(r.bits);
  o.str(" vref_mv="); o.dec(kVrefMv);
  o.str(" n="); o.dec(r.n);
  o.str(" trig="); o.dec(r.trig);
  o.str(" cause="); o.str(CauseName(r.cause));
  if (r.late) o.str(" late=1");
  o.str("\nt_ms="); o.dec(r.t_ms);
  o.str(" msr="); o.hex(r.msr, 8);
  o.str(" overruns="); o.dec(r.overruns);
  o.str("\ntx=");
  if (r.tx_len) {
    for (uint8_t i = 0; i < r.tx_len && i < kTxMax; ++i) o.hex(r.tx[i], 2);
  } else {
    o.ch('-');
  }
  o.str(" tx_start="); o.sdec(r.tx_start);
  o.str(" tx_end="); o.sdec(r.tx_end);
  o.ch('\n');
  o.flush();
  for (uint32_t i = 0; i < r.n; ++i) {
    uint16_t sda = 0, scl = 0;
    Unpack(packed + kPackedBytes * i, &sda, &scl);
    if (o.len + 7 > sizeof(o.buf)) o.flush();   // whole lines per write
    o.hex(sda, 3);
    o.hex(scl, 3);
    o.ch('\n');
  }
  o.str("END "); o.dec(r.n);
  o.ch('\n');
  o.flush();
}

// ---- console prefix -------------------------------------------------------------
// '~' then one letter (a o t x s d p). Any other byte after the prefix cancels
// and is swallowed, so a stray '~' never turns the next byte into a command;
// a prefix left alone for 3 s expires.
constexpr char kConsolePrefix = '~';
class ConsolePrefix {
 public:
  enum : int { kNone = 0, kEaten = 1 };   // else: the command letter
  int Feed(int c, uint32_t now_ms) {
    if (pending_) {
      pending_ = false;
      if (uint32_t(now_ms - t0_) <= 3000) {
        for (const char* k = "aotxsdp"; *k; ++k) if (c == *k) return c;
        return kEaten;
      }
    }
    if (c != kConsolePrefix) return kNone;
    pending_ = true;
    t0_ = now_ms;
    return kEaten;
  }
  bool Pending() const { return pending_; }

 private:
  bool pending_ = false;
  uint32_t t0_ = 0;
};

}  // namespace BusCap
