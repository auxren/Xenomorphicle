// Read-only window on the 200e bus for the Debug app: counters, pad levels,
// the ALF event sequence, one test frame, and the bus capture's last record.
// Pure parts (Snapshot, AlfSeq, AlfPulse, TestFrame, HolderMv): BusDebugCore.h.
// Everything here runs from the main loop except AlfSeq(), which any context
// may read. Nothing in it sends traffic except SendTestFrame().
#pragma once
#include "BusDebugCore.h"

#if defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)
namespace BusDebug {

// Counters and one ADC read of each pad (about 20-25 us each; while the capture
// runs, its newest sample instead). Valid in any app.
void Read(Snapshot* s);

// Sends exactly one of the two test frames as a general call, through
// PresetBus::SendRawFrame (the console 'W' path, same tx gate). Returns what it
// returns: 0 ACK, -1 bus not quiet (tx gate closed, nothing sent; retry),
// 2 NAK, 4 arbitration lost / timeout (an ALF bumps AlfSeq()), 5 FIFO error.
int SendTestFrame(bool note_on);

// The bus capture (BusCapture.h), armed for an ALF. Disarmed is the boot state:
// no clocks, DMA, timer or heap. CaptureArm() false = refused (see BusCap).
bool CaptureArm();
bool CaptureArmed();
// keep_records false: also frees the record slots, so nothing is held.
void CaptureDisarm(bool keep_records);
// Cause / age / holder level of the newest record (holder_mv costs one pass
// over the record, up to 4096 samples, and 2 KB of stack: call it on a change,
// not every frame).
void LastCapture(CaptureInfo* c);

}  // namespace BusDebug
#endif
