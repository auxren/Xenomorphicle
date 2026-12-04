# 272e (0x5E, image 31.0C1): what its bus master does in a collision with the Xenomorpher

Research done on the host only, 2026-12-03. No hardware or serial port was touched, and no Buchla_FW file was changed.
This follows the busstuck3 freeze. In that run the Xenomorpher lost arbitration (LPI2C ALF) while
the 272e Remote button was held. The Xenomorpher then saw BBF with no STOP for 6 s, and the 272e
stayed frozen afterwards.

Tags: **[verified]** means read off the 31.0C1 image at the given address. **[inferred]** means
reasoning, chip behaviour taken from memory of the C8051F12x datasheet, or a bench reading not
re-checked here.

Sources:

* Image: `Buchla_FW/patches/release/272Ev310b1_31.0C1.hex`. Its version bytes at 0x890C read
  `31.0C1\0` [verified].
* Disassembler: `Buchla_FW/tools/dis8051.py`.
* Keil `?C?CCASE` tables, decoded from the raw bytes. The helper is at 0x4C51: entries are
  `addrHi addrLo value`, ended by `00 00` and then the default address.
* Earlier analysis: `Buchla_FW/docs/272e-LOCKUP-ANALYSIS.md`, `272e-CODE-REVIEW.md`,
  `272e-RELEASE-31.0C1.md`, `272e-halt-paths.md` (in this directory) and `busstuck3/`.

Addresses are 31.0C1 addresses. Up to 0x5059 they are the same as 31.0b1. From 0x5059 up they are
31.0b1 + 6.

> Chip note. The 272e is a Silicon Labs **C8051F12x**. Its bus is **SMBus0**, not Philips SIO1.
> SMB0CN (0xC0) holds BUSY.7, ENSMB.6, STA.5, STO.4, SI.3, AA.2, FTE.1 and TOE.0. The status
> register is SMB0STA (0xC1) and the data register SMB0DAT (0xC2). SMB0STA uses the same status
> codes as SIO1 (0x08, 0x10, ... 0xF8), so the codes in the question map one to one.
> SMB0CN is on SFR page 0 [inferred from the datasheet; the stock code always selects page 0
> before touching it].

---

## 1. How a bus frame is sent

### 1.1 Normal frames are sent by the SMBus interrupt

Normal frames are the QUERY reply, panel notifies, the version frame and the BACKUP/RESTORE
completion.

**The main loop side** [verified]:

* **Wrapper `0x8054`.** It retries up to 3 times (`0x8090` `R6<3`), but only when the frame could
  not be opened at all (`0x75CF` returned 0xFF).
* **Frame builder `0x75CF`**:
  * It returns 0 if the SMBus was never initialised (`[0x040A]==0`, `0x75DA`).
  * It opens the frame with `0x859F(R7=0)`, so the slave address is always 0x00, a general call.
  * `0x859F` returns "busy" if a frame is open but not yet started (`0x20.7`, `0x85A6`).
    Otherwise it waits for the previous frame to finish (`0x85AB LCALL 0x8960`), then:
    * sets `0x20.7`;
    * sets the tx free count `[0x0405:6]=0x0010`;
    * stores the address `[0x0510]=0`;
    * sets the count `[0x0511]=0`.
  * It appends bytes with `0x840B`. Bytes go to `0x0512+n` and `[0x0511]` counts them.
  * It clears the status `[0x040C]`.
  * It starts the send with `0x88DB`: `CLR 0x20.7`, `SETB 0x21.0` (tx busy), `LCALL 0x5009`.
* **Start routine `0x5009`.** It saves SFRPAGE and selects page 0. It waits on BUSY through
  `0x8990` (bounded). Then it does `CLR STO`, `SETB STA` and restores SFRPAGE.
* **Waiting for completion.** If `[0x08BF]` was 0, the builder waits for the frame to finish
  (`0x7636`/`0x763C LCALL 0x8960`). It then returns `[0x040C]`: 0 means OK, 0xFD means address
  NACK, 0xFE means data NACK.
* **Which senders wait** [verified]:
  * version frame `0x7CE9`: waits;
  * QUERY reply `0x8641`: waits;
  * completion `0x8681`: waits;
  * panel notify `0x861F`: the R2 patch made it fire-and-forget, so `[0x08BF]=0xFF` and it does
    not wait.

