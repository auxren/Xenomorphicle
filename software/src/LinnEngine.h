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

constexpr int32_t kFullScale = 15360;
constexpr uint8_t kMaxHeld = 16;
constexpr uint8_t kMaxVoices = 4;
constexpr uint8_t kOutputs = 8;

struct Held { uint8_t ch; uint8_t note; uint8_t vel; uint32_t order; };

struct ChanState {
  int16_t bend;            // -8192..8191
  uint8_t pressure;
  uint8_t y;               // CC74
  uint8_t range;           // bend range in semitones
  uint8_t rpn_msb, rpn_lsb;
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
      case 0xD0: chan_[ch].pressure = d1 & 0x7F; break;
      case 0xE0:
        chan_[ch].bend = (int16_t)((((int)(d2 & 0x7F)) << 7 | (d1 & 0x7F)) - 8192);
        break;
      default: break;
    }
  }

  uint8_t HeldCount() const { return held_count_; }
  const Held& HeldAt(uint8_t i) const { return held_[i]; }
  const ChanState& Chan(uint8_t ch) const { return chan_[ch & 0x0F]; }
  uint8_t LastReleaseVel() const { return release_vel_; }
  uint8_t Fader(uint8_t i) const { return fader_[i & 7]; }
  uint32_t NoteOnCount() const { return note_ons_; }
  void SetDefaultRange(uint8_t semis) {
    default_range_ = semis;
    for (uint8_t c = 0; c < 16; ++c) chan_[c].range = semis;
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
      case 101: c.rpn_msb = val; break;
      case 100: c.rpn_lsb = val; break;
      case 6:
        if (c.rpn_msb == 0 && c.rpn_lsb == 0) {
          c.range = val;
        } else if (c.rpn_msb == 0 && c.rpn_lsb == 6 && ch == 0) {
          // MPE Configuration Message: the zone is (re)defined, so every
          // member channel goes back to the MPE default of 48.
          for (uint8_t m = 1; m < 16; ++m) chan_[m].range = 48;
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

}  // namespace linn
