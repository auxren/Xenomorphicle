# What each 200e module does with the Xenomorpher's bus-MIDI frame (`0x0F`)

2026-12-03. Host-side static reading only: no hardware, no bus traffic, no firmware edits.

Tags: **[decoded]** = read from instruction bytes, the source, or a decoded doc, with location.
**[hypothesis]** = inference, labelled as such.

## The frame under test

Built in `software/src/PresetBus.cpp` `pump_midi_tx()` (lines ~1511-1545), sent as an I2C
general-call write (`Wire.beginTransmission(0)`), 9 bytes:

```
bend centre: 08 00 22 0F E8 00 00 40 00
note-on:     08 00 22 0F 98 00 NN 64 00
             |  |  |  |  |  |  |  |  '-- trailing filler (counted by nBytes)
             |  |  |  |  |  |  |  '----- d2 (velocity / bend MSB)
             |  |  |  |  |  |  '-------- d1 (note / bend LSB)
             |  |  |  |  |  '----------- skipped filler
             |  |  |  |  '-------------- status | bus mask (0x8 = bus A)
             |  |  |  '----------------- cmd 0x0F
             |  |  '-------------------- source (0x22)
             |  '----------------------- destination (0x00)
             '-------------------------- nBytes = 8
```

The Xenomorpher's frame matches byte for byte what the Studio H WPM (the reference master) sends
for note-on and pitch bend [decoded: `200e_bus_protocol/modules/wpm-2wireless.md:66,70`;
`200e_bus_protocol/PROTOCOL.md:195-212`].

## Verdict per module

| Module (addr) | In Oren's case | (a) ignores | (b) acts | (c) mis-parses | (d) hang/hold path from this frame |
|---|---|---|---|---|---|
| **272e** (`0x5E`) | yes | **yes** | no | no | none specific to `0x0F`; see §1 for the generic hazards |
| **259e** (`0x28`-`0x2B`) | yes | if remote is off or the mask bit does not match | **yes**: note-on sets the live pitch; bend centre is neutral | no | none found |
| **251e** (`0x5C`) | yes | **yes** for `0x98`/`0xE8` (sub-switch drops them) | only `F8/FA/FB/FC` | no | none |
| **257e** | yes | **yes** (no table entry) | no | no | none |
| **MARF / 248M** (`0x0E`) | yes | **yes** (logged as UNKNOWN) | no | no | none (bit-bang slave has a stretch failsafe) |
| **Studio H CSR** (`0x20`, a 210e clone) | yes | unknown: no firmware published | ? | ? | unknown |
| **WPM** | absent during the session | parses `0x0F` only to forward realtime to USB | no | no | n/a |
| 225e S / E | not listed in this case | **yes** (S acts only on status exactly `0xC0`; E has no `0x0F` case) | no | no | none |
| 252e | not in this case | `0x98`/`0xE8`: see note | handles note on/off, clock, **program change = RECALL** | no | n/a |
| 267e, 296e, 266e, 285e, 210e, 256e, 291e, 227e, 206e/207e | not in this case | **yes** | no | no | n/a |

No module tests byte 2 (`0x22`) except MARF, which **requires** `0x22` there to accept the long
format, and gets it. No module mis-handles the length `0x08`: the AVR32 modules never read it,
and the 8051 modules store 9 bytes and copy `min(nBytes, 16)` bytes out. Details below.

---

## 1. 272e (`0x5E`): ignores `0x0F` [decoded]

Image read: `Buchla_FW/patches/release/272Ev310b1_31.0C1.hex` (31.0C1, the image flashed
2026-10-20 per `docs/272e-RELEASE-31.0C1.md`). Disassembled with `tools/dis8051.py`.
Addresses below are 31.0C1 (= 31.0b1).

### 1.1 Receive path [decoded]

* SMBus vector `0x003B` → `0x5018` → ISR `0x5F94`; the case table is on `SMB0STA` (`0x5FA9 MOV R7,0xC1`).
  It does no address filtering. Data byte handler `0x6047`: the first byte of a frame is stored
  as the byte countdown `[0x0402]`. If the free space `[0x0403:0x0404]` is less than that count,
  `LCALL 0x85C4` flushes the ring (`0x604D`-`0x6064`). Every byte, the length byte included, goes
  into a 256-byte ring at `0x040F+`, and frames-waiting `[0x0522:0x0523]` is incremented when
  the countdown reaches 0 (`0x606D`-`0x60BE`).
