# 259e and the byte-4 bus-MIDI fault (static analysis, 2026-12-03)

Read-only. No hardware, no firmware edits. Image analysed: **259e 31.2C6**
(`Buchla_FW/.claude/worktrees/259e-c6/patches/release/259Ev312_31.2C6.hex`,
branch `259e-c6`), disassembled with `Buchla_FW/tools/dis8051.py`. I also
diffed it against stock `Buchla_FW/259E_312.hex` and against 31.2C5. The stock
listing `docs/259e-analysis/v312/listing.asm` matches C6 at every address
quoted below except where a diff is named.

Tags: **[verified]** means read from the instruction bytes at the address
given. **[inferred]** means reasoning, a datasheet behaviour, or a bench
reading not yet proven.

SMB0CN bit map (C8051F12x, SFR `0xC0`): `.7` BUSY, `.6` ENSMB, `.5` STA,
`.4` STO, `.3` SI, `.2` AA, `.1` FTE, `.0` TOE.

---

## 0. Answer in brief

* **Why the 259e "moves on its own"** (high confidence, every step decoded):
  1. Each failure cuts our frame after 3 (or 4) bytes.
  2. The 259e receive ring has no partial-frame rollback, so those bytes stay
     in the ring as an orphan.
  3. On the next pop, the frame-pop routine reads the orphan's `08` as a
     length and takes the next frame's length byte `08` as the **command**.
  4. Cmd `0x08` is the preset **slot-exchange** command. It is broadcast and
     gated only by Remote, which must be on for bus notes to play. The
     misparsed arguments are a=`00`, b=`22`, c=`0F`, so it swaps slots
     0..34 with 15..49 in flash. That scrambles the bank and writes past
     slot 29.
  5. It then **re-applies the current slot from flash** (`0x460B`→`0x937E`).
     The live parameters jump while the slot number stays the same: "not a
     preset recall".

  The bus-MIDI handler itself writes only pitch to RAM (§3a).
* **Who drives SDA low at bit 5 of byte 4:** the module firmware cannot
  answer this.
  * The 259e SMBus ISR cannot hold a slave-transmit role (§1).
  * The 251e slave transmit callback returns `0xFF` and so cannot drive 0s.
  * The 272e has the same ISR family as the 259e.
  * The bench record weakens two inputs to the current reading. The pad
    readings are invalid (they read 0/0 even when the bus is idle), and the
    "272e collisions" show the same 3-byte drops (§5).

  A scope on SCL/SDA is needed to name the holder.
* **Is it a 31.2C6 regression? No.** C6 differs from C5 only in the boot
  hook, the dispatcher default, the version digit and the new cave. The ISR,
  the ring, the frame pop and the `0x0F` handler are byte-identical to stock
  31.2 (§4).

---

## 1. 259e SMBus ISR state table (C6 = C1..C5; stock differs only in master paths)

Vector `0x003B` → `0x5018` → ISR `0x6D2C`. `MOV R7,SMB0STA` then the Keil
case table inline at `0x6D47` **[verified]**:

