#pragma once
// ---------------------------------------------------------------------------
// Debug: a window on the 200e bus, for chasing the ALF / stuck-bus faults.
//
//   BUS   the bus counters and the two pad levels, live.
//   ALF   which output gets a 1 ms 5 V pulse on every ALF (for a scope), the
//         bus-MIDI pause after an ALF (a real setting, applied at boot), and
//         the bus capture: arm, the last record's cause / age / holder level.
//   TEST  hold Y for 1 s to send 100 / 500 / 2500 general-call frames at a
//         fixed gap, counting how many fail. Any press stops it.
//
// Panel layout, controls and every string: docs/superpowers/specs/
// 2026-12-04-debug-app-ux.md. The test's state machine is DebugTestSender.h
// (pure, host-tested); the pulse gate and the bus API are BusDebug*.h.
//
// THREADING. Process() is the 16.6 kHz ISR and is NOT FLASHMEM: it only turns
// the ALF sequence into a pulse on one output. Everything else (reading the
// bus, the capture, sending the test frames) is Loop(), the main thread.
// SendTestFrame() blocks for about a millisecond on the bus and is loop-only.
//
// No bus traffic leaves this app except the two test frames, and only after
// the 1 s hold. Suspend frees the capture's heap (the firmware-card loader
// needs it contiguous), so leaving the app always disarms.
// ---------------------------------------------------------------------------

#include "../BusDebug.h"
#include "../BusRelease.h"
#include "../DebugTestSender.h"

namespace DebugAppNS {

enum Page : uint8_t { PAGE_BUS, PAGE_ALF, PAGE_TEST, PAGE_COUNT };
enum AlfField : uint8_t { ALF_OUT, ALF_PAUSE, ALF_CAP, ALF_FIELDS };
enum TestField : uint8_t { T_COUNT, T_GAP, T_AUTO, T_FIELDS };

constexpr uint8_t kOutFirst = 1, kOutLast = 8;   // 0 = off, 1..8 = A..H
constexpr uint8_t kDefaultOut = 8;               // H
constexpr uint32_t kFlashMs = 400;               // latch for the pulse circle
constexpr uint32_t kFastMs = 100;                // counters, pads, capture state
constexpr uint32_t kRefusedMs = 2000;

}  // namespace DebugAppNS

OC_APP_CLASS(AppDebug, TWOCCS("DB"), "Debug", "Debug") {
public:
  // out, count_idx, gap_idx (low nibble) + MIDI pause (high nibble), auto_arm
  OC_APP_INTERFACE_DECLARE(AppDebug, 4);

protected:
  // The app owns the output scaling: a global setting would move the pulse level.
  bool io_settings_allowed() const override { return false; }

private:
  // settings (persisted)
  volatile uint8_t out_ = DebugAppNS::kDefaultOut;   // ISR reads it
  DebugTest::Config cfg_;
  uint8_t pause_idx_ = BusRelease::kAlfPauseDefaultIdx;   // into BusRelease::kAlfPauseChoicesMs

  // UI state
  uint8_t page_ = DebugAppNS::PAGE_BUS;
  uint8_t focus_ = 0;
  bool suspended_ = true;
  volatile bool active_ = false;   // ISR: pulse only between Resume and Suspend

  // ISR side
  BusDebug::AlfPulse pulse_;
  OC::IOFrame * volatile frame_ = nullptr;

  // loop side
  DebugTest::Sender sender_;
  BusDebug::Snapshot snap_ = {};
  BusDebug::Snapshot pads_good_ = {};
  uint32_t pads_good_ms_ = 0;
  bool pads_have_ = false;
  BusDebug::CaptureInfo cap_ = {};
  int32_t holder_mv_ = BusDebug::kNoHolder;
  uint32_t holder_stamp_ = 0;
  bool holder_valid_ = false;
  uint32_t seen_seq_ = 0;
  uint32_t flash_until_ms_ = 0;
  uint32_t fast_ms_ = 0;
  uint32_t refused_until_ms_ = 0;
  bool swallow_ = false;            // the press that stopped a test: its release is not a command
  uint32_t swallow_up_ms_ = 0;

  void ForceScaling();
  void ApplyPause();
  void Suspend();
  void Resume();
  void Rearm();
  void AutoArm();
  void RefreshFast(uint32_t now);
  bool Frozen() const { return cap_.valid; }
  bool CapArmed() const { return cap_.armed && !cap_.valid; }
  bool Flash(uint32_t now) const { return int32_t(now - flash_until_ms_) < 0; }

  void DrawHeader() const;
  void DrawFooter() const;
  void DrawBus() const;
  void DrawAlf() const;
  void DrawTest() const;
  void Field(int y, const char *label, const char *value, bool focused) const;
  void Cell(int x, int y, const char *label, uint32_t v) const;
  void Dot(int cx, int cy, bool filled) const;
};

