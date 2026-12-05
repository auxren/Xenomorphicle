// The oscillator Tune screen: glue between OscTune::Run, the DAC hold, the
// frequency counter and the display. Loop context only; everything is FLASHMEM.
//
// WHICH INDEX. One index serves everything here: the output's physical DAC
// channel, phys = CalRoutinePorts::PanelOutPhys(label), i.e. the runtime value
// of DAC_CHANNEL_A..H (A..H are variables, not 0..7: DAC::Init permutes them
// when the panel is flipped, OC_DAC.cpp:65-78).
//  * IO::Write hands IOFrameToChannel chan[i] = DAC_CHANNEL_A..H
//    (OC_io.cpp:118-128), which passes that channel to DAC::PitchToScaledDAC
//    (OC_io.cpp:107-109). There the same `channel` picks both
//    calibration_data_->calibrated_octaves[channel] and
//    autotune_calibration_data_->channels[channel] (OC_DAC.h:221-224).
//  * DAC::Hold(channel, code) stores held_values_[channel], which Update()
//    copies over values_[channel] (OC_DAC.h:187-190, 304-307): physical too.
//    The Cal Routine and the console hold the same way, through PanelOutPhys
//    (apps/CalRoutinePorts.cpp:72, 289-291; CvMeter.cpp:43, 228).
//  * OC::autotune_scale[] is saved beside channels[] under the same index
//    (OC_apps.cpp SaveTuneTablesToConfig).
// So for the output the user names A..H: Hold(phys), plain codes from
// calibrated_octaves[phys], result into channels[phys] and autotune_scale[phys].
// A host that marks tuned outputs must index by PanelOutPhys(label) as well.
#include "OscTuneScreen.h"

#ifdef __IMXRT1062__

#include <Arduino.h>
#include <stdio.h>
#include <string.h>

#include "OC_DAC.h"
#include "OC_apps.h"
#include "OC_calibration.h"
#include "OC_config.h"
#include "OC_global_settings.h"
#include "OC_ui.h"
#include "ScopeFmt.h"
#include "ScopeFreqService.h"
#include "ScopeSources.h"
#include "TuneScale.h"
#include "apps/CalRoutinePorts.h"
#include "src/drivers/display.h"

static_assert(OscTune::kPoints == OCTAVES + 1, "the run's table is the DAC's octave table");

namespace {

FLASHMEM int OutPhys(int label) { return CalRoutinePorts::PanelOutPhys(label); }

FLASHMEM void PrintAt(int x, int y, const char *s) {
  graphics.setPrintPos(x, y);
  graphics.print(s);
}

FLASHMEM void PrintR(int xr, int y, const char *s) {
  PrintAt(xr - 6 * (int)strlen(s), y, s);
}

// Legend and rules, as the LinnStrument app's pages. Footer: the press promises.
FLASHMEM void Chrome(const char *legend, const char *right, const char *foot_l, const char *foot_r) {
  PrintAt(2, 2, legend);
  if (right) PrintR(126, 2, right);
  graphics.drawHLine(0, 10, 128);
  graphics.drawHLine(0, 53, 128);
  if (foot_l) PrintAt(2, 55, foot_l);
  if (foot_r) PrintR(126, 55, foot_r);
}

constexpr int RowY(int r) { return 13 + 8 * r; }

}  // namespace

FLASHMEM bool OscTuneScreen::Tuned() const {
  const int phys = OutPhys(label_);
  return OC::global_settings.autotune_calibration_data.channels[phys].is_valid() ||
         OC::autotune_scale[phys] != 0;
}

FLASHMEM bool OscTuneScreen::Open(uint8_t out_label, OscTune::Scale s) {
  if (active()) Close();
  if (ScopeFreqSvc::ActiveSource() >= 0) return false;  // counter busy
  label_ = out_label < OscTuneGlue::kOutputs ? out_label : 0;
  scale_ = s == OscTune::Scale::V1 ? OscTune::Scale::V1 : OscTune::Scale::V1_2;
  cursor_ = ROW_OUTPUT;
  editing_ = false;
  busy_ = false;
  confirm_clear_ = false;
  have_last_ = false;
  view_ = View::SETUP;
  return true;
}

