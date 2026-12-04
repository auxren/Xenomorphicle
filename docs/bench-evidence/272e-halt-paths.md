# 272e (0x5E): what can halt or deadlock it while the bus stays quiet

Host-side research only, 2026-12-03. No hardware was touched. Done for the two 272e freezes on
2026-12-03. In both, the module did not answer QUERY, the front-panel Remote button was dead, and
only a case power cycle brought it back. The 200e bus was quiet and **not held**: the Xenomorpher
saw no BBF and no stuck event, and 0x28 and 0x5C kept answering.

Tags: **[decoded]** means read off the disassembly at the given address. **[bench]** means a
recorded bench observation, with its source. **[hypothesis]** means not proven.

Sources:

* `Buchla_FW/docs/272e-LOCKUP-ANALYSIS.md` (§ numbers below refer to it), `272e-CODE-REVIEW.md`
  (R numbers), `272e-RELEASE-31.0C1.md`, `patch-audit-2026-10-26.md`, `patches/README.md`.
* `bus-midi-0x0F-module-survey.md` in this directory (§1, the 272e).
* The images, disassembled with `Buchla_FW/tools/dis8051.py`:
  * `272Ev308.hex`, `272Ev310b1.hex`
  * `patches/int0_level/272Ev308.hex`
  * `patches/throttle/*`
  * `patches/bus_timeout/*` (bt, coal, diag, diag_coal, diag_t2)
  * `patches/probe/272Ev310b1_rc1_probe.hex`
  * `patches/release/272Ev310b1_31.0C1.hex`
* `software/src/Buchla200eFwVersions.cpp` (how the Xenomorpher shows a version).

Addresses are 31.0b1 / 31.0C1 unless marked "30.8". The 30.8 image is the same program, 6 bytes
lower from 0x5059 upward. Below 0x5059 the addresses are the same in both.

---

## 0. Which images might be on the module

| image | how it would have been loaded | evidence |
|---|---|---|
| stock **30.8** (`272Ev308.hex`) | factory | bench 2026-10-17 started here |
| **30.8 int0_level** | 2026-10-17 | LOCKUP §9: "the INT0 level patch ... left the lag unchanged" |
| **31.0b1** (Buchla beta) | 2026-10-17 | LOCKUP §10: "after reflashing stock 31.0b1" |
| **31.0b1 throttle t2** | 2026-10-17 | LOCKUP §10: "with the throttle image the bus read as stuck" |
| **diag / diag_coal / diag_t2** (31.0b1 base) | 2026-10-17 | LOCKUP §11: "Measured on the module with `272Ev310b1_diag*`" |
| **probe** (`32.rc.1`) and **0.rc.1** | 2026-10-18 | RELEASE doc, bench results |
| **31.0C1** | flashed 2026-10-20 20:19 | RELEASE doc and Buchla_FW commit 7d64c7c: the module put `33 31 2E 30 43 31 00` on the bus |

No later 272e flash is recorded in Buchla_FW, Xenomorphicle or 200e_bus_protocol. So the
**expected** image is 31.0C1 [bench record, 2026-10-20]. That has not been re-checked since. §4 says
how to check it.

---

## 1. The key-code-23 hard halt

### 1.1 Where it is and which images have it [decoded]

* The panel event table is at 0x4251, 3-byte LJMPs indexed by key code.
* Entry 23 sits at 0x4296 and reads `02 45 4F`, i.e. LJMP 0x454F. That is the same in **every**
  image.
* At 0x454F:

| image | bytes at 0x454F | effect of key 23 |
|---|---|---|
| 30.8, 30.8 int0_level, 30.8_t2 | `80 FE` (`SJMP $`) | **hard halt** |
| 31.0b1, 31.0b1_t2, _t4 | `80 FE` | **hard halt** |
| bt, coal, diag, diag_coal, diag_t2 | `80 FE` | **hard halt** |
| probe (32.rc.1) | `80 00` (falls into the loop tail 0x4551) | no-op |
| **31.0C1** (and 0.rc.1, which differs only in version bytes) | `80 00` | **no-op** (R5) |

### 1.2 What the halt looks like [decoded]

The `SJMP $` runs in the main loop, and interrupts stay enabled:

* **SMBus ISR (0x5F8E 30.8 / 0x5F94)**: high priority, so it keeps working. The module still
  ACKs, stores frames in the ring and flushes the ring when full (0x6064 → 0x85C4). It never holds
  SCL.
