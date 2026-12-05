#pragma once
// ---------------------------------------------------------------------------
// 200e preset-bus transport: LPI2C1 slave on the Xenomorpher's I2C header
// (pins 18=SDA / 19=SCL, shared with the stock Wire master).
//
// Neither stock WireIMXRT nor teensy4_i2c can listen on the I2C general
// call (SCFGR1[GCEN] unused in both) — and every 200e command broadcasts on
// address 0x00 — so this is a small direct-register slave block on LPI2C1.
// The LPI2C master and slave engines are independent; stock Wire's master
// (fully polled, no IRQ use) keeps working for ScanI2C and our QUERY reply.
//
// ISR work is minimal: bus bytes/START/STOP land in an SPSC event ring.
// Task() (loop context) drains the ring into the Bus200e parser, dispatches
// save/recall into the PresetEngine, and answers QUERY by mastering the
// reply frame when the bus has been quiet.
//
// HARDWARE PREREQUISITE: the bus is 5V with system-side pull-ups; the
// i.MX RT pins are NOT 5V tolerant. A bidirectional level shifter
// (PCA9306 / 2x BSS138) is mandatory between the header and EDAC pins 8/9.
// ---------------------------------------------------------------------------
#include <stdint.h>

#include "Bus200eMaster.h"
#include "BusDebugCore.h"

