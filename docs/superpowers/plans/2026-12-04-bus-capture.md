# Bus capture Implementation Plan

> For agentic workers: subagent-driven. Spec: `docs/superpowers/specs/2026-12-04-bus-capture-design.md` (binding; read it first).

**Goal:** the Xeno records SDA/SCL with its two ADCs around an ALF (and its recovery), dumps the record on the console, and a Mac tool decodes it.

## Global Constraints

- Branch `bus-capture` off origin/main d7eb8349. Brief commit messages, no trailers (no Co-Authored-By, no Claude-Session).
- Host tests: `bash software/test/run-host-tests.sh` (all suites must pass); firmware: `cd software && pio run -e T41 -e T41_console` must build.
- Default disarmed at boot; disarmed = today's behaviour (no ADC clocks, no DMA, no timer).
- Never block the bus path; no change to bus timing, recovery, or what we transmit.
- Never FLASHMEM hot paths (ISR, the etx() ALF wait loop, Poll()); boot/console-only code may be FLASHMEM (see `src/OC_flashmem.h` rules: FLASHMEM functions need external linkage).
- Dump format version 1 exactly as in the spec.
- No bench, no flashing. Implementers never dispatch subagents.

## Task 1: pad reads by ADC (spec Goal 1)

Files: `software/src/PresetBus.cpp` (pad_sda/pad_scl at ~151, "pads now" print at ~2098), new `software/src/BusCapCore.h` (pure: `PadBit(code, bits)` threshold and mV conversion), new `software/test/test_buscap_core.cpp` (wire into run-host-tests.sh the way other suites are).
One-shot conversion on ADC1 (channel 6 = SDA pin 18, channel 5 = SCL pin 19) without changing the pad mux; enable the ADC1 clock gate on first use. Keep the "pads raw" line. Its own commit.

## Task 2: capture firmware (spec Goals 2-5, dump format, recovery record)

Files: `software/src/BusCapCore.h` (ring/freeze/unwrap/dump formatter, pure, host-tested), new `software/src/BusCapture.h/.cpp` (ADC1+ADC2, ADC_ETC sync from QTimer4, DMA ring, slots, Poll, triggers), hooks in `PresetBus.cpp` (etx(): own frame + OWNTX; ALF branch incl. Poll() inside the 3 ms wait; bus_stuck_recover() stage 2 start = RECOVER; pad reads use the newest sample while running), console `%` commands in `software/src/Main.cpp`.

## Task 3: Mac decoder (spec Goal 6)

Files: `tools/buscap/buscap.py`, `tools/buscap/synth.py` (synthetic capture generator), `tools/buscap/test_buscap.py` (`python3 -m unittest` from tools/buscap), `tools/buscap/README.md` (usage + the bench reference plan steps G1-G5 commands).
Synthetic cases: a clean frame we sent with ACKs; a receiver ACK; an SCL stretch; a third-party START mid-frame; SDA held by another driver where we sent 1 (ALF) with the expected bit index; a RECOVER record (clocks + STOP); noise; two blocks in one input; unknown header keys ignored; `--refs` nearest-label.
