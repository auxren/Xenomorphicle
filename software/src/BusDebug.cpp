// BusDebug: see BusDebug.h. Not a hot path anywhere; the only hot-path pieces
// (the sequence bump) are inline in BusDebugCore.h.
#if defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)

#include <Arduino.h>

#include "BusDebug.h"

#include "BusCapture.h"
#include "PresetBus.h"

namespace BusDebug {

FLASHMEM void Read(Snapshot* s) { OC::PresetBus::DebugSnapshot(s); }

FLASHMEM int SendTestFrame(bool note_on) {
  return OC::PresetBus::SendRawFrame(TestFrame(note_on), kTestFrameLen);
}

FLASHMEM void SetMidiPauseMs(uint32_t ms) { OC::PresetBus::SetMidiPauseMs(ms); }
FLASHMEM uint32_t MidiPauseMs() { return OC::PresetBus::MidiPauseMs(); }

FLASHMEM bool CaptureArm() { return BusCap::AppArm(); }
FLASHMEM bool CaptureArmed() { return BusCap::IsArmed(); }
FLASHMEM void CaptureDisarm(bool keep_records) { BusCap::AppDisarm(keep_records); }

FLASHMEM void LastCapture(CaptureInfo* c, bool with_holder) {
  *c = CaptureInfo{BusCap::IsArmed(), false, BusCap::kCauseNone, 0, kNoHolder, 0};
  const BusCap::Record* best = nullptr;
  const uint8_t* best_packed = nullptr;
  for (uint8_t slot = 0; slot < BusCap::kSlots && !best; ++slot) {   // slot 0 (ALF) before RECOVER
    const uint8_t* packed = nullptr;
    const BusCap::Record* r = BusCap::SlotRecord(slot, &packed);
    if (r) { best = r; best_packed = packed; }
  }
  if (!best) return;
  c->valid = true;
  c->cause = best->cause;
  c->age_ms = millis() - best->t_ms;
  c->stamp = best->t_ms;
  if (with_holder) c->holder_mv = HolderMv(*best, best_packed);
}

}  // namespace BusDebug

#endif
