#pragma once
// LinnStrument: follow an MPE LinnStrument and turn it into Buchla CV/gate.
//
// The musical logic lives in src/LinnEngine.h and src/LinnClock.h, both pure,
// header-only and host-tested. This file is the shell around them:
//
//  * Loop() (main thread) polls the MIDI ports -- USBHost_t36 is not ISR-safe
//    -- and pushes each message into a MidiTxRing used as a plain SPSC byte
//    queue, then sends the MIDI clock/start/stop the clock bridge has made due.
//  * Controller() (the 16.6 kHz ISR; NOT FLASHMEM) drains that ring into the
//    engine and writes the eight outputs. Every engine and clock object is
//    touched from here only, so none of them needs a lock. Anything the UI
//    wants done to them is a flag that Controller() acts on.
//
// There is no global MIDI-in pump in this firmware (see ArpApp.h): an app that
// wants MIDI polls for it itself, and PumpMidiIn() below is the small separable
// piece that would be lifted into a shared service.

#include "../HSApplication.h"
#include "../HSMIDI.h"
#include "../LinnRxRing.h"
#include "../LinnEngine.h"
#include "../LinnClock.h"

namespace LinnAppNS {
static const char* const mode_names[linn::MODE_COUNT] = {
  "Mono", "Poly 4", "Poly 2+X", "Faders"
};
constexpr uint8_t kDrainPerTick = 32;   // bounds ISR time on a message flood
constexpr uint8_t kSendPerPass = 48;    // bounds Loop() time on a clock backlog
}  // namespace LinnAppNS

OC_APP_CLASS(AppLinnStrument, TWOCCS("LS"), "LinnStrument", "Linn"),
  public HSApplication {
public:
  // mode, base_note, scale_1v2, bend_default (4) + 4 modes x 8 outputs x
  // {fn, arg} (64) + clock mode, clock_out, run_out, tr_in, tr_div (5).
  OC_APP_INTERFACE_DECLARE(AppLinnStrument, 73);

  void Start() final;
  void Resume() final;
  void Controller() final;
  void View() const final { DrawMenu(); }

private:
  linn::Settings settings_;
  linn::ClockSettings clock_;
  linn::Engine engine_;
  linn::ClockFromLinn from_linn_;     // ISR only
  linn::ClockFromBuchla from_buchla_; // ISR writes, Loop reads the counters

  // Loop() pushes (interrupts masked), Controller() pops. Ordered, no merging.
  LinnRxRing rx_;

  // Loop-side counts of what has been sent to the MIDI ports.
  uint32_t sent_clocks_ = 0, sent_starts_ = 0, sent_stops_ = 0;

  // Set from the UI/event thread, acted on in Controller().
  volatile bool silence_ = true;      // AllNotesOff + outputs low next tick
  volatile bool reset_engine_ = true; // engine_.Reset(settings_) next tick
  uint8_t last_div_ = 0xFF;

  // UI-thread state only.
  uint8_t page_ = 0;
  uint8_t cursor_[5] = {0, 0, 0, 0, 0};
  bool editing_ = false;
  uint8_t stage_ = 0;                 // Outputs edit: 0 = function, 1 = argument
  uint32_t panic_until_ms_ = 0;

  // Drawing helpers (display-only snapshots of engine/clock state).
  void PrintR(int xr, int y, const char *s) const;
  void Chrome(const char *legend, const char *right) const;
  void Footer(const char *right) const;
  void DrawPlay() const;
  void DrawOutputs() const;
  void DrawSettings() const;
  void DrawClock() const;
  void DrawHelp() const;
  bool Overridden(uint8_t o, bool *is_clock = nullptr) const;
  bool ArgEditable(uint8_t o) const;
  uint8_t ArgLimit(uint8_t fn) const;
  uint8_t RowCount() const;
  uint8_t ClockRowKind(uint8_t row) const;
  void Panic();
  void SnapOutputsCursor();
  void EditValue(int dir, int mag);

  void ForceScaling();
  void ForceFrameNeutral();
  void SetMode(linn::Mode m);
  void RequestReset();
  template <typename Dev> void PumpMidiIn(Dev &device);
  void PumpClockOut();
  void DrainRx(uint32_t now);
};

// ---------------------------------------------------------------------------
// Only Controller() (and what it calls, all inline in the headers above) runs
// per tick; it is left out of FLASHMEM. Everything else is drawing, storage or
// human-rate input and is cold enough for flash.
// ---------------------------------------------------------------------------

