# 200e bus: Studio H CSR acknowledges early on general-call frames (2026-12-04)

For the CSR's maker. Measured by the Xenomorpher (Teensy 4.1, 200e bus master at 100 kHz) with
its own ADC capture of SDA/SCL (1 MS/s per line, 10-bit, on the 3.3 V side of the board's
FDV303N level shifter), decoded with tools/buscap.

## What happens

The Xenomorpher sends a general-call bus-MIDI frame (address 0x00, then
`08 00 22 0F <status> 00 <d1> <d2> 00`). In about 2% of frames another device pulls SDA low
one clock early, at the 8th bit of the 0x0F command byte (where the master sends a 1), so the
master loses arbitration (LPI2C ALF). The device then holds SDA low with SCL high (over 50 ms,
until our recovery) and releases it after exactly one more SCL clock, which is how a receiver
releases its ACK. Reading: its bit counter is one clock ahead (once two ahead), as if it counted
an extra SCL edge.

Signature in every capture: SDA low at 297-323 mV (the Xeno's own driver reads ~166 mV; all
receivers ACKing together read ~6 mV), released after one recovery clock, STOP within 65-83 us.

## Isolation (frames from the Xeno, no other bus traffic)

Test frames, alternating: `08 00 22 0F 98 00 3C 64 00` (note-on, line A) and
`08 00 22 0F 88 00 3C 00 00` (note-off), general call.

| Bus configuration | Gap | Frames | ALFs |
|---|---|---|---|
| everything, CSR in (several runs incl. remote ON/OFF) | 1.5 s | 560 | 15 (2.7%) |
| CSR unplugged (two runs) | 1.5 s | 360 | 0 |
| CSR unplugged | 0.25 s | 2,500 | 0 |
| CSR plugged in | 0.25 s | 2,500 | 50 (2.0%) |

CSR in 65/3,060 vs CSR out 0/2,860: one-sided Fisher exact p ~ 1.7e-19 (the 2,500 vs 2,500
blocks alone: p ~ 7e-16). The rate does not depend on frame spacing (2.7% at 1.5 s, 2.0% at
0.25 s) or on MIDI content (the failing bit is in the command byte, before the MIDI bytes).
The CSR's remote-enable setting makes no difference (7/200 ON, 4/200 OFF).
Unplugging the 251e, 272e, 259e or 227e (one at a time) did not stop the faults. The WPM was
never on the bus. The 267e and 257e were not individually tested.

Of the 50 captures in the 2,500-frame block: 49 at bit 8 of 0x0F, 1 at bit 7 of the 0x22 source
byte; holder levels 310 mV (13), 313 mV (36), 316 mV (1).

Evidence: docs/bench-evidence/bulk-csrin/ (every capture: alfNNNN-dump.txt raw samples,
alfNNNN-decoded.txt), bulk-csrout/, csrin/, csroff/, csrout2/, isolation-README.md, and
csr-example-decoded.txt (one full decoded frame).