* Frame pop `0x84D3` → `0x65F5`. It zeroes a 16-byte buffer at `0x0772` (`0x84E2`, `R5=0x10`),
  reads nBytes, copies `min(nBytes,16)` bytes and skips the rest (`0x6656`-`0x66E3`). It disables
  only ESMB0 while it copies (`0x6617 ANL EIE1,#0xFD` … `0x66F4 ORL EIE1,#0x02`). That window is
  a few hundred cycles; an incoming byte in it is clock-stretched briefly, nothing more.
* The 9-byte frame fits. With nBytes = 8, the dispatcher sees `0x0772`=dest `00`,
  `0x0773`=src `22`, `0x0774`=cmd `0F`.

### 1.2 Dispatch [decoded]

`0x455F`-`0x456E` pops a frame. `0x4571 MOVX A,@DPTR` (cmd) → `LCALL 0x4C51` (Keil CCASE) with an
inline table at `0x4575`: `{45E8:04, 462F:05, 45A6:14, 4594:16, 459D:17, 45AF:1A, 45D1:1B,
45DC:1D, 45E2:1E}`, terminator `00 00`, default `0x467C`. **`0x0F` is not in the table.**

`0x467C JB 0x20.4` is the gated chain at `0x4682`, open once a POLL_DONE has been seen; the
Xenomorpher sends one at boot. The chain is `DEC A`→`0x01`, `ADD #0xFA`→`0x07`, `DEC`→`0x08`,
`ADD #0x06`→`0x02`. For cmd `0x0F` the accumulator runs `0E → 08 → 07 → 0D`: no match, so it goes
`LJMP 0x4762`. There `[0x076B]` (the recall-pending flag) is 0, so it goes `LJMP 0x455F` (next
frame). With `0x20.4` clear, `0x467F LJMP 0x455F` directly.

**Result: a `0x0F` frame costs the 272e one ring copy and a few dozen instructions. No state
change, no reply, no flash write.** The status, note and velocity bytes are never read.