FLASHMEM void AppLinnStrument::ForceScaling() {
  // The engine's output values assume 1 V/oct scaling on every output.
  OC::IOSettings &io = mutable_io_settings();
  for (int ch = 0; ch < DAC_CHANNEL_COUNT; ++ch)
    io.apply_value(OC::IOSettings::channel_setting(OC::IO_SETTING_A_SCALING, ch),
                   OC::VOLTAGE_SCALING_1V_PER_OCT);
}

FLASHMEM void AppLinnStrument::ForceFrameNeutral() {
  // output_slew / output_atten live in HS::frame and are shared with other
  // apps (Quadrants sets them); either would bend this app's 1 V/oct pitch.
  for (int ch = 0; ch < DAC_CHANNEL_COUNT; ++ch) {
    HS::frame.output_slew[ch] = 0;
    HS::frame.output_atten[ch] = 60;   // 100%, the boot default (HSIOFrame.h)
  }
}

FLASHMEM void AppLinnStrument::RequestReset() {
  reset_engine_ = true;
  silence_ = true;
}

FLASHMEM void AppLinnStrument::SetMode(linn::Mode m) {
  settings_.mode = m;
  RequestReset();   // Engine caches mode and voice count
}

FLASHMEM void AppLinnStrument::Init() {
  linn::InitSettings(settings_);
  clock_ = linn::ClockSettings();
  from_buchla_.SetDiv(clock_.tr_div);
  last_div_ = clock_.tr_div;
  rx_.reset();
  engine_.Reset(settings_);
  sent_clocks_ = sent_starts_ = sent_stops_ = 0;
  page_ = 0;
  for (uint8_t i = 0; i < 5; ++i) cursor_[i] = 0;
  editing_ = false;
  stage_ = 0;
  panic_until_ms_ = 0;
  RequestReset();
  ForceScaling();
  ForceFrameNeutral();
}

FLASHMEM void AppLinnStrument::Start() {
  ForceScaling();
  ForceFrameNeutral();
  RequestReset();
}

FLASHMEM void AppLinnStrument::Resume() {
  ForceScaling();
  ForceFrameNeutral();
  // Stale messages from before the suspend must not replay. Producer is Loop()
  // (this thread), so masking is enough against the ISR consumer.
  __disable_irq();
  rx_.r = rx_.w;
  __enable_irq();
  RequestReset();
}

// Drain the ring into the engine. Realtime goes to the clock follower only:
// the engine tracks notes and controllers.
void AppLinnStrument::DrainRx(uint32_t now) {
  uint32_t m;
  for (uint8_t n = 0; n < LinnAppNS::kDrainPerTick && rx_.peek(m); ++n) {
    rx_.pop();
    const uint8_t st = (uint8_t)m, d1 = (uint8_t)(m >> 8), d2 = (uint8_t)(m >> 16);
    if (st >= 0xF8) from_linn_.OnRealtime(st, now);
    else engine_.OnMessage(st, d1, d2, now);
  }
}

void AppLinnStrument::Controller() {
  const uint32_t now = OC::CORE::ticks;

  if (reset_engine_) {
    reset_engine_ = false;
    engine_.Reset(settings_);
  }
  if (silence_) {
    silence_ = false;
    engine_.AllNotesOff();
    for (int ch = 0; ch < DAC_CHANNEL_COUNT; ++ch) Out(ch, 0);
    return;   // outputs are low this tick; normal service resumes next tick
  }

  if (clock_.tr_div != last_div_) {
    last_div_ = clock_.tr_div;
    from_buchla_.SetDiv(clock_.tr_div);
  }

  DrainRx(now);

  if (clock_.mode == linn::CLOCK_FROM_BUCHLA && Clock(clock_.tr_in))
    from_buchla_.OnPulse(now);
  from_buchla_.Tick(now);

  const bool from_linn = clock_.mode == linn::CLOCK_FROM_LINN;
  for (uint8_t ch = 0; ch < linn::kOutputs; ++ch) {
    int32_t v;
    if (from_linn && ch == clock_.clock_out) v = from_linn_.Pulse(now) ? linn::kFullScale : 0;
    else if (from_linn && ch == clock_.run_out) v = from_linn_.Run() ? linn::kFullScale : 0;
    else v = engine_.Value(settings_, ch, now);
    Out(ch, v);
  }
}

