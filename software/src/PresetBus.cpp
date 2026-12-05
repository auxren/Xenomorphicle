// 200e preset-bus transport (LPI2C1 general-call slave). See PresetBus.h.
#if defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)

#include <Arduino.h>
#include <Wire.h>
#include <imxrt.h>

#include <LittleFS.h>

#include "RtStats.h"
#include "Buchla200eFwVersions.h"
#include "Buchla200eWriteGuard.h"
#include "Bus200eMaster.h"
#include "MidiTxRing.h"
#include "PresetBus.h"
#include "PresetBus200e.h"
#include "PresetBusCard.h"
#include "CardSectors.h"
#include "PresetEngine.h"
#include "OC_gpio.h"
#include "OC_core.h"
#include "PhzConfig.h"
#include "PresetOpQueue.h"
#include "CalRec.h"
#include "apps/CalRunActive.h"
#include "CalReplyRing.h"
#include "BusRelease.h"
#include "BusCapCore.h"
#include "BusCapture.h"
#include "BusDebugCore.h"

extern volatile uint32_t loop_counter;  // Main.cpp (global scope)

// Boot timestamps taken in the core start-up hooks (Main.cpp).
extern volatile uint32_t boot_ms_middle_hook, boot_ms_late_hook;

namespace OC {
namespace PresetBus {

// module-address persistence key (PRESETBUS_KEY namespace, GLOBALS.CFG)
static constexpr uint16_t kAddrKey = (8 << 8) | 0x10;

// ---- SPSC event ring: ISR producer, Task() consumer ------------------------
// 256 events (uint8 indices wrap exactly): a save/recall blocks Task()
// for 100s of ms of file I/O while the ISR keeps filling this - 64 was
// only ~6 frames of headroom against a chatty preset manager.
static constexpr uint16_t kRingSize = 256;  // power of two, max for uint8 idx
static volatile uint16_t ring[kRingSize];
static volatile uint8_t ring_w = 0;
static uint8_t ring_r = 0;
static volatile bool ring_ovf = false;

static Stats stats;
static bool enabled = false;
static bool verbose = false;
static uint32_t last_rx_ms = 0;

// ---- bus-stuck diagnostics (instrumentation only, no behaviour change) ------
// Every master transmit goes through etx(). All callers are loop/boot context
// (QueueMidiTx, which runs in ISR context, only enqueues), so plain counters
// are safe. etx() returns exactly what Wire.endTransmission() returned.
struct EtxStats {
  uint32_t ok, nack, alf_to, fef, other, fef_stale;   // codes 0 ok, 2 NACK, 4 arbitration lost / timeout / pin-low, 5 FIFO error
  uint32_t bbf_at_entry;                   // BBF set just before the call (wait_idle/force_clock path)
  uint32_t max_us;                         // longest endTransmission
  uint32_t last_tx_ms;                     // last call (any address)
  uint8_t  last_b[4];                      // first 4 bytes of the frame passed (0 if none given)
  uint8_t  last_err;
  // H4 (own slave stretching SCL after a lost arbitration): split code 4 by
  // the MSR left behind (Wire's ALF path leaves ALF set) and snapshot both
  // engines at that moment.
  uint32_t alf, tmo;                       // code 4 with ALF set / without (PINLOW or 50 ms timeout)
  uint32_t alf_ms;                         // last ALF return (0 = none pending)
  uint32_t alf_msr, alf_ssr;               // MSR/SSR right after the last ALF return
  uint32_t alf_clear_last, alf_clear_max;  // ms from an ALF return until BBF read clear
};
static EtxStats etx_stats;

// Collision handling (BusRelease.h). last_stop_us: our own STOPs (etx) and
// STOPs our slave sees (ISR); tx_gate_open() keeps kStopGapUs after it.
// backoff: 2-9 ms random after an arbitration loss (every gated sender);
// midi_pause: the ALF pause (midi_pause_ms, default 200 ms) for bus MIDI only. alf_limbo: an
// ALF whose winner sent no STOP within kAlfWaitUs; bus_stuck_check() then
// uses a 50 ms no-activity threshold instead of 3 s.
static volatile uint32_t last_stop_us = 0;
static BusRelease::Window backoff;
static BusRelease::Window midi_pause;   // bus MIDI only: midi_pause_ms after an ALF
static volatile uint32_t midi_pause_ms = BusRelease::kAlfPauseDefaultMs;
static volatile bool card_serving = false;  // declared here: etx() reads it
static uint32_t backoff_seed = 0;
static volatile bool alf_limbo = false;  // ISR clears it on any STOP
static uint32_t alf_clean = 0, alf_limbo_n = 0;

// addr7: the address given to Wire.beginTransmission() (0 = general call),
// only so that the bus capture can record the frame; it changes nothing sent.
// The BusCap calls are a byte compare each unless a capture is armed
// (BusCapture.h), in every T41 PRESET_BUS build (the Debug app arms it).
static uint8_t etx(const uint8_t *f = nullptr, uint8_t n = 0, uint8_t addr7 = 0) {
  EtxStats &e = etx_stats;
  if (LPI2C1_MSR & LPI2C_MSR_BBF) e.bbf_at_entry++;
  // Diagnostic only, no behaviour change: Wire's wait_idle() already clears
  // FEF (MSR 0x7F00) before its loop, so a stale flag cannot make
  // endTransmission() return 5. fef_stale counts how often one was found here.
  const uint32_t stale = BusRelease::StaleMsrClearMask(LPI2C1_MSR);
  if (stale) { LPI2C1_MSR = stale; e.fef_stale++; }
  // tx_start is stamped here, before Wire.endTransmission()'s own idle wait
  // (up to 16 ms); tx_end right after it returns. The decoder finds our START
  // between the two by its address byte. The bus path is identical when armed.
  BusCap::TxStart(addr7, f, n);
  BusCap::Trigger(BusCap::kCauseOwnTx);
  const uint32_t t0 = micros();
  const uint8_t r = Wire.endTransmission();
  const uint32_t dt = micros() - t0;
  BusCap::TxEnd();
  BusCap::Poll();
  if (r == 0 || r == 2) last_stop_us = micros() | 1;  // Wire ended with our STOP
  if (dt > e.max_us) e.max_us = dt;
  switch (r) {
    case 0: e.ok++; break;
    case 2: e.nack++; break;
    case 4: {
      e.alf_to++;
      const uint32_t msr = LPI2C1_MSR;
      if (msr & LPI2C_MSR_ALF) {
        BusCap::Trigger(BusCap::kCauseAlf);
        BusDebug::NoteAlf();   // one store: the Debug app's scope pulse follows it
        e.alf++;
        e.alf_ms = millis() ? millis() : 1;
        e.alf_msr = msr;
        e.alf_ssr = LPI2C1_SSR;
        // The winner normally finishes in ~1 ms (a 272e frame). Wait for its
        // STOP, bounded; never touch the pads here -- a long WPM transfer
        // may have won, and cutting it corrupts a backup.
        // Bounded on the cycle counter, not micros(): micros() stalls if a
        // future caller ever runs this with interrupts masked.
        const uint32_t c0 = ARM_DWT_CYCCNT;
        const uint32_t cmax = (F_CPU_ACTUAL / 1000000u) * BusRelease::kAlfWaitUs;
        while ((LPI2C1_MSR & LPI2C_MSR_BBF) && ARM_DWT_CYCCNT - c0 < cmax) {
          BusCap::Poll();   // stops an armed capture 1 ms after the ALF; no effect on this wait
        }
        if (!(LPI2C1_MSR & LPI2C_MSR_BBF)) {
          ++alf_clean;
          last_stop_us = micros() | 1;
        } else if ((LPI2C1_SSR & LPI2C_SSR_SBF) && !card_serving) {
          // Our GC-only slave is inside the winner's transfer, so the winner
          // is a general-call frame (a 272e frame, ~1 ms), never a 0x50
          // card transfer our slave cannot see: safe to recover fast.
          alf_limbo = true;
          ++alf_limbo_n;
        }
        if (!backoff_seed) backoff_seed = micros() ^ (LPI2C1_SSR << 7) ^ 0xA5A5u;
        backoff.Start(millis(), BusRelease::Backoff(backoff_seed));
        midi_pause.Start(millis(), BusRelease::AlfPauseMs(backoff_seed, midi_pause_ms));
      } else {
        e.tmo++;
      }
      break;
    }
    case 5: e.fef++; break;
    default: e.other++; break;
  }
  e.last_tx_ms = millis();
  e.last_err = r;
  for (uint8_t i = 0; i < 4; ++i) e.last_b[i] = (f && i < n) ? f[i] : 0;
  return r;
}

// Pad levels for pins 18 (SDA) / 19 (SCL) by a one-shot ADC1 conversion.
// GPIO6_PSR cannot be used: Wire muxes the pads ALT3|SION, yet PSR reads 0 on
// an idle bus while LPI2C owns them (bench 2026-12-03/04). The ADC input is
// wired to the pad independent of the mux, so this touches NO pad register:
// no pinMode, and not analogRead() either, which clears the pad keeper (PKE)
// of the pin it reads. Only ADC1 is used: SDA = pin 18 = AD_B1_01 = ADC
// channel 6, SCL = pin 19 = AD_B1_00 = channel 5.
// Setup is the core's own (analog_init at boot calibrated ADC1: 10 bit,
// 4x averaging, async clock); this only makes sure the clock gate is on and
// writes HC0 (software trigger, no interrupt) to start a conversion. The wait
// is bounded; typical at that setup is 4 x 44 ADC clocks at about 10 MHz, 18-25 us
// (review figure); a slow ADACK could approach the 60 us bound.
// While a capture owns the ADCs, BusCap::NewestSample() supplies the reading.
// Valid at any time, including stage 2 of bus_stuck_recover() (the pads are
// GPIO outputs/inputs there, the ADC still sees them).
static uint32_t pad_adc_timeouts = 0;

// Returns the code, and the conversion width in *bits; false on timeout.
static bool pad_adc_read(uint8_t line, uint16_t* code, uint8_t* bits) {
  if (BusCap::Running()) {
    // The capture owns both ADCs (hardware-triggered): never convert here.
    // No sample yet (the ring only just started) reads as a failed read.
    uint16_t c;
    if (!BusCap::NewestSample(line, &c)) return false;
    *code = c;
    *bits = 12;
    return true;
  }
  if (!(CCM_CCGR1 & CCM_CCGR1_ADC1(CCM_CCGR_ON))) {
    CCM_CCGR1 |= CCM_CCGR1_ADC1(CCM_CCGR_ON);
  }
  const uint8_t ch = line ? 5 : 6;  // 0 = SDA, 1 = SCL
  const uint32_t t0 = ARM_DWT_CYCCNT;
  const uint32_t limit = (F_CPU_ACTUAL / 1000000u) * 60u;  // 60 us
  ADC1_HC0 = ch;  // starts the conversion, clears COCO0
  while (!(ADC1_HS & ADC_HS_COCO0)) {
    if (ARM_DWT_CYCCNT - t0 > limit) {
      ++pad_adc_timeouts;
      return false;
    }
  }
  *code = (uint16_t)ADC1_R0;  // reading R0 clears COCO0
  const uint32_t mode = (ADC1_CFG >> 2) & 3u;
  *bits = mode == 0 ? 8 : mode == 1 ? 10 : 12;
  return true;
}
// A timeout reads as 1 (idle bus); it is counted and shown on the b line.
static inline uint8_t pad_read_bit(uint8_t line) {
  uint16_t c;
  uint8_t bits;
  return pad_adc_read(line, &c, &bits) ? BusCap::PadBit(c, bits) : 1;
}
static inline uint8_t pad_sda() { return pad_read_bit(0); }
static inline uint8_t pad_scl() { return pad_read_bit(1); }

static void push_event(uint16_t ev) {
  const uint16_t depth = uint16_t(uint8_t(ring_w - ring_r));
  if (depth >= kRingSize) {
    ring_ovf = true;  // drop; Task() poisons the frame
    return;
  }
  if (depth + 1u > stats.ring_hw) stats.ring_hw = depth + 1u;
  ring[ring_w & (kRingSize - 1)] = ev;
  ring_w = ring_w + 1;
}

// ---- LPI2C1 slave ISR ------------------------------------------------------
// Card-serving routing state (see "0x50 card serving" below). While serving,
// SAMR additionally matches 0x50 and transactions addressed there are routed
// into the BusCard emulator instead of the general-call event ring. With
// card_serving false the ISR behaves byte-identically to the GC-only build:
// SASR is never read and no BusCard entry point is reachable.
// 7-bit address currently served (SAMR ADDR1), meaningful only while
// card_serving: 0x50 for ordinary/manual card serving, or 0x51 when
// MasterBackup()/MasterRestore() claimed the alternate candidate because a
// live WPM held 0x50 (see card_serve_enable_at() below). Read from the ISR,
// so volatile; a plain byte read/write is atomic on this core.
static volatile uint8_t card_addr7 = BUS200E_CARD_BASE;
static volatile bool in_card_txn = false;   // current txn targets card_addr7
static volatile bool card_tx_open = false;  // read leg started (stats only)
static volatile uint16_t staged_addr = 0xFFFF;  // latest SASR RADDR (addr<<1|R)
// A repeated START (RSF) is not acted on when it arrives: it is held here
// until the next event says what it was. A real one is followed by a new
// leg for us -- a SOF byte (write) or TDF (read) -- and is closed then. A
// plain data byte after it means there was no repeated START at all: the
// Studio H CSR's I2C master drops SDA on the same edge it drops SCL (no
// hold time), and about one byte in seven with a 1->0 data transition is
// seen by this slave's input filter as SDA falling while SCL is still
// high, which is the definition of a START. The bytes are all delivered
// intact; only the flag is spurious. Acting on it at once split every such
// frame in two (bench 2026-10-21: QUERY reply [04 22 20 1C FF] parsed as
// [04] + [22 20 1C FF], so the CSR failed 1 scan in 6), and in a card
// write it reset the pointer phase mid-stream.
static volatile bool rsf_pending = false;
// Diagnostics for a module bootloader that never reads the card (251e, bench
// 2026-10-20): when the first slave interrupt of any kind came, and the last
// eight addresses this slave was called at (SASR value: addr<<1 | R).
static volatile uint32_t diag_first_isr_ms = 0;
static volatile uint16_t diag_addr[8];
static volatile uint32_t diag_addr_ms[8];
static volatile uint8_t  diag_addr_n = 0;

static void lpi2c1_slave_isr() {
  stats.isr_count++;
  if (!diag_first_isr_ms) diag_first_isr_ms = millis() ? millis() : 1;
  uint32_t status = LPI2C1_SSR;
  const uint32_t w1c = status & 0xF00;
  if (w1c) LPI2C1_SSR = w1c;

  // Address phase: stage the received address (reading SASR clears AVF).
  // AVF needs no interrupt of its own: a write txn raises RDF and a read
  // txn raises TDF before any routing decision is consumed below.
  if (card_serving && (status & LPI2C_SSR_AVF)) {
    const uint32_t sasr = LPI2C1_SASR;
    if (!(sasr & LPI2C_SASR_ANV)) {
      staged_addr = sasr & 0x7FF;
      const uint8_t k = diag_addr_n & 7;
      diag_addr[k] = staged_addr;
      diag_addr_ms[k] = millis();
      diag_addr_n++;
    }
  }

  if (status & LPI2C_SSR_RDF) {
    const uint32_t rx = LPI2C1_SRDR;
    if (rx & LPI2C_SRDR_SOF) {  // first byte of a write txn: route it now
      // A STOP/repeated-start pending in this same pass belongs to the
      // PREVIOUS transaction (wire order: ...data STOP START addr SOF-byte).
      // Close the old one here and consume the flags, or the block below
      // would tear down the freshly opened transaction.
      if ((status & (LPI2C_SSR_SDF | LPI2C_SSR_RSF)) || rsf_pending) {
        rsf_pending = false;
        if (in_card_txn) {
          if (card_tx_open) BusCardTxRewind();  // unsent TDF prefetch
          BusCardStop();
          in_card_txn = false;
          card_tx_open = false;
        } else {
          push_event(BUS200E_EV_STOP);
        }
        stats.stops++;
        status &= ~(uint32_t)(LPI2C_SSR_SDF | LPI2C_SSR_RSF);
      } else if (in_card_txn) {  // lost STOP entirely: close the stale txn
        BusCardStop();
        in_card_txn = false;
        card_tx_open = false;
      }
      if (card_serving && (staged_addr >> 1) == card_addr7) {
        in_card_txn = true;
        BusCardStart(0);        // SOF byte implies a master write
      } else {
        push_event(BUS200E_EV_START);
        stats.starts++;
      }
    }
    if (rsf_pending) {         // data kept flowing: that RSF was a glitch
      rsf_pending = false;
      stats.rsf_glitches++;
    }
    if (in_card_txn) {
      BusCardRxByte(rx & 0xFF);
    } else {
      push_event(rx & 0xFF);
      stats.bytes++;
    }
  }
  if ((status & LPI2C_SSR_RSF) && !(status & LPI2C_SSR_SDF)) {
    rsf_pending = true;        // judged by what follows, see above
    status &= ~(uint32_t)LPI2C_SSR_RSF;
  }
  if (status & (LPI2C_SSR_SDF | LPI2C_SSR_RSF)) {  // stop / repeated start
    rsf_pending = false;
    if (in_card_txn) {
      // a read leg always has one unsent byte prefetched into STDR by the
      // TDF feeder; rewind so current-address chunked reads stay aligned
      // with a real 24xx address counter
      if (card_tx_open) BusCardTxRewind();
      BusCardStop();
      // on RSF the next leg re-routes via SOF (write) or TDF (read)
      if (status & LPI2C_SSR_SDF) in_card_txn = false;
    } else {
      push_event(BUS200E_EV_STOP);
      if (status & LPI2C_SSR_RSF) push_event(BUS200E_EV_START);
    }
    card_tx_open = false;
    stats.stops++;
    if (status & LPI2C_SSR_SDF) {
      last_stop_us = micros() | 1;
      alf_limbo = false;  // the winner finished: whatever comes next is a new transfer
    }
  }
  // Slave transmit: normally only card_addr7 reads request TX data, but a
  // malformed/glitched read at another matched address would leave TDF
  // pending with TXDSTALL stretching SCL forever and TDIE storming this
  // ISR - so an unroutable TDF is fed 0xFF (floating-bus semantics).
  if (status & LPI2C_SSR_TDF) {
    if (rsf_pending) {         // write leg, repeated START, now the read leg
      rsf_pending = false;
      if (in_card_txn) {
        if (card_tx_open) BusCardTxRewind();
        BusCardStop();
        card_tx_open = false;
      } else {
        push_event(BUS200E_EV_STOP);
      }
      stats.stops++;
    }
    if (card_serving && (staged_addr >> 1) == card_addr7
        && (staged_addr & 1)) {
      if (!card_tx_open) {   // reads have no SOF: open the txn here
        card_tx_open = true;
        in_card_txn = true;
        BusCardStart(1);
      }
      LPI2C1_STDR = BusCardTxByte();
    } else if (card_serving) {
      LPI2C1_STDR = 0xFF;    // release the stretch, advance no state
    }
  }
}

// ---- bus MIDI rings ---------------------------------------------------------
// RX: producer = Task() (loop, via parser callback), consumer = the active
// app's MIDI poll (Quadrants: loop; Captain: app ISR). One producer, one
// consumer -- plain SPSC.
// TX: producers = app ISR (engine sends) AND loop (thru), so pushes are
// briefly IRQ-masked. Consumer = Task() (loop).
// RX comes off the same slow wire it is parsed from and never needs depth.
// TX is the deep, coalescing one (MidiTxRing.h) - host-tested, because the
// wraparound arithmetic is exactly where silent queue bugs live.
static constexpr uint8_t kMidiRing = 32;
static volatile uint32_t midi_rx_q[kMidiRing];
static volatile uint8_t midi_rx_w = 0;
static uint8_t midi_rx_r = 0;
static constexpr uint8_t kMidiRingRx = kMidiRing;
static constexpr uint8_t kMidiRingTx = MidiTxRing::kSize;
static MidiTxRing midi_tx;
static uint8_t midi_tx_fails = 0;

// ---- parser callbacks into the preset engine -------------------------------
static void cb_save(uint8_t slot) { PresetEngine::RequestSave(slot); }
static void cb_recall(uint8_t slot) { PresetEngine::RequestRecall(slot); }

static void cb_midi(uint8_t status, uint8_t d1, uint8_t d2) {
  if (uint8_t(midi_rx_w - midi_rx_r) >= kMidiRing) {
    stats.midi_rx_ovf++;
    return;
  }
  midi_rx_q[midi_rx_w & (kMidiRing - 1)] =
      uint32_t(status) | (uint32_t(d1) << 8) | (uint32_t(d2) << 16);
  midi_rx_w = midi_rx_w + 1;
  stats.midi_rx++;
  const uint8_t d = uint8_t(midi_rx_w - midi_rx_r);
  if (d > stats.midi_rx_hw) stats.midi_rx_hw = d;
}

// Another module answering a QUERY. The reply is a general-call broadcast
// like any other bus frame, so it reaches us through the ordinary slave RX
// path; all this does is hand it to the master-side QUERY FSM, which decides
// whether it is the answer to the question WE asked (see Bus200eMaster.h).
static void cb_query_reply(uint8_t from_addr, const uint8_t *ver, uint8_t n) {
  Bus200eMasterQueryReply(from_addr, ver, n);
  if (verbose) {
    Serial.printf("PresetBus: QUERY reply from %02X (%u bytes)\n", from_addr, n);
  }
}

// A module's firmware-display frame (0x13, sent on a front-panel hold --
// nothing on the bus can ask for it). Remembered per address for the 200e
// Modules app's responder list, the way the WPM keeps its last one in FRAM.
// It is rare and is the one thing a firmware flash is checked by, so print
// it in full every time; the debug ring keeps only its first three
// characters.
static uint8_t last_version_addr = 0;   // address of the most recent 0x13 frame (0 = none)
static uint16_t fw_version_frames = 0;  // EVERY 0x13 frame seen since boot (wraps), unlike the cache generation
static void cb_fw_version(uint8_t from_addr, const uint8_t *ver, uint8_t n) {
  Buchla200eFwVersionNote(from_addr, ver, n);
  ++fw_version_frames;
  last_version_addr = from_addr;
  Serial.printf("PresetBus: version frame from %02X (%u bytes) \"", from_addr, n);
  for (uint8_t i = 0; i < n; ++i)
    Serial.printf("%c", (ver[i] >= 0x20 && ver[i] < 0x7F) ? (char)ver[i] : '.');
  Serial.print("\" hex:");
  for (uint8_t i = 0; i < n; ++i) Serial.printf(" %02X", ver[i]);
  Serial.println();
}

// A module saying it is done with the card -- the 251e's [04 22 5C 0A 5C]
// after a BACKUP. Same route as a QUERY reply; the master FSM decides
// whether it is talking about the job we have open.
static void cb_xfer_done(uint8_t from_addr) {
  Bus200eMasterXferDone(from_addr);
  if (verbose) Serial.printf("PresetBus: transfer done from %02X\n", from_addr);
}

// Which modules answered a preset load, and when. A module in polling mode
// masters [04 22 addr 03 xx] once per preset load; that is the only positive
// confirmation this bus offers that a broadcast RECALL was acted on. The
// table is small and last-wins by address: what a caller ever asks is "which
// addresses answered in the last N ms", never a history.
static constexpr int kLoadAckSlots = 12;
static struct { uint8_t addr; uint32_t ms; } load_ack[kLoadAckSlots];

static void cb_load_ack(uint8_t from_addr) {
  const uint32_t now = millis() ? millis() : 1;
  int free_slot = -1;
  for (int i = 0; i < kLoadAckSlots; ++i) {
    if (load_ack[i].ms && load_ack[i].addr == from_addr) {
      load_ack[i].ms = now;
      if (verbose) Serial.printf("PresetBus: %02X followed the recall\n", from_addr);
      return;
    }
    if (!load_ack[i].ms && free_slot < 0) free_slot = i;
  }
  if (free_slot < 0) {  // full: take the stalest entry
    free_slot = 0;
    for (int i = 1; i < kLoadAckSlots; ++i)
      if (load_ack[i].ms < load_ack[free_slot].ms) free_slot = i;
  }
  load_ack[free_slot].addr = from_addr;
  load_ack[free_slot].ms = now;
  if (verbose) Serial.printf("PresetBus: %02X followed the recall\n", from_addr);
}

bool LoadAckSeenSince(uint8_t addr, uint32_t ms_ago) {
  const uint32_t now = millis();
  for (int i = 0; i < kLoadAckSlots; ++i)
    if (load_ack[i].ms && load_ack[i].addr == addr && now - load_ack[i].ms <= ms_ago)
      return true;
  return false;
}

int LoadAckCountSince(uint32_t since_ms) {
  if (!since_ms) return 0;
  int n = 0;
  for (int i = 0; i < kLoadAckSlots; ++i)
    if (load_ack[i].ms && (int32_t)(load_ack[i].ms - since_ms) >= 0) ++n;
  return n;
}

// A module's 0x19 calibration reply, queued whole for PopCalReply(). The
// parser runs from drain_ring() (Task() or SendRawFrame(), loop context), so
// this never runs in the ISR and the ring needs no locking. The parser and
// the codec agree on the frame limits without either including the other:
static_assert(BUS200E_CAL_REPLY_FRAME_MAX == CalRec::kMaxFrame, "cal reply frame max");
static_assert(BUS200E_CMD_CAL_REPLY == CalRec::kCmdReply, "cal reply cmd");
static_assert(CalReplyRing::kFrameMax == BUS200E_CAL_REPLY_FRAME_MAX, "cal ring frame max");
static CalReplyRing cal_replies;
static void cb_cal_reply(const uint8_t *frame, uint8_t n) {
  if (!cal_replies.Push(frame, n)) stats.cal_reply_drops++;   // full: newest dropped
  if (verbose) Serial.printf("PresetBus: cal reply from %02X (%u bytes)\n", frame[2], n);
}

bool PopCalReply(uint8_t *frame, uint8_t *n) {
  if (!frame || !n) return false;
  return cal_replies.Pop(frame, n);
}

static const Bus200eOps kOps = {
  cb_save, cb_recall,
  0, nullptr, nullptr, nullptr, nullptr,  // card transfers: phase 2
  cb_midi,
  cb_query_reply,
  cb_xfer_done,
  cb_load_ack,
  cb_fw_version,
  cb_cal_reply,
};

static bool tx_gate_open();  // defined with Task() below

// Drain whatever the ISR has queued into `ring`, same loop Task() runs at
// the top of its own pass. Factored out so a frame-mastering helper below
// can force an immediate drain right after Bus200eSuppressFrame() -- the
// egress Wire.beginTransmission()/write()/endTransmission() call is itself
// on the same physical bus our slave listens on, so our own slave ISR
// queues that exact frame's bytes into `ring` as a "self-echo" *during* the
// blocking send (tx_gate_open() already requires the ring be empty before
// any TX starts, so nothing else can land in there in the meantime).
// Bus200eSuppressFrame()'s match window is only 50ms (parse_frame() expires
// it past that, on purpose, so a stale registration can never eat a later
// genuine identical frame). Task()'s own drain loop runs BEFORE pump_*(), so
// left alone the self-echo would sit undrained until the *next* Task()
// call -- for pump_broadcast() specifically, that next call can be
// arbitrarily far off: RequestSave()/RequestRecall() below is consumed by
// PresetEngine::Process() on the very next loop() iteration, which runs
// *before* Task() and blocks it for 100s of ms doing the actual LittleFS
// save/recall. By the time Task() finally got to drain the ring, the
// suppression had long expired and the self-echoed SAVE/RECALL frame was
// mistaken for a second, genuine bus command -- reproduced live: an
// un-suppressed self-echo re-armed pending_save and fired a second,
// unprompted SaveSlot() right after the first one had already finished.
// Draining right here, while the registration is still fresh, closes that.
static void drain_ring() {
  if (ring_ovf) {
    ring_ovf = false;
    stats.ring_ovf++;
    Bus200eFeedEvent(BUS200E_EV_OVF);
  }
  bool got = false;
  while (ring_r != ring_w) {
    if (ring_ovf) {
      ring_ovf = false;
      stats.ring_ovf++;
      Bus200eFeedEvent(BUS200E_EV_OVF);
    }
    const uint16_t ev = ring[ring_r & (kRingSize - 1)];
    ring_r = ring_r + 1;
    got = true;
    if (verbose) {
      if (ev & BUS200E_EV_START) Serial.print("\n[S] ");
      else if (ev & BUS200E_EV_STOP) Serial.print("[P]");
      else Serial.printf("%02X ", ev & 0xFF);
    }
    Bus200eFeedEvent(ev);
  }
  if (got) last_rx_ms = millis();
}

// ---- commander mode: bus-wide preset commands -------------------------------
// A short queue with the engine's own rule -- PresetOpQueue.h, the one
// header both use: a recall replaces a trailing recall (only the last one
// is ever heard), a save is never merged or replaced, because each one is
// a distinct "keep this" and losing any of them is data loss. This used to
// be one last-wins cell, and a NEXT pulse landing while a STORE was still
// waiting for the bus quietly replaced the save; the panel then announced
// "STORED" for an op that never went out. Ops are the wire command bytes.
// The queue is filled from loop context only.
static const uint8_t kCmdRecall = 0x01, kCmdSave = 0x02;
static PresetOpQueue<4, kCmdRecall> bcast_q;
static uint8_t bcast_tries = 0;
static uint32_t bcast_tx = 0, bcast_drop = 0;

FLASHMEM static void bcast_enqueue(uint8_t cmd, uint8_t slot) {
  if (slot >= 30) return;
  // A broadcast SAVE rewrites preset flash on every module, a RECALL reloads
  // them: neither may land on a 259e while a Cal Routine run (or its pending
  // COMMIT verdict) owns the bus. Dropped, not queued for later.
  if (CalRoutinePorts::CalRunActive()) {
    Serial.printf("PresetBus: %s %d refused, a Cal Routine run is open\n",
                  cmd == kCmdSave ? "SAVE" : "RECALL", slot);
    return;
  }
  if (bcast_q.push(cmd, slot)) return;
  bcast_drop++;
  Serial.printf("PresetBus: broadcast queue full, %s %d refused\n",
                cmd == kCmdSave ? "SAVE" : "RECALL", slot);
}

FLASHMEM void BroadcastSave(uint8_t slot) { bcast_enqueue(kCmdSave, slot); }
FLASHMEM void BroadcastRecall(uint8_t slot) { bcast_enqueue(kCmdRecall, slot); }
bool BroadcastQueued() { return !bcast_q.empty(); }

FLASHMEM static void bcast_dequeue() {
  bcast_q.pop();
  bcast_tries = 0;
}

FLASHMEM static void pump_broadcast() {
  if (bcast_q.empty()) return;
  const auto cmd = bcast_q.front();
  if (!tx_gate_open()) return;

  // same long/PRIMO frame a preset manager sends. The slave stays ENABLED
  // during TX: if we lose arbitration the winner's frame (maybe the WPM's
  // one-shot recall) must still be heard; on success the parser drops our
  // own echo via Bus200eSuppressFrame.
  uint8_t f[5] = { 0x04, 0x00, 0x22, cmd.op, uint8_t(cmd.slot & 0x1F) };

  Wire.beginTransmission(0);
  Wire.write(f, sizeof(f));
  const uint8_t err = etx(f, sizeof(f));
  if (err == 0) {
    bcast_dequeue();
    bcast_tx++;
    // the only thing our slave hears of our own TX is the self-echo, which
    // the drain below suppresses and drops: dispatch locally so this module
    // saves/recalls in lockstep with the rest of the bus. BEFORE the drain:
    // the wire order is the engine order. A manager frame that follows ours
    // on the wire could be sitting in the ring by the time the drain parses
    // it, and dispatching ours after it would run "recall 5, then save 3"
    // for a wire that said "save 3, then recall 5" -- preset 5's state
    // written into slot 3. Whether the ring can hold a whole frame that
    // fast is not something to depend on; the enqueue is instant, so the
    // suppression window is as fresh at the drain as it was.
    if (cmd.op == kCmdSave) PresetEngine::RequestSave(cmd.slot);
    else PresetEngine::RequestRecall(cmd.slot);
    Bus200eSuppressFrame(f, sizeof(f));
    drain_ring();  // consume our own self-echo while suppression is fresh
    if (verbose) Serial.printf("PresetBus: broadcast %s %d\n",
                               cmd.op == kCmdSave ? "SAVE" : "RECALL", cmd.slot);
  } else if (++bcast_tries >= 50) {  // persistent contention: give up loudly
    bcast_dequeue();
    bcast_drop++;
    Serial.printf("PresetBus: broadcast dropped (err %d)\n", err);
  }
}

// ---- WPM / preset-manager presence ------------------------------------------
// A preset manager is whoever ACKs slave address 0x50. Probe with an empty
// master write (the WPM's receiveEvent sees howMany==0: harmless) every few
// seconds when the bus is quiet. Hysteresis on the way out so one lost
// arbitration doesn't demote a live WPM.
static bool wpm_present = false;
static uint8_t wpm_misses = 0;
static uint32_t wpm_last_probe_ms = 0;
static uint32_t wpm_probes = 0;

bool WpmPresent() { return wpm_present; }

FLASHMEM static void probe_wpm() {
  // Only skip while WE ACK 0x50 ourselves (the probe would self-ACK). If a
  // MasterBackup/MasterRestore claimed the alternate 0x51 candidate instead
  // (because a live WPM already held 0x50), 0x50 tracking must keep running
  // -- that's the exact presence flag CardServeEnable()'s hard gate and
  // master_probe_card() below still key off of.
  if (card_serving && card_addr7 == BUS200E_CARD_BASE) return;
  if (millis() - wpm_last_probe_ms < 5000) return;
  if (!tx_gate_open()) return;
  wpm_last_probe_ms = millis();
  wpm_probes++;

  // addressed to 0x50: our general-call slave never matches it, so the
  // slave can stay enabled with no echo concern
  Wire.beginTransmission(0x50);
  const uint8_t err = etx(nullptr, 0, 0x50);  // 0 = ACK, 2 = NACK

  if (err == 0) {
    if (!wpm_present && verbose) Serial.println("PresetBus: WPM detected");
    wpm_present = true;
    wpm_misses = 0;
  } else if (err == 2) {
    if (wpm_present && ++wpm_misses >= 3) {
      wpm_present = false;
      wpm_misses = 0;
      if (verbose) Serial.println("PresetBus: WPM gone");
    }
  }  // arbitration loss etc: no evidence either way, try again later
}

// ---- 0x50 card serving -------------------------------------------------------
// Serve the storage-card address for WPM-less systems: 200e modules can then
// BACKUP/RESTORE against our 64K image (PBCARD.BIN on LittleFS) exactly as
// they would against a WPM or a real card.
//
// HARD GATE, in three layers: enabling is REFUSED while a real preset
// manager ACKs 0x50 (two card slaves on one bus corrupt each other's ACKs);
// the presence probe is suspended while serving (it would self-ACK and
// re-trip the gate); and an enable-time self-test (our polled master
// probing our own slave engine) reverts everything if the address-match
// hardware ACKs anything but exactly 0x50. Default off, never persisted:
// every boot starts NOT serving.
static uint8_t *card_image = nullptr;
static uint32_t card_flush_arm_ms = 0;
static uint32_t card_seen_writes = 0;
static uint32_t card_seen_reads = 0;
static uint32_t card_last_ms = 0;        // last byte moved through our card
static uint32_t card_last_us = 0;
static uint32_t card_gap_max_us = 0;     // longest inter-chunk gap this burst
// The write burst now dirtying the image arrived while one of OUR master
// jobs was open -- it is a bank we asked a module for, not a module backing
// itself up to us. See card_task() for why that decides whether it persists.
static bool card_burst_ours = false;
// The image was blanked for a master BACKUP (master_begin_capture) since it
// was last loaded from PBCARD.BIN, so outside whatever a module writes next it
// no longer mirrors the file. A write burst that is NOT ours must then not be
// flushed: the sector compare would carry the capture (and the 0xFF blanking)
// into PBCARD.BIN. Cleared by every enable, which reloads the file.
static bool card_image_capture = false;
static constexpr const char *kCardFile = "PBCARD.BIN";
// firmware-card mode (see PresetBus.h): its own file, read-only while serving
static constexpr const char *kFwCardFile = "FWCARD.BIN";
static constexpr const char *kFwArmFile  = "FWCARD.ARM";
static bool     fw_mode = false;        // serving FWCARD.BIN instead of PBCARD.BIN
static uint32_t fw_used = 0;            // bytes the module must read (TOC data end)
static uint32_t fw_last_bytes = 0;      // bytes_read at the last movement
static uint32_t fw_last_move_ms = 0;    // millis() of that movement, 0 = none yet
static uint32_t boot_ms[4] = {0, 0, 0, 0};   // boot checkpoints, see NoteBoot()
static bool     fw_early = false;        // engine + card brought up by FwCardEarlyServe()
static uint32_t fw_init_ms = 0;          // millis() when PresetBus::Init ran
static uint32_t fw_served_ms = 0;        // millis() when the firmware card started answering
static uint32_t fw_first_read_ms = 0;    // millis() of the module's first read (0 = none yet)
static uint8_t *fw_buf = nullptr;       // upload buffer, only while loading
static uint32_t fw_cap = 0;             // its size: 64 KB for a v1 image, 224 KB for v2, decided from the magic
static uint8_t  fw_hdr[8];              // the first bytes, held until the magic says how big the buffer must be
static bool     fw_nomem = false;       // the buffer could not be allocated; the commit reports it
static uint32_t fw_idx = 0;
// Firmware-card geometry, decided from the image magic exactly as the real
// card's firmware decides it: "#!200EFU" (v1) is the 64 KB card with a 2-byte
// pointer that the 8051 modules read; "#$200EFU" (v2) is the same card holding
// a 0x38000-byte image read with a 3-byte pointer by the AVR32 modules (251e,
// 257e, 267e, 296e, 225h, 226h, 218e). Both are served from FWCARD.BIN.
static constexpr uint32_t kFwCardV2Size = 0x38000u;
static constexpr uint32_t kFwCardMaxSize = kFwCardV2Size;
static uint32_t fw_size = BUSCARD_SIZE;  // bytes served (window) while fw_mode
static uint8_t  fw_addr_bytes = 2;       // pointer bytes the module sends
static uint32_t card_image_cap = 0;      // bytes allocated at card_image
static bool     card_image_fw = false;   // card_image holds FWCARD.BIN (read-only, reloaded at every enable)

// Read the card geometry off an image header. `used` is how much the module
// has to read before the image is complete: v1 = the TOC's data-end word,
// v2 = header (0x2B) + the length field. Returns false on an unknown magic.
static bool fw_geometry(const uint8_t *hdr, uint32_t *size, uint8_t *abytes, uint32_t *used) {
  if (memcmp(hdr, "#!200EFU", 8) == 0) {
    *size = BUSCARD_SIZE;
    *abytes = 2;
    *used = ((uint32_t)hdr[29] << 8) | hdr[30];
  } else if (memcmp(hdr, "#$200EFU", 8) == 0) {
    *size = kFwCardV2Size;
    *abytes = 3;
    *used = 0x2Bu + (((uint32_t)hdr[0x17] << 24) | ((uint32_t)hdr[0x18] << 16) |
                     ((uint32_t)hdr[0x19] << 8) | hdr[0x1A]);
  } else {
    return false;
  }
  if (*used < 0x60 || *used > *size) *used = *size;
  return true;
}
// The card_lo that produced card_addr7 (card_addr7 == BUS200E_CARD_BASE |
// card_addr_lo), so MasterBackup()/MasterRestore() can hand Bus200eMaster
// back whichever candidate is actually being served without recomputing it.
// Meaningful only while card_serving.
static uint8_t card_addr_lo = 0;

// SCFGR1/SAMR may only change while the slave engine is disabled. `addr7`
// is the 7-bit card address to claim as ADDR1 while serve is true (ignored
// otherwise); callers not claiming a specific address (Init()'s startup
// disable, bus_stuck_recover()'s rebuild) pass the module's currently-active
// card_addr7 or don't care.
FLASHMEM static void slave_reconfig(bool serve, uint8_t addr7 = BUS200E_CARD_BASE) {
  LPI2C1_SCR = 0;
  LPI2C1_SIER = 0;
  uint32_t cfg1 = LPI2C_SCFGR1_GCEN | LPI2C_SCFGR1_RXSTALL;
  uint32_t samr = LPI2C_SAMR_ADDR0(0);  // belt and braces alongside GCEN
  uint32_t sier = LPI2C_SIER_RDIE | LPI2C_SIER_SDIE | LPI2C_SIER_RSIE;
  if (serve && fw_mode) {
    // Firmware card: answer the whole 0x50..0x57 block range (a 24LC1025-style
    // card selects its upper half by address bit), log which address the
    // module's bootloader actually uses (diag_addr), and serve only addr7.
    cfg1 |= LPI2C_SCFGR1_ADDRCFG(6)   // 7-bit, ADDR0 through ADDR1 inclusive
          | LPI2C_SCFGR1_TXDSTALL;
    samr = LPI2C_SAMR_ADDR0(addr7 & 0x78) | LPI2C_SAMR_ADDR1((addr7 & 0x78) | 0x07);
    sier |= LPI2C_SIER_TDIE;
  } else if (serve) {
    cfg1 |= LPI2C_SCFGR1_ADDRCFG(2)   // match ADDR0 (7-bit) OR ADDR1 (7-bit)
          | LPI2C_SCFGR1_TXDSTALL;    // stretch SCL until STDR is fed
    samr |= LPI2C_SAMR_ADDR1(addr7 & 0x7F);
    sier |= LPI2C_SIER_TDIE;
  }
  LPI2C1_SCFGR1 = cfg1;
  LPI2C1_SAMR = samr;
  LPI2C1_SIER = sier;
  LPI2C1_SCR = LPI2C_SCR_SEN | LPI2C_SCR_FILTEN;
}

// What PBCARD.BIN holds, as of the last load or successful flush, tracked
// per 4 KB sector -- the granularity the write cost is actually paid in.
// This subsumes the whole-image CRC it replaced: "no sector changed" is
// the same answer as "the image is unchanged", for one pass over the 64 KB
// instead of two. Measured 2026-09-14: the two passes put a loop iteration
// at 5.25 ms, over the 5 ms budget, when a backup enabled card serving.
// See CardSectors.h.
static CardSectors card_sectors;

// Dirty means "a slave write landed", not "the bytes changed": a 251e BACKUP
// writes the bank in whether or not it differs from the last one, and most
// reads at the panel are re-reads of a module nobody touched. Rewriting the
// file then costs 1.1 s (2026-09-02: 1088 ms, 64 KB through XenoFS's 4 KB
// sectors; millis() saw 131 ms of it, the rest passed with interrupts off --
// see WallClock in PresetEngine.cpp) during which audio, USB, the display
// and the bus slave all stall, 3 s after every Read, for a file that already
// holds these bytes. A CRC of the image is a few ms with interrupts on, so
// compare first and write only on a change.
FLASHMEM static void card_image_flush(const char *why) {
  if (fw_mode) { BusCardClearDirty(); return; }   // firmware card: read-only, never persisted
  if (!card_image || !BusCardDirty()) return;
  if (card_burst_ours) {
    // A capture we commanded (the 200e app's Read, the console's m, the USB
    // bridge's verify pass). Every reader of it works from RAM --
    // MasterCardImage(), DumpCard, the bridge, the app's snapshots have their
    // own files -- and nothing looks for it in PBCARD.BIN after a reboot.
    // Writing it there cost a 1.1 s interrupts-off stall after every Read
    // AND overwrote whatever a WPM-less bus had backed up into us: the open
    // design question in PresetBus.h, answered by not writing.
    BusCardClearDirty();
    card_burst_ours = false;
    Serial.printf("PresetBus: card image kept in RAM, PBCARD.BIN untouched (%s)\n", why);
    return;
  }
  if (card_image_capture) {
    // A module wrote to us after a master capture blanked the image. Writing
    // the sectors that differ from the file would put the capture (and the
    // blanking) into PBCARD.BIN, not just this module's bank. Keep it in RAM;
    // 'k' twice reloads PBCARD.BIN, and the module can back up again then.
    BusCardClearDirty();
    Serial.printf("PresetBus: card image holds a master capture, PBCARD.BIN not rewritten (%s); "
                  "k twice reloads the file\n", why);
    return;
  }
  const CardSectors::Plan plan = card_sectors.plan(card_image, Buchla200eCrc32);
  if (!plan.whole_image && plan.count == 0) {
    BusCardClearDirty();
    Serial.printf("PresetBus: card image unchanged, not rewritten (%s)\n", why);
    return;
  }
  // DWT cycles, not millis(): systick is masked with everything else while
  // the flash programs, so millis() under-reports exactly the costly part.
  // One lap is fine here -- the counter wraps at ~7 s and a flush is ~1 s.
  const uint32_t c0 = ARM_DWT_CYCCNT;

  // Only the sectors that actually moved. A 259e's 990-byte bank touches one
  // of the sixteen; writing all of them cost 1088 ms with interrupts masked
  // for fifteen sectors of unchanged bytes. The whole-image path stays for
  // the cases where partial writing is not sound: nothing known about the
  // file yet, or a file that is not exactly BUSCARD_SIZE (a short or absent
  // one cannot be seeked into).
  bool whole = plan.whole_image;
  if (!whole) {
    File probe = PhzConfig::myfs.open(kCardFile, FILE_READ);
    const bool sized = probe && probe.size() == BUSCARD_SIZE;
    if (probe) probe.close();
    if (!sized) whole = true;
  }

  // Declare a window around the write itself.
  //
  // This is a background write -- it defers to an idle gap rather than
  // happening on a user gesture -- and the reasoning was that deferring made
  // it harmless. A soak on 2026-09-25 says otherwise: flushing a 259e bank
  // captured minutes earlier stalled a loop pass for 137 ms, missed 1981 CORE
  // ticks and dropped an audio block in and out, with windows count=0 because
  // nothing declared one. Idle is not silent; the clock still has to tick and
  // the codec still has to be fed.
  //
  // Declaring it fades the codec across the stall instead of clicking through
  // it, sends all-notes-off, and attributes the missed ticks to the window
  // rather than failing a budget row for doing exactly what it was designed to
  // do. The window opens here, after the CRC compare has already decided there
  // is really something to write, so an unchanged image still costs nothing.
  OC::RT::PersistenceWindow window("card flush");

  bool ok = false;
  int wrote = 0;
  if (whole) {
    File f = PhzConfig::myfs.open(kCardFile, FILE_WRITE_BEGIN);
    if (f) {
      ok = f.write(card_image, BUSCARD_SIZE) == BUSCARD_SIZE;
      f.close();
    }
    wrote = CardSectors::kSectors;
  } else if (plan.count == 0) {
    ok = true;   // the per-sector view agrees with the file; nothing to do
  } else {
    File f = PhzConfig::myfs.open(kCardFile, FILE_WRITE);
    if (f) {
      ok = true;
      for (int i = 0; i < CardSectors::kSectors && ok; ++i) {
        if (!plan.dirty[i]) continue;
        const uint32_t off = CardSectors::offset_of(i);
        ok = f.seek(off) &&
             f.write(card_image + off, CardSectors::kSectorBytes) ==
                 CardSectors::kSectorBytes;
        ++wrote;
      }
      f.close();
    }
  }

  if (ok) {
    BusCardClearDirty();
    card_sectors.adopt(card_image, Buchla200eCrc32);
  } else {
    card_sectors.forget();
  }
  Serial.printf("PresetBus: card image %s, %d of %d sectors in %lu ms wall (%s)\n",
                ok ? "saved" : "SAVE FAILED", wrote, (int)CardSectors::kSectors,
                (unsigned long)((ARM_DWT_CYCCNT - c0) / (F_CPU_ACTUAL / 1000)), why);
}

// Parameterized enable: `card_lo` selects which candidate address to claim
// (BUS200E_CARD_BASE | card_lo). CardServeEnable() (the public API, the
// console 'e' toggle, and everything that predates foreign-module capture)
// always passes 0 -- it emulates the canonical card address other modules
// expect and must stay exactly as gated/tested as before. MasterBackup()/
// MasterRestore() are the only callers that ever pass something else, after
// Bus200eMasterFindFreeCard() has already picked a candidate nothing else
// is ACKing.
FLASHMEM static int card_serve_enable_at(bool on, uint8_t card_lo) {
  if (!enabled) return -1;
  if (on == (bool)card_serving) return 0;

  if (!on) {
    card_serving = false;
    in_card_txn = false;
    card_tx_open = false;
    slave_reconfig(false);
    card_image_flush("disable");
    fw_mode = false;
    Serial.println("PresetBus: card serving off");
    return 0;
  }

  const uint8_t addr7 = (uint8_t)((BUS200E_CARD_BASE | (card_lo & 0x7F)) & 0x7F);

  // THE gate for the canonical card address: never contest a live preset
  // manager (two card slaves on one bus corrupt each other's ACKs). This is
  // untouched from before -- card_lo 0 (address 0x50) still refuses on
  // wpm_present exactly as it always did. A non-zero candidate has no
  // cached presence flag of its own (unlike wpm_present for 0x50): callers
  // reaching here with one are expected to have just probed it fresh via
  // Bus200eMasterFindFreeCard(); the self-test below is the final,
  // authoritative check regardless of which address was requested.
  if (addr7 == BUS200E_CARD_BASE && wpm_present) {
    Serial.println("PresetBus: card serve REFUSED - WPM owns 0x50");
    return -2;
  }
  // Geometry: the preset card is always the 64 KB / 2-byte-pointer card; a
  // firmware card takes its size and pointer width from the image's magic
  // (fw_geometry), read off the file header before the image is loaded.
  uint32_t size = BUSCARD_SIZE;
  uint8_t abytes = 2;
  uint32_t used = BUSCARD_SIZE;
  if (fw_mode) {
    uint8_t hdr[0x2B];
    File h = PhzConfig::myfs.open(kFwCardFile, FILE_READ);
    const bool got_hdr = h && h.read(hdr, sizeof(hdr)) == sizeof(hdr);
    if (h) h.close();
    if (!got_hdr || !fw_geometry(hdr, &size, &abytes, &used)) {
      Serial.println("PresetBus: firmware card REFUSED - FWCARD.BIN has no v1/v2 header");
      return -6;
    }
  }
  if (card_image && card_image_cap < size) { free(card_image); card_image = nullptr; card_image_cap = 0; }
  if (!card_image) {
    card_image = (uint8_t *)malloc(size);
    card_image_cap = card_image ? size : 0;
  }
  if (!card_image) {
    Serial.printf("PresetBus: card serve failed - no memory for %lu bytes\n", (unsigned long)size);
    return -3;
  }
  memset(card_image, 0xFF, size);  // blank card = erased EEPROM
  if (fw_mode) {
    // Nobody else may already own the address: a live WPM/card ACKs a probe.
    Wire.beginTransmission(addr7);
    if (etx(nullptr, 0, addr7) == 0) {
      Serial.printf("PresetBus: firmware card REFUSED - %02X already answers\n", addr7);
      return -5;
    }
  }
  File f = PhzConfig::myfs.open(fw_mode ? kFwCardFile : kCardFile, FILE_READ);
  size_t got = 0;
  if (f) {
    got = f.read(card_image, size);
    f.close();
  }
  // Only a whole file is known to match the image; a short or missing one
  // leaves the CRC unknown so the first flush always writes.
  // One pass over the image, not two: adopt() computes the per-sector CRCs
  // and that is the whole record of what the file holds. (Preset card only:
  // a firmware card is read-only and never flushed, see card_image_flush.)
  if (!fw_mode && got == BUSCARD_SIZE) card_sectors.adopt(card_image, Buchla200eCrc32);
  else card_sectors.forget();
  card_image_fw = fw_mode;
  if (BusCardInitEx(card_image, size, abytes) != 0) {
    Serial.println("PresetBus: card serve failed - bad geometry");
    return -3;
  }
  // What the console's x may push: a whole PBCARD.BIN, nothing else, until a
  // capture says otherwise (BusCardRestoreCheck).
  // A k off/on in the middle of one of our BACKUPs must not turn the job's
  // image into "a whole PBCARD.BIN" that x would push.
  if (fw_mode) BusCardImageForget();
  else BusCardImageReloaded(got == BUSCARD_SIZE, MasterTransferring() && !Bus200eMasterIsRestore());
  fw_size = size;
  fw_addr_bytes = abytes;
  if (fw_mode) {
    fw_used = used;   // how much of the card the module reads before it is done
    fw_last_bytes = 0;
    fw_last_move_ms = 0;
  }
  card_seen_writes = 0;
  card_seen_reads = 0;
  card_flush_arm_ms = 0;
  card_burst_ours = false;
  card_image_capture = false;
  card_addr7 = addr7;
  card_addr_lo = card_lo & 0x7F;
  slave_reconfig(true, addr7);
  card_serving = true;

  // Self-test through the wire: the polled Wire master and our slave engine
  // share the pads, so an empty write to addr7 must self-ACK and a probe of
  // an unrelated address must still NACK (a mislaid SAMR ADDR1 field would
  // ACK the wrong address -- fail safe by reverting). 0x29 is fixed and
  // outside the {0x50, 0x51} candidate range, so it's never the address
  // under test either way.
  delayMicroseconds(200);
  Wire.beginTransmission(addr7);
  uint8_t at_card = etx(nullptr, 0, addr7);
  Wire.beginTransmission(0x29);
  uint8_t at_other = etx(nullptr, 0, 0x29);
  // A firmware card is served from the first moments of power-up, and some
  // module bootloaders (227e, bench 2026-10-20) start polling 0x50 at once,
  // so the probe can find the bus busy (endTransmission 5 = timeout) rather
  // than answered. That is not a mislaid slave address: keep probing for a
  // while, and if the bus never frees up, serve anyway -- the only thing this
  // self-test guards against is a wrong SAMR field, which would show as a
  // NACK (2) or an unexpected ACK of 0x29, never as a timeout.
  if (fw_mode) {
    for (int i = 0; i < 40 && at_card == 5; ++i) {
      delay(25);
      Wire.beginTransmission(addr7);
      at_card = etx(nullptr, 0, addr7);
      Wire.beginTransmission(0x29);
      at_other = etx(nullptr, 0, 0x29);
    }
    if (at_card == 5 && at_other != 0) {
      Serial.println("PresetBus: card serve self-test skipped, bus busy (a module is already polling the card)");
      at_card = 0;
    }
  }
  if (at_card != 0 || at_other == 0) {
    card_serving = false;
    in_card_txn = false;
    card_tx_open = false;
    slave_reconfig(false);
    Serial.printf("PresetBus: card serve self-test FAILED (%02X=%u 0x29=%u), reverted\n",
                  addr7, at_card, at_other);
    return -4;
  }
  Serial.printf("PresetBus: serving %02X (%luK card image, %u-byte pointer)\n", addr7,
                (unsigned long)(size / 1024), abytes);
  return 0;
}

FLASHMEM int CardServeEnable(bool on) { return card_serve_enable_at(on, 0); }

bool CardServing() { return card_serving; }

// ---- firmware-card mode -------------------------------------------------------
bool FwCardMode() { return fw_mode; }

bool FwCardArmed() { return PhzConfig::myfs.exists(kFwArmFile); }

FLASHMEM void FwCardArm(bool on) {
  if (on) {
    if (!PhzConfig::myfs.exists(kFwCardFile)) {
      Serial.println("fwcard: no FWCARD.BIN on the Xenomorpher; load one first (H)");
      return;
    }
    File f = PhzConfig::myfs.open(kFwArmFile, FILE_WRITE_BEGIN);
    if (f) { f.write((const uint8_t *)"1", 1); f.close(); }
  } else {
    PhzConfig::myfs.remove(kFwArmFile);
  }
  Serial.printf("fwcard: %s (serves FWCARD.BIN at every boot while armed)\n",
                FwCardArmed() ? "ARMED" : "disarmed");
}

// kind: 1 = v1 (64 KB) or 2 = v2 (0x38000) sizes the buffer up front; 0 sizes
// it from the image magic as the bytes arrive (the bench console's H path).
FLASHMEM int FwCardBegin(uint8_t kind) {
  if (card_serving) return -1;
  if (fw_buf) { free(fw_buf); fw_buf = nullptr; }
  // The receive buffer is sized for the 224 KB v2 card. After a firmware card
  // has been served, its 64 KB image stays resident and RAM2 no longer has
  // room for both (seen on the bench: 196 KB free, malloc fails, "no memory").
  // Serving is off here (checked above), and every enable reloads the image
  // from its file and re-adopts the sector CRCs, so the resident copy is dead
  // weight: drop it whatever it held. (The first fix freed only a firmware
  // image, but the boot-time early serve does not go through the path that
  // flags one, so the second load after a flash still failed on the bench.)
  if (card_image) {
    free(card_image); card_image = nullptr; card_image_cap = 0; card_image_fw = false;
  }
  // The buffer is allocated once the magic has arrived (FwCardPush): a v1 image
  // needs 64 KB, which fits the block just freed even when the heap is
  // fragmented; only a v2 image needs the 224 KB that a fresh boot has.
  fw_idx = 0;
  fw_cap = 0;
  fw_nomem = false;
  if (kind == 1 || kind == 2) {
    const uint32_t cap = (kind == 2) ? kFwCardV2Size : BUSCARD_SIZE;
    fw_buf = (uint8_t *)malloc(cap);
    if (!fw_buf) return -6;
    memset(fw_buf, 0xFF, cap);
    fw_cap = cap;
  }
  return 0;
}

void FwCardPush(uint8_t b) {
  if (fw_nomem) return;
  if (!fw_buf) {
    if (fw_idx < sizeof(fw_hdr)) fw_hdr[fw_idx++] = b;
    if (fw_idx < sizeof(fw_hdr)) return;
    const uint32_t cap = (fw_hdr[0] == '#' && fw_hdr[1] == '$') ? kFwCardV2Size : BUSCARD_SIZE;
    fw_buf = (uint8_t *)malloc(cap);
    if (!fw_buf) { fw_nomem = true; return; }
    memset(fw_buf, 0xFF, cap);
    memcpy(fw_buf, fw_hdr, sizeof(fw_hdr));
    fw_cap = cap;
    return;
  }
  if (fw_idx < fw_cap) fw_buf[fw_idx++] = b;
}

// Bytes the module has read from the served image so far.
uint32_t FwCardServedBytes() { return (fw_mode && card_serving) ? BusCardGetStats()->bytes_read : 0; }

// Seconds since the module's first read of the served card, 0xFFFFFFFF if none.
uint32_t FwCardFirstReadAgeS() {
  if (!fw_mode || !fw_first_read_ms) return 0xFFFFFFFFu;
  return (millis() - fw_first_read_ms) / 1000u;
}

// Header of FWCARD.BIN: kind 1/2 from the magic, length = bytes the module reads.
FLASHMEM static bool fw_file_geometry(uint32_t *size, uint8_t *abytes, uint32_t *used) {
  uint8_t hdr[0x2B];
  File h = PhzConfig::myfs.open(kFwCardFile, FILE_READ);
  const bool got = h && h.read(hdr, sizeof(hdr)) == sizeof(hdr);
  if (h) h.close();
  return got && fw_geometry(hdr, size, abytes, used);
}
FLASHMEM uint32_t FwCardImageLen() {
  uint32_t s, u; uint8_t a;
  return fw_file_geometry(&s, &a, &u) ? u : 0;
}
FLASHMEM uint8_t FwCardImageKind() {
  uint32_t s, u; uint8_t a;
  return fw_file_geometry(&s, &a, &u) ? (a == 3 ? 2 : 1) : 0;
}

FLASHMEM void FwCardAbort() {
  if (fw_buf) { free(fw_buf); fw_buf = nullptr; }
  fw_idx = 0;
  fw_cap = 0;
  fw_nomem = false;
}

// Verify the received image (length, v1/v2 header, CRC-32), write it to
// FWCARD.BIN at the card's full size for that format (the unsent tail is 0xFF,
// erased flash), read it back in chunks and compare, then arm. Own buffer:
// never touches card_image (the resident capture) or PBCARD.BIN.
FLASHMEM int FwCardCommit(uint32_t len, uint32_t crc32) {
  int rc = 0;
  if (!fw_buf) { const int r = fw_nomem ? -6 : -1; fw_idx = 0; fw_cap = 0; fw_nomem = false; return r; }
  uint32_t size = 0, used = 0;
  uint8_t abytes = 0;
  if (len != fw_idx || len < 0x60 || len > fw_cap) rc = -2;
  else if (!fw_geometry(fw_buf, &size, &abytes, &used)) rc = -3;
  else if (size > fw_cap) rc = -3;   // never write more than the buffer holds
  else if (len > size) rc = -2;
  else if (Buchla200eCrc32(fw_buf, len) != crc32) rc = -4;
  if (rc == 0) {
    // 64 KB took ~1.1 s through XenoFS's 4 KB sectors; declare for the v2 size.
    OC::RT::PersistenceWindow window("fwcard write", 5000);
    File f = PhzConfig::myfs.open(kFwCardFile, FILE_WRITE_BEGIN);
    bool ok = f && f.write(fw_buf, size) == size;
    if (f) f.close();
    if (ok) {
      File r = PhzConfig::myfs.open(kFwCardFile, FILE_READ);
      static uint8_t chk[4096];
      ok = (bool)r;
      for (uint32_t off = 0; ok && off < size; off += sizeof(chk)) {
        const uint32_t n = (size - off < sizeof(chk)) ? size - off : sizeof(chk);
        ok = r.read(chk, n) == n && memcmp(chk, fw_buf + off, n) == 0;
      }
      if (r) r.close();
    }
    if (!ok) rc = -5;
    else Serial.printf("fwcard: %s image, %lu-byte card, %u-byte pointer, module reads %lu bytes\n",
                       abytes == 3 ? "v2 (AVR32)" : "v1 (8051)", (unsigned long)size, abytes, (unsigned long)used);
  }
  free(fw_buf);
  fw_buf = nullptr;
  fw_idx = 0;
  fw_cap = 0;
  if (rc == 0) FwCardArm(true);
  return rc;
}

// Called every Task(): once the module has read the whole image and then gone
// quiet, drop out of firmware-card mode so the next boot is a normal one.
FLASHMEM static void fw_card_task() {
  if (!fw_mode || !card_serving) return;
  const BusCardStats *st = BusCardGetStats();
  if (st->bytes_read != fw_last_bytes) {
    if (!fw_first_read_ms) fw_first_read_ms = millis() ? millis() : 1;
    fw_last_bytes = st->bytes_read;
    fw_last_move_ms = millis() ? millis() : 1;
    return;
  }
  if (fw_last_move_ms && st->bytes_read >= fw_used && millis() - fw_last_move_ms > 30000) {
    Serial.printf("fwcard: module read %lu bytes, bus quiet 30 s: done, disarming\n",
                  (unsigned long)st->bytes_read);
    FwCardArm(false);
    card_serve_enable_at(false, 0);   // also leaves fw_mode
  }
}

// ---- foreign-module BACKUP/RESTORE (transient master; new) -----------------
// Adapter wiring Bus200eMaster (BSP-free FSM, see Bus200eMaster.h/.cpp) onto
// this file's real Wire master and BusCard stats. Every op here is a thin
// call into machinery this file already has and already masters the bus
// with elsewhere (tx_gate_open, Bus200eSuppressFrame, the polled Wire
// master) -- no new hardware surface, just new orchestration.
// UNVERIFIED against a live BACKUP/RESTORE exchange: see Bus200eMaster.h.

static uint32_t master_now_ms() { return millis(); }
static int master_tx_gate_open() { return tx_gate_open() ? 1 : 0; }

// The canonical card address (0x50) reuses the cached WPM-presence flag
// rather than a fresh probe: it already answers "is something else ACKing
// 0x50 right now", at no extra bus traffic/risk -- same as CardServeEnable's
// own gate. Every other candidate (today only 0x51, MasterBackup()'s
// fallback for reaching a foreign module past a live WPM) has no cached
// flag of its own, so probe it fresh; fail closed (report claimed) if the
// bus isn't quiet enough to probe safely right now rather than risk it. If
// we're already the one serving addr7 ourselves, the probe below self-ACKs
// (same mechanism the enable-time self-test relies on) and correctly comes
// back "claimed".
static int master_probe_card(uint8_t addr7) {
  if (addr7 == BUS200E_CARD_BASE) return wpm_present ? 1 : 0;
  if (!tx_gate_open()) return 1;
  Wire.beginTransmission(addr7);
  return etx(nullptr, 0, addr7) == 0 ? 1 : 0;
}

static int master_send_frame(const uint8_t *bytes, uint8_t n) {
  Wire.beginTransmission(0);
  Wire.write(bytes, n);
  return etx(bytes, n);
}

static void master_suppress_echo(const uint8_t *bytes, uint8_t n) {
  Bus200eSuppressFrame(bytes, n);
}

// Which BusCardStats counter reflects "the target is touching our card"
// depends on job direction: a BACKUP has the target WRITING into our card
// (bytes_written), a RESTORE has it READING (bytes_read). Bus200eMaster
// already knows its own job's direction; asking it back here is simpler
// than threading a second flag through the ops table.
static uint32_t master_card_activity() {
  const BusCardStats *cs = BusCardGetStats();
  if (!cs) return 0;
  return Bus200eMasterIsRestore() ? cs->bytes_read : cs->bytes_written;
}

// A BACKUP starts from an erased image and zero coverage. Without the blank,
// a byte the module's write never delivered keeps what an EARLIER capture (or
// PBCARD.BIN, loaded at enable) left there, and the dump shows it as data: the
// Studio H CSR's two "reference" captures of 2026-09-18/19 agreed with each
// other, and not with the bank, in exactly the slots such stale bytes filled.
// Bus200eMaster calls this on a quiet bus right before it masters the frame,
// so no card transaction is open; the coverage reset is still IRQ-masked
// because the slave ISR writes those words.
static void master_begin_capture() {
  if (!card_serving || !card_image || fw_mode) return;
  memset(card_image, 0xFF, BUSCARD_SIZE);
  card_image_capture = true;
  __disable_irq();
  BusCardCoverageReset();
  BusCardImageCaptureBegin();
  __enable_irq();
}

// The BACKUP ended (DONE or FAILED): freeze its verdict for RestoreRefusal().
static void master_end_capture(int done) { BusCardImageCaptureEnd(done); }

// The capture's trustworthy size: bytes [0, contig) each landed at their own
// card address, in order, since master_begin_capture(). See PresetBusCard.h.
static uint32_t master_capture_bytes() { return BusCardGetCoverage()->contig; }

static const Bus200eMasterOps kMasterOps = {
  master_now_ms, master_tx_gate_open, master_probe_card,
  master_send_frame, master_suppress_echo, master_card_activity,
  master_begin_capture, master_capture_bytes, master_end_capture,
};

// Raw arbitrary-frame master send. See PresetBus.h for the contract. Mirrors
// pump_broadcast()'s successful-TX path (same tx gate, same echo suppression,
// same self-echo drain) but sends caller-supplied bytes and dispatches
// nothing locally. Synchronous, called from loop/console context on a quiet
// bus; the slave stays enabled so a lost arbitration is still heard.
FLASHMEM int SendRawFrame(const uint8_t *bytes, uint8_t n) {
  if (!bytes || n == 0) return -2;
  if (!tx_gate_open()) return -1;      // bus not quiet -- caller retries
  const int err = master_send_frame(bytes, n);
  if (err == 0) {
    Bus200eSuppressFrame(bytes, n);    // don't re-parse our own echo
    drain_ring();                      // consume it while suppression is fresh
  }
  return err;
}

// Candidates tried, in order: 0x50 first (the canonical/expected card
// address), then 0x51 -- lets a capture still succeed with a live WPM
// occupying 0x50 (the whole point of this fix: that used to mean the only
// way to test was physically unplugging the WPM). Add more here if a bus
// ever has both 0x50 and 0x51 contested.
static const uint8_t kMasterCardCandidates[] = { 0x00, 0x01 };

// The BACKUP itself. Never while the firmware card is served: the card image is
// then the served firmware, and the module would write its bank over bytes
// 0..N of it.
FLASHMEM static int master_backup_impl(uint8_t mod_addr) {
  if (fw_mode) return -BUS200E_MASTER_ERR_FW_CARD;
  uint8_t card_lo = card_addr_lo;
  if (!card_serving) {
    if (!Bus200eMasterFindFreeCard(kMasterCardCandidates,
                                    sizeof(kMasterCardCandidates), &card_lo))
      return -BUS200E_MASTER_ERR_NO_FREE_CARD;
    const int err = card_serve_enable_at(true, card_lo);
    if (err != 0) return -BUS200E_MASTER_ERR_NO_FREE_CARD;
  }
  // The capture blanks the image (master_begin_capture). A module's own
  // backup into us that has not been flushed yet goes to PBCARD.BIN first --
  // but only once it has settled (3 s without a write, card_task's own rule):
  // flushing mid-burst would persist a half-written bank. Until then, BUSY.
  if (card_serving &&
      !BusCardSelfBackupSettled(BusCardDirty(), card_burst_ours,
                                BusCardGetStats()->bytes_written != card_seen_writes,
                                card_flush_arm_ms, millis())) {
    Serial.println("PresetBus: BACKUP refused - a module is still writing its own backup into the card; "
                   "try again once the card has been quiet for 3 s");
    return -BUS200E_MASTER_ERR_BUSY;
  }
  card_image_flush("before capture");
  return Bus200eMasterBackup(mod_addr, card_lo);
}

// Every caller but the Cal Routine's own backup: refused while a Cal Routine run
// is open (the master FSM and the card image are the run's, and a 259e that is
// being written must not be read by another job).
FLASHMEM int MasterBackup(uint8_t mod_addr) {
  if (CalRoutinePorts::CalRunActive()) return -BUS200E_MASTER_ERR_BUSY;
  return master_backup_impl(mod_addr);
}

FLASHMEM int MasterBackupForCal(uint8_t mod_addr) { return master_backup_impl(mod_addr); }

FLASHMEM int MasterRestore(uint8_t mod_addr) {
  // The Cal Routine never restores. While it is open nothing else may push a
  // card image to a module.
  if (CalRoutinePorts::CalRunActive()) return -BUS200E_MASTER_ERR_BUSY;
  if (!card_serving) return -BUS200E_MASTER_ERR_BAD_ARGS;
  return Bus200eMasterRestore(mod_addr, card_addr_lo);
}

Bus200eMasterState MasterState() { return Bus200eMasterGetState(); }
Bus200eMasterError MasterError() { return Bus200eMasterLastError(); }
bool MasterTransferring() {
  const Bus200eMasterState st = Bus200eMasterGetState();
  const bool in_flight = (st != BUS200E_MASTER_IDLE &&
                          st != BUS200E_MASTER_DONE &&
                          st != BUS200E_MASTER_FAILED);
  return in_flight;
}
uint8_t *MasterCardImage() { return card_serving ? card_image : nullptr; }

const char *RestoreRefusal() {
  if (!card_serving || !card_image) return "no card image (not serving)";
  const BusCardRestoreBlock b = BusCardRestoreCheck();
  return b == BUSCARD_RESTORE_OK ? nullptr : BusCardRestoreBlockText(b);
}
void MasterReset() { Bus200eMasterReset(); }

// ---- module identification (QUERY; transient master; new) ------------------
// Thinner than MasterBackup by design: a QUERY claims no card address and
// needs none of card_serve_enable_at()'s gating, so there is nothing to set
// up first -- it is one mastered frame out (through the same kMasterOps
// adapter above) and one reply frame back in through the ordinary slave RX
// path (cb_query_reply near the top of this file).
FLASHMEM int MasterQuery(uint8_t mod_addr) {
  return Bus200eMasterQuery(mod_addr);
}
bool QueryReplyReady() {
  return Bus200eMasterQueryGetState() == BUS200E_QUERY_DONE;
}
uint8_t MasterQueryVersion(uint8_t *out, uint8_t cap) {
  return Bus200eMasterQueryVersion(out, cap);
}
Bus200eQueryState MasterQueryState() { return Bus200eMasterQueryGetState(); }
Bus200eMasterError MasterQueryError() { return Bus200eMasterQueryLastError(); }
void MasterQueryReset() { Bus200eMasterQueryReset(); }
void MasterQuerySetReplyTimeoutMs(uint16_t ms) { Bus200eMasterQuerySetReplyTimeoutMs(ms); }
// Declared here rather than beside report_query() below, which uses it: the
// accessors are part of the API block and the definition has to precede them.
static bool query_quiet = false;
void MasterQuerySetQuiet(bool on) { query_quiet = on; }
bool MasterQueryQuiet() { return query_quiet; }

// One-shot console report the moment a QUERY resolves. The whole point of
// the command is the answer, and at the bench it lands asynchronously (the
// reply is a separate bus frame arriving some milliseconds later), so
// printing it here beats making the operator poll 'b' at the right instant.
// Edge-triggered on the FSM's state, so it prints exactly once per query.
static Bus200eQueryState query_reported = BUS200E_QUERY_IDLE;

FLASHMEM static void report_query() {
  const Bus200eQueryState s = Bus200eMasterQueryGetState();
  if (s == query_reported) return;
  query_reported = s;

  // Still edge-tracked above, so leaving quiet mode does not dump a backlog.
  if (query_quiet) return;

  if (s == BUS200E_QUERY_DONE) {
    uint8_t v[BUS200E_QUERY_VER_MAX];
    const uint8_t n = Bus200eMasterQueryVersion(v, sizeof(v));
    // A real module's payload is one opaque 0xFF byte, not text (see
    // PresetBus200e.h), so only quote a string when there is one to quote.
    bool printable = false;
    for (uint8_t i = 0; i < n; ++i)
      if (v[i] >= 0x20 && v[i] < 0x7F) printable = true;
    Serial.printf("PresetBus: module %02X answered", Bus200eMasterQueryModAddr());
    if (printable) {
      Serial.print(" \"");
      for (uint8_t i = 0; i < n; ++i)
        Serial.printf("%c", (v[i] >= 0x20 && v[i] < 0x7F) ? (char)v[i] : '.');
      Serial.print("\"");
    }
    Serial.print(" (hex:");
    for (uint8_t i = 0; i < n; ++i) Serial.printf(" %02X", v[i]);
    Serial.println(")");
  } else if (s == BUS200E_QUERY_FAILED) {
    const Bus200eMasterError e = Bus200eMasterQueryLastError();
    Serial.printf("PresetBus: QUERY %02X failed - %s (stray replies: %lu)\n",
                  Bus200eMasterQueryModAddr(),
                  e == BUS200E_MASTER_ERR_SEND_TIMEOUT ? "never got a quiet bus"
                  : e == BUS200E_MASTER_ERR_NO_RESPONSE ? "no reply"
                  : "bad request",
                  (unsigned long)Bus200eMasterQueryStrayReplies());
  }
}

// Flush the image 3s after a write burst goes quiet (a module BACKUP is a
// stream of write transactions; don't thrash LittleFS mid-transfer).
//
// ...and never while a master job is open, even a quiet one. The flush is
// a 64 KB LittleFS write (1.1 s, interrupts masked across each sector erase), and
// the one window the 3 s quiet rule does not cover is the start of the NEXT
// job: a Read tapped again 2 s after the last one lands the flush exactly
// as the command goes out and the 251e begins writing back. Our slave would
// clock-stretch it through the erases; whether a 251e waits that long is
// not known, and PresetEngine::Process defers a bus RECALL for the same
// reason. The image stays dirty and flushes once the job closes.
//
// Whose bytes these are decides what happens then. A module backing itself
// up into us on a WPM-less bus (CardServeEnable, the console's k) is the
// card's whole purpose and must survive a power cycle, so that burst is
// written to PBCARD.BIN. A burst that lands while one of our own master
// jobs is open is a bank WE asked for, kept in RAM only -- see
// card_image_flush(). Sticky across the burst: one observation inside the
// job is enough, since nothing else can be writing to us while it runs.
static void card_task() {
  if (!card_serving) return;
  const BusCardStats *cs = BusCardGetStats();
  const bool wrote = cs->bytes_written != card_seen_writes;
  if (wrote || cs->bytes_read != card_seen_reads) {
    // Either direction: tx_gate_open() holds our master off the bus while a
    // module is chunking into or out of us. The gap statistic is what sized
    // that hold (b prints it); a gap over a second is the burst boundary.
    const uint32_t now_us = micros();
    const uint32_t gap = now_us - card_last_us;
    if (card_last_us && gap < 1000000) {
      if (gap > card_gap_max_us) card_gap_max_us = gap;
    } else {
      card_gap_max_us = 0;
    }
    card_last_us = now_us;
    card_last_ms = millis() ? millis() : 1;
    card_seen_reads = cs->bytes_read;
  }
  if (wrote) {
    card_seen_writes = cs->bytes_written;
    card_flush_arm_ms = millis();
    if (MasterTransferring()) card_burst_ours = true;
  } else if (card_flush_arm_ms && BusCardDirty()
             && millis() - card_flush_arm_ms > 3000
             && !MasterTransferring()) {
    card_flush_arm_ms = 0;
    card_image_flush("write burst done");
  }
}

// ---- bus-stuck watchdog ------------------------------------------------------
// A multi-master bus eventually gets wedged: a master dies mid-transaction
// and leaves SDA low, so BBF never clears and every TX gate stays shut.
// Declare "stuck" only after BBF has been continuously set for 3s with ZERO
// slave RX in that window (real 200e transfers never hold the bus that long
// and always produce RX). Recovery is staged: reset our own master engine
// first (an arbitration-loss wedge on our side is the cheap, likely cause),
// then the classic 9-SCL-pulse + STOP release, then full re-init.
static uint32_t bbf_since_ms = 0;

// Diagnostic ring of the last 8 stuck events (loop context only).
struct StuckEv {
  uint32_t t_ms, held_ms, msr;
  uint32_t lasttx_ms, lastrx_ms, isr;
  uint8_t  in_scl, in_sda, s1_scl, s1_sda, s3_scl, s3_sda;
  uint8_t  end;          // 1 = ended at stage 1, 3 = stage 3, 0 = still stuck
  uint8_t  b[4];
  // H4: slave engine at the stuck moment and after stage 1 (master-only
  // reset). SSR RDF(bit1)/SBF(bit24) set with RXSTALL = our slave holds SCL.
  uint32_t ssr, scfgr1, sier, ssr_s1, ms_since_alf;
  uint8_t  nvic_en;      // LPI2C1 IRQ enabled in the NVIC
  uint8_t  pulses;       // SCL pulses stage 2 needed to free SDA (0 = SDA was free)
  uint8_t  limbo;        // fired on the 50 ms post-ALF threshold
  uint8_t  stop_ok;      // stage 2 saw SDA rise with SCL high (a real STOP)
};
static StuckEv stuck_ev[8];
static uint32_t stuck_ev_n = 0;

FLASHMEM __attribute__((noinline)) static void bus_stuck_recover() {
  stats.bus_stuck++;
  BusDebug::NoteAlf();   // the recovery is a scope event too (one store)
  StuckEv &ev = stuck_ev[stuck_ev_n++ & 7];
  memset(&ev, 0, sizeof(ev));
  ev.t_ms = millis();
  ev.held_ms = bbf_since_ms ? ev.t_ms - bbf_since_ms : 0;
  ev.msr = LPI2C1_MSR;
  ev.in_scl = pad_scl();
  ev.in_sda = pad_sda();
  ev.lasttx_ms = etx_stats.last_tx_ms;
  memcpy(ev.b, etx_stats.last_b, 4);
  ev.lastrx_ms = last_rx_ms;
  ev.isr = stats.isr_count;
  ev.ssr = LPI2C1_SSR;
  ev.scfgr1 = LPI2C1_SCFGR1;
  ev.sier = LPI2C1_SIER;
  ev.nvic_en = NVIC_IS_ENABLED(IRQ_LPI2C1) ? 1 : 0;
  ev.ms_since_alf = etx_stats.alf_ms ? ev.t_ms - etx_stats.alf_ms : 0;
  ev.limbo = alf_limbo ? 1 : 0;
  alf_limbo = false;
  Serial.printf("PresetBus: bus stuck (BBF 3s, no RX) - recovering [held=%lu msr=%08lX scl/sda=%u/%u lasttx@%lu lastrx@%lu isr=%lu]\n",
                (unsigned long)ev.held_ms, (unsigned long)ev.msr, ev.in_scl, ev.in_sda,
                (unsigned long)ev.lasttx_ms, (unsigned long)ev.lastrx_ms, (unsigned long)ev.isr);

  // stage 1: kick our master engine
  Wire.begin();
  Wire.setClock(100000);
  delayMicroseconds(200);
  ev.s1_scl = pad_scl();
  ev.s1_sda = pad_sda();
  ev.ssr_s1 = LPI2C1_SSR;
  if (!(LPI2C1_MSR & LPI2C_MSR_BBF)) {
    ev.end = 1;
    stats.bus_recovered++;
    bbf_since_ms = 0;
    Serial.println("PresetBus: recovered (master engine reset)");
    return;
  }

  // stage 2: a REAL STOP (BusRelease.h). Pulse SCL only while SDA reads
  // low (a slave stuck mid-byte); with SDA high, pulses would clock phantom
  // bits into every receiver. The old code pulled SDA low with SCL high here,
  // which is a START, then a STOP: it cut frames in every module.
  // (Pins 18=SDA / 19=SCL run through the level shifter; open-drain only.)
  {
    struct TeensyPins {
      void scl(bool h) { digitalWrite(19, h ? HIGH : LOW); }
      void sda(bool h) { digitalWrite(18, h ? HIGH : LOW); }
      // Poll: an armed capture stops 2 ms after stage 2 began (a byte compare otherwise)
      void wait_us(uint32_t us) { delayMicroseconds(us); BusCap::Poll(); }
      bool read_sda() { return digitalRead(18); }
      bool read_scl() { return digitalRead(19); }   // valid: mux 5|SION
    } pins;
    // Latch both outputs HIGH (released) BEFORE pinMode makes them outputs:
    // the latch powers up 0, and digitalWrite on a non-output pin only sets
    // the pull, so pinMode alone would pull SDA low with SCL high = START.
    // Same order as Wire's force_clock() (WireIMXRT.cpp).
    BusCap::Trigger(BusCap::kCauseRecover);   // the RECOVER record: clocks and STOP on the wire
    GPIO6_DR_SET = CORE_PIN18_BITMASK | CORE_PIN19_BITMASK;
    pinMode(18, OUTPUT_OPENDRAIN);
    pinMode(19, OUTPUT_OPENDRAIN);
    const BusRelease::ClearResult cr = BusRelease::ClearToStop(pins);
    ev.pulses = cr.clocks;
    ev.stop_ok = cr.stop ? 1 : 0;
    if (cr.stop) last_stop_us = micros() | 1;   // the post-STOP gap covers it too
    BusCap::Poll();
  }

  // stage 3: hand the pads back to LPI2C and rebuild both engines
  Wire.begin();
  Wire.setClock(100000);
  slave_reconfig(card_serving, card_addr7);
  in_card_txn = false;
  card_tx_open = false;
  Bus200eFeedEvent(BUS200E_EV_OVF);  // poison anything half-parsed
  bbf_since_ms = 0;
  ev.s3_scl = pad_scl();
  ev.s3_sda = pad_sda();
  if (!(LPI2C1_MSR & LPI2C_MSR_BBF)) {
    ev.end = 3;
    stats.bus_recovered++;
    Serial.println("PresetBus: recovered (SCL pulse + STOP)");
  } else {
    Serial.println("PresetBus: still stuck after recovery (hardware?)");
  }
}

static inline void bus_stuck_check() {
  if (!(LPI2C1_MSR & LPI2C_MSR_BBF)) {
    bbf_since_ms = 0;
    alf_limbo = false;
    if (etx_stats.alf_ms) {  // first idle read after an ALF return
      const uint32_t d = millis() - etx_stats.alf_ms;
      etx_stats.alf_clear_last = d;
      if (d > etx_stats.alf_clear_max) etx_stats.alf_clear_max = d;
      etx_stats.alf_ms = 0;
    }
    return;
  }
  const uint32_t now = millis();
  if (!bbf_since_ms) {
    bbf_since_ms = now;
    return;
  }
  if (now - bbf_since_ms < (alf_limbo ? 50u : 3000u)) return;
  // "Stuck" must mean NO activity of any kind, or we'd fire mid-transfer:
  // - GC frames drain through the ring (last_rx_ms)
  // - card-serving traffic hits only the ISR (isr_count), never the ring
  // - a WPM<->third-party 0x50 transfer is invisible to our slave, but the
  //   GC command that opened it is parsed: honor the card-transfer holdoff
  static uint32_t seen_isr = 0;
  const uint32_t isr_now = stats.isr_count;
  const bool slave_active = (isr_now != seen_isr);
  seen_isr = isr_now;
  const uint32_t xfer = Bus200eLastTransferMs();
  // Post-ALF limbo (the winner is a general-call frame our slave is still
  // inside, see etx): the 3 s RX holdoff would only re-arm on the
  // collision's own frame, so it is skipped. The first pass sees the
  // collision's ISR traffic, the next (50 ms on) recovers.
  // The 5 s transfer holdoff stays even in limbo: a stalled winner is never
  // parsed, so it cannot arm it, but a manager's BACKUP/RESTORE command that
  // won can -- and its 0x50 transfer is invisible to our slave.
  if (slave_active || (!alf_limbo && now - last_rx_ms < 3000)
      || (xfer && now - xfer < 5000)) {
    bbf_since_ms = now;  // busy, not stuck
    return;
  }
  bus_stuck_recover();
}

// ---- bus MIDI public API ----------------------------------------------------

void QueueMidiTx(uint8_t type, uint8_t channel, uint8_t d1, uint8_t d2) {
  if (!enabled) return;
  // channel 1-4 -> 200e bus lines A(0x8) B(0x4) C(0x2) D(0x1), else all
  uint8_t status;
  if (type >= 0xF8) {
    status = type;
    d1 = d2 = 0;
  } else {
    const uint8_t mask = (channel >= 1 && channel <= 4)
                             ? uint8_t(0x8 >> (channel - 1)) : uint8_t(0xF);
    status = (type & 0xF0) | mask;
  }
  // pushes come from both the app ISR and loop: mask IRQs around the ring.
  // (Unconditional re-enable is fine — ISRs run with PRIMASK clear, and the
  // loop never calls this with interrupts already masked.) The ring folds
  // continuous controllers into a pending one of the same stream; see
  // MidiTxRing.h for why, and test_miditxring.cpp for the proof.
  __disable_irq();
  midi_tx.push(status, d1, d2);
  stats.midi_tx_drop = midi_tx.dropped;
  stats.midi_tx_merged = midi_tx.merged;
  stats.midi_tx_hw = midi_tx.high_water;
  __enable_irq();
}

bool ReadMidiRx(uint8_t &status, uint8_t &d1, uint8_t &d2) {
  if (midi_rx_r == midi_rx_w) return false;
  const uint32_t v = midi_rx_q[midi_rx_r & (kMidiRing - 1)];
  midi_rx_r = midi_rx_r + 1;
  status = v & 0xFF;
  d1 = (v >> 8) & 0xFF;
  d2 = (v >> 16) & 0xFF;
  return true;
}

// master queued MIDI frames onto the bus; quiet-gated like the QUERY reply
FLASHMEM static void pump_midi_tx() {
  uint8_t sent = 0;
  uint32_t v = 0;
  for (;;) {
    // Clock first. Every frame ahead of a tick costs about a millisecond of
    // quiet-gated bus, so a burst of notes or controllers queued before it
    // arrives delays the tick by that many milliseconds -- and a tick's
    // whole value is when it lands. IRQ-masked because QueueMidiTx runs in
    // ISR context and its coalescing writes into the same ring body; the
    // unconditional re-enable is fine here for the reason QueueMidiTx
    // gives, this is loop context.
    __disable_irq();
    midi_tx.promote_realtime();
    __enable_irq();

    if (!midi_tx.peek(v) || sent >= 4) return;
    if (midi_pause.Active(millis())) return;   // after an ALF (BusRelease.h)
    if (!tx_gate_open()) return;

    // [08][00][22][0F][status|mask][00][d1][d2][00] -- 2WIRELESS long format
    uint8_t f[9] = { 0x08, 0x00, 0x22, 0x0F,
                     uint8_t(v & 0xFF), 0x00,
                     uint8_t((v >> 8) & 0xFF), uint8_t((v >> 16) & 0xFF),
                     0x00 };

    Wire.beginTransmission(0);
    Wire.write(f, sizeof(f));
    const uint8_t err = etx(f, sizeof(f));
    if (err == 0) {
      Bus200eSuppressFrame(f, sizeof(f));
      // drain our own self-echo now: tx_gate_open() refuses to send again
      // (or SaveSlot/RecallSlot's caller-side use of this same pending-op
      // pattern would risk the same stale-suppression race pump_broadcast()
      // hit) while the ring holds unconsumed bytes.
      drain_ring();
    }

    if (err == 0) {
      midi_tx.pop();
      midi_tx_fails = 0;
      stats.midi_tx++;
      ++sent;
    } else {
      // arbitration loss etc: retry next Task() pass; give up eventually
      if (++midi_tx_fails >= 100) {
        midi_tx.pop();
        midi_tx_fails = 0;
        stats.midi_tx_drop = ++midi_tx.dropped;
      }
      return;
    }
  }
}

// The pause after an ALF, bus MIDI only (BusRelease.h). Loop context.
FLASHMEM void SetMidiPauseMs(uint32_t ms) {
  midi_pause_ms = BusRelease::AlfPauseMsForIdx(BusRelease::AlfPauseIdxForMs(ms));
}
uint32_t MidiPauseMs() { return midi_pause_ms; }

// ---- QUERY reply (we briefly master the bus) -------------------------------
static uint8_t query_tries = 0;

FLASHMEM static void try_query_reply() {
  if (!tx_gate_open()) return;

  // [04][22][ourAddr][1C][FF] — module identity ACK, byte-for-byte the shape
  // a real 251e (0x5C) and the module at 0x28 were captured answering with
  // at the bench. This used to be an 11-byte [0A][22][addr][13]["30.6   "]
  // frame of our own invention: no module on a real bus speaks that, so a
  // preset manager had no reason to recognize us. See PresetBus200e.h.
  uint8_t f[5] = { 0x04, 0x22, Bus200eModuleAddress(), 0x1C, 0xFF };

  Wire.beginTransmission(0);  // general call
  Wire.write(f, sizeof(f));
  const uint8_t err = etx(f, sizeof(f));
  if (err == 0) {
    Bus200eSuppressFrame(f, sizeof(f));
    drain_ring();  // consume our own self-echo while suppression is fresh
  }

  if (err == 0) {
    Bus200eClearQueryPending();
    query_tries = 0;
    stats.query_replies++;
    if (verbose) Serial.println("PresetBus: QUERY reply sent");
  } else {
    stats.query_retries++;
    if (++query_tries >= 5) {  // give up; the manager will re-poll
      Bus200eClearQueryPending();
      query_tries = 0;
      if (verbose) Serial.printf("PresetBus: QUERY reply failed (%d)\n", err);
    }
  }
}

// ---- public API ------------------------------------------------------------

// Called from setup() right after Wire.begin(), BEFORE the slow part of boot
// (SD probe, splash, app init: ~6 s on this module). A module's bootloader
// checks for its firmware card once, within a fraction of a second of power-up,
// so the card has to be answering almost immediately. Needs only LittleFS and
// the I2C pads; everything else in Init() still runs later and leaves a card
// that is already being served alone.
void NoteBoot(uint8_t slot) { if (slot < 4) boot_ms[slot] = millis(); }

FLASHMEM void FwCardEarlyServe() {
  // No I2C_Expansion test: it is only known after Pinout_Detect() (~2 s later) and
  // is true on every ORN8 board this firmware targets. Init() still checks it.
  fw_init_ms = millis();
  if (!PhzConfig::EarlyMount()) return;
  if (!(PhzConfig::myfs.exists(kFwArmFile) && PhzConfig::myfs.exists(kFwCardFile))) return;
  Bus200eInit(&kOps);
  Bus200eMasterInit(&kMasterOps);
  LPI2C1_SCR = LPI2C_SCR_RST;
  LPI2C1_SCR = 0;
  LPI2C1_SCFGR2 = LPI2C_SCFGR2_FILTSDA(2) | LPI2C_SCFGR2_FILTSCL(2)
                | LPI2C_SCFGR2_DATAVD(3) | LPI2C_SCFGR2_CLKHOLD(2);
  attachInterruptVector(IRQ_LPI2C1, lpi2c1_slave_isr);
  NVIC_SET_PRIORITY(IRQ_LPI2C1, 144);
  NVIC_ENABLE_IRQ(IRQ_LPI2C1);
  slave_reconfig(false);
  enabled = true;
  fw_mode = true;
  const int r = card_serve_enable_at(true, 0);
  fw_served_ms = millis();
  if (r != 0) {
    fw_mode = false;
    Serial.printf("PresetBus: early firmware card not served (%d)\n", r);
    return;
  }
  fw_early = true;
  Serial.printf("PresetBus: FIRMWARE CARD served EARLY (Init +%lu ms, serving +%lu ms)\n",
                (unsigned long)fw_init_ms, (unsigned long)fw_served_ms);
}

FLASHMEM void Init() {
  if (!I2C_Expansion) return;  // no I2C header on this hardware

  Bus200eInit(&kOps);
  Bus200eMasterInit(&kMasterOps);

  // persisted module address (GLOBALS.CFG must be the loaded map here)
  uint64_t addr = 0;
  if (PhzConfig::getValue(kAddrKey, addr) && addr > 0 && addr < 0x78)
    Bus200eSetModuleAddress((uint8_t)addr);

  // LPI2C1 slave engine, alongside the (polled) stock Wire master.
  // Wire.begin() has already gated the peripheral clock and set the pads.
  // GCEN (set in slave_reconfig): match the general call (0x00) — the bit
  // neither Wire nor teensy4_i2c ever sets, the whole reason this block
  // exists. RXSTALL lets the peripheral clock-stretch if we fall behind.
  // Skipped when FwCardEarlyServe() already brought the engine up and is
  // answering 0x50: resetting it here would drop the card mid-load.
  if (!fw_early) {
    LPI2C1_SCR = LPI2C_SCR_RST;
    LPI2C1_SCR = 0;
    LPI2C1_SCFGR2 = LPI2C_SCFGR2_FILTSDA(2) | LPI2C_SCFGR2_FILTSCL(2)
                  | LPI2C_SCFGR2_DATAVD(3) | LPI2C_SCFGR2_CLKHOLD(2);
    attachInterruptVector(IRQ_LPI2C1, lpi2c1_slave_isr);
    NVIC_SET_PRIORITY(IRQ_LPI2C1, 144);  // below CORE (80) and UI (128)
    NVIC_ENABLE_IRQ(IRQ_LPI2C1);
    slave_reconfig(false);  // GC-only; card serving is opt-in per boot
  }

  enabled = true;
  Serial.printf("PresetBus: slave listening on general call (module addr %02X)\n",
                Bus200eModuleAddress());

  // Firmware-card mode: answer 0x50 NOW, before anything slow in boot, because a
  // module's bootloader looks for its card once, at power-up.
  if (!fw_early && PhzConfig::myfs.exists(kFwArmFile) && PhzConfig::myfs.exists(kFwCardFile)) {
    fw_mode = true;
    fw_init_ms = millis();
    const int r = card_serve_enable_at(true, 0);
    fw_served_ms = millis();
    if (r != 0) {
      fw_mode = false;
      Serial.printf("PresetBus: firmware card not served (%d)\n", r);
    } else {
      Serial.printf("PresetBus: FIRMWARE CARD served at boot (+%lu ms)\n", (unsigned long)millis());
    }
  }
}

// Master-TX gate shared by every pump: quiet bus AND no card transfer in
// progress, ours or anyone's.
//
// A card transfer is one module mastering chunk after chunk (a 259e: 45
// writes of 22 bytes; a 251e: 63120 bytes over 7 s), and between chunks the
// bus is idle -- BBF clear, nothing in our ring -- for longer than this gate
// used to need. So the 5 s WPM presence probe fired between two chunks of a
// 259e BACKUP into our card, arbitrated the module's next START off the
// bus (0x50 beats 0x51 by the last address bit), and the bank arrived 33
// bytes short: 957 of 990, one chunk gone and another cut off, on a read
// the app then showed as good (bench 2026-09-02, ~6% of 259e reads by the
// probe's duty cycle; a 251e read is exposed for its whole 7 s). Three
// holds close it:
//   - our own master job, from its command until DONE (the FSM never
//     transmits in those states, so it cannot gate itself out);
//   - any byte through our served card within the last CARD_QUIET_MS,
//     either direction -- a module backing itself up into us on a WPM-less
//     bus is the same traffic without a job of ours around it;
//   - a manager's BACKUP/RESTORE command seen on the general call: the
//     transfer itself runs at 0x50, invisible to our slave, so for
//     FOREIGN_XFER_WINDOW_MS after the command any bus activity at all
//     (BBF, sampled every Task() pass) is taken as that transfer still
//     running, on top of the flat 1.5 s that covered its done-detect.
//     A WPM in card mode swallows every byte on the bus as FRAM data, so
//     a TX inside the window corrupts the user's backup, not just a chunk.
#define CARD_QUIET_MS          500
#define FOREIGN_XFER_WINDOW_MS 15000   // matches the master's HARD_CAP
#define FOREIGN_XFER_GAP_MS    20
static uint32_t last_bbf_ms = 0;

FLASHMEM static bool tx_gate_open() {
  if (uint8_t(ring_w - ring_r) != 0) return false;
  const uint32_t now = millis();
  if (now - last_rx_ms < 2) return false;
  const Bus200eMasterState ms = Bus200eMasterGetState();
  if (ms == BUS200E_MASTER_WAIT_ACTIVITY || ms == BUS200E_MASTER_TRANSFERRING)
    return false;
  if (card_last_ms && now - card_last_ms < CARD_QUIET_MS) return false;
  const uint32_t t = Bus200eLastTransferMs();
  if (t && now - t < 1500) return false;
  if (t && now - t < FOREIGN_XFER_WINDOW_MS && last_bbf_ms
      && now - last_bbf_ms < FOREIGN_XFER_GAP_MS)
    return false;
  if (LPI2C1_MSR & LPI2C_MSR_BBF) return false;
  if (backoff.Active(now)) return false;
  if (!BusRelease::GapOk(micros(), last_stop_us)) return false;
  return true;
}

bool BusQuiet() { return tx_gate_open(); }

// 1 = long/PRIMO framing seen most, 2 = short/V2, 0 = no frame parsed yet.
uint8_t BusDialect() {
  const Bus200eStats *d = Bus200eGetStats();
  if (!d->frames_long && !d->frames_short) return 0;
  return d->frames_long >= d->frames_short ? 1 : 2;
}

uint8_t LastVersionAddr() { return last_version_addr; }
uint16_t FwVersionFrames() { return fw_version_frames; }

static constexpr uint8_t kPollDone[] = { 0x04, 0x00, 0x22, 0x14, 0xFF };
FLASHMEM int SendPollDone() { return SendRawFrame(kPollDone, sizeof(kPollDone)); }

// "Remote enable" (0x16, general call), what the WPM sent right after 0x14 about
// 2 s after case power-up. Only the X+Y panel chord sends it (XyChord.h): it
// makes modules restore their saved preset, so it is a deliberate manual action
// and never part of the boot poll.
static constexpr uint8_t kRemoteEnable[] = { 0x04, 0x00, 0x22, 0x16, 0xFF };
FLASHMEM int SendRemoteEnable() { return SendRawFrame(kRemoteEnable, sizeof(kRemoteEnable)); }

// "Remote disable" (0x17, general call): the X+Y chord's second press. Bench
// 2026-12-05: every module obeys it except the 272e (ignores it for now).
static constexpr uint8_t kRemoteDisable[] = { 0x04, 0x00, 0x22, 0x17, 0xFF };
FLASHMEM int SendRemoteDisable() { return SendRawFrame(kRemoteDisable, sizeof(kRemoteDisable)); }

// True while a master BACKUP/RESTORE/QUERY job owns the bus, or a console '='
// 259e/251e read (the MOD_XFER client) has a job in flight.
FLASHMEM bool MasterBusyForChord() {
  const Bus200eMasterState ms = Bus200eMasterGetState();
  if (ms == BUS200E_MASTER_FINDING_CARD || ms == BUS200E_MASTER_SENDING ||
      ms == BUS200E_MASTER_WAIT_ACTIVITY || ms == BUS200E_MASTER_TRANSFERRING) return true;
  const Bus200eQueryState qs = Bus200eMasterQueryGetState();
  if (qs == BUS200E_QUERY_SENDING || qs == BUS200E_QUERY_WAITING) return true;
  return CalRoutinePorts::Cal259JobActive();
}

static uint32_t loop_rate_hz = 0;

// ---- boot-time POLL_DONE (WPM-less case) ----
// A 272e only acts on bus RECALL/SAVE/BACKUP after a "polling complete"
// (0x14) frame since its own boot: Remote-enable (0x16) only lights its
// LED, and its Remote button cannot open the gate before one 0x14 has
// arrived (seen on the bench 2026-10-18: 5 RECALLs received by a 272e whose
// gate was closed, all dropped). The WPM
// sends 04 00 22 14 FF ~2 s after ITS boot (POLL ON START). With no WPM in
// the case nothing sends it, so do it once here. Skipped whenever a WPM is
// present: it polls for itself and a second poll would only be noise.
// 0x14 only, not the WPM's follow-up 0x16: remote-enable could switch on
// modules whose remote the user turned off at the panel.
#define BOOT_POLL_AFTER_MS  8000   // after the first WPM probe (5 s) has had a say
#define BOOT_POLL_RETRY_MS  250
#define BOOT_POLL_MAX_TRIES 40     // ~10 s of waiting for a quiet bus, then give up
FLASHMEM static void pump_boot_poll() {
  static bool done = false;
  static uint8_t tries = 0;
  static uint32_t last_try_ms = 0;
  if (done || millis() < BOOT_POLL_AFTER_MS) return;
  if (fw_mode) return;            // the module may be loading firmware; poll after it is done
  if (wpm_present) { done = true; return; }
  if (last_try_ms && millis() - last_try_ms < BOOT_POLL_RETRY_MS) return;
  last_try_ms = millis() ? millis() : 1;
  const int err = SendPollDone();
  if (err == 0) {
    done = true;
    if (verbose) Serial.println("PresetBus: sent boot POLL_DONE (no WPM)");
  } else if (++tries >= BOOT_POLL_MAX_TRIES) {
    done = true;
    if (verbose) Serial.println("PresetBus: boot POLL_DONE gave up");
  }
}

void Task() {
  BusCap::Service();   // nothing unless a capture is armed
  if (!enabled) return;
  Bus200eSetNow(millis());

  // rolling main-loop rate (the number behind "feels sluggish")
  static uint32_t rate_t0 = 0, rate_l0 = 0;
  if (millis() - rate_t0 >= 500) {
    loop_rate_hz = (loop_counter - rate_l0) * 1000 / (millis() - rate_t0);
    rate_t0 = millis();
    rate_l0 = loop_counter;
  }

  drain_ring();
  if (LPI2C1_MSR & LPI2C_MSR_BBF) last_bbf_ms = millis() ? millis() : 1;
  card_task();   // before the pumps: tx_gate_open() reads what it stamps

  if (Bus200eQueryPending()) try_query_reply();
  Bus200eTask();   // card-transfer job engine (self-clears with null hooks)
  Bus200eMasterTask();  // foreign-module BACKUP/RESTORE orchestration (new)
  Bus200eMasterQueryTask();  // foreign-module QUERY orchestration (new).
  report_query();            // Runs AFTER drain_ring() above, so a reply that
                             // arrived this pass is already captured and the
                             // result prints on the same tick it lands.
  pump_broadcast();
  pump_midi_tx();
  probe_wpm();
  fw_card_task();
  pump_boot_poll();
  bus_stuck_check();
}

bool Enabled() { return enabled; }
bool RemoteEnabled() { return Bus200eRemoteEnabled(); }

FLASHMEM void SetModuleAddress(uint8_t a) {
  Bus200eSetModuleAddress(a);
  // persist into GLOBALS.CFG (caller ensures the default map is loaded,
  // or accepts that the key rides along in the current map)
  PhzConfig::setValue(kAddrKey, Bus200eModuleAddress());
}

// live-edit path (Settings UI): takes effect on the bus immediately,
// caller persists later via SetModuleAddress under the right config map
FLASHMEM void SetModuleAddressRuntime(uint8_t a) {
  Bus200eSetModuleAddress(a);
}
uint8_t ModuleAddress() { return Bus200eModuleAddress(); }
const Stats &GetStats() { return stats; }
void SetVerbose(bool on) { verbose = on; }
bool Verbose() { return verbose; }

// One line on what the last BACKUP wrote, by card address. The coverage is
// live (a later write into the card moves it); bytes= on the master line is
// the frozen one.
// BusDebug::Read(): counters plus one read of each pad. Loop context.
FLASHMEM void DebugSnapshot(BusDebug::Snapshot *s) {
  const EtxStats &e = etx_stats;
  s->etx_ok = e.ok;
  s->etx_nack = e.nack;
  s->etx_alf = e.alf;
  s->etx_tmo = e.tmo;
  s->etx_fef = e.fef;
  s->etx_other = e.other;
  s->fef_stale = e.fef_stale;
  s->bus_stuck = stats.bus_stuck;
  s->bus_recovered = stats.bus_recovered;
  uint16_t c[2] = {0, 0};
  uint8_t b[2] = {12, 12};
  const bool ok_sda = pad_adc_read(0, &c[0], &b[0]);
  const bool ok_scl = pad_adc_read(1, &c[1], &b[1]);
  s->pads_ok = ok_sda && ok_scl;
  s->sda_mv = ok_sda ? BusCap::CodeToMv(c[0], b[0]) : 0;
  s->scl_mv = ok_scl ? BusCap::CodeToMv(c[1], b[1]) : 0;
  s->sda = ok_sda ? BusCap::PadBit(c[0], b[0]) : 1;
  s->scl = ok_scl ? BusCap::PadBit(c[1], b[1]) : 1;
}

#ifdef BUSCAP_CONSOLE
// Console ~p: one-shot pad read, both lines: raw code, mV, 0/1. While a
// capture runs the values are its newest samples (src=cap), else a conversion.
FLASHMEM void DebugPads() {
  for (uint8_t line = 0; line < 2; ++line) {
    uint16_t c = 0;
    uint8_t bits = 0;
    const bool ok = pad_adc_read(line, &c, &bits);
    if (ok) {
      Serial.printf("BUSCAP,PAD,%s,code=%u,bits=%u,mv=%u,level=%u,src=%s\n", line ? "SCL" : "SDA", c, bits,
                    BusCap::CodeToMv(c, bits), BusCap::PadBit(c, bits), BusCap::Running() ? "cap" : "adc");
    } else {
      Serial.printf("BUSCAP,PAD,%s,ERR,no reading (tmo=%lu)\n", line ? "SCL" : "SDA",
                    (unsigned long)pad_adc_timeouts);
    }
  }
}
#endif

FLASHMEM static void print_capture_line() {
  const BusCardCoverage c = *BusCardGetCoverage();
  Serial.printf("capture: verdict=%s contig=%lu extent=%lu wire=%lu data=%lu bursts=%lu rewrites=%lu beyond=%lu",
                BusCardCaptureVerdictText(BusCardCaptureJudge(&c)),
                (unsigned long)c.contig, (unsigned long)c.extent,
                (unsigned long)Bus200eMasterActivityBytes(),
                (unsigned long)c.data_bytes, (unsigned long)c.bursts,
                (unsigned long)c.rewrites, (unsigned long)c.beyond);
  if (c.first_hole != BUSCARD_NO_HOLE) Serial.printf(" first_hole=%04lX", (unsigned long)c.first_hole);
  Serial.println();
}

FLASHMEM void DebugDump() {
  Serial.println("--- PresetBus ---");
  Serial.printf("fwcard: armed=%d serving=%d used=%lu size=%lu ptr_bytes=%u\n", (int)FwCardArmed(), (int)fw_mode,
                (unsigned long)fw_used, (unsigned long)fw_size, fw_addr_bytes);
  Serial.printf("boot timeline ms: setup entered %lu, after Wire.begin %lu, after early card %lu, after Serial.begin %lu\n", (unsigned long)boot_ms[0], (unsigned long)boot_ms[1], (unsigned long)boot_ms[2], (unsigned long)boot_ms[3]);
  Serial.printf("fwcard timing: Init at +%lu ms, serving from +%lu ms, first module read at +%lu ms\n", (unsigned long)fw_init_ms, (unsigned long)fw_served_ms, (unsigned long)fw_first_read_ms);
  // CORE ISR liveness: two tick samples 5ms apart (16.67kHz => ~83 delta)
  {
    Serial.printf("loop rate ~%lu Hz\n", (unsigned long)loop_rate_hz);
    const uint32_t t0 = OC::CORE::ticks;
    delay(5);
    Serial.printf("core_ticks=%lu delta5ms=%lu display_en=%d app_isr=%d app_loop=%d\n",
                  OC::CORE::ticks, OC::CORE::ticks - t0,
                  OC::CORE::display_update_enabled, OC::CORE::app_isr_enabled,
                  OC::CORE::app_loop_enabled);
  }
  Serial.printf("enabled=%d remote=%d module_addr=%02X verbose=%d\n",
                enabled, Bus200eRemoteEnabled(), Bus200eModuleAddress(), verbose);
  {
    const Bus200eStats *d = Bus200eGetStats();
    const char *dialect = (d->frames_long || d->frames_short)
        ? (d->frames_long >= d->frames_short ? "v1/long" : "v2/short")
        : "unknown";
    Serial.printf("wpm=%s owner_0x50=%s dialect=%s (long=%lu short=%lu) probes=%lu\n",
                  wpm_present ? "present" : "absent",
                  wpm_present ? "WPM"
                  : (card_serving && card_addr7 == BUS200E_CARD_BASE) ? "US(card)"
                  : "none",
                  dialect, d->frames_long, d->frames_short, wpm_probes);
    if (card_serving || BusCardAttached()) {
      const BusCardStats *cs = BusCardGetStats();
      Serial.printf("card: serving=%d addr=%02X dirty=%d ptr=%04lX w_txn=%lu r_txn=%lu wr=%lu rd=%lu gap=%luus\n",
                    (int)card_serving, card_addr7, BusCardDirty(),
                    (unsigned long)BusCardPointer(),
                    cs->txns_write, cs->txns_read,
                    cs->bytes_written, cs->bytes_read,
                    (unsigned long)card_gap_max_us);
    }
    Serial.printf("bcast: tx=%lu drop=%lu queued=%u\n",
                  bcast_tx, bcast_drop, bcast_q.size());
  }
  Serial.printf("isr=%lu starts=%lu stops=%lu bytes=%lu ring_ovf=%lu rsf_glitches=%lu\n",
                stats.isr_count, stats.starts, stats.stops, stats.bytes,
                stats.ring_ovf, stats.rsf_glitches);
  Serial.printf("diag: core middle hook +%lu ms, late hook +%lu ms\n", (unsigned long)::boot_ms_middle_hook, (unsigned long)::boot_ms_late_hook);
  Serial.printf("diag: first slave isr at +%lu ms; addresses seen (sasr@ms):", (unsigned long)diag_first_isr_ms);
  for (uint8_t i = 0; i < 8 && i < diag_addr_n; ++i) {
    const uint8_t k = (diag_addr_n > 8) ? (uint8_t)((diag_addr_n + i) & 7) : i;
    Serial.printf(" %02X@%lu", diag_addr[k], (unsigned long)diag_addr_ms[k]);
  }
  Serial.println();
  Serial.printf("hw: ring=%lu/%u midi_rx=%lu/%u midi_tx=%lu/%u | stuck=%lu recovered=%lu\n",
                stats.ring_hw, kRingSize, stats.midi_rx_hw, kMidiRingRx,
                stats.midi_tx_hw, kMidiRingTx, stats.bus_stuck,
                stats.bus_recovered);
  {
    uint16_t c_scl = 0, c_sda = 0;
    uint8_t b_scl = 12, b_sda = 12;
    const bool ok_scl = pad_adc_read(1, &c_scl, &b_scl);
    const bool ok_sda = pad_adc_read(0, &c_sda, &b_sda);
    Serial.printf("pads now: scl/sda=%u/%u (%u/%u mV, adc code %u/%u, %u-bit%s) msr=%08lX tmo=%lu (idle bus should read 1/1, about 3300 mV)\n",
                  ok_scl ? BusCap::PadBit(c_scl, b_scl) : 1, ok_sda ? BusCap::PadBit(c_sda, b_sda) : 1,
                  BusCap::CodeToMv(c_scl, b_scl), BusCap::CodeToMv(c_sda, b_sda),
                  c_scl, c_sda, b_sda, (ok_scl && ok_sda) ? "" : ", TIMEOUT",
                  (unsigned long)LPI2C1_MSR, (unsigned long)pad_adc_timeouts);
  }
  // The 2026-12-03 bench read 0/0 above on a working idle bus, so print every
  // candidate source raw until one is proven: fast GPIO6 and slow GPIO1 PSR
  // (bits 17 SDA / 16 SCL), the GPR26 routing word, and both pads' mux words
  // (bit 4 = SION, which feeds the pad into PSR while LPI2C owns it).
  Serial.printf("pads raw: gpio6_psr=%08lX gpio1_psr=%08lX gpr26=%08lX mux_sda=%08lX mux_scl=%08lX\n",
                (unsigned long)GPIO6_PSR, (unsigned long)GPIO1_PSR,
                (unsigned long)IOMUXC_GPR_GPR26,
                (unsigned long)IOMUXC_SW_MUX_CTL_PAD_GPIO_AD_B1_01,
                (unsigned long)IOMUXC_SW_MUX_CTL_PAD_GPIO_AD_B1_00);
  Serial.printf("etx: ok=%lu nack=%lu alf_to=%lu fef=%lu other=%lu bbf_at_entry=%lu max_us=%lu fef_stale=%lu\n",
                (unsigned long)etx_stats.ok, (unsigned long)etx_stats.nack,
                (unsigned long)etx_stats.alf_to, (unsigned long)etx_stats.fef,
                (unsigned long)etx_stats.other, (unsigned long)etx_stats.bbf_at_entry,
                (unsigned long)etx_stats.max_us, (unsigned long)etx_stats.fef_stale);
  Serial.printf("alf: alf=%lu tmo=%lu last msr=%08lX ssr=%08lX clear_ms last=%lu max=%lu pending=%u\n",
                (unsigned long)etx_stats.alf, (unsigned long)etx_stats.tmo,
                (unsigned long)etx_stats.alf_msr, (unsigned long)etx_stats.alf_ssr,
                (unsigned long)etx_stats.alf_clear_last, (unsigned long)etx_stats.alf_clear_max,
                etx_stats.alf_ms ? 1u : 0u);
  Serial.printf("collide: alf_clean=%lu alf_limbo=%lu backoff_len=%lu\n",
                (unsigned long)alf_clean, (unsigned long)alf_limbo_n,
                (unsigned long)backoff.len);
  Serial.printf("slave now: ssr=%08lX scfgr1=%08lX sier=%08lX nvic=%u\n",
                (unsigned long)LPI2C1_SSR, (unsigned long)LPI2C1_SCFGR1,
                (unsigned long)LPI2C1_SIER, NVIC_IS_ENABLED(IRQ_LPI2C1) ? 1u : 0u);
  for (uint32_t i = (stuck_ev_n > 8 ? stuck_ev_n - 8 : 0); i < stuck_ev_n; ++i) {
    const StuckEv &e = stuck_ev[i & 7];
    Serial.printf("stuckev: t=%lu held_ms=%lu msr=%08lX scl/sda in=%u/%u s1=%u/%u s3=%u/%u end=%u lasttx@%lu [%02X %02X %02X %02X] lastrx@%lu isr=%lu\n",
                  (unsigned long)e.t_ms, (unsigned long)e.held_ms, (unsigned long)e.msr,
                  e.in_scl, e.in_sda, e.s1_scl, e.s1_sda, e.s3_scl, e.s3_sda, e.end,
                  (unsigned long)e.lasttx_ms,
                  e.b[0], e.b[1], e.b[2], e.b[3],
                  (unsigned long)e.lastrx_ms, (unsigned long)e.isr);
    Serial.printf("  slave: ssr=%08lX ssr_s1=%08lX scfgr1=%08lX sier=%08lX nvic=%u ms_since_alf=%lu pulses=%u limbo=%u stop_ok=%u\n",
                  (unsigned long)e.ssr, (unsigned long)e.ssr_s1, (unsigned long)e.scfgr1,
                  (unsigned long)e.sier, e.nvic_en, (unsigned long)e.ms_since_alf, e.pulses, e.limbo, e.stop_ok);
  }
  Serial.printf("midi tx ring: merged=%lu promoted=%lu dropped=%lu\n",
                midi_tx.merged, midi_tx.promoted, midi_tx.dropped);
  const Bus200eStats *ps = Bus200eGetStats();
  Serial.printf("frames=%lu dropped=%lu query_tx=%lu query_retry=%lu\n",
                ps->frames, ps->dropped, stats.query_replies, stats.query_retries);
  Serial.printf("midi: rx=%lu rx_ovf=%lu tx=%lu tx_drop=%lu tx_merged=%lu\n",
                stats.midi_rx, stats.midi_rx_ovf, stats.midi_tx,
                stats.midi_tx_drop, stats.midi_tx_merged);
  Serial.printf("cal replies: drops=%lu\n", stats.cal_reply_drops);
  Serial.printf("engine: last_slot=%d was_save=%d busy=%d\n",
                PresetEngine::LastSlot(), PresetEngine::LastWasSave(),
                PresetEngine::Busy());
  {
    static const char *const mstates[] = {
      "IDLE", "FINDING_CARD", "SENDING", "WAIT_ACTIVITY",
      "TRANSFERRING", "DONE", "FAILED",
    };
    static const char *const merrs[] = {
      "NONE", "BUSY", "BAD_ARGS", "NO_FREE_CARD", "SEND_TIMEOUT", "NO_RESPONSE", "FW_CARD",
    };
    const Bus200eMasterState ms = Bus200eMasterGetState();
    const Bus200eMasterError me = Bus200eMasterLastError();
    // bytes = what can be trusted (a BACKUP: contiguous coverage from 0);
    // acked = the module sent its 0x0A completion frame. It says nothing about
    // the BACKUP frame being received: that frame goes to the general call,
    // and our own slave (GCEN) ACKs it, so a clean send -- and a NO_RESPONSE
    // after one -- does not prove the target heard it.
    Serial.printf("master: state=%s error=%s mod=%02X card_lo=%02X restore=%d bytes=%lu acked=%d\n",
                  ms <= 6 ? mstates[ms] : "?", me <= 6 ? merrs[me] : "?",
                  Bus200eMasterModAddr(), Bus200eMasterCardAddr(),
                  Bus200eMasterIsRestore(),
                  (unsigned long)Bus200eMasterBytesTransferred(),
                  Bus200eMasterAcked());
    if (!Bus200eMasterIsRestore()) print_capture_line();
  }
  {
    static const char *const qstates[] = {
      "IDLE", "SENDING", "WAITING", "DONE", "FAILED",
    };
    static const char *const merrs[] = {
      "NONE", "BUSY", "BAD_ARGS", "NO_FREE_CARD", "SEND_TIMEOUT", "NO_RESPONSE",
    };
    const Bus200eQueryState qs = Bus200eMasterQueryGetState();
    const Bus200eMasterError qe = Bus200eMasterQueryLastError();
    uint8_t v[BUS200E_QUERY_VER_MAX];
    const uint8_t vn = Bus200eMasterQueryVersion(v, sizeof(v));
    Serial.printf("query: state=%s error=%s mod=%02X stray=%lu ver=\"",
                  qs <= 4 ? qstates[qs] : "?", qe <= 5 ? merrs[qe] : "?",
                  Bus200eMasterQueryModAddr(),
                  (unsigned long)Bus200eMasterQueryStrayReplies());
    for (uint8_t i = 0; i < vn; ++i)
      Serial.printf("%c", (v[i] >= 0x20 && v[i] < 0x7F) ? (char)v[i] : '.');
    Serial.println("\"");
  }
  static const char *const opnames[] = {
    "none", "RECALL", "SAVE", "REMOTE_EN", "REMOTE_DIS", "POLL_DONE",
    "QUERY", "BACKUP", "RESTORE", "MIDI", "CLOCK", "UNKNOWN", "DROPPED",
    "QRY_REPLY", "XFER_DONE", "LOAD_ACK", "CAL_REPLY",
  };
  const uint32_t total = Bus200eLogTotal();
  Serial.printf("decoded commands (%lu total, newest first):\n", total);
  Bus200eCmd c;
  for (uint32_t i = 0; i < 10 && Bus200eLogRead(i, &c); ++i) {
    Serial.printf("  %-10s arg=%u mod=%02X card=%02X off=%04X\n",
                  c.op <= BUS200E_OP_CAL_REPLY ? opnames[c.op] : "?",
                  c.arg, c.mod_addr,
                  c.card_lo, c.mem_off);
  }
}

FLASHMEM void DumpCard() {
  if (!card_serving || !card_image) {
    Serial.println("PresetBus: no card image (not serving)");
    return;
  }
  // Bus200eMasterBytesTransferred() -- NOT BusCardGetStats()->bytes_written
  // -- is the extent of the last completed master job specifically:
  // bytes_written/bytes_read are lifetime-cumulative counters across every
  // transaction the card slave has ever served (see PresetBusCard.h), so
  // capturing the same module twice back to back would otherwise double the
  // reported length on the second dump even though the image content is
  // byte-identical (990 real bytes, then 990 more of misleadingly-included
  // 0xFF filler).
  //
  // For a BACKUP that count is the contiguous coverage (PresetBusCard.h): a
  // holed capture would stop at the hole, so the dump runs to the extent the
  // module wrote instead and the capture line after it says HOLED -- the bytes
  // past first_hole are shown, not vouched for.
  uint32_t n = Bus200eMasterBytesTransferred();
  const bool backup = !Bus200eMasterIsRestore();
  if (backup && BusCardGetCoverage()->extent > n) n = BusCardGetCoverage()->extent;
  if (n == 0) {
    Serial.println("PresetBus: no completed master transfer yet (0 bytes)");
    if (backup) print_capture_line();
    return;
  }
  Serial.printf("PresetBus: card image dump, %lu bytes (last master transfer)\n",
                (unsigned long)n);
  // One write per line, not one printf per byte: a 251e bank is 63,120
  // bytes, and 63,120 printf calls held a single loop pass for a large part
  // of the ~150 ms loop_max seen on the bench. Output is byte-identical.
  char line[BUSCARD_DUMP_LINE_MAX];
  const uint32_t end = n < BUSCARD_SIZE ? n : BUSCARD_SIZE;
  for (uint32_t off = 0; off < end; off += 16) {
    const uint32_t k = (end - off < 16) ? end - off : 16;
    Serial.write(line, BusCardFormatDumpLine(line, off, card_image + off, k));
  }
  if (backup) print_capture_line();
}

}  // namespace PresetBus
}  // namespace OC

#endif  // ARDUINO_TEENSY41 && PRESET_BUS
