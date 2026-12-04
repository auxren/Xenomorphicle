# bus-recovery-stop: review of c6036e99 and re-review of f3e4b5bd

Branch `bus-recovery-stop`. Host-only review. Nothing was flashed and no source was edited.

## Re-review of f3e4b5bd (`git diff c6036e99 f3e4b5bd`)

**Verdict:** all three findings are fixed, and the fix adds no new defect that blocks the merge.
`run-host-tests.sh` passes 77 suites, and `test_bus_release` passes 2253 checks with 0 failures.

| Finding (c6036e99) | Status | Evidence |
|---|---|---|
| High: open-loop SCL, so a stretched ACK clock gave a false `stop_ok` | Fixed | `RaiseScl` (BusRelease.h) is used in `ReleaseSda` and in every attempt. A STOP counts only when a read sees SCL high and SDA high. When SCL never rises, SDA is released under a low clock and the attempt returns `stop=false`. |
| Medium: a START from another master right after our STOP was read as "held", and its frame was cut | Fixed | The settle poll returns on the first read with SCL high and SDA high, starting at us=0 with no wait first. |
| Medium: the 1.5 s pause gated every sender | Fixed | `midi_pause` is checked only in `pump_midi_tx` (PresetBus.cpp:1697). `backoff` is back to `Backoff()` (2-9 ms) at :128. |
| Low: `last_stop_us` was not stamped after the stage-2 STOP | Fixed | PresetBus.cpp:1578 |

**Do the tests catch the old code?** I compiled the new `test_bus_release.cpp` against the c6036e99 `BusRelease.h`. It gives 3 failures, one from each new test:
- waits_out_stretch, line 213
- stretch_forever_fails, line 221
- leaves_a_fast_start_alone, line 231

**Scratch model.** This is a C8051 receiver with software ACK (EHACK=0). It stretches 200 us on the bit-8 fall, then drives ACK.
- Against the new `ClearToStop`: `stop_ok=1 clocks=1 real_stops=1 starts=0`, and the bus ends released. Before the fix it reported `stop_ok=1` with `real_stops=0` and SDA stuck low.
- With a 30 ms stretch, longer than the 25 ms bound: `stop_ok=0`, no false STOP and no START.

**Can an attempt create a START?** No.
- SDA is pulled low only after we drive SCL low.
- SDA is only ever released while SCL may be high.
- The early-exit path (`RaiseScl` fails) releases SDA while SCL is held low, which is no condition at all.

### Residual items, none blocking (Low)
1. **Stretches longer than 25 ms are not recovered.** If a receiver stretches past 25 ms, for example a 259e with interrupts off for the ~100 ms of a card transfer (Buchla_FW 259e-CODE-REVIEW R2), it ACKs after we hand the pads back and holds SDA low again. This is reported honestly as `stop_ok=0`, and the next recovery comes 3 s later.
2. **`bus_stuck_recover()` can block `loop()` for a long time.**
   - Worst case is about 28 x 25 ms, roughly 0.7 s, if a device stretched just under 25 ms on every clock.
   - The usual worst case is 25-50 ms, when SCL is held for good.
   - Recovery is rare, so this is acceptable.
3. **A rise slower than `kSettleUs` (10 us) still costs one extra attempt.** The extra attempt runs on a bus that has already been freed. It is harmless unless a 272e STARTs into it, which needs a rise slower than 10 us. A scope check of SDA rise time on the loaded bus would settle this.
4. **The settle poll reads SCL and SDA separately.** The two reads are not atomic, so in principle SCL could fall between them. The gap is a few tens of ns, so this is negligible.
5. **Model gap.** `test_clear_to_stop_waits_out_stretch` models a receiver that ACKs at the fall (hardware ACK). The ACK-after-stretch case (EHACK=0) is covered only by the scratch model, not by a committed test. Adding it would be cheap.

## Original findings on c6036e99 (summary)
- **High:** the STOP was open-loop on SCL. A C8051 receiver that stretched the ACK clock made `ClearToStop` release SDA under a low SCL, report `stop_ok=1`, and leave SDA held by the ACK.
- **Medium:** a START another master fired within the 5 us settle was read as "still held", and the next attempt cut that frame in its address phase.
- **Medium:** the 1.5 s ALF pause sat in the shared `tx_gate_open()`. It broke the give-up budgets of:
  - Cal Routine sends (1 s)
  - the USB bridge MOD_XFER (1 s)
  - master BACKUP/RESTORE/QUERY sends (2 s, so a present module could be dropped from a persisted scan)
  - the X+Y chord (an ALF on tries 5-11 failed)
  - QUERY-reply latency
- **Low:** `last_stop_us` was not stamped after the stage-2 STOP.
- **Not a problem:**
  - The SDA read path (`digitalRead` with SION) is valid.
  - A slow rise can only cause a false "held", never a false STOP.
  - The ALF limbo logic did not regress.