// IN L is listened to only during a run: the counter is selected here, not in Open().
FLASHMEM void OscTuneScreen::Start() {
  if (ScopeFreqSvc::ActiveSource() >= 0) { busy_ = true; return; }
  busy_ = false;
  confirm_clear_ = false;
  phys_ = (int8_t)OutPhys(label_);
  // The gate is the counter's own setting and outlives Select/Deselect (the
  // console can leave it SLOW): the run picks its own per point and EndRun
  // puts the old one back, whichever it was.
  slow_gate_ = ScopeFreqSvc::GetGate() == ScopeFreqSvc::Gate::SLOW;
  have_hz_ = false; last_hz_ = 0;
  for (double &h : point_hz_) h = 0;
  avg_.Reset();
  ScopeFreqSvc::SetGate(ScopeFreqSvc::Gate::SLOW);   // lowest point first: HoldNext picks per point
  ScopeFreqSvc::Select(ScopeSources::SRC_IN_L);
  selected_ = true;
  have_last_ = false;
  run_.Start(OC::calibration_data.dac.calibrated_octaves[phys_], scale_, OscTuneGlue::kPointMv);
  HoldNext();
  editing_ = false;
  view_ = View::RUNNING;
}

FLASHMEM void OscTuneScreen::HoldNext() {
  code_ = run_.Next().code;
  point_ = (int8_t)run_.point();
  OC::DAC::Hold(phys_, code_);
  holding_ = true;
  restart_ = true;
  avg_.Reset();
  // SLOW while the oscillator may be low (or not yet heard), FAST above.
  const ScopeFreqSvc::Gate g = OscTuneGlue::WantSlowGate(
      have_hz_, OscTuneGlue::GateHz(point_hz_, OscTune::kPoints, point_, last_hz_))
      ? ScopeFreqSvc::Gate::SLOW : ScopeFreqSvc::Gate::FAST;
  if (ScopeFreqSvc::GetGate() != g) ScopeFreqSvc::SetGate(g);
}

FLASHMEM void OscTuneScreen::EndRun() {
  if (holding_) { OC::DAC::Release(phys_); holding_ = false; }
  if (selected_) {
    ScopeFreqSvc::Deselect();
    ScopeFreqSvc::SetGate(slow_gate_ ? ScopeFreqSvc::Gate::SLOW : ScopeFreqSvc::Gate::FAST);
    slow_gate_ = false;
    selected_ = false;
  }
  restart_ = false;
}

// Only ever called with the run DONE: a failed run's table is partly tuned.
FLASHMEM void OscTuneScreen::Commit() {
  // Written while the output is still held, so the app's pitch never plays
  // through a half-copied table.
  OC::global_settings.autotune_calibration_data.channels[phys_].CopyFrom(run_.outcome().table);
  OC::autotune_scale[phys_] = (uint8_t)scale_;
  EndRun();
  // Saved now: a runtime app switch reloads the globals and would drop it.
  OC::SaveGlobalSettingsNow();
}

FLASHMEM void OscTuneScreen::Clear() {
  if (!Tuned()) return;
  const int phys = OutPhys(label_);
  OC::global_settings.autotune_calibration_data.channels[phys].Reset();
  OC::autotune_scale[phys] = 0;
  OC::SaveGlobalSettingsNow();
}

FLASHMEM void OscTuneScreen::Close() {
  if (view_ == View::RUNNING) run_.Abort();
  EndRun();
  confirm_clear_ = false;
  view_ = View::CLOSED;
}

