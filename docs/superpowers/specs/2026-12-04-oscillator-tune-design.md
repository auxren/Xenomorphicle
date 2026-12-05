# Oscillator Tune: correct a CV output to an oscillator's real tracking

Date: 2026-12-04. Owner: Oren. Status: for approval (builder-checked 2026-12-04).

## Intent

Oren plays Buchla oscillators (the 259e and others) from the Xenomorpher's
CV outputs at 1.2 V/oct. An analog oscillator never tracks perfectly: its
octaves come out a little wide or narrow, and the error grows across the
range and drifts with time and temperature. He wants the Xeno to **listen to
the oscillator and correct its own output so the oscillator plays in tune**,
run whenever he chooses: after patching a different oscillator, or when one
has drifted.

Setup: an oscillator's pitch input is patched from a Xeno CV output; the
oscillator's audio goes into the Xeno's **IN L**.

## Goals

- A **Tune** routine, started by the user, for one chosen CV output: it
  steps that output across its range, measures the oscillator on IN L,
  and stores a correction for that output.
- The correction applies wherever that output carries pitch, in every app
  (it lives in the output's autotune table, which the DAC already applies).
- The LinnStrument app uses the correction on its pitch outputs.
- **Re-tune** overwrites the correction; **Clear** removes it.
- Plain reporting: no signal, too quiet, unstable, out of range, done.

## Non-goals

- No stored profiles per oscillator (Oren: oscillators drift, he re-tunes).
- No change to Cal Routine or the Xeno's own DMM-based output calibration;
  Tune corrects the *oscillator*, on top of an output that is already
  accurate.
- No automatic or background tuning.
- No changes to any module's own calibration (the 259e's input calibration
  over the bus is a separate, existing route).

## Anti-goals

- It must never leave an output worse than plain calibration: a failed or
  aborted run keeps the previous table (or none).
- It must not disturb audio or the bus while idle; IN L is only listened to
  during a run.

## Constraints and what exists

- **Correction table**: `OC::DAC::AutotuneChannelCalibrationData`
  (`OC_DAC.h:115`), one DAC code per octave point (`OCTAVES + 1`), used by
  `DAC::PitchToScaledDAC()` (`OC_DAC.h:209`) when the output's
  `autotune_data_enabled` is set (`OC_io.cpp:107-109`) and the table
  `is_valid()`. Stored in global settings
  (`global_settings.autotune_calibration_data`).
- **Stepping and convergence**: o_C's `OC::Autotuner<Owner>`
  (`OC_autotuner.h`): per octave it adjusts the DAC code until the measured
  frequency hits a target ratio, with 1.2 V/oct targets
  (`target_multipliers_1V2`). It measures with `FreqMeasure` on TR1
  (`OC_autotuner.h:277-288`). Owned today by the References app
  (`apps/References.h:584`, opened at `:830`).
- **Frequency measurement on IN L**: `ScopeFreqSvc` (`ScopeFreqService.h`):
  `Select(source)`, `Read(&result)`, `Poll()`; bench-verified to well under
  1 ppm on a steady tone on IN L (2026-10-25/26). Fed by the Scope app's
  audio tap (`Audio/AudioScopeCapture.h`), wired permanently at boot.
- **LinnStrument app**: writes outputs through `OC::IO::Write(f, &io_settings_)`
  and forces 1 V/oct scaling; `io_settings_allowed()` is false, so its
  outputs' autotune switch is not reachable today
  (`apps/LinnStrumentApp.h:145-153`).
- 1.2 V/oct is applied by the app's own math (×6/5), so the output scaling
  stays 1 V/oct; the autotune targets must match what the oscillator gets.
- **Amendment (Rulings 7, 8; final review):** the line above is superseded.
  The Xenomorpher's pitch path is natively 1.2 V/oct: a table point is 1.2 V
  apart (`octave_mv=1200`). The LinnStrument app's 1.2 V/oct is that native
  scale (×1) and its 1 V/oct is ×5/6. Tune targets `point_mv / osc_mv_per_oct`
  octaves per point (1 for a Buchla oscillator, 1.2 for a 1 V/oct one).

## Approaches

1. **Per-output table filled from IN L (chosen).** Reuse the Autotuner's
   stepping and the existing per-output table; replace its frequency source
   with `ScopeFreqSvc` on IN L. One correction per output; re-tune replaces
   it. Smallest change that corrects every app.
2. Per-oscillator profiles applied to any output. Rejected by Oren: he
   re-tunes rather than keeps profiles.
3. LinnStrument-only correction in the app's pitch math. Smaller UI, but
   only one app benefits, and it duplicates the table the DAC already has.

## Design (what is decided)

- **Where Tune lives**: reached from the LinnStrument app (its Settings
  page: "Tune output…") and from the I/O settings menu, both opening the
  same routine. *Claude's call:* a **new Tune routine** that shares the
  stored autotune table and may borrow the Autotuner's ideas, but leaves
  the References app's `OC::Autotuner` untouched (no risk to it).
