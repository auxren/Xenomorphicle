// Host tests for the LinnStrument app's voice/expression tracker
// (src/LinnEngine.h). Pure and allocation-free, so it runs here unchanged.
#include <cstdio>
#include <cstdint>

#include "../src/LinnEngine.h"

using namespace linn;

static int checks = 0, fails = 0;
#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { fails++; printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
  } while (0)

static void rpn(Tracker& t, uint8_t ch, uint8_t msb, uint8_t lsb, uint8_t val) {
  t.OnMessage(0xB0 | ch, 101, msb);
  t.OnMessage(0xB0 | ch, 100, lsb);
  t.OnMessage(0xB0 | ch, 6, val);
}

static void test_note_on_off_tracks_held() {
  Tracker t; t.Reset(48);
  t.OnMessage(0x91, 60, 100);
  CHECK(t.HeldCount() == 1);
  CHECK(t.HeldAt(0).ch == 1);
  CHECK(t.HeldAt(0).note == 60);
  t.OnMessage(0x81, 60, 0);
  CHECK(t.HeldCount() == 0);
}

static void test_velocity_zero_is_note_off() {
  Tracker t; t.Reset(48);
  t.OnMessage(0x91, 60, 100);
  t.OnMessage(0x91, 60, 0);
  CHECK(t.HeldCount() == 0);
}

static void test_same_note_two_channels_independent() {
  Tracker t; t.Reset(48);
  t.OnMessage(0x91, 60, 100);
  t.OnMessage(0x92, 60, 100);
  t.OnMessage(0x81, 60, 0);
  CHECK(t.HeldCount() == 1);
  CHECK(t.HeldAt(0).ch == 2);
}

static void test_expression_before_note_on_applies() {
  Tracker t; t.Reset(48);
  t.OnMessage(0xE2, 0x00, 0x60);
  t.OnMessage(0xD2, 90, 0);
  t.OnMessage(0x92, 64, 100);
  CHECK(t.Chan(2).bend == 4096);
  CHECK(t.Chan(2).pressure == 90);
}

static void test_rpn0_sets_channel_range() {
  Tracker t; t.Reset(48);
  rpn(t, 3, 0, 0, 24);
  CHECK(t.Chan(3).range == 24);
  CHECK(t.Chan(4).range == 48);
}

static void test_mcm_resets_member_ranges() {
  Tracker t; t.Reset(48);
  rpn(t, 3, 0, 0, 24);
  rpn(t, 0, 0, 6, 15);
  CHECK(t.Chan(3).range == 48);
}

static void test_faders_cc1_to_8() {
  Tracker t; t.Reset(48);
  t.OnMessage(0xB0, 1, 127);
  t.OnMessage(0xB0, 8, 64);
  t.OnMessage(0xB0, 9, 99);
  CHECK(t.Fader(0) == 127);
  CHECK(t.Fader(7) == 64);
  for (uint8_t i = 1; i < 7; ++i) CHECK(t.Fader(i) == 0);
}

static void test_held_overflow_drops_newest() {
  Tracker t; t.Reset(48);
  for (uint8_t n = 0; n < 17; ++n) t.OnMessage(0x90, 40 + n, 100);
  CHECK(t.HeldCount() == 16);
  CHECK(t.HeldAt(15).note == 55);
}

static void test_release_velocity_recorded() {
  Tracker t; t.Reset(48);
  t.OnMessage(0x91, 60, 100);
  t.OnMessage(0x81, 60, 77);
  CHECK(t.LastReleaseVel() == 77);
}

static void test_cc74_y_and_note_on_count() {
  Tracker t; t.Reset(48);
  t.OnMessage(0xB5, 74, 33);
  CHECK(t.Chan(5).y == 33);
  t.OnMessage(0x95, 60, 100);
  t.OnMessage(0x95, 62, 100);
  CHECK(t.NoteOnCount() == 2);
  t.OnMessage(0xE0, 0x00, 0x00);
  CHECK(t.Chan(0).bend == -8192);
}

static void test_set_default_range() {
  Tracker t; t.Reset(48);
  t.SetDefaultRange(12);
  CHECK(t.Chan(7).range == 12);
}

// ---- Task 1 carry-overs ----
static void test_cc6_rule() {
  Tracker t; t.Reset(48);
  t.OnMessage(0xB0, 6, 77);
  CHECK(t.Fader(5) == 77);
  Tracker u; u.Reset(48);
  rpn(u, 0, 0, 0, 12);
  CHECK(u.Fader(5) == 0);
  CHECK(u.Chan(0).range == 12);
}

