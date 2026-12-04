# Review: 4f41e1d0 linn-bend-out (diff 68b77d98..4f41e1d0)

Verdict: no blocking issues. Host tests: `software/test/run-host-tests.sh` reports "77 host suites passed".
Not verified: nothing was built for the Teensy or run on hardware. This is a read review.

## Blocking
None found.

## Findings (all non-blocking)

1. Medium (bench item). Removing the bend-centre frames means a 259e that last saw a non-centre bend from an earlier build keeps that offset.
   - Old code (`bus_centre_`, removed at LinnStrumentApp.h ~156/164/283) sent E0 centre on reset, release and bus change.
   - Failure: a module left with a stale bend from a previous firmware run is never re-centred by this firmware, so the bus note plays offset until the module restarts.
   - Fix: none needed in the code if the module powers up centred. Otherwise power-cycle it once after the flash, or send one E0 centre frame manually. I could not check this without hardware.

2. Low. Old presets with fn 2 on a Poly or Poly2X pitch output change meaning.
   - Fn 2 was "Pitch nobend". It now loads as Bend on every layout, not only Mono H.
   - Only a user who deliberately set PNB on a Poly voice output is affected (the defaults never used code 2 there). That output now gives 5 V rest plus bend instead of the note.
   - This follows from the "codes stay stable" decision. Worth a line in the release note.

3. Low. Bend() sits at 5 V with no note, but Value() returns 0 for an out-of-range voice arg.
   - `Value()` returns 0 for `a.arg >= VoiceCount` before it reaches `Bend()` (LinnEngine.h ~371).
   - Only a corrupt or odd stored arg can trigger it, and it reads 0 V instead of the 5 V rest. It cannot happen from the UI, because arg is clamped on edit.

4. Low. After a note-off in Mono, `mono_has_` stays true, so Bend keeps following the live channel bend.
   - The pitch output holds the last note ("keeps last pitch"), and bend now tracks the live channel bend alongside it. The same applies per voice in Poly while `v.used` is true.
   - Not a defect: it matches the old held-pitch behaviour, and the controller normally recentres its bend.

5. Cosmetic. The Help line "Bend: own out (H)" is only true for the Mono default layout.

## Checklist answers

### Can bend still reach a pitch output or the bus?
No.
- `Pitch()` (LinnEngine.h ~413) no longer reads `ChanState.bend`. It is note minus base note, scaled by 6/5 if set, then clamped.
- `Bend()` is the only reader of `c.bend` in `Value()`.
- The only bus TX in the app is LinnStrumentApp.h:305-307, `QueueMidiTx(0x90, pitch_bus, n, 100)`, in Mono only.
- `BusNote()` returns `mono_note_` with no offset.
- grep found no other `QueueMidiTx` and no E0 send in the app.
- Host tests cover this: `test_pitch_ignores_bend` (Mono and Poly4) and `test_bus_note` (a bend after the note leaves BusNote unchanged).

### Storage round trip
- Save and restore are unchanged in size: 76 bytes, made up of 4 header bytes, 64 layout bytes, 5 clock bytes, and 3 tagged bytes (linn_div, pitch_bus, slide).
- There is no `OnDataReceive` in this app. The restore path is `RestoreAppData` (LinnStrumentApp.h:482).
- The slide byte is still written at line 477 and still read at 518, so the layout is intact. Both are dead data.
- `MigrateLegacy(s)` runs at line 521, after the layout read and before the `fn >= FN_COUNT || arg >= 8` validation at 529. Fn 10 becomes Pitch and its arg is kept. Fn 2 is untouched, so it is Bend. Fn 11 and above is still reset to the default for that slot.
- The underflow early return (`return 0`) comes before the migration. That is correct, because defaults are kept in that case.
- `OC_apps.cpp:418-425`: `OlderAppDataLayoutReadable` still accepts n == 73 or 74 for "LS". The commit did not touch it. The missing bytes default (ldiv=2, pitch_bus=0, slide=24).
- Old presets: fn 2 loads as Bend, fn 10 loads as Pitch, and nothing is rejected or reset. A preset with `pitch_bus != 0` and A = Slide loads as A = Pitch with the bus still enabled. The CV and the bus both carry the note, which is consistent with the spec.
- Forward compatibility: a new save loaded on old firmware sees fn 2 as PNB. That is harmless.

### UI
- `RowCount()` page 2 is 5 (line 620). `DrawSettings` loops r = 0..4 with `labels[5]`, and r = 4 falls into `default:` for "Pitch to".
- Rows sit at y = 13..45 and the footer at y = 55, so nothing overlaps. The scroll window logic was removed cleanly.
- The footer "All modules hear bus" tests `cursor_[2] == 4`, which is now the last row (line 749). Correct.
- `EditValue` page 2 handles cases 0-4, and the removed `default` was the Slide row. The encoder handler clamps `c` to `rows - 1`. `cursor_` is RAM-only and reset in Init, so there is no stale value of 5.
- Function cycling: `clampi(fn + dir, 0, FN_COUNT - 1)` runs 0..9, and the codes are contiguous, so no removed code is reachable.
- `fn_codes` and `fn_names` each have exactly 10 entries (I counted them). The compiler would not catch a short initialiser list here, so this was a manual check.
- `voice_fn(FN_BEND)` is true, so Bend gets a voice arg in Poly. That is correct.

### Bend()
- Integer math: `bend * range / 64` truncates toward zero, so it is symmetric. Raw 0x40/0x00 gives bend 0 and exactly 5 V.
- kFullScale is 15360 (10 V at 1 V/oct), so mid is 7680.
- At ±48 st and 1 V/oct, b is ±6144 and fits. At 1.2 V/oct, b is ±7373 and still fits.
- Ranges above 48 st (the setting allows up to 96) clip at 0 and 10 V. The code clamps to 0..kFullScale, and the spec comment "+-48 fit" holds.
- No note: `w.valid` is false, b = 0, and the output is mid-scale (5 V). The test at ~L170 covers this.
- Mono and per-voice Poly are both covered by `test_bend_output` and `test_single_channel_input_plays_poly`.

### Other references
- The only references left to the retired names are `slide_range`, `kSlideTag` and the "Slide Y" label. That label is Y/CC74, correctly named, and unrelated.
- The old plan doc `docs/superpowers/plans/2026-12-01-linnstrument-app.md` is historical.
- No references to FN_SLIDE or PITCH_NOBEND remain in `software/src` or `software/test`.