* **Main loop**: never dispatches again. So there is no QUERY reply, no LED refresh (0x60EE is
  main-loop only) and no tuning.
* **INT0 ISR**: keeps acknowledging keys, but nobody drains the key ring.
* **Timer 0 and Timer 4**: keep running, so the ADC keeps sampling and the display/SPI refresh
  continues (§9). The displays stay lit but frozen.
* **Watchdog**: disabled (`WDTCN=DE,AD` at 0x40B3 in all 13 images), so the halt is permanent.

This matches every symptom of 2026-12-03: no QUERY reply, Remote dead, bus released, cured only by
a power cycle.

### 1.3 What can produce a code 23

* **Only one writer [decoded].** The only writer of the key ring (XRAM 0x0624–0x06A3) is the INT0
  ISR (30.8 0x7D9D):
  * at 0x7DB3, `A = P3 & 0x1F`, latched on a falling edge of /INT0 = P0.6, with IT0=1 (0x8862);
  * at 0x7DB8–0x7DD7, it stores A and advances the write pointer.
* **The pointers are not corrupted by anything else [decoded].**
  * The write pointer is IDATA 0x08:0x09 and the read pointer is 0x0A:0x0B:0x0C.
  * They are written only in the ISR, in the pop at 0x7F91–0x7FBB and in the init at
    0x86F4–0x86FC (31.0b1).
  * All four ISRs force register bank 0 (`MOV PSW,#0` at 0x5F98, 0x6254, 0x7DA5 and 0x81A4 in
    30.8). Nothing selects bank 1, so the ring pointers are never used as R0–R4.
  * The stack starts at 0x22 (`MOV SP,#0x21` at 0x4014), above them.
* **Lapping does not invent codes [decoded].** A lapped ring (R7, which 31.0C1 fixes) makes the
  ring look empty, or replays the newest code. It never creates a code that was not latched.
* **So a code 23 is always P3[4:0] = 10111 at an /INT0 falling edge.** Four ways that can happen:
  1. **A real encoder code [hypothesis, unchecked].** Code 22 is produced by holding Remote. The
     bench put `31.0C1` on the bus with a Remote hold, and key 22's handler 0x42C1 is the only
     caller of the version sender 0x7C8C. So hold codes exist, and 23 may be another hold or
     combination code. Buchla wiring 23 to `SJMP $` suggests a deliberate factory function. RC
     decision 4 ("confirm no real panel control produces 23") was never closed. No key histogram
     from the diag build is recorded.
  2. **A glitch on /INT0 while P3[4:0] is settling [hypothesis].** This is electrical: ground
     bounce, crosstalk on the panel ribbon, or ESD.
  3. **A second key read when /INT0 is held low [decoded in 31.0C1, patch-audit §3 item 3].** Only
     31.0C1 and probe have this path (a pending IE0 edge after the bounded wait), and in them 23 is
     a no-op anyway.
  4. **Bus traffic: not a direct path [decoded].** No bus command handler writes the key ring or
     P3. Bus activity could only produce a 23 electrically, by disturbing the encoder's lines
     (point 2).
* **What is recorded [bench record]: no ghost 23 has ever been observed.** RELEASE R5's "a ghost
  code 23 locked the module until power-cycled" describes the hazard the fix closes (CODE-REVIEW
  R5: "latent lockup"), not a recorded event.

---

## 2. Other ways the CPU can stop with the bus released

### 2.1 What the bench facts rule out [decoded reasoning on top of the bench report]

The bus was not held, so the SMBus ISR (high priority, EIP1 |= 0x02 at 0x40C4) must still have been
serviced, or the SMBus was off. Any spin with **EA=0 or ESMB0=0** would leave SI set on the next
incoming general-call byte (the Xenomorpher sends them all the time) and stretch SCL. That is a held
bus. This excludes:

* the SMBus ISR itself: no loops, straight case table 0x5FA9, exits only by RETI (§1);
* the EA-off windows: flash byte write 0x7E25, page erase 0x80B9 (both finite), BACKUP
  0x4F81–0x5000 and RESTORE 0x6D2E–0x6DCD;
* the frame pop, which turns ESMB0 off from 0x6617 to 0x66F4 (bounded loops).

