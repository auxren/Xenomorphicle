# 200e bus-stuck events — phase 1 findings (2026-12-03)

## Symptom
- adde94ae session: `stuck=4 recovered=0`, `frames dropped=4` (4x `DROPPED arg=3`),
  `loop_max=121006 us`. Repro on 808d4ca8: `stuck=2 recovered=0`, `dropped=2`,
  `loop_max=121017 us`. Both with the X+Y chord, then Linn Mono bus notes
  (general-call cmd 0x0F frames). A 272e (0x5E) froze in the first session
  (no QUERY reply, Remote dead) until a case power cycle.
- Module survey (bus-midi-0x0F-module-survey.md): the frame CONTENT is ignored
  by every module but the 259e, so content is not the mechanism.

## What the code does
- `bus_stuck_check()` (PresetBus.cpp ~1444): "stuck" = LPI2C BBF set for 3 s
  with no slave ISR activity, no ring RX and no card transfer. With
  BUSIDLE = 250 us (Wire setClock 100 kHz), BBF only stays set while SCL or
  SDA is not idle-high, so each event is >= 3 s of a line held low (or a
  bus that never goes idle) with nothing addressed to us.
- `bus_stuck_recover()`: `stuck++` on entry; `recovered++` only if BBF is
  clear right after stage 1 (master reset) or stage 3 (9 SCL pulses + STOP,
  open-drain). `recovered=0` every time => the line was still held after
  our 9 pulses. A slave holding SCL low (clock stretch) cannot be freed by
  pulses; a slave holding SDA mid-byte usually can. So: most likely SCL
  held low by a module for >3 s.
- The count stopped at 4 / 2, so the hold ended on its own each time (a
  continuous hold would re-trigger every 3 s).
- Our own TX (`pump_midi_tx` -> `Wire.endTransmission`) checks BBF in
  `tx_gate_open()` first, but Teensy's `endTransmission()` -> `wait_idle()`
  waits up to 16 ms if BBF is set by the time it runs (a module START in the
  gap), then calls `force_clock()`: it switches SDA/SCL to plain GPIO
  OUTPUTS (push-pull, not open-drain), drives them high and toggles SCL up
  to 9 times, regardless of another master mid-frame. On a multi-master
  bus that corrupts a module's transaction and fights a device pulling low.
  `endTransmission()` then has a further 50 ms timeout loop (with
  PINLOW = 15 ms). These two waits are the likely source of loop_max
  ~121 ms.
- MIDI TX error path: any non-zero endTransmission result is retried on the
  next Task() pass, up to 100 times, with no counter by error code.

## Hypotheses (not yet tested)
- H1: a module (likely the 272e) hung with SCL held low (8051 SMBus with SI
  pending, firmware not servicing it), producing the 3 s stuck windows; the
  272e freeze and the stuck events are the same event seen from both ends.
- H2: what put it there is our `force_clock()` (via wait_idle) clocking or
  driving the bus during that module's own transaction, or a collision
  where both started a frame (module replies start 04, ours 08).
- H3 (weaker): the X+Y chord's 0x14/0x16 broadcast, not the MIDI frames.

## Evidence still needed (instrumentation, no behaviour change)
1. Per-stuck-event log: millis, MSR, SCL/SDA pad levels (IOMUXC SION read),
   last frame we sent and its ms, last RX frame and its ms.
2. endTransmission result counts by code (0/2/4/5) for every master TX path,
   max duration in us, and how often BBF was already set on entry (the
   wait_idle / force_clock path).
3. Controlled retest with the 272e watched (QUERY 0x5E before/after), stop
   at the first stuck increment. Separately: chord only, then Linn bus
   notes only, to split H3.