- **Ownership during a run** (*Claude's call*): the run owns the chosen
  output and the frequency counter. The hosting app's own writes to that
  output are suspended (the LinnStrument engine is silenced), and both are
  handed back at the end or on abort. If the counter is busy (the Scope
  app holding it), Tune refuses with a message.
- **Frequency source**: IN L through `ScopeFreqSvc`, selected at the start
  of a run and deselected at the end (also on abort).
- **Scale** (*Claude's call*): the run targets the oscillator's V/oct,
  1.2 V/oct by default (Buchla), 1 V/oct selectable on the Tune screen. The
  scale is **stored beside the table**; an app driving that output at the
  other scale shows a warning on its outputs page (the LinnStrument app
  compares it with its "Pitch scale").
- **Range** (Oren: **automatic**): Tune finds, by itself, the contiguous
  span of octave points where the oscillator gives a stable reading on IN L
  (at least two points, else the run fails with "no usable range"). It
  corrects those points. Outside that span the table **continues at the
  slope of the nearest tuned octave**, so there is no step at the edge. The
  screen reports the span it tuned (e.g. "tuned 1.2 V - 8.4 V").
  *Amendment (Ruling 10):* an edge of the span that cannot be tuned (the top
  point, or the point just above the base, fails to converge or its code
  would clamp at 0 or 65535, or its readings while converging are still not
  ok after one retry) is dropped and the span shrinks, keeping at least two
  points; a point inside the span that cannot converge or read still fails.
  One bad reading while converging is retried once. A dropped top point does
  not touch the low-points hint; a dropped base is not counted as silent
  (its scan reading was fine).
- **Reference**: the lowest point of the usable span sets the base
  frequency; each higher point is converged to base × target ratio. (The
  absolute tuning stays the oscillator's own knob.)
- **Resolution** (*Claude's call*): one correction point per octave, as the
  table stores today, interpolated between. Analog oscillators are smooth
  within an octave; finer points would change the stored format for every
  app. Revisit only if bench results show in-octave error.
- **Result**: on success the table is stored and the output's autotune is
  switched on; on failure or abort nothing changes.
- **Switching** (*Claude's call*): a successful Tune switches that
  output's autotune on; **Clear** switches it off and invalidates the
  table. There is no separate toggle. The LinnStrument app honours the
  switch on its outputs (it cannot set it today), and its Outputs page
  marks tuned outputs. A Cal Routine run clears autotune, as it already does
  (`ResetAutotune`), because its new output calibration invalidates the old
  correction.
- **Failure policy** (*Claude's call*, thresholds to the builder): a point
  is usable when the counter reports a valid result whose spread across
  repeated gates stays within a small tolerance; "too quiet" and "no
  signal" come from the counter's own status. Each failure names the
  octave point and the reason.

## Left to the builder

- Exact UI layout of the Tune screen and its messages (128×64, house UI
  grammar; ux-reviewer).
- Convergence parameters (passes, tolerance, settle time per step, the
  measurement gate) given ScopeFreqSvc's gate times and the oscillator's
  settling.
- Whether to keep FreqMeasure as a selectable alternative source.
- The exact stability tolerance and number of gates per point.
- Host tests for the convergence logic with a simulated oscillator.

## Amendment (owner, 2026-12-04): on everywhere

A tuned output (its `OC::DAC` autotune table is valid, set by the oscillator
Tune or the o_C autotuner) stays corrected in every app until the user Clears
it, across reboots and preset recalls, with no per-app switch to manage. The
correction is a function of the hardware table (`DAC::autotune_valid`), not of
the per-app I/O "Tuning" setting: `IOSettings::autotune_data_enabled(ch)` is
now "table valid and not opted out" (`src/TuneCorrection.h`). An app may opt
single physical outputs out with `IOSettings::set_tune_optout(mask)`; the mask
is not stored and not part of a preset, and the default is none. The
LinnStrument app opts out every output that is not Pitch, Note or Bend in the
current mode (and the clock bridge's); the References app opts out the output
it is autotuning, so the measurement is of the uncorrected DAC. The "Tuning"
row in the I/O menu is a read-only status ("Tuned" / "----"); its stored value
is no longer read, and a Captain SysEx write to it is accepted and ignored.
This supersedes the earlier "Tune sets the app's Tuning" design (reverted).
Clear (Tune screen, Cal Routine, autotuner long-press) invalidates the table
and so ends the correction everywhere; persistence is unchanged (GLOBALS.CFG,
boot restore only).

## Amendment (owner request, 2026-12-04): slower, averaged measurement

Bench runs on a Buchla 258 showed the oscillator had not settled and a single
counter result was not a reading. The Failure policy's "valid result whose
spread across repeated gates stays within a small tolerance" and the builder's
settle/gate/tolerance choices are now fixed as follows (`OscTune.h`,
`OscTuneGlue.h`):

- **Settle** 400 ms after every code change (was 150), then the counter result
  whose gate straddles the settle is dropped as before.
- **Reading** = the mean (in the log domain) of N = 4 consecutive OK counter
  results (status OK, 1 sigma under 2 cents) whose spread, max to min, is at
  most 3 cents (was 2). If the first window is wider, the window slides over the next
  results, up to 8 results in all; no window within 3 cents delivers a not-ok
  reading, and the state machine retries once and then reports no signal. A
  result that is not OK restarts the window; three in a row give up at once.
  The 2 hour 258 bench run measured reading-to-reading jitter at median 0.42
  cent, p95 1.16 cents, so the max-min of 4 readings exceeded 2 cents now and
  then; 3 cents clears that and still keeps the mean's error under the 1 cent
  convergence tolerance for a settled pitch.
- **Low-point hint**: when the run is DONE, the span starts above point 0 and
  every point below it read no signal in the scan (below the IN L counter's
  10 Hz floor), the result screen adds "LOW POINTS < 10 Hz" / "TURN OSC UP 1-2
  OCT" under "Saved". Points lost to instability, or a failed run, show none.
- **Gate**: SLOW (1 s) while the last good frequency is unknown or below
  60 Hz, else FAST (0.1 s; under 60 Hz it holds fewer than six cycles). The
  first point therefore starts SLOW. The user's gate is restored after the run.
  The audio profile cannot count below 10 Hz at all.
- **Timeouts**: 3 s without a new result, 12 s per reading (the straddle plus 8
  SLOW gates, with margin).
- **Run time**: a FAST point costs 0.9 s per reading (0.4 settle, 0.1 straddle,
  0.4 window), a SLOW point 5.4 s. A full run is about one minute.
