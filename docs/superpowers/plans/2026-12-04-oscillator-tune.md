# Oscillator Tune Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** A user-started Tune routine that steps one CV output, measures the patched oscillator on IN L, and stores a per-output correction (the existing autotune table) so the oscillator tracks 1.2 V/oct (or 1 V/oct).

**Architecture:** A pure, host-tested state machine (`OscTune.h`) does the measuring plan and the maths. A small pure codec (`TuneStore.h`) persists the table and its scale in GLOBALS.CFG under the reserved `AUTOCAL_KEY`. A firmware screen (`OscTuneScreen`) drives the output with `DAC::Hold`, reads `ScopeFreqSvc` on IN L, and feeds the state machine. The LinnStrument app opens it and honours the result.

**Tech Stack:** C++17, Teensy 4.1 (PlatformIO `T41_console`), o_C/Phazerville framework, host tests in `software/test` via `run-host-tests.sh`.

**Spec:** `docs/superpowers/specs/2026-12-04-oscillator-tune-design.md`

## Global Constraints

- Branch `osc-tune`, created from `linn-pitch-restore` (5280832e).
- `OC::DAC::AutotuneChannelCalibrationData` keeps its exact layout. T3.2 builds store it inside a struct, so no new fields go into it. The scale lives in a separate array.
- GLOBALS.CFG keys: only the `AUTOCAL_KEY` (7 << 8) range, `OC_apps.cpp:114`. Its old save code is commented out (`OC_apps.cpp:262-280`) and nothing else uses the range.
- A failed or aborted run never changes the stored table, the scale or any output's tuning flag.
- IN L is selected on the counter only during a run. It is deselected at the end, on abort and when the app suspends.
- On the Xenomorpher, `DAC::kOctaveZero == 0` and `OCTAVES == 10`, so table point k is k volts, 0..10 V, 11 points.
- 1.2 V/oct targets: point k is aimed at base × 2^((k − base_point) / 1.2). For 1 V/oct: 2^(k − base_point).
- **Amendment (Rulings 7, 8; final review):** the two lines above are superseded. On the Xenomorpher a table point is 1.2 V apart (`octave_mv=1200`, `CalRoutineMath.h` `kNodeMv`), so point k is k × 1.2 V and the pitch path is natively 1.2 V/oct. OscTune takes the spacing (`point_mv`): each point targets `point_mv / osc_mv_per_oct` octaves above the one before (1 for a 1.2 V/oct oscillator, 1.2 for a 1 V/oct one). In the LinnStrument app, 1.2 V/oct is the native scale (×1) and 1 V/oct is ×5/6.
- UI and storage code is FLASHMEM. Nothing new runs in the audio ISR or the core ISR. `DAC::Hold` is the only path to the output.
- 128×64 screens follow the house grammar. Run the ux-reviewer on new screens.
- Host tests must pass `software/test/run-host-tests.sh` with `-Wall -Werror` (CI uses GCC).
- Commit messages are brief, with no Co-Authored-By or session trailers.

## Review Focus

1. The oscillator is unplugged or silent during a run. Expected: the run fails naming the point and "no signal", the output is released, and the old table stays. (Task 1 `test_silence_mid_run_fails_cleanly`; Task 3 step "abort releases".)
2. The user leaves the app or switches apps mid-run. Expected: Hold released, counter deselected, nothing stored. (Task 3 `Close()` from Suspend; Task 4 step.)
3. The Scope app holds the counter (open or frozen). Expected: Tune refuses with "counter busy" and never steals it. (Task 3 step.)
4. Reboot after a successful tune. Expected: the table and scale are restored and the LinnStrument output is still corrected. (Task 2 `test_round_trip`, plus the restore wiring step.)
5. Cal Routine runs after a tune. Expected: the tables and scales are cleared, because the new output calibration invalidates them. (Task 2 step on `ResetAutotune`.)

---

### Task 1: OscTune core (pure state machine)

**Files:**
- Create: `software/src/OscTune.h`
- Test: `software/test/test_osc_tune.cpp`
- Modify: `software/test/run-host-tests.sh` (add `suite test_osc_tune`)