**On the wire** a frame is `S 00(W) count bytes... P`. Each 272e frame starts with a count byte
[verified]:

| frame | built at | count byte | bytes after the count |
|---|---|---|---|
| panel notify (shows up as `LOAD_ACK` on the Xenomorpher) | `0x8608` | 0x04 | `22 5E 03 FF` |
| QUERY reply | `0x8629` | 0x04 | `22 5E 1C FF` |
| BACKUP/RESTORE completion | `0x866B` | 0x04 | `00 5E 0A 5E` |
| version frame (key 22 = Remote hold) | `0x7C92`, `R5=0x0A` | 0x0A | `22 5E 13 '3' '1' '.' '0' 'C' '1' 00` |

### 1.2 The SMBus ISR (`0x5F94`, high priority)

The vector is 0x003B → `0x5018` → `LJMP 0x5F94`. The ISR switches on SMB0STA with the table at
`0x5FAF` [verified, decoded from raw bytes]:

| SMB0STA | handler | action |
|---|---|---|
| 0x08, 0x10 START / repeated START | `0x5FDD` | `SMB0DAT=[0x0510]` (address), `CLR STA`, tx index `[0x050F]=0` |
| 0x18 address+W ACKed | `0x5FED` | send the count byte `[0x0511]` |
| 0x20 address+W NACKed | `0x5FF2` | `[0x040C]=0xFD`, `SETB STO`, `SETB STA`: retries forever |
| 0x28 data ACKed | `0x5FFF` | next byte while index < count, else `SETB STO`, `[0x040C]=0`, `CLR 0x21.0` |
| 0x30 data NACKed | `0x602C` | `SETB STA` (repeated START, **no STOP**), `[0x040C]=0xFE`: retries forever |
| **0x38 arbitration lost** | `0x6037` → `0x60C5` | `[0x050F]=0`, **`SETB STA`**. `0x21.0` is left set |
| 0x60, 0x70 own address / general call | `0x603F` | receive counter `[0x0402]=0` |
| **0x68, 0x78 arbitration lost, then addressed** | `0x603A` | **`SETB 0x20.6` only**. The receive counter `[0x0402]` is **not** zeroed |
| 0x80, 0x90 data received | `0x6047` | store in the receive ring (see `272e-halt-paths.md` §2.4) |
| 0xA0 STOP or repeated START as slave | `0x60C0` | if `0x20.6`: clear it, index=0, `SETB STA` |
| **default**: 0x00 bus error, **0xB0**, 0x88, 0x98, 0xA8, 0xB8, 0xC0, 0xC8, 0x40–0x58, 0xF8 | `0x60CE` | `SETB 0x21.3`. Then at `0x60D3`: `CLR ENSMB; SETB ENSMB; CLR STA; CLR STO; SETB AA; CLR 0x21.0` |

* Every path ends with `CLR SI` (`0x60E1`) and `RETI`.
* The ISR has no loops [verified].
* No entry reads the SMBus SFRs without the page being right. The ISR runs on page 0 through the
  F12x automatic SFR-page switch on interrupt [inferred].

### 1.3 What each collision outcome does to a frame

| outcome | what the firmware does | fate of the frame |
|---|---|---|
| **0x38**, lost during a data byte | Index reset, STA set; `0x21.0` (tx busy) stays set [verified]. The chip issues the START only when it next sees the bus free, which means a STOP because FTE is off (§3) [inferred]. | **Retried at the next STOP**, as long as STA is still set. The 272e is not addressed for the rest of the winner's frame, so it does not receive our MIDI frame [inferred: standard behaviour after arbitration loss]. |
| **0x68 / 0x78**, lost during the address byte and then addressed | `0x20.6` set; the winner's frame is received as a slave; at its STOP (0xA0) STA is set again [verified]. | Retried after the winner's frame. **Bug:** the receive counter is not zeroed here (unlike `0x603F`), so a left-over partial frame gets merged with the new one (ring desync, `272e-halt-paths.md` §2.4) [verified that no zeroing happens]. **This cannot happen in this collision**: both sides send general-call address 0x00, so nobody loses during the address byte [inferred: bit-level arbitration]. |
| **0xB0**, lost and addressed for a read | default handler: SMBus reset, `0x21.0` cleared [verified] | **Dropped.** It cannot happen here, because nobody reads from the 272e. |
| **0x00 bus error** (a START or STOP at an illegal point, e.g. our bit-banged START+STOP while the 272e is mid-byte) | default handler: `ENSMB` off/on, `AA` on, `0x21.0` cleared [verified]. `0x20.7`, `0x20.6`, the tx index and the receive counter are not touched [verified]. | **Dropped.** No STOP is generated, so the frame is cut off on the wire. |
| NACK (0x20 / 0x30) | retried by the ISR with no limit [verified] | retried until someone ACKs. A data NACK retries with repeated STARTs and **never puts a STOP on the bus**. |

