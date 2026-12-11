#pragma once
// LinnStrument voice and expression tracker.
//
// Pure, allocation-free and header-only (no Arduino includes) so it is
// host-tested (test/test_linn_engine.cpp) and safe to run from an ISR. It
// follows an MPE stream: which notes are held on which channel, plus each
// channel's pitch bend, pressure, slide (CC74) and bend range, and the eight
// fader CCs (1-8). Turning that into CV/gate is somebody else's job.
//
// Channel numbers are 0-15. Status bytes are full MIDI status bytes
// (0x91 = note-on, channel index 1).

#include <stdint.h>

namespace linn {

// Output values are o_C pitch units: 128 a semitone, 1536 an octave. The
// Xenomorpher's pitch path is natively 1.2 V/oct (its calibration points are
// 1.2 V apart, CalRoutineMath.h), so 1536 units reach the jack as 1.2 V and
// kFullScale (10 octaves) is 12 V, the pitch range. Gate, pulse, clock and the
// 7-bit expression outputs (pressure, Y, velocity, faders) stop at kLevelMax,
// 10 V, the usual Buchla control level.
constexpr int32_t kFullScale = 15360;
constexpr int32_t kLevelMax = kFullScale * 10 / 12;   // 12800 = 10 V
constexpr uint8_t kMaxHeld = 16;
constexpr uint8_t kMaxVoices = 4;
constexpr uint8_t kOutputs = 8;

// pat: this note's polyphonic aftertouch (0xA0), used instead of the channel's
// pressure once the note has received one (LinnStrument One Channel mode).
struct Held { uint8_t ch; uint8_t note; uint8_t vel; uint32_t order;
              uint8_t pat; bool has_pat; };

struct ChanState {
  int16_t bend;            // -8192..8191
  uint8_t pressure;
  uint8_t y;               // CC74
  uint8_t range;           // bend range in semitones
  uint8_t rpn_msb, rpn_lsb;
  bool range_rx;           // range came from RPN 0 / MCM, not the default
};

class Tracker {
 public:
  void Reset(uint8_t default_range) {
    default_range_ = default_range;
    held_count_ = 0;
    order_ = 0;
    note_ons_ = 0;
    release_vel_ = 0;
    for (uint8_t i = 0; i < 8; ++i) fader_[i] = 0;
    for (uint8_t c = 0; c < 16; ++c) {
      chan_[c].bend = 0;
      chan_[c].pressure = 0;
      chan_[c].y = 0;
      chan_[c].range = default_range;
      chan_[c].range_rx = false;
      chan_[c].rpn_msb = 127;   // RPN null
      chan_[c].rpn_lsb = 127;
    }
  }

  void OnMessage(uint8_t status, uint8_t d1, uint8_t d2) {
    const uint8_t ch = status & 0x0F;
    switch (status & 0xF0) {
      case 0x80: NoteOff(ch, d1, d2); break;
      case 0x90:
        if (d2 == 0) NoteOff(ch, d1, 0); else NoteOn(ch, d1, d2);
        break;
      case 0xB0: Control(ch, d1, d2); break;
      case 0xA0: PolyPressure(ch, d1, d2); break;
      case 0xD0: chan_[ch].pressure = d1 & 0x7F; break;
      case 0xE0:
        chan_[ch].bend = (int16_t)((((int)(d2 & 0x7F)) << 7 | (d1 & 0x7F)) - 8192);
        break;
      default: break;
    }
  }

  // CC123 / CC120 on a channel, or a panic: gates drop, bend etc. stay.
  void ReleaseChannel(uint8_t ch) {
    uint8_t w = 0;
    for (uint8_t i = 0; i < held_count_; ++i)
      if (held_[i].ch != ch) held_[w++] = held_[i];
    held_count_ = w;
  }
  void ReleaseAll() { held_count_ = 0; }

