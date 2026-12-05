// Folders for the app switcher.
//
// Thirty-two apps in one flat list is a scroll, not a menu: five rows visible
// at a time means the app you want is on average three screens away, and the
// list's order is registration order, which corresponds to nothing a player
// thinks about. Folders group them by WHAT THE APP DOES TO A PATCH -- the
// question you actually have when you reach for one -- and the switcher shows
// exactly one folder at a time.
//
// The model is TABS, not a tree. encL turns the folder, encR walks the apps
// inside it. There is no entering or leaving a folder, so there is no mode to
// be stuck in and no back gesture that can fail. encL's PRESS keeps meaning
// cancel, as it does everywhere else in the instrument; only its TURN is new,
// and it was previously unbound on this screen.
//
// Assignment is the player's, not ours: X and Y move the app under the cursor
// one folder forward or back, wrapping. The table below is only the starting
// arrangement.
//
// WHY 4 BITS PER APP. This mirrors HS::hidden_applets[2] exactly -- a
// uint64_t[2] indexed by position -- because that is the shipped, understood
// way this firmware stores a per-item property in bank globals. 4 bits x 32
// apps is 128 bits, the same two words, which is the whole roster with room
// for 16 folders against the 7 defined here.
//
// It is indexed by app POSITION, like hidden_applets, which means assignments
// shift if a build's app roster changes. That is the existing mechanism's
// behaviour and not a new hazard; the defaults below are keyed by app ID, so a
// module that has never been rearranged always comes up correct.

#ifndef OC_APP_FOLDERS_H_
#define OC_APP_FOLDERS_H_

#include <stdint.h>
#include <stddef.h>
#include "util/util_misc.h"

namespace OC {
namespace AppFolders {

enum Folder : uint8_t {
  FOLDER_APPLETS,
  FOLDER_PITCH,
  FOLDER_MOD,
  FOLDER_SEQ,
  FOLDER_AUDIO,
  FOLDER_SYSTEM,
  FOLDER_HIDDEN,
  FOLDER_COUNT
};

// 21 columns is the row budget and the header spends some of it on chevrons
// and a count, so these stay short enough to leave that legible.
static const char *const kFolderName[FOLDER_COUNT] = {
  "APPLETS", "PITCH", "MOD", "SEQ", "AUDIO", "SYSTEM", "HIDDEN"
};

// The starting arrangement, keyed by app ID so it survives a roster change.
//
// APPLETS is deliberately the smallest folder and deliberately first:
// Hemisphere and Quadrants are where most of this module's UI lives, and a
// two-row folder that never scrolls is the shortest possible route to them.
//
// HIDDEN is a folder like any other, not a separate mechanism -- it is simply
// last in the rotation. Nothing can be made unreachable by moving it there.
struct DefaultEntry { uint16_t app_id; uint8_t folder; };

static const DefaultEntry kDefaults[] = {
  // The applet hosts. Same UI on two pin maps; a build has one or the other.
  { TWOCCS("HS"), FOLDER_APPLETS },  // Hemisphere
  { TWOCCS("QS"), FOLDER_APPLETS },  // Quadrants

  // Anything whose job is deciding WHICH NOTE.
  { TWOCCS("QQ"), FOLDER_PITCH },    // Quantermain, 4x quantizer
  { TWOCCS("DQ"), FOLDER_PITCH },    // Meta-Q, 2x quantizer
  { TWOCCS("CQ"), FOLDER_PITCH },    // Acid Curds, chords
  { TWOCCS("HA"), FOLDER_PITCH },    // Harrington 1200, triads
  { TWOCCS("SC"), FOLDER_PITCH },    // Scale editor
  { TWOCCS("TU"), FOLDER_PITCH },    // Tuner

  // Modulation sources: envelopes, LFOs, chaos, and the stranger generators.
  { TWOCCS("EG"), FOLDER_MOD },      // Piqued, 4x EG
  { TWOCCS("PL"), FOLDER_MOD },      // Quadraturia, quadrature LFO
  { TWOCCS("LR"), FOLDER_MOD },      // Low-rents, Lorenz
  { TWOCCS("BB"), FOLDER_MOD },      // Dialectic Ping Pong, balls
  { TWOCCS("NN"), FOLDER_MOD },      // Neural Network
  { TWOCCS("AT"), FOLDER_MOD },      // Automatonnetz, vectors
  { TWOCCS("D2"), FOLDER_MOD },      // Darkest Timeline

  // Things that remember a sequence of events and play it back.
  { TWOCCS("SQ"), FOLDER_SEQ },      // Sequins, 2x sequencer
  { TWOCCS("EN"), FOLDER_SEQ },      // Enigma
  { TWOCCS("AS"), FOLDER_SEQ },      // CopierMaschine, ASR

  // Anything that handles audio rather than control voltage.
  { TWOCCS("TW"), FOLDER_AUDIO },    // Tweighty, delay loop
  { TWOCCS("SM"), FOLDER_AUDIO },    // Sampler
  { TWOCCS("BY"), FOLDER_AUDIO },    // Viznutcracker, bytebeats
  { TWOCCS("SP"), FOLDER_AUDIO },    // Scope
  { TWOCCS("DL"), FOLDER_AUDIO },    // Delay, standalone full-screen effect
  { TWOCCS("RV"), FOLDER_AUDIO },    // Reverb, standalone full-screen effect
  { TWOCCS("BV"), FOLDER_AUDIO },    // Bungverb, standalone full-screen effect

  // The instrument looking after itself, and its doors to the outside world.
  { TWOCCS("SE"), FOLDER_SYSTEM },   // Setup/About
  { TWOCCS("C8"), FOLDER_SYSTEM },   // Calibr8or
  { TWOCCS("BU"), FOLDER_SYSTEM },   // Back It Up!
  { TWOCCS("MI"), FOLDER_SYSTEM },   // Captain MIDI
  { TWOCCS("LS"), FOLDER_SYSTEM },   // LinnStrument
  { TWOCCS("2E"), FOLDER_SYSTEM },   // 200e Modules
  { TWOCCS("RF"), FOLDER_SYSTEM },   // References, voltages
  { TWOCCS("CR"), FOLDER_SYSTEM },   // Cal Routine
  { TWOCCS("DB"), FOLDER_SYSTEM },   // Debug, bus counters and test

  // Starts out of the way, one turn from being brought back.
};

// An app this table does not name lands in SYSTEM rather than in HIDDEN: an
// app we failed to categorise should still be in front of the player, and a
// silent default of HIDDEN would read as the app having gone missing.
static constexpr uint8_t kFallbackFolder = FOLDER_SYSTEM;

// 4 bits per app across two words, so 32 apps. Position-indexed.
static constexpr size_t kMaxApps = 32;

struct State {
  uint64_t bits[2] = { 0, 0 };

