# Review: commit 6dbd1ddd (bus-collision-fix), "real STOP in recovery, post-STOP gap and backoff after lost arbitration"

Reviewed 2026-12-03 on the host. Diff `4ec4e495..6dbd1ddd`. No files changed, nothing flashed, no hardware touched.

What I checked:

* Read in full: `software/src/BusRelease.h`, `software/src/PresetBus.cpp`, `software/test/test_bus_release.cpp`,
  `docs/bench-evidence/272e-collision-path.md` §3–§5, and the stuck events in `docs/bench-evidence/busstuck3/`.
* The Teensy core and Wire code the change depends on:
  * `~/.platformio/packages/framework-arduinoteensy/libraries/Wire/WireIMXRT.cpp`;
  * `cores/teensy4/digital.c` (`digitalWrite`, `pinMode`, `digitalRead`);
  * `cores/teensy4/delay.c` (`micros`).
* Built `pio run -e T41_console` at 6dbd1ddd. It succeeded: RAM1 has 82624 bytes free for local variables.
  Then ran `nm -C -S` on the ELF.
* Compiled and ran `test_bus_release.cpp` on the host: 2028 checks, 0 failures.

## Verdict

There are two blocking defects. One claimed effect does not happen, and one path is unsafe.

| # | Sev | Where | Problem |
|---|-----|-------|---------|
| H1 | High | `PresetBus.cpp:1549-1552` | The "set HIGH before pinMode" step does not set the output latch. The first stage-2 recovery after a boot still drives SDA low while SCL is high. That is a START, the same START+STOP the commit says it removes. |
| H2 | High | `PresetBus.cpp:82,114,1872` | `int32_t(now - backoff_until_ms) < 0` uses a deadline that is never cleared. After 24.86 days of uptime (or 24.86 days after the last ALF), every gated master TX is refused for the next 24.86 days. |
| H3 | High (claim not met) | `PresetBus.cpp:1593` vs `1604` | The 50 ms limbo threshold is overridden by the `now - last_rx_ms < 3000` test. In the 272e collision it is meant for, recovery comes at about 3.05 s, not 50 ms. |
| M1 | Medium | `PresetBus.cpp:111,1593-1609` | Limbo only shortens recovery when no general-call (GC) frame arrived in the last 3 s and no transfer command was seen in the last 5 s. That is exactly when the winner is a non-GC transfer we cannot see (0x50 card traffic). Recovery would then pulse SCL into that live transfer. This depends on a single transaction holding BBF for 50 ms or more, which I could not confirm. |
| L1–L8 | Low | below | Stale-ALF misclassification, a latent `micros()` clamp hang, a gap that duplicates an existing gate, ITCM placement, test coverage. |

---

## Q1. The pin sequence

### digitalRead(18) after pinMode(OUTPUT_OPENDRAIN): yes, it reads the pad

* `pinMode` writes the mux as `5 | 0x10`, i.e. GPIO with SION set (`digital.c:187`).
* For OUTPUT_OPENDRAIN it writes the pad as `DSE(7) | ODE` (`digital.c:173`) and sets GDIR (`digital.c:169`).
* `digitalRead` returns `*(p->reg + 2)`, which is PSR (`digital.c:159`).
* With SION forced on and ODE set, PSR is the line level.
* Releasing the line reads high because of the external 4k7 pull-ups to 3.3 V
  (`hardware/xenomorpher/README.md:56`). `pinMode` turns the internal keeper/pull off, so those pull-ups are what make it work.
* Pins 18/19 are GPIO6 bits 17/16 (`core_pins.h:77-78`).

So `ReleaseSda()` sees the real SDA. (This differs from the ALT3 readout in `pad_sda()`, which busstuck3 shows reading 0/0 even on an idle bus.)

### H1: "setting the pins HIGH before pinMode" is NOT glitch-free

The new code at `PresetBus.cpp:1549-1552`:

```cpp
    digitalWrite(18, HIGH);
    digitalWrite(19, HIGH);
    pinMode(18, OUTPUT_OPENDRAIN);
    pinMode(19, OUTPUT_OPENDRAIN);
```

* `digitalWrite` only writes the data register (DR_SET/DR_CLEAR) when GDIR is already set for the pin (`digital.c:124-130`).
* Otherwise it rewrites the pad control register: `DSE(7)|PKE|PUE|PUS(3)|HYS` (`digital.c:131-138`).
* So when GDIR is 0, the "HIGH" lands in the pad register, not in DR.
  * Side effect: it also clears ODE while the mux is still ALT3 (LPI2C). That lasts a few instructions; low risk, not verified.
