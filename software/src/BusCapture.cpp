// 200e bus capture, hardware layer. See BusCapture.h and BusCapCore.h.
//
// Chain (all of it idle on the Xeno until armed; OC_ADC.cpp's built-in ADC
// path, which uses the same blocks, never runs here because the CV inputs go
// through FlexIO2):
//
//   QTimer4 channel 0   counts the bus clock, OFLAG toggles every COMP1+1
//                       ticks (channel 3 is the CV ADC's trigger: not touched,
//                       and TMR4_ENBL, which both share, is never written)
//   XBAR1               QTIMER4_TIMER0 -> ADC_ETC_TRIG00
//   ADC_ETC             trigger 0 in SYNC_MODE starts trigger 0 (ADC1, channel
//                       6 = SDA, pin 18) and trigger 4 (ADC2, channel 5 = SCL,
//                       pin 19) on the same edge; one conversion each
//   ADC1 / ADC2         10 bit, hardware trigger, bus clock / 4, no averaging.
//                       ADC1 samples for 3 ADC clocks, ADC2 for 5, so ADC1's
//                       result is always in place when ADC2's "done" raises
//   DMA                 the request: one channel, a minor loop of two 32-bit
//                       reads (TRIG0 result, TRIG4 result) into the ring
//
// No interrupt is enabled anywhere in the chain and no pad register is
// written: the ADC input is wired to the pad whatever the mux says.
//
// Hot paths (PollSlow, TriggerSlow, TxStartSlow) are short and never FLASHMEM;
// PollSlow also runs in the core timer ISR. Everything else is main loop or
// console and lives in flash (external linkage: see OC_flashmem.h).
#include "BusCapture.h"

#ifdef BUSCAP_ENABLED

#include <Arduino.h>
#include <DMAChannel.h>
#include <imxrt.h>
#include <new>
#include <stdlib.h>
#include <string.h>

extern "C" void xbar_connect(unsigned int input, unsigned int output);