  Folder Of(size_t index) const {
    if (index >= kMaxApps) return static_cast<Folder>(kFallbackFolder);
    const uint8_t f = (bits[index / 16] >> ((index % 16) * 4)) & 0xf;
    return f < FOLDER_COUNT ? static_cast<Folder>(f)
                            : static_cast<Folder>(kFallbackFolder);
  }

  void Set(size_t index, uint8_t folder) {
    if (index >= kMaxApps || folder >= FOLDER_COUNT) return;
    const size_t w = index / 16;
    const unsigned sh = (index % 16) * 4;
    bits[w] = (bits[w] & ~(uint64_t(0xf) << sh)) | (uint64_t(folder) << sh);
  }

  // Move one folder forward (dir=+1) or back (dir=-1), wrapping. Wrapping is
  // what makes this safe to explore: every press is one press away from being
  // undone, and no sequence of presses can reach a state that is not a folder.
  void Nudge(size_t index, int dir) {
    const int f = static_cast<int>(Of(index));
    int n = (f + dir) % FOLDER_COUNT;
    if (n < 0) n += FOLDER_COUNT;
    Set(index, static_cast<uint8_t>(n));
  }
};

// Look up an app's starting folder by its ID.
inline uint8_t DefaultFor(uint16_t app_id) {
  for (const auto &e : kDefaults)
    if (e.app_id == app_id) return e.folder;
  return kFallbackFolder;
}

// ---- the stored arrangement and the roster it was written against ----------
//
// The two words are position-indexed, so they mean nothing without the roster
// they were written for. RosterStamp() identifies one: the app count in the
// low 16 bits, an FNV-1a hash of every app id in container order above it.
// Any insertion, removal or reordering changes it.
//
// Out of line (OC_app_folders.cpp, FLASHMEM): boot and preset-recall code only.
uint64_t RosterStamp(const uint16_t *ids, size_t n);

enum StampMatch : uint8_t {
  STAMP_OTHER,         // a different roster, or no stamp: the words are refused
  STAMP_SAME,          // written against exactly this roster
  STAMP_ONE_APPENDED,  // written against this roster minus its LAST app
};

// How a stored stamp relates to the running roster ids[0, n). Only two shapes
// are ever accepted: the same roster, and the same roster with exactly one app
// appended at the end (the stamp of ids[0, n-1), count n-1 included). Every
// other change -- an insertion, a removal, a reorder, two apps appended --
// is STAMP_OTHER, as before.
StampMatch MatchStamp(uint64_t stored, const uint16_t *ids, size_t n);

// Every app in its default folder (keyed by app ID).
void SeedDefaults(State &s, const uint16_t *ids, size_t n);

// Applies a stored arrangement (w0, w1, and its stamp when have_stamp) to s
// for the running roster ids[0, n). STAMP_SAME takes both words as they are.
// STAMP_ONE_APPENDED takes them for positions 0..n-2, which name the same apps
// as when they were written, and seeds only the new last slot from its default:
// adding an app at the end must not reset the owner's whole layout. Anything
// else seeds every app from its default. Returns the match.
StampMatch ApplyStored(State &s, uint64_t w0, uint64_t w1, bool have_stamp, uint64_t stamp,
                       const uint16_t *ids, size_t n);

}  // namespace AppFolders
}  // namespace OC

#endif  // OC_APP_FOLDERS_H_