* `pinMode(18, OUTPUT_OPENDRAIN)` then sets GDIR and switches the mux to GPIO. The pin now drives whatever DR holds.
* The GPIO DR reset value is 0. Only two things in this firmware ever set DR bits 16/17:
  * Wire's `force_clock()` (`WireIMXRT.cpp:241`, `*portSetRegister(sda_pin) = sda_mask`). It runs only when `wait_idle()` has seen BBF for more than 16 ms.
  * A previous stage 2: `GenerateStop` ends with `scl(true); sda(true)`.
* Nothing else writes GPIO6_DR or pins 18/19 (checked with grep over `software/src`).

What happens on the first stage-2 run after a boot in which `force_clock()` never ran:

1. `pinMode(18, ...)` drives SDA low while pin 19 is still on the LPI2C mux and released high. SDA falls with SCL high: that is a **START**.
2. `pinMode(19, ...)` drives SCL low.
3. `ReleaseSda` does `sda(true)` (SDA rises while SCL is low, so no condition). It reads SDA high and returns 0.
4. `GenerateStop` produces a STOP.

The wire therefore sees START then STOP, the very thing the commit message and `BusRelease.h:7-11` say this replaces. The first recovery after a boot is the one the busstuck runs actually exercise.

* In every other case the pre-write does nothing either: when GDIR is already 1, DR is already 1 from the previous exit.
* The host model in `test_bus_release.cpp` starts with `scl = sda = true` and has no DR/GDIR state, so it cannot catch this.

**Minimal fix.** Do what `force_clock()` does (`WireIMXRT.cpp:240-245`): set the latch first.

```cpp
GPIO6_DR_SET = CORE_PIN18_BITMASK | CORE_PIN19_BITMASK;   // or *portSetRegister(18) = digitalPinToBitMask(18); same for 19
pinMode(18, OUTPUT_OPENDRAIN);
pinMode(19, OUTPUT_OPENDRAIN);
```

Then remove the two `digitalWrite(..., HIGH)` calls.

### GenerateStop / ReleaseSda logic (`BusRelease.h:37-57`)

* With DR preset correctly, the order is right: SCL low, then SDA low, then SCL high, then SDA high. No START, one STOP.
* L7 (Low, same as the old code): `ReleaseSda` stops at the first pulse after which SDA reads high.
  * If a slave *transmitter* just shifted out a '1', the SCL fall in `GenerateStop` step 1 makes it put its next bit on SDA.
  * If that bit is 0, releasing SDA in step 4 makes no STOP.
  * Stage 3 still re-checks BBF, so this ends in "still stuck", not silent damage.

---

## Q2. last_stop_us races, the `| 1` sentinel, and wrap

Where it is written and read:

* Written in loop context at `PresetBus.cpp:93` and `:112`, and in the ISR at `:271`.
* Read in `tx_gate_open()` at `:1873`.
* It is an aligned `volatile uint32_t`, so every load and store is a single access.

Findings:

* **No race I can construct.** `tx_gate_open` reads BBF (`:1871`) *before* it reads `last_stop_us` (`:1873`).
  * If the STOP lands between the two reads, the slave ISR preempts the loop (priority 144, thread mode can always be preempted) and stamps before the load.
  * If the STOP lands after the read, BBF was set at `:1871` and the gate is already closed.
  * There is a theoretical sub-microsecond window: master BBF clearing a few cycles before the slave's SDF interrupt is taken. Not shown to matter. The slave filter (`FILTSDA/SCL(2)`, `:1759`) is shorter than the master's (`FILTSDA/SCL(5)`, `WireIMXRT.cpp:492`), so the slave should see the STOP first.
* **Loop store vs ISR store.** If the ISR preempts `etx` between `micros()` and the store, the loop overwrites a newer stamp with one that is a few µs older. Effect: the gap is a few µs shorter. Negligible.
* **Sentinel.** `micros() | 1` is off by at most 1 µs, and it keeps 0 meaning "never". Fine.
* **Wrap.** `GapOk` uses unsigned subtraction (`BusRelease.h:60`), so it is correct across the 71.6-min `micros()` wrap; `test_gap_wrap` covers that.
  * The only oddity: if no STOP happens for a whole wrap period, there is a spurious 300 µs hold once every 71.6 min. Harmless.