| SMB0STA | target | what it does | [tag] |
|---|---|---|---|
| 08/10 START (master) | `0x6D75` | `SMB0DAT := [0x0510]` (SLA, 0x00 = general call), `CLR STA`, TX index `[0x050F]:=0` | verified |
| 18 SLA+W ACK | `0x6D85` | `SMB0DAT := [0x0511]` (frame length) | verified |
| 20 SLA+W NACK | `0x6D8A`→`0x7A7E` (C1) | status `0xFD`, `[0x0700]:=0`, `SETB STO`. Stock was `STO+STA` (retry forever) | verified |
| 28 data ACK | `0x6D97` | next byte from `0x0512+idx` into `SMB0DAT`; when done → `0x7AB1` `SETB STO`, status 0 | verified |
| 30 data NACK | `0x6DC4`→`0x7A85` (C1) | status `0xFE`, `SETB STO`. Stock was `SETB STA` (repeated-START retry) | verified |
| 38 arbitration lost | `0x6DCF`→`0x6E5D`→`0x7A97` (C1) | `[0x0700]++`. Below 64: TX idx := 0 and `SETB STA` (re-START at the next STOP). At 64: give up (`0xFE`, `SETB STO`) | verified |
| **60/70** own SLA+W / **general call** | `0x6DD7` | `[0x0400]:=0` (byte countdown). Nothing else | verified |
| 68/78 lost arb, then addressed | `0x6DD2` | `SETB 0x22.3` only. **Countdown NOT zeroed** (same defect as the 272e's `0x603A`) | verified |
| **80/90** data received, ACK | `0x6DDF` | ring store (§2) | verified |
| 88/98 data received, NACK returned | default | see "default" | verified |
| **A0** STOP / repeated START | `0x6E58` | if `0x22.3`: clear it and `LJMP 0x7A97` (re-arm the lost send). Otherwise nothing. **Countdown not zeroed, partial bytes stay in the ring** | verified |
| A8/B0/B8/C0/C8 slave transmitter | default | see "default" | verified |
| 00 bus error | default | see "default" | verified |
| default | `0x6E66` | `SETB 0x21.3` → `0x6E6B`: `CLR ENSMB; SETB ENSMB; CLR STA; CLR STO; SETB AA`, clear TX flags `0x22.4`. **Resets the SMBus peripheral. Countdown not zeroed** | verified |
| all | `0x6E79` | `CLR SI`, pop, `RETI` | verified |

Answers to the specific questions:

* **Slave transmit during a general-call write?**
  * Slave transmit needs this module's SLA+R after a START it detected.
    A GC write (address byte `0x00`) never produces it **[verified: no
    0xA8 path]**.
  * If 0xA8 ever occurred, the default path toggles ENSMB at once. With
    ENSMB=0 the peripheral releases its pins **[inferred, datasheet]**. So
    the 259e **cannot hold SDA for several clocks as a slave transmitter**.
    At most, before the ISR runs, it stretches SCL (SI=1) — that is SCL low,
    not SDA.
* **Writes SMB0DAT mid-frame?** Only in master states 08/10/18/28
  **[verified]**.
* **Sets STA?**
  * In the 0x38 path (`0x7AAC`) and at 0xA0 after 0x68/0x78 (`0x7A97`).
    Both fire only at the bus's next STOP, because BUSY is set
    **[verified code; datasheet: STA while BUSY waits for STOP]**.
  * In the main-loop send `0x92E6`, after the bounded BUSY wait `0x7B11`
    (`0x92EF LCALL 0x7B11`, then `CLR STO; SETB STA`) **[verified]**.
* **Clears AA mid-frame?**
  * Never in the ISR (the default path *sets* AA).
  * In the main loop, `0x501B` (`CLR AA` at `0x5021`) for RECALL/SAVE/0x07/
    0x08/card and the C4–C6 COMMIT/SAVE.
  * `0x943A` (`CLR AA`, and it masks the SMBus interrupt) for card
    transfers.
  * `0x501B` first waits for BUSY=0 (`0x501E LCALL 0x7B11`), so it normally
    runs between frames **[verified]**.

**A START in the middle of someone else's frame is possible in only one way
[inferred]:**

1. The 259e's BUSY flag is lost, which happens only through an ENSMB toggle:
   * the ISR default path (bus error 0x00, a NACKed byte 0x88/0x98, or the
     0xA8..0xC8 states);
   * the C1 timeouts `0x7B11`/`0x7AC1` (BUSY stuck or a send stuck for about
     1 s);
   * re-init `0x929C` (`MOV SMB0CN,#0x44`).
2. A send is then pending.

FTE/TOE are off (`0x92A4 MOV SMB0CN,#0x44`) **[verified]**. A START of that
kind would leave the 259e *driving SCL* as master. The bench reading of
"SCL idle high" does not fit that, but see §5 for how far that reading can be
trusted.

## 2. How a `0x0F` frame is consumed, and timing

* **ISR store** `0x6DDF`–`0x6E56` **[verified]**:
  * First byte (countdown `[0x0400]`=0): it becomes the countdown. The ring
    is flushed (`LCALL 0x90D1`) if free `[0x0406:07]` < nBytes (off by one,
    as in the 272e). Then countdown++.
  * Every byte goes to the 256-byte ring at XDATA `0x040C`, write index
    `[0x0408:09]`, free--.
  * When the countdown reaches 0, frames-waiting `[0x0403:04]` is
    incremented.
  * Cost is roughly 70–90 instructions per byte, and the hardware
    clock-stretches while SI=1.
  * The C1 change makes the Timer-4 sample ISR (≤1235 cycles) able to preempt
    it. That lengthens the stretch to about 15 µs at most; it does not cause
    a desync **[inferred]**.
* **Main-loop pop** `0x43D6`→`0x9061`→`0x74D0` **[verified]**:
  * It zeroes the 16-byte buffer `0x065E` and masks the SMBus interrupt
    (`0x74EF ANL EIE1,#0xFD` … `0x75E5 ORL EIE1,#0x02`).
  * It reads the length, copies `min(len,16)` bytes, then **skips the rest
    up to `len`** (`0x759C`–`0x75D5`).
  * **It never checks the write index**, so a bad length makes the reader
    run past the writer into stale ring data.
  * frames-waiting is decremented once per pop. `len=0` returns R7=0
    ("nothing").
* **Dispatch** **[verified]**:
  * `0x43E3` first table: no `0x0F`.
  * Default `0x4403`→ C6 `wcmd 0x9A00`. It takes only cmd `0x0C`/`0x18`;
    everything else goes `LJMP 0x968B` (the C5 filter) and then stock
    `0x4509`.
  * Remote gate `[0x0694]`, then `0x4523`→`0x45F1`→`0x7B94`.
* **Clock-stretch and interrupt-off windows** **[inferred, datasheet]**:
  * The C8051 SMBus holds SCL low while SI=1, so a late ISR stretches SCL;
    it cannot lose bit sync.
  * EA-off windows also stretch: flash byte write `0x8B46`, page erase
    `0x8CE2` (≈10–20 ms), the `0x7B11`/`0x7AC1` reset blocks, and the C6
    COMMIT (≈0.25 s, with AA off).
  * The pot scan runs in the SPI0 ISR and does not touch the SMBus.
  * **None of these can make the 259e drive SDA.** The Xeno would see a long
    clock stretch, not ALF.

## 3. Paths from a 0x0F or mis-framed frame to transmit or settings change

### 3a. The 0x0F handler itself — coordinator question (a) [verified]

The `0x7B94`–`0x7CA5` path and its callees:

* **Note-on (`0x9x`)**: `0x7BEE` reads frame[6].
  1. `0x771E` converts note to pitch: pure arithmetic plus a CODE table, no
     stores outside DATA scratch.
  2. `0x93F4` writes XDATA `0x0584:0x0585`. That is offsets 2–3 of the
     **live record in RAM** `0x0582..0x05A2`.
  3. `SETB 0x20.1` requests the mod-oscillator phase reset.
* Velocity is never read. There is no flash or EEPROM write, no `0x501B`,
  no recall, no send, and no other parameter.
* CC goes only to CC31, transpose DATA `0x65:66`. Bend goes to
  `0x06BD:BE` with EA masked briefly. Neither is reachable with `0x98`.
* So **note-on can change only principal pitch, in RAM**. A later SAVE would
  persist it **[inferred]**.

### 3b. Mis-framed frames: the actual "moves on its own" path [verified steps, inferred chain]

**The cut frame becomes an orphan:**

* A cut frame (ALF in byte 4, then recovery) leaves its bytes in the ring.
  * 0xA0 and default do not roll back or zero `[0x0400]`.
  * The next GC frame's 0x70 zeroes the countdown, so the orphan stays.
* The flush `0x90D1` resets the indices, the free count and frames-waiting,
  but **not** `[0x0400]` **[verified `0x90D1`–`0x90F4`]**.

**How the pop reads it, with a 3-byte orphan `08 00 22`:**

* Ring: `08 00 22 | 08 00 22 0F 98 00 NN 64 00 | …`
* Pop 1: length `08`, buffer = `00 22 08 00 22 0F 98 00`.
  * That is dest 00, src 22, **cmd 0x08**, a=`00`, b=`22`, c=`0F`.
  * The C4/C6 filters do not claim cmd 08.

**The same command with a 4-byte orphan `08 00 22 XX`:**

* Pop 1: cmd XX with args `08 00 22 0F`. XX=`0x01` would be RECALL slot 8.
* Pop 2: length `00`, ignored.
* Pop 3: length NN, buffer `64 00 08 00 22 0F 98 00`. That is again
  **cmd 0x08, a=00, b=22, c=0F**.
* The reader then skips NN bytes past the writer.

**What cmd 0x08 does** (`0x451D`→`0x45BE`) **[verified]**:

1. `LCALL 0x501B`: wait for BUSY, `CLR AA`, flush the ring. This
   accidentally resyncs the ring.
2. `0x4E48(a,b,c)`: for i=a..b, j=c..: copy slot j to `0x05B2`, then
   slot j := slot i (`0x4F1E LCALL 0x862B`), then slot i := saved
   (`0x4F95`), then `0x924B` page commit (`0x4E58`–`0x4FB5`). It is an
   **exchange** of slot ranges.
   * With b=`0x22`=34 and c=15, it swaps 0↔15 … 14↔29. It then swaps into
     "slots" 30..49 = CODE `0xC3DE..0xC672`, beyond the 30-slot bank.
   * There is no bound check.
   * That is about 35 page commits with erases: about a second of flash
     work, with AA off and the module deaf on the bus **[inferred timing]**.
3. `0x45EA SETB 0x21.0`, `0x45EC LCALL 0x93B3` (AA back on), then
   `0x460B`: `R7 := [0x0581]` (current slot) → `LCALL 0x937E` = **load the
   current slot's record from flash into the live record** (`0x937E`: store
   slot, `0x8FBA`, `0x8DD6`).