// Poll one port into rx_. In Loop(), NOT Controller(): USBHost_t36 is not
// ISR-safe. This is the only code that knows where MIDI comes from; the
// engine side only ever sees (status, d1, d2).
template <typename Dev>
void AppLinnStrument::PumpMidiIn(Dev &device) {
  uint8_t mask = 0;
  if ((void*)&device == (void*)&usbMIDI) mask = mMaskUSBDev;
  else if ((void*)&device == (void*)&usbHostMIDI[0]) mask = mMaskUSBHost;
  else if ((void*)&device == (void*)&usbHostMIDI[1]) mask = mMaskUSBHost2;
  else if ((void*)&device == (void*)&MIDI1) mask = mMaskSerial;
  const bool clkrx = ~midi_clkrx_disable & mask;
  const bool msgrx = ~midi_msgrx_disable & mask;

  int budget = 60;   // never spin on a flood
  while (budget-- > 0 && device.read()) {
    const uint8_t type = device.getType();
    if (type == midi::SystemExclusive) continue;
    uint8_t status;
    if (type == midi::Clock || type == midi::Start || type == midi::Continue ||
        type == midi::Stop) {
      if (!clkrx) continue;
      status = type;   // realtime: the type is the whole status byte
    } else if (type >= 0xF0) {
      continue;        // other system messages
    } else {
      if (!msgrx) continue;
      status = (uint8_t)(type | ((device.getChannel() - 1) & 0x0F));
    }
    __disable_irq();
    rx_.push(status, device.getData1(), device.getData2());
    __enable_irq();
  }
}

// Send what ClockFromBuchla has made due since last pass. The due counters are
// written in the ISR and read here; this loop only ever sends.
void AppLinnStrument::PumpClockOut() {
  const uint32_t starts = from_buchla_.StartsDue();
  const uint32_t clocks = from_buchla_.ClocksDue();
  const uint32_t stops = from_buchla_.StopsDue();
  if (clock_.mode != linn::CLOCK_FROM_BUCHLA) {
    // Not our job right now: stay level so a later switch-on sends only new events.
    sent_starts_ = starts; sent_clocks_ = clocks; sent_stops_ = stops;
    return;
  }
  uint8_t budget = LinnAppNS::kSendPerPass;
  while (sent_starts_ != starts && budget) {
    HS::frame.MIDIState.SendRealTime(0xFA); ++sent_starts_; --budget;
  }
  while (sent_clocks_ != clocks && budget) {
    HS::frame.MIDIState.SendRealTime(0xF8); ++sent_clocks_; --budget;
  }
  if (sent_clocks_ == clocks) {
    while (sent_stops_ != stops && budget) {
      HS::frame.MIDIState.SendRealTime(0xFC); ++sent_stops_; --budget;
    }
  }
}

FLASHMEM void AppLinnStrument::Loop() {
  PumpMidiIn(usbMIDI);
  PumpMidiIn(usbHostMIDI[0]);
  PumpMidiIn(usbHostMIDI[1]);
  PumpMidiIn(MIDI1);
  PumpClockOut();
}

void AppLinnStrument::Process(OC::IOFrame *ioframe) { BaseController(ioframe); }

FLASHMEM void AppLinnStrument::HandleAppEvent(OC::AppEvent event) {
  // A held voice must not outlive the app that was listening for its release.
  // The screensaver is not a suspend: a held drone survives it.
  if (event == OC::APP_EVENT_SUSPEND) silence_ = true;
  else if (event == OC::APP_EVENT_RESUME) Resume();
}

// --- storage ---------------------------------------------------------------

FLASHMEM size_t AppLinnStrument::SaveAppData(util::StreamBufferWriter &sb) const {
  sb.Write<uint8_t>((uint8_t)settings_.mode);
  sb.Write<uint8_t>(settings_.base_note);
  sb.Write<uint8_t>(settings_.scale_1v2 ? 1 : 0);
  sb.Write<uint8_t>(settings_.bend_default);
  for (uint8_t m = 0; m < linn::MODE_COUNT; ++m)
    for (uint8_t o = 0; o < linn::kOutputs; ++o) {
      sb.Write<uint8_t>(settings_.layout[m][o].fn);
      sb.Write<uint8_t>(settings_.layout[m][o].arg);
    }
  sb.Write<uint8_t>((uint8_t)clock_.mode);
  sb.Write<uint8_t>(clock_.clock_out);
  sb.Write<uint8_t>(clock_.run_out);
  sb.Write<uint8_t>(clock_.tr_in);
  sb.Write<uint8_t>(clock_.tr_div);
  return sb.overflow() ? 0 : sb.written();
}