// ---------------------------------------------------------------------------
// The ISR half. Not FLASHMEM, nothing that blocks.
// ---------------------------------------------------------------------------
void AppDebug::Process(OC::IOFrame *f) {
  frame_ = f;
  // Not while suspended: the app menu leaves this ISR running after SUSPEND.
  const bool high = active_ && pulse_.Tick(BusDebug::AlfSeq(), micros());
  const uint8_t sel = out_;
  // 5.000 V = DebugTest::kPulseUnits (6400: 1536 units are 1.2 V on this
  // hardware) at 1 V/oct (ForceScaling); 0 on every other output. Frame slots
  // are DAC channels, as in LinnStrumentApp.
  const DAC_CHANNEL chan[DAC_CHANNEL_COUNT] = {
    DAC_CHANNEL_A, DAC_CHANNEL_B, DAC_CHANNEL_C, DAC_CHANNEL_D,
    DAC_CHANNEL_E, DAC_CHANNEL_F, DAC_CHANNEL_G, DAC_CHANNEL_H,
  };
  for (int ch = 0; ch < DAC_CHANNEL_COUNT; ++ch)
    f->outputs.set_pitch_value(chan[ch], (high && sel == ch + 1) ? DebugTest::kPulseUnits : 0);
}

FLASHMEM void AppDebug::ForceScaling() {
  // Plain 1 V per unit octave, and no tune correction anywhere: the pulse is a
  // level on the Cal Routine table, not a pitch.
  OC::IOSettings &io = mutable_io_settings();
  for (int ch = 0; ch < DAC_CHANNEL_COUNT; ++ch)
    io.apply_value(OC::IOSettings::channel_setting(OC::IO_SETTING_A_SCALING, ch),
                   OC::VOLTAGE_SCALING_1V_PER_OCT);
  io.set_tune_optout(0xFFu);
}

FLASHMEM void AppDebug::ApplyPause() { BusDebug::SetMidiPauseMs(BusRelease::AlfPauseMsForIdx(pause_idx_)); }

FLASHMEM void AppDebug::Init() {
  out_ = DebugAppNS::kDefaultOut;
  cfg_ = DebugTest::Config();
  pause_idx_ = BusRelease::kAlfPauseDefaultIdx;
  ApplyPause();
  page_ = DebugAppNS::PAGE_BUS;
  focus_ = 0;
  sender_.Configure(cfg_);
  ForceScaling();
}

FLASHMEM size_t AppDebug::SaveAppData(util::StreamBufferWriter &stream_buffer) const {
  stream_buffer.Write<uint8_t>(uint8_t(out_));
  stream_buffer.Write<uint8_t>(cfg_.count_idx);
  stream_buffer.Write<uint8_t>(uint8_t(cfg_.gap_idx | (BusRelease::AlfPauseStore(pause_idx_) << 4)));
  stream_buffer.Write<uint8_t>(cfg_.auto_arm ? 1 : 0);
  return stream_buffer.overflow() ? 0 : stream_buffer.written();
}

