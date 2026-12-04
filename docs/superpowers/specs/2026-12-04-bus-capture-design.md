# Bus capture: the Xeno records the 200e I2C lines around an ALF

Date: 2026-12-04. Owner: Oren. Status: approved direction ("Full ADC capture",
via the Arbiter; "do the capture tool as a spec and fan out subagents").

## Intent

The bus-stuck and byte-4 investigations need to know **who holds SDA (or
SCL) when our transmit loses arbitration (ALF)**, whether a third party
STARTs, and what our recovery clocks and STOP actually do on the wire. Today
that needs an oscilloscope. Oren wants the Xenomorpher to record the two bus
lines itself, on demand, and a Mac tool to decode the record.

Source requirements: `docs/bench-evidence/259e-byte4-fault.md` §5 and §7a.

## Facts this design rests on (settled 2026-12-04)

- SDA = Teensy pin 18 = A4 = pad GPIO_AD_B1_01 = ADC channel 6 (ADC1 and
  ADC2). SCL = pin 19 = A5 = GPIO_AD_B1_00 = ADC channel 5. Netlist
  `hardware/xenomorpher/2X0.Digital.2.0.netlist.txt:39-42`: each pin is the
  source of an FDV303N (Q1/Q2) with a 4k7 pull-up to 3.3 V; the drains are
  the 5 V bus. The Teensy side never exceeds 3.3 V; no divider is needed.
- Through the FET a module's low reaches the Teensy side within ~1 mV. Highs
  above ~2.3-2.5 V on the bus are invisible (the pin reads 3.3 V).
- Wire muxes both pads ALT3|SION (`WireIMXRT.cpp:426-427`, value 0x13), yet
  GPIO6_PSR bits 17/16 read 0 on an idle bus while LPI2C1 sees it idle
  (bench: `buscollide/06-end-q5E.txt:42-43`, `linnvref/01-before.txt:47-48`).
  **GPIO cannot read these pads while LPI2C owns them.** The ADC input is
  wired to the pad independent of the mux, so the ADC can (to be proven by
  bench gate G1).
- ADC1, ADC2 and ADC_ETC are unused on the Xeno (QTimer4 channel 3 + XBAR1 drive the CV ADC FlexIO trigger; the capture uses channel 0): `OC_ADC.cpp`'s
  built-in path runs only when `ADC33131D_Uses_FlexIO` is false; on the Xeno
  it is true (CV in uses the external MCP33131D over FlexIO2).
- The bus runs at 100 kHz (`PresetBus.cpp` `Wire.setClock(100000)`):
  10 us bits, 5 us half-bits.

## Goals

1. **Pad reads that work.** `pad_sda()`/`pad_scl()` (`PresetBus.cpp:151-152`)
   read the pads by a one-shot ADC conversion with a threshold, not
   GPIO6_PSR. The `b` "pads now" line also prints both voltages in mV. Its
   own commit, first. While a capture is running the ADCs belong to it, so
   the pad reads then return the newest ring sample instead of converting.
   Threshold: code above half of full scale (1.65 V) reads 1.
2. **Capture.** ADC1 samples SDA and ADC2 samples SCL **on the same
   trigger** (ADC_ETC, triggered by QTimer4), ~1 MS/s per line, DMA into a
   circular buffer of at least 4096 samples per line. Running costs no CPU.
3. **Triggers.** The ring freezes about 1 ms after a trigger:
   - `ALF`: our master transmit returned arbitration lost (the existing ALF
     detection in `PresetBus.cpp` near line 104);
   - `OWNTX`: the start of our next master transmit (one-shot, for bench
     references on a known frame);
   - `MANUAL`: now.
   The ring keeps everything before the trigger (about 3 ms at 1 MS/s), so
   the pre-trigger window (>= 200 us required) is always covered, including
   the latency between the ALF on the wire and our code seeing it.
   **The stop must not wait for the main loop**: after an ALF, `etx()`
   busy-waits up to `kAlfWaitUs` = 3 ms for the winner's STOP
   (`PresetBus.cpp` ~line 117), which would let the ring overwrite the
   pre-trigger window. So the 1 ms stop is enforced by a cheap
   `BusCap::Poll()` called inside that wait loop and from the bus poll, or by
   the DMA/timer itself; either way the record holds >= 200 us before and
   ~1 ms after the trigger.
   **Recovery record.** Our recovery (`bus_stuck_recover()` stage 2, the
   bit-banged clocks and STOP) runs >= 50 ms after an ALF, outside any 1 ms
   window. In ALF mode, after the ALF record freezes, the capture re-arms
   once with cause `RECOVER`, triggered at the start of stage 2 if it comes
   within 10 s; that record keeps ~200 us before and ~2 ms after. Each record
   is copied out of the DMA ring into its own slot (2 slots: ALF, RECOVER),
   so `~d` dumps both.
