# Oscillator Tune bench verification (G-osctune, 2026-12-04)

Build db417ec0 T41_console, sha256 c8f800573d71408a41630e4607158b67a04145dcd22f0390cc501e4a6c815928.
Calibration backup: ~/Documents/Xenomorpher-calibration-backups/2026-12-04_d7cf5868/ (COMPLETE).
Qp byte-identical before the flash, after it, and at release (00-before, 01-after-flash, 09-end).
No DMM: levels were read through the Xeno's own calibrated CV inputs (console `v`, verify ~0.5 mV).

| Check | Evidence | Result |
|---|---|---|
| (a) Linn Pitch 1.2 V/oct, output A -> CV in 1 | 02-pitch-octaves.txt (mv1) | C1/C2/C3 = 0.6 / 1200.8 / 2401.0 mV: 1200.2 mV/oct. PASS |
| 10 V cap, gate B -> CV in 2 | 03-gate-10v.txt (mv2) | 10006.5-10007.6 mV. PASS |
| (b) Tune on a 258 (Oren, by ear) | A off the 100 mV grid afterwards (5897.1 mV) | PASS |
| (c) Preset recall keeps the table | local V29/N29 and N00 (pre-tune slot) then A16 | tuned 0 V = 64.8 mV kept (untuned 0.6). PASS |
| (d) Quadrants survives a tune | - | skipped (Oren) |
| (e) Cal Routine then reboot | - | not run (no CAL-WRITE) |

Found: a local preset SAVE dropped the LinnStrument app's held note (A 6769.6 -> 64.8 mV).
Root cause: the save's config handback sends RESUME, and AppLinnStrument::Resume() released
all notes. Fixed on branch tune-auto (4af0315a, b178b034); not yet bench-verified.
