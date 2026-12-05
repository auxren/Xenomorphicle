// Host tests for the pure parts of BusDebug (src/BusDebugCore.h): HolderMv on
// synthetic records, the ALF sequence and pulse gate, the two test frames.
#include <cstdio>
#include <cstring>
#include <vector>
#include "../src/BusDebugCore.h"

using namespace BusDebug;

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

// 10-bit code for a level in mV, as the capture stores it
static uint16_t Code(uint32_t mv) { return uint16_t((mv * 1023 + 1650) / 3300); }

struct Rec {
  BusCap::Record r;
  std::vector<uint8_t> packed;
  Rec(uint16_t trig) {
    memset(&r, 0, sizeof(r));
    r.filled = true;
    r.bits = 10;
    r.trig = trig;
  }
  // appends count samples; sda in mV, scl idle
  void Add(uint32_t count, uint32_t sda_mv) {
    for (uint32_t i = 0; i < count; ++i) AddOne(sda_mv);
  }
  void AddOne(uint32_t sda_mv) {
    uint8_t p[3];
    BusCap::Pack(p, Code(sda_mv), Code(3300));
    packed.insert(packed.end(), p, p + 3);
    ++r.n;
  }
  int32_t Holder() const { return HolderMv(r, packed.data()); }
};
static bool Near(int32_t v, int32_t want, int32_t tol = 6) { return v >= want - tol && v <= want + tol; }

