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
  "Mono", "Poly 4", "Poly 2x", "Faders"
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

  uint8_t page_ = 0, cursor_ = 0;
  bool editing_ = false;

  void ForceScaling();
  void ForceFrameNeutral();
  void SetMode(linn::Mode m);
  void RequestReset();
  template <typename Dev> void PumpMidiIn(Dev &device);
  void PumpClockOut();
  void DrainRx(uint32_t now);
  uint8_t SoundingCount() const;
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
  page_ = cursor_ = 0;
  editing_ = false;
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

// --- draw / input (placeholder; replaced by the real UI) -------------------

// Outputs that are sounding right now. Mono has no per-voice gate, so ask the
// values: any output carrying a gate function that reads high.
FLASHMEM uint8_t AppLinnStrument::SoundingCount() const {
  const uint32_t now = OC::CORE::ticks;
  if (settings_.mode == linn::MODE_MONO) {
    for (uint8_t o = 0; o < linn::kOutputs; ++o)
      if (settings_.layout[linn::MODE_MONO][o].fn == linn::FN_GATE &&
          engine_.Value(settings_, o, now) > 0) return 1;
    return 0;
  }
  uint8_t n = 0;
  for (uint8_t v = 0; v < linn::kMaxVoices; ++v) n += engine_.VoiceGate(v) ? 1 : 0;
  return n;
}

FLASHMEM void AppLinnStrument::DrawMenu() const {
  graphics.setPrintPos(2, 2);
  graphics.print("LINN");
  graphics.setPrintPos(2, 20);
  graphics.print(LinnAppNS::mode_names[settings_.mode]);
  graphics.setPrintPos(2, 32);
  graphics.printf("%d held", SoundingCount());
}

FLASHMEM void AppLinnStrument::DrawScreensaver() const {
  graphics.setPrintPos(2, 2);
  graphics.print("L I N N");
}

FLASHMEM void AppLinnStrument::HandleButtonEvent(const UI::Event &event) {
  if (event.type != UI::EVENT_BUTTON_PRESS) return;
  if (event.control == OC::CONTROL_BUTTON_UP) RequestReset();   // panic
}

FLASHMEM void AppLinnStrument::HandleEncoderEvent(const UI::Event &event) {
  if (event.control != OC::CONTROL_ENCODER_R) return;
  int m = (int)settings_.mode + (event.value > 0 ? 1 : -1);
  if (m < 0) m = 0;
  if (m >= linn::MODE_COUNT) m = linn::MODE_COUNT - 1;
  if (m != (int)settings_.mode) SetMode((linn::Mode)m);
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
