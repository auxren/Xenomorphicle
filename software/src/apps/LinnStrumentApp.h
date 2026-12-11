#pragma once
// LinnStrument: follow an MPE LinnStrument and turn it into Buchla CV/gate.
//
// The musical logic lives in src/LinnEngine.h and src/LinnClock.h, both pure,
// header-only and host-tested. This file is the shell around them:
//
//  * Loop() (main thread) polls the MIDI ports -- USBHost_t36 is not ISR-safe
//    -- and pushes each message into a LinnRxRing (an ordered SPSC queue),
//    then sends the MIDI clock/start/stop the clock bridge has made due. It is
//    the only code that touches USB MIDI.
//  * Process() (the 16.6 kHz ISR; NOT FLASHMEM) runs Controller(), which
//    drains that ring into the engine, reads the TR jack straight from the
//    IOFrame and writes the eight outputs straight into it. The app does not
//    go through HS::frame at all: that frame is Quadrants' (its slew,
//    attenuation, clock routing and auto MIDI out would all leak in here, and
//    our writes would leak into its presets). Every engine and clock object is
//    touched from the ISR only, so none of them needs a lock; anything the UI
//    wants done to them is a flag that Controller() acts on. The one exception
//    is the SUSPEND handler, which runs with interrupts masked.
//
// There is no global MIDI-in pump in this firmware (see ArpApp.h): an app that
// wants MIDI polls for it itself, and PumpMidiIn() below is the small separable
// piece that would be lifted into a shared service.

#include "../HSApplication.h"
#include "../HSMIDI.h"
#include "../LinnRxRing.h"
#include "../LinnEngine.h"
#include "../LinnClock.h"
#include "../OscTuneScreen.h"
#include "../TuneScale.h"

// The panel output's physical DAC channel (apps/CalRoutinePorts.cpp). Declared
// here rather than including CalRoutinePorts.h, which drags the Cal Routine's
// bus flows into this CV-only app.
namespace CalRoutinePorts { int PanelOutPhys(int label); }

// Teensy USB device state: nonzero once a host has configured us.
extern "C" volatile uint8_t usb_configuration;

namespace LinnAppNS {
static const char* const mode_names[linn::MODE_COUNT] = {
  "Mono", "Poly 4", "Poly 2+X", "Faders"
};
constexpr uint8_t kDrainPerTick = 32;   // bounds ISR time on a message flood
constexpr uint8_t kSendPerPass = 48;    // bounds Loop() time on a clock backlog
constexpr uint32_t kMaxClockBacklog = 48;  // older owed clocks are dropped
constexpr int kStaleDiscard = 512;      // per port, first Loop() after Resume
constexpr uint8_t kLinnDivTag = 0xD0;   // storage: marks the linn_div byte
constexpr uint8_t kPitchBusTag = 0xE0;  // storage: pitch_bus byte (low nibble 0-2)
constexpr uint8_t kSlideTag = 0xC0;     // storage: slide_range index byte (0-2 = 12/24/48)
}  // namespace LinnAppNS