namespace OC {
namespace PresetBus {

struct Stats {
  uint32_t isr_count;
  uint32_t starts;
  uint32_t stops;
  uint32_t bytes;
  uint32_t ring_ovf;       // events lost (frame poisoned downstream)
  uint32_t rsf_glitches;   // repeated-START flags that data kept flowing through (see rsf_pending)
  uint32_t query_replies;
  uint32_t query_retries;
  uint32_t midi_rx;        // bus MIDI messages received
  uint32_t midi_rx_ovf;    // dropped: RX ring full
  uint32_t midi_tx;        // bus MIDI frames mastered onto the bus
  uint32_t midi_tx_drop;   // dropped: TX ring full or persistent arb loss
  uint32_t midi_tx_merged; // continuous controllers folded into a pending one
  // high-water marks (selftest): worst observed ring depths
  uint32_t ring_hw;
  uint32_t midi_rx_hw;
  uint32_t midi_tx_hw;
  // bus-stuck watchdog: times the bus was declared stuck / times the
  // recovery sequence brought BBF back down
  uint32_t bus_stuck;
  uint32_t bus_recovered;
  uint32_t cal_reply_drops;  // 0x19 replies lost: PopCalReply ring was full (newest dropped)
};

#if defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)

void Init();               // call after Wire.begin() and PhzConfig load
void Task();               // call from loop()

bool Enabled();            // Init ran (I2C_Expansion hardware present)
bool RemoteEnabled();      // bus remote-enable state (parser)
void SetModuleAddress(uint8_t a);  // payload address; persisted by caller
void SetModuleAddressRuntime(uint8_t a);  // live only, no config write
uint8_t ModuleAddress();

// ---- bus-wide preset commands (commander mode) ----
// Broadcast the same general-call SAVE/RECALL frames a preset manager sends
// ([04][00][22][02/01][n]); every module on the bus acts, and the local
// PresetEngine is dispatched too (our slave hears only the self-echo, which
// is suppressed). Queued (PresetOpQueue.h: a recall replaces a trailing
// recall, saves never merge), mastered from Task() behind the quiet gate.
void BroadcastSave(uint8_t slot);
void BroadcastRecall(uint8_t slot);
// true while a broadcast is still waiting for the wire: nothing has been
// dispatched to the engine yet, so a completion watch should not be timing
bool BroadcastQueued();

// Master an ARBITRARY general-call frame onto the bus, synchronously, right
// now. This is the raw escape hatch BroadcastSave/Recall do not give: it
// sends exactly the bytes handed in ([nBytes][dest][src][cmd][args...] for
// a long frame, or a short frame -- the caller owns the framing), so bus
// commands with no dedicated helper (block-move 0x07, slot-exchange 0x08,
// remote enable/disable 0x16/0x17, ...) can be issued and confirmed on real
// hardware. The local slave stays enabled and the echo is suppressed, same
// as pump_broadcast(). Nothing is dispatched to the local PresetEngine --
// a raw frame may be anything, so the caller decides what, if anything, it
// means locally. Returns 0 on a clean ACK, -1 if the bus is not quiet (tx
// gate closed; retry), -2 for bad args, or the raw Wire error otherwise.
// EXPERT/BENCH USE: an ill-formed command frame can hang a module (see the
// 2026-09-10 257e freeze in the 200e_bus_protocol repo). Back up first.
int SendRawFrame(const uint8_t *bytes, uint8_t n);

// Bus-MIDI pause after an arbitration loss (BusRelease.h kAlfPauseChoicesMs;
// default 200 ms; any other value is replaced by the default). The Debug app
// sets it, at boot too (its RestoreAppData). Touches nothing else on the bus.
void SetMidiPauseMs(uint32_t ms);
uint32_t MidiPauseMs();

// WPM / preset-manager presence: probed as a master ACK test on address
// 0x50 every few seconds when the bus is quiet. Hot plug/unplug is normal.
bool WpmPresent();

// ---- 0x50 card serving ----
// Serve the storage-card address (64K image, PBCARD.BIN) so 200e modules on
// a WPM-less bus can BACKUP/RESTORE against us. HARD-GATED: refused while a
// WPM is present, self-tested at enable, never persisted (off every boot).
// Returns 0 on success; <0 = refused (WPM present / no memory / self-test).
int CardServeEnable(bool on);
bool CardServing();

// ---- firmware-card mode: flash a 200e module with NO WPM and NO USB card ----
// The module bootloader (power on with its Remote button held) reads a v1
// firmware card image from 0x50 ONCE at power-up, so the card must already be
// answering when the case powers on. This keeps a firmware image in its own
// file (FWCARD.BIN, never PBCARD.BIN, so bank backups are safe) and, while
// armed (FWCARD.ARM), serves it from Init() at every boot. Once a module has
// read the whole image and the bus has been quiet for 30 s the mode disarms
// itself and the Xenomorpher goes back to normal (boot POLL_DONE etc).
// Load an image over the console with 'H' (see docs/bench-console.md).
void NoteBoot(uint8_t slot);                          // boot-timeline checkpoint (slot 0..3), shown by the bus dump
void FwCardEarlyServe();                              // call right after Wire.begin(): serve FWCARD.BIN if armed
int  FwCardBegin(uint8_t kind = 0);                   // start a load: 0 ok, <0 refused; kind 1/2 sizes the buffer now, 0 from the magic
uint32_t FwCardServedBytes();                         // bytes the module has read of the served image
uint32_t FwCardFirstReadAgeS();                       // seconds since its first read, 0xFFFFFFFF = never
uint32_t FwCardImageLen();                            // bytes the module reads of FWCARD.BIN, 0 = no image
uint8_t  FwCardImageKind();                           // 1 (v1 8051) / 2 (v2 AVR32) from the magic, 0 = none
bool BusQuiet();                                      // the master paths' TX gate is open
uint8_t BusDialect();                                 // 1 long/PRIMO, 2 short/V2, 0 none yet
uint8_t LastVersionAddr();                            // address of the last 0x13 version frame, 0 = none
uint16_t FwVersionFrames();                           // count of ALL 0x13 frames seen since boot (identical re-announcements included)
int SendPollDone();                                   // raw POLL_DONE frame: 0 ok, <0 not sent
int SendRemoteEnable();                               // raw REMOTE_ENABLE (0x16) frame: 0 ok, <0 not sent. Manual action only (XyChord.h)
int SendRemoteDisable();                              // raw REMOTE_DISABLE (0x17) frame: 0 ok, <0 not sent (XyChord.h)
bool MasterBusyForChord();                            // BACKUP/RESTORE/QUERY job or console '=' read in flight
void FwCardPush(uint8_t b);                           // next image byte
int  FwCardCommit(uint32_t len, uint32_t crc32);      // verify + write FWCARD.BIN + arm: 0 ok
void FwCardAbort();
bool FwCardArmed();                                   // FWCARD.ARM present
void FwCardArm(bool on);                              // arm/disarm (takes effect at next boot)
bool FwCardMode();                                    // serving the firmware card right now

// ---- foreign-module BACKUP/RESTORE (transient master; new) ----
// Capture (BACKUP) or write back (RESTORE) another 200e module's preset
// dump -- e.g. a 251e for a browser applet -- by transiently mastering the
// bus. This composes existing mechanisms rather than adding new hardware
// surface: MasterBackup claims a card address the same way manual card
// serving does (CardServeEnable's self-test applies either way), trying
// 0x50 first and falling back to 0x51 via Bus200eMasterFindFreeCard() if a
// live WPM already holds 0x50 (0x50's own WPM-presence gate is unchanged --
// still refused outright, never contested), then hands off to
// Bus200eMaster (see Bus200eMaster.h) to send the BACKUP/RESTORE frame and
// watch the resulting card traffic. It reuses the SAME in-RAM card image as
// ordinary WPM-less card serving, but not the file: a burst that lands while
// one of these jobs is open is kept in RAM only and never flushed to
// PBCARD.BIN (card_task / card_image_flush in PresetBus.cpp), so a capture
// we command cannot overwrite the local-backup image a module wrote into us
// on its own -- and does not pay the 1.1 s interrupts-off LittleFS rewrite
// after every Read. Nothing reads a captured bank back from the file: the
// 200e app snapshots to its own files (PresetEngine::SnapshotBank), DumpCard
// and the USB bridge (Bus200eBridge.{h,cpp}) work from MasterCardImage(),
// and the bridge likewise stages browser bytes into RAM without marking the
// image dirty.
//
// MasterBackup: returns 0 if accepted, <0 (negated Bus200eMasterError) if
// refused outright (a job is already running, or the card claim failed --
// WPM present, no memory, self-test). Poll MasterState()/MasterError()
// afterward; once MasterState() reports BUS200E_MASTER_DONE, the captured
// bytes are at MasterCardImage()[0 .. Bus200eMasterBytesTransferred())
// (image itself is 64K -- BUSCARD_SIZE, see PresetBusCard.h -- valid only
// while CardServing()).
//
// MasterRestore: the caller must already have (re)populated the card image
// with the bytes to write back and be CardServing() before calling; returns
// <0 immediately otherwise. Bus200eBridge.cpp is the caller that does that
// today -- it CardServeEnable()s on PUT_DUMP, writes each verified
// DUMP_DATA chunk into MasterCardImage(), and only calls this once DUMP_END
// checks out. CONFIRMED live (2026-08-31): both MasterBackup and
// MasterRestore against a real 251e (mod_addr 0x5C) -- repeated single-byte
// and full-sequence writes, each independently read back byte-exact via a
// fresh MasterBackup after the RESTORE completed. See the console commands
// in Main.cpp (`m`/`c`/`w`/`x`) for the reference write-safety procedure
// (fresh backup -> diff -> patch -> verify -> write -> verify) any new
// caller (UI or otherwise) should preserve.
//
// Both refuse (-BUS200E_MASTER_ERR_BUSY) while CalRoutinePorts::CalRunActive():
// the Cal Routine owns the master FSM and the card image for a 259e run, and
// its pending COMMIT verdict. MasterBackup also refuses while FwCardMode() (the
// card image would be the served firmware) with -BUS200E_MASTER_ERR_FW_CARD, not BUSY.
// FwCardMode() lasts until a reboot, a `k`, or a complete read of the card followed
// by 30 s of bus quiet (fw_card_task: it then disarms and leaves the mode itself). MasterBackupForCal is the Cal
// Routine's own backup: the same, without the Cal Routine gate.
int MasterBackup(uint8_t mod_addr);
int MasterBackupForCal(uint8_t mod_addr);
int MasterRestore(uint8_t mod_addr);
Bus200eMasterState MasterState();
Bus200eMasterError MasterError();
// True while a BACKUP or RESTORE job is open: the target module is moving a
// whole bank into or out of our card slave, and anything that masks
// interrupts for long (a preset recall's flash writes) stalls that transfer
// on a stretched clock. PresetEngine::Process defers bus SAVE/RECALL requests
// on it. Both directions: a torn RESTORE leaves the module holding half a
// bank, and a torn BACKUP after a write is the verify pass reading 3% of the
// evidence and calling the write BAD.
bool MasterTransferring();
uint8_t *MasterCardImage();   // the 64K card buffer; NULL unless CardServing()
// Why the console's x must not push the resident image right now, or NULL if it
// may: a whole PBCARD.BIN with no BACKUP since, or a DONE CLEAN/REWRITTEN
// capture with no BACKUP and no module write since (BusCardRestoreCheck). A
// failed or holed m leaves the image blanked, and pushing it erases a bank.
// Console only: the 200e app and the USB bridge have their own write checks.
const char *RestoreRefusal();
void MasterReset();           // acknowledge a DONE/FAILED result, back to IDLE
// hex-dump the last completed master transfer's bytes (0..
// Bus200eMasterBytesTransferred()) from MasterCardImage() -- NOT
// bytes_written/bytes_read from BusCardGetStats(), which are lifetime
// cumulative counters, not the size of any one transfer (see PresetBus.cpp).
void DumpCard();

// ---- module identification (QUERY; transient master; new) ----
// Ask ONE module at `mod_addr` who it is (bus command 0x1A) and capture the
// version string it answers with -- the mirror image of try_query_reply(),
// which is how we answer when a preset manager asks US. This is the missing
// direct way to find out WHICH module lives at an address: a BACKUP tells
// you a module is there and how many bytes it holds, not what it is.
//
// Needs no card and claims no address (unlike MasterBackup): the exchange is
// one mastered request frame and one reply frame, so it is safe to fire at
// an unknown address on a live bus. The reply comes back through the ordinary
// slave RX path -- our own general-call listener hears the module's answer
// and routes it via the parser's query_reply hook (see PresetBus.cpp's
// cb_query_reply) -- so nothing here polls the target.
//
// MasterQuery: returns 0 if accepted, <0 (negated Bus200eMasterError) if
// refused (a query already in flight, or mod_addr 0 = broadcast). Poll
// QueryReplyReady()/MasterQueryState() afterwards, or just watch the console
// -- Task() prints the answer once, as soon as it lands.
// BENCH-CONFIRMED 2026-08-31 against two real modules (a 251e at 0x5C and a
// 259e at 0x28); absent addresses stay silent, so this is a reliable
// presence probe. Note what it does NOT tell you: both modules answer with
// an identical payload byte 0xFF, which the 251e's own firmware builds as a
// compile-time literal -- so a completed QUERY proves "something is here and
// answering", never WHICH module. Map the address through
// Buchla200eModuleTable.h for a (probable) model; see re-buchla-200e-preset-bus
// in claude_trix for why identification is address-based on this bus.
int MasterQuery(uint8_t mod_addr);
bool QueryReplyReady();        // a reply has been captured (state == DONE)
// Copy up to `cap` captured version bytes out; returns how many were written
// (0 = none). NOT NUL-terminated: the bytes are exactly what the module sent.
uint8_t MasterQueryVersion(uint8_t *out, uint8_t cap);
Bus200eQueryState MasterQueryState();
Bus200eMasterError MasterQueryError();
void MasterQuerySetReplyTimeoutMs(uint16_t ms);  // QUERY reply timeout (scan uses 300); 0 = default
void MasterQueryReset();       // acknowledge a DONE/FAILED query, back to IDLE

// Silence report_query()'s per-result Serial line. A UI-driven scan walks
// ~61 addresses and shows its own results on screen, so the console copy is
// pure cost -- and NOT a cheap one: Teensy's usb_serial_write blocks in a
// `while (!tx_available)` loop for up to TX_TIMEOUT_MSEC (120ms) whenever the
// USB TX buffer is full and the host is not draining it. That is what starved
// loop() to a 57ms poll gap during a bench scan. The console 'q' command
// leaves this off, so a hand-typed query still prints.
void MasterQuerySetQuiet(bool on);
bool MasterQueryQuiet();

// ---- bus MIDI ----
// TX: queue a message for mastering onto the bus (ISR-safe; sent from
// Task() when the bus is quiet). channel 1 -> 200e bus A, 2 -> bus B,
// anything else -> both. Realtime types (>= 0xF8) ignore channel/data.
void QueueMidiTx(uint8_t type, uint8_t channel, uint8_t d1, uint8_t d2);
// RX: drain one received bus MIDI message (status keeps the 200e bus mask
// in its low nibble). Call from the active app's MIDI poll context.
bool ReadMidiRx(uint8_t &status, uint8_t &d1, uint8_t &d2);
// Which 200e modules confirmed a preset load. A module in polling mode
// masters a poll reply once per load, so these answer "did the case follow
// our broadcast, and who": LoadAckSeenSince(addr, ms_ago) for one module,
// LoadAckCountSince(stamp) for how many distinct addresses have answered
// since a millis() stamp (0 = never stamped, returns 0). A module that is
// not in polling mode never answers, so a zero count is not proof of a
// module ignoring the bus.
bool LoadAckSeenSince(uint8_t addr, uint32_t ms_ago);
int LoadAckCountSince(uint32_t since_ms);
// Calibration replies (cmd 0x19, [n][0x22][src][0x19][what][arg][data...]),
// whole frames as received, oldest first. `frame` must hold
// BUS200E_CAL_REPLY_FRAME_MAX (18) bytes; *n gets the frame length. The ring
// is 4 deep; when it is full the NEWEST reply is dropped and counted in
// stats.cal_reply_drops. Loop context only (filled from Task(), never from
// the ISR). Decode with CalRec::ParseReply. false = nothing queued.
bool PopCalReply(uint8_t *frame, uint8_t *n);
const Stats &GetStats();
void DebugDump();          // print status + decoded-command ring to Serial
void DebugSnapshot(BusDebug::Snapshot *s);  // counters + pad reads (BusDebug.h; use that)
void DebugPads();          // one-shot ADC read of the SDA/SCL pads (console ~p; console build only)
void SetVerbose(bool on);
bool Verbose();

#else

inline void Init() {}
inline void Task() {}
inline bool Enabled() { return false; }
inline bool RemoteEnabled() { return false; }
inline void SetModuleAddress(uint8_t) {}
inline void SetModuleAddressRuntime(uint8_t) {}
inline uint8_t ModuleAddress() { return 0; }
inline void QueueMidiTx(uint8_t, uint8_t, uint8_t, uint8_t) {}
inline bool ReadMidiRx(uint8_t &, uint8_t &, uint8_t &) { return false; }
inline void BroadcastSave(uint8_t) {}
inline void BroadcastRecall(uint8_t) {}
inline bool BroadcastQueued() { return false; }
inline bool WpmPresent() { return false; }
inline int CardServeEnable(bool) { return -1; }
inline bool CardServing() { return false; }
inline void NoteBoot(uint8_t) {}
inline void FwCardEarlyServe() {}
inline int  FwCardBegin(uint8_t = 0) { return -1; }
inline uint32_t FwCardServedBytes() { return 0; }
inline uint32_t FwCardFirstReadAgeS() { return 0xFFFFFFFFu; }
inline uint32_t FwCardImageLen() { return 0; }
inline uint8_t FwCardImageKind() { return 0; }
inline bool BusQuiet() { return true; }
inline uint8_t BusDialect() { return 0; }
inline uint8_t LastVersionAddr() { return 0; }
inline uint16_t FwVersionFrames() { return 0; }
inline int SendPollDone() { return -1; }
inline int SendRemoteEnable() { return -1; }
inline int SendRemoteDisable() { return -1; }
inline bool MasterBusyForChord() { return false; }
inline void FwCardPush(uint8_t) {}
inline int  FwCardCommit(uint32_t, uint32_t) { return -1; }
inline void FwCardAbort() {}
inline bool FwCardArmed() { return false; }
inline void FwCardArm(bool) {}
inline bool FwCardMode() { return false; }
inline int MasterBackup(uint8_t) { return -1; }
inline int MasterBackupForCal(uint8_t) { return -1; }
inline int MasterRestore(uint8_t) { return -1; }
inline Bus200eMasterState MasterState() { return BUS200E_MASTER_IDLE; }
inline Bus200eMasterError MasterError() { return BUS200E_MASTER_ERR_NONE; }
inline bool MasterTransferring() { return false; }
inline uint8_t *MasterCardImage() { return nullptr; }
inline const char *RestoreRefusal() { return "no preset bus in this build"; }
inline void MasterReset() {}
inline void DumpCard() {}
inline int MasterQuery(uint8_t) { return -1; }
inline bool QueryReplyReady() { return false; }
inline uint8_t MasterQueryVersion(uint8_t *, uint8_t) { return 0; }
inline Bus200eQueryState MasterQueryState() { return BUS200E_QUERY_IDLE; }
inline Bus200eMasterError MasterQueryError() { return BUS200E_MASTER_ERR_NONE; }
inline void MasterQueryReset() {}
inline void MasterQuerySetReplyTimeoutMs(uint16_t) {}
inline void MasterQuerySetQuiet(bool) {}
inline bool MasterQueryQuiet() { return false; }
inline bool LoadAckSeenSince(uint8_t, uint32_t) { return false; }
inline int LoadAckCountSince(uint32_t) { return 0; }
inline bool PopCalReply(uint8_t *, uint8_t *) { return false; }
inline const Stats &GetStats() { static Stats s = {}; return s; }
inline void DebugDump() {}
inline void SetVerbose(bool) {}
inline bool Verbose() { return false; }

#endif

}  // namespace PresetBus
}  // namespace OC