  // A held note's pressure: its poly aftertouch if it has had one, else
  // its channel's pressure.
  uint8_t Pressure(uint8_t ch, uint8_t note) const {
    for (uint8_t i = 0; i < held_count_; ++i)
      if (held_[i].ch == ch && held_[i].note == note && held_[i].has_pat)
        return held_[i].pat;
    return chan_[ch & 0x0F].pressure;
  }

  uint8_t HeldCount() const { return held_count_; }
  const Held& HeldAt(uint8_t i) const { return held_[i]; }
  const ChanState& Chan(uint8_t ch) const { return chan_[ch & 0x0F]; }
  uint8_t LastReleaseVel() const { return release_vel_; }
  uint8_t Fader(uint8_t i) const { return fader_[i & 7]; }
  uint32_t NoteOnCount() const { return note_ons_; }
  // The manual fallback: a channel whose range the controller sent (RPN 0
  // or an MCM) keeps it.
  void SetDefaultRange(uint8_t semis) {
    default_range_ = semis;
    for (uint8_t c = 0; c < 16; ++c)
      if (!chan_[c].range_rx) chan_[c].range = semis;
  }

 private:
  void Remove(uint8_t ch, uint8_t note) {
    for (uint8_t i = 0; i < held_count_; ++i) {
      if (held_[i].ch == ch && held_[i].note == note) {
        for (uint8_t j = i; j + 1 < held_count_; ++j) held_[j] = held_[j + 1];
        --held_count_;
        return;
      }
    }
  }

  void NoteOn(uint8_t ch, uint8_t note, uint8_t vel) {
    Remove(ch, note);   // a retrigger replaces, never duplicates
    ++note_ons_;
    if (held_count_ >= kMaxHeld) return;   // full: the newest is dropped
    Held& h = held_[held_count_++];
    h.ch = ch; h.note = note; h.vel = vel; h.order = order_++;
    h.pat = 0; h.has_pat = false;
  }

  void PolyPressure(uint8_t ch, uint8_t note, uint8_t val) {
    for (uint8_t i = 0; i < held_count_; ++i)
      if (held_[i].ch == ch && held_[i].note == note) {
        held_[i].pat = val & 0x7F; held_[i].has_pat = true;
        return;
      }
  }

  void NoteOff(uint8_t ch, uint8_t note, uint8_t vel) {
    uint8_t before = held_count_;
    Remove(ch, note);
    if (held_count_ != before) release_vel_ = vel;
  }

  void Control(uint8_t ch, uint8_t cc, uint8_t val) {
    ChanState& c = chan_[ch];
    // CC6 is both fader 6 and RPN data entry: it is data entry only while an
    // RPN is selected (CC101/100 not both 127), otherwise it is the fader.
    const bool rpn_sel = !(c.rpn_msb == 127 && c.rpn_lsb == 127);
    if (cc >= 1 && cc <= 8 && !(cc == 6 && rpn_sel)) { fader_[cc - 1] = val; return; }
    switch (cc) {
      case 74: c.y = val; break;
      case 120: case 123: ReleaseChannel(ch); break;
      case 101: c.rpn_msb = val; break;
      case 100: c.rpn_lsb = val; break;
      case 6:
        if (c.rpn_msb == 0 && c.rpn_lsb == 0) {
          c.range = val;
          c.range_rx = true;
        } else if (c.rpn_msb == 0 && c.rpn_lsb == 6 && ch == 0) {
          // MPE Configuration Message: the zone is (re)defined, so every
          // member channel goes back to the MPE default of 48.
          for (uint8_t m = 1; m < 16; ++m) {
            chan_[m].range = 48;
            chan_[m].range_rx = true;
          }
        }
        break;
      default: break;
    }
  }

