// The oscillator Tune screen: pick a CV output and a scale, then let the run
// (OscTune.h) step that output, listen to the oscillator on IN L and store the
// correction in the output's autotune table.
//
// Hosted by an app or a menu: while active() the host calls Loop() from its own
// Loop (loop context, never an ISR), Draw() instead of its own drawing, and
// passes every button and encoder event to HandleButton()/HandleEncoder(). The
// host calls Close() when it suspends. The screen closes itself on L BACK.
//
// During a run the screen owns the chosen output (DAC::Hold, so the hosting
// app keeps running and only loses that output) and the frequency counter
// (ScopeFreqSvc on IN L). Both are handed back when the run ends, fails, is
// stopped, or on Close(). Only a finished run stores anything.
#pragma once
#include <stdint.h>
#include "OscTune.h"
#include "OscTuneGlue.h"
#include "ScopeFreq.h"

namespace UI { struct Event; }

class OscTuneScreen {
 public:
  // out_label 0..7 = output A..H. False, and the screen stays closed, when the
  // frequency counter is taken (the Scope app holds it): show BusyText().
  bool Open(uint8_t out_label, OscTune::Scale s);
  bool active() const { return view_ != View::CLOSED; }
  bool running() const { return view_ == View::RUNNING; }
  void Loop(uint32_t now_ms);
  void Draw() const;
  void HandleButton(const UI::Event &event);
  void HandleEncoder(const UI::Event &event);
  void Close();  // abort, release, deselect; nothing is stored
  // The host is told how a run or a Clear ended, with the physical DAC channel
  // it concerned (OC_io_settings_menu.cpp sets the output's Tuning setting from
  // it). Called after the table and GLOBALS are written. No hook: nobody told.
  using EndHook = void (*)(void *ctx, OscTuneGlue::RunEnd end, int phys);
  void SetEndHook(EndHook hook, void *ctx) { hook_ = hook; hook_ctx_ = ctx; }
  static const char *BusyText() { return "Counter busy"; }

 private:
  enum class View : uint8_t { CLOSED, SETUP, RUNNING, RESULT };
  enum Row : uint8_t { ROW_OUTPUT, ROW_SCALE, ROW_START, ROW_CLEAR, ROW_COUNT };

  void Start();
  void Clear();
  void HoldNext();
  void EndRun();
  void Commit();
  bool Tuned() const;
  void Report(OscTuneGlue::RunEnd end, int phys) { if (hook_) hook_(hook_ctx_, end, phys); }

  EndHook hook_ = nullptr;
  void *hook_ctx_ = nullptr;

  OscTune::Run run_;
  OscTuneGlue::Pacer pacer_;
  ScopeFreq::Result last_;
  View view_ = View::CLOSED;
  OscTune::Scale scale_ = OscTune::Scale::V1_2;
  uint8_t label_ = 0;     // panel output, 0..7 = A..H
  uint8_t cursor_ = ROW_OUTPUT;
  int8_t phys_ = 0;       // the output's physical DAC channel while a run holds it
  int8_t point_ = 0;      // the run's point the held code belongs to
  uint16_t code_ = 0;     // the code held now
  bool editing_ = false;
  bool busy_ = false;     // Start was refused: the counter is taken
  bool confirm_clear_ = false;  // Clear was pressed once: the next R press clears
  bool slow_gate_ = false;      // the counter's gate was SLOW before the run: put it back
  bool holding_ = false;  // DAC::Hold is ours
  bool selected_ = false; // the counter's source is ours
  bool restart_ = false;  // the held code changed: restart the settle on the next Loop
  bool have_last_ = false;
};