FLASHMEM size_t AppDebug::RestoreAppData(util::StreamBufferReader &stream_buffer) {
  const uint8_t o = stream_buffer.Read<uint8_t>();
  const uint8_t c = stream_buffer.Read<uint8_t>();
  const uint8_t g = stream_buffer.Read<uint8_t>();
  const uint8_t a = stream_buffer.Read<uint8_t>();
  out_ = o <= DebugAppNS::kOutLast ? o : DebugAppNS::kDefaultOut;
  (void)c;   // COUNT is never restored: every entry starts at the 100 default
  const uint8_t gi = g & 0x0F;
  cfg_.gap_idx = gi < 2 ? gi : 0;
  pause_idx_ = BusRelease::AlfPauseIdxFromStore(g >> 4);   // 0 (an older save) = 200 ms
  ApplyPause();   // PresetBus owns the value; this runs at boot whether or not the app is opened
  cfg_.auto_arm = a != 0;
  sender_.Configure(cfg_);
  return stream_buffer.underflow() ? 0 : stream_buffer.read();
}

FLASHMEM void AppDebug::Resume() {
  if (!suspended_) return;   // a config handback while open must not stop a test
  suspended_ = false;
  ForceScaling();
  sender_.Abort();
  cfg_.count_idx = DebugTest::kDefaultCountIdx;   // each entry: COUNT back to 100
  sender_.Configure(cfg_);
  swallow_ = false;
  __disable_irq();
  pulse_.Reset(BusDebug::AlfSeq());   // events from before never pulse
  active_ = true;
  __enable_irq();
  seen_seq_ = BusDebug::AlfSeq();
  flash_until_ms_ = 0;
  fast_ms_ = 0;
  holder_valid_ = false;
  page_ = DebugAppNS::PAGE_BUS;
  focus_ = 0;
}

// Opening the app menu sends this while the app ISR still runs until the menu
// exits (active_ gates the pulse); the exit turns it off. Zero the frame and
// push it to the DACs here, as LinnStrumentApp does.
FLASHMEM void AppDebug::Suspend() {
  suspended_ = true;
  active_ = false;
  // A run in progress leaves a note-on held on line A unless it is released:
  // one bounded attempt series, loop context, before the capture goes.
  if (sender_.ClosePending()) {
    for (int i = 0; i < DebugTest::kCloseTries; ++i) {
      const int rc = BusDebug::SendTestFrame(false);
      if (rc != -1 && rc != 4) break;
      delay(20);
    }
  }
  sender_.Abort();
  BusDebug::CaptureDisarm(false);   // frees the heap the firmware-card loader needs
  __disable_irq();
  OC::IOFrame *f = frame_;
  if (f) {
    for (int ch = 0; ch < DAC_CHANNEL_COUNT; ++ch) f->outputs.set_pitch_value(ch, 0);
    OC::IO::Write(f, &io_settings_);
  }
  __enable_irq();
}

FLASHMEM void AppDebug::HandleAppEvent(OC::AppEvent event) {
  if (event == OC::APP_EVENT_RESUME) Resume();
  else if (event == OC::APP_EVENT_SUSPEND) Suspend();
}

// Disarm (records too) and arm: how a new record replaces a frozen one.
FLASHMEM void AppDebug::Rearm() {
  BusDebug::CaptureDisarm(false);
  if (!BusDebug::CaptureArm()) refused_until_ms_ = millis() + DebugAppNS::kRefusedMs;
  fast_ms_ = 0;
}

FLASHMEM void AppDebug::AutoArm() {
  if (cap_.valid || !BusDebug::CaptureArmed()) Rearm();
}

FLASHMEM void AppDebug::RefreshFast(uint32_t now) {
  BusDebug::LastCapture(&cap_, false);
  // The holder costs a pass over the record: only when the record changed.
  if (cap_.valid && (!holder_valid_ || cap_.stamp != holder_stamp_)) {
    BusDebug::CaptureInfo full;
    BusDebug::LastCapture(&full, true);
    holder_mv_ = full.holder_mv;
    holder_stamp_ = full.stamp;
    cap_.stamp = full.stamp;
    holder_valid_ = true;
  } else if (!cap_.valid) {
    holder_valid_ = false;
  }
  if (page_ == DebugAppNS::PAGE_BUS) {
    BusDebug::Read(&snap_);
    // One failed pad read must not flash n/a: show the last good pads for up to 1 s.
    if (snap_.pads_ok) {
      pads_good_ = snap_;
      pads_good_ms_ = now;
      pads_have_ = true;
    } else if (pads_have_ && uint32_t(now - pads_good_ms_) < 1000u) {
      snap_.sda_mv = pads_good_.sda_mv; snap_.scl_mv = pads_good_.scl_mv;
      snap_.sda = pads_good_.sda;       snap_.scl = pads_good_.scl;
      snap_.pads_ok = true;
    }
  }
}