OC_APP_CLASS(AppLinnStrument, TWOCCS("LS"), "LinnStrument", "Linn"),
  public HSApplication {
public:
  // mode, base_note, scale_1v2, bend_default (4) + 4 modes x 8 outputs x
  // {fn, arg} (64) + clock mode, clock_out, run_out, tr_in, tr_div (5) +
  // tagged linn_div (1) + tagged channel and slide_range (2). 73- and
  // 74-byte saves (no linn_div / no bus settings) still restore.
  OC_APP_INTERFACE_DECLARE(AppLinnStrument, 76);

  void Start() final;
  void Resume() final;
  void Controller() final;
  void View() const final { DrawMenu(); }

protected:
  // Global I/O settings would reach the gate and fader outputs too (1.2x
  // scaling on a gate, a tuning offset on a fader): the app owns them
  // (ForceScaling). A Tune table applies to whatever its output carries.
  bool io_settings_allowed() const override;

private:
  linn::Settings settings_;
  linn::ClockSettings clock_;
  linn::Engine engine_;
  linn::ClockFromLinn from_linn_;     // ISR only
  linn::ClockFromBuchla from_buchla_; // ISR writes, Loop reads the counters

  // Loop() pushes (interrupts masked), Controller() pops. Ordered, no merging.
  LinnRxRing rx_;

  // The frame the ISR is filling; the last one seen stays here so the
  // SUSPEND handler can zero it.
  OC::IOFrame * volatile frame_ = nullptr;

  // Loop-side counts of what has been sent to the MIDI ports.
  uint32_t sent_clocks_ = 0, sent_starts_ = 0, sent_stops_ = 0;
  bool linn_running_ = false;         // a Start went out and no Stop since
  bool stop_pending_ = false;         // Resume: tell a running Linn to stop

  // Loop-side connection watch and stale-buffer flush.
  bool host_up_[2] = {false, false};
  bool dev_up_ = false;
  bool discard_stale_ = false;
  // True from boot and after every Suspend until the Resume that follows. A
  // RESUME that arrives while the app is already running is the config handback
  // (AppBase::DispatchConfigHandback, sent to an open app after a preset save,
  // a clock-routing write ...): this app keeps no file in the shared map, so it
  // has nothing to take back and must not drop its held notes.
  bool suspended_ = true;

  // Set from the UI/event thread, acted on in Controller().
  volatile bool silence_ = true;      // AllNotesOff + outputs low next tick
  volatile bool reset_engine_ = true; // engine_.Reset(settings_) next tick
  volatile bool release_ = false;     // drop voices + clock state, keep ranges
  volatile bool bend_changed_ = false;// apply settings_.bend_default
  // ISR-side copies, so a UI edit is applied in the ISR.
  uint8_t last_div_ = 0xFF, last_linn_div_ = 0xFF;
  bool was_buchla_ = false;

  // UI-thread state only.
  // The oscillator Tune screen (Settings > Tune output). While active() it
  // draws instead of the app and takes every button and encoder event; it
  // holds only the output it tunes, so the app keeps playing on the others.
  OscTuneScreen tune_;
  bool tune_running_ = false;         // Loop: the run's end re-forces Tuning
  bool tune_busy_ = false;            // Open was refused: the counter is taken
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
  uint8_t TuneMark(uint8_t o) const;
  void OpenTune();
  bool Overridden(uint8_t o, bool *is_clock = nullptr) const;
  bool ArgEditable(uint8_t o) const;
  uint8_t ArgLimit(uint8_t fn) const;
  uint8_t RowCount() const;
  uint8_t ClockRowKind(uint8_t row) const;
  void Panic();
  void SnapOutputsCursor();
  void EditValue(int dir, int mag);

  void ForceScaling();
  void SetMode(linn::Mode m);
  void SetChannel(uint8_t ch);
  void RequestReset();
  void RequestRelease();
  void Suspend();
  void WriteOutputs(OC::IOFrame *f, const int32_t v[linn::kOutputs]);
  template <typename Dev> void PumpMidiIn(Dev &device);
  template <typename Dev> void DiscardMidiIn(Dev &device);
  void WatchConnections();
  void SendRealtime(uint8_t type);
  void PumpClockOut();
  void DrainRx(uint32_t now);
};

// ---------------------------------------------------------------------------
// Only Process()/Controller() (and what they call: WriteOutputs, DrainRx and
// the inline engine/clock headers) run per tick; they are left out of
// FLASHMEM. Everything else is drawing, storage, the loop or human-rate input
// and is cold enough for flash.
// ---------------------------------------------------------------------------

FLASHMEM bool AppLinnStrument::io_settings_allowed() const { return false; }

FLASHMEM void AppLinnStrument::ForceScaling() {
  // The engine already scales its values (LinnEngine.h: 1536 units an octave
  // are 1.2 V on this hardware), so no output gets a further scaling.
  OC::IOSettings &io = mutable_io_settings();
  for (int ch = 0; ch < DAC_CHANNEL_COUNT; ++ch)
    io.apply_value(OC::IOSettings::channel_setting(OC::IO_SETTING_A_SCALING, ch),
                   OC::VOLTAGE_SCALING_1V_PER_OCT);
  // A tuned output is corrected in every app ("on everywhere"). Linn opts out
  // the outputs that do not carry Pitch, Note or Bend in the current mode (and
  // the ones the clock bridge has taken): they keep the Cal Routine table. The
  // layout is in panel order, the mask by physical DAC channel (IO::Write).
  // Re-run on every change of mode, layout or clock outputs.
  uint32_t optout = 0;
  for (uint8_t o = 0; o < linn::kOutputs; ++o) {
    const int phys = CalRoutinePorts::PanelOutPhys(o);
    const bool tuned = OC::global_settings.autotune_calibration_data.channels[phys].is_valid();
    const bool use = !Overridden(o) && linn::UsesTuneCorrection(settings_, o, tuned);
    if (!use) optout |= 1u << phys;
  }
  io.set_tune_optout(optout);
}