**Main-loop timeout in 31.0C1 (stub `0x8960`)** [verified]:

* It runs `CLR 0xC0.5` (meant as `CLR STA`) and then the firmware's own abort `0x88F1`:
  `CLR 0x20.7`, `CLR 0x21.0`, `[0x040C]=0`.
* It returns status 0, so the caller treats the frame as **sent OK**. The 3× retry in `0x8054` does
  not run.
* The SMBus is not reset. The ISR's index, count and buffer are left alone, and so is `0x20.6`.

So, seen from the main loop, a collided frame is **dropped silently after the timeout**, and the
"busy" flag does **not** stay set forever.

### 1.4 New finding: the timeout stub probably clears the wrong SFR

* **The stub does not select SFR page 0** [verified].
  * `0x897B C2 C5` runs with whatever SFRPAGE its caller had.
  * Both callers, `0x85AB` (inside `0x859F`) and `0x763C`, run in the main loop.
  * The main loop sets `SFRPAGE=0x0F` at its head: stock `0x4130 75 84 0F`, and 31.0C1 hook
    `0x8AA1`.
  * Every stock routine that touches SMB0CN saves the page and selects page 0 first: `0x5009`,
    `0x5D08`, `0x5E52`, `0x8789`, `0x884B`, `0x88D0`.
* **What that means [inferred].** On page 0x0F, address 0xC0 is not SMB0CN (it is probably
  unimplemented; check the F12x SFR map). So the `CLR STA` on timeout **probably does nothing**.
* **Why the tests missed it [verified].** `tools/emu8051.py` says "SFRPAGE is ignored", so the
  release's emulator checks could not have caught this.
* **Effect.** After a timeout, STA usually stays set in SMB0CN, while the main loop believes the
  bus is idle. The chip then sends a **"zombie" frame** at the next STOP. It takes whatever is in
  `0x0510..` at that moment, which may be a newer frame that the main loop has only half built.
  * That is not a hang.
  * It does produce unexpected 272e frames **exactly at the end of someone else's frame**, which
    is the worst moment for a collision.
  * It may also produce malformed 272e frames, which could explain some `DROPPED arg=3/6` entries
    in the Xenomorpher's decoded-commands list [inferred].

### 1.5 Polled master (card BACKUP/RESTORE only, run with EA off)

* **Write `0x5CE6` and read `0x5E30`** [verified]:
  * They wait on BUSY through `0x8AF0`. That wait is bounded at about 16×65 536 passes, roughly
    0.1 s with EA off [inferred timing].
  * Then `SETB STA` and an **unbounded `JNB SI,$`** at `0x5D1A` / `0x5E64`.
* **Arbitration lost.** Status 0x38 sets error 6 (`0x5DDA`, `0x5EF6`). Status 0x00 or anything else
  sets error 1 (`0x5DE2`, `0x5E92`→`0x5F46`).
* **Every error aborts the same way**: `CLR STA, SETB STO, CLR SI` (`0x5E19`, `0x5F7D`), then a
  bounded BUSY wait.
* **Lost frames** are dropped, not retried. Only an address NACK is retried, up to 1000 times
  (`[0x081B]=0x03E8`, `0x5DF7`).
* **When this path runs.** Only for cmd 0x04/0x05 addressed to 0x5E with the 0x20.4 gate open
  (`0x45E8` / `0x462F`). That does not apply to the busstuck3 collision.

---