> Caveat: BACKUP and RESTORE also clear AA (0x8934). With AA=0 the slave does not respond and does
> not stretch. A BACKUP/RESTORE stuck in `JNB SI,$` (0x5D1A, 0x5E64) with STA pending is therefore
> also quiet. See 2.3 C. It needs a BACKUP or RESTORE command, which nobody sent on 2026-12-03.

There are no sleep or idle modes: nothing writes PCON in any image [decoded]. The watchdog is off in
every image [decoded 0x40B3]. So any hang below is permanent.

### 2.2 Hangs in the main loop or a low-priority ISR (fit the quiet-bus picture)

| # | site (31.0b1 / 30.8) | waits on | in which images | what reaches it |
|---|---|---|---|---|
| **A** | **FM-chip tune: `JNB ACC.6` 0x6F94–0x6F9E, then `JB ACC.6` 0x6FB4–0x6FBF** (30.8: 0x6F8E–0x6F98, 0x6FAE–0x6FB9) | STC bit of the tuner status (`[0x0758]` bit 6, re-read over 3-wire by 0x8303), no timeout | **all**, including 31.0C1 (bytes `30 E6 F3` / `20 E6 F2` unchanged) | 0x6F29 via set_frequency 0x7744. Callers: panel keys 9, 12–21 (0x4376, 0x43CF, 0x4406, 0x4465, 0x44DD, 0x73A3, 0x7423, 0x79EE, 0x7A11, 0x7A34); the per-channel CV/trigger path at the main-loop head 0x4136–0x419D (0x7073, 0x734B; the 0x0796 flag is set elsewhere [not traced]); **bus RECALL 0x4778–0x479F** (gated by 0x20.4); in 31.0C1 also the deferred-tune hook 0x4130 → 0x8A13 |
| **A′** | seek: 0x7D1A–0x7D21, 0x7D31–0x7D39 (30.8 0x7D14–0x7D33) | same STC bit, no timeout | all | 0x7CF2 from the band scan at 0x63DC–0x6441 (panel station-table function [hypothesis: panel only]) |
| **B** | key 23 `SJMP $` 0x454F | — | all except probe and 31.0C1 | panel (§1) |
| **C** | INT0 ISR `JNB P0.6,$` 30.8 0x7DDC / 0x7DE2 | /INT0 high | all except probe and 31.0C1 (31.0C1 bounds it: 0x7DE2 → `LCALL 0x8AE2`, ~8k-pass loop, then `CLR EX0`) | panel hardware only: the encoder holding /INT0 low |
| D | `JB SMB0CN.BUSY,$` 0x884E (30.8 0x8848) | bus-free (STOP) | **all**, including 31.0C1 | bus SAVE 0x02 (0x469A), 0x07 (0x46E2), 0x08 (0x472E), all behind 0x20.4. Clears at the next STOP, so it is not permanent while others talk |
| E | `JB 0x21.0,$` 0x85AB, 0x763C; `JB BUSY,$` 0x500E (30.8 0x85A5, 0x7636, 0x500E) | tx done / bus free | 30.8*, 31.0b1, t2, t4 unbounded. bt, coal, diag*, probe and 31.0C1 bound them (`LCALL 0x8960/0x8990`, ~2×65 536 passes, then abort 0x88F1 + `CLR STA`) | every reply or notify: QUERY reply 0x8629, Remote/panel notify 0x873A → 0x8608, version frame 0x7C8C |

Notes on rows D and E [decoded]:

* 0x21.0 is cleared only by the ISR: at the end of a frame (0x6021 in 30.8), or on the default/bus
  error path, which re-enables the SMBus and clears 0x21.0 (0x60C8–0x60D9).
* On NACK the ISR retries forever (0x5FF2, 0x6026). On arbitration loss it re-arms STA (0x60BF).
* So E only waits forever if the 272e's SMBus never sees a STOP again. Others were talking, so it
  did. That is a poor fit for a permanent freeze in a busy case. Being NACKed forever is not quiet
  either: it is a START storm.

Low-priority ISR waits on peripherals (ADC 0x850A and 0x8137 in Timer 0, SPI 0x8839–0x8845) can
only hang on a peripheral fault [decoded; hardware only].

### 2.3 Paths that need a specific bus command (with the 0x20.4 gate open)

* **The gate.** The Xenomorpher's boot POLL_DONE (`pump_boot_poll()`) opens 0x20.4 every boot
  [RELEASE doc]. So RECALL, SAVE, 0x07, 0x08, BACKUP and RESTORE from the bus are all live on this
  bench.
