# Debug app: panel UX spec (design only, nothing implemented or bench-verified)

Reviewer note: pixel math below is from reading the code, not from a framebuffer dump. Verify the
r=2 circle and the footer fit on hardware before trusting it (see "Verify first").

Sources read: design-system.md, docs/superpowers/specs/2026-12-04-debug-app-design.md,
OC_ui.h/OC_ui.cpp (event model), ScopeApp.h (focus/header conventions), weegfx.h (primitives).

## 0. Deviation from the brief (read this first)

The brief asks for two pages (Bus, Test). The Bus content as listed (7 counters, 2 pads with mV and
0/1, ALF trigger, capture state/cause/age/holder) is 9+ text rows. The screen has 5 content rows.
So the app has THREE pages:

| Page | Holds |
|---|---|
| BUS  | counters (ok, NACK, ALF, FEF, stuck, recovered, fef_stale) + SDA/SCL pads (mV and 0/1) |
| ALF  | ALF trigger output setting + capture setting, state, last cause, age, holder mV |
| TEST | test settings, hold-to-start, running, finished |

Capture state and ALF trigger output are ALSO shown in the header of every page, so nothing the brief
asked to see on the Bus page is hidden from it.

## 1. Primitives and font (verified in drivers/weegfx.h)

Available and used: `drawFrame(x,y,w,h)`, `drawRect(x,y,w,h)` (filled), `clearRect`, `invertRect`,
`drawHLine(x,y,w)`, `drawCircle(cx,cy,r)` (outline only), `setPrintPos(x,y)`, `print`, `printf`.
Font 6x8 fixed (`kFixedFontW=6`, `kFixedFontH=8`). Column n starts at x = 6n. 21 columns = 126 px.
No letterspacing is possible at this size without losing columns, so the "letterspaced legend" of
the house grammar is dropped here (uppercase legend + rule under it is kept). Same call Scope made.

Do not invent: there is no filled-circle primitive. Filled circle = `drawCircle(cx,cy,2)` plus
`drawRect(cx-1,cy-1,3,3)`. Hollow = `drawCircle(cx,cy,2)` only. If r=2 renders as a blob on the
framebuffer dump, fall back to squares: hollow `drawFrame(cx-2,cy-2,5,5)`, filled `drawRect(cx-2,cy-2,5,5)`.
Circle meaning everywhere in this app: filled = active/firing/running, hollow = present but idle.
Inversion (`invertRect`) is used ONLY for the focused field value on the ALF and TEST settings.

## 2. Frame (identical on all pages)

```
y=0..7    header text (baseline row y=0)
y=9       header rule      drawHLine(0, 9, 128)
y=12      content row 1
y=20      content row 2
y=28      content row 3
y=36      content row 4
y=44      content row 5    (glyphs end y=51)
y=53      footer rule      drawHLine(0, 53, 128)
y=56      footer text      (glyphs end y=63)
```
Content rows are at y = 12 + 8*k, k = 0..4. Left half = cols 0-9 (x=0), right half = cols 11-20 (x=66).

### 2.1 Header (y=0), left to right

Left, x=0: capture state, worded, max 10 cols: `CAP OFF`, `CAP ARMED`, `CAP FROZEN`.
Right, ALF output, x=84 (col 14):
- trigger set to an output: `ALF H` (letter = A..H) then the pulse indicator circle, center (122,4):
  hollow when idle, FILLED for 400 ms after each ALF fire (each fire restarts the 400 ms; the
  physical pulse is 1 ms, far too short to see, so the display latches it). Same on every page.
- trigger Off: text `ALF OFF` at x=84 (7 cols, ends x=125), NO circle. The state is the word.

Nothing in the header is inverted. No bare glyph carries meaning; the circle is always next to `ALF H`.

### 2.2 Footer (y=56), cells at x = 0, 32, 64, 96 = buttons A, B, X, Y in that left-to-right order

- A cell: page BUS. B cell: page ALF. X cell: page TEST. Each = circle + 3-4 letters.
  Circle: center (cellx+2, 59). Text at x = cellx+7. Text: `BUS`, `ALF`, `TEST`.
  Current page's circle FILLED (it is the active page), the other two hollow.
- Y cell: page action label, text at x=98, max 5 cols (ends x=128). Blank when Y does nothing
  (no label = no promise). Never a circle.
- While a test is RUNNING the whole footer is replaced by one line, x=0: `ANY PRESS: STOP`.

SPATIAL CALL-OUT (must verify on the panel): this assumes A and B are the left pair and X and Y the
right pair, and that the screen order A, B, X, Y matches left-to-right on the panel. ScopeApp and
OC_ui.h (A=UP, B=DOWN, X=UP2, Y=DOWN2) suggest it but nothing in the code states the physical
layout. If the physical order differs, reorder cells to match the metal, not the letters.
The two encoder presses have no screen legend on any page because they do nothing except as noted
under "any press stops" (they are presses, so they stop a running test).