namespace BusCap {

volatile uint8_t g_phase = kIdle;

namespace hw {

// How ADC1 and ADC2 are started together. true: ADC_ETC SYNC_MODE on trigger
// 0. false: the timer is routed to both trigger inputs (TRIG00 and TRIG10) and
// each trigger runs alone. Unproven until bench gate G2; if a record shows SCL
// stuck at 000 or no samples at all, try the other.
constexpr bool kSyncMode = true;
constexpr uint8_t kDmaTrig = 4;          // the trigger whose "done" requests the DMA (ADC2, the later one)
constexpr uint8_t kChSda = 6, kChScl = 5;
constexpr uint32_t kRingBytes = kRingN * 8;   // two 32-bit result registers per sample
constexpr uint32_t kSentinel = 0xFFFFFFFFu;   // never a result: bits 31-28 of the register read 0
constexpr uint32_t kGate1 = CCM_CCGR1_ADC1(CCM_CCGR_ON) | CCM_CCGR1_ADC2(CCM_CCGR_ON);
constexpr uint32_t kGate2 = CCM_CCGR2_XBAR1(CCM_CCGR_ON);
constexpr uint32_t kGate6 = CCM_CCGR6_QTIMER4(CCM_CCGR_ON);
constexpr uint32_t kTxStaleMs = 2000;         // older than this is outside any record (and the cycle counter may have wrapped)

// The channel exists only while armed: built in place by Acquire(), destroyed
// (which is the only way to give a Teensy DMAChannel back) by Release().
alignas(DMAChannel) uint8_t dma_mem[sizeof(DMAChannel)];
DMAChannel* dma = nullptr;
void* ring_raw = nullptr;
uint32_t* ring = nullptr;                // 32-byte aligned, kRingBytes; held only while armed
uint8_t* slot[kSlots] = {nullptr, nullptr};
Record rec[kSlots];
uint16_t post_exp[kSlots];               // post-trigger samples expected from the elapsed time
Arm arm = kArmOff;
Timing plan;
uint32_t cyc_per_us = 600;

// trigger and stop. PollSlow reads trig_cyc/post_cyc from the ISR: they are
// written before g_phase becomes kPost.
volatile uint32_t trig_cyc = 0, post_cyc = 0, stop_cyc = 0, stop_ms = 0;
uint32_t trig_w = 0, trig_ms = 0, trig_msr = 0;
Cause cause = kCauseNone;

// our last transmit since the ring started
bool tx_valid = false;
uint8_t tx_len = 0;
uint8_t tx_buf[kTxMax];
uint32_t tx_w = 0, tx_cyc = 0, tx_ms = 0;
bool tx_end_valid = false;
uint32_t tx_end_w = 0, tx_end_cyc = 0;

uint32_t etc_err = 0, dma_err = 0;       // passes that found an error flag set, since the ring started

struct Saved {
  uint32_t adc1_cfg, adc1_gc, adc2_cfg, adc2_gc;
  uint32_t etc_ctrl, etc_dma, t0_ctrl, t0_chain, t4_ctrl, t4_chain;
  uint16_t tmr_ctrl, tmr_sctrl, tmr_csctrl, tmr_load, tmr_comp1, tmr_cmpld1, tmr_dma;
  uint8_t xbar_t0, xbar_t4;
  uint32_t ccgr1, ccgr2, ccgr6;   // the clock-gate fields below, as found
} saved;

static inline uint32_t WritePos() {
  return (((uint32_t)dma->TCD->DADDR - (uint32_t)ring) >> 3) & (kRingN - 1);
}

static inline uint32_t CycToSamples(uint32_t cyc) {
  return uint32_t(uint64_t(cyc) * plan.rate_hz / F_CPU_ACTUAL);
}

static uint8_t XbarGet(unsigned out) {
  const uint16_t v = (&XBARA1_SEL0)[out / 2];
  return (out & 1) ? uint8_t(v >> 8) : uint8_t(v);
}

// Pad reads while the capture owns the ADCs: the newest ring sample, as a
// 12-bit code. After the timer stopped it is the last sample taken.
FLASHMEM bool NewestSample(uint8_t line, uint16_t* code) {
  if (!ring) return false;
  uint32_t* p = &ring[2 * ((WritePos() - 1) & (kRingN - 1)) + (line ? 1 : 0)];
  arm_dcache_delete(p, 4);
  const uint32_t v = *p;
  if (v == kSentinel) return false;   // ring only just started
  const uint32_t c = v & FullScale(kCaptureBits);
  *code = uint16_t((c << 2) | (c >> 8));
  return true;
}

FLASHMEM void CheckErrors() {
  const uint32_t e = ADC_ETC_DONE2_ERR_IRQ
                     & (ADC_ETC_DONE2_ERR_IRQ_TRIG_ERR(0) | ADC_ETC_DONE2_ERR_IRQ_TRIG_ERR(4));
  if (e) {
    ADC_ETC_DONE2_ERR_IRQ = e;   // write 1 to clear
    ++etc_err;
  }
  if (DMA_ERR & (1u << dma->channel)) {
    DMA_CERR = dma->channel;
    ++dma_err;
  }
}

// (Re)starts the ring from position 0. Hardware is configured, timer stopped.
FLASHMEM void StartRing() {
  memset(ring, 0xFF, kRingBytes);
  // written through the cache: push it out and drop the lines, or a later
  // eviction would overwrite what the DMA wrote
  arm_dcache_flush_delete(ring, kRingBytes);
  tx_valid = false;
  tx_end_valid = false;
  etc_err = dma_err = 0;

  const int32_t step = int32_t((uintptr_t)&IMXRT_ADC_ETC.TRIG[4].RESULT_1_0
                               - (uintptr_t)&IMXRT_ADC_ETC.TRIG[0].RESULT_1_0);
  dma->disable();
  dma->TCD->SADDR = &IMXRT_ADC_ETC.TRIG[0].RESULT_1_0;   // ADC1 = SDA, then ADC2 = SCL
  dma->TCD->SOFF = int16_t(step);
  dma->TCD->ATTR = DMA_TCD_ATTR_SSIZE(2) | DMA_TCD_ATTR_DSIZE(2);
  dma->TCD->NBYTES_MLNO = DMA_TCD_NBYTES_MLOFFYES_NBYTES(8) | DMA_TCD_NBYTES_SMLOE
                         | DMA_TCD_NBYTES_MLOFFYES_MLOFF(-2 * step);
  dma->TCD->SLAST = -2 * step;
  dma->TCD->DADDR = ring;
  dma->TCD->DOFF = 4;
  dma->TCD->CITER_ELINKNO = kRingN;
  dma->TCD->DLASTSGA = -int32_t(kRingBytes);
  dma->TCD->BITER_ELINKNO = kRingN;
  dma->TCD->CSR = 0;   // no interrupt, never disables itself: a ring
  ADC_ETC_DONE2_ERR_IRQ = ADC_ETC_DONE2_ERR_IRQ_TRIG_ERR(0) | ADC_ETC_DONE2_ERR_IRQ_TRIG_ERR(4);
  ADC_ETC_DMA_CTRL = ADC_ETC_DMA_CTRL_TRIQ_ENABLE(kDmaTrig) | ADC_ETC_DMA_CTRL_TRIQ_REQ(kDmaTrig);
  DMA_CERR = dma->channel;
  dma->enable();

  TMR4_CTRL0 = 0;
  TMR4_SCTRL0 = TMR_SCTRL_OEN | TMR_SCTRL_FORCE;   // OFLAG low: the first edge is a rising one
  TMR4_CNTR0 = 0;
  g_phase = kRunning;
  TMR4_CTRL0 = TMR_CTRL_CM(1) | TMR_CTRL_PCS(8) | TMR_CTRL_LENGTH | TMR_CTRL_OUTMODE(3);
}

FLASHMEM void FreeRing() {
  if (ring_raw) free(ring_raw);
  ring_raw = nullptr;
  ring = nullptr;
}

FLASHMEM void FreeSlots() {
  for (uint8_t s = 0; s < kSlots; ++s) {
    if (slot[s]) free(slot[s]);
    slot[s] = nullptr;
    rec[s].filled = false;
  }
}

// Stops everything and puts every register back as Acquire() found it.
FLASHMEM void Release() {
  g_phase = kIdle;   // first: the ISR's Poll() does nothing from here on
  TMR4_CTRL0 = 0;
  delayMicroseconds(3);   // a conversion in flight and its DMA transfer
  g_newest_sample = nullptr;

  ADC_ETC_DMA_CTRL = saved.etc_dma & 0xFF;
  dma->disable();
  (&DMAMUX_CHCFG0)[dma->channel] = 0;
  DMA_CERR = dma->channel;
  dma->~DMAChannel();   // releases the channel
  dma = nullptr;

  IMXRT_ADC_ETC.TRIG[0].CTRL = saved.t0_ctrl;
  IMXRT_ADC_ETC.TRIG[0].CHAIN_1_0 = saved.t0_chain;
  IMXRT_ADC_ETC.TRIG[4].CTRL = saved.t4_ctrl;
  IMXRT_ADC_ETC.TRIG[4].CHAIN_1_0 = saved.t4_chain;
  ADC_ETC_CTRL = saved.etc_ctrl;   // SOFTRST again if that is how it was found

  xbar_connect(saved.xbar_t0, XBARA1_OUT_ADC_ETC_TRIG00);
  if (!kSyncMode) xbar_connect(saved.xbar_t4, XBARA1_OUT_ADC_ETC_TRIG10);

  TMR4_SCTRL0 = saved.tmr_sctrl;
  TMR4_CSCTRL0 = saved.tmr_csctrl;
  TMR4_LOAD0 = saved.tmr_load;
  TMR4_COMP10 = saved.tmr_comp1;
  TMR4_CMPLD10 = saved.tmr_cmpld1;
  TMR4_DMA0 = saved.tmr_dma;
  TMR4_CNTR0 = 0;
  TMR4_CTRL0 = saved.tmr_ctrl;   // 0: Acquire() refuses a channel that is counting

  // Back to software trigger for the one-shot pad reads. HC0 = 31 (no
  // channel) while still hardware-triggered, so nothing converts on the way.
  ADC1_HC0 = ADC_HC_ADCH(31);
  ADC2_HC0 = ADC_HC_ADCH(31);
  ADC1_CFG = saved.adc1_cfg;
  ADC1_GC = saved.adc1_gc;
  ADC2_CFG = saved.adc2_cfg;
  ADC2_GC = saved.adc2_gc;

  // clock gates: only the ones Acquire() had to switch on are written
  if (saved.ccgr1 != kGate1) CCM_CCGR1 = (CCM_CCGR1 & ~kGate1) | saved.ccgr1;
  if (saved.ccgr2 != kGate2) CCM_CCGR2 = (CCM_CCGR2 & ~kGate2) | saved.ccgr2;
  if (saved.ccgr6 != kGate6) CCM_CCGR6 = (CCM_CCGR6 & ~kGate6) | saved.ccgr6;

  FreeRing();
  arm = kArmOff;
}

// Takes the memory and the hardware. Null = ok, else why not.
FLASHMEM const char* Acquire() {
  // Each of these blocks must be as the Xeno leaves it: idle.
  if (TMR4_CTRL0 != 0) return "QTimer4.0 is counting";
  if ((ADC1_CFG | ADC2_CFG) & ADC_CFG_ADTRG) return "an ADC is hardware-triggered";
  if (!(ADC_ETC_CTRL & ADC_ETC_CTRL_SOFTRST) && (ADC_ETC_CTRL & ADC_ETC_CTRL_TRIG_ENABLE(0xFF))) {
    return "ADC_ETC is in use";
  }

  plan = PlanTiming(F_BUS_ACTUAL);
  cyc_per_us = F_CPU_ACTUAL / 1000000u;

  // Heap, not static: the firmware-card loader needs 224 KB of RAM2 in one
  // piece, and a capture is a rare bench action.
  if (!ring_raw) {
    ring_raw = malloc(kRingBytes + 32);
    if (!ring_raw) return "no memory (ring)";
    ring = (uint32_t*)(((uintptr_t)ring_raw + 31) & ~(uintptr_t)31);
  }
  for (uint8_t s = 0; s < kSlots; ++s) {
    if (!slot[s]) slot[s] = (uint8_t*)malloc(SlotCap(s) * kPackedBytes);
    if (!slot[s]) {
      FreeRing();
      FreeSlots();
      return "no memory (slots)";
    }
    rec[s].filled = false;
  }
  dma = new (dma_mem) DMAChannel(false);
  dma->begin();
  if (!dma->TCD) {
    dma->~DMAChannel();
    dma = nullptr;
    FreeRing();
    return "no DMA channel";
  }

  // Clock gates. On the Xeno all four are already on (core start-up: ADC1,
  // ADC2, QTimer4; the CV ADC: XBAR1), so nothing is written here or at release.
  saved.ccgr1 = CCM_CCGR1 & kGate1;
  saved.ccgr2 = CCM_CCGR2 & kGate2;
  saved.ccgr6 = CCM_CCGR6 & kGate6;
  if (saved.ccgr1 != kGate1) CCM_CCGR1 |= kGate1;
  if (saved.ccgr2 != kGate2) CCM_CCGR2 |= kGate2;
  if (saved.ccgr6 != kGate6) CCM_CCGR6 |= kGate6;

  // timer: stopped here, started by StartRing()
  saved.tmr_ctrl = TMR4_CTRL0;
  saved.tmr_sctrl = TMR4_SCTRL0;
  saved.tmr_csctrl = TMR4_CSCTRL0;
  saved.tmr_load = TMR4_LOAD0;
  saved.tmr_comp1 = TMR4_COMP10;
  saved.tmr_cmpld1 = TMR4_CMPLD10;
  saved.tmr_dma = TMR4_DMA0;
  TMR4_SCTRL0 = TMR_SCTRL_OEN | TMR_SCTRL_FORCE;
  TMR4_CSCTRL0 = TMR_CSCTRL_CL1(1);   // no compare interrupt, no DMA request
  TMR4_DMA0 = 0;
  TMR4_CNTR0 = 0;
  TMR4_LOAD0 = 0;
  TMR4_COMP10 = plan.comp;
  TMR4_CMPLD10 = plan.comp;
  if (!(TMR4_ENBL & 1)) {   // reset leaves it set; channel 3's owner writes this register
    __disable_irq();
    TMR4_ENBL |= 1;
    __enable_irq();
  }

  saved.xbar_t0 = XbarGet(XBARA1_OUT_ADC_ETC_TRIG00);
  saved.xbar_t4 = XbarGet(XBARA1_OUT_ADC_ETC_TRIG10);
  xbar_connect(XBARA1_IN_QTIMER4_TIMER0, XBARA1_OUT_ADC_ETC_TRIG00);
  if (!kSyncMode) xbar_connect(XBARA1_IN_QTIMER4_TIMER0, XBARA1_OUT_ADC_ETC_TRIG10);

  // ADCs: 10 bit, hardware trigger, bus clock / 2^adiv (37.5 MHz), high speed,
  // short sample, one conversion per trigger. Channel from ADC_ETC (HC0 = 16).
  saved.adc1_cfg = ADC1_CFG;
  saved.adc1_gc = ADC1_GC;
  saved.adc2_cfg = ADC2_CFG;
  saved.adc2_gc = ADC2_GC;
  const uint32_t cfg = ADC_CFG_ADTRG | ADC_CFG_MODE(1) | ADC_CFG_AVGS(0) | ADC_CFG_ADHSC
                       | ADC_CFG_ADICLK(0) | ADC_CFG_ADIV(plan.adiv);
  ADC1_GC = saved.adc1_gc & ADC_GC_ADACKEN;
  ADC2_GC = saved.adc2_gc & ADC_GC_ADACKEN;
  ADC1_CFG = cfg | ADC_CFG_ADSTS(0);   // 3 ADC clocks of sampling: done first
  ADC2_CFG = cfg | ADC_CFG_ADSTS(1);   // 5: its "done" moves both results
  ADC1_HC0 = ADC_HC_ADCH(16);
  ADC2_HC0 = ADC_HC_ADCH(16);

  saved.etc_ctrl = ADC_ETC_CTRL;
  saved.etc_dma = ADC_ETC_DMA_CTRL;
  saved.t0_ctrl = IMXRT_ADC_ETC.TRIG[0].CTRL;
  saved.t0_chain = IMXRT_ADC_ETC.TRIG[0].CHAIN_1_0;
  saved.t4_ctrl = IMXRT_ADC_ETC.TRIG[4].CTRL;
  saved.t4_chain = IMXRT_ADC_ETC.TRIG[4].CHAIN_1_0;
  if (ADC_ETC_CTRL & (ADC_ETC_CTRL_SOFTRST | ADC_ETC_CTRL_TSC_BYPASS)) {
    ADC_ETC_CTRL = 0;   // clears SOFTRST only
    ADC_ETC_CTRL = 0;   // clears TSC_BYPASS: ADC2 belongs to ADC_ETC
  }
  IMXRT_ADC_ETC.TRIG[0].CTRL = ADC_ETC_TRIG_CTRL_TRIG_CHAIN(0) | ADC_ETC_TRIG_CTRL_TRIG_PRIORITY(7)
                               | (kSyncMode ? ADC_ETC_TRIG_CTRL_SYNC_MODE : 0);
  IMXRT_ADC_ETC.TRIG[0].CHAIN_1_0 =
      ADC_ETC_TRIG_CHAIN_HWTS0(1) | ADC_ETC_TRIG_CHAIN_CSEL0(kChSda) | ADC_ETC_TRIG_CHAIN_B2B0;
  IMXRT_ADC_ETC.TRIG[4].CTRL = ADC_ETC_TRIG_CTRL_TRIG_CHAIN(0) | ADC_ETC_TRIG_CTRL_TRIG_PRIORITY(7);
  IMXRT_ADC_ETC.TRIG[4].CHAIN_1_0 =
      ADC_ETC_TRIG_CHAIN_HWTS0(1) | ADC_ETC_TRIG_CHAIN_CSEL0(kChScl) | ADC_ETC_TRIG_CHAIN_B2B0;
  ADC_ETC_CTRL = ADC_ETC_CTRL_TRIG_ENABLE(0x11) | ADC_ETC_CTRL_DMA_MODE_SEL;

  dma->triggerAtHardwareEvent(DMAMUX_SOURCE_ADC_ETC);
  g_newest_sample = NewestSample;
  return nullptr;
}

// The stopped ring into its slot, oldest first.
FLASHMEM void FreezeToSlot() {
  dma->disable();
  const uint32_t end_w = WritePos();
  CheckErrors();
  arm_dcache_delete(ring, kRingBytes);   // what the DMA wrote, not what the cache remembers
  const Frozen f = Freeze(end_w, ring[2 * end_w] != kSentinel, kRingN);

  const uint32_t est_post = CycToSamples(stop_cyc - trig_cyc);
  int32_t trig = IndexOf(SamplesSince(trig_w, end_w, est_post, kRingN), f.n);
  bool late = trig < 0;   // stopped so late that the trigger was overwritten
  if (late) trig = 0;

  const uint8_t s = SlotOf(cause);
  const Window k = Keep(f.n, trig, SlotCap(s), kMinPreUs * (plan.rate_hz / 1000u) / 1000u);
  for (uint32_t i = 0; i < k.count; ++i) {
    const uint32_t* p = &ring[2 * ((f.first + k.start + i) & (kRingN - 1))];
    Pack(slot[s] + kPackedBytes * i, uint16_t(p[0] & 0xFFF), uint16_t(p[1] & 0xFFF));
  }

  Record& r = rec[s];
  memset(&r, 0, sizeof(r));
  r.cause = cause;
  r.bits = kCaptureBits;
  r.rate_hz = plan.rate_hz;
  r.n = uint16_t(k.count);
  trig = Rebase(trig, k);
  if (trig < 0) { late = true; trig = 0; }
  r.trig = uint16_t(trig);
  r.late = late;
  r.t_ms = trig_ms;
  r.msr = trig_msr;
  r.overruns = etc_err + dma_err;
  r.tx_start = -1;
  r.tx_end = -1;
  if (tx_valid && cause != kCauseRecover) {   // recovery is bit-banged: no frame
    r.tx_len = tx_len;
    memcpy(r.tx, tx_buf, tx_len);
    if (uint32_t(stop_ms - tx_ms) < kTxStaleMs) {
      const uint32_t since = SamplesSince(tx_w, end_w, CycToSamples(stop_cyc - tx_cyc), kRingN);
      r.tx_start = int16_t(Rebase(IndexOf(since, f.n), k));
      if (tx_end_valid) {
        const uint32_t since_e = SamplesSince(tx_end_w, end_w, CycToSamples(stop_cyc - tx_end_cyc), kRingN);
        r.tx_end = int16_t(Rebase(IndexOf(since_e, f.n), k));
      }
    }
  }
  post_exp[s] = uint16_t(est_post > 0xFFFF ? 0xFFFF : est_post);
  r.filled = true;
}

#ifdef BUSCAP_CONSOLE
FLASHMEM const char* PhaseName() {
  switch (g_phase) {
    case kRunning: return "run";
    case kPost: return "post";
    case kStopped: return "stopped";
    default: return "idle";
  }
}

#endif

FLASHMEM bool ArmFor(Arm a) {
  if (g_phase != kIdle) Release();
  // Acquire() clears both slots when it gets far enough: say what that threw away
  // (~d first to read it). An early refusal keeps them and prints nothing.
  bool had[kSlots];
  Cause had_cause[kSlots];
  uint32_t had_ms[kSlots];
  for (uint8_t s = 0; s < kSlots; ++s) {
    had[s] = rec[s].filled;
    had_cause[s] = rec[s].cause;
    had_ms[s] = rec[s].t_ms;
  }
  const char* why = Acquire();
  for (uint8_t s = 0; s < kSlots; ++s) {
    if (had[s] && !(slot[s] && rec[s].filled)) {
      (void)had_cause; (void)had_ms;
#ifdef BUSCAP_CONSOLE
      Serial.printf("BUSCAP,DISCARD,slot=%u,cause=%s,age_ms=%lu (discarded; ~d first to read it)\n",
                    s, CauseName(had_cause[s]), (unsigned long)(millis() - had_ms[s]));
#endif
    }
  }
  if (why) {
#ifdef BUSCAP_CONSOLE
    Serial.printf("BUSCAP,ERR,%s\n", why);
#endif
    return false;
  }
  arm = a;
  StartRing();
#ifdef BUSCAP_CONSOLE
  Serial.printf("BUSCAP,ARMED,%s,rate_hz=%lu,bits=%u,adck_hz=%lu,conv_ns=%lu,dma_ch=%u\n",
                ArmName(a), (unsigned long)plan.rate_hz, kCaptureBits, (unsigned long)plan.adck_hz,
                (unsigned long)plan.conv_ns, dma->channel);
#endif
  return true;
}

#ifdef BUSCAP_CONSOLE
FLASHMEM void Status() {
  if (g_phase == kRunning || g_phase == kPost) CheckErrors();
  Serial.printf("BUSCAP,STATUS,armed=%s,phase=%s,rate_hz=%lu,bits=%u,adck_hz=%lu,conv_ns=%lu,"
                "etc_err=%lu,dma_err=%lu,ring=%u,slots=%u\n",
                ArmName(arm), PhaseName(), (unsigned long)plan.rate_hz, kCaptureBits,
                (unsigned long)plan.adck_hz, (unsigned long)plan.conv_ns, (unsigned long)etc_err,
                (unsigned long)dma_err, ring ? 1 : 0, slot[0] ? 1 : 0);
  for (uint8_t s = 0; s < kSlots; ++s) {
    const Record& r = rec[s];
    if (!r.filled) continue;
    // post = samples after the trigger in the record; exp = what the elapsed
    // time says the ring took. A shortfall is lost samples.
    Serial.printf("BUSCAP,SLOT,%u,cause=%s,age_ms=%lu,n=%u,trig=%u,post=%u,post_exp=%u,tx_start=%d,"
                  "overruns=%lu,late=%u\n",
                  s, CauseName(r.cause), (unsigned long)(millis() - r.t_ms), r.n, r.trig,
                  r.n - r.trig, post_exp[s], r.tx_start, (unsigned long)r.overruns, r.late ? 1 : 0);
  }
}

#endif  // BUSCAP_CONSOLE

}  // namespace hw

#ifdef BUSCAP_CONSOLE
static void SerialSink(void*, const char* s, uint32_t len) { Serial.write(s, len); }
#endif

// ---- hot paths: never FLASHMEM ---------------------------------------------

// Main loop, the etx() and recovery wait loops, and the core timer ISR. An
// ISR pass in the middle of a main-loop pass writes the same things.
void PollSlow() {
  if (uint32_t(ARM_DWT_CYCCNT - hw::trig_cyc) < hw::post_cyc) return;
  TMR4_CTRL0 = 0;   // this channel's own register: stops the triggers
  hw::stop_cyc = ARM_DWT_CYCCNT;
  hw::stop_ms = millis();
  g_phase = kStopped;
}

void TriggerSlow(Cause c) {
  if (!Accepts(hw::arm, c)) return;
  hw::trig_w = hw::WritePos();
  hw::trig_cyc = ARM_DWT_CYCCNT;
  hw::trig_ms = millis();
  hw::trig_msr = LPI2C1_MSR;
  hw::cause = c;
  hw::post_cyc = PostUs(c) * hw::cyc_per_us;
  g_phase = kPost;   // last: the ISR may stop the ring from here on
}

void TxStartSlow(uint8_t addr7, const uint8_t* f, uint8_t n) {
  if (hw::arm == kArmRecover) return;
  hw::tx_buf[0] = uint8_t(addr7 << 1);   // a write
  uint8_t len = 1;
  if (f) {
    for (uint8_t i = 0; i < n && len < kTxMax; ++i) hw::tx_buf[len++] = f[i];
  }
  hw::tx_len = len;
  hw::tx_ms = millis();
  hw::tx_w = hw::WritePos();
  hw::tx_cyc = ARM_DWT_CYCCNT;
  hw::tx_valid = true;
  hw::tx_end_valid = false;
}

void TxEndSlow() {
  if (hw::arm == kArmRecover || !hw::tx_valid) return;
  hw::tx_end_w = hw::WritePos();
  hw::tx_end_cyc = ARM_DWT_CYCCNT;
  hw::tx_end_valid = true;
}

// ---- main loop -------------------------------------------------------------------
FLASHMEM void ServiceSlow() {
  using namespace hw;
  if (g_phase == kRunning) {
    CheckErrors();
    // the recovery never came: give the hardware back, keep the ALF record
    if (arm == kArmRecover && !RecoverWindowOpen(millis(), trig_ms)) Release();
    return;
  }
  Poll();
  if (g_phase != kStopped) return;
  if (uint32_t(ARM_DWT_CYCCNT - stop_cyc) < 5 * cyc_per_us) return;   // the last conversion and its transfer
  FreezeToSlot();
  if (NextArm(cause) == kArmRecover) {
    arm = kArmRecover;   // trig_ms, the ALF's, starts the 10 s window
    StartRing();
  } else {
    Release();
  }
}

// ---- app API ---------------------------------------------------------------------
FLASHMEM bool AppArm() { return hw::ArmFor(kArmAlf); }
FLASHMEM bool IsArmed() { return g_phase != kIdle; }
FLASHMEM void AppDisarm(bool keep_records) {
  if (g_phase != kIdle) hw::Release();
  if (!keep_records) hw::FreeSlots();
}
FLASHMEM const Record* SlotRecord(uint8_t s, const uint8_t** packed) {
  if (packed) *packed = nullptr;
  if (s >= kSlots || !hw::slot[s] || !hw::rec[s].filled) return nullptr;
  if (packed) *packed = hw::slot[s];
  return &hw::rec[s];
}

#ifdef BUSCAP_CONSOLE
// ---- console ---------------------------------------------------------------------
FLASHMEM void Console(char c) {
  using namespace hw;
  switch (c) {
    case 'a': ArmFor(kArmAlf); break;
    case 'o': ArmFor(kArmOwnTx); break;
    case 't':
      if (g_phase == kIdle && !ArmFor(kArmManual)) break;
      if (g_phase == kRunning && Accepts(arm, kCauseManual)) {
        TriggerSlow(kCauseManual);
        Serial.println("BUSCAP,TRIG,MANUAL");
      } else {
        Serial.printf("BUSCAP,ERR,busy (armed=%s phase=%s)\n", ArmName(arm), PhaseName());
      }
      break;
    case 'x':
      if (g_phase != kIdle) {
        Release();
        Serial.println("BUSCAP,DISARMED (records kept; x again frees them)");
      } else if (slot[0] || slot[1]) {
        FreeSlots();
        Serial.println("BUSCAP,FREED");
      } else {
        Serial.println("BUSCAP,DISARMED");
      }
      break;
    case 's': Status(); break;
    case 'd': {
      uint8_t shown = 0;
      for (uint8_t s = 0; s < kSlots; ++s) {   // slot 0 is always the older one
        if (!rec[s].filled || !slot[s]) continue;
        Dump(rec[s], slot[s], SerialSink, nullptr);
        ++shown;
      }
      if (!shown) Serial.println("BUSCAP,NONE");
      break;
    }
    default: break;
  }
}

#endif  // BUSCAP_CONSOLE

}  // namespace BusCap

#endif  // BUSCAP_ENABLED