FLASHMEM void AppDebug::Loop() {
  using namespace DebugAppNS;
  if (suspended_) return;
  const uint32_t now = millis();

  if (BusDebug::SeqAdvanced(BusDebug::AlfSeq(), &seen_seq_)) flash_until_ms_ = now + kFlashMs;

  const bool y = OC::ui.read_deliberate(OC::CONTROL_BUTTON_Y);
  const bool any = y ||
      OC::ui.read_deliberate(OC::CONTROL_BUTTON_A) || OC::ui.read_deliberate(OC::CONTROL_BUTTON_B) ||
      OC::ui.read_deliberate(OC::CONTROL_BUTTON_X) || OC::ui.read_deliberate(OC::CONTROL_BUTTON_L) ||
      OC::ui.read_deliberate(OC::CONTROL_BUTTON_R);

  // Hold-to-start only counts on the TEST page.
  const DebugTest::State before = sender_.state();
  const bool idle_like = before == DebugTest::kIdle || before == DebugTest::kHolding;
  const DebugTest::Kind k = sender_.Poll(now, y && (!idle_like || page_ == PAGE_TEST), any);
  if (k == DebugTest::kArm) {
    AutoArm();
  } else if (k == DebugTest::kSendOn || k == DebugTest::kSendOff) {
    const int rc = BusDebug::SendTestFrame(k == DebugTest::kSendOn);
    sender_.OnResult(rc, millis());
  }
  if (before == DebugTest::kRunning && sender_.state() == DebugTest::kDone && sender_.stopped()) {
    swallow_ = true;          // that press's release must not also be a command
    swallow_up_ms_ = 0;
  }
  if (swallow_) {
    if (any) swallow_up_ms_ = 0;
    else if (!swallow_up_ms_) swallow_up_ms_ = now ? now : 1;
    else if (now - swallow_up_ms_ > 300) swallow_ = false;   // the release never came
  }

  if (now - fast_ms_ >= kFastMs) {
    fast_ms_ = now;
    RefreshFast(now);
  }
}

FLASHMEM void AppDebug::HandleButtonEvent(const UI::Event &event) {
  using namespace DebugAppNS;
  if (event.type != UI::EVENT_BUTTON_PRESS) return;
  if (swallow_) { swallow_ = false; return; }
  // Running: every press already stopped it (Loop). The release of the Y that
  // started it lands here too and is not a command.
  if (sender_.state() == DebugTest::kRunning) return;
  switch (event.control) {
    case OC::CONTROL_BUTTON_A: page_ = PAGE_BUS; focus_ = 0; break;
    case OC::CONTROL_BUTTON_B: page_ = PAGE_ALF; focus_ = 0; break;
    case OC::CONTROL_BUTTON_X: page_ = PAGE_TEST; focus_ = 0; break;
    case OC::CONTROL_BUTTON_Y:
      if (page_ == PAGE_ALF && Frozen()) Rearm();
      else if (page_ == PAGE_TEST && sender_.state() == DebugTest::kDone) sender_.Clear();
      break;
    default: break;   // encoder pushes do nothing but stop a test
  }
}