## 3. Global control map

| Control | Turn | Press | Hold |
|---|---|---|---|
| Left encoder  | move focus between the fields on ALF and TEST (wraps). Nothing on BUS. Unlabelled. | stops a running test only; otherwise nothing, no legend | none |
| Right encoder | change the focused field's value. Unlabelled. | stops a running test only; otherwise nothing, no legend | none |
| A | - | go to BUS (footer: circle `BUS`) | - |
| B | - | go to ALF (footer: circle `ALF`) | - |
| X | - | go to TEST (footer: circle `TEST`) | - |
| Y | - | ALF page: `REARM`. TEST finished: `CLEAR`. else nothing | TEST idle: hold 1.0 s to START |

Turns are never labelled (house rule); the inverted field is the only hint, and a turn cannot commit
anything. Every labelled press is in the footer in its button's cell. While a test runs, A/B/X
presses are consumed as STOP, not as page changes.

Turning while Frozen on a capture row does nothing (see 5.3): a turn must never discard a record.

## 4. BUS page (live, no settings, no focus, no inversion)

Refresh the numbers at 10 Hz, not every frame, so digits do not shimmer.

Counter cell format: label padded to 5 cols + value right-aligned in 5 cols = 10 cols,
`printf("%-5s%5s", label, v)`. Value formatting (5 cols): n < 100000 -> `%5lu`; < 10,000,000 -> `%4luk`
(e.g. ` 123k`); else `  99M` style `%4luM` capped at 999M. Do not show a value you cannot fit.

```
y=12  OK       123k NACK       12
y=20  ALF        3  FEF        0
y=28  STUCK      1  RECOV      1
y=36  STALE      0  PAD mV 0/1
y=44  SDA 3312 1 SCL 3290 1
```
Exact placement:
- Row 12: `OK` at x=0 (cols 0-9), `NACK` at x=66.
- Row 20: `ALF` at x=0, `FEF` at x=66.
- Row 28: `STUCK` at x=0, `RECOV` at x=66 (stuck and recovered, as the brief names them).
- Row 36: `STALE` at x=0 (this is fef_stale; label it `STALE`, not `FEF STALE`, to fit); the sub-legend
  `PAD mV 0/1` at x=66 (cols 11-20, 10 cols; x=60 butted against the STALE value). It is a column key for the next row, not a value.
- Row 44: `SDA %4d %d` at x=0 (10 cols), `SCL %4d %d` at x=66 (10 cols). mV is the ADC pad read,
  right-aligned 4 digits (0..3300); the trailing digit is 0 or 1, the pad's logic level. If the pad
  read is unavailable, print `SDA  n/a` (worded), never blank.
- No frames, no inversion. A non-zero NACK/ALF/FEF/STUCK is not coloured (1-bit); it is simply a number.
- Footer: `oBUS` filled | `oALF` hollow | `oTEST` hollow | Y blank.

## 5. ALF page (settings: output and capture)

Focus: encL turn moves focus between the three fields (OUT, MIDI PAUSE, CAPTURE). encR turn changes the
focused value. Focused VALUE is inverted: `invertRect(vx-1, y-1, len*6+1, 9)`, value right-aligned to x=126.

```
y=12  ALF OUT 5V 1MS  [H]
y=20  MIDI PAUSE  [200 ms]
y=28  CAPTURE     [ARMED]
y=36  LAST  ALF
y=44  AGE 12s HOLD 120mV
```
- Row 12: label `ALF OUT 5V 1MS` (14 cols) at x=0; value right-aligned to x=126 (3 cols max): `OFF`, `A`..`H` (turn order: OFF, A, B ... H, wraps).
  Default `H` (per spec). Changing it writes the new output immediately; the old output returns to 0 V.
  The 5 V 1 ms pulse description lives in the label (it replaced the static row-20 line); `OFF` is the worded no-pulse state.
- Row 20: label `MIDI PAUSE`, value `50 ms` / `100 ms` / `200 ms` / `500 ms` / `1500 ms` (7 cols max). How long bus MIDI
  is held after an ALF (arbitration loss) before the cut frame is resent. Default `200 ms` (it was a fixed 1.5 s; a
  CSR early ACK cuts ~2% of frames and 1.5 s was an audible hung note). Turn stops at both ends (no wrap), applies
  at once, touches only bus MIDI (not SAVE/RECALL/query/broadcast). Persisted in the Debug app data (high nibble of
  the gap byte: choice+1, 0 = not stored = 200 ms) and loaded into PresetBus at boot by RestoreAppData, whether or
  not the Debug app is ever opened. PresetBus owns the value (`SetMidiPauseMs` / `MidiPauseMs`). A 2-9 ms random
  backoff is still added on top (it de-synchronises two masters that lost to each other at the same instant).