* **L4.** On NACK (r == 2), Wire queues `CMD_STOP` and returns at once (`WireIMXRT.cpp:133-137`), so the stamp is about 10 µs before the real STOP. Negligible against 300 µs.
* **L3 (scope, not a bug): the gap duplicates an existing gate for GC traffic.**
  * Every GC frame our slave hears, including the self-echo of our own frames, leaves events in the ring.
  * `tx_gate_open` refuses while the ring is non-empty (`:1859`). After the drain it refuses for 1–2 ms on `now - last_rx_ms < 2` (`:1861`; `drain_ring` stamps `last_rx_ms`, `:498`).
  * So at least 1 ms after any GC STOP already existed, and `GapOk` adds nothing there.
  * It adds protection only in three cases:
    * after our own non-GC transactions (the WPM probe to 0x50 at `:606` and `master_probe_card` at `:1208`, which produce no echo);
    * after NACKs;
    * after a clean ALF wait (`:112`).
  * Also, from memory of the LPI2C RM and not verified here: SSR.SDF is set only for transactions the slave was addressed in. If so, STOPs of foreign 0x50 traffic are never stamped.
  * Keep this in mind when reading the next bench run. If collisions continue, the 300 µs gap was not what was missing.

---

## Q3. The 3 ms busy-wait in etx()

Every `etx` caller I could find, all loop or setup context:

* `pump_broadcast` (`:553`), `try_query_reply` (`:1718`), `pump_midi_tx` (`:1676`), `probe_wpm` (`:607`). All are reached from `Task()`, which `loop()` calls at `Main.cpp:1416`.
* `master_send_frame` (`:1215`). Reached from `Bus200eMasterTask` and from `SendRawFrame`.
  * `SendRawFrame` callers: the console (`Main.cpp:1924`), `XyChordPump` (loop, `Main.cpp:1419`), `Bus200eBridgeUsb::Task` (loop, `Main.cpp:1421`), `CalRoutinePorts` `Send` (`CalRoutinePorts.cpp:653`, driven by `cbus.Tick()`).
* `master_probe_card` (`:1209`).
* `card_serve_enable_at`: the firmware-card "already answers" probe (`:927`) and the self-test (`:981,983,995,997`). Reached from:
  * `FwCardEarlyServe()` in `setup()` (`Main.cpp:561`);
  * `Init()` (`:1817`);
  * the console `k` (`Main.cpp:2195`);
  * the USB bridge (`Bus200eBridgeUsb.cpp:49`);
  * `master_backup_impl` (`:1297`).

Findings:

* **Which callers can hit an ALF.** All of them. Any START that coincides with another master's START can lose: GC frames lose on the count byte, and a probe to 0x50 or 0x29 can lose on an address bit.
  * The gated callers get there only on a truly simultaneous START.
  * The ungated self-test and firmware probe can also start while another master is mid-frame (see L1).
* **IRQs off.** No `etx` caller runs with PRIMASK set. `ScanI2C()` does call Wire with `noInterrupts()` (`Main.cpp:99`), but it calls `Wire.endTransmission` directly, not `etx`.
* **L2 (latent): the bound uses `micros()`, which cannot exceed millis*1000 + 1000.**
  * `micros()` clamps the sub-millisecond part at 1000 (`delay.c:118`).
  * With SysTick blocked (PRIMASK set, or a caller at priority 32 or more urgent), `micros() - w0` never reaches 3000.
  * So `PresetBus.cpp:110` would spin forever while BBF is held.
  * Nothing does that today. Bounding the wait with `ARM_DWT_CYCCNT` would make it context-proof.
* **Card setup at boot.**
  * An ALF in the `FwCardEarlyServe` self-test adds at most 3 ms per `etx` inside `setup()`, with IRQs on, so the card ISR keeps serving.
  * The firmware retry loop (`:992-998`) retries only on `at_card == 5`, so an ALF (4) is not looped on.
  * Worst case, added on top of the existing wait_idle timeouts (16 ms each): about 80 × 3 ms. Not a hazard.
