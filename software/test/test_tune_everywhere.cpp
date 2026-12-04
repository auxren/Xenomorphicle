// "On everywhere" (owner decision 2026-12-04): a valid Tune / autotune table
// corrects its output in every app until Cleared; an app may opt single
// outputs out; presets and app data cannot change it. The policy is pure
// (src/TuneCorrection.h); the wiring is pinned as source checks because the
// firmware headers do not compile on the host.
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include "../src/TuneCorrection.h"
#include "../src/LinnEngine.h"

static int fails = 0;
static void check(bool ok, const char *what) { if (!ok) { ++fails; printf("FAIL %s\n", what); } }
static std::string slurp(const std::string &p) {
  std::ifstream f(p); std::stringstream ss; ss << f.rdbuf(); return ss.str();
}
static bool has(const std::string &s, const char *t) { return s.find(t) != std::string::npos; }

int main() {
  using OC::TuneCorrectionApplies;
  // valid table, app with no opt-out (default mask 0): corrected, every channel
  for (int ch = 0; ch < 8; ++ch)
    check(TuneCorrectionApplies(true, 0, ch), "valid table + no opt-out => corrected");
  // invalid / cleared table: never corrected, whatever the mask
  for (int ch = 0; ch < 8; ++ch) {
    check(!TuneCorrectionApplies(false, 0, ch), "invalid table => uncorrected");
    check(!TuneCorrectionApplies(false, 0xFF, ch), "invalid table + opt-out => uncorrected");
  }
  // opt-out is per channel
  check(!TuneCorrectionApplies(true, 1u << 3, 3), "opt-out => uncorrected");
  check(TuneCorrectionApplies(true, 1u << 3, 2) && TuneCorrectionApplies(true, 1u << 3, 4),
        "opt-out of one channel leaves the others corrected");

  // Linn: only Pitch/Note/Bend keep the correction; everything else opts out
  for (uint8_t fn = 0; fn < linn::FN_COUNT; ++fn) {
    const bool use = linn::TunedFnUsesCorrection(fn);
    const uint32_t mask = use ? 0u : 1u;   // ForceScaling's rule for channel 0
    const bool applies = TuneCorrectionApplies(true, mask, 0);
    check(applies == (fn == linn::FN_PITCH || fn == linn::FN_NOTE || fn == linn::FN_BEND),
          "linn: pitch-like fns corrected, gate/pulse/pressure/Y/velocity/fader not");
  }

  // Wiring
  const std::string settings = slurp("../src/OC_io_settings.h");
  const std::string io = slurp("../src/OC_io.cpp");
  const std::string linnapp = slurp("../src/apps/LinnStrumentApp.h");
  check(has(settings, "TuneCorrectionApplies(DAC::autotune_valid(channel), tune_optout_, channel)"),
        "autotune_data_enabled = hardware table valid and not opted out");
  check(has(io, "io_settings->autotune_data_enabled(channel)"),
        "IO::Write corrects by autotune_data_enabled");
  check(has(settings, "uint32_t tune_optout_ = 0;"), "default: no opt-out");
  check(has(linnapp, "io.set_tune_optout(optout);"), "Linn opts out through the mask");
  // nothing writes the per-app Tuning setting any more
  const char *files[] = {"../src/OC_apps.cpp", "../src/OC_io_settings_menu.cpp",
      "../src/apps/LinnStrumentApp.h", "../src/apps/CaptainMIDI.h", "../src/PresetEngine.cpp",
      "../src/OscTuneScreen.cpp", "../src/apps/CalRoutinePorts.cpp"};
  for (const char *f : files)
    check(!has(slurp(f), "apply_value(\n                    OC::IOSettings::channel_setting(OC::IO_SETTING_A_TUNING") &&
          !has(slurp(f), "IO_SETTING_A_TUNING, phys") && !has(slurp(f), "IO_SETTING_A_TUNING, idx),\n                    value"),
          "no app writes the Tuning setting");
  // preset recall / app data cannot reach the mask (it is not a stored setting)
  check(!has(slurp("../src/PresetEngine.cpp"), "tune_optout"), "preset recall does not touch the mask");
  // Clear invalidates the table in all three paths
  check(has(slurp("../src/OscTuneScreen.cpp"), "channels[phys].Reset();"), "Tune screen Clear invalidates");
  check(has(slurp("../src/apps/CalRoutinePorts.cpp"), "ch.valid = false;"), "Cal Routine ResetAutotune invalidates");
  check(has(slurp("../src/OC_autotuner.h"), "global_settings.autotune_calibration_data.Reset();"),
        "autotuner long-press reset invalidates");
  // Calibr8or decides its own scale_factor compensation per written output
  {
    const std::string c8 = slurp("../src/apps/Calibr8or.h");
    check(has(c8, "if ( !io_settings().autotune_data_enabled(ch) )\n                output_cv"),
          "Calibr8or: tracking compensation follows the output being written");
    check(!has(c8, "if ( !io_settings().autotune_data_enabled(sel_chan) )\n                output_cv"),
          "Calibr8or: not the selected channel");
  }
  // Captain: outputs not carrying note pitch opt out, derived every tick
  {
    check(OC::TuneOptoutFromPitchBits(0x05, 8) == 0xFAu, "pitch bits 0,2 keep correction, others opt out");
    check(OC::TuneOptoutFromPitchBits(0xFF, 8) == 0u, "all pitch => no opt-out");
    check(OC::TuneOptoutFromPitchBits(0, 4) == 0xFu, "no pitch => all opt out");
    check(OC::TuneOptoutFromPitchBits(0x1FF, 8) == 0u, "bits beyond count ignored");
    const std::string cap = slurp("../src/apps/CaptainMIDI.h");
    check(has(cap, "if (map.IsPitch()) pitch_bits |= 1u << ch;"), "Captain collects pitch outputs");
    check(has(cap, "set_tune_optout(\n            OC::TuneOptoutFromPitchBits(pitch_bits, DAC_CHANNEL_COUNT))"),
          "Captain sets the opt-out mask from the live map in Controller");
  }
  // References autotuner works on a scratch table; the hardware table is only
  // written on a clean completion, never at run start
  {
    const std::string ref = slurp("../src/apps/References.h");
    check(has(ref, "autotune_scratch_.CopyFrom(calibration_data_);"), "autotuner starts from the scratch copy");
    check(!has(ref, "autotune_calibration_data_->CopyFrom"), "run start does not overwrite the hardware table");
    check(!has(ref, "autotune_calibration_data_->set_calibration_point"), "points go to the scratch table");
    check(has(ref, "if (!auto_error_ && autotune_scratch_.valid) {") &&
          has(ref, "*autotune_calibration_data_ = autotune_scratch_;"), "commit only on a clean complete run");
  }
  // References runs its measurement uncorrected
  check(has(slurp("../src/apps/References.h"), "set_tune_optout(optout)"),
        "References opts the output being autotuned out");
  if (fails) return 1;
  printf("test_tune_everywhere: ok\n");
  return 0;
}