- Row 28: label `CAPTURE` at x=0; value at x=84 shows the actual STATE: `OFF`, `ARMED`, `FROZEN`.
  Turn: OFF <-> ARMED only. While FROZEN a turn does nothing (a turn must not discard evidence);
  the footer Y `REARM` is the only way out of FROZEN.
- Row 36: `LAST ` + cause word (<=10 cols, from the capture record, e.g. `ALF`, `STUCK`, `TEST`).
  With no record: `LAST NONE YET`.
- Row 44: `AGE ` + age + ` HOLD ` + holder:
  age < 100 s `%lus`; < 100 min `%lum%02lus`; else `>99m`. Holder `%4dmV` = median SDA mV during the
  hold (device-computed). If the record has no stable low level: `HOLD NONE`. Max line =
  `AGE 99m59s HOLD 3300mV` is 22 cols: therefore drop the space after `AGE` when age >= 10 min
  (`AGE99m59s HOLD 3300mV` = 21). With no record this row is empty (row 36 already says why).
  Age updates at 1 Hz.
- Footer: `oBUS` hollow | `oALF` filled | `oTEST` hollow | Y: `REARM` only while state is FROZEN
  (clears the record and re-arms; this is a press with a consequence, hence labelled). Otherwise blank.

## 6. TEST page

Four visual states: IDLE, HOLDING, RUNNING, DONE. The header (CAP state + ALF pulse circle) stays live
in all four, so a failure's capture freeze and ALF flash are visible as they happen.

### 6.1 IDLE (settings; focus on one of three fields)

```
y=12  COUNT       [100]
y=20  GAP         [1.5 s]
y=28  AUTO CAPTURE [ON]
y=36  RUN TIME ~1h02m
y=44  HOLD Y: SEND 100
```
- Fields at rows 12, 20, 28, values at x=84, inverted when focused. encL turn: focus; encR turn: value.
  COUNT: `100` / `500` / `2500` (default `100`; never persisted, see below). GAP: `1.5 s` / `0.25 s`. AUTO CAPTURE: `ON` / `OFF` (default ON).
  Values wrap-free: turning past an end stops (a stop is clearer than a wrap for 2-3 choices).
- Row 36 (derived, not focusable): `RUN TIME ~` + count*gap: `%lum%02lus` under 1 h, else `%luh%02lum`.
  2500 x 1.5 s = `~1h02m`; 2500 x 0.25 s = `~10m25s`; 100 x 0.25 s = `~0m25s`.
  If capture is FROZEN and AUTO CAPTURE is ON, replace this row with `REPLACES CAPTURE REC` (20 cols):
  starting would discard the record, and the start is the risky press, so say it before the hold.
- Row 44: `HOLD Y: SEND <count>` (`HOLD Y: SEND 100` ... `HOLD Y: SEND 2500`, 17 cols max). The count is always on the start line so a long run is never started by surprise. COUNT is NOT saved: every entry to the app starts at 100 (RestoreAppData ignores the stored byte; Resume resets it). This is the press legend; the footer Y cell also
  reads `START`.
- Footer: `oBUS` | `oALF` | `oTEST` filled | Y `START`.

### 6.2 HOLDING (Y is down, test not yet started)

Row 44 is replaced by a progress bar and `SEND <count>`:
- `drawFrame(0, 44, 64, 8)` and fill `drawRect(2, 46, fw, 4)` where fw = floor(60 * min(held_ms,1000) / 1000).
- Text `SEND 2500` at x=67, y=44 (9 cols max, ends x=121).
- Release before 1000 ms: the bar vanishes and row 44 returns to the idle text. Nothing is sent.
- At 1000 ms (still held): the test starts (RUNNING). Rows 12-36 and footer unchanged while holding.
- Timing: do NOT use the UI's EVENT_BUTTON_LONG_PRESS (fires at 500 ms, `kLongPressTicks`, too
  twitchy for a bus-writing action and gives a 0.5 s bar). Time the hold in the app by polling
  `OC::ui.read_deliberate(CONTROL_BUTTON_Y)` each tick (read_deliberate, not read_immediate: it
  stops a chord-held button from firing; see the comment in OC_ui.h). Ignore the 500 ms
  LONG_PRESS and the final LONG_RELEASE of the starting press.

### 6.3 RUNNING

```
y=12  o RUNNING  1234/2500      (circle FILLED)
y=20  [=========.........]      progress bar
y=28  ALF        12 OTHER       3
y=36  ELAPSED     12m34s
y=44  FAIL RATE 1.2 %
y=56  ANY PRESS: STOP           (footer replaces tab strip)
```
- Row 12: filled circle center (2,15) is wrong relative to text; use center (2, 15) = text mid y
  (12 + 3). Word `RUNNING` at x=10. `sent/total` right-aligned to col 20: `%lu/%lu` ends at x=126.
  Run-state is carried by the FILLED circle + the word.