The live parameters therefore jump to whatever now sits in that slot. The
slot number does not change, and it overwrites the MIDI pitch. That matches
"settings move on their own, not a recall" and the earlier "pitch stuck or
wandered".

**Other transmit or flash triggers a desynced ring can produce [verified handlers]:**

* `0x1B` (broadcast QUERY, no address check) → reply `[04][22][own][1C][FF]`.
* `0x14` → polling on. After that, poll replies `[04][22][own][03][FF]`
  are sent on panel or pot events (`0x8E7E`).
* `0x01`/`0x02`/`0x07` → RECALL / SAVE / block move. Slot is unbounded; the
  writes go through `0x862B`.
* `0x04`/`0x05`/`0x1A` need frame[4] or frame[1] = the module's own address
  (`0x28..0x2B`).
* The MIDI frame bytes themselves are only `{08,00,22,0F,98,NN,64}`, so in
  practice **0x08 is the command a cut MIDI frame manufactures,
  deterministically**.
* Stale ring data read after the reader overruns can produce the rest.

No path makes a *0x0F* frame transmit **[verified: 0x8E7E only from `0x4662`
and `0x6887`]**.

## 4. 31.2C6 vs 31.2C5 vs stock — coordinator question (b) [verified by byte diff]

**C5 → C6** differs only at:

| range | what |
|---|---|
| `0x40BB-40BC` | boot hook |
| `0x4403-4404` | dispatcher default → `wcmd 0x9A00` |
| `0x941D` | version digit |
| `0x9A00-0x9F7D` | new cave |

The ISR, the ring, the pop and `0x0F` are identical. `wcmd` passes every cmd
except 0x0C/0x18 straight to `0x968B` (`0x9A00`–`0x9A16`). **Not a C6
regression.**

**Stock → C5** bus-relevant diffs. All are on the *master/send* side or are
bounded waits:

| address | change |
|---|---|
| `0x6D8A`, `0x6DB8`, `0x6DC4`, `0x6E5D` | 0x20/0x28/0x30/0x38 handlers, retry capped at 64 (`0x7A7E`–`0x7ABE`) |
| `0x501E` | bounded BUSY wait in the bus-off routine `0x7B11` |
| `0x92EF` | bounded BUSY wait before STA `0x7B11` |
| `0x9093`, `0x8873` | bounded TX-busy wait `0x7AC1` |

* **Both new waits toggle ENSMB after about 1 s** (`0x7B32`, `0x7AE7`). On
  timeout, `0x92E6` then sets STA on a bus it believes is free. That is a C1
  hazard **only after BUSY has been stuck for ≥1 s**. The events here clear
  in 50–224 ms, so it does not match **[inferred]**.