FLASHMEM size_t AppLinnStrument::RestoreAppData(util::StreamBufferReader &sb) {
  linn::Settings s;
  linn::ClockSettings c;
  const uint8_t mode = sb.Read<uint8_t>();
  const uint8_t base = sb.Read<uint8_t>();
  const uint8_t scale = sb.Read<uint8_t>();
  const uint8_t bend = sb.Read<uint8_t>();
  for (uint8_t m = 0; m < linn::MODE_COUNT; ++m)
    for (uint8_t o = 0; o < linn::kOutputs; ++o) {
      const uint8_t fn = sb.Read<uint8_t>();
      const uint8_t arg = sb.Read<uint8_t>();
      s.layout[m][o] = linn::Assign{fn, arg};
    }
  const uint8_t cmode = sb.Read<uint8_t>();
  const uint8_t cout = sb.Read<uint8_t>();
  const uint8_t rout = sb.Read<uint8_t>();
  const uint8_t trin = sb.Read<uint8_t>();
  const uint8_t trdiv = sb.Read<uint8_t>();
  // A short read returns zeros, which would look like a valid (all-off) layout.
  // Keep the defaults instead.
  if (sb.underflow()) return 0;

  s.mode = mode < linn::MODE_COUNT ? (linn::Mode)mode : linn::MODE_MONO;
  s.base_note = base <= 127 ? base : 24;
  s.scale_1v2 = scale != 0;
  s.bend_default = (bend >= 1 && bend <= 96) ? bend : 48;
  for (uint8_t m = 0; m < linn::MODE_COUNT; ++m)
    for (uint8_t o = 0; o < linn::kOutputs; ++o) {
      linn::Assign &a = s.layout[m][o];
      if (a.fn >= linn::FN_COUNT || a.arg >= 8) {
        linn::Assign d[linn::kOutputs];
        linn::DefaultLayout((linn::Mode)m, d);
        a = d[o];
      }
    }
  c.mode = cmode <= linn::CLOCK_FROM_BUCHLA ? (linn::ClockMode)cmode : linn::CLOCK_OFF;
  c.clock_out = cout < linn::kOutputs ? cout : 7;
  c.run_out = rout <= linn::kOutputs ? rout : 8;
  c.tr_in = trin < 4 ? trin : 0;
  c.tr_div = trdiv <= 2 ? trdiv : 2;

  settings_ = s;
  clock_ = c;
  from_buchla_.SetDiv(clock_.tr_div);
  last_div_ = clock_.tr_div;
  RequestReset();
  // Restore runs io_settings_.Restore() after Init(), which would otherwise
  // put a saved scaling back on the outputs.
  ForceScaling();
  return sb.read();
}

// --- draw / input ----------------------------------------------------------
// Grammar (see the task-5 UX spec): inversion marks focus only (NAME cell when
// browsing, VALUE cell when editing); turns are unlabeled; the footer carries
// the two press promises, A PANIC and R EDIT/ARG/DONE.

namespace LinnAppNS {
constexpr uint8_t kPages = 5;
constexpr uint32_t kPanicShowMs = 1000;
static const char* const fn_codes[linn::FN_COUNT] = {
  "OFF", "PIT", "PNB", "GAT", "PLS", "PRS", "Y", "VEL", "RLV", "FAD"
};
static const char* const fn_names[linn::FN_COUNT] = {
  "Off", "Pitch", "Pitch nobend", "Gate", "Pulse", "Pressure", "Slide Y",
  "Velocity", "Release vel", "Fader"
};
static const char* const note_names[12] = {
  "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"
};
static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline bool voice_fn(uint8_t fn) { return fn != linn::FN_OFF && fn != linn::FN_FADER; }
}  // namespace LinnAppNS

FLASHMEM void AppLinnStrument::PrintR(int xr, int y, const char *s) const {
  graphics.setPrintPos(xr - 6 * (int)strlen(s), y);
  graphics.print(s);
}

