# LinnStrument app — design

Date: 2026-12-01. Status: draft for Oren's approval.

## Intent

Make the Xenomorpher a direct front end for a LinnStrument: plug the hardware
LinnStrument (USB host port) or the iPad LinnStrument app (USB device port)
straight into the Xeno and play the Buchla from it. The LinnStrument's
expression (per-finger slide, pressure, Y) should reach the Buchla as CV, at
1.2 V/oct for pitch.

Why a dedicated app: Captain MIDI keeps one pitch bend per output row, so MPE
per-finger slides cannot follow their own finger, and every MPE detail
(channels 2–16, ±48 bend) has to be hand-configured. This app understands
what a LinnStrument sends and turns it into Buchla voltages with no MIDI
setup.

## Goals

- A new full-screen app named **LinnStrument**, one **mode** at a time, each
  mode owning all 8 CV outputs (A–H):
  1. **Mono** — one voice, full expression.
  2. **Poly** — 4 voices × (pitch, gate), or 2 voices × (pitch, gate,
     pressure, Y) (a "Poly 2+X" setting).
  3. **Faders** — the LinnStrument's CC Faders mode: 8 steady 0–10 V CVs.
- The LinnStrument's own **step sequencer** drives the Buchla through Mono or
  Poly (it sends notes). No separate sequencer mode.
- **Clock** setting, app-wide:
  - *Off* (default).
  - *From LinnStrument*: incoming MIDI clock → a pulse on a chosen output
    (that output gives up its layout function), optional run gate.
  - *From Buchla*: pulses on a TR input → MIDI clock sent to the LinnStrument.