* Receive side unchanged from stock: `0x6DD2`–`0x6E58`, `0x74D0`–`0x75F6`,
  `0x7B94`–`0x7CA5`, `0x4509`–`0x4610`.
* C7 (worktree `259e-c7`, not loaded) does not touch these ranges either.

So stock 31.2 desyncs and fires cmd 0x08 on a cut MIDI frame exactly as C6
does. The defect is Buchla's shared ring code, the same one the 272e had
before 31.0C2 R15.

## 5. The holder — what the code rules in and out

**Ruled out [verified/inferred]:**

* **259e as a slave transmitter:** the default path resets the peripheral.
* **251e as a slave transmitter driving 0s:** its tx callback
  `0x80008690` is `return 255` (`docs/251e-BUS-COMMAND-DISPATCH.md` §1.1).
* **A receiver ACK:** an ACK holds SDA for one SCL high only. The bench
  saw SDA low at the SCL-high samples after pulse 1 (bit 6) and pulse 2
  (bit 7), and high after pulse 3 (bit 8), per `BusRelease.h:48-56`.
* **FTE "bus free" mid-frame starts:** FTE is off on the 259e (and on the
  272e, per 31.0C2 notes "Decisions").

**Bench caveats that weaken the current reading:**

* **"SCL idle high" is not measured.**
  * `pads now: scl/sda=0/0` is printed on an idle bus too
    (`linnbend/05-freeze.txt`, `busdrop/04-lockup.txt`), so the pad reads
    are invalid.
  * `ReleaseSda` never reads SCL. If someone held SCL low, "pulses" would
    count 10 µs loop passes, not clocks.
* **The earlier "272e collisions" have the same signature.**
  `buscollide/*`, `busstuck3/*` show the same `DROPPED arg=3` (3 bytes
  buffered) and `pulses=3`. A START-together collision would lose at byte 1
  (0 bytes), so the 272e-collision reading is probably wrong too.
* **The common factor is the same frame, the same byte and the same
  members.** The 272e's change C1→C2 made no difference. The members in
  every event are the 259e (C6 since 2026-11-24), the 251e, the 272e and
  the Xeno with its own GC-ACKing slave.
* **Two drops in `linnbend` are `arg=6`.** That is the first '1' after a
  15-clock zero run (byte 5 bit 5 … byte 7). Byte 4 bit 5 is the first '1'
  after the 6-clock run that starts after byte 3 bit 7.
  * So the holder probably asserts SDA at *some time* inside a low run, and
    is detected at our next '1' **[inferred]**.
  * Most of that time window is the byte-3 ACK, where receivers stretch.

**Best guess (low confidence, about 35%):** a C8051 module, the 259e or the
272e, whose SMBus was reset (ENSMB toggle via the default path) and which
then STARTs on a bus it believes is free.

* The byte-4 bias comes from where the time goes in a frame.
* The bursts come from the 259e's own desync → 0x08 → `0x501B`/flash cycle:
  each cut makes it rewrite flash for about 1 s with AA off and then rejoin
  mid-traffic.