FLASHMEM void AppLinnStrument::Chrome(const char *legend, const char *right) const {
  graphics.setPrintPos(2, 2);
  graphics.print(legend);
  if (right) PrintR(126, 2, right);
  graphics.drawHLine(0, 10, 128);
  graphics.drawHLine(0, 53, 128);
}

FLASHMEM void AppLinnStrument::Footer(const char *right) const {
  graphics.setPrintPos(2, 55);
  graphics.print((int32_t)(millis() - panic_until_ms_) < 0 ? "SILENCED" : "A PANIC");
  char b[8];
  snprintf(b, sizeof b, "%d/%d", page_ + 1, LinnAppNS::kPages);
  graphics.setPrintPos(55, 55);
  graphics.print(b);
  if (right) PrintR(126, 55, right);
}

// An output taken over by the clock bridge (From Linn only, as in Controller()).
FLASHMEM bool AppLinnStrument::Overridden(uint8_t o, bool *is_clock) const {
  if (clock_.mode != linn::CLOCK_FROM_LINN) return false;
  if (o == clock_.clock_out) { if (is_clock) *is_clock = true; return true; }
  if (o == clock_.run_out) { if (is_clock) *is_clock = false; return true; }
  return false;
}

FLASHMEM uint8_t AppLinnStrument::ArgLimit(uint8_t fn) const {
  if (fn == linn::FN_FADER) return 8;
  if (LinnAppNS::voice_fn(fn)) return engine_.VoiceCount(settings_);
  return 1;
}

FLASHMEM bool AppLinnStrument::ArgEditable(uint8_t o) const {
  const uint8_t fn = settings_.layout[settings_.mode][o].fn;
  if (fn == linn::FN_FADER) return true;
  return LinnAppNS::voice_fn(fn) && engine_.VoiceCount(settings_) > 1;
}

FLASHMEM uint8_t AppLinnStrument::RowCount() const {
  switch (page_) {
    case 1: return linn::kOutputs;
    case 2: return 4;
    case 3: return clock_.mode == linn::CLOCK_OFF ? 1 : 3;
    default: return 0;
  }
}

// Clock page row -> 0 Mode, 1 Clock out, 2 Run out, 3 TR in, 4 TR div.
FLASHMEM uint8_t AppLinnStrument::ClockRowKind(uint8_t row) const {
  if (row == 0) return 0;
  if (clock_.mode == linn::CLOCK_FROM_LINN) return row == 1 ? 1 : 2;
  return row == 1 ? 3 : 4;
}

FLASHMEM void AppLinnStrument::DrawPlay() const {
  Chrome("PLAY", nullptr);
  graphics.setPrintPos(34, 2);
  graphics.print(LinnAppNS::mode_names[settings_.mode]);
  char b[12];
  snprintf(b, sizeof b, "HELD %d", engine_.HeldCount() > 99 ? 99 : (int)engine_.HeldCount());
  PrintR(126, 2, b);
  graphics.drawVLine(63, 12, 40);

  const uint32_t now = OC::CORE::ticks;
  const bool from_linn = clock_.mode == linn::CLOCK_FROM_LINN;
  for (uint8_t o = 0; o < linn::kOutputs; ++o) {
    const int x0 = o < 4 ? 2 : 66;
    const int y = 13 + 10 * (o & 3);
    char lab[8];
    int32_t v;
    if (from_linn && o == clock_.clock_out) {
      snprintf(lab, sizeof lab, "CLK");
      v = from_linn_.Pulse(now) ? linn::kFullScale : 0;
    } else if (from_linn && o == clock_.run_out) {
      snprintf(lab, sizeof lab, "RUN");
      v = from_linn_.Run() ? linn::kFullScale : 0;
    } else {
      const linn::Assign a = settings_.layout[settings_.mode][o];
      const uint8_t fn = a.fn < linn::FN_COUNT ? a.fn : (uint8_t)linn::FN_OFF;
      const bool digit = fn == linn::FN_FADER ||
          (LinnAppNS::voice_fn(fn) && engine_.VoiceCount(settings_) > 1);
      if (digit) snprintf(lab, sizeof lab, "%-3s%d", LinnAppNS::fn_codes[fn], a.arg + 1);
      else snprintf(lab, sizeof lab, "%s", LinnAppNS::fn_codes[fn]);
      v = engine_.Value(settings_, o, now);
    }
    char l[2] = {(char)('A' + o), 0};
    graphics.setPrintPos(x0, y);
    graphics.print(l);
    graphics.setPrintPos(x0 + 8, y);
    graphics.print(lab);
    graphics.drawFrame(x0 + 34, y + 1, 26, 6);
    v = LinnAppNS::clampi(v, 0, linn::kFullScale);
    const int w = (int)((v * 24 + linn::kFullScale / 2) / linn::kFullScale);
    if (w) graphics.drawRect(x0 + 35, y + 2, w, 4);
  }
  snprintf(b, sizeof b, "BEND %d", (int)settings_.bend_default);
  Footer(b);
}