The 272e's own frames go to SLA `0x00` (`0x8080 CLR A; MOV R7,A` → `0x75CF` → `0x859F`, which
stores R7 at `0x0510`, the SLA the ISR sends at `0x5FDD`). Any general-call-ACKing slave (251e,
259e, 257e, the Xenomorpher) therefore ACKs them, and the ISR's retry-forever-on-NACK
(`0x5FF2 STO+STA`, `0x602C STA`) is not triggered in this case. [decoded addresses; the "not
triggered" part is a hypothesis that depends on those slaves staying up.]

### 1.3 Generic hazards in the 272e receive path (not specific to `0x0F`)

1. **Off-by-one in the ring's free-space check [decoded].** `0x6052`-`0x6062` flushes only when
   `free < nBytes`, but `nBytes + 1` bytes are stored. When `free == nBytes`, the frame is stored,
   free goes to `0xFFFF`, and the write index overwrites the oldest unread byte, which is the
   **length byte** of the oldest pending frame. If the main loop pops that frame before the next
   frame triggers the flush, the ring desynchronises: payload bytes are read as lengths and as
   command bytes.
   * [hypothesis] A MIDI note number `NN` in 0..38 then lands in the cmd slot. That range contains
     `0x01 0x02 0x04 0x05 0x07 0x08 0x14 0x16 0x17 0x1A 0x1B 0x1D 0x1E`.
   * Precondition: about 28 frames unread with exact fill. For example, 28 nine-byte frames
     leave 4 bytes free, and then one five-byte frame arrives (`9·28 = 252`).
   * At the observed rate (≤4 frames per Task pass, ~50-130 frames over 20 min) the 272e would need
     a main-loop stall of many seconds. The R1 coalescing in 31.0C1 removed the known 2 s stall.
     **Judged unlikely here.**
   * The 259e has the identical check (`0x6DEA`-`0x6DFC` in `259e-analysis/v312/listing.asm`).
     It is shared Buchla library code.
2. **An unbounded `JB SMB0CN.BUSY,$` at `0x884E` remains in 31.0C1 [decoded].**
   * SMBus free and SCL-low timeouts are off: `0x8791 MOV SMB0CN,#0x44` sets only ENSMB and AA.
   * The wait is reached only from SAVE `0x02` (`0x469A`), `0x07` (`0x46E2`) and `0x08`
     (`0x472E`), all behind `0x20.4`. It is not reached from `0x0F`.
   * If BUSY is stuck because a START had no STOP after it, the main loop spins. The panel is dead
     and QUERY goes unanswered, but interrupts stay on.
   * The 31.0C1 timeout patch bounded `0x500E`/`0x763C`/`0x85AB` and the card waits, not this
     one (`docs/272e-RELEASE-31.0C1.md`, `docs/272e-LOCKUP-ANALYSIS.md` §7 lists it as `0x8848`
     in 30.8 numbering).
   * [hypothesis] The spin ends at the next STOP on the bus, so it hangs for good only if the bus
     carries no more complete frames.
3. **Interrupt-off windows [decoded]: flash byte write `0x7E25`, page erase `0x80B9`, BACKUP
   `0x4F81`, RESTORE `0x6D2E`.**
   * During these windows the SMBus slave can clock-stretch an incoming byte. An erase lasts about
     20 ms; BACKUP or RESTORE last the whole transfer.
   * None is reachable from `0x0F`.
   * The two `JNB SI,$` waits in BACKUP/RESTORE (`0x5D1A`, `0x5E64`) are still unbounded in 31.0C1.

### 1.4 What this means for the 272e freeze

[decoded] No path exists by which the content of `08 00 22 0F 98/E8 …` changes 272e state, makes
it transmit, or waits on anything. [hypothesis] The 2026-12-03 freeze (no QUERY reply, Remote
dead, cleared by a power cycle) is therefore more likely **collateral of the bus-stuck events**
than a reaction to the MIDI frame. "No QUERY reply" means either the main loop is not running or
the SMBus slave is not. Of the waits the 272e firmware can reach from the bus, the one that
survives in 31.0C1 and gives exactly that picture is `0x884E`. But it needs a SAVE/`0x07`/`0x08`
frame, and it self-clears on the next STOP. So it does not fit well unless such a frame was seen
(or manufactured by hazard 1) while the bus was wedged. No firmware mechanism found here explains
a permanent freeze from `0x0F` traffic alone.

Suggested discriminators for the next occurrence (bench, Oren's call):

* While the 272e is frozen, note whether the Xenomorpher still sees traffic or BBF.
  * BBF permanently set with the 272e frozen would mean the 272e is holding a line. SI pending
    with interrupts off is the only way decoded here.
  * BBF clear and other modules answering QUERY points at the 272e main loop.
* Replay the same MIDI stream with only the 272e's QUERY polled, and the 259e/251e unplugged if
  practical.

---

## 2. 259e (`0x28`-`0x2B`): acts on note-on and pitch bend [decoded]

Source: `Buchla_FW/docs/259e-BUS-COMMAND-DISPATCH.md`.

* The ISR stores every byte, with no address filter (§1.2). Pop `0x9061`/`0x74D0` strips the length
  and copies `min(nBytes,16)`. The frame is byte-correct for this parser, and frame offset 5 is
  never read (§5.1, lines ~405-418).
* `0x0F` is in the **second switch** (`0x4523 ADD A,#0xF9 / JZ 0x45F1`). That switch is dead
  unless remote-enable `[0x0694]` = 1 (`0x4509`-`0x450D`) (§2.2-2.3).
* Mask gate: `(1 << sel) & (status & 0x0F)` → bit `0x21.1` (`0x7BAB`-`0x7BC5`). For status `0x98`
  or `0xE8` (mask 8), **only the unit at `0x28` acts** (§5.2 table).
* Note-on `0x7BE2`: frame[6] = note → `0x771E` → `0x93F4` writes XDATA `0x0584:0x0585`, the live
  principal-oscillator pitch in RAM, not flash (`259e-analysis/v312/listing.asm` at `0x93F4`).
  Velocity (`0x64`) is never read. There is no note-off.
* Pitch bend `0x7C3B`: `(MSB<<9)|(LSB<<2)` + `0x8001`, then `>>3` → `0x06BD:0x06BE`. For
  `LSB=00, MSB=40`: `0x8000 + 0x8001 = 0x0001` (16-bit), `>>3 = 0`, i.e. **neutral**. The bend
  is applied only while remote is on (`0x73DF`/`0x73F8`).
* There is no reply. The poll-reply trigger `0x8E7E` is called only from `0x4662` (UI events) and
  `0x6887` (pot scan) (§2.3), so MIDI does not make the 259e transmit.
* (c) No mis-parse. (d) No wait or hold in the MIDI handler.
* [hypothesis] A SAVE taken after test notes would persist the MIDI-set pitch into the slot.
* The same off-by-one ring check as the 272e applies (§1.3 item 1).

## 3. 251e (`0x5C`): ignores these two frames [decoded]

Source: `docs/251e-BUS-COMMAND-DISPATCH.md:128,149-155`, and a jump-table scan of
`251Ev307.hex` (table `0x80013018`, entry 15 = `0x80008b9c`).

* The command comes from `rxbuf[3]` unconditionally. `rxbuf[0]` (length) and `rxbuf[2]` (`0x22`)
  are never examined (lines 85-90).
* `0x0F` sub-switch on `rxbuf[4]` (the status byte) acts only on `F8/FA/FC/FB`. For `0x98` and
  `0xE8` it takes the "other → drop" path.
* There is no reply. The RX buffer is a 16-byte ring that wraps at index 15 and is zeroed after
  each dispatch, so a 9-byte frame fits.

## 4. 257e: ignores [decoded]

`docs/257e-BUS-COMMAND-DISPATCH.md:77,98-104`. The jump table at `0x8000db3c`, entry for `0x0F`
= `0x8000ba06`, is the "not handled" tail. I re-confirmed this with a scan of `257Ev302.hex`
(below).

## 5. MARF / 248M (`0x0E`): ignores, logs [decoded]

`marf/src/bus200e.c`:

* Long frame accepted at line 146: `n >= 4 && f[2] == 0x22 && f[0] == n-1` gives
  `9 >= 4`, `0x22`, `8 == 8`.
* `f[3]=0x0F` hits `default: c.op = UNKNOWN` (lines 166-168). `dispatch()` logs it only
  (line 131).
* `FRAME_MAX 12` (line 14) ≥ 9.
* The bit-bang slave (`marf/src/i2c_bb.c`) stretches SCL only when it intends to ACK
  (cooperative ACK, `BUS200E_COOP_ACK 1`). A TIM10 failsafe force-releases a stuck clamp
  (lines ~485-500).

## 6. 225e: ignores [decoded]

* S (`225Sv323_Primo.hex`) dispatches cmd `0x0F` to `0x1972`. There `0x1983`-`0x198D` loads
  buf[3] (status) and does `XRL A,#0xC0 / JZ`: **it acts only when the status is exactly `0xC0`**
  (program change, mask 0). It then checks buf[4] against `[0x03AF]`, and slot `< 0x1E` →
  RECALL `0x55E4`. Statuses `0x98` and `0xE8` take `LJMP 0x18C1` (next frame).
  Disassembled here with `tools/dis8051.py`.
* E: no `0x0F` case in either dispatch (`docs/225e-CMD03-POLL-REPLY-HANDLING.md` §3).

## 7. Modules not in this case: jump-table scan and protocol-repo notes

AVR32 images, 30-entry command jump tables found by a byte scan for this survey (the method
reproduces the 251e and 257e tables above):

| Image | Table | `0x0F` |
|---|---|---|
| `252Ev302` | `0x80014f3c` | handled → `0x8001166c` |
| `218Ev311` | `0x8000ec2c` | handled → `0x8000aa82` |
| `226Hv301` | `0x8000ec38` | handled → `0x8000c40c` |
| `267Ev301` | `0x8000f124` | = default (ignored) |
| `296Ev303` | `0x8000e0e0` | = default (ignored) |

Protocol-repo decodes (`200e_bus_protocol/modules/*-preset-record-format.md`):

* 252e: note on/off, clock, and **program change (event 96) RECALLs slot ≤ 29 when the module has
  not been polled, not gated by remote**. This is not triggered by `0x98`/`0xE8`, but any future
  `0xC?` status would trigger it.
* 218e: queues note on/off.
* 226h: events beyond its table bound, so MIDI is ignored.
* 292e: note-on only, and only at `0x48`.
* 250e: realtime only.
* 281e: handler exists in some versions.
* 260e and 261e: handler exists; what it does is not decoded.
* No `0x0F` handler: 210e, 206e/207e, 256e, 266e, 267e, 285e, 291e, 296e, 227e (P4).

## 8. Answers to the two cross-cutting questions

* **`0x22` at byte 2.** No module treats it as anything. The 251e, 257e, 259e, 272e and 225e
  never read the source byte on these paths. MARF requires it to be `0x22` and it is. [decoded,
  sources above]
* **Length `0x08`.**
  * The 251e and 257e never read it.
  * The 259e, 272e and 225e count by length, so they store exactly 9 bytes and copy
    `min(8,16)`.
  * MARF checks `f[0] == n-1` and passes.
  * The only length-related hazard is the shared off-by-one free-space check (§1.3 item 1). It
    concerns ring occupancy, not this frame's length. [decoded]

## 9. Side observation on arbitration (Xenomorpher side) [hypothesis]

Module-originated general-call frames start `04 …` (QUERY reply, poll reply, notify). If one of
them starts at the same instant as a Xenomorpher MIDI frame `08 …`, both address phases are
identical (`0x00`). The first differing bit is bit 3 of the length byte (`0x08` vs `0x04`), so
**the Xenomorpher loses arbitration and the module wins**. A master that loses in the data phase is
not switched into slave receive, so the Xenomorpher also misses the winning frame ("no RX").
That pattern is consistent with "dropped frame" coinciding with a bus-busy observation. Whether
the Teensy LPI2C master then holds BBF until it clears ALF is a Xenomorpher-side question that
this survey does not answer.