FLASHMEM void AppDebug::HandleEncoderEvent(const UI::Event &event) {
  using namespace DebugAppNS;
  const int v = event.value;
  if (!v) return;
  if (page_ == PAGE_ALF) {
    if (event.control == OC::CONTROL_ENCODER_L) {
      focus_ = (focus_ + (v > 0 ? 1 : ALF_FIELDS - 1)) % ALF_FIELDS;
    } else if (event.control == OC::CONTROL_ENCODER_R) {
      if (focus_ == ALF_PAUSE) {
        pause_idx_ = BusRelease::AlfPauseIdxClamp(int(pause_idx_) + (v > 0 ? 1 : -1));   // stops at the ends
        ApplyPause();
      } else if (focus_ == ALF_OUT) {
        int o = int(out_) + (v > 0 ? 1 : -1);
        if (o < 0) o = kOutLast;
        if (o > kOutLast) o = 0;
        out_ = (uint8_t)o;      // wraps OFF, A..H
      } else if (focus_ == ALF_CAP && !Frozen()) {   // a turn never discards a record
        if (v > 0 && !CapArmed()) { if (!BusDebug::CaptureArm()) refused_until_ms_ = millis() + kRefusedMs; }
        else if (v < 0) BusDebug::CaptureDisarm(false);
        fast_ms_ = 0;
      }
    }
  } else if (page_ == PAGE_TEST && sender_.state() == DebugTest::kIdle) {
    if (event.control == OC::CONTROL_ENCODER_L) {
      focus_ = (focus_ + (v > 0 ? 1 : T_FIELDS - 1)) % T_FIELDS;
    } else if (event.control == OC::CONTROL_ENCODER_R) {
      const int d = v > 0 ? 1 : -1;
      if (focus_ == T_COUNT) {
        int i = int(cfg_.count_idx) + d;
        cfg_.count_idx = (uint8_t)(i < 0 ? 0 : i > 2 ? 2 : i);   // stops at the ends
      } else if (focus_ == T_GAP) {
        int i = int(cfg_.gap_idx) + d;
        cfg_.gap_idx = (uint8_t)(i < 0 ? 0 : i > 1 ? 1 : i);
      } else {
        cfg_.auto_arm = d > 0;
      }
      sender_.Configure(cfg_);
    }
  }
}

FLASHMEM void AppDebug::GetIOConfig(OC::IOConfig &ioconfig) const {
  for (int ch = 0; ch < DAC_CHANNEL_COUNT; ++ch)
    ioconfig.outputs[ch].set(out_ == ch + 1 ? "alf" : "0V", OC::OUTPUT_MODE_PITCH);
}

FLASHMEM void AppDebug::DrawDebugInfo() const {
  graphics.setPrintPos(2, 12);
  graphics.printf("seq %lu", (unsigned long)BusDebug::AlfSeq());
  graphics.setPrintPos(2, 22);
  graphics.printf("sent %lu", (unsigned long)sender_.results().Attempts());
}

FLASHMEM void AppDebug::DrawScreensaver() const { DrawMenu(); }

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------
FLASHMEM void AppDebug::Dot(int cx, int cy, bool filled) const {
  graphics.drawCircle(cx, cy, 2);
  if (filled) graphics.drawRect(cx - 1, cy - 1, 3, 3);
}

// Label padded to 5 columns, value right aligned in 5.
FLASHMEM void AppDebug::Cell(int x, int y, const char *label, uint32_t v) const {
  char n[8];
  DebugTest::FmtCount5(n, v);
  graphics.setPrintPos(x, y);
  graphics.printf("%-5s%s", label, n);
}

FLASHMEM void AppDebug::Field(int y, const char *label, const char *value, bool focused) const {
  graphics.setPrintPos(0, y);
  graphics.print(label);
  // Right aligned to a common edge (x=126, col 21); longest value is 7 cols.
  const int vx = 126 - int(strlen(value)) * 6;
  graphics.setPrintPos(vx, y);
  graphics.print(value);
  if (focused) graphics.invertRect(vx - 1, y - 1, int(strlen(value)) * 6 + 1, 9);
}

FLASHMEM void AppDebug::DrawHeader() const {
  using namespace DebugAppNS;
  graphics.setPrintPos(0, 0);
  graphics.print(Frozen() ? "CAP FROZEN" : CapArmed() ? "CAP ARMED" : "CAP OFF");
  graphics.setPrintPos(84, 0);
  if (out_ == 0) {
    graphics.print("ALF OFF");
  } else {
    graphics.printf("ALF %c", 'A' + out_ - 1);
    Dot(122, 4, Flash(millis()));
  }
  graphics.drawHLine(0, 9, 128);
}

