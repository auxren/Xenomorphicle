# 272e bus collision: handoff for a Buchla_FW session (2026-12-03)

Image under test: **272e 31.0C1** (the 200e app shows it; the fresh 0x13 frame starts "31.").
Peer: Xenomorpher (Teensy 4.1, LPI2C), sending bus-MIDI general-call frames
`08 00 22 0F 98 00 NN 64 00` while the 272e's Remote is held.
Full analysis: `272e-collision-path.md` (static disassembly, subagent, address-level).
Bench evidence: `busstuck2/`, `busstuck3/`, `buscollide/` (all in this folder).

Tags: [bench] seen on hardware today, [verified] read in the 31.0C1 code,
[inferred] reasoning not yet proven.

## What happens on the bench

1. **The collision.** A 272e frame and a Xeno MIDI frame START together, and the Xeno loses
   arbitration (LPI2C ALF) [bench, 3+1+4 times across three runs]. Both use general call 0x00,
   so the count byte decides who wins. The 272e's 0x04-count notify frames (`[04 22 5E 03 FF]`,
   which the Xeno logs as LOAD_ACK) beat our 0x08 [inferred].
2. **The bus is held mid-byte.** In all 3 collisions under Xeno 7d196871, once the Xeno took
   the pins as GPIO, **SDA read low and took 3 SCL clocks to release** (`pulses=3`)
   [bench, `buscollide/05-run-bfinal.txt`].
   * The Xeno's own slave is not the holder: the pins were GPIO at that point, and the slave had
     no unread byte (SSR=03005004, RDF=0).
   * Some module was stopped mid-byte, driving SDA low. The 272e is the likely holder [inferred].
3. **The 272e goes deaf.** After 3 collisions, each recovered within 103 ms with a clean STOP:
   * its panel is alive;
   * it still sends (one Remote hold produced 2 frames from 5E);
   * it no longer answers QUERY (`NO_RESPONSE`) [bench, `buscollide/06-end-q5E.txt`,
     `08-alive-after-remote.txt`].
4. **Hard freezes.** Under older Xeno builds, the recovery took 6 s and its "STOP" was really a
   START+STOP. Then the 272e froze completely: panel dead, LEDs frozen, power cycle required
   [bench, three times, `busstuck2/`, `busstuck3/`].
   * Under the new Xeno recovery it went deaf instead of frozen within one 5-min run. The same
     underlying corruption probably just hasn't hit a dangerous command yet [inferred].

## 272e firmware defects (31.0C1 addresses)

| # | Where | Defect | Effect |
|---|---|---|---|
| 1 | SMBus ISR `0x5F94`, handler `0x603A` (status **0x68 / 0x78**: lost arbitration, then addressed) | Sets `0x20.6` only. Unlike the own-address/GC path `0x603F`, it does **not zero the receive counter `[0x0402]`**, and neither does the bus-error path (0x00) [verified] | A partial frame stays in the RX ring and is merged with the next one. Later frames are parsed from the wrong offset: the leading candidate for "deaf" and for manufactured commands [inferred] |
| 2 | Status **0x38** (lost in a data byte) → `0x6037`/`0x60C5` | `SETB STA`, tx-busy `0x21.0` left set. The retry fires at the next STOP with no gap [verified] | Retries land right at the end of the winner's frame, which invites the next collision [inferred] |
| 3 | Timeout stub `0x8960`, **`0x897B C2 C5` (CLR STA)** | Runs on the caller's SFR page (0x0F in the main loop), not page 0, so it probably does not clear STA [verified page; effect inferred] | A "zombie" START survives the timeout and fires at the next STOP. The emulator ignores SFR pages, so the 31.0C1 release tests could not see this |
| 4 | `0x8791 MOV SMB0CN,#0x44` | FTE (bus-free timeout) and TOE (SCL-low timeout) are off [verified] | After a STOP-less abort, BUSY never clears until some device sends a STOP |
| 5 | `0x884E JB BUSY,$` (from SAVE `0x469A`, cmd 0x07 `0x46E2`, cmd 0x08 `0x472E`) | Unbounded [verified] | Spins forever if one of these commands, real or manufactured by #1, arrives while BUSY is stuck |
| 6 | `0x5D1A` / `0x5E64 JNB SI,$` (polled master, interrupts off) | Unbounded [verified] | BACKUP/RESTORE only |
| 7 | FM-tuner STC wait `0x6F94` / `0x6FB4` (also `0x7D1A`/`0x7D31`) | The only unbounded main-loop wait left in 31.0C1 [verified] | Best candidate for the hard freeze (about 30%): a re-tune reached through misparsed 0x07/0x08 frames [inferred] |

The watchdog is off in every image [verified, `272e-halt-paths.md`].

## Suggested 272e fixes (a 31.0C2, not built)

1. Zero `[0x0402]` in `0x603A` (0x68/0x78) and in the bus-error (0x00) path. Also consider
   doing it at every START seen as a slave.
2. In `0x8960`, switch to SFR page 0 around `CLR STA` (save 0x84, `MOV 0x84,#0`, restore).
3. Enable FTE (`SMB0CN = 0x46`) so BUSY clears on its own after a STOP-less abort.
4. Bound `0x884E`, the polled `JNB SI,$` and the STC spins with timeouts. Consider enabling the
   watchdog.
5. Optional: wait a short gap (about 100 µs) after a STOP before firing a pending START.

Test idea for the emulator: model SFR paging, then inject 0x38, 0x68/0x78 and 0x00 at every
byte position of a 9-byte general-call frame. Afterwards the ring must parse the next valid
frame correctly.

## Open questions

* **Who wins?** The count-byte argument (0x04 beats 0x08) predicts our ALF, which matches.
  But then the 272e won, so its own frame should finish with a STOP. Yet the bus showed no STOP
  and SDA held low for over 50 ms.
  * Either the 272e aborted its own winning frame (bus error 0x00 resets with no STOP, see #1),
  * or a receiver went wrong.
  * A scope on SCL/SDA at a collision would settle it.
* **Our 300 µs gap did not stop collisions.** Xeno 7d196871 waits 300 µs after any STOP before
  its own START, yet 3 collisions still happened. So at least some 272e STARTs are not
  "pending START fires at a STOP": they are true simultaneous starts on an idle bus.
