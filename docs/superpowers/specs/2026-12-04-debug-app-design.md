# Debug app: 200e bus tools on the panel

Date: 2026-12-04. Owner: Oren. Status: approved ("Yeah that sounds good").

## Intent

The 200e bus hunt (Studio H CSR early ACK, docs/bench-evidence/CSR-early-ACK-report.md) used
console-only tools. Oren wants them on the panel in a new full-screen app named **Debug**, plus a
scope-trigger output on arbitration loss (ALF), so he can catch the CSR's SCL glitch on a scope and
rerun the CSR test (e.g. on Doug's busboard) without a laptop.

## Goals

1. New full-screen app **Debug** in the app list (all T41 builds, PRESET_BUS).
2. **Bus page (live):** counters (etx ok, NACK, ALF, stuck/recovered, FEF, fef_stale), SDA/SCL pad
   levels in mV and 0/1 (ADC pad read), ALF trigger setting, capture state.
3. **ALF trigger output:** Off or output A..H, default **H**. On every ALF (the existing detection in
   PresetBus etx(), and the stuck-recovery start) the chosen output goes to **5 V for 1 ms**, then 0 V.
   Written on the next output update (core ISR, ~60 us), not from the bus path. Latency <= ~60 us is
   acceptable (scope pre-trigger). Other outputs stay at 0 V while the app runs.
4. **Capture on the panel:** arm on ALF / off; shows the last record's cause, age and holder level
   (median SDA mV during the hold, computed on device from the frozen record: the lowest stable SDA
   level in the post-trigger window). Full dump/decode stay on the console + tools/buscap.
5. **Test page:** send the two known test frames, alternating
   `08 00 22 0F 98 00 3C 64 00` (note-on line A) and `08 00 22 0F 88 00 3C 00 00` (note-off),
   general call, through the existing raw-frame path. Count 100 / 500 / 2,500; gap 1.5 s / 0.25 s.
   Live: sent, ALF failures, other errors, elapsed. **Hold-to-start** (a long press), any press stops.
   The capture is armed automatically during a test if the user chose so (setting, default on).

## Rules / anti-goals

- The bus capture moves from console-only to every T41 PRESET_BUS build, still **disarmed by
  default**; disarmed must remain today's behaviour (no clocks, DMA, timer, heap).
- Leaving the app (Suspend) stops a test, switches the trigger off, disarms the capture.
- The test sender sends only those two frames, only after hold-to-start; never anything else.
- No change to bus timing or what we transmit outside the test.
- House UI grammar (128x64, ux-reviewer): inversion only for focus; every state worded.
- Hot paths not FLASHMEM; app UI may be FLASHMEM per src/OC_flashmem.h rules.

## Left to the builder

Exact page layout (ux-reviewer spec first), encoder/button mapping, how the app drives the DAC
(follow LinnStrumentApp / IO::Write patterns), where the 1 ms pulse timer lives, the holder-level
helper (pure, host-tested), the test-sender state machine (pure, host-tested: pacing, counts,
stop, hold-to-start), persistence of the app settings (trigger output, gap, count) in app data.