static void test_cc123_cc120_release_channel() {
  Tracker t; t.Reset(48);
  t.OnMessage(0x91, 60, 100); t.OnMessage(0x92, 62, 100);
  t.OnMessage(0xB1, 123, 0);
  CHECK(t.HeldCount() == 1 && t.HeldAt(0).ch == 2);
  t.OnMessage(0xB2, 120, 0);
  CHECK(t.HeldCount() == 0);
}

// ---- Engine ----
static Settings mk(Mode m) { Settings s; InitSettings(s); s.mode = m; return s; }
// Mono, output A on pitch (the default).
static Settings mkp() { Settings s = mk(MODE_MONO); s.layout[MODE_MONO][0] = Assign{FN_PITCH, 0}; return s; }
static void test_default_layouts_match_spec() {
  Settings s = mk(MODE_MONO);
  CHECK(s.layout[MODE_MONO][6].fn == FN_PULSE && s.layout[MODE_MONO][6].arg == 0);
  CHECK(s.layout[MODE_POLY4][5].fn == FN_GATE && s.layout[MODE_POLY4][5].arg == 2);
  CHECK(s.layout[MODE_POLY2X][7].fn == FN_Y && s.layout[MODE_POLY2X][7].arg == 1);
  CHECK(s.layout[MODE_FADERS][3].fn == FN_FADER && s.layout[MODE_FADERS][3].arg == 3);
}

// The Xenomorpher's pitch path is natively 1.2 V/oct (calibration points are
// 1.2 V apart): 1536 units an octave reach the DAC as 1.2 V. So 1.2 V/oct is
// the plain value and 1 V/oct is 5/6 of it.
static void test_pitch_1v2_scaling() {
  Settings s = mkp(); Engine e; e.Reset(s);
  e.OnMessage(0x90, 36, 100, 0);                      // 12 semitones above base
  CHECK(e.Value(s, 0, 0) == 1536);
  s.scale_1v2 = false;
  CHECK(e.Value(s, 0, 0) == 1280);
  e.OnMessage(0x90, 48, 100, 0);                      // two octaves
  CHECK(e.Value(s, 0, 0) == 2560);
  s.scale_1v2 = true;
  CHECK(e.Value(s, 0, 0) == 3072);
}

static void test_pitch_clamps() {
  Settings s = mkp(); Engine e; e.Reset(s);
  e.OnMessage(0x90, 127, 100, 0);
  CHECK(e.Value(s, 0, 0) == (127 - 24) * 128);         // 10.3 V: inside 12 V
  e.OnMessage(0xE0, 0x7F, 0x7F, 0);                    // + 48 semitones of bend
  CHECK(e.Value(s, 0, 0) == kFullScale);
  e.OnMessage(0xE0, 0x00, 0x40, 0);
  e.OnMessage(0x90, 12, 100, 0);
  CHECK(e.Value(s, 0, 0) == 0);
}

// Pitch is note + the note's own bend, like every MPE MIDI-to-CV converter
// (Oren 2026-12-04, restoring slides after the note-only trial).
static void test_pitch_includes_bend() {
  Settings s = mkp(); Engine e; e.Reset(s);
  e.OnMessage(0x91, 48, 100, 0);
  e.OnMessage(0xE1, 0x7F, 0x7F, 0);
  int32_t want = (24 + 48) * 128, got = e.Value(s, 0, 0);
  CHECK(got >= want - 2 && got <= want + 2);
  s.mode = MODE_POLY4; Engine p; p.Reset(s);          // every mode
  p.OnMessage(0x91, 48, 100, 0);
  p.OnMessage(0xE1, 0x7F, 0x7F, 0);
  got = p.Value(s, 0, 0);
  CHECK(got >= want - 2 && got <= want + 2);
}

// Note: the pitch without bend, an optional function on any output.
static void test_note_output_ignores_bend() {
  Settings s = mkp(); Engine e; e.Reset(s);
  s.layout[MODE_MONO][5] = Assign{FN_NOTE, 0};
  CHECK(e.Value(s, 5, 0) == 0);                       // no note yet
  e.OnMessage(0x91, 48, 100, 0);
  e.OnMessage(0xE1, 0x7F, 0x7F, 0);
  CHECK(e.Value(s, 5, 0) == 24 * 128);
}