int main() {
  // ---- HolderMv ---------------------------------------------------------------
  {   // idle bus, then SDA held at 400 mV after the trigger: the hold
    Rec a(100);
    a.Add(100, 3300);
    a.Add(500, 400);
    a.Add(50, 3300);
    CHECK(Near(a.Holder(), 400));
  }
  {   // the pre-trigger part is not the post-trigger window: a low before trig is ignored
    Rec a(200);
    a.Add(150, 200);
    a.Add(50, 3300);
    a.Add(300, 3300);
    CHECK(Near(a.Holder(), 3300));
  }
  {   // idle only: the idle level, not a sentinel
    Rec a(10);
    a.Add(200, 3300);
    CHECK(Near(a.Holder(), 3300));
  }
  {   // two stable levels, the lowest wins regardless of order
    Rec a(0);
    a.Add(60, 1200);
    a.Add(60, 700);
    a.Add(60, 2500);
    CHECK(Near(a.Holder(), 700));
    Rec b(0);
    b.Add(60, 700);
    b.Add(60, 1200);
    CHECK(Near(b.Holder(), 700));
  }
  {   // a median, not a mean: noise within the band, one outlier sample is cut
    Rec a(0);
    for (int i = 0; i < 100; ++i) a.AddOne(500 + (i % 5) * 10);   // 500..540
    CHECK(Near(a.Holder(), 520, 12));
  }
  {   // glitches shorter than the minimum run are not a hold
    Rec a(0);
    for (int i = 0; i < 40; ++i) { a.Add(3, 3300); a.Add(3, 300); }   // runs of 3
    CHECK(a.Holder() == kNoHolder);
    Rec b(0);
    b.Add(100, 3300);
    b.Add(kHoldMinRun - 1, 100);   // one sample short
    b.Add(100, 3300);
    CHECK(Near(b.Holder(), 3300));
    Rec c(0);
    c.Add(kHoldMinRun, 100);       // exactly long enough
    c.Add(3, 3300);
    CHECK(Near(c.Holder(), 100));
  }
  {   // a slow ramp never settles inside the band: no run
    Rec a(0);
    for (int i = 0; i < 40; ++i) a.AddOne(3300 - i * 80);   // 80 mV a step, 8 samples span 560 mV
    CHECK(a.Holder() == kNoHolder);
  }
  {   // sentinels: empty, trigger at/after the end, not filled, no samples
    Rec a(0);
    CHECK(a.Holder() == kNoHolder);
    Rec b(50);
    b.Add(50, 400);
    CHECK(b.Holder() == kNoHolder);     // trig == n: nothing after it
    Rec c(0);
    c.Add(50, 400);
    c.r.filled = false;
    CHECK(c.Holder() == kNoHolder);
    CHECK(HolderMv(c.r, nullptr) == kNoHolder);
  }
  {   // the hold starts exactly at the trigger sample
    Rec a(20);
    a.Add(20, 3300);
    a.Add(30, 250);
    CHECK(Near(a.Holder(), 250));
  }
  {   // a 12-bit record (bits=12, codes 0..4095)
    Rec a(0);
    a.r.bits = 12;
    for (int i = 0; i < 50; ++i) {
      uint8_t p[3];
      BusCap::Pack(p, uint16_t((900u * 4095 + 1650) / 3300), 4095);
      a.packed.insert(a.packed.end(), p, p + 3);
      ++a.r.n;
    }
    CHECK(Near(a.Holder(), 900, 8));
  }
  {   // a full 4096-sample record works (the largest slot)
    Rec a(1000);
    a.Add(1000, 3300);
    a.Add(3096, 650);
    CHECK(a.r.n == 4096);
    CHECK(Near(a.Holder(), 650));
  }

  // ---- ALF sequence --------------------------------------------------------------
  {
    const uint32_t s0 = AlfSeq();
    uint32_t seen = s0;
    CHECK(!SeqAdvanced(AlfSeq(), &seen));
    NoteAlf();
    CHECK(AlfSeq() == s0 + 1);
    CHECK(SeqAdvanced(AlfSeq(), &seen) && seen == s0 + 1);
    CHECK(!SeqAdvanced(AlfSeq(), &seen));          // consumed
    NoteAlf(); NoteAlf(); NoteAlf();
    CHECK(SeqAdvanced(AlfSeq(), &seen) && seen == s0 + 4);   // several count as one look
    CHECK(!SeqAdvanced(AlfSeq(), &seen));
    // wraps cleanly
    uint32_t w = 0xFFFFFFFFu, ws = 0xFFFFFFFFu;
    CHECK(!SeqAdvanced(w, &ws));
    w = uint32_t(w + 1);
    CHECK(SeqAdvanced(w, &ws) && ws == 0);
  }

  // ---- pulse gate: 1 ms after an event, restarted by another ------------------------
  {
    AlfPulse p;
    uint32_t seq = 5;
    p.Reset(seq);
    CHECK(!p.Tick(seq, 1000));                  // an old event does not pulse
    seq = 6;                                    // an ALF
    CHECK(p.Tick(seq, 5000));                   // high on the first pass that sees it
    CHECK(p.Tick(seq, 5060));
    CHECK(p.Tick(seq, 5000 + kPulseUs - 1));
    CHECK(!p.Tick(seq, 5000 + kPulseUs));       // exactly 1 ms: low
    CHECK(!p.Tick(seq, 9000));
    seq = 7;
    CHECK(p.Tick(seq, 20000));
    seq = 8;                                    // a second event mid-pulse restarts it
    CHECK(p.Tick(seq, 20600));
    CHECK(p.Tick(seq, 21500));                  // 900 us after the second
    CHECK(!p.Tick(seq, 21600));
    // micros() wrap mid-pulse
    seq = 9;
    CHECK(p.Tick(seq, 0xFFFFFF00u));
    CHECK(p.Tick(seq, 0xFFFFFF00u + 500));      // wrapped past 2^32
    CHECK(!p.Tick(seq, 0xFFFFFF00u + 1000));
    // several events between two passes are one pulse
    seq = 12;
    CHECK(p.Tick(seq, 50000));
    CHECK(!p.Tick(seq, 51000));
  }

  // ---- the two test frames -----------------------------------------------------------
  {
    static const uint8_t on[9]  = {0x08, 0x00, 0x22, 0x0F, 0x98, 0x00, 0x3C, 0x64, 0x00};
    static const uint8_t off[9] = {0x08, 0x00, 0x22, 0x0F, 0x88, 0x00, 0x3C, 0x00, 0x00};
    CHECK(kTestFrameLen == 9);
    CHECK(memcmp(TestFrame(true), on, 9) == 0);
    CHECK(memcmp(TestFrame(false), off, 9) == 0);
    CHECK(TestFrame(true)[0] == kTestFrameLen - 1);   // length byte = total - 1, as the console 'W' note wants
  }

  printf("test_bus_debug: %d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}
