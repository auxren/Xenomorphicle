// Host tests for the pure parts of the bus capture (src/BusCapCore.h).
#include <cstdio>
#include <cstring>
#include <string>
#include "../src/BusCapCore.h"

using namespace BusCap;

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

int main() {
  // threshold: strictly above half of full scale reads 1
  CHECK(PadBit(0, 12) == 0);
  CHECK(PadBit(2047, 12) == 0);
  CHECK(PadBit(2048, 12) == 1);   // half of 4095 is 2047.5
  CHECK(PadBit(2049, 12) == 1);
  CHECK(PadBit(4095, 12) == 1);
  CHECK(PadBit(511, 10) == 0);
  CHECK(PadBit(512, 10) == 1);
  CHECK(PadBit(127, 8) == 0);
  CHECK(PadBit(128, 8) == 1);
  // 3.3 V rail: a 12-bit full-scale code is 3300 mV, mid code ~1650 mV
  CHECK(CodeToMv(0, 12) == 0);
  CHECK(CodeToMv(4095, 12) == 3300);
  CHECK(CodeToMv(2048, 12) == 1650);
  CHECK(CodeToMv(1023, 10) == 3300);
  CHECK(CodeToMv(255, 8) == 3300);
  CHECK(CodeToMv(40000, 12) == 3300);  // clamped, never overflows
  // the threshold and the voltage agree around 1.65 V
  CHECK(PadBit(2049, 12) == 1 && CodeToMv(2049, 12) > 1650);
  // bits out of range fall back to 12
  CHECK(FullScale(12) == 4095 && FullScale(10) == 1023 && FullScale(8) == 255);
  CHECK(FullScale(0) == 4095 && FullScale(99) == 4095);
  // the capture seam is a stub: never running, no sample
  uint16_t s = 7;
  CHECK(!Running());
  CHECK(!NewestSample(0, &s) && !NewestSample(1, &s));

  // ---- ring index maths (n is a power of two) ------------------------------
  CHECK(RingDist(10, 14, 4096) == 4);
  CHECK(RingDist(4090, 2, 4096) == 8);        // across the wrap
  CHECK(RingDist(7, 7, 4096) == 0);
  // samples written since an event: the position distance, plus whole laps
  // told by an independent estimate (elapsed time x rate)
  CHECK(SamplesSince(100, 1100, 1003, 4096) == 1000);   // estimate is rough
  CHECK(SamplesSince(4000, 904, 990, 4096) == 1000);    // across the wrap
  CHECK(SamplesSince(100, 100, 0, 4096) == 0);          // nothing taken yet
  CHECK(SamplesSince(100, 100, 4090, 4096) == 4096);    // exactly one lap
  CHECK(SamplesSince(100, 110, 4100, 4096) == 4106);    // one lap and a bit
  CHECK(SamplesSince(100, 110, 8200, 4096) == 8202);    // two laps
  CHECK(SamplesSince(100, 4000, 3890, 4096) == 3900);   // nearly a lap, not one
  CHECK(SamplesSince(100, 90, 4080, 4096) == 4086);     // nearly a lap, estimate low
  // oldest-first view of a stopped ring
  { Frozen f = Freeze(1234, true, 4096);  CHECK(f.first == 1234 && f.n == 4096); }
  { Frozen f = Freeze(1234, false, 4096); CHECK(f.first == 0 && f.n == 1234); }
  { Frozen f = Freeze(0, false, 4096);    CHECK(f.first == 0 && f.n == 0); }
  { Frozen f = Freeze(0, true, 4096);     CHECK(f.first == 0 && f.n == 4096); }
  // index, in that view, of the sample taken `since` samples before the stop
  CHECK(IndexOf(1000, 4096) == 3096);   // trigger 1 ms before the stop: 3096 before it
  CHECK(IndexOf(4096, 4096) == 0);      // the oldest sample
  CHECK(IndexOf(1, 4096) == 4095);      // the newest
  CHECK(IndexOf(0, 4096) == -1);        // never taken
  CHECK(IndexOf(4097, 4096) == -1);     // overwritten
  CHECK(IndexOf(500, 300) == -1);       // before the ring started
  CHECK(IndexOf(300, 300) == 0);

  // a wrapped ring unwraps oldest first, and the trigger index follows it
  {
    enum { N = 8 };
    uint16_t ring[N];
    uint32_t w = 0, total = 0, trig_w = 0;
    bool wrapped = false;
    for (uint32_t i = 0; i < 21; ++i) {          // 21 samples: wraps twice
      if (i == 18) trig_w = w;                   // trigger before sample 18
      ring[w] = uint16_t(100 + i);
      w = (w + 1) & (N - 1);
      if (++total >= N) wrapped = true;
    }
    Frozen f = Freeze(w, wrapped, N);
    CHECK(f.n == 8);
    uint16_t out[N];
    for (uint32_t i = 0; i < f.n; ++i) out[i] = ring[(f.first + i) & (N - 1)];
    CHECK(out[0] == 113 && out[7] == 120);       // samples 13..20, oldest first
    const uint32_t post = SamplesSince(trig_w, w, 3, N);
    CHECK(post == 3);                            // post count: 18, 19, 20
    const int32_t trig = IndexOf(post, f.n);
    CHECK(trig == 5 && out[trig] == 118);        // trig index after the unwrap
    CHECK(f.n - uint32_t(trig) == post);
  }

  // which part of a record a slot keeps (RECOVER: >= 200 before, the rest after)
  { Window k = Keep(4096, 3096, 4096, 200); CHECK(k.start == 0 && k.count == 4096); }
  { Window k = Keep(1000, 2, 4096, 200);    CHECK(k.start == 0 && k.count == 1000); }
  { Window k = Keep(4096, 2096, 2304, 200); CHECK(k.start == 1792 && k.count == 2304); }  // all 2000 after, 304 before
  { Window k = Keep(4096, 96, 2304, 200);   CHECK(k.start == 0 && k.count == 2304); }     // late stop: keep the trigger, lose the tail
  { Window k = Keep(4096, 1000, 2304, 200); CHECK(k.start == 800 && k.count == 2304); }
  { Window k{1792, 2304};
    CHECK(Rebase(2096, k) == 304);
    CHECK(Rebase(1791, k) == -1);      // fell before the kept part
    CHECK(Rebase(4096, k) == -1);
    CHECK(Rebase(-1, k) == -1);
    CHECK(Rebase(1792, k) == 0 && Rebase(4095, k) == 2303); }

  // tx_start inside and outside the record
  {
    // ring of 4096 stopped at w=500 (wrapped); our transmit began 1800 samples ago
    Frozen f = Freeze(500, true, 4096);
    const uint32_t tx_w = (500 - 1800) & 4095;
    CHECK(IndexOf(SamplesSince(tx_w, 500, 1795, 4096), f.n) == 4096 - 1800);
    // it began 6000 samples ago: overwritten, although the positions look close
    const uint32_t old_w = (500 - 6000) & 4095;
    CHECK(IndexOf(SamplesSince(old_w, 500, 6010, 4096), f.n) == -1);
    // and a record that keeps only its tail drops an early transmit start
    Window k = Keep(f.n, 2096, 2304, 200);
    CHECK(Rebase(1000, k) == -1);
    CHECK(Rebase(2000, k) == 208);
  }

  // slots, causes, arming
  CHECK(SlotOf(kCauseAlf) == 0 && SlotOf(kCauseOwnTx) == 0 && SlotOf(kCauseManual) == 0);
  CHECK(SlotOf(kCauseRecover) == 1);
  CHECK(Accepts(kArmAlf, kCauseAlf) && Accepts(kArmAlf, kCauseManual));
  CHECK(!Accepts(kArmAlf, kCauseOwnTx) && !Accepts(kArmAlf, kCauseRecover));
  CHECK(Accepts(kArmOwnTx, kCauseOwnTx) && Accepts(kArmOwnTx, kCauseManual));
  CHECK(!Accepts(kArmOwnTx, kCauseAlf));
  CHECK(Accepts(kArmManual, kCauseManual) && !Accepts(kArmManual, kCauseAlf));
  CHECK(Accepts(kArmRecover, kCauseRecover));
  CHECK(!Accepts(kArmRecover, kCauseAlf) && !Accepts(kArmRecover, kCauseManual) && !Accepts(kArmRecover, kCauseOwnTx));
  CHECK(!Accepts(kArmOff, kCauseAlf) && !Accepts(kArmOff, kCauseManual));
  // after an ALF record the capture re-arms once for the recovery; nothing else re-arms
  CHECK(NextArm(kCauseAlf) == kArmRecover);
  CHECK(NextArm(kCauseRecover) == kArmOff && NextArm(kCauseOwnTx) == kArmOff && NextArm(kCauseManual) == kArmOff);
  CHECK(PostUs(kCauseAlf) == 1000 && PostUs(kCauseOwnTx) == 1000 && PostUs(kCauseManual) == 1000);
  CHECK(PostUs(kCauseRecover) == 2000);
  // the RECOVER window: 10 s from the ALF record, safe across the millis() wrap
  CHECK(RecoverWindowOpen(5000, 5000));
  CHECK(RecoverWindowOpen(14999, 5000));
  CHECK(!RecoverWindowOpen(15000, 5000));
  CHECK(RecoverWindowOpen(100, 0xFFFFFF00u));      // 356 ms later, across the wrap
  CHECK(!RecoverWindowOpen(10000, 0xFFFFFF00u));
  CHECK(strcmp(CauseName(kCauseAlf), "ALF") == 0 && strcmp(CauseName(kCauseRecover), "RECOVER") == 0);
  CHECK(strcmp(CauseName(kCauseOwnTx), "OWNTX") == 0 && strcmp(CauseName(kCauseManual), "MANUAL") == 0);

  // timer and ADC clock plan: both conversions inside the period
  {
    Timing t = PlanTiming(150000000);
    CHECK(t.adiv == 2 && t.adck_hz == 37500000);   // IPG/4, under the 40 MHz limit
    CHECK(t.conv_ns == 868);                        // 32 ADC clocks (853.4) + 2 bus clocks (13.4), each rounded up
    CHECK(t.comp == 74 && t.rate_hz == 1000000);    // OFLAG toggles every 75 ticks
    Timing s = PlanTiming(132000000);               // 528 MHz core: IPG/4 = 33 MHz
    CHECK(s.adiv == 2 && s.adck_hz == 33000000);
    CHECK(s.conv_ns == 986);                        // 969.7 + 15.2, rounded up
    CHECK(1000000000u / s.rate_hz >= s.conv_ns + s.conv_ns / 20);   // the rate gives way, not the margin
    CHECK(s.rate_hz < 1000000 && s.rate_hz > 900000);
    CHECK(s.rate_hz == 132000000u / (2u * (s.comp + 1u)));
    Timing f = PlanTiming(24000000);                // slow bus: ADC clock undivided
    CHECK(f.adiv == 0 && f.adck_hz == 24000000);
    CHECK(f.rate_hz <= 1000000000u / (f.conv_ns + f.conv_ns / 20));
  }

  // slot storage: two 12-bit codes in three bytes
  {
    uint8_t p[3];
    uint16_t a, b;
    Pack(p, 0x3FF, 0x000); Unpack(p, &a, &b); CHECK(a == 0x3FF && b == 0);
    Pack(p, 0x000, 0x3FF); Unpack(p, &a, &b); CHECK(a == 0 && b == 0x3FF);
    Pack(p, 0xABC, 0xDEF); Unpack(p, &a, &b); CHECK(a == 0xABC && b == 0xDEF);
    Pack(p, 0xFFFF, 0x1234); Unpack(p, &a, &b); CHECK(a == 0xFFF && b == 0x234);   // masked to 12 bits
  }

  // dump format version 1, byte for byte
  {
    struct Sink { static void put(void* ctx, const char* s, uint32_t n) { static_cast<std::string*>(ctx)->append(s, n); } };
    Record r{};
    r.filled = true;
    r.cause = kCauseAlf;
    r.bits = 10;
    r.rate_hz = 1000000;
    r.n = 4;
    r.trig = 2;
    r.t_ms = 123456;
    r.msr = 0x01000801;
    r.overruns = 0;
    r.tx_len = 6;
    const uint8_t tx[6] = {0x00, 0x04, 0x00, 0x22, 0x14, 0xFF};
    memcpy(r.tx, tx, 6);
    r.tx_start = 1;
    r.tx_end = 3;
    uint8_t data[4 * 3];
    Pack(data + 0, 0x3FF, 0x3FE);
    Pack(data + 3, 0x3FF, 0x3FF);
    Pack(data + 6, 0x003, 0x3FD);
    Pack(data + 9, 0x000, 0x001);
    std::string out;
    Dump(r, data, Sink::put, &out);
    const char* golden =
        "BUSCAP 1\n"
        "rate_hz=1000000 bits=10 vref_mv=3300 n=4 trig=2 cause=ALF\n"
        "t_ms=123456 msr=01000801 overruns=0\n"
        "tx=0004002214FF tx_start=1 tx_end=3\n"
        "3FF3FE\n"
        "3FF3FF\n"
        "0033FD\n"
        "000001\n"
        "END 4\n";
    CHECK(out == golden);
    // a RECOVER record has no frame: tx=- and tx_start=-1
    r.cause = kCauseRecover;
    r.tx_len = 0;
    r.tx_start = -1;
    r.tx_end = -1;
    r.n = 1;
    r.trig = 0;
    r.overruns = 3;
    r.msr = 0xABCDEF;
    out.clear();
    Dump(r, data, Sink::put, &out);
    CHECK(out ==
          "BUSCAP 1\n"
          "rate_hz=1000000 bits=10 vref_mv=3300 n=1 trig=0 cause=RECOVER\n"
          "t_ms=123456 msr=00ABCDEF overruns=3\n"
          "tx=- tx_start=-1 tx_end=-1\n"
          "3FF3FE\n"
          "END 1\n");
    // a stop that came too late to keep the trigger says so (extra key; the
    // decoder ignores keys it does not know)
    r.late = true;
    out.clear();
    Dump(r, data, Sink::put, &out);
    CHECK(out.find("n=1 trig=0 cause=RECOVER late=1\n") != std::string::npos);
    r.late = false;
    // a full-size record: every line present, in order, whatever the chunking
    static uint8_t big[kRingN * 3];
    for (uint32_t i = 0; i < kRingN; ++i) Pack(big + 3 * i, uint16_t(i & 0x3FF), uint16_t((i >> 2) & 0x3FF));
    r.n = kRingN;
    r.trig = 3096;
    r.tx_len = 32;
    for (uint8_t i = 0; i < 32; ++i) r.tx[i] = i;
    out.clear();
    Dump(r, big, Sink::put, &out);
    const size_t hdr = out.find("tx_end=-1\n") + 10;
    CHECK(out.size() == hdr + kRingN * 7 + strlen("END 4096\n"));
    CHECK(out.compare(hdr + 7 * 1027, 7, "003100\n") == 0);     // sample 1027: sda 0x003, scl 0x100
    CHECK(out.compare(out.size() - 9, 9, "END 4096\n") == 0);
    CHECK(out.find("tx=000102030405060708090A0B0C0D0E0F101112131415161718191A1B1C1D1E1F ") != std::string::npos);
  }

  // console prefix: '~' then one letter; anything else cancels and is swallowed
  {
    ConsolePrefix c;
    CHECK(c.Feed('a', 0) == ConsolePrefix::kNone);          // a bare letter is not ours
    CHECK(c.Feed('~', 10) == ConsolePrefix::kEaten);
    CHECK(c.Pending());
    CHECK(c.Feed('a', 20) == 'a');
    CHECK(!c.Pending());
    CHECK(c.Feed('a', 30) == ConsolePrefix::kNone);
    const char* all = "aotxsdp";
    for (const char* k = all; *k; ++k) {
      CHECK(c.Feed('~', 100) == ConsolePrefix::kEaten);
      CHECK(c.Feed(*k, 101) == *k);
    }
    CHECK(c.Feed('~', 200) == ConsolePrefix::kEaten);
    CHECK(c.Feed('C', 201) == ConsolePrefix::kEaten);       // not a capture letter: swallowed, never run
    CHECK(c.Feed('C', 202) == ConsolePrefix::kNone);
    CHECK(c.Feed('~', 1000) == ConsolePrefix::kEaten);
    CHECK(c.Feed('a', 1000 + 3001) == ConsolePrefix::kNone); // the prefix expired after 3 s
    CHECK(c.Feed('~', 0xFFFFFFF0u) == ConsolePrefix::kEaten);
    CHECK(c.Feed('t', 5) == 't');                            // across the millis() wrap
  }
  printf("%d checks, %d failed\n", checks, fails);
  return fails ? 1 : 0;
}
