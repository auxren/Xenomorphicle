# bus-stuck instrumentation report

Diagnostic only, software/src/PresetBus.cpp (no header change; stats are file-scope).

- etx(f,n): wraps every Wire.endTransmission in PresetBus.cpp (all 10 sites: pump_midi_tx, broadcast, query reply, WPM probe, card self-test/refusal probes, master_probe_card, master_send_frame). Returns the exact result. Counts codes 0/2/4/5/other, BBF set at entry, max micros, last call ms and first 4 frame bytes (0 for address-only probes).
- Stuck ring (8): filled in bus_stuck_recover() at entry, completed after stage 1 and stage 3.
- Console `b` prints `etx:` and one `stuckev:` per event; a Serial line with held/msr/pads/lasttx/lastrx/isr prints at each event.
- ISR safety: QueueMidiTx only enqueues; all etx callers are loop/boot context, so plain counters.

## Pad read method
GPIO6_PSR bits 17 (pin 18 SDA) / 16 (pin 19 SCL). Teensy Wire already writes the pad mux as ALT3|0x10 (WireIMXRT.cpp mux_val), i.e. SION is already set whenever LPI2C owns the pads, so no register is written and no init is needed. Reads are taken at entry, after stage 1 and after stage 3 (Wire.begin re-applies SION each time). Not read during stage 2 (pinMode owns the mux).
Concerns: (1) not verified on hardware that PSR reflects the pad in ALT3+SION (per RM it should; sanity check on an idle bus: expect 1/1). (2) The pad sits behind the level shifter, so it shows the Teensy-side 3.3V line. (3) After stage 1 Wire.begin() the mux is re-set, fine. (4) last tx bytes/time are for the last endTransmission of any kind, including probes.

Host tests 76 suites pass; T41_console and T41_audio build.
