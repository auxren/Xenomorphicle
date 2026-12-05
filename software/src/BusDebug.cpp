// BusDebug: see BusDebug.h. Not a hot path anywhere; the only hot-path pieces
// (the sequence bump) are inline in BusDebugCore.h.
#if defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)

#include <Arduino.h>

#include "BusDebug.h"

#include "BusCapture.h"
#include "PresetBus.h"

namespace BusDebug {

void Read(Snapshot* s) { OC::PresetBus::DebugSnapshot(s); }

int SendTestFrame(bool note_on) {
  return OC::PresetBus::SendRawFrame(TestFrame(note_on), kTestFrameLen);
}

bool CaptureArm() { return BusCap::AppArm(); }
bool CaptureArmed() { return BusCap::IsArmed(); }
void CaptureDisarm(bool keep_records) { BusCap::AppDisarm(keep_records); }

void LastCapture(CaptureInfo* c) {
  *c = CaptureInfo{BusCap::IsArmed(), false, BusCap::kCauseNone, 0, kNoHolder};
  const BusCap::Record* best = nullptr;
  const uint8_t* best_packed = nullptr;
  for (uint8_t slot = 0; slot < BusCap::kSlots; ++slot) {   // newest trigger wins
    const uint8_t* packed = nullptr;
    const BusCap::Record* r = BusCap::SlotRecord(slot, &packed);
    if (r && (!best || int32_t(r->t_ms - best->t_ms) > 0)) { best = r; best_packed = packed; }
  }
  if (!best) return;
  c->valid = true;
  c->cause = best->cause;
  c->age_ms = millis() - best->t_ms;
  c->holder_mv = HolderMv(*best, best_packed);
}

}  // namespace BusDebug

#endif
