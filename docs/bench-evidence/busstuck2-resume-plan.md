# G-busstuck2 — resume plan (draft, for when Oren is back)

State left 2026-12-03 ~16:45: Xeno on b995d21b (diagnostics), console unlocked,
Qp identical to the 12-01 baseline. 272e (0x5E) silent, not power-cycled.
Bus quiet. 259e (0x28) and 251e (0x5C) answer QUERY.

Image to flash first (only if the arbiter and Oren approve; it adds raw pad
diagnostics only): /Users/oren/Documents/xeno-busstuck-9189edda/T41_console-busstuck-9189edda.hex,
sha256 886aec6c77c2458b30da91fb9071b54c7af047f5bc3c6dc970c4a8476d9fa221,
'git=9189edda', 852992 bytes, first record :0200000460009A.
Otherwise stay on b995d21b and ignore the pad fields.

Stop rule for every step: the first increase of `stuck` or `dropped`, or any
module oddity (no QUERY reply, Remote dead, LEDs frozen). Stop, send nothing
more, read `b` (stuck ring included), save evidence, tell the arbiter and Oren.
Never power-cycle before the evidence is captured.

0. Oren, before anything: note the 272e's LEDs (frozen pattern / off).
   Optional, only if the arbiter grants them, before the power cycle (see
   272e-halt-paths.md, "next freeze"):
   a. an address-only probe of 0x5E (START, 0x5E<<1, STOP; no data byte).
      NACK = the 272e switched its own-address ACK off (BACKUP/RESTORE/SAVE
      busy-wait family); ACK = main-loop wait with AA on (tuner wait family).
   b. Oren scopes 272e P2.5/P2.6 (continuous bursts = FM-tuner tune wait)
      and P0.6 (stuck low = panel-interrupt wait).
1. Oren power-cycles the case (Xeno stays on USB; it does not reboot).
2. Identify the 272e image: `q5E` three times (4th reply byte always FF =
   stock family; varying bytes starting A5 5A = diag/probe build), and Oren
   holds Remote for a fresh 0x13 version frame (the Modules app caches the
   version per address, so a shown 31.0C1 may be from 2026-10-20). Key code 23
   is a hard halt in every image except 31.0C1 and 32.rc.1. Compare with 272e-halt-paths.md: if the image has the key-23
   hard-halt path, record that before going on.
3. If flashing 9189edda: t/Qp/b, `xeno_flash.py <hex>` (exactly one
   argument), silent t then one pew!, Qp byte-identical. Read `b`: the
   `pads raw:` line on an idle bus tells which source reads 1/1.
4. Re-baseline: `q5E`, `q5C`, `q28` (read-only). Expect all three to answer.
   If 5E is silent right after the power cycle: STOP, that is a boot hang.
5. Chord only: Oren holds X+Y once (0x14, then 0x16). Wait 60 s, `b`, then
   `q5E` and Oren presses the 272e Remote.
6. Bus notes only: Oren opens the LinnStrument app, sets Pitch to = Bus A.
   `linn_mpe_script.py octaves`, then `poly`, then `bend`, ~40 note-ons; `b`
   every 60 s for 5 min; then `q5E` and Remote. Frames only
   08 00 22 0F E8 00 00 40 00 and 08 00 22 0F 98 00 NN 64 00.
7. Oren sets Pitch to = CV. Final `b` and Qp. DONE to the arbiter with the
   stuck ring, etx counters (bbf_at_entry is the force_clock path), and the
   272e result per step.

What each outcome means:
- Stuck/freeze in 5 only: the chord's 0x14/0x16 broadcast, not bus MIDI.
- Stuck/freeze in 6 only: bus MIDI traffic. Check bbf_at_entry and max_us: if
  bbf_at_entry > 0 the Teensy Wire force_clock path ran; that is the first fix
  (gate on BBF ourselves and never call endTransmission on a busy bus, or
  replace force_clock with an open-drain-only, no-clock wait).
- 272e freezes with bbf_at_entry = 0 and no stuck event: the frame reaching
  the 272e is the trigger (see 272e-halt-paths.md for the paths).
- Nothing in 25 min: the earlier events needed longer play or the panel;
  repeat 6 with Oren playing the LinnStrument for 10 min.

Lead mechanism after the 272e survey [hypothesis]: a frame cut off mid-way
(e.g. by a 3 s stuck event) leaves orphan bytes in the 272e's receive ring;
later bus-MIDI frames are then parsed from the wrong offset and can read as
RECALL (unbounded FM-tuner wait, 0x6F94-0x6FBF) or SAVE/0x07/0x08/BACKUP/
RESTORE (unbounded waits at 0x884E, 0x5D1A, 0x5E64). If true, the order is:
stuck event first, freeze later, and the fix on our side is to never leave a
frame half-sent (and to understand what holds the bus for 3 s).