FLASHMEM void AppLinnStrument::DrawOutputs() const {
  Chrome("OUTPUTS", nullptr);
  PrintR(126, 2, LinnAppNS::mode_names[settings_.mode]);
  const int sel = cursor_[1];
  const int first = LinnAppNS::clampi(sel - 2, 0, 3);
  const uint8_t vc = engine_.VoiceCount(settings_);
  for (int o = first; o < first + 5 && o < linn::kOutputs; ++o) {
    const int y = 13 + 8 * (o - first);
    const linn::Assign a = settings_.layout[settings_.mode][o];
    char l[2] = {(char)('A' + o), 0};
    graphics.setPrintPos(2, y);
    graphics.print(l);
    bool is_clock = false;
    const bool ov = Overridden(o, &is_clock);
    graphics.setPrintPos(12, y);
    if (ov) {
      graphics.print(is_clock ? "CLOCK" : "RUN");
    } else {
      graphics.print(LinnAppNS::fn_names[a.fn < linn::FN_COUNT ? a.fn : 0]);
      char t[6] = "";
      if (a.fn == linn::FN_FADER) snprintf(t, sizeof t, "CC%d", a.arg + 1);
      else if (LinnAppNS::voice_fn(a.fn) && a.fn < linn::FN_COUNT) snprintf(t, sizeof t, "V%d", a.arg + 1);
      if (t[0]) { graphics.setPrintPos(100, y); graphics.print(t); }
    }
    if (o == sel && !ov) {
      if (!editing_) graphics.invertRect(1, y - 1, 8, 9);
      else if (stage_ == 0) graphics.invertRect(11, y - 1, 74, 9);
      else graphics.invertRect(99, y - 1, 20, 9);
    }
  }
  (void)vc;
  const char *r = Overridden(sel) ? nullptr : "R EDIT";
  if (editing_) r = (stage_ == 0 && ArgEditable(sel)) ? "R ARG" : "R DONE";
  Footer(r);
}

FLASHMEM void AppLinnStrument::DrawSettings() const {
  Chrome("SETTINGS", nullptr);
  char b[20];
  for (uint8_t r = 0; r < 4; ++r) {
    const int y = 13 + 8 * r;
    static const char* const labels[4] = {"Mode", "Pitch scale", "Base note", "Bend range"};
    graphics.setPrintPos(2, y);
    graphics.print(labels[r]);
    switch (r) {
      case 0: snprintf(b, sizeof b, "%s", LinnAppNS::mode_names[settings_.mode]); break;
      case 1: snprintf(b, sizeof b, "%s", settings_.scale_1v2 ? "1.2 V/oct" : "1 V/oct"); break;
      case 2: {
        const int n = settings_.base_note;
        snprintf(b, sizeof b, "%s%d (%d)", LinnAppNS::note_names[n % 12], n / 12 - 1, n);
        break;
      }
      default: snprintf(b, sizeof b, "%d semi", (int)settings_.bend_default); break;
    }
    graphics.setPrintPos(72, y);
    graphics.print(b);
    if (r == cursor_[2]) {
      if (editing_) graphics.invertRect(71, y - 1, 56, 9);
      else graphics.invertRect(1, y - 1, 70, 9);
    }
  }
  Footer(editing_ ? "R DONE" : "R EDIT");
}

