# G-busstuck2: stuck-bus capture, host-side analysis (2026-12-03)

## Evidence (11-notes-b1.txt, Xeno git=9189edda)
- 4 stuck events within 71 s of bus-MIDI notes. alf_to=4, so every stuck
  event follows exactly one endTransmission that returned 4.
- bbf_at_entry=0, so Wire's wait_idle/force_clock path never ran.
- Each event:
  - msr=02000801: BBF + ALF + TDF. MBF clear, SDF clear: no STOP was seen
    after the loss.
  - last TX was a 0x0F MIDI frame. lastrx is at the same ms as lasttx (the
    slave saw traffic at the collision). end=0 after stage 3.
- The next lasttx comes 11-33 ms after each recovery, so BBF cleared within
  ms after stage 3. The next queued frame lost arbitration again (loop of 4).
- Newest decoded frame: LOAD_ACK from 5E, so the 272e was mastering the bus.
- Pads: GPIO6/GPIO1 PSR bits 16/17 read 0 on an idle bus even with ALT3|SION.
  That source is dead; discard every scl/sda field.

## (a) How ALF is cleared today
- Teensy Wire endTransmission, on ALF: clears the FIFOs (RTF|RRF), returns 4.
  It sends no STOP, does not clear MSR, and does not reset.
- The next endTransmission's wait_idle writes MSR=0x7F00 only once BBF is
  clear.
- Our pump retries on the next Task() pass, but tx_gate_open() refuses while
  BBF is set, so nothing more is sent. That is correct behaviour.
- Wire sets MCFGR2 BUSIDLE (250 us at 100 kHz). LPI2C should therefore treat
  the bus as idle once SCL and SDA have been high that long, even without a
  STOP. BBF held for over 3 s with no ISR activity points to a line actually
  held low (or the LPI2C state machine believing so), not just a missed STOP.
- Stage 1 (master reset alone) did not clear it. Stages 2+3 (9 SCL pulses,
  manual STOP, master reset and slave_reconfig) did, within about 11 ms.

### New lead H4 [hypothesis]: our own slave is stretching SCL
- Our LPI2C slave runs with GCEN + RXSTALL, so it receives every general
  call, including the winner's frame and our own partial bytes.
- RXSTALL holds SCL low while a received byte sits unread in SRDR.
- If the lost-arbitration sequence leaves the slave with RDF set and no
  interrupt firing, SCL stays low: BBF stays set, isr_count stops, no RX,
  exactly the observed signature.
- stage 1 does not touch the slave. stage 3 (slave_reconfig) does, and the
  bus frees right after.
- The unbounded 272e waits fit this too: if the 272e is the winning master
  and SCL is held for 3 s, it sits mid-transfer. Then our stage 2 manual STOP
  cuts its frame, which truncates the frame for every other receiver
  (orphan-byte path).
- Test: capture LPI2C1_SSR, SCFGR1, SIER and SRDR-pending in StuckEv, plus
  how long BBF stays set after each ALF.
  - RDF/SBF set in SSR at the stuck moment confirms H4.
  - SSR idle at the stuck moment means a foreign module holds the line (H1).

## (b) Orphan bytes from the arbitration loss itself
- No. Up to the losing bit, both masters drive identical bits (wired-AND),
  and the loser stops at the first difference. Every receiver, the 272e
  included, sees only the winner's bits; nothing partial of ours is left over.
- Orphans can come from the 3-s hold plus our stage-2 manual STOP cutting
  the winner's frame mid-way (see H4). They can also come from a winner that
  is itself stalled by a held SCL.

## (c) Hold Linn frames while the bus is not quiet
- Already done: the pump checks tx_gate_open() (BBF, last RX < 2 ms, ring
  empty, transfer windows) before every frame.
- These collisions are true simultaneous STARTs, the 272e and us within one
  bit time, so no gate can prevent them. A multi-master bus must tolerate
  them.
- What can change:
  1. After ALF, back off a random 5-20 ms, so we do not re-collide in
     lockstep with the 272e's retry.
  2. Recover from a post-ALF BBF in ms, not 3 s. If BBF persists over about
     5 ms after an ALF with no ISR activity, reset the slave engine first
     (slave_reconfig). Use SCL pulses or a manual STOP only as a last resort,
     because they cut another master's frame.
  3. Cap the retries for a frame. Today midi_tx_fails reaches 100 before a
     drop. Keep that, but the drop must never leave the frame half-sent; it
     doesn't, because an ALF loser leaves nothing behind.

## Next build (new flash request, diagnostics only)
- StuckEv: add SSR, SCFGR1, SIER and SRDR-valid, plus ms-from-ALF-to-BBF-clear.
- Separate counters: ALF vs PINLOW/timeout (today both are alf_to=4).
- Console: a one-address probe (no data byte).