- Row 20: `drawFrame(0,20,128,7)` and fill `drawRect(2,22,w,3)`, w = floor(124 * sent / total).
- Row 28: left cell `ALF` (label padded to 5, value right-aligned 5) at x=0 = ALF failures; right cell
  `OTHER` + 5-col value at x=66 = other errors. Same value format as BUS.
- Row 36: `ELAPSED` at x=0; elapsed right-aligned to col 20: `%lum%02lus` under 1 h, else
  `%luh%02lum%02lus` (max `99h59m59s` = 9 cols; label 7 + 9 = 16 cols, fine). 1 Hz.
- Row 44: `FAIL RATE ` + `%u.%u %%` (tenths) of (ALF+other)/sent. Before the first frame: `FAIL RATE NONE YET`.
- Footer line at x=0, y=56: `ANY PRESS: STOP`. Any press of any of the six buttons (A, B, X, Y, encL push,
  encR push) stops it. Encoder TURNS do not stop and do nothing. The stop acts on the button DOWN edge
  (poll `read_deliberate` for any of the six; the UI only emits PRESS on release), but only after all six
  have been seen released since start, so the still-held Y that started the test cannot stop it.
  The consumed press does not also change the page.
- No inversion anywhere on this screen.

### 6.4 DONE (result stays until cleared)

```
y=12  o COMPLETE  2500/2500     (circle HOLLOW)  or  o STOPPED  123/2500
y=20  ALF        12 OTHER       3
y=28  FAIL RATE 0.60 %
y=36  ELAPSED  1h02m34s
y=44  CAP FROZEN - ALF PAGE
```
- Row 12: hollow circle + `COMPLETE` (ran to count) or `STOPPED` (user stop), `sent/total` right-aligned.
- Row 20: same as RUNNING row 28.
- Row 28: `FAIL RATE ` + `%u.%02u %%` (hundredths, 2500 frames make 0.04 % meaningful). If zero failures
  print `FAIL RATE 0 % CLEAN`. If sent == 0 print `FAIL RATE NONE YET`.
- Row 36: `ELAPSED` + final elapsed, as RUNNING.
- Row 44, by capture state: FROZEN -> `CAP FROZEN - ALF PAGE` (21 cols, tells the user where the
  evidence is); ARMED -> `CAP ARMED, NO RECORD`; OFF -> blank.
- Footer: `oBUS` hollow | `oALF` hollow | `oTEST` filled | Y `CLEAR` (press: result dismissed, back to IDLE).
  A/B/X page navigation works here (the result is kept until cleared or a new test starts).
- Leaving the app mid-test (Suspend) stops it and the result is not shown on return (state returns to IDLE).

## 7. Severity checklist for the implementer (what a QA pass will look for)

HIGH
- Y label must only be shown when Y does something (`REARM` only when FROZEN; `CLEAR` only in DONE; `START` only in IDLE).
- A turn must never commit or discard: the capture row ignores turns while FROZEN; REARM is a labelled press.
- Hold-to-start must use the deliberate read and a self-timed 1.0 s; the starting press must not stop the test.
- Inversion only on focused field values (ALF rows 12/20/28, TEST rows 12/20/28). No other `invertRect`.

MEDIUM
- All states worded: `ALF OFF`, `CAP OFF/ARMED/FROZEN`, `NO PULSE OUTPUT`, `LAST NONE YET`, `HOLD NONE`, `FAIL RATE NONE YET`, `COMPLETE/STOPPED`.
- Pulse circle latch 400 ms (not 1 ms); verify it is visible when ALF fires once.
- Check the 21-col lines: ALF row 44 worst case (21), TEST row 44 (21), DONE row 44 (21).

LOW
- Header lacks the app name `DEBUG`; the cap state takes its columns. If the dev wants the name, drop
  `CAP ` to `ARMED/FROZEN/OFF` and put `DEBUG` there, but then OFF becomes ambiguous.
- Counters shown as `123k` lose precision above 99999; the console has the exact numbers.

## 8. Verify first (do not skip)

1. Dump the framebuffer (serial key that streams the 1 KB hex), decode to PNG, and check:
   a) r=2 `drawCircle` reads as a circle, hollow vs filled distinguishable (else use the 5x5 squares);
   b) footer circles at y=57..61 do not touch the glyphs at y=56..63;
   c) the `HOLD` word at x=104 and the progress frame at (0,44,103,8) do not overlap;
   d) worst-case strings fit 21 cols.
2. Physically confirm the A/B/X/Y order on the panel against section 2.2.
3. Confirm the Y hold (1.0 s) is comfortable with the dev and Oren; 1.0 s is a recommendation, 0.5 s is the UI default.