  Held held_[kMaxHeld] = {};
  ChanState chan_[16] = {};
  uint8_t fader_[8] = {};
  uint8_t held_count_ = 0;
  uint8_t release_vel_ = 0;
  uint8_t default_range_ = 48;
  uint32_t order_ = 0;
  uint32_t note_ons_ = 0;
};

// ---------------------------------------------------------------------------
// Modes, layouts and output values

constexpr uint32_t kPulseTicks = 167;   // 10 ms at 16.667 kHz
constexpr uint32_t kRetrigTicks = 33;   // 2 ms

enum Mode : uint8_t { MODE_MONO, MODE_POLY4, MODE_POLY2X, MODE_FADERS, MODE_COUNT };
// Pitch is the note plus that note's own bend, summed into one CV, like every
// MPE MIDI-to-CV converter (Oren 2026-12-04, after a note-only trial made
// slides unplayable). Note (pitch without bend) and Bend are extra functions
// any output can carry. The numbers are stored in presets: 2 is Bend (the
// Mono default on H), 10 was the bus-era Slide and loads as Pitch, and Note is
// 11 so a stored Note is never mistaken for the old Slide.
enum Fn : uint8_t {
  FN_OFF, FN_PITCH, FN_BEND, FN_GATE, FN_PULSE, FN_PRESSURE, FN_Y,
  FN_VELOCITY, FN_RELEASE_VEL, FN_FADER, FN_RESERVED_10, FN_NOTE, FN_COUNT
};
constexpr uint8_t kFnLegacySlide = FN_RESERVED_10;

struct Assign { uint8_t fn; uint8_t arg; };

inline void DefaultLayout(Mode m, Assign out[kOutputs]) {
  for (uint8_t i = 0; i < kOutputs; ++i) out[i] = Assign{FN_OFF, 0};
  switch (m) {
    case MODE_MONO: {
      static const uint8_t f[kOutputs] = {FN_PITCH, FN_GATE, FN_PRESSURE, FN_Y,
          FN_VELOCITY, FN_RELEASE_VEL, FN_PULSE, FN_BEND};
      for (uint8_t i = 0; i < kOutputs; ++i) out[i] = Assign{f[i], 0};
      break;
    }
    case MODE_POLY4:
      for (uint8_t v = 0; v < 4; ++v) {
        out[v * 2] = Assign{FN_PITCH, v};
        out[v * 2 + 1] = Assign{FN_GATE, v};
      }
      break;
    case MODE_POLY2X:
      for (uint8_t v = 0; v < 2; ++v) {
        out[v * 4] = Assign{FN_PITCH, v};
        out[v * 4 + 1] = Assign{FN_GATE, v};
        out[v * 4 + 2] = Assign{FN_PRESSURE, v};
        out[v * 4 + 3] = Assign{FN_Y, v};
      }
      break;
    case MODE_FADERS:
      for (uint8_t i = 0; i < kOutputs; ++i) out[i] = Assign{FN_FADER, i};
      break;
    default: break;
  }
}

struct Settings {
  Mode mode = MODE_MONO;
  Assign layout[MODE_COUNT][kOutputs] = {};
  uint8_t base_note = 24;
  bool scale_1v2 = true;
  uint8_t bend_default = 48;
  uint8_t pitch_bus = 0;     // Mono: 0 CV (default), 1 bus A, 2 bus B
  uint8_t slide_range = 24;  // unused since bend left the pitch path; kept so
                             // stored presets keep their size and layout
  uint8_t channel = 0;       // MIDI receive channel: 0 = All, 1-16 = only that one
};

// Storage byte for the channel: tag 0xA0 | (0 = All, 1-16). It sits in the slot
// that used to carry pitch_bus (tag 0xE0), so the saved size is unchanged and an
// old save (or a padding byte) fails the tag test and decodes as All.
constexpr uint8_t kChannelStoreTag = 0xA0;
inline uint8_t EncodeChannel(uint8_t ch) { return (uint8_t)(kChannelStoreTag | (ch <= 16 ? ch : 0)); }
inline uint8_t DecodeChannel(uint8_t b) {
  return ((b & 0xE0) == kChannelStoreTag && (b & 0x1F) <= 16) ? (uint8_t)(b & 0x1F) : 0;
}

// Channel filter, applied where MIDI enters the app (before the engine and the
// Tracker ever see a message). Realtime/system bytes (>= 0xF0) always pass.
inline bool ChannelAccepts(uint8_t channel, uint8_t status) {
  return channel == 0 || status >= 0xF0 || (uint8_t)(status & 0x0F) == (uint8_t)(channel - 1);
}

inline void InitSettings(Settings& s) {
  s.mode = MODE_MONO;
  s.base_note = 24;
  s.scale_1v2 = true;
  s.bend_default = 48;
  s.pitch_bus = 0;
  s.slide_range = 24;
  s.channel = 0;
  for (uint8_t m = 0; m < MODE_COUNT; ++m) DefaultLayout((Mode)m, s.layout[m]);
}

// "Pitch to": picks the Mono bus line (0 = CV). The bus carries the note,
// never bend, and the CV outputs keep their own map.
inline void SetPitchTo(Settings& s, uint8_t bus) {
  s.pitch_bus = bus > 2 ? 0 : bus;
}

// Whether a tuned output uses its oscillator Tune table (the o_C "Auto"
// tuning). The table corrects pitch, so only the pitch-like functions take it:
// on a gate, pressure or fader output it would only bend the level.
inline bool TunedFnUsesCorrection(uint8_t fn) {
  return fn == FN_PITCH || fn == FN_NOTE || fn == FN_BEND;
}

// Output `out` (panel order, 0..7) in the current mode: tuned and pitch-like.
inline bool UsesTuneCorrection(const Settings& s, uint8_t out, bool tuned) {
  if (!tuned || out >= kOutputs || s.mode >= MODE_COUNT) return false;
  return TunedFnUsesCorrection(s.layout[s.mode][out].fn);
}

// Stored layouts from before bend got its own output: the retired Slide
// becomes Pitch. Call after loading, before validating.
inline void MigrateLegacy(Settings& s) {
  for (uint8_t m = 0; m < MODE_COUNT; ++m)
    for (uint8_t o = 0; o < kOutputs; ++o)
      if (s.layout[m][o].fn == kFnLegacySlide) s.layout[m][o].fn = FN_PITCH;
}

class Engine {
 public:
  void Reset(const Settings& s) {
    mode_ = s.mode;
    t_.Reset(s.bend_default);
    nvoices_ = VoiceCount(s);
    seq_ = 0;
    for (uint8_t i = 0; i < kMaxVoices; ++i) v_[i] = Voice();
    mono_has_ = false; mono_ch_ = mono_note_ = mono_vel_ = 0;
    pulse_valid_ = false; pulse_t_ = 0;
    bus_change_ = false;
  }