// Bend: rests at mid-scale (6 V), moves at the pitch scale, clamps to 0..12 V.
static void test_bend_output() {
  Settings s = mk(MODE_MONO); Engine e; e.Reset(s);
  CHECK(s.layout[MODE_MONO][7].fn == FN_BEND);
  const int32_t mid = kFullScale / 2;
  CHECK(e.Value(s, 7, 0) == mid);                      // no note yet
  e.OnMessage(0xE1, 0x00, 0x60, 0);                    // +4096 = +24 st at range 48
  e.OnMessage(0x91, 60, 100, 0);
  CHECK(e.Value(s, 7, 0) == mid + 24 * 128);
  s.scale_1v2 = false;
  CHECK(e.Value(s, 7, 0) == mid + 24 * 128 * 5 / 6);
  s.scale_1v2 = true;
  e.OnMessage(0xE1, 0x7F, 0x7F, 0);                    // full up: +48 st, inside 12 V
  const int32_t up = e.Value(s, 7, 0);
  CHECK(up == mid + 8191 * 48 / 64 && up <= kFullScale);
  e.OnMessage(0xE1, 0x00, 0x00, 0);                    // full down: -48 st, inside 0 V
  const int32_t dn = e.Value(s, 7, 0);
  CHECK(dn == mid - 8192 * 48 / 64 && dn >= 0);
  e.OnMessage(0xE1, 0x00, 0x40, 0);
  CHECK(e.Value(s, 7, 0) == mid);                      // centre
  CHECK(e.Value(s, 0, 0) == 36 * 128);         // A: note + centred bend
}

static void test_mono_last_note_and_return() {
  Settings s = mkp(); Engine e; e.Reset(s);
  e.OnMessage(0xE1, 0x00, 0x60, 0);            // ch1 bend +4096
  e.OnMessage(0x91, 60, 100, 0);
  e.OnMessage(0x92, 64, 100, 1);
  CHECK(e.Value(s, 1, 2) == kLevelMax);
  int32_t p64 = e.Value(s, 0, 2);
  e.OnMessage(0x82, 64, 0, 3);
  CHECK(e.Value(s, 1, 4) == kLevelMax);
  int32_t want = ((60 - 24) * 128 + 4096 * 48 / 64);   // note + bend
  CHECK(e.Value(s, 0, 4) == want);
  CHECK(p64 != e.Value(s, 0, 4));
  CHECK(e.Value(s, 7, 4) == kFullScale / 2 + 4096 * 48 / 64);  // bend on H
  e.OnMessage(0x81, 60, 0, 5);
  CHECK(e.Value(s, 1, 6) == 0);
  CHECK(e.Value(s, 0, 6) == want);             // keeps last pitch
}

static void test_mono_pulse_only_on_new_note() {
  Settings s = mk(MODE_MONO); Engine e; e.Reset(s);
  e.OnMessage(0x91, 60, 100, 1000);
  CHECK(e.Value(s, 6, 1000) == kLevelMax);
  CHECK(e.Value(s, 6, 1000 + kPulseTicks - 1) == kLevelMax);
  CHECK(e.Value(s, 6, 1168) == 0);
  e.OnMessage(0x92, 64, 100, 2000);
  e.OnMessage(0x82, 64, 0, 3000);              // return to 60
  CHECK(e.Value(s, 6, 3000) == 0);
}

static void test_poly4_allocates_distinct_voices() {
  Settings s = mk(MODE_POLY4); Engine e; e.Reset(s);
  for (uint8_t n = 0; n < 4; ++n) e.OnMessage(0x91 + n, 40 + n * 2, 100, 0);
  int32_t p[4];
  for (uint8_t v = 0; v < 4; ++v) {
    CHECK(e.Value(s, v * 2 + 1, 1000) == kLevelMax);
    CHECK(e.VoiceGate(v));
    p[v] = e.Value(s, v * 2, 1000);
  }
  for (uint8_t a = 0; a < 4; ++a)
    for (uint8_t b = a + 1; b < 4; ++b) CHECK(p[a] != p[b]);
}

static void test_poly_free_voice_released_longest_ago() {
  Settings s = mk(MODE_POLY4); Engine e; e.Reset(s);
  for (uint8_t n = 0; n < 4; ++n) e.OnMessage(0x91, 40 + n, 100, 0);
  e.OnMessage(0x81, 42, 0, 1);   // voice 2 freed first
  e.OnMessage(0x81, 40, 0, 2);   // voice 0 freed later
  e.OnMessage(0x91, 70, 100, 3);
  CHECK(e.Value(s, 4, 500) == ((70 - 24) * 128));   // voice 2
  CHECK(!e.VoiceGate(0));
}

