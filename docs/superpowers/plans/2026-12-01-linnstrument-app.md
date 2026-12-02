# LinnStrument App Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** A full-screen "LinnStrument" app that turns LinnStrument MPE (iPad app or hardware) into Buchla CV/gates: Mono, Poly 4, Poly 2+X and Faders modes, 1.2 V/oct pitch, optional clock bridge.

**Architecture:** A pure, host-tested engine (`LinnEngine.h`, namespace `linn`) turns MIDI messages into per-output values; a thin app (`apps/LinnStrumentApp.h`) polls MIDI in `Loop()`, hands messages to the 16.6 kHz `Controller()` through a `MidiTxRing` (IRQ-masked push), and writes engine values to the 8 outputs. The clock bridge is a second pure unit (`LinnClock.h`).

**Tech Stack:** C++ (Teensy 4.1, PlatformIO env `T41_audio`), header-only engines, host tests via `software/test/run-host-tests.sh`.

**Spec:** `docs/superpowers/specs/2026-12-01-linnstrument-app-design.md`

## Global Constraints

- Output range 0–10 V unipolar: engine full scale `kFullScale = 15360` (10 octaves × 1536 = `HEMISPHERE_MAX_CV` on the Northern Light build, `kOctaveZero = 0`).
- Pitch units: 128 per semitone at 1 V/oct. 1.2 V/oct = ×6/5, applied by the engine to pitch functions only.
- Base note (0 V) default MIDI 24 (C1); clamp to `[0, kFullScale]`.
- The app forces its own I/O scaling to `VOLTAGE_SCALING_1V_PER_OCT` on all 8 outputs.
- Bend range default 48 semitones; RPN 0 / MCM override per channel.
- MIDI polling only from `Loop()`, never `Controller()`; bounded drain of 60 per port per pass; honor `midi_msgrx_disable` / `midi_clkrx_disable` (copy `AppArp::PumpMidiIn`).
- `Controller()` and everything it calls must not be `FLASHMEM`; UI/storage code may be.
- App id `TWOCCS("LS")`, name "LinnStrument", folder `FOLDER_SYSTEM` beside Captain MIDI. Enabled by `-DENABLE_APP_LINNSTRUMENT` in `[env:T41_audio]` only. Appended LAST in the `_config.h` container (after `AppCalRoutine`) so no app's position moves.
- Commits: short messages, no Co-Authored-By / session trailers.
- Clock defaults Off. Hardware-LinnStrument checks are reported PENDING, never done, until the unit arrives.

## Review Focus

1. **Unplug / app switch mid-note** → all gates low, no stuck voice. Test: `test_all_notes_off_drops_every_gate` (Task 2); bench step in Task 6.
2. **Note-on with velocity 0** (running-status note-off, common from iOS) → treated as note-off. Test: `test_velocity_zero_is_note_off` (Task 1).
3. **More fingers than voices** (5 fingers on Poly 4) → oldest stolen, its gate retriggers, released stolen note does not kill the new owner. Test: `test_steal_oldest_and_release_of_stolen_note_is_ignored` (Task 2).
4. **Bend/pressure arriving before the note-on on its channel** (MPE sends them first) → the new voice starts with that channel's current bend/pressure. Test: `test_expression_before_note_on_applies` (Task 1).
5. **Same note number on two channels at once** (MPE, two fingers on the same pitch) → two independent voices; releasing one leaves the other. Test: `test_same_note_two_channels_independent` (Task 1).

---

### Task 1: Engine — voice and expression tracking

**Files:**
- Create: `software/src/LinnEngine.h`
- Create: `software/test/test_linn_engine.cpp`
- Modify: `software/test/run-host-tests.sh` (add `suite test_linn_engine` after `suite test_arp_engine`)