## 2. Every loop in the transmit path, and which can spin forever

| site | waits on | bound in 31.0C1 | can it spin forever after a collision? |
|---|---|---|---|
| `0x85AB` → `0x8960` | `0x21.0` (previous frame done) | 2×65 536 passes, about 1.6 M cycles, **about 0.5 s of wall time** with the main loop at about 3 % of the CPU [inferred timing] | No. On timeout it aborts and reports success. |
| `0x500E` → `0x8990` | SMB0CN.BUSY (bus free) | same bound; on timeout it **just returns**, then `SETB STA` anyway | No. STA stays pending until a STOP. |
| `0x763C` → `0x8960` | `0x21.0` (this frame done) | same, about 0.5 s | No. |
| `0x8054` retry | `0x75CF` returning 0xFF | at most 3 tries | No. |
| SMBus ISR | (none) | no loops | No. But NACK and arbitration-lost retries carry on in hardware/ISR **regardless of the main loop** (§1.3). |
| **`0x884E JB BUSY,$`** (`0x884B`, called by SAVE 0x469A, cmd 0x07 0x46E2, cmd 0x08 0x472E) | bus free | **unbounded** | **Yes, until any STOP.** Only if one of those commands is dispatched while BUSY is stuck. Then `CLR AA` and a ring flush follow. |
| **`0x5D1A` / `0x5E64 JNB SI,$`** (polled master, EA off, ESMB0 off, AA off) | SI | **unbounded** | **Yes, until any STOP** (the pending STA then fires and SI follows). Only inside BACKUP/RESTORE. |
| `0x5D0B`, `0x5E26`, `0x5E55`, `0x5F8A` → `0x8AF0` | BUSY | about 0.1 s | No. |

How the main-loop waits apply in this case [verified call chain, timings inferred]:

* Every 272e send attempt while BUSY is stuck costs up to about 0.5 s (BUSY wait) plus about 0.5 s
  (completion wait).
* The main loop, LED refresh and panel stall for that long, then carry on.
* Nothing in the 31.0C1 send path spins forever.
* **In images before 31.0C1** (30.8, 31.0b1, t2, t4) the same three waits are unbounded. With the
  bus held busy they block the main loop until a STOP, and the STOP releases them.

**What if our frame is received as a slave while the 272e's own frame is pending?** [verified
handlers; ordering inferred]

1. The 272e has STA pending and BUSY set, and a new START from us arrives before its own START
   fires. It is then addressed by the general call (0x70). `0x603F` zeroes the counter and our frame
   is stored correctly.
2. At our STOP, the hardware issues the pending START, and the 272e sends.
3. If our next START happens at the same moment, the two collide again and arbitration decides.
   The 272e's 0x04-count frames beat our 0x08-count MIDI frames. Its 0x0A version frame loses.
4. No unhandled SMB0STA state follows from this. Anything unexpected goes to the default reset.

**Only the two STOP-released waits** (`0x884E` and the polled `JNB SI,$`) can be stuck by "BUSY
with no STOP". The bus quiet afterwards, with START and STOP counts equal, means a STOP was seen,
and that frees both.

---

## 3. Bus free before sending, and whether our recovery helps

* **FTE and TOE are off.** `0x8791 MOV SMB0CN,#0x44` sets ENSMB and AA only [verified, raw byte
  0x44]. `SMB0CR=0x8E` [verified].
  * With FTE=0, BUSY clears **only on a STOP**, or when the ISR resets the SMBus through ENSMB
    off/on [inferred from the datasheet].
  * With TOE=0, there is no SCL-low timeout.
  * The 259e firmware uses the same setting (`docs/259e-FIRMWARE-MAP.md`).
* **The firmware's only "bus free" checks** are the bounded BUSY waits (`0x8990` and `0x8AF0`).
  After a timeout it sets STA anyway, and the hardware waits for the STOP.
  * There is no firmware-enforced quiet time after a STOP. The START comes as soon as the chip sees
    the bus free [inferred: the hardware only applies the SMBus bus-free time].
* **So yes: after a collision in which both masters let go with no STOP, the 272e cannot master
  again until it sees a STOP** [inferred, consistent with "sends nothing for 6 s" while Remote was
  held].