static void test_steal_oldest_and_release_of_stolen_note_is_ignored() {
  Settings s = mk(MODE_POLY4); Engine e; e.Reset(s);
  for (uint8_t n = 0; n < 5; ++n) e.OnMessage(0x91, 40 + n, 100, 100);
  CHECK(e.Value(s, 0, 500) == ((44 - 24) * 128));
  CHECK(e.Value(s, 1, 100) == 0);
  CHECK(e.Value(s, 1, 100 + kRetrigTicks - 1) == 0);
  CHECK(e.Value(s, 1, 100 + kRetrigTicks) == kLevelMax);
  e.OnMessage(0x81, 40, 0, 1000);
  CHECK(e.Value(s, 1, 1001) == kLevelMax);
  CHECK(e.VoiceGate(0));
}

static void test_poly2x_expression_per_voice() {
  Settings s = mk(MODE_POLY2X); Engine e; e.Reset(s);
  e.OnMessage(0xD2, 30, 0, 0); e.OnMessage(0xD3, 100, 0, 0);
  e.OnMessage(0x92, 60, 90, 0); e.OnMessage(0x93, 64, 90, 0);
  CHECK(e.Value(s, 2, 500) == 30 * kLevelMax / 127);
  CHECK(e.Value(s, 6, 500) == 100 * kLevelMax / 127);
  e.OnMessage(0xB2, 74, 127, 0);
  CHECK(e.Value(s, 3, 500) == kLevelMax);
  CHECK(e.Value(s, 7, 500) == 0);
}

static void test_faders_mode_values() {
  Settings s = mk(MODE_FADERS); Engine e; e.Reset(s);
  e.OnMessage(0xB0, 3, 127, 0);
  e.OnMessage(0x90, 60, 100, 0);
  CHECK(e.Value(s, 2, 0) == kLevelMax);
  for (uint8_t i = 0; i < kOutputs; ++i) if (i != 2) CHECK(e.Value(s, i, 0) == 0);
}

static void test_all_notes_off_drops_every_gate() {
  Settings p = mk(MODE_POLY4); Engine e; e.Reset(p);
  for (uint8_t n = 0; n < 4; ++n) e.OnMessage(0x91, 40 + n, 100, 0);
  e.AllNotesOff();
  for (uint8_t v = 0; v < 4; ++v) CHECK(e.Value(p, v * 2 + 1, 1000) == 0);
  Settings m = mk(MODE_MONO); Engine f; f.Reset(m);
  f.OnMessage(0x91, 60, 100, 0);
  f.AllNotesOff();
  CHECK(f.Value(m, 1, 1000) == 0);
}

static void test_cc123_drops_channel_voices() {
  Settings s = mk(MODE_POLY4); Engine e; e.Reset(s);
  e.OnMessage(0x91, 60, 100, 0); e.OnMessage(0x92, 62, 100, 0);
  e.OnMessage(0xB1, 123, 0, 1);
  CHECK(!e.VoiceGate(0) && e.VoiceGate(1));
}

static void test_single_channel_input_plays_poly() {
  Settings s = mk(MODE_POLY4); Engine e; e.Reset(s);
  e.OnMessage(0x90, 60, 100, 0); e.OnMessage(0x90, 64, 100, 0); e.OnMessage(0x90, 67, 100, 0);
  CHECK(e.VoiceGate(0) && e.VoiceGate(1) && e.VoiceGate(2) && !e.VoiceGate(3));
  int32_t b[3] = {e.Value(s, 0, 500), e.Value(s, 2, 500), e.Value(s, 4, 500)};
  for (uint8_t v = 0; v < 3; ++v) s.layout[MODE_POLY4][v * 2 + 1] = Assign{FN_BEND, v};
  e.OnMessage(0xE0, 0x00, 0x60, 0);                      // the shared channel's bend
  for (int i = 0; i < 3; ++i) {
    CHECK(e.Value(s, i * 2, 500) > b[i]);                // pitch follows the bend
    CHECK(e.Value(s, i * 2 + 1, 500) > kFullScale / 2);  // each voice's bend output
  }
}

static void test_voice_index_beyond_count_is_zero() {
  Settings s = mk(MODE_POLY2X); Engine e; e.Reset(s);
  s.layout[MODE_POLY2X][0] = Assign{FN_GATE, 3};
  e.OnMessage(0x90, 60, 100, 0);
  CHECK(e.Value(s, 0, 500) == 0);
  CHECK(e.VoiceCount(s) == 2);
}