// Full reset: mode change, a restore, Init. Forgets received bend ranges.
FLASHMEM void AppLinnStrument::RequestReset() {
  reset_engine_ = true;
  silence_ = true;
}

// Panic, resume, a controller unplugged: every note and the clock levels drop;
// what the controller told us about itself (bend ranges, faders) stays.
FLASHMEM void AppLinnStrument::RequestRelease() {
  release_ = true;
  silence_ = true;
}

FLASHMEM void AppLinnStrument::SetMode(linn::Mode m) {
  settings_.mode = m;
  RequestReset();   // Engine caches mode and voice count
  ForceScaling();   // outputs change function with the mode
}

FLASHMEM void AppLinnStrument::SetChannel(uint8_t ch) {
  settings_.channel = ch;
  RequestReset();   // held notes and learned ranges belong to the old channel
}

FLASHMEM void AppLinnStrument::Init() {
  linn::InitSettings(settings_);
  clock_ = linn::ClockSettings();
  from_buchla_.SetDiv(clock_.tr_div);
  from_linn_.SetDiv(clock_.linn_div);
  last_div_ = clock_.tr_div;
  last_linn_div_ = clock_.linn_div;
  rx_.reset();
  engine_.Reset(settings_);
  sent_clocks_ = sent_starts_ = sent_stops_ = 0;
  linn_running_ = stop_pending_ = false;
  page_ = 0;
  for (uint8_t i = 0; i < 5; ++i) cursor_[i] = 0;
  editing_ = false;
  stage_ = 0;
  panic_until_ms_ = 0;
  RequestReset();
  ForceScaling();
}

FLASHMEM void AppLinnStrument::Start() {
  ForceScaling();
  RequestReset();
}

FLASHMEM void AppLinnStrument::Resume() {
  if (!suspended_) return;   // handback while running: keep notes and engine
  suspended_ = false;
  ForceScaling();
  // Stale messages from before the suspend must not replay. Producer is Loop()
  // (this thread), so masking is enough against the ISR consumer. What is
  // still sitting in the USB buffers is flushed by the next Loop() pass.
  __disable_irq();
  rx_.r = rx_.w;
  // Clocks owed from before the suspend are stale too. The ISR's follower is
  // reset by release_ before it can count anything new.
  sent_clocks_ = from_buchla_.ClocksDue();
  sent_stops_ = from_buchla_.StopsDue();
  sent_starts_ = from_buchla_.StartsDue();
  __enable_irq();
  stop_pending_ = linn_running_;
  discard_stale_ = true;
  RequestRelease();
}

// The menu exit turns the app ISR off BEFORE this arrives (OC_apps.cpp), so a
// flag for Controller() would never be acted on and a held gate would stay
// high. Act here, with interrupts masked (some callers still have the ISR
// on): drop every voice, zero the frame and push it to the DACs at once.
FLASHMEM void AppLinnStrument::Suspend() {
  // A run in progress is abandoned: its output and the counter go back.
  if (tune_.active()) { tune_.Close(); ForceScaling(); }
  tune_running_ = tune_busy_ = false;
  suspended_ = true;
  __disable_irq();
  engine_.ReleaseVoices();
  from_linn_.Reset();
  from_buchla_.Reset();
  OC::IOFrame *f = frame_;
  if (f) {
    const int32_t zero[linn::kOutputs] = {};
    WriteOutputs(f, zero);
    OC::IO::Write(f, &io_settings_);
  }
  silence_ = true;
  __enable_irq();
}