* **What our recovery does** (`software/src/PresetBus.cpp`, `bus_stuck_recover()`) [verified]:

  1. Stage 1: `Wire.begin()` (reset our master).
  2. Stage 2: up to 9 SCL pulses with SDA released, **stopping at the first pulse after which SDA
     reads high**. On an idle bus that is a single pulse.
  3. Then `digitalWrite(18, LOW)` **while SCL is high**, then SDA high.

  The last step puts a **START followed by a STOP** on the bus, not a clean STOP.
* **Effect on the 272e:**
  * **It helps.** The STOP clears BUSY, which releases `0x884E` and the polled `JNB SI,$`, and lets
    a pending STA fire. Without it, the 272e could not send again until somebody's next frame ended.
  * **The 6 s delay hurts.** During those 6 s every 272e send costs about 1 s of frozen main loop.
    Remote and panel notifies are lost (status 0, no retry). A zombie STA, if present (§1.4), stays
    armed.
  * **The START half can hurt.**
    * If the 272e is mid-byte as a slave receiver, a START or STOP mid-byte is a bus error (0x00)
      or a repeated START (0xA0). Both are handled, but **neither rolls back the receive counter
      `[0x0402]`**. The partial frame stays in the ring, which is the `272e-halt-paths.md` §2.4
      desync [verified: no rollback in `0x60C0`/`0x60CE`].
    * The same applies to the 259e (0x28), which has the same library.
    * In the busstuck3 collision the 272e was a master, so its own ring was probably not hit. The
      other receivers (0x28, 0x5C) were mid-frame and were [inferred].
  * **It sets up a collision.** At that STOP, a pending 272e frame starts at once, while
    stage 3 rebuilds our master and slave and our MIDI queue starts again.

---

## 4. Best explanation of the freeze

**Which frame collided.**

* The Xenomorpher's MIDI frame and every 272e frame use the same general-call address. So the
  **count byte** settles arbitration:
  * our 0x08 against a 272e notify or QUERY reply (0x04): **we lose**, which fits our ALF;
  * our 0x08 against the 0x0A version frame: **the 272e loses** (status 0x38).
  [verified frame contents; arbitration reasoning inferred]
* With Remote held, the frame that collided was most likely the Remote-press notify
  `[04 22 5E 03 FF]` [inferred]. The Xenomorpher logs that frame as `LOAD_ACK` (`PresetBus200e.cpp`
  ~284).

**Why the bus stayed busy for 6 s.**

* Our evidence is: ALF, then BBF for 6 s with no STOP, then quiet. Our slave showed SBF+GCF+AVF,
  i.e. mid-way through a general-call transfer.
* That evidence says **the frame was left unfinished with no STOP**. Either both masters let go
  (for example the 272e hit a bus error 0x00, which resets with no STOP), or some device held SCL
  [inferred]. Our pad readout cannot tell which, because it reads 0/0 even on an idle bus.

**What that did to the 272e.**

* SMBus BUSY stayed set because FTE is off [verified].
* So every send for those 6 s, including the version frame from the Remote hold, waited out
  31.0C1's bounded waits (about 0.5 s each) and was silently dropped [verified code, inferred
  timing]. That explains "sends nothing for 6 s".

**Why the transmit path is not the permanent freeze.**

* Our START+STOP at 6 s cleared BUSY [inferred].
* After that, **nothing in the 272e's bus code can stay stuck**. Every transmit-side wait is either
  bounded or released by any STOP [verified, table §2], and the ISR has no loops [verified].
* So **"the 272e waits forever for the bus" is ruled out** for 31.0C1.

**What the freeze probably is.**

* A hang outside the bus code [inferred]. The best remaining candidate is the FM-tuner STC spin at
  `0x6F94` / `0x6FB4` (and `0x7D1A` / `0x7D31`). It is the only unbounded main-loop wait in 31.0C1
  that a STOP does not release.
* It is reached by any re-tune:
  * the 31.0C1 deferred-tune hook;
  * RECALL;
  * cmds 0x07 and 0x08, which end in the re-tune of all four channels at `0x4762`–`0x479F`
    [verified].
* Commands 0x07 and 0x08 can be **manufactured by a desynced ring**. 0x08 is the count byte of
  every MIDI frame.