**Interfaces:**
- Produces (namespace `OscTune`):
  - `constexpr int kPoints = 11;`
  - `enum class Scale : uint8_t { V1 = 1, V1_2 = 2 };`
  - `enum class Phase : uint8_t { IDLE, SCAN, CONVERGE, DONE, FAILED };`
  - `enum class Fail : uint8_t { NONE, NO_RANGE, NO_SIGNAL, NO_CONVERGE, ABORTED };`
  - `struct Reading { bool ok; double hz; };`: one settled measurement for the current request. `ok` = counter status OK and stable.
  - `struct Request { uint16_t code; };`: the raw DAC code to hold now.
  - `struct Outcome { Fail fail; int8_t point; int8_t first, last; uint16_t table[kPoints]; };`
  - `class Run`, with these members:
    - `void Start(const uint16_t plain[kPoints], Scale s);`
    - `Phase phase() const;`
    - `int point() const;`
    - `Request Next() const;`
    - `void OnReading(const Reading &r);`
    - `void Abort();`
    - `const Outcome &outcome() const;`
  - Constants:
    - `kTolCents = 1.0`
    - `kMaxPasses = 8`
    - `kScanReads = 2`
    - `kScanSpreadCents = 5.0`
    - `kSettleMs = 150` (the glue uses it)