4. **Console.** Prefix `~` (`%` is the frequency counter's):
   - `~a` arm (ALF trigger), `~o` arm for the next own transmit, `~t`
     trigger now (arms first if needed), `~x` disarm;
   - `~s` status: armed?, cause and age of the last capture, actual sample
     rate and resolution, DMA/ADC overrun counts;
   - `~d` dump the last frozen capture (format below);
   - `~p` one-shot pad read: both lines, raw code, mV and 0/1.
   **Default disarmed at every boot**: with nothing armed the build behaves
   exactly as today (no ADC clocks enabled, no DMA running, no timer).
   Disarm stops the timer and DMA and leaves the pads untouched.
5. **Our own frame in the record.** When we start a master transmit, record
   the address byte and payload (up to 32 bytes) and the ring index at which
   it began, so the decoder can compare what we meant to send with what the
   wire shows.
6. **Mac decoder** `tools/buscap/buscap.py` reads a dump (file or stdin) and
   prints a timeline in microseconds relative to the trigger:
   - START, repeated START, STOP, with who most plausibly issued each
     (ours when it matches our frame's start, else "third party");
   - each bit, each byte in hex with its ACK/NACK slot;
   - SCL stretches (SCL held low longer than our 5 us half-bit plus a
     margin) and SDA holds (SDA low across SCL-high samples where our frame
     says 1, or across more than one ACK slot);
   - **the ALF bit index**: frame bit number (SCL rises since the last
     START), as byte n bit k, at the first place the wire differs from our
     frame and at the trigger;
   - "who drives" each low period by timing: master data (matches our
     frame), receiver ACK (one 9th-clock slot), other driver (SDA low where
     we sent 1, outside an ACK slot), clock stretch;
   - the low level of each low period: median mV over its settled samples,
     and, if a references file is given (`--refs refs.json`, from gate G3),
     the nearest reference label and its distance.
   Host tests with synthetic captures (`tools/buscap/test_buscap.py`,
   `python3 -m unittest`).

## Non-goals and anti-goals

- No hardware mod. (Two jumpers from pins 18/19 to free GPIO pins would
  allow a fast digital sniff; only if Oren asks.)
- No capture of the 5 V side, rise times, ringing or sub-us glitches: that
  stays with a real scope.
- No change to bus behaviour, timing or recovery. Arming must not change how
  we transmit. A capture never blocks the bus path; the freeze and the dump
  run from the main loop and the console.
- It must not disturb audio, USB or the CV ADC (FlexIO2, MCP33131D). No
  interrupt above the existing audio and bus priorities.

## Dump format (version 1; firmware and decoder share it exactly)

ASCII lines, `\n` endings:

```
BUSCAP 1
rate_hz=<int> bits=<8|10|12> vref_mv=3300 n=<samples per line> trig=<index> cause=<ALF|RECOVER|OWNTX|MANUAL>
t_ms=<millis at trigger> msr=<LPI2C1_MSR hex at trigger> overruns=<int>
tx=<hex bytes, address byte first, or -> tx_start=<index or -1> tx_end=<index or -1>
<n lines, oldest sample first: 6 hex digits = SDA code (3) then SCL code (3)>
END <n>
```

`~d` prints every filled slot in order (ALF, then RECOVER), each a complete
block from `BUSCAP 1` to `END`; the decoder handles several blocks per input.
For a RECOVER record `tx=` is `-` (recovery is bit-banged, not a Wire
frame) and the decoder reports clocks, STOP and line states instead of
comparing with a frame.

Indices are 0..n-1 in the dumped order (oldest first). Codes are raw ADC
results at `bits` resolution (mV = code * vref_mv / (2^bits - 1)). `tx_start`
is the index of the sample taken just before `Wire.endTransmission()` (before
its own wait for an idle bus, so our START may come much later); `tx_end` is
the index right after it returned, -1 if not yet returned or outside the
record. The decoder finds our START between the two by its address byte. Unknown `key=value` pairs are ignored by the decoder
(forward compatible).

## Decisions left to the builder

- ADC clock source, sample time and resolution: the fastest setting that
  completes both conversions inside the trigger period at ~1 MS/s, 10-bit
  preferred, 8-bit if needed. Show the arithmetic in the report; record the
  actual values in the dump header.
- How ADC_ETC pairs ADC1/ADC2 (sync mode) and how DMA moves the pair; one
  DMA channel (Teensy `DMAChannel`) preferred.
- Where the ALF trigger hooks in, and how the 1 ms post-trigger stop is
  done (a timestamp checked from the bus poll is fine; record the actual
  post-trigger sample count via `trig`).
- Thresholds in the decoder (logic 0/1 with hysteresis, settle samples).

## Pure logic to host-test (firmware)

Ring index arithmetic, freeze bookkeeping (trigger index, post count,
oldest-first unwrap), the dump formatter and the pad threshold live in a
header with no hardware access (`src/BusCapCore.h`), tested by
`test/test_buscap_core.cpp` through the existing `run-host-tests.sh`.

## Bench reference plan (needs an Arbiter grant; no bench before it)

- **G1 idle**: `~p` on an idle bus reads 1/1 and ~3.3 V on both lines; `b`
  "pads now" reads 1/1. Proves the ADC sees a pad muxed to LPI2C.
- **G2 our own low**: `~o` then a known frame we send (the standing
  `W04002214FF`, polling on). The decoder must reproduce our bytes
  exactly; its low periods during our data bits give **our driver's low
  level** under the real bus load.
- **G3 module ACK**: the same capture contains the receivers' ACK slots:
  their low level is the **C8051 reference**. Save G2/G3 values as
  `refs.json` (`{"label": mV}`).
- **G4 no harm**: armed for 10 minutes with LinnStrument bus traffic: the
  `etx`/`alf`/`stuck` counters rise no faster than disarmed, and audio
  shows no new xruns.
- **G5 real event**: armed on ALF during the byte-4 reproduction; dump, then
  decode with `--refs`.
- Before and after: the usual `Qp`, firmware hash and console-lock rules.