// The frame's output slots are indexed by DAC channel, which a flipped panel
// remaps (OC_DAC.cpp); the same mapping HS::IOFrame::Send uses.
void AppLinnStrument::WriteOutputs(OC::IOFrame *f, const int32_t v[linn::kOutputs]) {
  const DAC_CHANNEL chan[DAC_CHANNEL_COUNT] = {
    DAC_CHANNEL_A, DAC_CHANNEL_B, DAC_CHANNEL_C, DAC_CHANNEL_D,
    DAC_CHANNEL_E, DAC_CHANNEL_F, DAC_CHANNEL_G, DAC_CHANNEL_H,
  };
  for (uint8_t ch = 0; ch < linn::kOutputs; ++ch)
    f->outputs.set_pitch_value(chan[ch], v[ch]);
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

void AppLinnStrument::Process(OC::IOFrame *ioframe) {
  frame_ = ioframe;
  Controller();
}

void AppLinnStrument::Controller() {
  OC::IOFrame *f = frame_;
  if (!f) return;
  const uint32_t now = OC::CORE::ticks;

  if (reset_engine_) {
    reset_engine_ = false;
    engine_.Reset(settings_);
  }
  if (release_) {
    release_ = false;
    engine_.ReleaseVoices();
    from_linn_.Reset();
    from_buchla_.Reset();
  }
  if (bend_changed_) {
    bend_changed_ = false;
    engine_.SetBendDefault(settings_.bend_default);
  }
  if (silence_) {
    silence_ = false;
    engine_.AllNotesOff();
    const int32_t zero[linn::kOutputs] = {};
    WriteOutputs(f, zero);
    return;   // outputs are low this tick; normal service resumes next tick
  }

  if (clock_.tr_div != last_div_) {
    last_div_ = clock_.tr_div;
    from_buchla_.SetDiv(clock_.tr_div);
  }
  if (clock_.linn_div != last_linn_div_) {
    last_linn_div_ = clock_.linn_div;
    from_linn_.SetDiv(clock_.linn_div);
  }

  DrainRx(now);

  // Pitch goes to the CV outputs only (Oren 2026-12-04). The app sends
  // nothing on the 200e bus: cut bus frames scramble a 259e's preset bank
  // (docs/bench-evidence/259e-byte4-fault.md) until its firmware is fixed.
  engine_.TakeBusNoteChange();

  // Leaving From Buchla mid-run: go idle so the next run starts with a Start
  // (Loop() sends the Stop for the run that was cut off).
  const bool buchla = clock_.mode == linn::CLOCK_FROM_BUCHLA;
  if (was_buchla_ && !buchla) from_buchla_.Reset();
  was_buchla_ = buchla;
  // The TR jack itself, not Quadrants' trigger map / clock manager view of it.
  if (buchla && (f->digital_inputs.triggered() & DIGITAL_INPUT_MASK(clock_.tr_in)))
    from_buchla_.OnPulse(now);
  from_buchla_.Tick(now);

  const bool from_linn = clock_.mode == linn::CLOCK_FROM_LINN;
  int32_t v[linn::kOutputs];
  for (uint8_t ch = 0; ch < linn::kOutputs; ++ch) {
    if (from_linn && ch == clock_.clock_out) v[ch] = from_linn_.Pulse(now) ? linn::kLevelMax : 0;
    else if (from_linn && ch == clock_.run_out) v[ch] = from_linn_.Run() ? linn::kLevelMax : 0;
    else v[ch] = engine_.Value(settings_, ch, now);
  }
  WriteOutputs(f, v);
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
      // Other channels never reach the ring or the engine (MPE zones on one
      // stream, a stray MCM); also keeps them from filling the ring.
      if (!linn::ChannelAccepts(settings_.channel, status)) continue;
    }
    __disable_irq();
    rx_.push(status, device.getData1(), device.getData2());
    __enable_irq();
  }
}

// Whatever a port buffered while the app was away (notes, clocks) is history.
template <typename Dev>
void AppLinnStrument::DiscardMidiIn(Dev &device) {
  for (int n = 0; n < LinnAppNS::kStaleDiscard && device.read(); ++n) {}
}