FLASHMEM void AppDebug::DrawFooter() const {
  using namespace DebugAppNS;
  graphics.drawHLine(0, 53, 128);
  if (sender_.state() == DebugTest::kRunning) {
    graphics.setPrintPos(0, 56);
    graphics.print("ANY PRESS: STOP");
    return;
  }
  static const char *const names[PAGE_COUNT] = {"BUS", "ALF", "TEST"};
  for (int p = 0; p < PAGE_COUNT; ++p) {
    Dot(p * 32 + 2, 59, page_ == p);
    graphics.setPrintPos(p * 32 + 7, 56);
    graphics.print(names[p]);
  }
  const char *y = nullptr;
  if (page_ == PAGE_ALF && Frozen()) y = "REARM";
  else if (page_ == PAGE_TEST) {
    if (sender_.state() == DebugTest::kDone) y = "CLEAR";
    else y = "START";
  }
  if (y) { graphics.setPrintPos(98, 56); graphics.print(y); }
}

FLASHMEM void AppDebug::DrawBus() const {
  const BusDebug::Snapshot &s = snap_;
  Cell(0, 12, "OK", s.etx_ok);   Cell(66, 12, "NACK", s.etx_nack);
  Cell(0, 20, "ALF", s.etx_alf); Cell(66, 20, "FEF", s.etx_fef);
  Cell(0, 28, "STUCK", s.bus_stuck); Cell(66, 28, "RECOV", s.bus_recovered);
  Cell(0, 36, "STALE", s.fef_stale);
  graphics.setPrintPos(66, 36);
  graphics.print("PAD mV 0/1");
  graphics.setPrintPos(0, 44);
  if (s.pads_ok) graphics.printf("SDA %4d %d", (int)s.sda_mv, (int)s.sda);
  else graphics.print("SDA  n/a");
  graphics.setPrintPos(66, 44);
  if (s.pads_ok) graphics.printf("SCL %4d %d", (int)s.scl_mv, (int)s.scl);
  else graphics.print("SCL  n/a");
}

FLASHMEM void AppDebug::DrawAlf() const {
  using namespace DebugAppNS;
  char o[2] = {char('A' + out_ - 1), 0};
  Field(12, "ALF OUT 5V 1MS", out_ ? o : "OFF", focus_ == ALF_OUT);
  char mp[8];
  snprintf(mp, sizeof(mp), "%lu ms", (unsigned long)BusRelease::AlfPauseMsForIdx(pause_idx_));
  Field(20, "MIDI PAUSE", mp, focus_ == ALF_PAUSE);
  const bool refused = int32_t(millis() - refused_until_ms_) < 0;
  Field(28, "CAPTURE", Frozen() ? "FROZEN" : CapArmed() ? "ARMED" : refused ? "REFUSED" : "OFF",
        focus_ == ALF_CAP);
  graphics.setPrintPos(0, 36);
  if (!cap_.valid) {
    graphics.print("LAST NONE YET");
    return;
  }
  const char *cause = cap_.cause == BusCap::kCauseAlf ? "ALF"
                    : cap_.cause == BusCap::kCauseRecover ? "STUCK"
                    : cap_.cause == BusCap::kCauseOwnTx ? "OWN TX" : "MANUAL";
  graphics.printf("LAST %s", cause);
  const uint32_t secs = cap_.age_ms / 1000u;
  char age[16];
  if (secs < 100u) snprintf(age, sizeof(age), "%lus", (unsigned long)secs);
  else if (secs < 6000u) snprintf(age, sizeof(age), "%lum%02lus", (unsigned long)(secs / 60u), (unsigned long)(secs % 60u));
  else snprintf(age, sizeof(age), ">99m");
  char hold[16];
  if (holder_mv_ == BusDebug::kNoHolder) snprintf(hold, sizeof(hold), "NONE");
  else snprintf(hold, sizeof(hold), "%dmV", (int)holder_mv_);
  graphics.setPrintPos(0, 44);
  graphics.printf(secs >= 600u ? "AGE%s HOLD %s" : "AGE %s HOLD %s", age, hold);
}