  uint8_t VoiceCount(const Settings& s) const {
    switch (s.mode) {
      case MODE_MONO: return 1;
      case MODE_POLY4: return 4;
      case MODE_POLY2X: return 2;
      default: return 0;
    }
  }

  void OnMessage(uint8_t status, uint8_t d1, uint8_t d2, uint32_t now) {
    if (mode_ == MODE_FADERS) {
      const uint8_t k = status & 0xF0;
      if (k == 0x80 || k == 0x90) return;    // notes do nothing here
      t_.OnMessage(status, d1, d2);
      return;
    }
    const uint8_t k = status & 0xF0, ch = status & 0x0F;
    const bool on = (k == 0x90 && d2 != 0);
    const bool off = (k == 0x80 || (k == 0x90 && d2 == 0));
    const uint32_t before = t_.NoteOnCount();
    t_.OnMessage(status, d1, d2);
    if (k == 0xB0 && (d1 == 120 || d1 == 123)) {
      for (uint8_t i = 0; i < nvoices_ && mode_ != MODE_MONO; ++i)
        if (v_[i].active && v_[i].ch == ch) Release(v_[i], 0);
    }
    if (mode_ == MODE_MONO) {
      const bool had = mono_has_;
      const uint8_t pch = mono_ch_, pnote = mono_note_;
      MonoRefresh();
      // A new sounding note, a legato return, or the sounding note re-struck.
      if (mono_has_ && ((on && t_.NoteOnCount() != before &&
                         mono_ch_ == ch && mono_note_ == d1) ||
                        !had || mono_ch_ != pch || mono_note_ != pnote))
        bus_change_ = true;
      if (on && t_.NoteOnCount() != before && mono_has_ &&
          mono_ch_ == ch && mono_note_ == d1) {
        pulse_valid_ = true; pulse_t_ = now;
      }
      return;
    }
    if (on) VoiceOn(ch, d1, d2, now);
    else if (off) {
      for (uint8_t i = 0; i < nvoices_; ++i)
        if (v_[i].active && v_[i].ch == ch && v_[i].note == d1) {
          Release(v_[i], d2);
          break;
        }
    }
  }