FLASHMEM void AppLinnStrument::DrawClock() const {
  Chrome("CLOCK", nullptr);
  const uint8_t rows = RowCount();
  char b[20];
  for (uint8_t r = 0; r < rows; ++r) {
    const int y = 13 + 8 * r;
    static const char* const labels[5] = {"Mode", "Clock out", "Run out", "TR in", "TR div"};
    const uint8_t kind = ClockRowKind(r);
    graphics.setPrintPos(2, y);
    graphics.print(labels[kind]);
    switch (kind) {
      case 0: {
        static const char* const m[3] = {"Off", "From Linn", "From Buchla"};
        snprintf(b, sizeof b, "%s", m[clock_.mode]);
        break;
      }
      case 1: snprintf(b, sizeof b, "%c", 'A' + clock_.clock_out); break;
      case 2:
        if (clock_.run_out >= linn::kOutputs) snprintf(b, sizeof b, "None");
        else if (clock_.run_out == clock_.clock_out)
          snprintf(b, sizeof b, "%c  clash", 'A' + clock_.run_out);
        else snprintf(b, sizeof b, "%c", 'A' + clock_.run_out);
        break;
      case 3: snprintf(b, sizeof b, "TR%d", clock_.tr_in + 1); break;
      default: {
        static const char* const d[3] = {"1/4", "1/8", "1/16"};
        snprintf(b, sizeof b, "%s", d[clock_.tr_div < 3 ? clock_.tr_div : 2]);
        break;
      }
    }
    graphics.setPrintPos(60, y);
    graphics.print(b);
    if (r == cursor_[3]) {
      if (editing_) graphics.invertRect(59, y - 1, 68, 9);
      else graphics.invertRect(1, y - 1, 56, 9);
    }
  }
  graphics.setPrintPos(2, 45);
  graphics.print(clock_.mode == linn::CLOCK_OFF ? "Bridge off"
      : clock_.mode == linn::CLOCK_FROM_LINN ? "Linn clock to CV" : "TR to MIDI clock");
  Footer(editing_ ? "R DONE" : "R EDIT");
}

FLASHMEM void AppLinnStrument::DrawHelp() const {
  Chrome("HELP", nullptr);
  static const char* const lines[4] = {
    "iPad app: route", "Virtual LinnStrument", "-> Xenomorpher", "(MidiFire/AUM)"
  };
  for (uint8_t i = 0; i < 4; ++i) {
    graphics.setPrintPos(2, 14 + 10 * i);
    graphics.print(lines[i]);
  }
  Footer(nullptr);
}

FLASHMEM void AppLinnStrument::DrawMenu() const {
  switch (page_) {
    case 0: DrawPlay(); break;
    case 1: DrawOutputs(); break;
    case 2: DrawSettings(); break;
    case 3: DrawClock(); break;
    default: DrawHelp(); break;
  }
}

FLASHMEM void AppLinnStrument::DrawScreensaver() const {
  graphics.setPrintPos(2, 2);
  graphics.print("L I N N");
  graphics.setPrintPos(2, 24);
  graphics.print(LinnAppNS::mode_names[settings_.mode]);
  if (engine_.HeldCount() > 0) {
    graphics.setPrintPos(2, 36);
    graphics.printf("HELD %d", engine_.HeldCount() > 99 ? 99 : (int)engine_.HeldCount());
  }
}

// Seat the Outputs cursor on the nearest output the clock bridge has not taken.
FLASHMEM void AppLinnStrument::SnapOutputsCursor() {
  const int c = cursor_[1];
  if (!Overridden((uint8_t)c)) return;
  for (int d = 1; d < linn::kOutputs; ++d) {
    if (c - d >= 0 && !Overridden((uint8_t)(c - d))) { cursor_[1] = (uint8_t)(c - d); return; }
    if (c + d < linn::kOutputs && !Overridden((uint8_t)(c + d))) { cursor_[1] = (uint8_t)(c + d); return; }
  }
}

FLASHMEM void AppLinnStrument::Panic() {
  RequestReset();
  panic_until_ms_ = millis() + LinnAppNS::kPanicShowMs;
}

FLASHMEM void AppLinnStrument::HandleButtonEvent(const UI::Event &event) {
  if (event.type != UI::EVENT_BUTTON_PRESS) return;
  if (event.control == OC::CONTROL_BUTTON_UP) { Panic(); return; }
  if (event.control != OC::CONTROL_BUTTON_R) return;

  switch (page_) {
    case 1: {
      const uint8_t o = cursor_[1];
      if (!editing_) {
        if (!Overridden(o)) { editing_ = true; stage_ = 0; }
      } else if (stage_ == 0 && ArgEditable(o)) {
        stage_ = 1;
      } else {
        editing_ = false;
      }
      break;
    }
    case 2: case 3: editing_ = !editing_; break;
    default: break;
  }
}