* **During card serving.** If a module reading our served card is the winner, BBF stays set for the 3 ms while our ISR serves it (IRQs on). Then `alf_limbo` is set, but `slave_active` (`:1601`) prevents a false recovery. No harm.
* **L1: stale ALF counted as new.**
  * Wire leaves ALF set in MSR after an arbitration loss. It is cleared only by a successful `wait_idle` (`WireIMXRT.cpp:91`).
  * If the next `endTransmission` fails in `wait_idle` (BBF for more than 16 ms and `force_clock` fails), it returns 4 with the *old* ALF still set (`WireIMXRT.cpp:100`).
  * `etx` then counts a new ALF, busy-waits 3 ms, sets `alf_limbo` and a backoff.
  * Only the ungated callers (`:927`, `:981-997`) can call `etx` with BBF held for more than 16 ms.
  * Fix: clear `LPI2C1_MSR = LPI2C_MSR_ALF` after handling it in `etx`, or require `dt` to be under 16 ms before treating r == 4 as an ALF.

---

## Q4. Does the 50 ms limbo threshold fire during a legitimate long foreign transfer?

The tests that run once the threshold is reached (`PresetBus.cpp:1599-1608`):

1. `slave_active`: `stats.isr_count` changed since the previous over-threshold check.
2. `now - last_rx_ms < 3000`: something was drained from the GC ring in the last 3 s.
3. `xfer && now - xfer < 5000`: a BACKUP/RESTORE command was parsed in the last 5 s.

Any of these resets `bbf_since_ms = now`.

### H3: in the 272e collision, limbo cannot fire for about 3 s

* In busstuck3 the stuck event shows `lasttx@478568 ... lastrx@478568` (`busstuck3/11-notes-b1.txt:41`, `13-final.txt:74`). The winner's GC bytes reached the ring at the moment of the ALF.
* Our own MIDI frames before it also stamp `last_rx_ms` through their self-echo drain (`:1683`, `:498`).
* So with limbo set, test 2 holds for 3 s:
  * the check at `:1593` passes every 50 ms;
  * `:1604` resets `bbf_since_ms` each time;
  * recovery comes at about ALF + 3000–3050 ms.
* The old code recovered at ALF + 6000 ms (held_ms=3000 after one reset by the same test; that matches the recorded `t=484568 = lasttx + 6000`).
* So the change halves the stuck time. It does not give the "STOP in milliseconds" that `272e-collision-path.md` §5 item 2 recommends.
  * Per that doc, during the stuck window every 272e send costs about 0.5–1 s of frozen 272e main loop and is dropped.

### M1: where limbo does take effect, it is the unsafe case

* Limbo can only fire at 50 ms when no GC frame was drained for 3 s **and** no transfer command was parsed for 5 s.
* Then the winner of our ALF was a transaction our slave does not see: non-GC traffic, i.e. 0x50 card traffic between a module and a WPM or real card.
* That is the case the comment at `:106-108` says must never have its pads touched.
* If that one transaction holds BBF for more than about 50–100 ms (two over-threshold samples, because of `seen_isr`), `bus_stuck_recover()` runs mid-transfer:
  * stage 1 resets our master (`:1523`);
  * BBF is still set, so stage 2 takes the pads;
  * it pulses SCL while SDA is low (a FRAM/card transmitting a 0, or a receiver ACKing), then forces a STOP;
  * result: a cut or corrupted backup.

Can that trigger occur?

