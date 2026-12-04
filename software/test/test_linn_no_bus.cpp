// Gate: the LinnStrument app sends nothing on the 200e bus, in any mode and
// with any stored settings (Oren 2026-12-04: pitch is CV only; cut bus frames
// scramble a 259e's preset bank, docs/bench-evidence/259e-byte4-fault.md).
//
// The app header pulls in the whole o_C framework and cannot be compiled on
// the host, and its engine (LinnEngine.h) has no I/O at all. So this checks
// the source: neither file may reference any route onto the bus -- the
// PresetBus API (QueueMidiTx, broadcasts, queries), the Bus200e layer, Wire,
// or the HS::IOFrame MIDI output engine (MIDIState / ProcessOutputs /
// Send*), whose ports include the bus (HSIOFrame.h mMaskBus). The app's own
// sends (SendRealtime: clock to the LinnStrument) go to USB only.
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

static int checks = 0, fails = 0;

static std::string slurp(const char *path) {
  std::ifstream f(path);
  std::stringstream ss; ss << f.rdbuf();
  return ss.str();
}

static void forbid(const char *path, const std::string &src, const char *token) {
  ++checks;
  if (src.find(token) != std::string::npos) {
    ++fails;
    printf("FAIL %s references \"%s\" (a route onto the 200e bus)\n", path, token);
  }
}

int main(int argc, char **argv) {
  const char *files[] = {"../src/apps/LinnStrumentApp.h", "../src/LinnEngine.h"};
  const char *tokens[] = {"PresetBus", "QueueMidiTx", "Bus200e", "Wire.", "Wire1.",
                          "MIDIState", "ProcessOutputs", "PanicOutputs", "mMaskBus",
                          "BroadcastSave", "BroadcastRecall"};
  for (int i = 0; i < 2; ++i) {
    const char *path = (argc > 1 && i == 0) ? argv[1] : files[i];  // argv: mutation check
    const std::string src = slurp(path);
    ++checks;
    if (src.size() < 1000) { ++fails; printf("FAIL cannot read %s\n", path); continue; }
    for (const char *t : tokens) forbid(path, src, t);
  }
  printf("test_linn_no_bus: %d checks, %d failures\n", checks, fails);
  return fails ? 1 : 0;
}