// Edit the focused value. dir = +1/-1, mag = |event.value| (used by Base note).
FLASHMEM void AppLinnStrument::EditValue(int dir, int mag) {
  using LinnAppNS::clampi;
  if (page_ == 1) {
    const uint8_t o = cursor_[1];
    linn::Assign &a = settings_.layout[settings_.mode][o];
    if (stage_ == 0) {
      if (settings_.mode == linn::MODE_FADERS) {
        a.fn = dir > 0 ? linn::FN_FADER : linn::FN_OFF;
      } else {
        a.fn = (uint8_t)clampi((int)a.fn + dir, 0, linn::FN_COUNT - 1);
      }
      const uint8_t lim = ArgLimit(a.fn);
      if (a.arg >= lim) a.arg = lim - 1;
    } else {
      a.arg = (uint8_t)clampi((int)a.arg + dir, 0, (int)ArgLimit(a.fn) - 1);
    }
  } else if (page_ == 2) {
    switch (cursor_[2]) {
      case 0: {
        const int m = clampi((int)settings_.mode + dir, 0, linn::MODE_COUNT - 1);
        if (m != (int)settings_.mode) SetMode((linn::Mode)m);
        break;
      }
      case 1: settings_.scale_1v2 = !settings_.scale_1v2; break;
      case 2: settings_.base_note = (uint8_t)clampi((int)settings_.base_note + dir * mag, 0, 127); break;
      default: {
        const int b = clampi((int)settings_.bend_default + dir, 1, 96);
        if (b != (int)settings_.bend_default) { settings_.bend_default = (uint8_t)b; RequestReset(); }
        break;
      }
    }
  } else if (page_ == 3) {
    switch (ClockRowKind(cursor_[3])) {
      case 0:
        clock_.mode = (linn::ClockMode)clampi((int)clock_.mode + dir, 0, linn::CLOCK_FROM_BUCHLA);
        if (cursor_[3] >= RowCount()) cursor_[3] = RowCount() - 1;
        break;
      case 1: clock_.clock_out = (uint8_t)clampi((int)clock_.clock_out + dir, 0, linn::kOutputs - 1); break;
      case 2: clock_.run_out = (uint8_t)clampi((int)clock_.run_out + dir, 0, linn::kOutputs); break;
      case 3: clock_.tr_in = (uint8_t)clampi((int)clock_.tr_in + dir, 0, 3); break;
      default: clock_.tr_div = (uint8_t)clampi((int)clock_.tr_div + dir, 0, 2); break;
    }
    SnapOutputsCursor();
  }
}

FLASHMEM void AppLinnStrument::HandleEncoderEvent(const UI::Event &event) {
  const int dir = event.value > 0 ? 1 : -1;
  if (event.control == OC::CONTROL_ENCODER_L) {
    editing_ = false;   // a turn must never trap you in a page
    stage_ = 0;
    page_ = (uint8_t)((page_ + LinnAppNS::kPages + dir) % LinnAppNS::kPages);
    if (page_ == 1) SnapOutputsCursor();
    return;
  }
  if (event.control != OC::CONTROL_ENCODER_R) return;
  if (editing_) {
    EditValue(dir, event.value < 0 ? -event.value : event.value);
    return;
  }
  const uint8_t rows = RowCount();
  if (!rows) return;
  uint8_t &c = cursor_[page_];
  if (c >= rows) c = rows - 1;
  if (page_ == 1) {
    // overridden outputs are not focusable
    for (int n = (int)c + dir; n >= 0 && n < linn::kOutputs; n += dir)
      if (!Overridden((uint8_t)n)) { c = (uint8_t)n; break; }
  } else {
    c = (uint8_t)LinnAppNS::clampi((int)c + dir, 0, rows - 1);
  }
}

FLASHMEM void AppLinnStrument::GetIOConfig(OC::IOConfig &ioconfig) const {
  for (int ch = 0; ch < DAC_CHANNEL_COUNT; ++ch)
    ioconfig.outputs[ch].set("linn", OC::OUTPUT_MODE_RAW);
}

FLASHMEM void AppLinnStrument::DrawDebugInfo() const {
  graphics.setPrintPos(2, 12);
  graphics.printf("rx hw %d", (int)rx_.high_water);
  graphics.setPrintPos(2, 22);
  graphics.printf("drop %lu", (unsigned long)rx_.dropped);
}