// A controller that goes away cannot send its note-offs: silence on the drop.
// Host ports: the device record goes when it is unplugged. Device port:
// usb_configuration -- note the Teensy 4 core only ever sets it, so this edge
// fires only if a host deconfigures us; a pulled cable is not seen here.
void AppLinnStrument::WatchConnections() {
  bool drop = false;
  for (uint8_t i = 0; i < 2; ++i) {
    const bool up = usbHostMIDI[i].idVendor() != 0;
    if (host_up_[i] && !up) drop = true;
    host_up_[i] = up;
  }
  const bool dev = usb_configuration != 0;
  if (dev_up_ && !dev) drop = true;
  dev_up_ = dev;
  if (drop) RequestRelease();
}

// MIDI clock out goes to the USB ports only (the LinnStrument is on one of
// them), never DIN or the preset bus, and honors Captain MIDI's clock-tx
// routing per port.
void AppLinnStrument::SendRealtime(uint8_t type) {
  if (~midi_clktx_disable & mMaskUSBDev)   usbMIDI.sendRealTime(type);
  if (~midi_clktx_disable & mMaskUSBHost)  usbHostMIDI[0].sendRealTime(type);
  if (~midi_clktx_disable & mMaskUSBHost2) usbHostMIDI[1].sendRealTime(type);
}

// Send what ClockFromBuchla has made due since last pass. The due counters are
// written in the ISR and read here, all three in one masked snapshot (clocks
// and stops read before starts, so a Start is never seen without the clock
// the ISR counted with it); this loop only ever sends.
void AppLinnStrument::PumpClockOut() {
  __disable_irq();
  const uint32_t clocks = from_buchla_.ClocksDue();
  const uint32_t stops = from_buchla_.StopsDue();
  const uint32_t starts = from_buchla_.StartsDue();
  __enable_irq();

  if (stop_pending_ || clock_.mode != linn::CLOCK_FROM_BUCHLA) {
    // Not our job right now (or a resume): a Linn we started is told to stop,
    // and the counts stay level so a later switch-on sends only new events.
    if (linn_running_) { SendRealtime(0xFC); linn_running_ = false; }
    stop_pending_ = false;
    if (clock_.mode != linn::CLOCK_FROM_BUCHLA) {
      sent_starts_ = starts; sent_clocks_ = clocks; sent_stops_ = stops;
      return;
    }
  }

  // A long stall must not end in a burst of stale clocks.
  sent_clocks_ = linn::ClampBacklog(sent_clocks_, clocks, LinnAppNS::kMaxClockBacklog);

  uint8_t budget = LinnAppNS::kSendPerPass;
  while (sent_starts_ != starts && budget) {
    SendRealtime(0xFA); ++sent_starts_; --budget; linn_running_ = true;
  }
  while (sent_clocks_ != clocks && budget) {
    SendRealtime(0xF8); ++sent_clocks_; --budget;
  }
  if (sent_clocks_ == clocks) {
    while (sent_stops_ != stops && budget) {
      SendRealtime(0xFC); ++sent_stops_; --budget; linn_running_ = false;
    }
  }
}

FLASHMEM void AppLinnStrument::Loop() {
  WatchConnections();
  if (discard_stale_) {
    discard_stale_ = false;
    DiscardMidiIn(usbMIDI);
    DiscardMidiIn(usbHostMIDI[0]);
    DiscardMidiIn(usbHostMIDI[1]);
    DiscardMidiIn(MIDI1);
  }
  PumpMidiIn(usbMIDI);
  PumpMidiIn(usbHostMIDI[0]);
  PumpMidiIn(usbHostMIDI[1]);
  PumpMidiIn(MIDI1);
  PumpClockOut();
  if (tune_.active()) {
    tune_.Loop(millis());
    // A run that ends (stored or not) may have changed the table.
    if (tune_running_ && !tune_.running()) ForceScaling();
    tune_running_ = tune_.running();
  }
}

