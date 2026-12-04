# buscap: decode a Xenomorpher 200e-bus capture

The Xenomorpher samples SDA (pin 18) and SCL (pin 19) with its two ADCs around
an ALF and dumps the ring on the console (`~d`). `buscap.py` turns that dump
into a timeline. Spec: `docs/superpowers/specs/2026-12-04-bus-capture-design.md`.

```
python3 tools/buscap/buscap.py capture.txt [--refs refs.json]
cat capture.txt | python3 tools/buscap/buscap.py - --refs refs.json
```

Python 3 standard library only. A dump may hold several `BUSCAP 1` blocks (ALF
then RECOVER); text outside blocks (console echo) is ignored, unknown
`key=value` header pairs are ignored, `END n` is checked against `n` and the
line count. Exit code 2 and a `buscap:` message on a bad dump.

`refs.json` is `{"label": mV}`, the low levels measured at gates G2/G3, e.g.
`{"ours": 60, "c8051": 250}`. Each low period then also prints the nearest label
and its distance in mV.

## Reading the output

Times are microseconds relative to the trigger sample (an edge is stamped with
the first sample showing the new level). Per block:

- START / repeated START / STOP. A START is "ours" if it is the first one between `tx_start`
  (just before `Wire.endTransmission()`, which may then wait for an idle bus) and
  `tx_end` (right after it returned) whose address byte equals the first byte of
  `tx=`; if none matches the note says "our frame not found on the wire". Other
  STARTs are "third party" (with no own frame in the record the origin is
  "unknown").
- Every byte in hex with ACK or NACK; byte 0 also as 7-bit address and R/W.
- `SCL stretch`: SCL low longer than 5 us half bit + 2 us margin (the measured
  length carries about +1 sample of comparator/RC delay).
- `SDA held low by other driver`: SDA low across the SCL-high of a bit where
  our frame says 1, from the slot start to the release.
- **ALF bit index.** Frame bit b counts SCL rises since the last START, from 0.
  It is printed as `byte b//9 bit b%9`: bits 0..7 are the data bits MSB first,
  bit 8 is the ACK slot. Example: byte 1 bit 0 is frame bit 9. It is reported at
  the first place the wire differs from our frame (`FIRST MISMATCH`) and at the
  trigger (`at trigger`, the bit slot the trigger sample falls in).
- Every SDA low period, split at bit slots, with who drives it:
  `master data` (matches our frame), `receiver ACK` (the 9th-clock slot),
  `other driver` (SDA low where we sent 1, outside an ACK slot),
  `other master data` (after we lost arbitration, or in someone else's frame),
  `clock stretch` (SCL low period), plus median settled mV and the nearest ref.
- RECOVER records (`tx=-`): clocks counted, SDA read at each, STOP, final line
  states (and a warning if SDA is still held low). The SCL rise that opens the
  high phase in which the STOP happens is STOP set-up, not a clock.

Logic thresholds are the I2C levels for 3.3 V: low below 1000 mV, high above
2300 mV, hysteresis in between. A level must hold at least 2 samples (and at
least 1 us) or it is a glitch and is absorbed. Bits are sampled at the SCL rise.

## Sample output (synthetic: we send `08 00 22 14 FF`, another master wins bit 4)

```
== block 1: cause=ALF rate=1000000 Hz trig=2978 n=4096 bits=10 ==
our frame: 08 00 22 14 FF
     -78.0 us  START (ours)
     -78.0 us  SDA low 5.0 us  START hold: master (START); median 61 mV; nearest 'ours' (+1 mV)
     -73.0 us  SDA low 10.0 us  byte 0 bit 0: master data; median 61 mV; nearest 'ours' (+1 mV)
     ...
     -33.0 us  SDA held low by other driver from frame bit 4 for 12.0 us (we sent 1); median 119 mV; nearest 'third' (-1 mV)
     -33.0 us  SDA low 10.0 us  byte 0 bit 4: other driver; median 119 mV; nearest 'third' (-1 mV)
     -27.0 us  FIRST MISMATCH at frame bit 4 (byte 0 bit 4): we sent 1, wire is 0 (another driver holds SDA low)
      +0.0 us  TRIGGER (ALF)
      +0.0 us  at trigger: our frame, frame bit 7 (byte 0 bit 7)
     +13.0 us  byte 0 = 0x06 ACK   (addr 0x03 W)
     ...
-- summary --
ALF bit index: frame bit 4 = byte 0 bit 4 at -27.0 us (we sent 1, wire 0)
at trigger: frame bit 7 (byte 0 bit 7)
hold: -33.0..-21.0 us (12.0 us) 119 mV; nearest 'third' (-1 mV)
```

## Tests and synthetic captures

```
cd tools/buscap && python3 -m unittest -v
python3 tools/buscap/synth.py clean|alf|stretch|thirdparty|recover   # prints a dump
```

`synth.py` builds waveforms with realistic levels (our driver ~60 mV, a C8051
~250 mV, a third party ~120 mV, highs 3300 mV with an RC rise through 4k7),
noise, glitches, and any sample rate or 8/10/12-bit resolution.

## Bench reference plan (needs an Arbiter grant; Qp before and after)

Console prefix is `~`: `~a` arm for ALF, `~o` arm for our next transmit, `~t`
trigger now, `~x` disarm, `~s` status, `~d` dump, `~p` one-shot pad read.

- **G1 idle.** `~p` on an idle bus: both lines 1 and about 3300 mV. `b` "pads
  now" also 1/1. Proves the ADC sees a pad muxed to LPI2C.
- **G2 our own low.** `~o`, then send the standing frame `W04002214FF` with
  polling on, then `~d` and decode. The bytes must match exactly; the `master
  data` lows are our driver's level under the real bus load.
- **G3 module ACK.** The same capture holds the receivers' ACK slots: their
  `receiver ACK` low is the C8051 reference. Write the G2/G3 medians to
  `refs.json` (`{"ours": <mV>, "c8051": <mV>}`).
- **G4 no harm.** `~a` armed for 10 minutes with LinnStrument bus traffic; the
  `etx`/`alf`/`stuck` counters must rise no faster than disarmed, and audio
  shows no new xruns. `~s` shows overruns; `~x` when done.
- **G5 real event.** `~a` armed during the byte-4 reproduction; after the ALF
  `~s`, then `~d`, then `buscap.py dump.txt --refs refs.json`. The ALF block
  gives the bit index and who held SDA; the RECOVER block shows our clocks, STOP
  and the final line states.