FLASHMEM void OscTuneScreen::Loop(uint32_t now_ms) {
  if (view_ != View::RUNNING) return;
  ScopeFreqSvc::Poll();
  if (restart_) { pacer_.Restart(now_ms); restart_ = false; }

  ScopeFreq::Result r;
  const bool have = ScopeFreqSvc::Read(&r);
  if (have) { last_ = r; have_last_ = true; }

  switch (pacer_.Step(now_ms, have, have ? r.seq : 0)) {
    case OscTuneGlue::Pacer::Take::WAIT: return;
    case OscTuneGlue::Pacer::Take::READING: {
      const OscTuneGlue::Averager::Out o = avg_.Add(r);
      if (o == OscTuneGlue::Averager::Out::MORE) return;
      if (avg_.reading().ok) { have_hz_ = true; last_hz_ = avg_.reading().hz; point_hz_[point_] = last_hz_; }
      pacer_.Delivered(now_ms);
      run_.OnReading(avg_.reading());
      break;
    }
    case OscTuneGlue::Pacer::Take::TIMEOUT:
      avg_.Reset();
      run_.OnReading(OscTune::Reading{false, 0.0});
      break;
  }

  switch (run_.phase()) {
    case OscTune::Phase::DONE:
      Commit();
      view_ = View::RESULT;
      break;
    case OscTune::Phase::FAILED:
    case OscTune::Phase::IDLE:
      EndRun();  // nothing stored
      view_ = View::RESULT;
      break;
    default:
      // A reading can move the run on by more than one point, or leave the code
      // as it is (the scan reads twice): hold and settle only on a change.
      if (run_.Next().code != code_ || run_.point() != point_) HoldNext();
      break;
  }
}

FLASHMEM void OscTuneScreen::HandleButton(const UI::Event &event) {
  if (event.type != UI::EVENT_BUTTON_PRESS) return;
  const bool l = event.control == OC::CONTROL_BUTTON_L;
  const bool r = event.control == OC::CONTROL_BUTTON_R;
  switch (view_) {
    case View::SETUP:
      if (l) { Close(); return; }
      if (!r) return;
      busy_ = false;
      switch (cursor_) {
        case ROW_START: Start(); break;
        case ROW_CLEAR:
          // Two presses: the first only asks.
          if (confirm_clear_) { Clear(); confirm_clear_ = false; }
          else confirm_clear_ = Tuned();
          break;
        default: editing_ = !editing_; break;
      }
      break;
    case View::RUNNING:
      if (!l) return;
      run_.Abort();
      EndRun();
      view_ = View::RESULT;
      break;
    case View::RESULT:
      if (l) { Close(); return; }
      if (!r) return;
      // After a failure R tries again, same output and scale. A refused start
      // (counter taken meanwhile) lands on setup, which says so.
      if (run_.phase() != OscTune::Phase::DONE) Start();
      if (view_ != View::RUNNING) view_ = View::SETUP;
      break;
    default: break;
  }
}

FLASHMEM void OscTuneScreen::HandleEncoder(const UI::Event &event) {
  if (view_ != View::SETUP || event.control != OC::CONTROL_ENCODER_R || !event.value) return;
  const int dir = event.value > 0 ? 1 : -1;
  busy_ = false;
  confirm_clear_ = false;
  if (!editing_) {
    const int c = (int)cursor_ + dir;
    cursor_ = (uint8_t)(c < 0 ? 0 : c >= ROW_COUNT ? ROW_COUNT - 1 : c);
  } else if (cursor_ == ROW_OUTPUT) {
    const int o = (int)label_ + dir;
    label_ = (uint8_t)(o < 0 ? 0 : o >= OscTuneGlue::kOutputs ? OscTuneGlue::kOutputs - 1 : o);
  } else if (cursor_ == ROW_SCALE) {
    scale_ = dir > 0 ? OscTune::Scale::V1_2 : OscTune::Scale::V1;
  }
}