* **An ALF against such a transfer.**
  * Gated TX is held by `FOREIGN_XFER_WINDOW_MS`/`FOREIGN_XFER_GAP_MS` (`:1868-1870`) only if a loop pass saw BBF in the last 20 ms. Loop stalls of 20 ms or more do happen (a preset save or recall, a card flush).
  * A transfer started without any GC command we parse (for example a module's own front-panel card operation) has no such hold.
  * The ungated self-test and firmware probe have no hold at all.
* **The 251e transfer outlasts the 5 s holdoff.** It runs about 7 s (`docs/200e-conformance.md:76`), longer than `:1605`'s 5 s.
* **A single transaction of 50 ms or more.** This is the condition I could not establish.
  * 50 ms is about 550 bytes at 100 kHz.
  * The repo records the 251e's 63120 bytes in 7 s and inter-chunk gaps up to 5.2 ms, but not its chunk length.
  * Under the old 3 s threshold this whole path needed one 3 s transaction, which nothing on this bus does.

**Minimal fix for H3 and M1 together.** Use the short threshold only when the winner was a GC frame:

* The slave matched it, so `etx_stats.alf_ssr & LPI2C_SSR_GCF` is set. In busstuck3 it reads `ssr=03005004`, and GCF is bit 14.
* Such a frame is at most 12 bytes, about 1.1 ms.
* For that case only, drop test 2 (`last_rx_ms`) but keep test 1. Byte flow of a live GC frame raises RDF, so `slave_active` still guards it.
* Leave the 3 s path unchanged for a non-GC winner.

### alf_limbo clearing

* It is cleared at `:1579` (any `Task()` pass that reads BBF clear) and at `:1517`. It cannot stick across an idle bus.
* It can apply to a *later* BBF episode only if no loop pass sampled the idle gap between the two. That is not shown to matter.

---

## Q5. Behaviour change for callers that bypass tx_gate_open

* A correction to the premise: **the WPM probe does use the gate** (`probe_wpm`, `:600`). It is therefore now also held by the backoff and the gap. Effect: it retries on a later pass. `wpm_last_probe_ms` is stamped only after the gate opens (`:601`), so cadence and hysteresis are unchanged.
* The callers that really bypass the gate:
  * `card_serve_enable_at`'s firmware probe (`:926-930`) and self-test (`:979-1003`);
  * `ScanI2C` (no `etx` at all).
* Changes for those `etx` calls:
  1. r == 0/2 now stamps `last_stop_us`. That holds the next gated TX for up to 300 µs. Harmless.
  2. On ALF: an extra wait of up to 3 ms, `alf_limbo`, and a 2–9 ms backoff on the gated callers.
     * Return codes are unchanged, so the self-test verdict and the firmware retry loop (`== 5`) behave as before.
  3. Via L1, a `wait_idle` failure after an earlier ALF is now handled as an ALF too.
* `master_probe_card` reports "claimed" while the gate is shut (`:1207`). For up to 9 ms after an ALF, `Bus200eMasterFindFreeCard` can reject 0x51 as taken. That already happens for any other closed-gate reason. Low.

---

## Q6. What the diff breaks or misses

### H2: the backoff deadline breaks after 24.86 days

* `backoff_until_ms` starts at 0 (`:82`) and is only ever set to `millis() + 2..9` (`:114`). It is never cleared.
* `:1872` refuses TX when `int32_t(now - backoff_until_ms) < 0`.
* With no ALF since boot, `now - 0` becomes negative as an int32 at `millis() >= 0x80000000` (24.86 days). From then until `millis()` wraps at 49.7 days, every gated TX is refused:
  * bus MIDI, broadcasts, QUERY replies, the WPM probe, boot POLL_DONE;
  * master BACKUP/RESTORE/QUERY;
  * the X+Y chord;
  * the bridge and Cal Routine sends through `SendRawFrame`.
* The same happens 24.86 days after any ALF.

**Fix.** Store a start time and a duration and compare the unsigned elapsed time:

```cpp
// set
backoff_t0 = millis();
backoff_len = BusRelease::Backoff(backoff_seed);
// test
if (backoff_len && millis() - backoff_t0 < backoff_len) return false;
```

Or clear `backoff_until_ms` once it has passed, and treat 0 as "none".

### Backoff length vs the X+Y chord and QUERY replies: no problem

* The chord retries every 250 ms, up to 12 times (`XyChord.h:35-36`), and waits 300 ms between its two frames.
* `try_query_reply` does not count gate refusals as tries (`:1707`).
* A 2–9 ms hold is invisible to both.
* `pump_midi_tx` already sent at most one frame per pass, because of the 2 ms rx-quiet after each self-echo. The 300 µs gap changes nothing there.

### L6: ITCM placement

* `etx` is not FLASHMEM and is in ITCM (`0x0003081a`, 398 B).
* `bus_stuck_recover()::TeensyPins::wait_us` was emitted out of line into ITCM (`0x0002ee60`, 40 B, plus a veneer from the flash-resident `bus_stuck_recover`). It is an in-class method, so FLASHMEM on it would be dropped by LTO in any case.
* RAM1 is healthy (82624 B free), so there is nothing to act on. If space gets tight, moving the ALF branch out of `etx` into a `FLASHMEM __attribute__((noinline))` helper is the place to start.

### L8: tests

* `test_stop_after_lines_left_high` sets `scl = sda = true`, which is already the model's default, so it repeats `test_stop_is_a_real_stop`.
* No test covers the PresetBus glue (the DR/GDIR pre-set, H1) or the backoff comparison (H2). The H2 comparison is plain arithmetic and easy to move into `BusRelease.h` and test.

### Other observations, no defect found

* `alf_limbo` and `backoff_until_ms` are touched only from loop context (`etx`, `bus_stuck_check`, `bus_stuck_recover`, `tx_gate_open`). No ISR access, so no race.
* Nothing in the diff touches PhzConfig, the boot order or flash writes.

---

# Re-review: c493fe30 (`git diff 6dbd1ddd c493fe30`), scoped to H1, H2, H3/M1 and the micros() hazard

Done 2026-12-03 on the host. No files edited, no hardware touched.

Checks:

* `pio run -e T41_console` at c493fe30 succeeds. RAM1 still has 82624 B free for local variables. `etx` is still in ITCM and grew to 458 B.
* `test_bus_release.cpp` passes: 2034 checks, 0 failures.

## Verdict

| Item | Status |
|------|--------|
| H1 | Fixed |
| H2 | Fixed |
| micros() hazard | Fixed |
| card_serving move | No issue |
| H3 | Fixed, if SBF behaves as assumed |
| M1 | Mostly closed, with two narrow gaps. Neither blocks merging. Both are one-line hardenings. |

The open question is SBF. Nothing in the repo or in the bench evidence shows that SBF stays 0 while a foreign 0x50 transfer runs. That has to be confirmed (a bench capture, or the i.MX RT1062 RM text) before M1 can be called closed.

## H1: fixed

* `PresetBus.cpp` stage 2 now writes `GPIO6_DR_SET = CORE_PIN18_BITMASK | CORE_PIN19_BITMASK` before the two `pinMode` calls.
* Pins 18/19 are GPIO6 bits 17/16, and the matching set register is GPIO6_DR_SET (`core_pins.h:77-78, 202-203`).
* This is the same order as `force_clock()` (`WireIMXRT.cpp:240-245`).
* The latch is 1 when `pinMode` switches the mux, so the pins come up released. There is no START.
* The `digitalWrite` calls that rewrote the pad register are gone.

## H2: fixed

* `BusRelease::Window` compares the unsigned elapsed time `now - t0 < len` and sets `len = 0` once that is false.
* A window that was never started never blocks. `test_window` covers that case at `0x80000000`, across the wrap, and far in the future.
* Residual (Low, harmless): if `Active()` is not called for 49.7 days after a `Start()`, the first call can report a spurious ≤9 ms hold. In practice `tx_gate_open` calls it every pass.
* `Start`, `Active` and the `len` read in DebugDump all run in loop context. There is no ISR access.

## micros() hazard: fixed

* The wait is now bounded by `ARM_DWT_CYCCNT - c0 < (F_CPU_ACTUAL / 1000000) * 3000`.
* **CYCCNT is enabled at boot, before `setup()`.** `configure_systick()` sets `ARM_DEMCR |= ARM_DEMCR_TRCENA; ARM_DWT_CTRL |= ARM_DWT_CTRL_CYCCNTENA;` (`cores/teensy4/startup.c:240-241`). `micros()` itself depends on that counter (`delay.c:114`).
* Overflow:
  * at 600 MHz the bound is 1.8M cycles; at 1 GHz, 3M. Both are far below 2^32;
  * the unsigned subtraction handles the counter's 7 s wrap;
  * `F_CPU_ACTUAL` is read at run time, so a CPU clock change is followed.

## card_serving move: no issue

* There is one definition, now at `PresetBus.cpp:83`, still `static volatile bool`.
* The ISR and all other users are below it. It builds.

## H3 / M1: the new limbo gate

The gate is `BBF still set after 3 ms && (e.alf_ssr & SBF) && !card_serving`. In limbo, `bus_stuck_check` skips the `last_rx_ms` and `xfer` holdoffs and keeps only `slave_active`.

**H3: fixed, if SBF behaves as assumed.**

* In the busstuck3 case, `alf_ssr = 03005004`, so SBF (bit 24) is set and limbo is entered.
* The first over-threshold pass, at about 50 ms, sees the collision's own ISR traffic in `slave_active`. The second, at about 100 ms, recovers.
* Expect about 50–100 ms, as the caller says.

### Is SBF the right discriminator? Better than GCF, but its negative case is unverified

The sticky flags rule out GCF and AVF:

* In GC-only mode the ISR reads SASR only when `card_serving` (`:197-198`). So AVF (bit 2), AM0F (bit 12) and GCF (bit 14) stay set after the first GC frame.
* The idle baseline `00005004` shows exactly that. It appears 10 times in `docs/bench-evidence`.
* So GCF and AVF tell nothing about the winner. You were right to reject GCF.

What the bench data does and does not show about SBF:

* **The positive case is verified.** The only SBF=1 samples are the stuck ones, `03005004`: 7 for `ssr` and 3 for `ssr_s1`.
* **The negative case is not.** No capture anywhere in the evidence shows SSR during a foreign non-GC transfer, with BBF=1 and our slave unaddressed.
* From memory of the LPI2C RM (not checked here): SBF is set from an address match until the next STOP or repeated START. If that is right, SBF is a correct "our slave is inside the current transaction" bit.
* If SBF instead follows any START, as BBF does, then it is set during every foreign 0x50 transfer too, and M1 is fully reopened.
* **This needs a bench capture or the RM page before calling M1 closed.** A cheap capture: while card serving is off, print SSR in a tight loop during a WPM-to-module 0x50 transfer.

### Can SBF be set when our slave is NOT in the winner's transfer?

Assuming SBF is match-based, there are three ways.

1. **The sample is taken at the wrong moment (Low).**
   * `e.alf_ssr` is read immediately after the ALF return (`:105`), *before* the 3 ms wait. The limbo decision then uses that old sample.
   * The tight BBF poll can miss a STOP/START pair while an ISR preempts it. CORE runs at 16.67 kHz and other ISRs can take tens of µs; the bus-free time is only about 5 µs.
   * The bus can therefore end the GC frame and start a new, non-GC transfer inside the wait, while the decision still says "GC".
   * **Fix:** decide on `LPI2C1_SSR` read *after* the wait. Also require that no SDF was stamped during the wait: take a copy of `last_stop_us` before the wait and check that it did not change.
2. **Our slave wedged from an earlier transaction.** This is the busstuck2 H4 shape: SBF with RDF and RXSTALL holding SCL. Fast recovery is right there, because the stuck party is us. Not a defect.
3. **Address arbitration.** It cannot produce a false SBF.
   * If our frame addresses 0x00, a non-GC address cannot beat it, because 0x00 wins at the first bit. So any winner against our GC frame is itself GC.
   * If our 0x50 probe loses, it is either to a GC frame (our slave matches, and SBF is correct) or to a lower non-GC address (our slave does not match, and SBF=0 if match-based).
   * `!card_serving` excludes the 0x50/0x51 match. That is correct.

### New: skipping the `xfer` 5 s holdoff in limbo reopens a narrow M1 path (Low-Medium)

* Limbo is cleared only when a `bus_stuck_check` pass reads BBF clear (`:1579`).
* Suppose the GC winner is a manager's BACKUP/RESTORE command. It finishes, and the module's 0x50 transfer STARTs before the next loop pass samples the idle gap (a loop stall of a few ms is enough).
* Then limbo carries into the 0x50 transfer, and the 5 s `xfer` holdoff was skipped, although it exists for exactly this.
* `slave_active` sees nothing, because the transfer is 0x50. If BBF stays set for about 50–100 ms without a sampled gap, recovery cuts the backup.
* The rationale "the holdoffs would only re-arm on the collision's own frame" is true for `last_rx_ms`, but not for `xfer`:
  * A stalled winner never completes, so it is never parsed and never stamps `Bus200eLastTransferMs()`.
  * A winner that does complete and stamps it is exactly the BACKUP/RESTORE case above.
* Keeping the `xfer` test in limbo costs nothing in the 272e case.
* **Fix (either one):**
  * keep `(xfer && now - xfer < 5000)` in the limbo branch; or
  * clear `alf_limbo` when the slave ISR stamps a STOP after the ALF. In `bus_stuck_check`, `if (alf_limbo && last_stop_us != stop_at_alf) alf_limbo = false;`. Any STOP means the winner's frame ended.
  * The second also covers the missed-gap case in point 1 above.

## Summary for the caller

* **H1, H2 and micros(): done, no new defects.** CYCCNT is on from reset (`startup.c:240-241`).
* **H3: done**, provided SBF means "this slave is addressed in the current transaction".
* **M1: two Low/Low-Medium gaps remain:**
  * the stale `alf_ssr` sample (decide on SSR after the wait, and on no STOP during it);
  * the dropped `xfer` holdoff (keep it, or clear limbo on any post-ALF STOP).
* **One unverified premise:** that SBF is 0 during foreign 0x50 transfers. Confirm on the bench or in the RM.