static void test_engine_held_count() {
  Settings s = mk(MODE_MONO); Engine e; e.Reset(s);
  e.OnMessage(0x90, 60, 100, 0); e.OnMessage(0x91, 64, 100, 0);
  CHECK(e.HeldCount() == 2);
}

// ---- Final review I2: panic/resume keep ranges and faders ----
static void test_release_voices_keeps_rpn_range_and_faders() {
  Settings s = mk(MODE_POLY4); Engine e; e.Reset(s);
  e.OnMessage(0xB1, 101, 0, 0); e.OnMessage(0xB1, 100, 0, 0); e.OnMessage(0xB1, 6, 24, 0);
  e.OnMessage(0xB1, 101, 127, 0); e.OnMessage(0xB1, 100, 127, 0);
  e.OnMessage(0xB0, 3, 100, 0);
  e.OnMessage(0x91, 60, 100, 0);
  CHECK(e.VoiceGate(0));
  e.ReleaseVoices();
  CHECK(e.HeldCount() == 0);
  CHECK(!e.VoiceGate(0));
  CHECK(e.Track().Chan(1).range == 24);
  CHECK(e.Track().Fader(2) == 100);
  // A new note bends by the RPN range, not the default (on a Bend output).
  s.layout[MODE_POLY4][1] = Assign{FN_BEND, 0};
  e.OnMessage(0x91, 48, 100, 0);
  e.OnMessage(0xE1, 0x7F, 0x7F, 0);
  s.scale_1v2 = false;
  int32_t want = kFullScale / 2 + 24 * 128 * 5 / 6, got = e.Value(s, 1, 0);
  CHECK(got >= want - 2 && got <= want + 2);
}

static void test_release_voices_drops_pitch_state() {
  Settings s = mkp(); Engine e; e.Reset(s);
  e.OnMessage(0x90, 36, 100, 0);
  CHECK(e.Value(s, 0, 0) != 0);
  e.ReleaseVoices();
  CHECK(e.Value(s, 0, 0) == 0);      // voice state reset, not just released
  CHECK(e.Value(s, 1, 0) == 0);      // gate low
}

static void test_bend_default_spares_rpn_channels() {
  Tracker t; t.Reset(48);
  rpn(t, 3, 0, 0, 24);
  t.SetDefaultRange(12);
  CHECK(t.Chan(3).range == 24);
  CHECK(t.Chan(7).range == 12);
  // MCM is a received range too (48 for every member channel).
  rpn(t, 0, 0, 6, 15);
  t.SetDefaultRange(2);
  CHECK(t.Chan(7).range == 48);
  CHECK(t.Chan(0).range == 2);       // the manager channel got no range
  // A full reset forgets what was received.
  t.Reset(48);
  t.SetDefaultRange(12);
  CHECK(t.Chan(3).range == 12);
}

static void test_engine_set_bend_default() {
  Settings s = mk(MODE_MONO); Engine e; e.Reset(s);
  e.OnMessage(0xB2, 101, 0, 0); e.OnMessage(0xB2, 100, 0, 0); e.OnMessage(0xB2, 6, 24, 0);
  e.OnMessage(0xB0, 1, 55, 0);
  e.SetBendDefault(12);
  CHECK(e.Track().Chan(2).range == 24);
  CHECK(e.Track().Chan(5).range == 12);
  CHECK(e.Track().Fader(0) == 55);
}

static void test_bus_note() {
  Settings s = mk(MODE_MONO); Engine e; e.Reset(s);
  CHECK(e.BusNote(s) == -1);
  e.OnMessage(0x91, 60, 100, 0);
  CHECK(e.BusNote(s) == 60);                             // the sounding note, no offset
  e.OnMessage(0x91, 10, 100, 0);
  CHECK(e.BusNote(s) == 10);
  e.OnMessage(0xE1, 0x7F, 0x7F, 0);                      // bend never moves it
  CHECK(e.BusNote(s) == 10);
  e.ReleaseVoices();
  CHECK(e.BusNote(s) == -1);
}

