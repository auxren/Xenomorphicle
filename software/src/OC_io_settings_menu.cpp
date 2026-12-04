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

#include <Arduino.h>

#include "OC_config.h"
#include "OC_apps.h"
#include "OC_core.h"
#include "OC_cv_utils.h"
#include "OC_global_settings.h"
#include "OC_menus.h"
#include "OC_bitmaps.h"
#include "OC_strings.h"
#include "OC_ui.h"
#include "OC_io_settings_menu.h"
#include "apps/CalRoutinePorts.h"

// NOTE The marquee thing is a bit how-ya-doing, and only applies to CV
// labels since they are potentially long. Since it only scrolls a substring
// it was "easier" to just overwrite the area; this is slightly wasteful but
// drawing is generally low-priority anyway, and the book-keeping is often
// more complex (similarly for avoid redraws). There are a couple of gotchas
// since it assumes the label string format with a "CHx " prefix.
// The TRx item doesn't have anything settable so it's hopefully long enough,
// but would require a separate (longer) marquee if not.

namespace OC {

static constexpr size_t kLabelVisibleChars = 10;

// One row past the channel's settings: an action, not a setting. It has no
// value in IOSettings, so nothing may index the settings with it.
static constexpr int kRowTune = IO_SETTING_A_TUNING + 1;
static_assert(kRowTune == IOSettings::kSettingsPerChannel, "the Tune row follows the channel's last setting");

void IOSettingsMenu::Edit(AppBase *app)
{
  tune_.Close();
  tune_busy_ = false;
  io_settings_ = &app->mutable_io_settings();
  io_config_.Reset();
  app->GetIOConfig(io_config_);

  cursor_.Init(IO_SETTING_CV1_GAIN, kRowTune);
  cursor_.set_editing(false);

  selected_channel_ = -1;
  memset(labels_, 0, sizeof(labels_));
  SetChannel(0);
}

void IOSettingsMenu::Close()
{
  // A run in progress is abandoned: its output and the counter go back.
  tune_.Close();
  tune_busy_ = false;
  io_settings_ = nullptr;
}

void IOSettingsMenu::Update()
{
  marquee_.Update();
  if (tune_.active())
    tune_.Loop(millis());
}

// The Tune screen names panel outputs; this menu's channel k is the physical
// DAC channel k (IO::Write indexes values, settings and the autotune tables by
// DAC_CHANNEL_x, OC_io.cpp IOFrameToChannel), so find the panel output whose
// physical channel is k. Tune then writes the very table the Tuning row above
// reads (autotune_calibration_data.channels[k]). The 1.2 V/oct default is the
// Buchla scale; the screen lets the user change it.
FLASHMEM void IOSettingsMenu::OnTuneEnd(void *self, OscTuneGlue::RunEnd end, int phys)
{
  IOSettingsMenu *m = static_cast<IOSettingsMenu *>(self);
  const OscTuneGlue::TuningChange c = OscTuneGlue::TuningAfter(end);
  if (!c.apply || !m->io_settings_ || phys < 0 || phys >= DAC_CHANNEL_COUNT) return;
  // The app's setting; the Tune screen already saved GLOBALS.
  m->io_settings_->apply_value(IOSettings::channel_setting(IO_SETTING_A_TUNING, phys), c.value);
  // And written now, so a power cut right after a tune keeps it. CONFIG_RELOAD
  // handback only: the menu stays open and held notes stay.
  SaveAppDataNow();
}

FLASHMEM void IOSettingsMenu::OpenTune()
{
  tune_.SetEndHook(&IOSettingsMenu::OnTuneEnd, this);
  int label = selected_channel_;
  for (int l = 0; l < DAC_CHANNEL_COUNT; ++l) {
    if (CalRoutinePorts::PanelOutPhys(l) == selected_channel_) {
      label = l;
      break;
    }
  }
  tune_busy_ = !tune_.Open(static_cast<uint8_t>(label), OscTune::Scale::V1_2);
}

void IOSettingsMenu::Draw() const
{
#ifdef ARDUINO_TEENSY41
  using TitleBar = menu::TitleBar<menu::kDefaultMenuStartX, 8, 2>;
#else
  using TitleBar = menu::QuadTitleBar;
#endif
  if (tune_.active()) {
    tune_.Draw();
    return;
  }

  auto channel = selected_channel_;

  TitleBar::Draw(io_settings_->status_mask());
  for (int i = 0; i < DAC_CHANNEL_COUNT; ++i) {
    TitleBar::SetColumn(i);
    graphics.print((char)('A' + i));
//    graphics.movePrintPos(8, 0);
//    graphics.printBitmap8(8, bitmap_output_mode_8 + io_config_.outputs[i].mode * 8);
  }
  TitleBar::Selected(channel);

  menu::SettingsList<menu::kScreenLines, 0, menu::kDefaultValueX> settings_list(cursor_);
  menu::SettingsListItem list_item;

  while (settings_list.available()) {
    const int row = settings_list.Next(list_item);
    if (kRowTune == row) {
      list_item.DrawCharName("Tune (IN L)");
      if (tune_busy_) {
        graphics.setPrintPos(list_item.endx, list_item.y + menu::kTextDy);
        graphics.print_right("Busy");
      }
      list_item.DrawCustom();
      continue;
    }
    const IO_SETTING setting = static_cast<IO_SETTING>(row);
    const int value = io_settings_->get_value(IOSettings::channel_setting(setting, channel));
    const auto &attr = IOSettings::value_attributes(IOSettings::channel_setting(setting, channel));

    const auto &output_desc = io_config_.outputs[channel];

    switch (setting) {
    case IO_SETTING_A_SCALING: {
      graphics.drawBitmap8(list_item.x + 13, list_item.y + 2, 8, bitmap_output_mode_8 + output_desc.mode * 8);
      if (output_desc.mode == OUTPUT_MODE_PITCH) {
        list_item.DrawCustomName(labels_[IO_SETTING_A_SCALING], value, attr);
      } else {
        list_item.DrawCharName(labels_[IO_SETTING_A_SCALING]);
        list_item.DrawCustom();
      }
    }
    break;

    case IO_SETTING_CV1_GAIN: {
      list_item.DrawCustomName<false, 15>(labels_[IO_SETTING_CV1_GAIN], value, attr, 0);
      if (list_item.selected && !list_item.editing)
        marquee_.Draw(list_item.x + menu::kIndentDx + 24, list_item.y + menu::kTextDy);
      list_item.DrawCustom();
    }
    break;

    case IO_SETTING_A_TUNING:
      if (OUTPUT_MODE_PITCH == output_desc.mode) {
        if (autotune_available()) {
          list_item.DrawDefault(value, attr);
        } else {
          // Perhaps also show if enabled, but not actually available?
          list_item.DrawCustomValue(attr, "----");
        }
      } else {
        list_item.DrawCustomValue(attr, "N/A");
      }
    break;

    case IO_SETTING_TR1: {
      list_item.DrawCharName(labels_[IO_SETTING_TR1], 0);
      list_item.DrawCustom();
    }
    break;

    case IO_SETTING_CV1_FILTER:
    default:
      list_item.DrawDefault(value, attr);
    break;
    }
  }
}

bool IOSettingsMenu::autotune_available() const
{
  return global_settings.autotune_calibration_data.channels[selected_channel_].is_valid();
}

void IOSettingsMenu::SetChannel(int channel)
{
  static_assert(ADC_CHANNEL_COUNT == DAC_CHANNEL_COUNT, "different number of DAC and ADC channels, OH NO!!!");

  if (channel != selected_channel_) {
    selected_channel_ = channel;
    cursor_.set_editing(false);

    const auto &input = io_config_.cv[channel];
    sprintf(labels_[IO_SETTING_CV1_GAIN], "%s %.32s",
             Strings::cv_input_names_none[1 + channel],
             input.label[0] ? input.label : "--");

    // IO_SETTING_CV1_FILTER = default

    if (channel < DIGITAL_INPUT_COUNT) {
      const auto &di = io_config_.digital_inputs[channel];
      sprintf(labels_[IO_SETTING_TR1], "%s %.32s",
               Strings::trigger_input_names_none[1 + channel],
               di.label[0] ? di.label : "--");
    } else {
      sprintf(labels_[IO_SETTING_TR1], "%s", "----");
    }

    const auto &output = io_config_.outputs[channel];
    sprintf(labels_[IO_SETTING_A_SCALING], "#%s  %.10s",
             Strings::capital_letters[channel],
             output.label);

    // IO_SETTING_A_TUNING = handled in Draw

    if (cursor_.cursor_pos() < IOSettings::kSettingsPerChannel)
      marquee_.Init(labels_[cursor_.cursor_pos()] + 4);
  }
}

UiMode IOSettingsMenu::DispatchEvent(const UI::Event &event)
{
  UiMode ui_mode = UI_MODE_MENU;
  if (tune_.active()) {
    // L (back/stop), R and both encoders are the screen's. Any other press
    // leaves the menu as it always has, and Close() takes the screen with it.
    if (UI::EVENT_ENCODER == event.type) {
      tune_.HandleEncoder(event);
      return ui_mode;
    }
    if (CONTROL_BUTTON_L == event.control || CONTROL_BUTTON_R == event.control) {
      tune_.HandleButton(event);
      return ui_mode;
    }
  }
  if (UI::EVENT_ENCODER == event.type)
    tune_busy_ = false;

  if (UI::EVENT_BUTTON_PRESS == event.type) {
    switch (event.control) {
      case CONTROL_BUTTON_UP:
        ui_mode = UI_MODE_SCREENSAVER;
        // fall thru to Close
      default:
        Close();
      case CONTROL_BUTTON_L: // ignore
        break;

      case CONTROL_BUTTON_R: {
        bool toggle_editing = false;
        switch(cursor_.cursor_pos()) {
        case IO_SETTING_A_SCALING:
          if (OUTPUT_MODE_PITCH == io_config_.outputs[selected_channel_].mode)
            toggle_editing = true;
        break;
        case IO_SETTING_A_TUNING:
          if (OUTPUT_MODE_PITCH == io_config_.outputs[selected_channel_].mode &&
              autotune_available())
            toggle_editing = true;
        break;
        case kRowTune:
          OpenTune();
        break;
        default:
          toggle_editing = true;
        break;
        }
        if (toggle_editing) {
          cursor_.toggle_editing();
          marquee_.Reset();
        }
      }
      break;
    }
  } else if (UI::EVENT_ENCODER == event.type) {
    switch(event.control) {
    case CONTROL_ENCODER_L: {
      int selected_channel = selected_channel_ + event.value;
      CONSTRAIN(selected_channel, 0, DAC_CHANNEL_COUNT - 1);
      SetChannel(selected_channel);
    }
    break;
    case CONTROL_ENCODER_R:
    if (cursor_.editing()) {
      io_settings_->change_value(
          IOSettings::channel_setting(
              static_cast<IO_SETTING>(cursor_.cursor_pos()),
              selected_channel_),
          event.value);
    } else {
      auto old_pos = cursor_.cursor_pos();
      cursor_.Scroll(event.value);
      if (cursor_.cursor_pos() != old_pos && IO_SETTING_CV1_GAIN == cursor_.cursor_pos())
        marquee_.Init(labels_[cursor_.cursor_pos()] + 4);
    }
    break;
    }
  }
  return ui_mode;
}

} // namespace OC