* A scope trace (SCL+SDA, triggered on the Xeno's ALF GPIO) is the
  discriminator: if SCL is driven during the hold, the holder is a master.

Alternatives (about 30%): the Xeno's own LPI2C slave/level-shifter
interaction, or the Studio H CSR (firmware unknown). The rest is
unattributed.

## 6. 251e and 272e briefly

* **251e** (AVR32 TWI, `251e-BUS-COMMAND-DISPATCH.md`):
  * 16-byte RX that resets after each dispatch, which is triggered by the
    STOP callback.
  * A cut frame dispatches whatever was buffered, with stale tail bytes. If
    the cut byte 4 reads as `0x01`/`0x02`, rxbuf[4] is stale `0x98` → a
    Remote-gated RECALL/SAVE with an out-of-range slot **[inferred]**.
  * There is no ring desync across frames.
  * The TWI slave cannot transmit zeros.
* **272e 31.0C2:** R15 rolls back cut frames on 0x38/0x60/0x70/0x68/0x78/
  0xA0/default (`docs/272e-RELEASE-31.0C2.md`). It ignores 0x0F, so it is
  now immune to the consequence. It is not excluded as the holder.

## 7. Fixes

### (a) Xeno side

1. **The recovery STOP is probably not a STOP [inferred].**
   * After 3 pulses every receiver has 8 bits of byte 4. `GenerateStop`'s
     `scl(true)` (`BusRelease.h:40`) is then their **9th (ACK) clock**, so
     they hold SDA low and the `sda(true)` does not form a STOP.
   * The bus is handed back with SDA low, and the next START is not seen by
     receivers. That causes more cut and merged frames.
   * Fix: after `ReleaseSda`, keep clocking with SDA released until a
     *byte boundary* plus an ACK clock has passed. Equivalently, count bits
     from the ALF and complete to 9. Then STOP, and verify SDA=1 with a
     GPIO read before giving the pins back.
   * Also fix `pad_scl`/`pad_sda`: they return 0/0 on an idle bus.
2. **Avoid the trigger window cheaply.** Try 50 kHz, or a longer
   `CLKHI`/`SETHOLD`. Log the ALF bit index (MSR, plus a GPIO toggle for a
   scope trigger). If the byte-4 bias moves or vanishes, the holder is
   time-based rather than content-based.
3. **Rate and gaps.** Keep ≥300 µs after STOP, as now.
   * Do not stream bus MIDI while a 259e may be mid-INSERT. After any ALF,
     pause bus MIDI for about 1.5 s, because a 259e that just ran cmd 0x08
     is deaf (AA off) for about a second.
   * Coalesce notes (fewer frames) to lower the exposure.
4. **After any cut frame, assume the 259e ring is desynced.** There is no
   harmless bus command that flushes it: every `0x501B` caller is
   RECALL/SAVE/0x07/0x08/card/COMMIT.
   * The least-bad option is to follow a cut with a RECALL of the 259e's
     current slot. It flushes the ring and reloads a known preset.
   * But the RECALL frame itself gets parsed misaligned once (the orphan
     eats its first bytes), so this needs emulator testing before use.
   * Until then: stop bus MIDI after the first ALF and tell the owner.
5. **Back up the 259e bank now** (`m28`) and compare it with the
   2026-11-24 backup (`~/Documents/259e-c6-preload-2026-11-24/`). If slots
   0..14 and 15..29 are swapped, or slots hold `FF` patterns, that confirms
   §3b on hardware without a scope.

### (b) 259e firmware (31.2C8, a port of the 272e R15 work)

1. **Ring rollback.**
   * Save the write index at frame start (the hook after `0x6DFF`).
   * On 0x60/0x70 with countdown≠0, 0x68/0x78, 0xA0 with countdown≠0,
     0x38, and default: restore the write index and the free count, and
     zero `[0x0400]`.
   * Make `0x90D1` zero `[0x0400]` with ESMB masked.
   * Test with `tools/test_272e_collision.py`-style injection at k=0..9 of
     `08 00 22 0F 98 00 3C 64 00`.
2. **Pop hardening** in `0x74D0`: never consume past the write index. On a
   length that overruns the written bytes, flush instead.
3. **Dispatcher sanity.**
   * Require frame[2]=`0x22` and the expected nBytes per cmd (0x0F=8,
     0x01/0x02=4, 0x07=7, 0x08=6) before acting.
   * Bound slots: `a,b,c,c+(b−a) < 30` in `0x4E48`, and the same in
     `0x80F5`/RECALL/SAVE. Today b=34 writes CODE up to `0xC672`.
4. Optional: zero `[0x0400]` in `0x6DD2` (0x68/0x78) even without the full
   rollback.

---

**Confidence:** the consequence chain (§3b) is high. Each instruction is
decoded; the only inference is that the 259e received bytes 1–3 of the cut
frame, which the Xeno's own slave also did. The holder (§5) is low. A scope
on the bus, or the bank-diff check in (a)5, is the next step.