static void test_bus_note_change_flag() {
  Settings s = mk(MODE_MONO); Engine e; e.Reset(s);
  CHECK(!e.TakeBusNoteChange());
  e.OnMessage(0x91, 60, 100, 0);
  CHECK(e.TakeBusNoteChange());
  CHECK(!e.TakeBusNoteChange());
  e.OnMessage(0x92, 64, 100, 1);
  CHECK(e.TakeBusNoteChange());
  e.OnMessage(0x82, 64, 0, 2);                           // legato return to 60
  CHECK(e.TakeBusNoteChange());
  CHECK(!e.TakeBusNoteChange());
  e.OnMessage(0x91, 60, 100, 3);                         // same note re-struck
  CHECK(e.TakeBusNoteChange());
  e.OnMessage(0x92, 64, 100, 4);
  e.OnMessage(0x81, 60, 0, 5);                           // release non-sounding
  e.TakeBusNoteChange();
  e.OnMessage(0x91, 60, 100, 6);
  e.TakeBusNoteChange();
  e.OnMessage(0x82, 64, 0, 7);                           // sounding is 60 still
  e.TakeBusNoteChange();
  e.OnMessage(0x81, 60, 0, 8);                           // last note released
  CHECK(!e.TakeBusNoteChange());
}

static void test_layouts() {
  Settings s = mk(MODE_MONO);
  CHECK(s.layout[MODE_MONO][0].fn == FN_PITCH);   // CV is the default
  CHECK(s.layout[MODE_MONO][7].fn == FN_BEND);
  CHECK(s.layout[MODE_POLY4][0].fn == FN_PITCH);
  CHECK(s.layout[MODE_POLY2X][2].fn == FN_PRESSURE);
  CHECK(s.layout[MODE_FADERS][0].fn == FN_FADER);
  CHECK(s.pitch_bus == 0);
  // stored codes keep their meaning: 2 is Bend, 10 (old slide) is retired
  // and loads as Pitch, Note is 11 so a stored Note never migrates
  CHECK(FN_BEND == 2 && kFnLegacySlide == 10 && FN_NOTE == 11 && FN_COUNT == 12);
  CHECK(FN_FADER == 9);
}

static void test_migrate_legacy_slide() {
  Settings s = mk(MODE_MONO);
  s.layout[MODE_MONO][0] = Assign{kFnLegacySlide, 0};
  s.layout[MODE_POLY2X][3] = Assign{kFnLegacySlide, 1};
  MigrateLegacy(s);
  CHECK(s.layout[MODE_MONO][0].fn == FN_PITCH && s.layout[MODE_MONO][0].arg == 0);
  CHECK(s.layout[MODE_POLY2X][3].fn == FN_PITCH && s.layout[MODE_POLY2X][3].arg == 1);
  CHECK(s.layout[MODE_MONO][7].fn == FN_BEND);          // others untouched
}

static void test_poly_aftertouch_one_channel() {
  // LinnStrument "One Channel" mode: everything on ch1, pressure as poly AT.
  Settings s = mk(MODE_MONO); Engine e; e.Reset(s);     // C = pressure
  e.OnMessage(0x90, 60, 90, 0); e.OnMessage(0xA0, 60, 64, 0);
  CHECK(e.Value(s, 2, 500) == 64 * kLevelMax / 127);
  e.OnMessage(0x90, 67, 90, 0);                          // new note, no AT yet
  CHECK(e.Value(s, 2, 500) == 0);
  e.OnMessage(0xA0, 67, 127, 0);
  CHECK(e.Value(s, 2, 500) == kLevelMax);
  e.OnMessage(0xA0, 60, 20, 0);                          // the held, silent note
  CHECK(e.Value(s, 2, 500) == kLevelMax);
  e.OnMessage(0x80, 67, 0, 0);                           // legato return to 60
  CHECK(e.Value(s, 2, 500) == 20 * kLevelMax / 127);
  // Poly 2+X: each voice reads its own note's pressure on the shared channel.
  Settings p = mk(MODE_POLY2X); Engine f; f.Reset(p);
  f.OnMessage(0x90, 60, 90, 0); f.OnMessage(0x90, 64, 90, 0);
  f.OnMessage(0xA0, 60, 30, 0); f.OnMessage(0xA0, 64, 100, 0);
  CHECK(f.Value(p, 2, 500) == 30 * kLevelMax / 127);
  CHECK(f.Value(p, 6, 500) == 100 * kLevelMax / 127);
}

static void test_channel_pressure_still_used_without_poly_at() {
  Settings s = mk(MODE_MONO); Engine e; e.Reset(s);
  e.OnMessage(0x92, 60, 90, 0); e.OnMessage(0xD2, 50, 0, 0);
  CHECK(e.Value(s, 2, 500) == 50 * kLevelMax / 127);
  e.OnMessage(0xA1, 60, 99, 0);                          // other channel's note
  CHECK(e.Value(s, 2, 500) == 50 * kLevelMax / 127);
}