  uint8_t HeldCount() const { return t_.HeldCount(); }
  const Tracker& Track() const { return t_; }

  // Panic / resume: every note and voice is dropped and forgotten (outputs go
  // to 0 V, not to the last pitch), but what the controller told us about
  // itself -- per-channel bend range from RPN 0 / MCM, controller levels and
  // the faders -- stays. Only a mode change needs Reset().
  void ReleaseVoices() {
    t_.ReleaseAll();
    for (uint8_t i = 0; i < kMaxVoices; ++i) v_[i] = Voice();
    mono_has_ = false; mono_ch_ = mono_note_ = mono_vel_ = 0;
    pulse_valid_ = false; pulse_t_ = 0;
    bus_change_ = false;
  }

  // Mono note for the 200e bus: the sounding note, no bend, no offset.
  // -1 until a note has sounded.
  int16_t BusNote(const Settings&) const {
    if (!mono_has_) return -1;
    return (int16_t)mono_note_;
  }
  // True once after every change of the Mono sounding note.
  bool TakeBusNoteChange() {
    const bool c = bus_change_;
    bus_change_ = false;
    return c;
  }

  // A new manual bend range: applied to every channel the controller has not
  // sent a range for. Nothing else changes.
  void SetBendDefault(uint8_t semis) { t_.SetDefaultRange(semis); }

  void AllNotesOff() {
    t_.ReleaseAll();
    for (uint8_t i = 0; i < kMaxVoices; ++i)
      if (v_[i].active) Release(v_[i], 0);
  }

  bool VoiceGate(uint8_t v) const {
    return v < nvoices_ && mode_ != MODE_MONO && v_[v].active;
  }

  int32_t Value(const Settings& s, uint8_t out, uint32_t now) const {
    if (out >= kOutputs) return 0;
    const Assign a = s.layout[s.mode][out];
    if (a.fn == FN_OFF) return 0;
    if (a.fn == FN_FADER) return Scale7(t_.Fader(a.arg));
    if (a.fn >= FN_COUNT) return 0;
    if (a.arg >= VoiceCount(s)) return 0;
    View w;
    if (s.mode == MODE_MONO) {
      w.valid = mono_has_; w.gate = t_.HeldCount() > 0;
      w.ch = mono_ch_; w.note = mono_note_; w.vel = mono_vel_;
      w.relvel = t_.LastReleaseVel();
      w.pulse = pulse_valid_ && (uint32_t)(now - pulse_t_) < kPulseTicks;
    } else {
      const Voice& v = v_[a.arg];
      w.valid = v.used; w.gate = v.active &&
          !(v.retrig && (uint32_t)(now - v.retrig_t) < kRetrigTicks);
      w.ch = v.ch; w.note = v.note; w.vel = v.vel; w.relvel = v.relvel;
      w.pulse = v.used && (uint32_t)(now - v.start_t) < kPulseTicks;
    }
    switch (a.fn) {
      case FN_PITCH: return w.valid ? Pitch(s, w, true) : 0;
      case FN_NOTE: return w.valid ? Pitch(s, w, false) : 0;
      case FN_BEND: return Bend(s, w);
      case FN_GATE: return w.gate ? kLevelMax : 0;
      case FN_PULSE: return w.pulse ? kLevelMax : 0;
      case FN_PRESSURE: return w.valid ? Scale7(t_.Pressure(w.ch, w.note)) : 0;
      case FN_Y: return w.valid ? Scale7(t_.Chan(w.ch).y) : 0;
      case FN_VELOCITY: return w.valid ? Scale7(w.vel) : 0;
      case FN_RELEASE_VEL: return Scale7(w.relvel);
      default: return 0;
    }
  }

