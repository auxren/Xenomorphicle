// Copyright 2019 Patrick Dowling
//
// Author: Patrick Dowling (pld@gurkenkiste.com)
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
// 
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
// 
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.
// 
// See http://creativecommons.org/licenses/MIT/ for more information.
//
#ifndef OC_IO_SETTINGS_MENU_H_
#define OC_IO_SETTINGS_MENU_H_

#include <array>
#include "OC_io.h"
#include "OC_menus.h"
#include "OC_ui.h"
#include "OC_visualfx.h"
#include "OscTuneScreen.h"

namespace OC {

class AppBase;

class IOSettingsMenu {
public:

  void Edit(AppBase *app);
  // Every way out of the menu comes through here (its own exit presses, the
  // app's suspend and resume, a re-open), so a Tune run never outlives it.
  void Close();

  inline bool active() const {
    return io_settings_ != nullptr;
  }

  // Loop context, every main-loop pass while the menu is open (DispatchLoop):
  // drives a Tune run.
  void Update();

  void Draw() const;
  UiMode DispatchEvent(const UI::Event &event);

private:
  menu::ScreenCursor<menu::kScreenLines> cursor_;
  int selected_channel_ = 0;

  IOSettings *io_settings_ = nullptr;
  IOConfig io_config_;

  vfx::Marquee<11> marquee_;

  // Cached labels
  char labels_[IOSettings::kSettingsPerChannel][kMaxIOLabelLength + 1];

  // The oscillator Tune screen, opened from the "Tune (IN L)" row. While it is
  // active it draws and takes L/R and both encoders in place of the menu.
  OscTuneScreen tune_;
  bool tune_busy_ = false;  // Open was refused: the counter is taken

  bool autotune_available() const;
  void SetChannel(int channel);
  void OpenTune();
  // The Tune screen reports how a run ended: a stored tune sets the output's
  // Tuning setting to Auto, a Clear to Off (OscTuneGlue::TuningAfter).
  static void OnTuneEnd(void *self, OscTuneGlue::RunEnd end, int phys);
};

} // namespace OC

#endif // OC_IO_SETTINGS_MENU_H_