static void test_set_pitch_to_leaves_outputs() {
  Settings s = mk(MODE_MONO);
  SetPitchTo(s, 1);
  CHECK(s.pitch_bus == 1 && s.layout[MODE_MONO][0].fn == FN_PITCH);
  SetPitchTo(s, 2);
  CHECK(s.pitch_bus == 2 && s.layout[MODE_MONO][0].fn == FN_PITCH);
  SetPitchTo(s, 0);
  CHECK(s.pitch_bus == 0 && s.layout[MODE_MONO][0].fn == FN_PITCH);
  SetPitchTo(s, 9);
  CHECK(s.pitch_bus == 0);
}

// Ruling 9: an output uses its oscillator Tune table (Tuning = Auto) only when
// it is tuned AND carries a pitch-like function in the current mode.
static void test_tune_correction_only_on_pitch_outputs() {
  Settings s = mk(MODE_MONO);                         // A Pitch, B Gate, H Bend
  CHECK(UsesTuneCorrection(s, 0, true));              // tuned A on Pitch: Auto
  CHECK(!UsesTuneCorrection(s, 1, true));             // tuned B on Gate: Dflt
  CHECK(!UsesTuneCorrection(s, 0, false));            // untuned A on Pitch: Dflt
  CHECK(UsesTuneCorrection(s, 7, true));              // tuned H on Bend: Auto
  s.layout[MODE_MONO][5] = Assign{FN_NOTE, 0};
  CHECK(UsesTuneCorrection(s, 5, true));              // Note is pitch too
  s.mode = MODE_FADERS;                               // A becomes a Fader: Dflt
  CHECK(s.layout[MODE_FADERS][0].fn == FN_FADER);
  CHECK(!UsesTuneCorrection(s, 0, true));
  CHECK(!UsesTuneCorrection(s, 8, true));             // out of range
  CHECK(TunedFnUsesCorrection(FN_PITCH) && TunedFnUsesCorrection(FN_NOTE) &&
        TunedFnUsesCorrection(FN_BEND));
  CHECK(!TunedFnUsesCorrection(FN_GATE) && !TunedFnUsesCorrection(FN_PRESSURE) &&
        !TunedFnUsesCorrection(FN_FADER) && !TunedFnUsesCorrection(FN_OFF));
}

static void test_level_outputs_cap_at_10v() {
  // 1536 units = 1.2 V, so 10 V = 12800. Gates and expression stop at 10 V;
  // pitch keeps the full 12 V range.
  CHECK(kLevelMax == 12800);
  CHECK(kLevelMax < kFullScale);
  Settings s = mk(MODE_MONO); Engine e; e.Reset(s);
  e.OnMessage(0x91, 60, 127, 0); e.OnMessage(0xD1, 127, 0, 0);
  for (uint8_t o = 0; o < kOutputs; ++o) {
    const uint8_t fn = s.layout[MODE_MONO][o].fn;
    if (fn == FN_PITCH || fn == FN_NOTE || fn == FN_BEND) continue;
    CHECK(e.Value(s, o, 0) <= kLevelMax);
  }
}

// The LinnStrument is split: MPE lower zone (ch 1-8) feeds another synth, One
// Channel mode on 16 feeds this app. The filter sits in front of the engine
// (PumpMidiIn); this mirrors it with the same predicate.
static void feed(Engine& e, uint8_t channel, uint8_t st, uint8_t d1, uint8_t d2) {
  if (ChannelAccepts(channel, st)) e.OnMessage(st, d1, d2, 0);
}