FLASHMEM void AppLinnStrument::HandleAppEvent(OC::AppEvent event) {
  // A held voice must not outlive the app that was listening for its release.
  // The screensaver is not a suspend: a held drone survives it.
  if (event == OC::APP_EVENT_SUSPEND) Suspend();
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
  sb.Write<uint8_t>((uint8_t)(LinnAppNS::kLinnDivTag | clock_.linn_div));
  // The slot that used to hold pitch_bus (ignored on restore, always 0): now the
  // MIDI channel, same size. An old save's 0xE0-tagged byte fails the 0xA0 test.
  sb.Write<uint8_t>(linn::EncodeChannel(settings_.channel));
  sb.Write<uint8_t>((uint8_t)(LinnAppNS::kSlideTag |
      (settings_.slide_range == 12 ? 0 : settings_.slide_range == 48 ? 2 : 1)));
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
  // linn_div came later. A 73-byte save has none, and an old save padded to
  // an even chunk has an uninitialized byte here: only a tagged value counts.
  uint8_t ldiv = 2;
  if (sb.available()) {
    const uint8_t b = sb.Read<uint8_t>();
    if ((b & 0xF0) == LinnAppNS::kLinnDivTag && (b & 0x0F) <= 2) ldiv = b & 0x0F;
  }
  // Bus settings came later still: 73/74-byte saves have none, and a padding
  // byte fails the tag test.
  if (sb.available()) {
    const uint8_t b = sb.Read<uint8_t>();   // pitch_bus (ignored) or channel
    s.channel = linn::DecodeChannel(b);
  }
  if (sb.available()) {
    const uint8_t b = sb.Read<uint8_t>();
    if ((b & 0xF0) == LinnAppNS::kSlideTag && (b & 0x0F) <= 2)
      s.slide_range = (b & 0x0F) == 0 ? 12 : (b & 0x0F) == 2 ? 48 : 24;
  }
  linn::MigrateLegacy(s);   // the retired Slide loads as Pitch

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
  c.linn_div = ldiv;

  settings_ = s;
  suspended_ = true;   // new settings: the next Resume must apply them in full
  clock_ = c;   // the ISR picks up a changed tr_div / linn_div itself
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
// Index 10 is the retired Slide (loads as Pitch; the editor skips it).
static const char* const fn_codes[linn::FN_COUNT] = {
  "OFF", "PIT", "BND", "GAT", "PLS", "PRS", "Y", "VEL", "RLV", "FAD", "---", "NOT"
};
static const char* const fn_names[linn::FN_COUNT] = {
  "Off", "Pitch", "Bend", "Gate", "Pulse", "Pressure", "Slide Y",
  "Velocity", "Release vel", "Fader", "---", "Note"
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
    case 2: return 6;
    case 3: return clock_.mode == linn::CLOCK_OFF ? 1
                 : clock_.mode == linn::CLOCK_FROM_LINN ? 4 : 3;
    default: return 0;
  }
}

// Clock page row -> 0 Mode, 1 Clock out, 2 Run out, 3 TR in, 4 TR div,
// 5 Clock div (From Linn: MIDI clocks per pulse on the clock output).
FLASHMEM uint8_t AppLinnStrument::ClockRowKind(uint8_t row) const {
  if (row == 0) return 0;
  if (clock_.mode == linn::CLOCK_FROM_LINN) return row == 1 ? 1 : row == 2 ? 2 : 5;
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
    int32_t v, span = linn::kLevelMax;   // levels fill the bar at 10 V
    if (from_linn && o == clock_.clock_out) {
      snprintf(lab, sizeof lab, "CLK");
      v = from_linn_.Pulse(now) ? linn::kLevelMax : 0;
    } else if (from_linn && o == clock_.run_out) {
      snprintf(lab, sizeof lab, "RUN");
      v = from_linn_.Run() ? linn::kLevelMax : 0;
    } else {
      const linn::Assign a = settings_.layout[settings_.mode][o];
      const uint8_t fn = a.fn < linn::FN_COUNT ? a.fn : (uint8_t)linn::FN_OFF;
      const bool digit = fn == linn::FN_FADER ||
          (LinnAppNS::voice_fn(fn) && engine_.VoiceCount(settings_) > 1);
      if (digit) snprintf(lab, sizeof lab, "%-3s%d", LinnAppNS::fn_codes[fn], a.arg + 1);
      else snprintf(lab, sizeof lab, "%s", LinnAppNS::fn_codes[fn]);
      v = engine_.Value(settings_, o, now);
      if (linn::TunedFnUsesCorrection(fn)) span = linn::kFullScale;   // pitch: 12 V
    }
    char l[2] = {(char)('A' + o), 0};
    graphics.setPrintPos(x0, y);
    graphics.print(l);
    graphics.setPrintPos(x0 + 8, y);
    graphics.print(lab);
    graphics.drawFrame(x0 + 34, y + 1, 26, 6);
    v = LinnAppNS::clampi(v, 0, span);
    const int w = (int)((v * 24 + span / 2) / span);
    if (w) graphics.drawRect(x0 + 35, y + 2, w, 4);
  }
  snprintf(b, sizeof b, "BEND %d", (int)settings_.bend_default);
  Footer(b);
}