**Algorithm (the part the tests don't pin down):**

- **SCAN:** for k = 0..10, hold `plain[k]` and take `kScanReads` readings. A point is usable when every reading is `ok` and their spread is within `kScanSpreadCents`. Choose the longest contiguous usable run. If it has fewer than 2 points, fail with `NO_RANGE`.
- **CONVERGE:**
  - The base is the first point of the span, at `plain[first]`, using its mean scan reading.
  - For each other span point, iterate:
    - `code += (target_log2 − measured_log2) × vpo × dcode_per_volt`, where `vpo` is 1.2 or 1.0 and `dcode_per_volt = plain[k+1] − plain[k]` (signed; use k−1..k at the top).
    - Clamp the code to 0..65535.
  - Stop a point when |error| < `kTolCents`.
  - Fail with `NO_CONVERGE` (naming the point) after `kMaxPasses`.
  - A `!ok` reading here fails with `NO_SIGNAL` (naming the point).
- **EXTRAPOLATE:** below `first`, continue the slope of `first..first+1`; above `last`, continue `last−1..last`. Clamp to 0..65535.
- **DONE:** `outcome().table` holds the full 11 points.

- [ ] **Step 1: Write the failing tests** in `test_osc_tune.cpp`.

The simulated oscillator `Sim`:
- volts = linear interpolation of `plain` (`plain[k] = 1000 + k*6000`);
- hz = `f0 × 2^((v × gain) / 1.2 + curve × v²)`;
- silent (`ok=false`) outside `[vmin, vmax]`;
- optional fixed `noise_cents` and a stuck mode (hz constant).

Driver: loop `r.Next()` → `sim.Read(code)` → `r.OnReading()` until DONE or FAILED.

```cpp
test_perfect_oscillator_keeps_plain_table();   // gain 1, curve 0: |table[k]-plain[k]| <= 2 for all k
test_wide_octaves_corrected();                 // gain 1.03: every tuned point within 1 cent of target
test_curved_top_corrected();                   // curve 0.002: same, 1 cent
test_span_found_and_extrapolated();            // vmin 2.0 vmax 8.0: first==2, last==8,
                                               // table[1]==table[2]-(table[3]-table[2]), table[9]==table[8]+(table[8]-table[7])
test_scale_1v_targets_whole_octaves();         // Scale::V1, sim at 1 V/oct: tuned points within 1 cent of base*2^(k-first)
test_unstable_point_splits_span();             // point 5 noisy (spread > 5 cents): span = longest side
test_one_usable_point_fails_no_range();        // vmin=vmax=3.0: FAILED, fail==NO_RANGE
test_stuck_oscillator_fails_no_converge();     // hz constant inside span: FAILED, NO_CONVERGE, point == first+1
test_silence_mid_run_fails_cleanly();          // sim goes silent during CONVERGE: FAILED, NO_SIGNAL, point named
test_abort_stops();                            // Abort() in SCAN: FAILED, ABORTED
```

- [ ] **Step 2: Run them and verify they fail.** Run `cd software/test && g++ -std=c++17 -Wall -Wextra -Werror -O2 -I../src -o build/test_osc_tune test_osc_tune.cpp`. Expected: compile error, `OscTune.h` not found.
- [ ] **Step 3: Implement `OscTune.h`** as specified above. No libm `log2`: use a local log2 (see `ScopeFreq.h` near line 136 for the existing reason and helper) or `std::log2` only if the host and target builds both link it without RAM cost. The plan prefers reusing the `ScopeFreq.h` helper.
- [ ] **Step 4: Run them and verify they pass.** Same command, then `./build/test_osc_tune`. Expected: `0 failures`. Add `suite test_osc_tune` to `run-host-tests.sh`, and `bash software/test/run-host-tests.sh` must report all suites passed.
- [ ] **Step 5: Commit.** `git add software/src/OscTune.h software/test/test_osc_tune.cpp software/test/run-host-tests.sh && git commit -m "tune: OscTune state machine (scan, converge, extrapolate)"`

---

### Task 2: Persist the table and its scale

**Files:**
- Create: `software/src/TuneStore.h` (pure codec)
- Create: `software/src/TuneStore.cpp` (holds `OC::autotune_scale[]`)
- Test: `software/test/test_tune_store.cpp`
- Modify:
  - `software/src/OC_apps.cpp`: `BuildGlobalSettingsValues()` around 189, `RestoreGlobalSettingsFromConfig()` around 546. Replace the commented-out AUTOCAL block at 262-280.
  - `software/src/apps/CalRoutinePorts.cpp:482` (`Save_::ResetAutotune`)
  - `software/test/run-host-tests.sh`

**Interfaces:**
- Produces (namespace `TuneStore`):
  - `struct Words { uint64_t meta; uint64_t pts[3]; };`
  - `Words Pack(bool valid, uint8_t scale, const uint16_t pts[11]);`
  - `bool Unpack(const Words &w, bool *valid, uint8_t *scale, uint16_t pts[11]);`: false when the magic or version is wrong.
  - meta layout: bits 0-7 magic `0xA7`, bit 8 valid, bits 16-23 scale (1 or 2), bits 32-39 format 1.
  - pts: 4 points per word, 16 bits each, low first. The last word has 3.
- Produces (firmware): `namespace OC { extern uint8_t autotune_scale[DAC_CHANNEL_COUNT]; }`, where 0 = none, 1 = 1 V/oct, 2 = 1.2 V/oct.
- Keys per channel ch:
  - meta: `AUTOCAL_KEY | (0xff - ch)`;
  - points: `AUTOCAL_KEY | (ch << 4) | w`, w = 0..2.

- [ ] **Step 1: Write the failing tests.**

```cpp
test_round_trip();          // valid=1 scale=2 pts {0x1234,...,0xFFFF}: Unpack gives the same back
test_invalid_round_trip();  // valid=0: Unpack ok, valid false
test_bad_magic_rejected();  // meta with magic 0x00: Unpack returns false, outputs untouched
test_bad_version_rejected();
test_scale_kept();          // scale 1 and 2 survive
```

- [ ] **Step 2: Run them and verify they fail** (missing header).
- [ ] **Step 3: Implement `TuneStore.h`.** Then wire up the firmware:
  - Save writes all 8 channels (meta plus 3 point words).
  - Restore reads each meta. When it is present, unpacks, and `valid` is set: `channels[ch].CopyFrom(pts)` and set `autotune_scale[ch]`. Otherwise leave the channel Reset with scale 0. Missing keys (fresh config) must leave everything reset.
  - `Save_::ResetAutotune` also zeroes `autotune_scale[]`.
- [ ] **Step 4: Run them and verify they pass.** Run `bash software/test/run-host-tests.sh`, then `cd software && pio run -e T41_console` (SUCCESS).
- [ ] **Step 5: Commit.** `git commit -m "tune: persist autotune tables and scale under AUTOCAL_KEY"`

---

### Task 3: Tune screen (firmware glue)

**Files:**
- Create: `software/src/OscTuneScreen.h`, `software/src/OscTuneScreen.cpp`
- Modify: `software/src/OC_apps.cpp` or its header, to expose `void OC::SaveGlobalSettingsNow();`, a thin wrapper around the static `SaveGlobalSettings()`.

**Interfaces:**
- Consumes:
  - `OscTune::Run` (Task 1);
  - `OC::autotune_scale`, plus the save wrapper (Task 2);
  - `ScopeFreqSvc::Select(ScopeSources::SRC_IN_L)`, `Deselect()`, `ActiveSource()`, `Poll()`, `Read(ScopeFreq::Result*)`;
  - `OC::DAC::Hold(channel, code)`, `Release(channel)`;
  - `OC::calibration_data.dac.calibrated_octaves[phys]` as `plain`.
- Produces `class OscTuneScreen`:
  - `bool Open(uint8_t out_label, OscTune::Scale s)` (false when the counter is busy);
  - `bool active() const`;
  - `void Loop(uint32_t now_ms)`;
  - `void Draw() const`;
  - `void HandleButton(const UI::Event &)`;
  - `void HandleEncoder(const UI::Event &)`;
  - `void Close()` (abort, release, deselect).

Steps:
- [ ] **Step 1: Resolve the channel index and record it in a comment.** Read `OC_io.cpp:100-110` and `CalRoutinePorts::PanelOutPhys`. Then state which index `autotune_calibration_data.channels[]` uses: the `channel` that `IO::Write` passes to `PitchToScaledDAC`. Also state which index `DAC::Hold` uses. Use the matching one for each. Plain codes come from `calibrated_octaves` of the same physical channel that Hold drives.
- [ ] **Step 2: Implement `Open`.** Refuse ("counter busy") when `ScopeFreqSvc::ActiveSource() >= 0`. Otherwise `Select(SRC_IN_L)` and start the run with the plain codes.
- [ ] **Step 3: Implement `Loop`.**
  1. Each pass, `Poll()`.
  2. On a new `Next()` code, `Hold` it and wait `kSettleMs`.
  3. Then take the first `Read` whose `seq` is newer than at settle time. `Reading.ok` = `status == OK && cents_sigma < 2.0`.
  4. Feed `OnReading`.
  5. On DONE:
     - `channels[ch].CopyFrom(outcome.table)`;
     - set `autotune_scale[ch]`;
     - `SaveGlobalSettingsNow()`;
     - Release, Deselect;
     - show "Tuned 2.0-8.0 V".
  6. On FAILED: Release and Deselect, store nothing, and show the reason with the point ("No signal at 6 V", "No usable range", "Not converging at 3 V").
- [ ] **Step 4: Implement `Draw` and the buttons.**
  - Screens: setup (output A–H, scale 1.2/1.0, Start, Clear), running (phase, point k/10, live Hz), result.
  - Clear: `channels[ch].Reset()`, `autotune_scale[ch] = 0`, save.
  - Abort on the cancel press. Run the ux-reviewer on the layout.
- [ ] **Step 5: Build.** `pio run -e T41_console` must report SUCCESS. Run the host suite. Add a host test only if a helper is pure.
- [ ] **Step 6: Commit.** `git commit -m "tune: Tune screen drives the output and reads IN L"`

---

### Task 4: LinnStrument app uses it

**Files:**
- Modify: `software/src/apps/LinnStrumentApp.h`: Settings rows, `ForceScaling()` at 147, the Outputs page draw, Suspend/Resume.

**Interfaces:**
- Consumes: `OscTuneScreen` (Task 3), `OC::autotune_scale` (Task 2), `global_settings.autotune_calibration_data.channels[ch].is_valid()`.

Steps:
- [ ] **Step 1: Add a Settings row "Tune output…" (rows 4 → 5).** R opens `OscTuneScreen`, defaulting to output A, with the scale taken from `settings_.scale_1v2`. While `active()`, the app draws the screen and routes buttons and encoders to it.
- [ ] **Step 2: Extend `ForceScaling()`.** For each channel, set `IO_SETTING_A_TUNING` to "Auto" when that channel's table is valid, else "Dflt". Call it again after a run ends.
- [ ] **Step 3: Outputs page.** A tuned output shows a `*` after its letter. When `autotune_scale[ch]` is not 0 and doesn't match the app's Pitch scale, show `!` and the footer "tuned at 1.2 V/oct" (or 1 V).
- [ ] **Step 4: On `Suspend`, call `OscTuneScreen::Close()`** (Review Focus 2).
- [ ] **Step 5: Build and run host tests.** `test_linn_no_bus` must still pass: Tune never touches the bus.
- [ ] **Step 6: Commit.** `git commit -m "linn: Tune output from Settings; tuned outputs use the correction"`

---

### Task 5: I/O settings menu entry

**Files:**
- Modify: `software/src/OC_io_settings_menu.cpp` (the autotune row near 126-153, which opens the Autotuner today, behind `autotune_available()`).

Steps:
- [ ] **Step 1: Add an action "Tune (IN L)"** on the selected output's tuning row. It opens `OscTuneScreen` for that output with scale 1.2 V/oct, hosted the same way the menu shows its other modal pages. The existing Autotuner entry stays.
- [ ] **Step 2: Build.** `pio run -e T41_console` SUCCESS, and the host suite passes.
- [ ] **Step 3: Commit.** `git commit -m "io menu: Tune (IN L) on an output's tuning row"`

---

## Bench verification (after the plan, under an Arbiter grant)

Patch a 259e's pitch from output A and its audio into IN L, run Tune from the LinnStrument app, and record the span and table. Then play octaves and check them with the Scope's frequency readout: each should be within 1 cent of 2^(n/1.2) V spacing. Reboot and confirm the correction persists. Run Clear and confirm the output returns to plain calibration.