 private:
  struct Voice {
    bool active = false, used = false, retrig = false;
    uint8_t ch = 0, note = 0, vel = 0, relvel = 0;
    uint32_t start_seq = 0, rel_seq = 0, start_t = 0, retrig_t = 0;
  };
  struct View {
    bool valid = false, gate = false, pulse = false;
    uint8_t ch = 0, note = 0, vel = 0, relvel = 0;
  };

  static int32_t Scale7(uint8_t v) { return (int32_t)v * kLevelMax / 127; }

  int32_t Pitch(const Settings& s, const View& w, bool bend) const {
    int32_t p = ((int32_t)w.note - (int32_t)s.base_note) * 128;
    if (bend) {
      const ChanState& c = t_.Chan(w.ch);
      p += (int32_t)c.bend * c.range / 64;    // bend * range * 128 / 8192
    }
    if (!s.scale_1v2) p = p * 5 / 6;   // 1.2 V/oct is native; 1 V/oct is 5/6 of it
    if (p < 0) p = 0;
    if (p > kFullScale) p = kFullScale;
    return p;
  }

  // The voice's channel bend, on its own output: rests at mid-scale (6 V)
  // and moves at the pitch scale, so patched into a pitch input it bends in
  // tune (+-48 semitones fit 0..12 V at both scales). No note: mid-scale.
  int32_t Bend(const Settings& s, const View& w) const {
    int32_t b = 0;
    if (w.valid) {
      const ChanState& c = t_.Chan(w.ch);
      b = (int32_t)c.bend * c.range / 64;    // bend * range * 128 / 8192
    }
    if (!s.scale_1v2) b = b * 5 / 6;   // as Pitch()
    int32_t p = kFullScale / 2 + b;
    if (p < 0) p = 0;
    if (p > kFullScale) p = kFullScale;
    return p;
  }

  void MonoRefresh() {
    int best = -1;
    for (uint8_t i = 0; i < t_.HeldCount(); ++i)
      if (best < 0 || t_.HeldAt(i).order > t_.HeldAt(best).order) best = i;
    if (best < 0) return;
    const Held& h = t_.HeldAt(best);
    mono_has_ = true; mono_ch_ = h.ch; mono_note_ = h.note; mono_vel_ = h.vel;
  }

  void Release(Voice& v, uint8_t vel) {
    v.active = false; v.relvel = vel; v.rel_seq = ++seq_;
  }

  void VoiceOn(uint8_t ch, uint8_t note, uint8_t vel, uint32_t now) {
    for (uint8_t i = 0; i < nvoices_; ++i)   // a re-struck note frees its voice
      if (v_[i].active && v_[i].ch == ch && v_[i].note == note) Release(v_[i], 0);
    int pick = -1;
    for (uint8_t i = 0; i < nvoices_; ++i)
      if (!v_[i].active && (pick < 0 || v_[i].rel_seq < v_[pick].rel_seq)) pick = i;
    bool steal = false;
    if (pick < 0) {
      steal = true;
      for (uint8_t i = 0; i < nvoices_; ++i)
        if (pick < 0 || v_[i].start_seq < v_[pick].start_seq) pick = i;
    }
    Voice& v = v_[pick];
    v.active = true; v.used = true;
    v.ch = ch; v.note = note; v.vel = vel; v.relvel = 0;
    v.start_seq = ++seq_; v.start_t = now;
    v.retrig = steal; v.retrig_t = now;
  }

  Tracker t_;
  Voice v_[kMaxVoices];
  Mode mode_ = MODE_MONO;
  uint8_t nvoices_ = 1;
  uint32_t seq_ = 0;
  bool mono_has_ = false, pulse_valid_ = false, bus_change_ = false;
  uint8_t mono_ch_ = 0, mono_note_ = 0, mono_vel_ = 0;
  uint32_t pulse_t_ = 0;
};

}  // namespace linn