FLASHMEM void AppDebug::DrawTest() const {
  using namespace DebugAppNS;
  using namespace DebugTest;
  const uint32_t now = millis();
  const Results &r = sender_.results();
  const State st = sender_.state();
  char buf[24], d[16];

  if (st == kIdle || st == kHolding) {
    snprintf(buf, sizeof(buf), "%u", (unsigned)cfg_.Count());
    Field(12, "COUNT", buf, focus_ == T_COUNT);
    Field(20, "GAP", cfg_.gap_idx == 0 ? "1.5 s" : "0.25 s", focus_ == T_GAP);
    Field(28, "AUTO CAPTURE", cfg_.auto_arm ? "ON" : "OFF", focus_ == T_AUTO);
    graphics.setPrintPos(0, 36);
    if (cfg_.auto_arm && Frozen()) {
      graphics.print("REPLACES CAPTURE REC");
    } else {
      FmtDuration(d, uint32_t(cfg_.Count()) * cfg_.GapMs() / 1000u);
      graphics.printf("RUN TIME ~%s", d);
    }
    if (st == kHolding) {
      char sl[24];
      FmtStartLine(sl, cfg_.Count(), true);
      graphics.drawFrame(0, 44, 64, 8);
      graphics.drawRect(2, 46, int(60u * sender_.held_ms(now) / kHoldMs), 4);
      graphics.setPrintPos(67, 44);
      graphics.print(sl);
    } else {
      char sl[24];
      FmtStartLine(sl, cfg_.Count(), false);
      graphics.setPrintPos(0, 44);
      graphics.print(sl);
    }
    return;
  }

  const bool running = st == kRunning;
  Dot(2, 15, running);
  graphics.setPrintPos(10, 12);
  graphics.print(running ? "RUNNING" : sender_.stopped() ? "STOPPED" : "COMPLETE");
  snprintf(buf, sizeof(buf), "%lu/%lu", (unsigned long)r.Attempts(), (unsigned long)sender_.total());
  graphics.setPrintPos(126 - int(strlen(buf)) * 6, 12);
  graphics.print(buf);

  const uint32_t rate = RateHundredths(r.Failures(), r.OnWire());
  FmtDuration(d, sender_.elapsed_ms(now) / 1000u, true);
  const int ex = 126 - int(strlen(d)) * 6;
  if (running) {
    graphics.drawFrame(0, 20, 128, 7);
    const uint32_t tot = sender_.total() ? sender_.total() : 1;
    graphics.drawRect(2, 22, int(124u * r.Attempts() / tot), 3);
    Cell(0, 28, "ALF", r.alf);  Cell(66, 28, "OTHER", r.other);
    graphics.setPrintPos(0, 36); graphics.print("ELAPSED");
    graphics.setPrintPos(ex, 36); graphics.print(d);
    graphics.setPrintPos(0, 44);
    if (!r.OnWire()) graphics.print("FAIL RATE NONE YET");
    else graphics.printf("FAIL RATE %lu.%lu %%", (unsigned long)(rate / 100u), (unsigned long)((rate / 10u) % 10u));
    return;
  }
  Cell(0, 20, "ALF", r.alf);  Cell(66, 20, "OTHER", r.other);
  graphics.setPrintPos(0, 28);
  if (!r.OnWire()) graphics.print("FAIL RATE NONE YET");
  else if (!r.Failures()) graphics.print("FAIL RATE 0 % CLEAN");
  else graphics.printf("FAIL RATE %lu.%02lu %%", (unsigned long)(rate / 100u), (unsigned long)(rate % 100u));
  graphics.setPrintPos(0, 36); graphics.print("ELAPSED");
  graphics.setPrintPos(ex, 36); graphics.print(d);
  graphics.setPrintPos(0, 44);
  if (Frozen()) graphics.print("CAP FROZEN - ALF PAGE");
  else if (CapArmed()) graphics.print("CAP ARMED, NO RECORD");
  else if (r.unsent) graphics.printf("NOT SENT %lu", (unsigned long)r.unsent);
}

FLASHMEM void AppDebug::DrawMenu() const {
  using namespace DebugAppNS;
  DrawHeader();
  switch (page_) {
    case PAGE_BUS: DrawBus(); break;
    case PAGE_ALF: DrawAlf(); break;
    default: DrawTest(); break;
  }
  DrawFooter();
}