// Output o's tune state: 0 when its Tune table is not applied, '*' applied,
// '!' applied but made at the other scale than the app's Pitch scale. Marked
// only where ForceScaling turns the correction on (tuned, Pitch/Note/Bend in
// this mode, not taken by the clock bridge): a gate output on a tuned channel
// is uncorrected and gets no mark. Indexed by the physical DAC channel, as the
// tables are (OscTuneScreen.cpp).
FLASHMEM uint8_t AppLinnStrument::TuneMark(uint8_t o) const {
  const int phys = CalRoutinePorts::PanelOutPhys(o);
  const bool tuned = OC::global_settings.autotune_calibration_data.channels[phys].is_valid();
  if (!linn::UsesTuneCorrection(settings_, o, tuned) || Overridden(o)) return 0;
  const uint8_t at = OC::autotune_scale[phys];
  const uint8_t want = (uint8_t)(settings_.scale_1v2 ? OscTune::Scale::V1_2 : OscTune::Scale::V1);
  return (at != 0 && at != want) ? '!' : '*';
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
    const char l[3] = {(char)('A' + o), (char)TuneMark((uint8_t)o), 0};
    graphics.setPrintPos(2, y);
    graphics.print(l);
    bool is_clock = false;
    const bool ov = Overridden(o, &is_clock);
    graphics.setPrintPos(18, y);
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
      if (!editing_) graphics.invertRect(1, y - 1, 14, 9);
      else if (stage_ == 0) graphics.invertRect(17, y - 1, 74, 9);
      else graphics.invertRect(99, y - 1, 20, 9);
    }
  }
  (void)vc;
  const char *r = Overridden(sel) ? nullptr : "R EDIT";
  if (editing_) r = (stage_ == 0 && ArgEditable(sel)) ? "R ARG" : "R DONE";
  if (TuneMark((uint8_t)sel) == '!') {
    // The focused output's table was made at the other scale. The note takes
    // the footer's left side (A still panics); the press promise stays. Kept
    // to 14 characters so it clears "R EDIT"/"R DONE" at x = 90.
    const bool at_1v2 = OC::autotune_scale[CalRoutinePorts::PanelOutPhys(sel)] ==
                        (uint8_t)OscTune::Scale::V1_2;
    graphics.setPrintPos(2, 55);
    graphics.print(at_1v2 ? "tuned 1.2V/oct" : "tuned 1V/oct");
    if (r) PrintR(126, 55, r);
    return;
  }
  Footer(r);
}

FLASHMEM void AppLinnStrument::DrawSettings() const {
  Chrome("SETTINGS", nullptr);
  char b[20];
  // Six rows, five visible: the window scrolls down by one when focus reaches
  // the last. The last row is an action: R opens the Tune screen.
  const int first = cursor_[2] >= 5 ? 1 : 0;
  for (int i = 0; i < 5; ++i) {
    const int r = first + i;
    const int y = 13 + 8 * i;
    if (r == 5) {
      const char *t = tune_busy_ ? "Tune: counter busy" : "Tune output...";
      graphics.setPrintPos(2, y);
      graphics.print(t);
      if (r == cursor_[2]) graphics.invertRect(1, y - 1, 6 * (int)strlen(t) + 2, 9);
      continue;
    }
    static const char* const labels[5] = {"Mode", "Pitch scale", "Base note", "Bend range", "MIDI channel"};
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
      case 3: snprintf(b, sizeof b, "%d semi", (int)settings_.bend_default); break;
      default:
        if (settings_.channel == 0) snprintf(b, sizeof b, "All");
        else snprintf(b, sizeof b, "%d", (int)settings_.channel);
        break;
    }
    graphics.setPrintPos(72, y);
    graphics.print(b);
    if (r == cursor_[2]) {
      if (editing_) graphics.invertRect(71, y - 1, 56, 9);
      else graphics.invertRect(1, y - 1, 70, 9);
    }
  }
  Footer(editing_ ? "R DONE" : cursor_[2] == 5 ? (tune_busy_ ? nullptr : "R TUNE") : "R EDIT");
}