**Interfaces:**
- Produces (namespace `linn`, header-only, no Arduino includes):
  - `constexpr int32_t kFullScale = 15360; constexpr uint8_t kMaxHeld = 16; constexpr uint8_t kMaxVoices = 4; constexpr uint8_t kOutputs = 8;`
  - `struct Held { uint8_t ch; uint8_t note; uint8_t vel; uint32_t order; };` (`ch` 0–15)
  - `struct ChanState { int16_t bend; uint8_t pressure; uint8_t y; uint8_t range; uint8_t rpn_msb, rpn_lsb; };` (`bend` −8192..8191)
  - `class Tracker { public: void Reset(uint8_t default_range); void OnMessage(uint8_t status, uint8_t d1, uint8_t d2); uint8_t HeldCount() const; const Held& HeldAt(uint8_t i) const; const ChanState& Chan(uint8_t ch) const; uint8_t LastReleaseVel() const; uint8_t Fader(uint8_t i) const; uint32_t NoteOnCount() const; void SetDefaultRange(uint8_t semis); };`
  - `status` is a full MIDI status byte (e.g. `0x91` = note-on ch 2). Faders: CC1–8 on any channel → `Fader(0..7)`. CC74 → `y`. Channel pressure (0xD0) → `pressure`. RPN 0 via CC101=0, CC100=0, CC6=n → `range = n` for that channel; RPN 6 (MCM) on ch 0 sets every member channel (1–15) to 48.

- [ ] **Step 1: Write failing tests** in `test_linn_engine.cpp` (CHECK macro style copied from `test_arp_engine.cpp`):
  - `test_note_on_off_tracks_held`: on 0x91 60 100 → `HeldCount()==1`, `HeldAt(0).ch==1`, `.note==60`; off 0x81 60 0 → 0.
  - `test_velocity_zero_is_note_off`: 0x91 60 100 then 0x91 60 0 → `HeldCount()==0`.
  - `test_same_note_two_channels_independent`: on ch1 60, on ch2 60, off ch1 60 → `HeldCount()==1`, `HeldAt(0).ch==2`.
  - `test_expression_before_note_on_applies`: 0xE2 bend 0x00,0x60 (= +4096), 0xD2 90, then 0x92 64 100 → `Chan(2).bend==4096`, `Chan(2).pressure==90`.
  - `test_rpn0_sets_channel_range`: CC 0xB3 101 0, 100 0, 6 24 → `Chan(3).range==24`, `Chan(4).range==48` (default 48).
  - `test_mcm_resets_member_ranges`: set ch3 range 24 via RPN, then on ch0 CC101 0, CC100 6, CC6 15 → `Chan(3).range==48`.
  - `test_faders_cc1_to_8`: 0xB0 1 127, 0xB0 8 64 → `Fader(0)==127`, `Fader(7)==64`; CC9 ignored.
  - `test_held_overflow_drops_newest`: 17 distinct note-ons → `HeldCount()==16`, no crash.
  - `test_release_velocity_recorded`: off 0x81 60 77 → `LastReleaseVel()==77`.
- [ ] **Step 2:** Run `cd software/test && ./run-host-tests.sh` → `test_linn_engine` FAILS (header missing).
- [ ] **Step 3:** Implement `Tracker` in `LinnEngine.h`. Held list is a fixed array ordered by `order` (monotonic counter on note-on). All methods `inline`, no allocation.
- [ ] **Step 4:** Run `./run-host-tests.sh` → all suites PASS.
- [ ] **Step 5:** Commit `git add software/src/LinnEngine.h software/test/test_linn_engine.cpp software/test/run-host-tests.sh && git commit -m "linn: MPE voice/expression tracker + host tests"`

### Task 2: Engine — modes, layouts and output values

**Files:**
- Modify: `software/src/LinnEngine.h`
- Modify: `software/test/test_linn_engine.cpp`