* **RECALL (0x01) → row A.** It re-tunes all four channels (0x4778–0x479F). One RECALL puts the
  main loop through four STC spins.
* **SAVE / 0x07 / 0x08 → row D**, then `CLR AA` (0x8851) and a ring flush (0x8928).
  * AA is restored only at 0x475F → 0x88D0.
  * A hang inside 0x69E2 (cmd 0x07), 0x597C (cmd 0x08) or SAVE's 0x8946 → 0x83A2 would leave
    **AA=0**: a module that ignores its address (QUERY NACKed, bus quiet) with a dead main loop.
  * None of those three functions was traced for unbounded loops [hypothesis: open].
  * SAVE also erases and rewrites flash page 0xE000 (R14).
* **BACKUP (0x04) / RESTORE (0x05)** with payload[0]==0x5E:
  * EA is off and AA is off for the whole transfer (0x4F7B–0x5000, 0x6D28–0x6DCD);
  * the polled master waits `JNB SI,$` at 0x5D1A and 0x5E64, unbounded in **every** image, 31.0C1
    included (RELEASE "deliberately not included");
  * the BUSY waits 0x5D0B, 0x5E26, 0x5E55 and 0x5F8A are unbounded except in probe and 31.0C1 (R8).

### 2.4 How ordinary bus traffic could manufacture those commands [decoded mechanism, hypothesis that it happened]

**A truncated frame desynchronises the receive ring for good, in every image.**

* **How the ISR stores a frame.** The first data byte after SLA is stored as the byte countdown
  `[0x0402]` and written into the ring with every following byte (0x6041–0x60B8). The
  frames-waiting count (0x0522:0x0523) goes up only when the countdown reaches 0.
* **Nothing rolls back a partial frame.** At a new own-SLA or general-call address (0x6039) the ISR
  only zeroes the countdown. At STOP (0x60BA) it only handles the 0x20.6 retry. The write index
  0x040D and the free count 0x0403:0x0404 are never rolled back.
* **The orphan bytes stay in the ring.** A frame cut off after its address and some data bytes
  (master abort, bus recovery, or a reset mid-frame) leaves its length byte and partial payload in
  the ring.
* **The next pop starts at the orphan.** The pop (0x65F5) reads the length at the read index
  (0x0408:0x0409) and copies that many bytes, so it parses the orphan as a frame. From then on,
  every "frame" is cut out of the wrong place:
  * lengths are taken from payload bytes;
  * command bytes are arbitrary;
  * the free count is credited with the wrong number of bytes.
* **It only resyncs on a flush**: `free < nBytes` (0x6052–0x6064) or a gated command's 0x8928.
* **Effect on this bench.** The MIDI frames `08 00 22 0F 98 00 NN 64 00` and
  `08 00 22 0F E8 00 00 40 00` would then be parsed out of alignment. Note numbers `NN` from 0 to 38
  hit real command codes (survey §1.3), and `NN = 0x5E` (note 94) is the 272e's own address.
* **How the 3 s events could cause it.** Those events are the most likely cause of truncated
  general-call frames: a Xenomorpher-side abort or bus recovery during a frame. The bus-stuck
  instrumentation on this branch (`bus-stuck-instrumentation-report.md`) is the place to confirm
  whether a stuck event cut a frame mid-flight.
* **The same library is in the 259e** (survey §1.3 item 1).
* **The cost is low.** This is cheaper to trigger than the off-by-one in the free-space check that
  the survey analysed (which needs ~28 queued frames): a single cut frame is enough.

**Why this could freeze the 272e.** A desynced ring that lands on 0x01 (RECALL) leads to row A
(tuning to a slot read from 0xE000+25·slot). One that lands on 0x02/0x07/0x08 leads to row D and
the AA=0 window. One that lands on 0x04/0x05 with a 0x5E in the next byte leads to the EA-off
polled master with `JNB SI,$`. One that lands on 0x0F, 0x1A and so on is harmless.

### 2.5 Ranking for the 2026-12-03 freezes

Assuming the module runs **31.0C1**:

1. **The FM-chip STC spin (row A) [hypothesis, best fit].**
   * It is the only unbounded wait left in 31.0C1's main loop that a quiet bus does not release.
   * It gives exactly the reported state: SMBus ISR alive, bus released, QUERY unanswered, panel
     dead, LEDs frozen, power cycle needed.
   * It is reached by:
     * any re-tune that the tuner chip does not complete (chip latched up, browned out, or a 3-wire
       read glitch);
     * a bus RECALL, including one manufactured by §2.4;
     * the CV/trigger re-tune path.
   * Bus noise can reach it through RECALL.
   * Untested risk specific to 31.0C1 (patch-audit "UNPROVEN" item 2): its deferred tune runs from
     the main-loop hook 0x8A79 **before** `SFRPAGE=0x0F` is set, and that hook has never been run
     in the real loop.
2. **The AA=0 / EA=0 windows of a manufactured gated command (§2.3 + §2.4) [hypothesis].**
   * This is the only firmware chain decoded here that links **ordinary MIDI general-call traffic
     plus a cut frame** to a permanent, quiet freeze.
   * The 0x0F handler itself is inert (survey §1.2).

If the module is actually on any **pre-31.0C1 image**, add:

* **key 23** (§1);
* **the INT0 spin** (row C): this one stops Timer 0 and Timer 4 too, so the displays freeze or
  blank, not just the LEDs;
* **the unbounded tx waits** (row E).

Key 23 and the INT0 spin are both panel-side.

### 2.6 Telling the candidates apart on the next freeze (bench, Oren's call)

* **Scope the 3-wire clock P2.5 / data P2.6.**
  * Continuous bursts while frozen mean the **STC spin** (row A): 0x8303 is re-read in a loop.
  * Idle lines with displays still multiplexed (Timer 4 alive) point at **key 23** or another
    main-loop halt.
* **Scope /INT0 (P0.6) and the ack (P3.5).**
  * P0.6 stuck low means the **INT0 spin**. That is impossible in 31.0C1.
  * A P3.5 pulse on each key press while frozen means INT0 is alive and the main loop is dead.
* **Does the 272e ACK its own address?** Have the Xenomorpher send a frame addressed to SLA 0x5E,
  not general call. A NACK means the slave is off: AA=0, so §2.3 SAVE/0x07/0x08/BACKUP/RESTORE. An
  ACK means the slave is alive and only the main loop is dead (rows A/B).
* **Before power-cycling**, note whether the displays are lit and steady (Timer 4 alive), blank, or
  frozen mid-scan.
* **Log what the Xenomorpher sent in the seconds before**: any frame cut by a stuck event, and any
  RECALL.

---

## 3. Which paths bus traffic can reach, and which only the panel can

| path | reachable from received bus traffic? | from the panel? |
|---|---|---|
| key 23 halt | **no** directly (no handler writes the key ring or P3) [decoded]; only electrically [hypothesis] | yes, if the encoder emits 23 |
| INT0 `JNB P0.6,$` | no [decoded] | yes (encoder line held low) |
| STC spin 0x6F94/0x6FB4 | **yes**: bus RECALL 0x01 (gated) → 0x4778; and any desynced frame that decodes as RECALL (§2.4) | yes (tuning keys, station table, seek); also the CV/trigger path |
| 0x884E BUSY spin + AA=0 window | **yes**: SAVE 0x02 / 0x07 / 0x08 (gated), or desync | no |
| BACKUP/RESTORE `JNB SI,$` (EA off, AA off) | **yes**: 0x04/0x05 to 0x5E (gated), or desync | no |
| tx waits 0x85AB / 0x763C / 0x500E | yes: every QUERY reply; also panel notifies | yes (every panel action → 0x873A notify) |
| ring off-by-one (survey §1.3.1) and truncated-frame desync (§2.4) | **yes**: any general-call traffic, any cmd, a single cut frame | no |
| cmd 0x0F itself | ignored: the 0x467C "other" path drops it, or the gated chain finds no case (survey §1.2) | — |
| collision / arbitration loss | handled: 0x38 → STA retry, 0x68/0x78 → 0x20.6 retry at STOP, bus error → SMBus reset that clears 0x21.0 [decoded]. A collision mid-frame **seen as a slave** can cut a frame, which leads to §2.4 | — |

---

## 4. Telling the images apart from outside

### 4.1 The version frame (cmd 0x13) [decoded]

* **How it is sent.** Key 22 (handler 0x42C1, the Remote **hold** [bench 2026-10-20]) calls
  0x7C8C. That builds `[22 5E 13 v0..v6]`, ten bytes (`R5=0x0A`), and sends it as one frame. Each
  v byte comes from the image's version field.
  * 0x7C8C has **no other caller** in 30.8 or 31.0b1. No boot-time send was found, despite the
    RELEASE doc's "and at boot".
  * QUERY does not carry the version.
  * The version is not shown on the module's own displays (0x42C1 only builds the bus frame).