* **How likely the steps are:**
  * that the collision and the START+STOP recovery cut frames in some receiver's ring:
    plausible [inferred];
  * that this exact chain froze this 272e: **not proven**.

**Confidence.**

* About 80 % that the permanent freeze is **not** a wait in the 272e's transmit or collision path.
* About 30 % for the specific STC-spin chain.
* The rest is unexplained by static analysis.

**What would settle it at the next freeze** (Oren's call, bench):

1. Does the frozen 272e ACK its own address (`q5E`)?
   * ACK with no reply: the slave is alive and the main loop is dead.
   * NACK: AA=0, i.e. stuck in SAVE, 0x07, 0x08 or BACKUP.
2. Are there bursts on the tuner's 3-wire lines P2.5 and P2.6?

---

## 5. What the Xenomorpher can do so it never triggers this

Facts from the 272e firmware that set the rules [verified unless marked]:

* **The 272e only masters from its main loop**, in these cases:
  * a QUERY (0x1A) addressed to 0x5E (`0x45AF`);
  * **any 0x1B** (`0x45D1`, no address check);
  * a 0x04/0x05 completion (`0x4674`);
  * panel notifies (`0x873A`), sent only when 0x20.4 is set **and** `[0x06D9]==0` (`0x8740`);
  * the key-22 version frame (no gate).
* **Its START comes right after the first STOP** that follows `SETB STA`. The firmware adds no gap.
  * Retries after 0x38 and zombie STAs (§1.4) therefore start **at the end of our own frame**.
* **Its 0x04-count frames always win over our 0x08 MIDI frames.** We cannot win by changing bytes
  without breaking the frame format.

Recommendations, roughly in order of value:

1. **Gap after every STOP.** Wait at least about 100–200 µs after our own STOP before the next
   START (and re-check BBF). A pending 272e frame then takes the bus unopposed instead of colliding
   with us [inferred]. This removes the whole class of collisions with retries and zombie frames.
2. **Handle ALF as "another master owns the bus".**
   * Do not abort or reset anything. Wait for BBF to clear. The 272e's longest frame is 12 bytes,
     about 1.1 ms at 100 kHz.
   * Then re-queue the frame.
   * If BBF is still set about 2–3 ms after the ALF and nothing has clocked, both masters let go.
     **Generate a STOP right away**, in milliseconds, not after 6 s.
3. **Make the bit-banged STOP a real STOP**:
   1. SCL low.
   2. SDA low.
   3. SCL high, then wait at least 5 µs.
   4. SDA high.

   Today SDA falls while SCL is high (`PresetBus.cpp` stage 2), which first creates a START that
   mid-frame receivers treat as a bus error or repeated START. That leaves orphan bytes in the
   272e and 259e rings, because neither rolls back `[0x0402]`.
4. **Never cut one of our own general-call frames mid-way** (aborts, master resets during a
   transfer). Every 272e and 259e receiver keeps the partial frame, and the ring then parses MIDI
   bytes as commands. With the 0x20.4 gate open (our boot POLL_DONE), those can include the
   flash-writing 0x07/0x08 and the re-tune.
5. **Cut down 272e transmissions while MIDI is streaming:**
   * Do not QUERY 0x5E, send 0x1B, or BACKUP the 272e during bus MIDI.
   * Ask the user not to hold Remote while bus MIDI is streaming. Nothing on our side can stop the
     key-22 version frame.
   * Optional: a 0x1D broadcast sets `[0x06D9]=1` on the 272e (`0x45DC`→`0x8921`, no address
     check). That stops its panel notifies until 0x1E (`0x45E2`→`0x8940`). Its effect on the other
     modules (259e, WPM) has not been checked, so it needs a protocol review before use.
6. **Optional 272e firmware fix** (would be 31.0C2, not built):
   * In stub `0x8960`, select SFR page 0 around `CLR STA` (save 0x84, `MOV 0x84,#0`, restore),
     so a timeout really cancels the START.
   * Zero `[0x0402]` in the 0x68/0x78 handler (`0x603A`) and in the bus-error path.
   * Consider enabling FTE (`SMB0CN=0x46`) so BUSY clears on its own after a STOP-less abort.
   * Bound the STC spins.