**Interfaces:**
- Consumes: `Tracker` (Task 1).
- Produces:
  - `enum Mode : uint8_t { MODE_MONO, MODE_POLY4, MODE_POLY2X, MODE_FADERS, MODE_COUNT };`
  - `enum Fn : uint8_t { FN_OFF, FN_PITCH, FN_PITCH_NOBEND, FN_GATE, FN_PULSE, FN_PRESSURE, FN_Y, FN_VELOCITY, FN_RELEASE_VEL, FN_FADER, FN_COUNT };`
  - `struct Assign { uint8_t fn; uint8_t arg; };` (`arg` = voice 0–3 for voice functions, fader 0–7 for `FN_FADER`)
  - `void DefaultLayout(Mode m, Assign out[kOutputs]);` — exactly the spec tables (Mono A–H: PITCH, GATE, PRESSURE, Y, VELOCITY, RELEASE_VEL, PULSE, PITCH_NOBEND; Poly4: PITCH/GATE for voices 0–3; Poly2X: PITCH, GATE, PRESSURE, Y for voices 0,1; Faders: FADER 0–7).
  - `struct Settings { Mode mode = MODE_MONO; Assign layout[MODE_COUNT][kOutputs]; uint8_t base_note = 24; bool scale_1v2 = true; uint8_t bend_default = 48; };` plus `void InitSettings(Settings&)` filling layouts from `DefaultLayout`.
  - `class Engine { public: void Reset(const Settings&); void OnMessage(uint8_t status, uint8_t d1, uint8_t d2, uint32_t now); void AllNotesOff(); int32_t Value(const Settings&, uint8_t out, uint32_t now) const; uint8_t VoiceCount(const Settings&) const; bool VoiceGate(uint8_t v) const; };`
  - Constants: `kPulseTicks = 167` (10 ms at 16.667 kHz), `kRetrigTicks = 33` (2 ms).
- Behavior (from spec "Calls made"): Mono = last-note priority over `Tracker` held list, gate high while any held, `FN_PULSE` high for `kPulseTicks` after each new note-on (not on return), `FN_PITCH_NOBEND` = sounding note without bend. Poly = voices 0..N−1 (4 or 2), new note takes the free voice released longest ago, else steals the oldest-started voice and drops its gate for `kRetrigTicks`; a voice keeps its last pitch after release. Faders mode ignores notes. Pitch = `((note − base_note) * 128 + bend * range * 128 / 8192)`, ×6/5 when `scale_1v2`, clamped. Pressure/Y/velocities/faders: `v * kFullScale / 127`. Gate/pulse high = `kFullScale`.

- [ ] **Step 1: Write failing tests:**
  - `test_default_layouts_match_spec`: Mono out 6 is `{FN_PULSE,0}`, Poly4 out 5 is `{FN_GATE,2}`, Poly2X out 7 is `{FN_Y,1}`, Faders out 3 is `{FN_FADER,3}`.
  - `test_pitch_1v2_scaling`: base 24, note 36 → `Value(PITCH)==1536*6/5` (1843); with `scale_1v2=false` → 1536.
  - `test_pitch_clamps`: note 127 → `kFullScale`; note 12 (below base) → 0.
  - `test_bend_full_range_48`: note 48, bend +8191 on its channel, range 48 → pitch ≈ `(24+48)*128*6/5` within ±2.
  - `test_mono_last_note_and_return`: on 60 ch1, on 64 ch2, off 64 → PITCH is note 60 using ch1's bend; GATE stays `kFullScale` throughout.
  - `test_mono_pulse_only_on_new_note`: PULSE high at t, low at t+168; return-to-held does not raise it.
  - `test_pitch_nobend_ignores_bend`.
  - `test_poly4_allocates_distinct_voices`: 4 notes → 4 gates high, 4 different pitches.
  - `test_steal_oldest_and_release_of_stolen_note_is_ignored`: 5 notes on Poly4 → voice of note 1 now plays note 5, its gate low for `kRetrigTicks` then high; note-off of note 1 leaves that gate high.
  - `test_poly2x_expression_per_voice`: two fingers on ch2/ch3 with pressures 30/100 → `Value(out2)` and `Value(out6)` differ accordingly.
  - `test_faders_mode_values`: CC3=127 → out 2 == `kFullScale`; notes do nothing.
  - `test_all_notes_off_drops_every_gate`.
  - `test_single_channel_input_plays_poly`: three note-ons all on ch1 (non-MPE) → Poly4 gives 3 voices; a ch1 bend moves all three pitches.
- [ ] **Step 2:** Run `./run-host-tests.sh` → new tests FAIL.
- [ ] **Step 3:** Implement in `LinnEngine.h`.
- [ ] **Step 4:** Run → PASS.
- [ ] **Step 5:** Commit `"linn: modes, layouts, 1.2V/oct output values"`

### Task 3: Clock bridge