static void test_channel_filter() {
  Settings s = mkp(); s.bend_default = 12; Engine e; e.Reset(s);
  const uint8_t ch = 16;
  // Left half: MPE notes, bend, MCM (RPN 6 on ch 1 -> 15 members at 48).
  feed(e, ch, 0x91, 60, 100); feed(e, ch, 0xE1, 0x7F, 0x7F);
  feed(e, ch, 0xB0, 101, 0); feed(e, ch, 0xB0, 100, 6); feed(e, ch, 0xB0, 6, 7);
  feed(e, ch, 0x98, 70, 90);
  CHECK(e.HeldCount() == 0);
  CHECK(e.Track().Chan(1).range == 12 && e.Track().Chan(1).bend == 0);
  // Right half on ch 16 passes: note, bend, poly AT, CC74.
  feed(e, ch, 0x9F, 64, 100);
  CHECK(e.HeldCount() == 1 && e.Track().HeldAt(0).ch == 15);
  feed(e, ch, 0xEF, 0x00, 0x60);
  CHECK(e.Track().Chan(15).bend == 4096);
  feed(e, ch, 0xAF, 64, 77);
  CHECK(e.Track().Pressure(15, 64) == 77);
  feed(e, ch, 0xBF, 74, 99);
  CHECK(e.Track().Chan(15).y == 99);
  feed(e, ch, 0x8F, 64, 40);
  CHECK(e.HeldCount() == 0 && e.Track().LastReleaseVel() == 40);
  // MCM from ch 1 is ignored even with a range-bearing RPN 0 on ch 3.
  Engine e2; e2.Reset(s);
  feed(e2, ch, 0xB0, 101, 0); feed(e2, ch, 0xB0, 100, 6); feed(e2, ch, 0xB0, 6, 3);
  CHECK(e2.Track().Chan(1).range == 12 && e2.Track().Chan(0).range == 12);
  // All passes everything.
  Engine e3; e3.Reset(s);
  feed(e3, 0, 0x91, 60, 100);
  CHECK(e3.HeldCount() == 1);
  CHECK(ChannelAccepts(ch, 0xF8) && ChannelAccepts(ch, 0xFA));   // realtime
  CHECK(ChannelAccepts(1, 0x90) && !ChannelAccepts(1, 0x91));
}

static void test_bend_range_two_semitones() {
  Settings s = mkp(); s.bend_default = 2; Engine e; e.Reset(s);
  const int32_t mid = kFullScale / 2;
  e.OnMessage(0x9F, 60, 100, 0);
  e.OnMessage(0xEF, 0x7F, 0x7F, 0);                      // full up: +2 st
  CHECK(e.Value(s, 7, 0) == mid + 8191 * 2 / 64);
  e.OnMessage(0xEF, 0x00, 0x00, 0);
  CHECK(e.Value(s, 7, 0) == mid - 8192 * 2 / 64);
  CHECK(e.Track().Chan(15).range == 2);
}

static void test_channel_storage_compat() {
  // Old saves carried 0xE0|pitch_bus in this slot (or a padding byte): All.
  CHECK(DecodeChannel(0xE0) == 0 && DecodeChannel(0xE2) == 0);
  CHECK(DecodeChannel(0x00) == 0 && DecodeChannel(0xFF) == 0);
  for (uint8_t c = 0; c <= 16; ++c) CHECK(DecodeChannel(EncodeChannel(c)) == c);
  CHECK(DecodeChannel(0xA0 | 17) == 0);
  Settings s; InitSettings(s);
  CHECK(s.channel == 0 && s.bend_default == 48);
}

int main() {
  test_channel_filter();
  test_bend_range_two_semitones();
  test_channel_storage_compat();
  test_level_outputs_cap_at_10v();
  test_set_pitch_to_leaves_outputs();
  test_migrate_legacy_slide();
  test_bend_output();
  test_poly_aftertouch_one_channel();
  test_channel_pressure_still_used_without_poly_at();
  test_engine_held_count();
  test_note_on_off_tracks_held();
  test_velocity_zero_is_note_off();
  test_same_note_two_channels_independent();
  test_expression_before_note_on_applies();
  test_rpn0_sets_channel_range();
  test_mcm_resets_member_ranges();
  test_faders_cc1_to_8();
  test_held_overflow_drops_newest();
  test_release_velocity_recorded();
  test_cc74_y_and_note_on_count();
  test_set_default_range();
  test_cc6_rule();
  test_cc123_cc120_release_channel();
  test_default_layouts_match_spec();
  test_pitch_1v2_scaling();
  test_tune_correction_only_on_pitch_outputs();
  test_pitch_clamps();
  test_pitch_includes_bend();
  test_note_output_ignores_bend();
  test_mono_last_note_and_return();
  test_mono_pulse_only_on_new_note();
  test_poly4_allocates_distinct_voices();
  test_poly_free_voice_released_longest_ago();
  test_steal_oldest_and_release_of_stolen_note_is_ignored();
  test_poly2x_expression_per_voice();
  test_faders_mode_values();
  test_all_notes_off_drops_every_gate();
  test_cc123_drops_channel_voices();
  test_single_channel_input_plays_poly();
  test_voice_index_beyond_count_is_zero();
  test_release_voices_keeps_rpn_range_and_faders();
  test_release_voices_drops_pitch_state();
  test_bend_default_spares_rpn_channels();
  test_engine_set_bend_default();
  test_bus_note();
  test_bus_note_change_flag();
  test_layouts();
  printf("test_linn_engine: %d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}