FLASHMEM void OscTuneScreen::Draw() const {
  char b[32];
  const char *scale = OscTuneGlue::ScaleText((uint8_t)scale_);

  if (view_ == View::SETUP) {
    const char *foot_r = "R EDIT";
    if (editing_) foot_r = "R DONE";
    else if (cursor_ == ROW_START) foot_r = "R START";
    else if (cursor_ == ROW_CLEAR) foot_r = !Tuned() ? nullptr : confirm_clear_ ? "R SURE?" : "R CLEAR";
    Chrome("TUNE", "IN L", "L BACK", foot_r);

    static const char *const labels[ROW_COUNT] = {"Output", "Scale", "Start", "Clear"};
    for (int r = 0; r < ROW_COUNT; ++r) {
      const int y = RowY(r);
      PrintAt(2, y, labels[r]);
      if (r == ROW_OUTPUT) {
        const char l[2] = {OscTuneGlue::OutLetter(label_), 0};
        PrintAt(72, y, l);
      } else if (r == ROW_SCALE) {
        PrintAt(72, y, scale);
      }
      if (r == cursor_) {
        if (editing_) graphics.invertRect(71, y - 1, 56, 9);
        else graphics.invertRect(1, y - 1, 70, 9);
      }
    }
    if (busy_) {
      PrintAt(2, RowY(4), BusyText());
    } else if (confirm_clear_) {
      snprintf(b, sizeof b, "Clear %c tuning?", OscTuneGlue::OutLetter(label_));
      PrintAt(2, RowY(4), b);
    } else {
      const int phys = OutPhys(label_);
      OscTuneGlue::StateText(b, sizeof b, label_,
          OC::global_settings.autotune_calibration_data.channels[phys].is_valid(),
          OC::autotune_scale[phys]);
      PrintAt(2, RowY(4), b);
    }
    return;
  }

  snprintf(b, sizeof b, "TUNE %c", OscTuneGlue::OutLetter(label_));

  if (view_ == View::RUNNING) {
    Chrome(b, scale, "L STOP", nullptr);
    PrintAt(2, RowY(0), run_.phase() == OscTune::Phase::SCAN ? "Finding range" : "Tuning");
    snprintf(b, sizeof b, "Point %d/%d", run_.point(), OscTune::kPoints - 1);
    PrintAt(2, RowY(1), b);
    if (have_last_ && last_.status == ScopeFreq::Status::OK) {
      char hz[16];
      ScopeFmt::Fixed(hz, sizeof hz, last_.hz, 2);
      snprintf(b, sizeof b, "%s Hz", hz);
      PrintAt(2, RowY(2), b);
    } else {
      PrintAt(2, RowY(2), ScopeFreq::StatusText(have_last_ ? last_.status : ScopeFreq::Status::WARMING));
    }
    return;
  }

  if (view_ != View::RESULT) return;
  const bool done = run_.phase() == OscTune::Phase::DONE;
  Chrome(b, scale, "L BACK", done ? "R SETUP" : "R RETRY");
  const OscTune::Outcome &o = run_.outcome();
  if (done) {
    OscTuneGlue::SpanText(b, sizeof b, o.first, o.last);
    PrintAt(2, RowY(0), b);
    PrintAt(2, RowY(1), "Saved");
    if (OscTuneGlue::LowHintLine(o, 0)) {
      PrintAt(2, RowY(2), OscTuneGlue::LowHintLine(o, 0));
      PrintAt(2, RowY(3), OscTuneGlue::LowHintLine(o, 1));
    }
  } else {
    OscTuneGlue::Lines lines;
    OscTuneGlue::FailLines(o.fail, o.point, &lines);
    PrintAt(2, RowY(0), lines.a);
    if (lines.b[0]) PrintAt(2, RowY(1), lines.b);
    PrintAt(2, RowY(lines.b[0] ? 2 : 1), "Nothing changed");
  }
}

#endif  // __IMXRT1062__