- MPE handled automatically: per-finger channel tracking, bend range from the
  MPE Configuration Message / RPN 0 when sent, with a manual fallback setting
  (default 48 for MPE, matching LinnStrument's default).
- Every output assignment visible and editable on screen; settings saved with
  the app.

### Default layouts (editable)

```
MONO                        POLY 4                POLY 2+X           FADERS
A pitch 1.2V/oct (note)    A v1 pitch            A v1 pitch         A–H CC1–8 → 0–10 V
B gate                      B v1 gate             B v1 gate
C pressure (Z)              C v2 pitch            C v1 pressure
D Y (CC74)                  D v2 gate             D v1 Y
E velocity (held)           E v3 pitch            E v2 pitch
F release velocity          F v3 gate             F v2 gate
G pulse on note-on          G v4 pitch            G v2 pressure
H bend (5 V = none)         H v4 gate             H v2 Y
```

## Non-goals

- No Xeno-side sequencer (holding/stepping patterns). The LinnStrument's
  sequencer is the sequencer.
- No simultaneous modes / split-surface mirroring (Oren: "for now, one at a
  time"). Keep the mode/voice code shaped so a split version is possible later,
  but build none of it.
- No sending settings or layouts to the LinnStrument.
- No 200e bus MIDI output. No audio.
- No changes to Captain MIDI, Quadrants, or the shared MIDI-in path.

## Anti-goals (failure even if it "works")

- Stuck notes or a stuck gate after leaving the app, unplugging the
  controller, or a voice-steal.
- Slides that track the wrong finger, or bend applied at the wrong range
  (a 48-semitone slide moving a quarter as far).
- Anything that degrades USB MIDI/audio latency or puts hot USB/audio paths
  in FLASHMEM (foundation rule).
- 1.2× scaling leaking onto gate/pressure/fader outputs (it pins them to full
  scale).

## Constraints (from the code and hardware)

- **Outputs:** 8 CV outs, 0–10 V unipolar on the Northern Light build
  (`OC_gpio.cpp`: `kOctaveZero = 0`, `octave_max = 10`). No separate gate
  jacks; gates are CV outs at full scale (`HEMISPHERE_MAX_CV`, 10 V).
  The 4 TR jacks are inputs only.
- **Output scaling:** every app's outputs go through `IO::Write` →
  `DAC::PitchToScaledDAC` using that app's per-output I/O scaling
  (`OC_io.cpp:107`). The app must keep I/O scaling at 1 V/oct and apply the
  1.2× itself on pitch outputs only, so gates and CVs are not scaled.
- **MIDI in is per-app:** no global pump. The app polls `usbMIDI`,
  `usbHostMIDI[0]`, `usbHostMIDI[1]`, `MIDI1` itself from `Loop()` (never
  `Controller()`, the 16.6 kHz ISR; USBHost_t36 is not ISR-safe), with a
  bounded drain, honoring `midi_msgrx_disable` / `midi_clkrx_disable` per
  port — exactly as `AppArp::PumpMidiIn` (`apps/ArpApp.h:293`).
  It does NOT use `HS::frame.MIDIState` note buffers or Captain's channel
  filter; it tracks MPE voices itself.
- **Keep the MIDI reading in one small, separable piece** so it can later be
  lifted into the shared MIDI-in service (approach 3) without rewriting the app.
- **iPad app limitation (2026-12-01):** the LinnStrument iOS app only sends
  through its "Virtual LinnStrument" port; it needs a router app (MidiFire /
  AUM) to reach "Xenomorpher". Out of our hands; document it in the app help.
- **USB host power:** a hardware LinnStrument powered from the Xeno's host
  port; whether that port supplies enough current is unverified. Bench item.

## Approaches considered

1. **Standalone full-screen app (chosen).** New `LinnStrumentApp`, built like
   the Arpeggiator: own MIDI polling, own MPE voice tracker, drives outputs
   directly. Touches nothing that works today; easy to host-test.
2. **Extend Captain MIDI with MPE.** Reuses its screens and saved setups, but
   Captain is ~2,400 lines with a SysEx config protocol and persisted formats;
   MPE changes what a "row" means. High risk to working code, worse fit.
3. **Shared MIDI-in service first, then the app.** Right long-term direction,
   but doubles the work before anything plays. Deferred; approach 1 keeps the
   door open (see constraint above).

Oren picked 1.

## How it's built (decided)

- `software/src/apps/LinnStrumentApp.h` as an `OC_APP_CLASS` +
  `HSApplication`, registered like `AppArp`.
- A **pure, host-tested engine** (like `ArpEngine.h` + `test_arp_engine.cpp`):
  `LinnEngine.h` takes MIDI messages in and produces per-output target values
  out. It owns MPE channel → voice tracking, per-voice bend/pressure/Y,
  voice allocation and stealing, bend-range parsing (RPN 0, MCM), fader CCs
  and clock edges. The app is only plumbing (MIDI pump, outputs, UI, storage).
- Pitch out: note + per-voice bend → semitones → ×1.2 → output value, then
  written with I/O scaling at 1 V/oct.
- On suspend, mode change, or controller disconnect: all gates low, voices
  cleared.
- Tests run through `software/test/run-host-tests.sh`.

## Calls made after the builder check (Claude's, for Oren to check)

- **Clock is Off by default.** Turning it on asks for an output; that output
  shows the clock pulse instead of its layout function (the screen says so).
  An optional run gate likewise takes a chosen output. Nothing is stolen
  silently.
- **Clock from Buchla:** TR1 by default (selectable TR1–4). MIDI Clock goes to
  every connected USB port (device and both host ports). Start is sent on the
  first pulse after idle; Stop after no pulse for 2 s.
- **Output assignment:** stored per mode. Each output picks any function from
  that mode's list (duplicates allowed; "off" allowed). The engine returns an
  array of values keyed by function; the app maps functions to outputs.
- **Non-MPE input works too.** Voices are keyed by (channel, note); a
  channel's bend/pressure/Y apply to the voices on that channel. MPE,
  channel-per-row and single-channel modes all fall out of this without a mode
  switch. Bend range: from RPN 0 / MCM when received, otherwise the manual
  setting (default 48; set 2 or 12 for single-channel use).
  MIDI channel (Settings): All (default) or 1-16. A set channel drops every
  other channel before the engine (notes, bend, CCs, MCM; clock still passes),
  for a split controller whose other half feeds another synth. Stored in the
  old pitch_bus byte slot as 0xA0 | 0-16, so saves keep their size and old
  saves load as All.
- **Mono behavior:** last-note priority. A tracks the sounding finger's note +
  that channel's bend; C/D follow that same channel. Releasing returns to the
  most recent still-held note, with its channel's expression. Gate B stays high
  while any note is held (legato). G pulses on new note-ons only, not on a
  return. H is the sounding note with no bend.
- **Pitch scale is a setting:** 1.2 V/oct (default) or 1 V/oct. The app applies
  it itself and forces its own I/O scaling to 1 V/oct on every output so
  calibration still applies and nothing is double-scaled. Base note (0 V)
  default C1; notes above 10 V clamp (about 8.3 octaves range at 1.2 V/oct).
- **Bench (Oren, 2026-12-01: iPad app only; hardware arrives this week):**
  build and verify first with engine tests, a scripted MIDI stream from the
  Mac, and the iPad app through a router app. Hardware-only checks (CC Faders
  from the real unit, non-MPE modes on the unit, USB host power, direct
  host-port connection) are a separate, explicitly marked-pending step once
  the hardware is here; never reported as done before then.

## Left to the builder

- Screen layout and navigation (use the ux-reviewer agent; 128×64 OLED,
  2 encoders, 4 buttons; follow existing app grammar).
- Voice-stealing policy details (default: steal oldest; new note in Mono is
  last-note priority with return to a still-held note).
- Pitch reference: which MIDI note sits at 0 V (default: a "Base note"
  setting, default C1 = 0 V), and clamping at 10 V.
- Pressure/Y/velocity scaling to 0–10 V (default: full range, linear).
- Faders: 7-bit CC1–8; accept the split's channel or omni.
- Clock pulse length and the run-gate behavior on Start/Stop.
- Storage layout and size.

## Amendment 2026-12-03: Mono pitch over the 200e bus (Oren: "lets try 2")

Oren: in Mono, the 200e bus carries the note to the 259e as plain note-on
(no bend messages); out A carries only the slide, which he patches into the
259e pitch CV input, where it adds to the bus note.

- **Pitch to** (Mono): *Bus A* (default), *Bus B*, or *CV*. On a bus
  setting, every change of the sounding note (new note or legato return)
  queues a note-on on that bus line. The 259e has no note-off and ignores
  velocity; gate stays on CV out B.
- **Slide range**: 12 / 24 (default) / 48 semitones. The slide CV puts
  "no slide" at range x 0.1 V (2.4 V at 24, 1.2 V/oct), so the full slide
  fits 0-10 V; the bus note is sent `range` semitones lower to cancel that
  standing offset (note 60 -> bus 36 at range 24). Notes below `range`
  clamp to bus note 0. Slides beyond +/- range clip.
- New output function **slide**: (range + clamp(bend semitones, +/-range))
  semitones at the pitch scale. Default Mono layout A becomes slide.
- On Resume, mode change and panic: one pitch-bend centre on the chosen bus
  line, so a stale bend from elsewhere does not offset the 259e.
- If the bus is not running (`PresetBus::Enabled()` false), the Settings page
  says so; nothing else changes.
- Calls (Claude's): the slide zero is derived from the range, not a separate
  setting; slide is offered in every mode's function list (per voice).
- Bench: how the 259e sums bus note and CV input, remote-enable for bend
  centre, slide accuracy given the 259e's old input calibration record.

## Amendment 2026-12-03 (later): bend gets its own output (Oren)

Oren: "just dont send pitch bend with the pitch information either in cv or
the bus. bend is its own cv out." This replaces the slide scheme above.

- **Pitch** (CV, every mode) is the note only. Per-note bend no longer moves
  any pitch output.
- **Bend** is its own output function. Default: Mono output **H**, which was
  "pitch, no slide" and is redundant now that pitch has no bend. It can be
  assigned to any output per voice (e.g. Poly 2+X). It rests at mid-scale
  (5 V) and moves at the pitch scale (1.2 V/oct or 1 V/oct), so patched into
  a pitch input it bends in tune. +-48 semitones fit 0-10 V. With no note it
  sits at 5 V.
- **Bus** (Pitch to = Bus A/B, Mono): note-on frames only, with the sounding
  note as is (no offset). No bend frames and no bend-centre frames.
- **Retired**: the slide function, the Slide range setting and the
  bus-note offset. Stored codes stay stable: function 2 ("pitch nobend") is
  now Bend, so stored Mono layouts get Bend on H; function 10 (slide) loads
  as Pitch. The stored slide byte is kept for size compatibility and ignored.
- Calls (Claude's): H for bend; 5 V rest; pitch-scale bend. Poly 4 uses all
  eight outputs for pitch and gate, so bend there means giving up an output.

## Amendment 2026-12-04: pitch = note + bend again; CV only (Oren)

The note-only trial made slides unplayable. Research
(docs/bench-evidence/ links in the session; Multiphonics CV-3, Polyend Poly 2,
Roger Linn support) found that every MPE MIDI-to-CV converter sums the note
and its per-note bend into one pitch CV, offering note-only and bend-only as
extra outputs. So:

- **Pitch** (function 1) = note + that note's bend, every mode.
- **Note** (function 11, new) = pitch without bend; **Bend** (function 2)
  stays, rests at 5 V, pitch-scaled. Mono H keeps Bend by default.
  Function 10 stays reserved (old Slide, loads as Pitch, never offered).
- **No bus**: the app sends nothing on the 200e bus and the "Pitch to"
  setting is gone (stored value ignored). Cut bus frames scramble the
  259e's preset bank until its firmware is fixed (259e-byte4-fault.md).
- LinnStrument settings to recommend: Channel Per Note, bend range 48,
  Quantize on, Quantize Hold off, pitch reset on release.