FLASHMEM void AppLinnStrument::DrawClock() const {
  Chrome("CLOCK", nullptr);
  const uint8_t rows = RowCount();
  char b[20];
  for (uint8_t r = 0; r < rows; ++r) {
    const int y = 13 + 8 * r;
    static const char* const labels[6] = {"Mode", "Clock out", "Run out", "TR in", "TR div", "Clock div"};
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
        const uint8_t div = kind == 5 ? clock_.linn_div : clock_.tr_div;
        snprintf(b, sizeof b, "%s", d[div < 3 ? div : 2]);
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
  static const char* const lines[5] = {
    "iPad app: route", "Virtual LinnStrument", "-> Xenomorpher", "(MidiFire/AUM)",
    "A note+bend, H bend"
  };
  for (uint8_t i = 0; i < 5; ++i) {
    graphics.setPrintPos(2, 13 + 8 * i);
    graphics.print(lines[i]);
  }
  Footer(nullptr);
}

FLASHMEM void AppLinnStrument::DrawMenu() const {
  if (tune_.active()) { tune_.Draw(); return; }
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
  RequestRelease();
  panic_until_ms_ = millis() + LinnAppNS::kPanicShowMs;
}

// Output A, at the app's own Pitch scale. Refused while the Scope app holds
// the frequency counter: the row says so until the next turn.
FLASHMEM void AppLinnStrument::OpenTune() {
  tune_busy_ = !tune_.Open(0, settings_.scale_1v2 ? OscTune::Scale::V1_2 : OscTune::Scale::V1);
  tune_running_ = false;
}

FLASHMEM void AppLinnStrument::HandleButtonEvent(const UI::Event &event) {
  if (tune_.active()) {
    // A still panics (the screen ignores it); the rest is the screen's.
    if (event.type == UI::EVENT_BUTTON_PRESS && event.control == OC::CONTROL_BUTTON_UP) Panic();
    tune_.HandleButton(event);
    // A Clear, a stop or L BACK may have changed or dropped a table.
    ForceScaling();
    tune_running_ = tune_.running();
    return;
  }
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
    case 2:
      if (cursor_[2] == 5) OpenTune();
      else editing_ = !editing_;
      break;
    case 3: editing_ = !editing_; break;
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
        int f = clampi((int)a.fn + dir, 0, linn::FN_COUNT - 1);
        if (f == linn::kFnLegacySlide) f += dir > 0 ? 1 : -1;   // never offer it
        a.fn = (uint8_t)f;
      }
      const uint8_t lim = ArgLimit(a.fn);
      if (a.arg >= lim) a.arg = lim - 1;
      ForceScaling();   // a Pitch output may have become a Gate, or back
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
      case 3: {
        const int b = clampi((int)settings_.bend_default + dir, 1, 96);
        // Channels whose range the controller sent (RPN 0 / MCM) keep it.
        if (b != (int)settings_.bend_default) { settings_.bend_default = (uint8_t)b; bend_changed_ = true; }
        break;
      }
      case 4: {
        const int c = clampi((int)settings_.channel + dir, 0, 16);
        if (c != (int)settings_.channel) SetChannel((uint8_t)c);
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
      case 4: clock_.tr_div = (uint8_t)clampi((int)clock_.tr_div + dir, 0, 2); break;
      default: clock_.linn_div = (uint8_t)clampi((int)clock_.linn_div + dir, 0, 2); break;
    }
    SnapOutputsCursor();
    ForceScaling();   // the clock bridge takes or frees outputs
  }
}

FLASHMEM void AppLinnStrument::HandleEncoderEvent(const UI::Event &event) {
  if (tune_.active()) { tune_.HandleEncoder(event); return; }
  tune_busy_ = false;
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