**Files:**
- Create: `software/src/LinnClock.h`
- Create: `software/test/test_linn_clock.cpp`
- Modify: `software/test/run-host-tests.sh` (`suite test_linn_clock`)

**Interfaces:**
- Produces (namespace `linn`):
  - `enum ClockMode : uint8_t { CLOCK_OFF, CLOCK_FROM_LINN, CLOCK_FROM_BUCHLA };`
  - `struct ClockSettings { ClockMode mode = CLOCK_OFF; uint8_t clock_out = 7; uint8_t run_out = 8; /*8 = none*/ uint8_t tr_in = 0; uint8_t tr_div = 2; /*0=1/4 (24 clk),1=1/8 (12),2=1/16 (6)*/ };`
  - `class ClockFromLinn { public: void OnRealtime(uint8_t status, uint32_t now); bool Pulse(uint32_t now) const; bool Run() const; };` — 0xF8 → pulse `kPulseTicks`; 0xFA/0xFB → run on; 0xFC → run off.
  - `class ClockFromBuchla { public: void OnPulse(uint32_t now); void Tick(uint32_t now); uint32_t ClocksDue() const; uint32_t StartsDue() const; uint32_t StopsDue() const; };` — monotonic counters (ISR producer, Loop consumer compares to its own sent counts). First pulse after idle → `StartsDue++`; clocks per pulse = 24/12/6 spread evenly over the measured pulse period (first period emits all at once); no pulse for 2 s (33,334 ticks) → `StopsDue++`.
- Engine integration: `Value()` callers in the app check clock first (Task 4); no change to `Engine`.

- [ ] **Step 1: Write failing tests:** `test_linn_clock_pulse_and_run`, `test_buchla_first_pulse_sends_start`, `test_buchla_sixteenth_emits_6_clocks_per_pulse_evenly` (pulses every 1000 ticks → 6 clocks per period, spacing 166–167), `test_buchla_stop_after_2s_silence`.
- [ ] **Step 2:** Run → FAIL. **Step 3:** Implement. **Step 4:** Run → PASS.
- [ ] **Step 5:** Commit `"linn: clock bridge (MIDI clock <-> Buchla pulses)"`

### Task 4: The app shell

