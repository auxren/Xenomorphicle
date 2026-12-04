# bench-1204b (2026-12-04, grant G-bench1204b)

Build 2884ff17 T41_console, sha256 e60a4b50612a033b3ac661a4859925fb753363e91cd839457bda72c0ca3c4e90.
Qp byte-identical before, after the flash and at release (00-before, 01-after-flash, 09-end).

- G1: ADC pad reads 1/1 at 3290-3300 mV with the pads muxed to LPI2C (0x13); GPIO PSR still 0.
- G2: g2-dump.txt = attempt 1, Wire error 5 from a stale LPI2C MSR.FEF, nothing on the wire.
  g2b-dump.txt = attempt 2, decoded exactly (00 04 00 22 14 FF, all ACK, STOP +726 us).
- refs.json: Xeno SDA low 166 mV, Xeno SCL low 265 mV, GC ACK (all modules in parallel) 6 mV.
- alf1-dump.txt / alf1-decoded.txt / alf1-b.txt: Captain MIDI bus-MIDI frame (cmd 0x0F) lost
  arbitration at frame bit 43 = byte 4 bit 7; another driver held SDA low at ~300 mV with SCL
  high for >50 ms; recovery clock 1 read SDA 0, clock 2 read 1, STOP at +68 us.
  Reading [inferred]: one receiver ACKs one clock early and holds until the next SCL edge.
- Tune: global table (Captain tune visible in Linn), Clear removes it everywhere, a local
  save keeps a held Linn note.
- t at release: xrun=28, loop_max 217 ms (morning 10 / 68 ms): not attributed; needs an
  armed-only soak.

## q<addr> references (second box)

q5E, q5C, q28 with the capture armed (q*-dump/decoded). q5E/q5C are general-call frames, so every
module ACKs together (3-13 mV, same as the GC aggregate); q28 went to 0x50 and was NACKed. No
single-module low level was obtained, and no module replied within the 1 ms record. [inferred] The
~300 mV holder fits a 3.3 V device behind its own FET shifter (the Xeno itself reads 166 mV) better
than a 5 V C8051 pulling directly: [withdrawn by docs/bench-evidence/g251e: not the 251e]. Needs a capture of one
module transmitting alone.