* **What each image sends**, from the image bytes, and what the Xenomorpher should then show
  (`Buchla200eFwVersionGet` masks bytes to 7 bits, strips trailing NULs and spaces, and shows inner
  NULs as `.`):

| image | field address | 7 bytes on the bus | Xenomorpher shows |
|---|---|---|---|
| 30.8 (stock, int0_level, 30.8_t2) | 0x893F | `33 30 2E 38 00 75 EF` (the string runs out after 5 bytes, then 2 code bytes) | `30.8.uo` [predicted, never observed] |
| 31.0b1 stock, t2, t4, bt, coal, diag, diag_coal, diag_t2 | 0x890C | `33 31 2E 30 62 31 00` | `31.0b1` |
| probe | 0x890C | `33 32 2E 72 63 2E 31` | `32.rc.1` |
| 0.rc.1 (not in the repo as a file) | 0x890C | — | `0.rc.1` [bench 2026-10-18] |
| **31.0C1** | 0x890C | `33 31 2E 30 43 31 00` | `31.0C1` [bench 2026-10-20] |

**Watch out for a stale reading.** The Modules app caches the last version per address (config
key 0x0880|addr). So a `31.0C1` shown there may date from 2026-10-20. Get a **fresh** frame instead:

1. Hold Remote on the 272e (the Xenomorpher must be polling).
2. Confirm that FW_STATUS_R's `gen` counter goes up (bytes 20–21, `docs/bus200e-sysex-fw.md`) and
   that `ver_addr = 5E`, then read `v0..v6`.

### 4.2 QUERY reply (`q5E`) [decoded]

* Stock 30.8, 31.0b1, t2, t4, bt, coal and 31.0C1 reply `[22 5E 1C FF]` every time: the 4th byte
  is a constant, `74 FF` at 0x8637 (30.8 0x8631).
* diag, diag_coal, diag_t2 and probe replace it (`LCALL 0x8AFE`, `0x8B17`, `0x8BF7`). Their 4th
  byte **walks a table** with an `A5 5A` header, readable with `tools/read_diag.py` /
  `read_probe.py`.
* So a few `q5E` with a 4th byte other than `FF` mean a diag or probe build.

### 4.3 Builds the version string cannot separate: behaviour

These all announce `31.0b1`: stock, t2, t4, bt, coal and diag. The diag builds give themselves away
via §4.2. For the rest:

* **Fast knob spin.** A ~2 s UI freeze happens on stock 31.0b1, t2/t4 and bt. Coal and diag_coal
  stay responsive (R1).
* **Remote lag.** Present on stock 31.0b1 and the throttle builds. Gone on bt and coal (R2).

30.8 and 31.0C1 are unambiguous from the frame alone.

### 4.4 Recommended identification sequence

1. Power-cycle and wait for the Xenomorpher's boot POLL_DONE (~8 s).
2. Send `q5E` five times.
   * 4th byte always `FF`: a stock-family build.
   * Varying bytes with `A5 5A`: diag or probe.
3. Hold Remote until the gen counter goes up, then read the fresh `0x13` string.
   * `31.0C1`: R5 is in. Key 23 is ruled out, and so are the INT0 spin and the tx-wait hangs. That
     leaves §2.5 items 1–2.
   * `31.0b1`: key 23, the INT0 spin and the unbounded tx waits are all live. Re-flash 31.0C1
     before chasing this further.
   * `30.8.uo`, or anything else: same as `31.0b1`, plus the older timing.

---

## 5. Open items

* **Never traced:**
  * 0x69E2 (cmd 0x07), 0x597C (cmd 0x08) and 0x83A2 (SAVE body) for loops while AA=0;
  * what sets 0x0796, the CV/trigger re-tune flag;
  * the polled master's handling of arbitration loss (0x5E64 case table) during BACKUP/RESTORE.
* **Not yet checked on the bench:**
  * whether the cut frames that §2.4 needs actually occur during the Xenomorpher's 3 s stuck events;
  * whether any panel control emits key code 23.
* **Fix direction [not built].** Bound the STC spins at 0x6F94/0x6FB4 and 0x7D1A/0x7D31, which a
  ~60 ms tune fits easily. That would make 31.0C1's last panel- and RECALL-reachable unbounded wait
  recoverable.