**Files:**
- Create: `software/src/apps/LinnStrumentApp.h`
- Modify: `software/src/apps/_config.h` (include under `#ifdef ENABLE_APP_LINNSTRUMENT`; append `, AppLinnStrument` after `AppCalRoutine`, guarded)
- Modify: `software/src/OC_app_folders.h` (`{ TWOCCS("LS"), FOLDER_SYSTEM }` after Captain MIDI's row)
- Modify: `software/platformio.ini` (`-DENABLE_APP_LINNSTRUMENT` in `[env:T41_audio]`)

**Interfaces:**
- Consumes: `linn::Engine`, `linn::Settings`, `linn::ClockFromLinn`, `linn::ClockFromBuchla`, `MidiTxRing` (`software/src/MidiTxRing.h`).
- Produces: `OC_APP_CLASS(AppLinnStrument, TWOCCS("LS"), "LinnStrument", "Linn"), public HSApplication` with `Loop()`, `Controller()`, `Process()`, `HandleAppEvent()`, `SaveAppData/RestoreAppData`; members `linn::Settings settings_; linn::ClockSettings clock_; uint8_t page_, cursor_; bool editing_;` used by Task 5.
- Rules:
  - `Loop()`: pump `usbMIDI`, `usbHostMIDI[0]`, `usbHostMIDI[1]`, `MIDI1` (pattern of `AppArp::PumpMidiIn`); push each non-SysEx message as `(status, d1, d2)` into `rx_` (`MidiTxRing`) inside `__disable_irq()/__enable_irq()`; then send due MIDI clock/start/stop from `ClockFromBuchla` via `HS::frame.MIDIState.SendRealTime`.
  - `Controller()` (not FLASHMEM): drain `rx_` into `engine_.OnMessage` (realtime 0xF8/FA/FB/FC also to `ClockFromLinn`); feed TR edge from `clock_.tr_in` to `ClockFromBuchla`; for each output: clock/run override when `clock_.mode == CLOCK_FROM_LINN`, else `engine_.Value()`; write with `Out(ch, v)`.
  - On `Start`/`Resume`/`Init`: set `mutable_io_settings()` scaling of all 8 outputs to `OC::VOLTAGE_SCALING_1V_PER_OCT` (via `apply_value(IOSettings::channel_setting(IO_SETTING_A_SCALING, ch), 0)`).
  - On `APP_EVENT_SUSPEND` / `SCREENSAVER_ON` / mode change: `engine_.AllNotesOff()` and outputs written low on the next tick.
  - Storage: mode, base_note, scale_1v2, bend_default, the 4×8 layouts (2 bytes each), clock settings. Pass size to `OC_APP_INTERFACE_DECLARE`; `_config.h`'s EEPROM static_assert must still hold.
  - UI in this task: a single placeholder `View()` printing mode name and held-voice count (replaced in Task 5).

- [ ] **Step 1:** Build: `cd software && pio run -e T41_audio` → SUCCESS (also `pio run -e T41_console` to prove the flag-off path still builds).
- [ ] **Step 2:** Run `cd test && ./run-host-tests.sh` → PASS (gate checks include FLASHMEM/audio guards).
- [ ] **Step 3:** Commit `"linn: LinnStrument app shell (MIDI pump, outputs, storage)"`

### Task 5: Screens

**Files:**
- Modify: `software/src/apps/LinnStrumentApp.h`

**Interfaces:**
- Consumes: Task 4 members.
- Pages (encL turns page, encR scrolls/edits, R press toggles edit — same grammar as ArpApp):
  1. **Play**: mode name, per-output row A–H with function label and a level bar (`Value()`/`kFullScale`), held count, current bend range.
  2. **Outputs**: per-output function + arg for the current mode; an output overridden by clock shows "CLOCK"/"RUN".
  3. **Settings**: Mode, Pitch scale (1.2 V / 1 V), Base note, Bend range.
  4. **Clock**: Mode (Off / From Linn / From Buchla), Clock out, Run out, TR in, TR division.
  5. **Help** text: "iPad app: route Virtual LinnStrument -> Xenomorpher (MidiFire/AUM)".

- [ ] **Step 1:** Dispatch the `ux-reviewer` agent (model: sonnet) with the page list above → pixel spec.
- [ ] **Step 2:** Implement draw/edit code per that spec (FLASHMEM).
- [ ] **Step 3:** `pio run -e T41_audio` → SUCCESS; `./run-host-tests.sh` → PASS.
- [ ] **Step 4:** Dispatch `ux-reviewer` again on the finished code; fix grammar violations.
- [ ] **Step 5:** Commit `"linn: screens"`

### Task 6: Bench verification (iPad + scripted MIDI)

**Files:**
- Create: `software/tools/linn_mpe_script.py` (sends a scripted MPE stream to the "Xenomorpher" MIDI port using `mido`)
- Create: `docs/linnstrument-app-bench.md` (results; hardware-only items marked PENDING)

- [ ] **Step 1:** Request a bench grant from the arbiter (`buchla-bench-arbitration` / `orchestrating-agents` skills). Back up calibration (`backing-up-xenomorpher-calibration`) and flash with `flashing-the-xenomorpher`.
- [ ] **Step 2:** Script: MCM, RPN0=48, two fingers on ch2/ch3 with bends and pressure, 5-finger steal, velocity-0 note-off, then app-switch mid-note. Measure outputs A–H with the bench DMM: base note C1 → 0.000 V; C2 → 1.200 V ±10 mV; gate 10 V; after app switch all gates 0 V.
- [ ] **Step 3:** iPad app through router: Mono and Poly 4 play; Faders mode from the app's CC Faders (if the iPad app offers it).
- [ ] **Step 4:** Clock: iPad LinnStrument sequencer → pulse on chosen output; TR1 pulses → LinnStrument follows.
- [ ] **Step 5:** Write results doc; list PENDING hardware checks: direct host-port connection, host-port power for the LinnStrument, CC Faders from the unit, non-MPE (channel-per-row, one-channel) modes on the unit.
- [ ] **Step 6:** Commit `"linn: bench results (hardware checks pending)"`; release the bench grant with hash/cal status.
