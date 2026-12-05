// Copyright (c) 2015, 2016 Max Stadler, Patrick Dowling
//
// Original Author : Max Stadler
// Heavily modified: Patrick Dowling (pld@gurkenkiste.com)
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

// Main startup/loop for O&C firmware

#include <Arduino.h>
#include <EEPROM.h>

#include "OC_core.h"
#include "OC_app_switcher.h"
#include "OC_apps.h"
#include "OC_DAC.h"
#include "OC_debug.h"
#include "RtStats.h"
#include "OC_gpio.h"
#include "OC_global_settings.h"
#include "OC_ADC.h"
#include "OC_calibration.h"
#include "OC_digital_inputs.h"
#include "OC_menus.h"
#include "OC_strings.h"
#include "OC_ui.h"
#include "OC_options.h"
#include "src/drivers/display.h"
#include "src/drivers/USBTMCDevice.h"
#include "apps/CalRoutinePorts.h"
#include "CalRec.h"
#include "Cal251eFlow.h"
#include "Cal259eFlow.h"
#include "src/drivers/ADC/OC_util_ADC.h"
#include "util/util_debugpins.h"
#include "HSMIDI.h"

#include "PhzConfig.h"
#include "PresetEngine.h"
#include "PresetBus.h"
#include "BusCapture.h"
#include "PresetBusUI.h"
#include "FwCardScreen.h"
#include "XyChord.h"
#include "Bus200eBridgeUsb.h"
#include "HSUtils.h"
#include "CvMeter.h"
#include "ClockStats.h"
#include "ScopeFreqConsole.h"
#include "ScopeFreqLine.h"
#include "ScopeFreqService.h"
#include "ScopeSources.h"

void CaptainDumpProfiles();  // CaptainMIDI.h (global scope)
void CaptainMidiHealth();    // CaptainMIDI.h (global scope)

#if defined(ARDUINO_TEENSY41)
USBHost thisUSB;
USBHub hub1(thisUSB);
// These MUST stay in DTCM: their member arrays are the EHCI DMA buffers,
// and USBHost_t36's midi/ehci paths do NO cache maintenance - DTCM is
// non-cacheable (EHCI reaches it via the CM7 AHBS backdoor), while RAM2 is
// write-back cached and silently corrupts host MIDI both directions.
// (Stack headroom is bought by app_container living in RAM2 instead.)
MIDIDevice_BigBuffer usbHostMIDI[2] {
  MIDIDevice_BigBuffer(thisUSB),
  MIDIDevice_BigBuffer(thisUSB)
};
// Bench DMM over USBTMC (calibration). Same rule, same reason: its member
// arrays are EHCI DMA buffers and qTD/QH pools, so it lives here in DTCM.
USBTMCDevice usbMeter(thisUSB);
MIDI_CREATE_INSTANCE(HardwareSerial, Serial8, MIDI1);
#include "AudioIO.h"
#include "AudioGraphOrder.h"
#include "AudioLoopbackProbe.h"
#include "usb_desc.h"
#include "Wire.h"
#ifdef MULTIBOOT
#include "util/cachedisable.h"
#endif

FLASHMEM
void ScanI2C() {
  noInterrupts();

  Serial.println("...Scanning i2c addresses...");
  uint8_t error;
  for (uint8_t address = 1; address < 127; address++) {
    // The i2c_scanner uses the return value of
    // the Write.endTransmisstion to see if
    // a device did acknowledge to the address.
    Wire.beginTransmission(address);
    error = Wire.endTransmission();

    if (error == 0) {
      Serial.print("I2C device found at address 0x");
      if (address < 16) Serial.print("0");
      Serial.println(address, HEX);
    } else if (error == 4) {
      Serial.print("Unknown error at address 0x");
      if (address < 16) Serial.print("0");
      Serial.println(address, HEX);
    } //else { Serial.print("Nothing happened at address 0x"); }
  }

  interrupts();
}
#endif // ARDUINO_TEENSY41

uint_fast8_t MENU_REDRAW = true;
volatile uint32_t loop_counter = 0;   // main-loop rate, read by DebugDump
static OC::UiMode ui_mode = OC::UI_MODE_MENU;
static OC::IOFrame io_frame;

/*  ------------------------ UI timer ISR ---------------------------   */

IntervalTimer UI_timer;

void FASTRUN UI_timer_ISR() {
  OC_DEBUG_PROFILE_SCOPE(OC::DEBUG::UI_cycles);
  OC::ui.Poll();
  OC_DEBUG_RESET_CYCLES(OC::ui.ticks(), 2048, OC::DEBUG::UI_cycles);
}

/*  ------------------------ core timer ISR ---------------------------   */
IntervalTimer CORE_timer;
volatile bool OC::CORE::app_isr_enabled = false;
volatile bool OC::CORE::display_update_enabled = false;
volatile bool OC::CORE::app_loop_enabled = false;
volatile uint32_t OC::CORE::ticks = 0;

void FASTRUN CORE_timer_ISR() {
  DEBUG_PIN_SCOPE(OC_GPIO_DEBUG_PIN2);
  OC_DEBUG_PROFILE_SCOPE(OC::DEBUG::ISR_cycles);
  // budget bookkeeping: DWT, because it keeps counting while interrupts
  // are masked (a stalled ISR shows up as one late entry) and the
  // profiler's max above is wiped every 16384 ticks
  const uint32_t rt_entry = ARM_DWT_CYCCNT;
  OC::RT::CoreIsrEntry(rt_entry);
  // Bus capture (every T41 PRESET_BUS build): one byte compare unless a
  // capture has triggered; then it stops the sampling timer when the
  // post-trigger time is up, so the stop never waits for the main loop.
  BusCap::Poll();

  using namespace OC;

  // DAC and display share SPI. By first updating the DAC values, then starting
  // a DMA transfer to the display things are fairly nicely interleaved. In the
  // next ISR, the display transfer is finalized (CS update).

  display::Flush();
  DAC::Update();
  display::Update();

  // see OC_ADC.h for details; empirically (with current parameters), Scan_DMA() picks up new samples @ 5.55kHz
  OC::ADC::Scan_DMA();

  // Pin changes are tracked in separate ISRs, so depending on prio it might
  // need extra precautions. Note: This call is required to clear flags
  DigitalInputs::Scan();

  ++CORE::ticks;
  if (CORE::app_isr_enabled) {
    OC::app_switcher.Process(&io_frame);
  }

  OC_DEBUG_RESET_CYCLES(OC::CORE::ticks, 16384, OC::DEBUG::ISR_cycles);
  OC::RT::CoreIsrExit(rt_entry);
}

/*       ---------------------------------------------------------         */

#ifdef MULTIBOOT
extern "C" {
  static void jump_to_alt(uint32_t choice) {
    const uint32_t JUMP_ADDR = 0x60000000 + (choice * 0x100000);
    uint32_t instptr = JUMP_ADDR + 0x1000 + sizeof(uint32_t);
    uint32_t instaddr = *(uint32_t*)instptr;
    ((void (*)(void))instaddr)();
  }
}

// boot-time only; noinline so FLASHMEM sticks (free-function LTO rule)
FLASHMEM __attribute__((noinline)) void BootMenu() {
  bool save = false;
  int choice = -1;

  while (true) {
    const bool z_held = OC::ui.read_immediate(OC::CONTROL_BUTTON_Z);
    const bool a_held = OC::ui.read_immediate(OC::CONTROL_BUTTON_A);
    const bool b_held = OC::ui.read_immediate(OC::CONTROL_BUTTON_B);
    const bool x_held = OC::ui.read_immediate(OC::CONTROL_BUTTON_X);
    const bool y_held = OC::ui.read_immediate(OC::CONTROL_BUTTON_Y);
    const bool any_held = (a_held || b_held || z_held || x_held || y_held);

    if (a_held) choice = 0;
    if (b_held) choice = 1;
    if (x_held) choice = 2;
    if (y_held) choice = 3;
    if (choice > -1) {
      OC::calibration_data.set_bootchoice(choice);
      // Z arms the EEPROM write, and it is re-checked on EVERY pass. It used
      // to be checked only inside an `if (bootchoice() != choice)` guard,
      // which could only ever be true on the FIRST pass that saw the button:
      // set_bootchoice() makes bootchoice()==choice immediately, so from the
      // second pass on the guard was false and `save` could never be armed
      // again. Pressing the slot button a moment before reaching for Z --
      // or re-picking the slot already stored -- therefore changed the
      // in-memory value, showed the row highlighted as if it had taken, and
      // wrote nothing. The next boot read the old value out of EEPROM and
      // went straight back to the mode the user had just tried to leave,
      // with no way to tell that the menu had silently done nothing. Cost a
      // real recovery session; flashing does not clear bootchoice, so the
      // module cannot be freed by reflashing either.
      if (z_held) {
        save = true;
      }
      if (!any_held)
        break;
    }

    GRAPHICS_BEGIN_FRAME(true);
    graphics.setPrintPos(1, 5);
    graphics.print("USB Device Mode:");

    graphics.setPrintPos(1, 15);
    graphics.print("A: MIDI + Audio");
    if (any_held && 0 == OC::calibration_data.bootchoice()) {
      graphics.invertRect(1, 15, 127, 9);
    }
    graphics.setPrintPos(1, 25);
    graphics.print("B: MIDI");
    if (any_held && 1 == OC::calibration_data.bootchoice()) {
      graphics.invertRect(1, 25, 127, 9);
    }
    graphics.setPrintPos(1, 35);
    graphics.print("X: MTP + O_C Stock");
    if (any_held && 2 == OC::calibration_data.bootchoice()) {
      graphics.invertRect(1, 35, 127, 9);
    }
    graphics.setPrintPos(1, 45);
    graphics.print("Y: (HW Debug)");
    if (any_held && 3 == OC::calibration_data.bootchoice()) {
      graphics.invertRect(1, 45, 127, 9);
    }

    graphics.setPrintPos(1, 55);
    // Says which of the two things is about to happen, rather than only what
    // to do: without Z the pick lasts this boot only, with Z it is written.
    // The silent-no-op bug above was invisible partly because this row read
    // the same either way.
    graphics.print(save ? "SAVED on release" : "(hold Z to set)");
    GRAPHICS_END_FRAME();

    delay(10);
  }

  if (save) {
    OC::calibration_save();
  }
}
#endif

// ---------------------------------------------------------------------------
// Crash forensics + hardware watchdog (T4.x)
// ---------------------------------------------------------------------------
#if defined(__IMXRT1062__)
// The core never zeroes .bss.dma (DMAMEM is documented as uninitialized), so
// C++ objects placed there boot with garbage in any member their constructor
// doesn't touch - USBHost_t36 state machines rely on bss-zero and lock up.
// Zero the section here: ResetHandler calls this hook after the DTCM bss
// clear and BEFORE __libc_init_array (C++ ctors). .bss.dma is the first
// section in RAM2 (origin 0x20200000) and ends at _heap_start per the .ld.
extern unsigned long _heap_start;
// Boot timestamps for the firmware-card race (bench 2026-10-20: setup() is
// entered at ~+300 ms whatever the core's USB delays are set to): millis()
// at the core's middle hook (before the USB delays and the C++ constructors)
// and at its late hook (after the USB delays, before the constructors).
volatile uint32_t boot_ms_middle_hook = 0, boot_ms_late_hook = 0;
extern "C" FLASHMEM void startup_middle_hook(void) {
  boot_ms_middle_hook = millis();
  memset((void *)0x20200000, 0, (uint32_t)&_heap_start - 0x20200000u);
}
extern "C" FLASHMEM void startup_late_hook(void) {
  boot_ms_late_hook = millis();
}

FLASHMEM static void print_build_stamp(Print &out);  // defined with SelfTest

// Capture CrashReport text at boot so it can be appended to CRASH.LOG once
// LittleFS is mounted (the Serial print is gone if nobody was watching).
// buffer lives in RAM2 (DMAMEM) - DTCM stack headroom is precious,
// especially in the dbg env (a 1KB DTCM buffer here caused a real stack
// overflow into the MPU guard: DACCVIOL at the exact end of variables)
static DMAMEM char crash_buf[1024];
class BufferPrint : public Print {
public:
  char *buf = crash_buf;
  size_t len = 0;
  size_t write(uint8_t c) override {
    if (len < sizeof(crash_buf) - 1) { buf[len++] = c; buf[len] = 0; return 1; }
    return 0;
  }
};
static BufferPrint crash_capture;

// Reset cause, captured then cleared at boot: SRSR bits are sticky w1c and
// would otherwise show every cause since the last power-on, forever.
//
// SRC_SRSR bit 1 is named lockup_sysresetreq for a reason: per the RT1060
// RM it is set by a CPU lockup *OR* by any software write of SYSRESETREQ to
// SCB_AIRCR -- and the Teensy core's own default fault handler
// (unused_interrupt_vector in startup.c) ends with exactly that write after
// parking for ~8s. So 0x02 alone does NOT mean "CPU lockup"; it means
// "lockup or somebody asked for a reset". SRC_GPR5 is the discriminator the
// core itself uses (CrashReport.cpp): the fault handler stamps 0x0BAD00F1
// there on its way out. Capture it here, BEFORE anything reads/clears it --
// CrashReportClass::clear() (called at the END of printTo!) zeroes both
// SRC_GPR5 and SRC_SRSR.
static uint32_t boot_srsr = 0;
static uint32_t boot_gpr5 = 0;
static constexpr uint32_t kFaultRebootMarker = 0x0BAD00F1;

// ---- stack low-water instrumentation ---------------------------------------
// DTCM stack on this board is whatever is left of RAM1 after ITCM banks and
// variables -- currently ~8.6KB in the dbg env, and the ld/MPU put a 32-byte
// NOACCESS guard at _ebss to trap an overflow. A stack that dips into that
// guard while an interrupt is being taken faults *during exception stacking*,
// which escalates and genuinely does lock the core up -- indistinguishable
// from a software reset by SRSR alone, which is exactly why this needs
// measuring rather than arguing about. Paint the unused region at the end of
// setup(), then report the deepest word ever touched.
extern unsigned long _ebss;
static constexpr uint32_t kStackPaint = 0xA5C3A5C3u;
static uint32_t *stack_paint_lo = nullptr;
static uint32_t *stack_paint_hi = nullptr;
// 'j' + one character: press the panel from the console. Lowercase taps a
// button (DOWN then PRESS, as the panel reports one); uppercase holds it
// (DOWN, LONG_PRESS, LONG_RELEASE); the bracket and sign keys turn an
// encoder one detent. The event goes through the queue the physical panel
// fills, so it lands wherever a real press would. The scan was the case in
// point: the only thing that starts one is encL on the module list, which
// had no remote form, so the scan path could not be exercised from a
// headless bench at all.
#if defined(__IMXRT1062__)
// The button bit a console press character names, or 0. Shared by
// ConsolePress and ConsoleChord so the two can never drift apart.
FLASHMEM static uint16_t ConsoleButtonBit(char which) {
  switch (which) {
    case 'l': case 'L': return OC::CONTROL_BUTTON_L;
    case 'r': case 'R': return OC::CONTROL_BUTTON_R;
    case 'a': case 'A': return OC::CONTROL_BUTTON_A;
    case 'b': case 'B': return OC::CONTROL_BUTTON_B;
    case 'z': case 'Z': return OC::CONTROL_BUTTON_Z;
    case 'x': case 'X': return OC::CONTROL_BUTTON_X;
    case 'y': case 'Y': return OC::CONTROL_BUTTON_Y;
    default: return 0;
  }
}

// Press one control WHILE another is held: the shape of every global gesture
// on this panel (hold A, push encR for the app switcher, and so on). Injection
// could not express it before, so no chord-opened screen could be reached from
// the console -- which meant the app switcher, the I/O menus, the preset-bus
// overlay and the screensaver had no bench route at all, and every check of
// them had to be run in the simulator instead, against a build with six apps
// and no Hemisphere.
FLASHMEM static void ConsoleChord(char mod, char which) {
  const uint16_t held = ConsoleButtonBit(mod);
  const uint16_t button = ConsoleButtonBit(which);
  if (!held || !button) {
    Serial.println("chord: cancelled (two of l r a b z x y: modifier then key)");
    return;
  }
  OC::ui.Inject(UI::EVENT_BUTTON_DOWN, button, 0, held);
  OC::ui.Inject(UI::EVENT_BUTTON_PRESS, button, 0);
  Serial.printf("chord: %c held, %c pressed\n", mod, which);
}

FLASHMEM static void ConsolePress(char which) {
  uint16_t button = 0;
  int16_t detent = 0;
  uint16_t encoder = 0;
  switch (which) {
    case 'l': case 'L': button = OC::CONTROL_BUTTON_L; break;
    case 'r': case 'R': button = OC::CONTROL_BUTTON_R; break;
    case 'a': case 'A': button = OC::CONTROL_BUTTON_A; break;
    case 'b': case 'B': button = OC::CONTROL_BUTTON_B; break;
    case 'z': case 'Z': button = OC::CONTROL_BUTTON_Z; break;
    case 'x': case 'X': button = OC::CONTROL_BUTTON_X; break;
    case 'y': case 'Y': button = OC::CONTROL_BUTTON_Y; break;
    case '[': encoder = OC::CONTROL_ENCODER_L; detent = -1; break;
    case ']': encoder = OC::CONTROL_ENCODER_L; detent = +1; break;
    case '-': encoder = OC::CONTROL_ENCODER_R; detent = -1; break;
    case '+': case '=': encoder = OC::CONTROL_ENCODER_R; detent = +1; break;
    default:
      Serial.println("press: cancelled (l r a b z x y tap, capitals hold, "
                     "[ ] encL, - + encR)");
      return;
  }
  if (encoder) {
    OC::ui.Inject(UI::EVENT_ENCODER, encoder, detent);
    Serial.printf("press: enc%c %+d\n",
                  encoder == OC::CONTROL_ENCODER_L ? 'L' : 'R', detent);
    return;
  }
  const bool hold = (which >= 'A' && which <= 'Z');
  OC::ui.Inject(UI::EVENT_BUTTON_DOWN, button, 0);
  if (hold) {
    OC::ui.Inject(UI::EVENT_BUTTON_LONG_PRESS, button, 0);
    OC::ui.Inject(UI::EVENT_BUTTON_LONG_RELEASE, button, 0);
  } else {
    OC::ui.Inject(UI::EVENT_BUTTON_PRESS, button, 0);
  }
  Serial.printf("press: %c %s\n", which, hold ? "held" : "tapped");
}
#endif

#ifdef BUSCAP_CONSOLE
// Console '~': the 200e bus capture (BusCapture.h, docs/bench-console.md).
// '~' then one letter: a arm for an arbitration loss (and the recovery after
// it), o arm for our next transmit, t trigger now, x disarm, s status, d dump
// the records (format: BusCapCore.h), p read both pads once. Not '%' as the
// spec says: that prefix is the frequency counter's, and its %t is taken.
// Any other byte after '~' cancels and is swallowed. Fed after the dialogs
// that own the console and after the frequency counter, so it never takes a
// byte from them.
FLASHMEM static bool BusCapConsoleByte(int cmd) {
  static BusCap::ConsolePrefix prefix;
  const int k = prefix.Feed(cmd, millis());
  if (k == BusCap::ConsolePrefix::kNone) return false;
  if (k == BusCap::ConsolePrefix::kEaten) return true;
  if (k == 'p') OC::PresetBus::DebugPads();
  else BusCap::Console((char)k);
  return true;
}
#endif

#if defined(__IMXRT1062__) && defined(PRINT_DEBUG)
// Console '%': the frequency counter (ScopeFreqConsole.h, docs/bench-console.md).
// Fed every console byte before the command switch; true when the byte was part
// of a '%' command. The prefix is a character no other command uses, and any
// byte that does not belong cancels the command and is swallowed, so a stray
// '%' cannot turn the next byte into a command. Reads what the Scope's counter
// reports; it answers CLOSED when the Scope is not open on a countable source.
FLASHMEM __attribute__((optimize("no-jump-tables"))) static bool FreqConsoleByte(int cmd) {
  static ScopeFreqConsole::Parser parser;
  using ScopeFreqConsole::Kind;
  const ScopeFreqConsole::Action a = parser.Feed(cmd, millis());
  char line[112];
  switch (a.kind) {
    case Kind::NONE: return false;
    case Kind::PENDING: return true;
    case Kind::READ: {
      const int src = ScopeFreqSvc::ActiveSource();
      char lab[8] = "-";
      if (src >= 0) ScopeSources::Label((ScopeSources::Source)src, lab, sizeof(lab));
      const bool rate_ok = src < 0 || !ScopeFreqSvc::RateUnverified((ScopeSources::Source)src);
      ScopeFreqLine::FormatSfreq(line, sizeof(line), lab, src >= 0 ? &ScopeFreqSvc::CurrentReading() : nullptr,
                                 ScopeFreqSvc::ClockCalibrated(), rate_ok);
      Serial.println(line);
      break;
    }
    case Kind::TIME: {
      // read-only; the stamp is taken when the loop gets to the byte (loop_max ~6 ms of jitter)
      static ClockStats::Clock clk(F_CPU_ACTUAL / 1000);
      ClockStats::FormatStime(line, sizeof(line), clk.Sample(ClockStats::Capture()));
      Serial.println(line);
      break;
    }
    case Kind::CLOCK_SET:
      ScopeFreqSvc::SetClock(true, a.ppm10);
      ScopeFreqConsole::FormatClockReply(line, sizeof(line), ScopeFreqSvc::ClockPpm10(), true);
      Serial.println(line);
      break;
    case Kind::CLOCK_CLEAR:
      ScopeFreqSvc::SetClock(false, 0);
      ScopeFreqConsole::FormatClockReply(line, sizeof(line), 0, false);
      Serial.println(line);
      break;
    case Kind::GATE_FAST:
    case Kind::GATE_SLOW:
      ScopeFreqSvc::SetGate(a.kind == Kind::GATE_FAST ? ScopeFreqSvc::Gate::FAST : ScopeFreqSvc::Gate::SLOW);
      ScopeFreqConsole::FormatGateReply(line, sizeof(line), a.kind == Kind::GATE_FAST);
      Serial.println(line);
      break;
    case Kind::RANGE: Serial.println(ScopeFreqConsole::RangeLine()); break;
    default: Serial.println(ScopeFreqConsole::CancelLine()); break;
  }
  return true;
}
#endif

FLASHMEM static void stack_paint() {
  uint32_t sp;
  asm volatile("mov %0, sp" : "=r"(sp));
  // start just above the MPU guard region that sits at _ebss
  uint32_t *lo = (uint32_t *)((((uintptr_t)&_ebss) + 32u + 31u) & ~31u);
  uint32_t *hi = (uint32_t *)((sp - 512u) & ~3u);   // leave our own frame be
  if (hi <= lo) return;
  // IRQs off: a nested ISR's frame can reach below sp-512, and painting over
  // a live exception frame would be a spectacular own goal. ~8KB of stores.
  __disable_irq();
  for (uint32_t *p = lo; p < hi; ++p) *p = kStackPaint;
  stack_paint_lo = lo;
  stack_paint_hi = hi;
  __enable_irq();
}
// Bytes of stack never touched since boot. 0 means the paint is gone: the
// stack has been at least this deep and the guard is in play.
uint32_t stack_low_water() {
  if (!stack_paint_lo) return 0xFFFFFFFFu;  // not painted yet
  const uint32_t *p = stack_paint_lo;
  while (p < stack_paint_hi && *p == kStackPaint) ++p;
  return (uint32_t)((const uint8_t *)p - (const uint8_t *)stack_paint_lo);
}

// WDOG1: 128s timeout, fed only from loop(). Long enough that the slowest
// legitimate blocking op (a full 4MB LittleFS format, ~45s) never trips it;
// a hard loop() hang (the K-Board-lockup class of bug) reboots instead of
// bricking the module until power-cycle, and boot recall restores state.
// Armed at the END of setup() so interactive boot flows (BootMenu,
// ConfirmReset) can block indefinitely.
static bool watchdog_armed = false;
FLASHMEM static void watchdog_arm() {
  // the core never ungates WDOG1's clock ("WDOG1 requires CCM_CCGR3_WDOG1"
  // per imxrt.h) - touching its registers without this bus-faults
  CCM_CCGR3 |= CCM_CCGR3_WDOG1(CCM_CCGR_ON);
  asm volatile("dsb");
  // PDE (set at reset) is a one-shot 16s power-down counter that asserts
  // reset unless cleared - with the clock just ungated it would fire ~16s
  // after arming and masquerade as a watchdog timeout
  WDOG1_WMCR = 0;
  WDOG1_WCR = (uint16_t)(255u << 8)  // WT: (255+1)*0.5s = 128s
            | WDOG_WCR_WDE | WDOG_WCR_SRS | WDOG_WCR_WDA
            | WDOG_WCR_WDBG | WDOG_WCR_WDZST;
  watchdog_armed = true;
}
// Not static: PresetEngine.cpp (SaveSlot/RecallSlot) feeds it directly
// between their own sequential LittleFS writes -- see the extern there.
void watchdog_feed() {
  WDOG1_WSR = 0x5555;
  WDOG1_WSR = 0xAAAA;
}

// A full 4MB LittleFS format can exceed 128s worst-case (flash sector
// erase is 400ms MAX, ~1024 sectors) - the one legitimate loop-blocking
// op longer than the watchdog. Feed from a timer for its duration only.
static IntervalTimer wdog_format_feeder;
static void watchdog_feed_isr() { watchdog_feed(); }  // ISR: stays in ITCM
FLASHMEM static void watchdog_feed_during(void (*op)()) {
  wdog_format_feeder.begin(watchdog_feed_isr, 1000000);  // 1s
  op();
  wdog_format_feeder.end();
}
#endif

FLASHMEM void setup() {
  OC::PresetBus::NoteBoot(0);
  // Armed firmware-card mode: a module's bootloader looks for its card once,
  // right after power-up, so answer 0x50 almost immediately -- BEFORE
  // Serial.begin() (USB: waits up to 2 s for a host), Pinout_Detect() (an ADC
  // read, ~2 s), the crash-report wait, the ADC calibration (~1.2 s), the
  // delays and the splash. Every ORN8 board has the I2C header on pins 18/19,
  // so the detection result is not needed (see PresetBus::FwCardEarlyServe).
#if defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)
  Wire.begin();
  Wire.setClock(100000);
  OC::PresetBus::NoteBoot(1);
  OC::PresetBus::FwCardEarlyServe();
  OC::PresetBus::NoteBoot(2);
#endif
  delay(50);
#if defined(__IMXRT1062__)
  boot_srsr = SRC_SRSR;
  boot_gpr5 = SRC_GPR5;  // 0x0BAD00F1 = the core's fault handler rebooted us
  SRC_SRSR = boot_srsr;  // w1c: next boot reports only its own cause
#endif
  Serial.begin(9600);
  OC::PresetBus::NoteBoot(3);


  if (CrashReport) {
    while (!Serial && millis() < 3000) ; // wait
#if defined(__IMXRT1062__)
    // CAPTURE FIRST, then echo the buffer. CrashReportClass::printTo() calls
    // clear() on its way out (Teensy core), so the SECOND print of
    // CrashReport only ever yields "No Crash Data To Report" -- which is
    // exactly what CRASH.LOG has been recording, and why two rounds of
    // debugging had no fault data to work from. Also stamp the decoded reset
    // cause in: printTo()'s own "Reboot was caused by..." lines read
    // SRC_SRSR, which we cleared three lines above, so they never fire.
    crash_capture.printf("reset_cause SRC_SRSR=%08lX SRC_GPR5=%08lX (%s)\n",
                         boot_srsr, boot_gpr5,
                         (boot_srsr & (1u << 4)) ? "WDOG timeout"
                         : !(boot_srsr & (1u << 1)) ? "power-on / external"
                         : (boot_gpr5 == kFaultRebootMarker)
                               ? "fault handler rebooted (report below)"
                               : "CPU LOCKUP or software SYSRESETREQ");
    crash_capture.print(CrashReport);
    Serial.write((const uint8_t *)crash_capture.buf, crash_capture.len);
    Serial.println();
#else
    Serial.println(CrashReport);
#endif
    delay(1500);
  }
#if defined(__IMXRT1062__)
  else if (boot_srsr & (1u << 1)) {
    // Bit 1 with no fault report at all: either a genuine CPU lockup (no
    // handler ever ran, so nothing was recorded) or a deliberate software
    // reset. Record it -- this is the case the preset-bus Store crash has
    // been landing in, and it deserves a line in CRASH.LOG either way.
    crash_capture.printf("reset_cause SRC_SRSR=%08lX SRC_GPR5=%08lX "
                         "(%s, no fault report captured)\n",
                         boot_srsr, boot_gpr5,
                         (boot_gpr5 == kFaultRebootMarker)
                             ? "fault handler rebooted"
                             : "CPU LOCKUP or software SYSRESETREQ");
  }
#endif

  #if defined(ARDUINO_TEENSY41)
  OC::Pinout_Detect();
  #endif
  SPI_init();
  SERIAL_PRINTLN("* O&C BOOTING...");
  SERIAL_PRINTLN("* %s", OC::Strings::VERSION);

#if defined(OC_BUILD_EPOCH) && defined(__IMXRT1062__)
  // The RTC has no battery here, so it powers up at its 2019-01-01 default and
  // counts from there -- every file timestamp was uptime wearing a date. An
  // image cannot legitimately be running before it was built, so a clock
  // reading earlier than the build is provably unset and safe to correct. A
  // clock that is already ahead is left alone: it may well be right.
  if (Teensy3Clock.get() < (uint32_t)OC_BUILD_EPOCH) {
    Teensy3Clock.set(OC_BUILD_EPOCH);
    SERIAL_PRINTLN("* RTC was behind the build; set to build time");
  }
#endif

  OC::DEBUG::Init();
  OC::DigitalInputs::Init();

#if defined(__IMXRT1062__) && defined(ARDUINO_TEENSY41)
  if (DAC8568_Uses_SPI) {
    // DAC8568 Vref does not turn on by default like DAC8565
    // best to turn on Vref as early as possible for analog
    // circuitry to settle
    OC::DAC::DAC8568_Vref_enable();
  }
  if (ADC33131D_Uses_FlexIO) {
    // ADC33131D wants calibration for Vref, takes ~1150 ms
    OC::ADC::ADC33131D_Vref_calibrate();
  } else {
#endif
    delay(400);
#if defined(__IMXRT1062__) && defined(ARDUINO_TEENSY41)
  }
#endif

  OC::calibration_load();
  OC::SetFlipMode(OC::calibration_data.flipcontrols());

#if defined(ARDUINO_TEENSY41)
  // A second Wire.begin() resets LPI2C1, which would drop a firmware card
  // that FwCardEarlyServe() is already serving (see just after SPI_init()).
  if (!OC::PresetBus::FwCardMode()) {
    Wire.begin();
    Wire.setClock(100000);
  }
#endif

  OC::ADC::Init(&OC::calibration_data.adc, OC::calibration_data.flipcontrols());
  OC::ADC::Init_DMA();
  OC::DAC::Init(&OC::calibration_data.dac, &OC::global_settings.autotune_calibration_data, OC::calibration_data.flipcontrols());

  display::AdjustOffset(OC::calibration_data.display_offset);
  display::SetFlipMode( OC::calibration_data.flipscreen() );
  display::Init();

  GRAPHICS_BEGIN_FRAME(true);
  GRAPHICS_END_FRAME();

  OC::ui.Init();
  OC::ui.configure_encoders(OC::calibration_data.encoder_config());

  SERIAL_PRINTLN("* CORE ISR @%luus", OC_CORE_TIMER_RATE);
  io_frame.Reset();
  CORE_timer.begin(CORE_timer_ISR, OC_CORE_TIMER_RATE);
  CORE_timer.priority(OC_CORE_TIMER_PRIO);

  // Wait until there's at least some ADC values read
  delay(4);
  // Raw on purpose, not OC::ADC::calibrated_value(): this is entropy, not a
  // voltage, and the per-input calibration has no bearing on it.
  uint32_t random_seed =
      OC::ADC::raw_value(ADC_CHANNEL_1) * OC::ADC::raw_value(ADC_CHANNEL_2) +
      OC::ADC::raw_value(ADC_CHANNEL_3) + OC::ADC::raw_value(ADC_CHANNEL_4);
  randomSeed(random_seed);

  SERIAL_PRINTLN("* UI ISR @%luus", OC_UI_TIMER_RATE);
  UI_timer.begin(UI_timer_ISR, OC_UI_TIMER_RATE);
  UI_timer.priority(OC_UI_TIMER_PRIO);

  // first sign of life
  GRAPHICS_BEGIN_FRAME(true);
  graphics.setPrintPos(1, 28);
  graphics.print("*Main Screen Turn On*");
  GRAPHICS_END_FRAME();

#if defined(ARDUINO_TEENSY41)
  // Standard MIDI I/O on Serial8, only for Teensy 4.1
  if (MIDI_Uses_Serial8) {
    Serial8.begin(31250);
    MIDI1.begin(MIDI_CHANNEL_OMNI);
  }
  // USB Host support for 4.1 only
  thisUSB.begin();
#endif

#ifdef MULTIBOOT
  delay(100);
  if (OC::ui.read_immediate(OC::CONTROL_BUTTON_Z)) {
    BootMenu();
  }

  if (OC::calibration_data.bootchoice() == 3) {
    for (int i = 0; i < DAC_CHANNEL_COUNT; ++i) {
      // -3V to +4V
      OC::DAC::set_octave(DAC_CHANNEL(i), i-3);
    }
    OC::ui.DebugStats();
  } else if (OC::calibration_data.bootchoice()) {
    // Hold-to-escape. bootchoice lives in EEPROM, so it survives a reflash:
    // a module left pointing at an alt slot jumps before loop(), before the
    // console, before anything a host can talk to, and reflashing slot 0
    // does not clear it -- the only ways back were BootMenu's pre-boot
    // window (easy to miss, and it silently no-opped until the fix above)
    // and a gesture inside whichever alt build you landed in. That was
    // enough to strand the module more than once.
    //
    // So the jump now always announces itself and always offers a way out:
    // hold any button during this window and the alt mode is cancelled AND
    // cleared, so the next power-cycle is normal too. No timing precision
    // and no prior knowledge required -- the instruction is on the screen
    // being shown. The cost is this delay on every deliberate alt-mode
    // boot, which is a mode entered on purpose and rarely.
    static constexpr uint32_t kAltEscapeMs = 2000;
    const uint32_t start = millis();
    bool escape = false;
    while (millis() - start < kAltEscapeMs) {
      escape = OC::ui.read_immediate(OC::CONTROL_BUTTON_A)
            || OC::ui.read_immediate(OC::CONTROL_BUTTON_B)
            || OC::ui.read_immediate(OC::CONTROL_BUTTON_X)
            || OC::ui.read_immediate(OC::CONTROL_BUTTON_Y)
            || OC::ui.read_immediate(OC::CONTROL_BUTTON_Z);
      if (escape) break;

      GRAPHICS_BEGIN_FRAME(true);
      graphics.setPrintPos(1, 20);
      graphics.print("Switching to alt mode!");
      graphics.setPrintPos(1, 34);
      graphics.print("hold any key to stay");
      graphics.setPrintPos(1, 44);
      graphics.print("in normal mode");
      GRAPHICS_END_FRAME();
    }

    if (escape) {
      OC::calibration_data.set_bootchoice(0);
      OC::calibration_save();   // blocks, draws its own "saved" screen
    } else {
      AudioNoInterrupts();
      delay(10);
      disableCache();
      jump_to_alt(OC::calibration_data.bootchoice());
    }
  }
#endif

  // --- more hardware init
#if defined(ARDUINO_TEENSY41)
  // this takes a couple seconds to timeout if no card
  SDcard_Ready = SD.begin(BUILTIN_SDCARD);

  if (I2S2_Audio_ADC && I2S2_Audio_DAC) {
    OC::AudioIO::Init();
  }
#endif

  // initialize LittleFS for config files
  PhzConfig::Init();
#if defined(ARDUINO_TEENSY41)
  // calibration_load() ran before LittleFS was up, so the inputs' curve files
  // (ICURVE_A/B.BIN) were not readable then: rebuild the apps' per-input
  // calibration now that they are (InputCal.h).
  InputCal::Reload();
  // Says which stored per-input calibration predates the deterministic
  // ADC33131D start (AdcSlotMap.h); needs LittleFS for the curve files, and
  // the reload above for which inputs still use Setup's shared offsets.
  OC::input_map_check();
#endif

  // Display loading splash screen and optional calibration
  bool reset_settings = false;
  ui_mode = OC::ui.Splashscreen(reset_settings, 0);

  bool start_cal = false;
  if (ui_mode == OC::UI_MODE_CALIBRATE) {
    start_cal = true;
    ui_mode = OC::UI_MODE_MENU;
  }
  OC::ui.set_screensaver_timeout(OC::calibration_data.screensaver_timeout);


  bool firstrun = false;
#ifdef __IMXRT1062__
  // use default global config file in LFS
  firstrun = !PhzConfig::load_config();
  if (firstrun) {
    // GLOBALS.CFG missing/corrupt: try the boot-time backup before the
    // ConfirmReset flow gets a chance to threaten a factory wipe.
    if (PhzConfig::load_config(PhzConfig::BACKUP_FILENAME)) {
      Serial.println("CONFIG: GLOBALS.CFG bad; restored from GLOBALS.BAK");
      PhzConfig::save_config();  // re-materialize the primary from memory
      firstrun = false;
    }
  } else {
    PhzConfig::backup_config();  // known-good primary: refresh the backup
  }

  // append any captured crash report to CRASH.LOG (rotate at 8KB)
  if (crash_capture.len) {
    File cl = PhzConfig::myfs.open("CRASH.LOG", FILE_READ);
    const bool rotate = cl && cl.size() > 8192;
    if (cl) cl.close();
    if (rotate) {  // keep one generation of history instead of deleting
      PhzConfig::myfs.remove("CRASH.OLD");
      PhzConfig::myfs.rename("CRASH.LOG", "CRASH.OLD");
    }
    cl = PhzConfig::myfs.open("CRASH.LOG", FILE_WRITE);  // append
    if (cl) {
      cl.printf("--- boot @ %lu ms ---\n", millis());
      print_build_stamp(cl);
      cl.write((const uint8_t *)crash_capture.buf, crash_capture.len);
      cl.close();
      Serial.println("CrashReport appended to CRASH.LOG");
    }
  }
#endif

  // initialize apps (on T3.x firstrun is detected by the EEPROM load inside)
  firstrun |= !OC::app_switcher.Init(reset_settings || firstrun);
#if defined(XENO_CODEC_AUDIO)
  // Force the audio output path (I2S codec out + host-playback monitor mix)
  // into existence. It is lazily built and was only ever constructed when an
  // audio applet wired up the chain - an appletless boot had DEAD panel outs
  // and no USB monitoring. Called here so it is created after every other
  // stream (its documented ordering requirement).
  //
  // XENO_CODEC_AUDIO, not AUDIO_INTERFACE: the panel outputs are the I2S2
  // codec's, which runs on every build of this board. Gating this on the USB
  // descriptor left T41_console -- the bench build -- booting with no output
  // path at all, which is the one build most likely to be measured.
  OC::AudioIO::OutputStream();
#endif

  OC::PresetEngine::Init();
  OC::PresetBus::Init();
  OC::PresetBusUI::Init();
  // browser <-> 200e preset bridge: registers a usbMIDI SysEx handler that
  // rides along with whatever already polls the port (see
  // Bus200eBridgeUsb.h). No bus traffic until a host asks for some.
  OC::Bus200eBridgeUsb::Init();
  HS::LoadClockRouting();  // GLOBALS.CFG is still the loaded map here
  // restores the last bus preset on any T4.1 (bench units included);
  // no bus traffic is emitted, so non-bus hardware is unaffected
  OC::PresetEngine::BootRecall();

  // Welcome splash
  OC::ui.Splashscreen(firstrun, 1);

  if (start_cal)
    OC::start_calibration();

  OC::app_switcher.current_app()->DispatchAppEvent(OC::APP_EVENT_RESUME);

#if defined(__IMXRT1062__)
  // paint the unused stack before loop() takes over, so 't' (and the
  // post-save report in PresetEngine) can say how close DTCM ever came to
  // the MPU guard instead of anyone having to guess
  stack_paint();

  // last: everything interactive that can legitimately block forever is
  // behind us, and loop() takes over feeding from here
  watchdog_arm();
  SERIAL_PRINTLN("* WDOG1 armed (128s, fed from loop)");
#endif

  SERIAL_PRINTLN("[End of setup()]");
}

/*  ---------    main loop  --------  */

// loop() is the slow path (drawing, UI events, deferred work) — all the
// real-time work happens in the CORE/UI timer ISRs. Run it from cached
// flash instead of burning ~4KB of ITCM (it gets inlined into main()).
#if defined(__IMXRT1062__)
// console 't': one-shot system health report
#ifdef XENO_CODEC_AUDIO
#include "extern/f32/AudioStream_F32.h"
// Self-guarding: USB_F32.h compiles to nothing without a USB audio descriptor.
#include "Audio/USB_F32.h"
#endif
// TEMPORARY bench diagnostic: name the physical buttons. The pin tables in
// OC_gpio.cpp branch on the hardware ID voltage and the variants disagree
// about which pin is X vs Z, so read the panel rather than the source.
// Watches for ~20s and prints every press/release with its control name.
FLASHMEM __attribute__((noinline)) static void ButtonWatch() {
  using namespace OC;
  static const struct { UiControl c; const char *name; } kBtns[] = {
    { CONTROL_BUTTON_UP,    "UP / A"      },
    { CONTROL_BUTTON_DOWN,  "DOWN / B"    },
    { CONTROL_BUTTON_L,     "encL (left encoder push)"  },
    { CONTROL_BUTTON_R,     "encR (right encoder push)" },
    { CONTROL_BUTTON_M,     "M / Z"       },
    { CONTROL_BUTTON_UP2,   "UP2 / X"     },
    { CONTROL_BUTTON_DOWN2, "DOWN2 / Y"   },
  };
  const int n = (int)(sizeof(kBtns) / sizeof(kBtns[0]));
  bool prev[7] = { false, false, false, false, false, false, false };
  Serial.println("=== button watch: press each button (20s) ===");
  const uint32_t t0 = millis();
  while (millis() - t0 < 20000) {
    for (int i = 0; i < n; ++i) {
      const bool now = ui.read_immediate(kBtns[i].c);
      if (now != prev[i]) {
        Serial.printf("  %-28s %s\n", kBtns[i].name, now ? "PRESSED" : "released");
        prev[i] = now;
      }
    }
    watchdog_feed();
    delay(5);
  }
  Serial.println("=== button watch done ===");
}

extern char _heap_end[], *__brkval;

// Build fingerprint. A CrashReport's code address only means something against
// the ELF that produced it, and three DACCVIOL entries at "0x58552" in
// CRASH.LOG could not be tied to any build once the .pio directory had been
// rebuilt over. __DATE__/__TIME__ is Main.cpp's compile time (stale if Main.cpp
// was not rebuilt), so the link-time image length and ITCM end go with it:
// together they change with essentially any code edit. The git revision
// (res/progname.py, "dirty" suffix when the tree had edits) names the source.
extern char _flashimagelen[], _etext[];
#ifndef OC_BUILD_TAG
#define OC_BUILD_TAG "?"
#endif
FLASHMEM static void print_build_stamp(Print &out) {
  out.printf("build: " __DATE__ " " __TIME__ " git=" OC_BUILD_TAG
             " image=%lu etext=%08lX\n",
             (unsigned long)(uintptr_t)_flashimagelen,
             (unsigned long)(uintptr_t)_etext);
  // Default builds print nothing here. A build with the 259e write compiled in says so.
  if (Cal259eFlow::kAllowWrite)
    out.println("WARNING: 259e write ENABLED in this build");
  if (Cal251eFlow::kAllowWrite)
    out.println("WARNING: 251e write ENABLED in this build");
}

FLASHMEM __attribute__((noinline)) static void SelfTest() {
  Serial.println("=== selftest ===");
  print_build_stamp(Serial);
  // SRC_SRSR (i.MX RT1060 RM 21.6.3): bit 1 = lockup_sysresetreq, bit 4 =
  // wdog_rst_b, bit 5 = JTAG. Bit 1 is AMBIGUOUS by design -- CPU lockup OR
  // a software write of SYSRESETREQ, which is how the core's own fault
  // handler reboots. SRC_GPR5 == 0x0BAD00F1 is the core's discriminator
  // (see CrashReport.cpp): stamped by that handler, so bit 1 WITHOUT it is
  // the only reading that actually means lockup. Both captured at boot.
  Serial.printf("uptime=%lus  reset_cause(SRC_SRSR@boot)=%08lX gpr5=%08lX%s%s\n",
                millis() / 1000, boot_srsr, boot_gpr5,
                !(boot_srsr & (1 << 1)) ? ""
                : (boot_gpr5 == kFaultRebootMarker) ? " [FAULT-REBOOT]"
                                                    : " [LOCKUP or SW-RESET]",
                (boot_srsr & (1 << 4)) ? " [WDOG]" : "");
  {
    // CrashReport stamps each entry with the RTC's "system time" and nothing
    // else on the console shows what the RTC reads, so a CRASH.LOG entry could
    // not be dated: 17:07 is either wall-clock or 17 hours since power-on.
    const uint32_t t = rtc_get();
    Serial.printf("rtc: %lu s = %02lu:%02lu:%02lu on day %lu since 1970-01-01\n",
                  (unsigned long)t, (unsigned long)(t / 3600 % 24),
                  (unsigned long)(t / 60 % 60), (unsigned long)(t % 60),
                  (unsigned long)(t / 86400));
  }
  Serial.printf("watchdog: %s (128s, fed from loop)\n",
                watchdog_armed ? "armed" : "OFF");
  Serial.printf("stack: %lu bytes never touched (of ~%lu free; 0 = guard hit)\n",
                (unsigned long)stack_low_water(),
                (unsigned long)((uintptr_t)stack_paint_hi
                                - (uintptr_t)stack_paint_lo));
  {
    static uint32_t last_lc = 0, last_ms = 0;
    const uint32_t lc = loop_counter, ms = millis();
    if (last_ms && ms != last_ms)
      // loop() has been observed north of 300 kHz between UI/audio work; at
      // that rate any gap over ~12-40s between two 't' presses overflowed
      // this in 32-bit arithmetic ((lc-last_lc)*1000 wrapping uint32_t) and
      // printed a silently-wrong number -- confirmed on the bench 2026-09-03
      // (a 92s gap read ~29802 Hz where the true rate, from an adjacent
      // ~3s-gap reading, was ~357928 Hz; the wrapped math matches exactly).
      // 64-bit intermediate math avoids it regardless of interval length.
      Serial.printf("loop rate ~%lu Hz\n",
                    (unsigned long)((uint64_t)(lc - last_lc) * 1000 / (ms - last_ms)));
    last_lc = lc; last_ms = ms;
    const uint32_t t0 = OC::CORE::ticks;
    delay(5);
    Serial.printf("core delta5ms=%lu (expect ~83)\n", OC::CORE::ticks - t0);
  }
  {
    HeapInfo hi;  // loop context, which `t` is
    OC::CORE::HeapStats(&hi);
    Serial.printf("heap free: %lu bytes (RAM2)  holes=%u hole_free=%lu largest_run=%lu\n",
                  (unsigned long)(_heap_end - __brkval), (unsigned)hi.holes,
                  (unsigned long)hi.hole_free, (unsigned long)hi.largest_run);
    if (hi.truncated) Serial.print("heap walk truncated=1\n");
  }
#ifdef XENO_CODEC_AUDIO
  // integer tenths: %f would drag the float-printf tables into DTCM
  Serial.printf("audio i16 pool: %u now / %u max   cpu: %lu.%lu%% now / %lu.%lu%% max\n",
                AudioMemoryUsage(), AudioMemoryUsageMax(),
                (unsigned long)(AudioProcessorUsage() * 10) / 10,
                (unsigned long)(AudioProcessorUsage() * 10) % 10,
                (unsigned long)(AudioProcessorUsageMax() * 10) / 10,
                (unsigned long)(AudioProcessorUsageMax() * 10) % 10);
  Serial.printf("audio f32 pool: %u now / %u max\n",
                AudioStream_F32::f32_memory_used, AudioStream_F32::f32_memory_used_max);
  {
    bool tw_acquired = false, tw_ready = false;
    float tw_meter = 0.0f;
    if (OC::TweightyDebugAudioState(tw_acquired, tw_ready, tw_meter))
      Serial.printf("tweighty: acquired=%d ready=%d meter=%d\n",
                    tw_acquired, tw_ready, (int)(tw_meter * 1000));
  }
#ifdef AUDIO_INTERFACE  // USB: these counters exist only in a USB audio build
  // All four must stay 0. Non-zero = the USB audio transport handed an ISR
  // callback a ring index or block pointer it had already invalidated, which
  // is what used to hard-fault inside copy_to_buffers after a preset Store.
  // See the note at the top of src/Audio/USB_F32.cpp.
  Serial.printf("usb f32 guards: rx idx=%lu null=%lu  tx idx=%lu null=%lu\n",
                (unsigned long)usb_audio_f32_guards.rx_bad_index,
                (unsigned long)usb_audio_f32_guards.rx_null_block,
                (unsigned long)usb_audio_f32_guards.tx_bad_index,
                (unsigned long)usb_audio_f32_guards.tx_null_block);
#endif
#endif
  {
    // %llu is unsupported by Print::printf (prints literal "lu")
    Serial.printf("littlefs: %luKB/%luKB used\n",
                  (unsigned long)(PhzConfig::myfs.usedSize() >> 10),
                  (unsigned long)(PhzConfig::myfs.totalSize() >> 10));
    // write-verify: the failure mode where writes "succeed" as 0-byte files
    const char *tf = "SELFTST.TMP";
    uint8_t pat[64], chk[64];
    for (unsigned i = 0; i < sizeof(pat); ++i) pat[i] = (uint8_t)(i * 37 + 5);
    bool ok = false;
    File f;
    {
      // Erase/program stalls the loop 11-84 ms; declare it so the pass is not
      // counted in the rt budget's loop_max. Fades the audio for the duration.
      OC::RT::PersistenceWindow window("selftest fs");
      PhzConfig::myfs.remove(tf);
      f = PhzConfig::myfs.open(tf, FILE_WRITE_BEGIN);
      ok = f && f.write(pat, sizeof(pat)) == sizeof(pat);
      if (f) f.close();
      if (ok) {
        f = PhzConfig::myfs.open(tf, FILE_READ);
        ok = f && f.read(chk, sizeof(chk)) == sizeof(chk)
               && memcmp(pat, chk, sizeof(pat)) == 0;
        if (f) f.close();
      }
      PhzConfig::myfs.remove(tf);
    }
    Serial.printf("fs write-verify: %s\n", ok ? "PASS" : "FAIL");
    f = PhzConfig::myfs.open("CRASH.LOG", FILE_READ);
    if (f) {
      Serial.printf("CRASH.LOG present: %lu bytes (crashes recorded)\n",
                    (unsigned long)f.size());
      f.close();
    } else {
      Serial.println("CRASH.LOG: none (no crashes recorded)");
    }
  }
#if defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)
  {
    const OC::PresetBus::Stats &s = OC::PresetBus::GetStats();
    Serial.printf("bus rings hw: ev=%lu midi_rx=%lu midi_tx=%lu  stuck=%lu/%lu\n",
                  s.ring_hw, s.midi_rx_hw, s.midi_tx_hw,
                  s.bus_recovered, s.bus_stuck);
  }
#endif
#if defined(ARDUINO_TEENSY41)
  CaptainMidiHealth();
#endif
#if defined(ARDUINO_TEENSY41)
  Serial.printf("adc capture: realigns=%lu (restarts after a data overrun, or 'X'; 0 is normal)\n",
                (unsigned long)OC::ADC::realign_count());
#endif
  OC::RT::Summary();
  Serial.println("=== selftest done ===");
}
#endif

#if defined(ARDUINO_TEENSY41) && defined(PRINT_DEBUG)
// Console 'e': one SCPI line to the bench DMM (USBTMCDevice). The line is
// collected by the console reader below; the answer is printed from loop()
// when the query finishes, so the console keeps working while it runs.
//   METER,DONE,<reply>   METER,REFUSED   METER,TIMEOUT   METER,ERR,<why>
static constexpr uint32_t kMeterConsoleTimeoutMs = 5000;
static bool meter_console_wait = false;

FLASHMEM static void MeterConsolePrint(USBTMCDevice::QueryState st) {
  using QS = USBTMCDevice::QueryState;
  switch (st) {
    case QS::Done: {
      const char *r = usbMeter.Reply();
      size_t n = strlen(r);
      while (n && (r[n - 1] == '\n' || r[n - 1] == '\r')) n--;
      Serial.printf("METER,DONE,%.*s\n", (int)n, r);
      break;
    }
    case QS::Refused: Serial.println("METER,REFUSED"); break;
    case QS::Timeout: Serial.println("METER,TIMEOUT"); break;
    case QS::Busy:    Serial.println("METER,ERR,BUSY"); break;
    case QS::Idle:    Serial.println("METER,ERR,IDLE"); break;
    case QS::Recovering: Serial.println("METER,ERR,RECOVERING"); break;
    case QS::Error:
      Serial.printf("METER,ERR,%s\n",
                    usbMeter.ErrorName()[0] ? usbMeter.ErrorName() : "ERROR");
      break;
  }
}

FLASHMEM static void MeterConsoleSubmit(const char *line) {
  // The Cal Routine owns the meter while it runs: a console line between its
  // queries would change the meter's setup under it.
  if (CalRoutinePorts::MeterOwned()) { Serial.println("METER,ERR,BUSY_CAL"); return; }
  if (meter_console_wait) { Serial.println("METER,ERR,BUSY"); return; }
  // Optional "@<ms> " prefix: a per-query timeout (1-60000 ms), so a bench
  // can force a timeout and watch the resync. Console syntax only; it never
  // reaches the meter.
  uint32_t timeout_ms = kMeterConsoleTimeoutMs;
  if (line[0] == '@') {
    uint32_t ms = 0;
    int i = 1;
    while (line[i] >= '0' && line[i] <= '9' && ms <= 60000) ms = ms * 10 + (line[i++] - '0');
    if (i == 1 || line[i] != ' ' || ms == 0 || ms > 60000) {
      Serial.println("METER,ERR,cancelled (expected @<1-60000 ms> then a space)");
      return;
    }
    while (line[i] == ' ') i++;
    timeout_ms = ms;
    line += i;
  }
  if (!usbMeter.BeginQuery(line, timeout_ms)) {
    // State(), not Poll(): Poll could advance a resync past the very state
    // that made BeginQuery refuse.
    MeterConsolePrint(usbMeter.State());
    return;
  }
  meter_console_wait = true;
}

FLASHMEM static void MeterConsoleTask() {
  if (!meter_console_wait) return;
  const USBTMCDevice::QueryState st = usbMeter.Poll();
  if (st == USBTMCDevice::QueryState::Busy) return;
  meter_console_wait = false;
  MeterConsolePrint(st);
}
#endif

#if defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)
// Firmware-card load status (FwCardScreen.h). Drawn instead of the app while a
// card is served and for the rest of the boot once the load looks finished.
// Reads PresetBus counters only: no bus traffic, no heap. FwCardImageLen() opens
// FWCARD.BIN, so it is asked once and cached (retried at most once a second).
static FwCardScreen::Tracker fwcard_screen;
static uint32_t fwcard_len = 0;
static uint32_t fwcard_len_try_ms = 0;

// The "update completed" marker on LittleFS (FWDONE.TXT, 1 byte). Saved once
// when the load screen latches DONE, inside a PersistenceWindow like the fs
// write-verify in SelfTest(); never touched from the bus side.
class FwDoneMarker final : public FwCardScreen::Marker {
 public:
  bool Exists() override { return PhzConfig::myfs.exists(kFile); }
  bool Save() override {
    OC::RT::PersistenceWindow window("fwcard done marker");
    File f = PhzConfig::myfs.open(kFile, FILE_WRITE_BEGIN);
    bool ok = f && f.write((const uint8_t *)"1", 1) == 1;
    if (f) f.close();
    if (ok) ok = PhzConfig::myfs.exists(kFile);
    return ok;
  }
  void Remove() override {
    OC::RT::PersistenceWindow window("fwcard done marker");
    PhzConfig::myfs.remove(kFile);
  }
  void Disarm() override {   // removes FWCARD.ARM; takes effect at the next boot only
    OC::RT::PersistenceWindow window("fwcard disarm");
    OC::PresetBus::FwCardArm(false);
  }
 private:
  static constexpr const char *kFile = "FWDONE.TXT";
};
static FwDoneMarker fwcard_marker;
static bool fwcard_attached = false;

FLASHMEM __attribute__((noinline)) static bool FwCardScreenDraw() {
  if (!fwcard_attached) {   // first frame: LittleFS is mounted long before loop()
    fwcard_attached = true;
    fwcard_screen.Attach(&fwcard_marker);
  }
  const bool mode = OC::PresetBus::FwCardMode();
  if (mode && !fwcard_len && millis() - fwcard_len_try_ms >= 1000u) {
    fwcard_len_try_ms = millis();
    fwcard_len = OC::PresetBus::FwCardImageLen();
  }
  fwcard_screen.Update(millis(), mode, OC::PresetBus::FwCardServedBytes(),
                       OC::PresetBus::FwCardFirstReadAgeS(), fwcard_len);
  if (fwcard_screen.TakeStarted()) Serial.println("fwcard: module started reading");
  const int saved = fwcard_screen.TakeSaved();
  if (saved > 0) Serial.println("fwcard: update completed, marker saved");
  else if (saved < 0) Serial.println("fwcard: update completed, marker NOT saved");
  if (fwcard_screen.TakeDisarmed()) Serial.println("fwcard: disarmed at update complete");
  if (fwcard_screen.TakeShowing()) Serial.println("fwcard: showing post-update message");
  if (!fwcard_screen.Active()) return false;

  char rows[FwCardScreen::kRows][FwCardScreen::kCols + 1];
  bool bar;
  uint32_t pct;
  fwcard_screen.Rows(rows, &bar, &pct);
  graphics.drawFrame(0, 0, 128, 64);
  graphics.setPrintPos(4, 3);
  graphics.print("FIRMWARE CARD");
  graphics.drawHLine(1, 13, 126);
  // Rows are 9 px apart; the bar takes the gap under row 0. The last row ends
  // at y=63 with the bar (rows 1-3 at 37/46/55), at y=60 without (rows 0-4); the
  // six-row post-update message uses a pitch of 8 and ends at y=63.
  graphics.setPrintPos(4, 16);
  graphics.print(rows[0]);
  const int pitch = rows[5][0] ? 8 : 9;   // six rows only on the post-update message
  int y = 16 + pitch;
  if (bar) {
    graphics.drawFrame(4, 26, 120, 8);
    graphics.drawRect(6, 28, (int)(pct * 116 / 100), 4);
    y = 37;
  }
  for (int i = 1; i < FwCardScreen::kRows; ++i, y += pitch) {
    if (!rows[i][0]) continue;
    graphics.setPrintPos(4, y);
    graphics.print(rows[i]);
  }
  return true;
}
#endif

#if defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)
// X+Y panel chord (XyChord.h): hold both for 600 ms to toggle all remotes on
// the 200e bus: POLL_DONE then REMOTE_ENABLE, or (next hold) POLL_DONE then REMOTE_DISABLE. Reads the raw panel pins and never touches the
// UI event queue, so every app still sees X and Y exactly as before. Inactive
// while Quadrants is the active app (X+Y is its Audio Setup shortcut) and
// whenever the app switcher / screensaver is up. Deliberate manual action:
// remote-enable makes modules restore their saved preset.
static XyChord::Tracker xy_chord;

FLASHMEM __attribute__((noinline)) static void XyChordPump() {
  XyChord::Inputs in;
  in.x = OC::ui.read_immediate(OC::CONTROL_BUTTON_X);
  in.y = OC::ui.read_immediate(OC::CONTROL_BUTTON_Y);
  in.app_ok = (OC::UI_MODE_MENU == ui_mode) &&
              (OC::global_settings.current_app_id != TWOCCS("QS"));
  if (OC::PresetBus::FwCardMode()) in.refusal = XyChord::FW_CARD;
  else if (CalRoutinePorts::CalRunActive()) in.refusal = XyChord::CAL_RUN;
  else if (OC::PresetBus::MasterBusyForChord()) in.refusal = XyChord::MASTER_BUSY;
  const uint32_t now = millis();
  const bool was_msg = xy_chord.MessageActive(now);
  const XyChord::Action a = xy_chord.Update(now, in);
  if (a == XyChord::SEND_POLL_DONE)
    xy_chord.Sent(now, a, OC::PresetBus::SendPollDone());
  else if (a == XyChord::SEND_REMOTE_ENABLE)
    xy_chord.Sent(now, a, OC::PresetBus::SendRemoteEnable());
  else if (a == XyChord::SEND_REMOTE_DISABLE)
    xy_chord.Sent(now, a, OC::PresetBus::SendRemoteDisable());
  if (xy_chord.TakeLogged())
    Serial.println(xy_chord.RemoteOn() ? "chord: X+Y poll-done + remote-enable sent"
                                       : "chord: X+Y poll-done + remote-disable sent");
  if (was_msg != xy_chord.MessageActive(now) || xy_chord.MessageActive(now)) MENU_REDRAW = 1;
}

// Short message box over whatever the app drew (same look as the firmware-card
// screen: frame, 6x8 text rows).
FLASHMEM __attribute__((noinline)) static void XyChordDraw() {
  if (!xy_chord.MessageActive(millis())) return;
  char rows[2][XyChord::kCols + 1];
  xy_chord.Rows(rows);
  graphics.clearRect(2, 18, 124, 28);
  graphics.drawFrame(2, 18, 124, 28);
  graphics.setPrintPos(6, 24);
  graphics.print(rows[0]);
  graphics.setPrintPos(6, 35);
  graphics.print(rows[1]);
}
#endif

// Called from Ui::DispatchEvents (OC_ui.cpp): true = the firmware-card screen is
// up and took the event. See FwCardScreen::Tracker::Swallow for what dismisses.
bool FwCardScreenSwallow(bool press) {
#if defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)
  return fwcard_screen.Swallow(press);
#else
  (void)press;
  return false;
#endif
}

FLASHMEM __attribute__((noinline)) void loop() {
  using namespace OC;
  CORE::app_isr_enabled = true;
  CORE::display_update_enabled = true;
  CORE::app_loop_enabled = true;
  uint32_t menu_draw_count = 0;
  uint32_t last_redraw_time = 0;

  while (true) {
    ++loop_counter;
    RT::LoopPass();   // pass length into the budget histogram
#if defined(XENO_CODEC_AUDIO) && defined(AUDIO_DEBUG_CLASS)
    // Keep the audio update list in dependency order. Rate-limited inside,
    // and skipped while a persistence window is open: a save has already
    // faded the output and is about to mask interrupts for a flash write,
    // which is not the moment to walk the graph.
    if (!RT::window_open) AudioGraph::MaintainOrder();
#endif
#if defined(__IMXRT1062__)
    watchdog_feed();  // a wedged loop() now reboots instead of bricking
#endif
#if defined(ARDUINO_TEENSY41)
    thisUSB.Task();
    usbMeter.Poll();   // USBTMC meter query, never waits
#endif

    // Refresh display
    if (MENU_REDRAW && CORE::display_update_enabled) {
      GRAPHICS_BEGIN_FRAME(false); // Don't busy wait

#if defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)
      // Modal firmware-card status. Yields to the two screens the user opens
      // on purpose, so the app switcher and preset overlay stay reachable.
      if (UI_MODE_APP_SETTINGS != ui_mode && !OC::PresetBusUI::Active() && FwCardScreenDraw()) {
        // drawn
      } else
#endif
      if (UI_MODE_APP_SETTINGS == ui_mode) {
        // Only draw the App menu here...
        // Handle events and process state changes elsewhere.
        //
        // No AppBase::Draw() call happens on this branch, so OC_app_base.cpp's
        // 700ms chord card (DrawChordHint) never appears here either -- and
        // that turns out to be correct rather than a gap. The card's content
        // is the four module-wide A/Z chords (app switcher, I/O settings,
        // screensaver, presets); NONE of them are live in this mode. This
        // branch calls ui.AppSettings(false) for events below, not
        // ui.DispatchEvents() -- the function that recognises those chords in
        // the first place (OC_ui.cpp) -- and AppSettings()'s own event switch
        // has no case for CONTROL_BUTTON_A or _Z at all: holding A here does
        // exactly nothing, on purpose, the same as before you opened this
        // screen by holding it. A card listing gestures that cannot fire
        // would teach the wrong thing. This screen also already carries its
        // own permanent "encR:pick  encL:back" legend, so the discoverability
        // gap the chord card exists to close (holding a button drawing
        // nothing) does not exist here to begin with.
        ui.AppSettings(true);

      } else if (OC::PresetBusUI::Active()) {
        // Same absence, different reason: PresetBusUI is not an AppBase
        // subclass and never routes through AppBase::Draw()/DispatchEvent(),
        // which is where the chord card's state (chord_hint_modifier/
        // chord_hint_ticks, both file-static in OC_app_base.cpp) is armed and
        // drawn. Unlike the app-switcher case above, the card's content WOULD
        // be accurate here -- PresetBusUI.cpp's HandleEvent() deliberately
        // forwards the A/Z+encoder chords instead of consuming them (see its
        // own comment above the CONTROL_BUTTON_L/R check) -- so this is a
        // real gap, not a deliberate omission: wiring it in would mean
        // exposing ArmChordHint/DrawChordHint out of OC_app_base.cpp, calling
        // the former from here (or OC_ui.cpp) on every event while the
        // overlay is open, and giving PresetBusUI a card of its own since it
        // has no AppBase id for the kChordGloss table to key on. Left undone
        // for now -- TODO.md tracks it.
        OC::PresetBusUI::Draw();
      } else { // if (UI_MODE_MENU == ui_mode) {
        OC_DEBUG_RESET_CYCLES(menu_draw_count, 512, DEBUG::MENU_draw_cycles);
        OC_DEBUG_PROFILE_SCOPE(DEBUG::MENU_draw_cycles);
        app_switcher.current_app()->Draw(ui_mode);
        ++menu_draw_count;
      }

#if defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)
      XyChordDraw();
#endif
      MENU_REDRAW = 0;
      last_redraw_time = ui.ticks();
      GRAPHICS_END_FRAME();
    }

    // Run current app
    if (CORE::app_loop_enabled)
      app_switcher.current_app()->DispatchLoop();

    // Take care of queued tasks
    OC::CORE::FlushTasks();
    OC::PresetEngine::Process();
    OC::TweightyBackgroundPump();   // after Process(): picks up a
                                     // just-applied RECALL in the same pass
    OC::PresetBus::Task();
    OC::PresetBusUI::Task();
#if defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)
    XyChordPump();
#endif
    OC::Bus200eBridgeUsb::Task();
    HS::ClockRoutingPump();
#ifdef CVMETER_ENABLED
    OC::CvMeter::Task();   // console CV stream / input calibration / counter
#endif
#if defined(ARDUINO_TEENSY41)
    // A cancelled 259e run's COMMIT verdict is finished here in EVERY build: in
    // T41 / T41_audio nothing else would collect it, and CalRunActive() (which
    // gates every 259e write and preset restore) would stay true for good.
    CalRoutinePorts::CalTask();
#endif
#if defined(ARDUINO_TEENSY41) && defined(PRINT_DEBUG)
    MeterConsoleTask();    // console 'e': print the meter's answer when it lands
    CalRoutinePorts::Cal259Task();  // console '=': 259e read-only requests
#endif

    // UI events
    if (UI_MODE_APP_SETTINGS == ui_mode) {
      if (!ui.AppSettings(false)) {
        // exit menu, resume app
        ui_mode = UI_MODE_MENU;
      }
    } else {
      UiMode mode = ui.DispatchEvents(app_switcher.current_slot());

      // State transition for app
      if (mode != ui_mode) {
        if (UI_MODE_SCREENSAVER == mode)
          app_switcher.current_app()->DispatchAppEvent(APP_EVENT_SCREENSAVER_ON);
        else if (UI_MODE_SCREENSAVER == ui_mode)
          app_switcher.current_app()->DispatchAppEvent(APP_EVENT_SCREENSAVER_OFF);
        else if (UI_MODE_APP_SETTINGS == mode)
          app_switcher.current_app()->DispatchAppEvent(APP_EVENT_SUSPEND);

        ui_mode = mode;
      }
    }

    if (ui.ticks() - last_redraw_time > REDRAW_TIMEOUT_MS)
      MENU_REDRAW = 1;

#ifdef MTP_INTERFACE
    // handle MTP Disk requests
    MTP.loop();
#endif

    static size_t cap_idx = 0;
    static elapsedMicros cap_send_time = 0;
    // check for request from PC to capture the screen
    if (Serial && Serial.available() > 0) {
      bool capreq = false;
      // Console lock: hosts like the Jetson's ModemManager AT/MBIM-probe every
      // new CDC port, and that byte soup has hit real commands ('D' froze the
      // display, '(' fired preset saves, 'i'/'C'/'F' are worse). Ignore all
      // input until the literal sequence "pew!" arrives.
      static bool console_unlocked = false;
      static uint32_t unlock_shift = 0;
      static uint32_t destructive_arm_ms = 0;  // C/F double-press confirm
      static char destructive_arm_key = 0;
      static uint8_t destructive_arm_addr = 0; // 'x': the address that was armed
      // 'm' bench trigger: master a BACKUP against a foreign module. The
      // address isn't known ahead of time (this is the empirical-discovery
      // step), so it's typed as 2 hex digits right after the key -- no
      // blocking Serial read, just two more passes through this same loop
      // with the next bytes captured as digits instead of dispatched.
      static bool master_addr_pending = false;
      static uint8_t master_addr_digits = 0;
      static uint8_t master_addr_value = 0;
      // 'q' bench trigger: master a QUERY at a foreign module and print the
      // version string it answers with -- the direct way to find out WHICH
      // module is at an address (a BACKUP only proves something is there).
      // Same 2-hex-digit, no-blocking-read convention as 'm' above.
      static bool query_addr_pending = false;
      static uint8_t query_addr_digits = 0;
      static uint8_t query_addr_value = 0;
      // 'S' bench trigger: bus-wide broadcast SAVE to a specific slot
      // (0-29), typed as 2 DECIMAL digits right after the key -- same
      // no-blocking-read pattern as master_addr_pending above.
      static bool save_slot_pending = false;
      static uint8_t save_slot_digits = 0;
      static uint8_t save_slot_value = 0;
      // 'R' bench trigger: bus-wide broadcast RECALL from a specific slot
      // (0-29), same 2-DECIMAL-digit convention as 'S'.
      // LOCAL slot save/recall by number. The bench had only '(' and ')' for
      // slot 0 and '{' '}' for slot 1, which is useless on a module whose
      // low slots hold real presets: there was no way to exercise the slot
      // writer without overwriting somebody's work. These touch this module's
      // own storage only -- no bus traffic, nothing broadcast.
      static bool lsave_pending = false;
      static uint8_t lsave_digits = 0;
      static uint8_t lsave_value = 0;
      static bool lrecall_pending = false;
      static uint8_t lrecall_digits = 0;
      static uint8_t lrecall_value = 0;
      // 'A' bench trigger: switch to any app by container index, 2 decimal
      // digits. 'a' only reaches Captain, which left cross-app preset recall
      // -- the one path where a slot changes the running app -- untestable
      // from a headless bench: every slot saved here was the same app.
      static bool app_switch_pending = false;
      static uint8_t app_switch_digits = 0;
      static uint8_t app_switch_value = 0;
#if defined(__IMXRT1062__)
      // 'j' bench trigger: one more character names the control to press.
      // See ConsolePress().
      static bool press_pending = false;
      static uint8_t chord_digits = 0;   // 0 = idle, 1 = waiting for the key
      static char chord_mod = 0;
#endif
      static bool recall_slot_pending = false;
      static uint8_t recall_slot_digits = 0;
      static uint8_t recall_slot_value = 0;
      // 'w' bench trigger: patch ONE byte in the resident card image (the
      // last MasterBackup capture) -- 4 hex digits for the offset (0-0xFFFF,
      // covers the whole card), then 2 hex digits for the new byte value.
      // Read-modify-verify only: never touches the bus by itself. Pairs
      // with 'x' below to actually push the patched image back out.
      static bool patch_pending = false;
      static uint8_t patch_digits = 0;
      static uint16_t patch_offset = 0;
      static uint8_t patch_value = 0;
      // 'x' bench trigger: MasterRestore() the resident (possibly just-'w'-
      // patched) card image out to a foreign module -- the first time this
      // codebase has ever pushed bytes TO a real module rather than only
      // reading them. Same double-press-within-3s guard as C/F/Z, on
      // purpose: this is the one bench command that can actually change
      // what a real, physical Buchla module has stored. 2 hex digits for
      // the target address, same convention as 'm'/'q'.
      static bool restore_addr_pending = false;
      static uint8_t restore_addr_digits = 0;
      static uint8_t restore_addr_value = 0;
      // 'W' raw-frame sender: accumulate hex bytes then Enter/space to master
      // an arbitrary general-call frame (block-move 0x07, slot-exchange 0x08,
      // remote enable/disable, etc). Even nibble count required; bounded to
      // avoid a runaway. See PresetBus::SendRawFrame -- expert/bench use.
      static bool rawframe_pending = false;
      static uint8_t rawframe_buf[32];
      static uint8_t rawframe_len = 0;   // whole bytes assembled so far
      static uint8_t rawframe_nib = 0;   // 0 = expecting hi nibble, 1 = lo
      // 'H' firmware-card load: hex byte pairs of a v1 card image, then '#' and
      // 16 hex digits (crc32 then length, both big-endian), nothing else. Any
      // other byte aborts the load. See PresetBus::FwCardCommit.
      static bool fwload_pending = false;
      static uint8_t fwload_phase = 0;     // 0 = data, 1 = trailer
      static int8_t fwload_nib = -1;       // -1 = expecting hi nibble
      static uint8_t fwload_byte = 0;
      static uint64_t fwload_tr = 0;
      static uint8_t fwload_trn = 0;
      static uint32_t fwload_count = 0;
#if defined(ARDUINO_TEENSY41) && defined(PRINT_DEBUG)
      // 'e' bench DMM query: printable bytes up to Enter form one SCPI line
      // (at most 64 chars, the allowlist's own cap). Any control byte
      // cancels, as for 'd'; an over-long line cancels and the rest of it,
      // up to its Enter, is swallowed rather than run as commands.
      static bool meter_line_pending = false;
      static bool meter_line_discard = false;
      static bool meter_swallow_lf = false;   // the LF of a CR LF that submitted
      static char meter_line[USBTMCDevice::kMaxLine + 1];
      static uint8_t meter_line_len = 0;
#endif
      do {
        int cmd = Serial.read();
        if (!console_unlocked) {
          unlock_shift = (unlock_shift << 8) | (uint8_t)cmd;
          if (unlock_shift == 0x70657721) {  // "pew!"
            console_unlocked = true;
            Serial.println("-=[ console unlocked ]=-");
            Serial.println("NEVER send pew! again: p toggles the overlay, e starts a bench-DMM "
                           "SCPI line that swallows the next input, w patches a card byte");
          }
          continue;
        }
        if (fwload_pending) {
          int v = -1;
          if (cmd >= '0' && cmd <= '9') v = cmd - '0';
          else if (cmd >= 'a' && cmd <= 'f') v = cmd - 'a' + 10;
          else if (cmd >= 'A' && cmd <= 'F') v = cmd - 'A' + 10;
          if (fwload_phase == 0) {
            if (cmd == '#') { fwload_phase = 1; fwload_trn = 0; fwload_tr = 0; continue; }
            if (cmd == ' ' || cmd == '\r' || cmd == '\n') continue;
            if (v < 0) {
              Serial.printf("fwcard: load aborted at byte %lu (non-hex input)\n",
                            (unsigned long)fwload_count);
              OC::PresetBus::FwCardAbort();
              fwload_pending = false;
              continue;
            }
            if (fwload_nib < 0) { fwload_byte = (uint8_t)(v << 4); fwload_nib = 0; }
            else {
              OC::PresetBus::FwCardPush((uint8_t)(fwload_byte | v));
              fwload_nib = -1;
              ++fwload_count;
            }
            continue;
          }
          if (v < 0) {
            Serial.println("fwcard: load aborted (bad trailer)");
            OC::PresetBus::FwCardAbort();
            fwload_pending = false;
            continue;
          }
          fwload_tr = (fwload_tr << 4) | (uint64_t)v;
          if (++fwload_trn < 16) continue;
          const uint32_t crc = (uint32_t)(fwload_tr >> 32);
          const uint32_t len = (uint32_t)fwload_tr;
          const int rc = OC::PresetBus::FwCardCommit(len, crc);
          if (rc == 0)
            Serial.printf("fwcard: OK %lu bytes crc %08lX written, read back, ARMED\n",
                          (unsigned long)len, (unsigned long)crc);
          else
            Serial.printf("fwcard: FAILED rc=%d (got %lu bytes; -2 length, -3 header, -4 crc, -5 file, -6 no memory for the buffer)\n",
                          rc, (unsigned long)fwload_count);
          fwload_pending = false;
          continue;
        }
        if (master_addr_pending) {
          int v = -1;
          if (cmd >= '0' && cmd <= '9') v = cmd - '0';
          else if (cmd >= 'a' && cmd <= 'f') v = cmd - 'a' + 10;
          else if (cmd >= 'A' && cmd <= 'F') v = cmd - 'A' + 10;
          if (v < 0) {
            Serial.println("master backup: cancelled (not a hex digit)");
            master_addr_pending = false;
            continue;
          }
          master_addr_value = (uint8_t)((master_addr_value << 4) | v);
          if (++master_addr_digits < 2) continue;  // wait for the 2nd digit
          master_addr_pending = false;
          if (CalRoutinePorts::CalRunActive()) {
            Serial.println("master backup: refused, a Cal Routine run is open (CALR,BUSY_CAL)");
            continue;
          }
#if defined(__IMXRT1062__) && defined(ARDUINO_TEENSY41)
          Serial.printf("master backup: targeting module %02X\n",
                        master_addr_value);
          // Same discipline as StartRead(): retire whatever the last job
          // left behind, or the master FSM refuses this one as busy.
          OC::PresetBus::MasterReset();
          const int rc = OC::PresetBus::MasterBackup(master_addr_value);
          Serial.printf("  MasterBackup() returned %d (0=accepted; "
                        "watch 'b' for progress)\n", rc);
          if (rc == -(int)BUS200E_MASTER_ERR_FW_CARD)
            Serial.println("  refused: the firmware card is being served (reboot with it "
                           "disarmed, or 'k', or wait for a complete read + 30 s quiet)");
#endif
          continue;
        }
#if defined(__IMXRT1062__)
        if (press_pending) {
          press_pending = false;
          ConsolePress((char)cmd);
          continue;
        }
        if (chord_digits) {
          if (1 == chord_digits) { chord_mod = (char)cmd; chord_digits = 2; continue; }
          chord_digits = 0;
          ConsoleChord(chord_mod, (char)cmd);
          continue;
        }
#endif
        if (app_switch_pending) {
          if (cmd < '0' || cmd > '9') {
            Serial.println("app switch: cancelled (not a decimal digit)");
            app_switch_pending = false;
            continue;
          }
          app_switch_value = (uint8_t)(app_switch_value * 10 + (cmd - '0'));
          if (++app_switch_digits < 2) continue;
          app_switch_pending = false;
          if (app_switch_value >= OC::NumApps()) {
            Serial.printf("app switch: index %d out of range (0-%u)\n",
                          app_switch_value, (unsigned)OC::NumApps() - 1);
            continue;
          }
          OC::SwitchToApp(app_switch_value);
          continue;
        }
        if (query_addr_pending) {
          int v = -1;
          if (cmd >= '0' && cmd <= '9') v = cmd - '0';
          else if (cmd >= 'a' && cmd <= 'f') v = cmd - 'a' + 10;
          else if (cmd >= 'A' && cmd <= 'F') v = cmd - 'A' + 10;
          if (v < 0) {
            Serial.println("query: cancelled (not a hex digit)");
            query_addr_pending = false;
            continue;
          }
          query_addr_value = (uint8_t)((query_addr_value << 4) | v);
          if (++query_addr_digits < 2) continue;  // wait for the 2nd digit
          query_addr_pending = false;
#if defined(__IMXRT1062__) && defined(ARDUINO_TEENSY41)
          Serial.printf("query: asking module %02X who it is\n",
                        query_addr_value);
          // Clear a terminal state left by the PREVIOUS query before starting
          // this one -- exactly what AppBus200e::StartProbe does, and what
          // this path was missing. A query to an address nobody answers ends
          // FAILED/NO_RESPONSE and stays there, so the next MasterQuery is
          // refused and so is every one after it. Found scanning the bus: the
          // first address in the sweep was empty, and all sixty that followed
          // reported nothing while the modules were sitting right there.
          OC::PresetBus::MasterQueryReset();
          const int qrc = OC::PresetBus::MasterQuery(query_addr_value);
          // The answer is a separate bus frame arriving milliseconds later,
          // so it can't be printed here: PresetBus::Task() prints it (or the
          // timeout) as soon as it lands. 'b' shows the same result on demand.
          Serial.printf("  MasterQuery() returned %d (0=accepted; the reply "
                        "prints itself when it arrives)\n", qrc);
#endif
          continue;
        }
        if (lsave_pending || lrecall_pending) {
          const bool saving = lsave_pending;
          uint8_t &digits = saving ? lsave_digits : lrecall_digits;
          uint8_t &value  = saving ? lsave_value  : lrecall_value;
          if (cmd < '0' || cmd > '9') {
            Serial.printf("local %s: cancelled (not a decimal digit)\n",
                          saving ? "save" : "recall");
            lsave_pending = lrecall_pending = false;
            continue;
          }
          value = (uint8_t)(value * 10 + (cmd - '0'));
          if (++digits < 2) continue;
          lsave_pending = lrecall_pending = false;
          if (value > 29) {
            Serial.printf("local %s: slot %d out of range (0-29)\n",
                          saving ? "save" : "recall", value);
            continue;
          }
          Serial.printf("local %s slot %d\n", saving ? "save" : "recall", value);
          if (saving) OC::PresetEngine::RequestSave(value);
          else        OC::PresetEngine::RequestRecall(value);
          continue;
        }
        if (save_slot_pending) {
          if (cmd < '0' || cmd > '9') {
            Serial.println("broadcast save: cancelled (not a decimal digit)");
            save_slot_pending = false;
            continue;
          }
          save_slot_value = (uint8_t)(save_slot_value * 10 + (cmd - '0'));
          if (++save_slot_digits < 2) continue;  // wait for the 2nd digit
          save_slot_pending = false;
          if (save_slot_value > 29) {
            Serial.printf("broadcast save: slot %d out of range (0-29), "
                          "cancelled\n", save_slot_value);
            continue;
          }
#if defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)
          Serial.printf("broadcast SAVE: slot %d -- every remote-enabled "
                        "module on the bus stores its current state here "
                        "now\n", save_slot_value);
          OC::PresetBus::BroadcastSave(save_slot_value);
#endif
          continue;
        }
        if (recall_slot_pending) {
          if (cmd < '0' || cmd > '9') {
            Serial.println("broadcast recall: cancelled (not a decimal digit)");
            recall_slot_pending = false;
            continue;
          }
          recall_slot_value = (uint8_t)(recall_slot_value * 10 + (cmd - '0'));
          if (++recall_slot_digits < 2) continue;  // wait for the 2nd digit
          recall_slot_pending = false;
          if (recall_slot_value > 29) {
            Serial.printf("broadcast recall: slot %d out of range (0-29), "
                          "cancelled\n", recall_slot_value);
            continue;
          }
#if defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)
          Serial.printf("broadcast RECALL: slot %d\n", recall_slot_value);
          OC::PresetBus::BroadcastRecall(recall_slot_value);
#endif
          continue;
        }
        if (patch_pending) {
          int v = -1;
          if (cmd >= '0' && cmd <= '9') v = cmd - '0';
          else if (cmd >= 'a' && cmd <= 'f') v = cmd - 'a' + 10;
          else if (cmd >= 'A' && cmd <= 'F') v = cmd - 'A' + 10;
          if (v < 0) {
            Serial.println("patch: cancelled (not a hex digit)");
            patch_pending = false;
            continue;
          }
          if (patch_digits < 4) {
            patch_offset = (uint16_t)((patch_offset << 4) | v);
          } else {
            patch_value = (uint8_t)((patch_value << 4) | v);
          }
          if (++patch_digits < 6) continue;  // 4 offset digits + 2 value digits
          patch_pending = false;
          if (CalRoutinePorts::CalRunActive()) {
            Serial.println("patch: refused, a Cal Routine run is open (CALR,BUSY_CAL)");
            continue;
          }
#if defined(__IMXRT1062__) && defined(ARDUINO_TEENSY41)
          uint8_t *img = OC::PresetBus::MasterCardImage();
          if (!img) {
            Serial.println("patch: no card image resident (not CardServing())");
          } else if (patch_offset >= 65536) {
            Serial.printf("patch: offset %04X out of range\n", patch_offset);
          } else {
            const uint8_t old = img[patch_offset];
            img[patch_offset] = patch_value;
            Serial.printf("patch: offset %04X (%u): %02X -> %02X\n",
                          patch_offset, patch_offset, old, patch_value);
          }
#endif
          continue;
        }
        if (restore_addr_pending) {
          int v = -1;
          if (cmd >= '0' && cmd <= '9') v = cmd - '0';
          else if (cmd >= 'a' && cmd <= 'f') v = cmd - 'a' + 10;
          else if (cmd >= 'A' && cmd <= 'F') v = cmd - 'A' + 10;
          if (v < 0) {
            Serial.println("master restore: cancelled (not a hex digit)");
            restore_addr_pending = false;
            continue;
          }
          restore_addr_value = (uint8_t)((restore_addr_value << 4) | v);
          if (++restore_addr_digits < 2) continue;  // wait for the 2nd digit
          restore_addr_pending = false;
#if defined(__IMXRT1062__) && defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)
          // Refuse before arming as well as before firing: after a failed or
          // holed m the image is blanked, and pushing it erases the bank.
          if (const char *why = OC::PresetBus::RestoreRefusal()) {
            destructive_arm_ms = 0;
            Serial.printf("master restore: REFUSED - %s. Take a clean m%02X first.\n",
                          why, restore_addr_value);
            continue;
          }
#endif
          // The prompt says "the SAME 2 hex digits", and the code now means
          // it: a second 'x' with a DIFFERENT address inside the window used
          // to fire at that address, which had never been confirmed at all.
          // Different address = a fresh arm, not a confirmation.
          if (millis() - destructive_arm_ms >= 3000 || destructive_arm_key != 'x'
              || destructive_arm_addr != restore_addr_value) {
            destructive_arm_ms = millis();
            destructive_arm_key = 'x';
            destructive_arm_addr = restore_addr_value;
            Serial.printf("master restore: target %02X armed -- press 'x' "
                          "then the SAME 2 hex digits again within 3s to "
                          "actually push the card image to the module\n",
                          restore_addr_value);
            continue;
          }
          destructive_arm_ms = 0;
          if (CalRoutinePorts::CalRunActive()) {
            Serial.println("master restore: refused, a Cal Routine run is open (CALR,BUSY_CAL)");
            continue;
          }
#if defined(__IMXRT1062__) && defined(ARDUINO_TEENSY41)
          Serial.printf("master restore: pushing card image to module %02X "
                        "NOW\n", restore_addr_value);
          const int rrc = OC::PresetBus::MasterRestore(restore_addr_value);
          Serial.printf("  MasterRestore() returned %d (0=accepted; "
                        "watch 'b' for progress)\n", rrc);
#endif
          continue;
        }
        if (rawframe_pending) {
          // Enter, space or any other non-hex char ends the frame and sends.
          if (cmd == '\r' || cmd == '\n' || cmd == ' ') {
            rawframe_pending = false;
            if (rawframe_nib != 0) {
              Serial.println("rawframe: odd number of hex nibbles, cancelled");
              continue;
            }
            if (rawframe_len == 0) {
              Serial.println("rawframe: no bytes, cancelled");
              continue;
            }
            // While a Cal Routine run is open (or a cancelled 259e run's COMMIT
            // verdict is pending) this port passes CAL frames only, and never a
            // PUT (0x12) or COMMIT (0x0B), whatever the address: the run owns the
            // 259e's record, and a second COMMIT would be a second flash rewrite.
            if (CalRoutinePorts::CalRunActive() &&
                !CalRec::ConsoleFrameAllowedDuringRun(rawframe_buf, rawframe_len)) {
              Serial.println("rawframe: refused, a Cal Routine run is open (CALR,BUSY_CAL): "
                             "CAL frames only, never PUT 12 or COMMIT 0B");
              continue;
            }
            Serial.print("rawframe: sending");
            for (uint8_t i = 0; i < rawframe_len; i++)
              Serial.printf(" %02X", rawframe_buf[i]);
            Serial.println();
            // Warn, never refuse: sending a deliberately malformed frame is
            // half the point of a raw sender. But every frame this firmware
            // builds sets byte 0 to "bytes after itself"
            // (Bus200eBuildQueryFrame), and a length byte that disagrees with
            // what actually follows is the most likely way to hang a module by
            // accident rather than on purpose.
            if (rawframe_buf[0] != (uint8_t)(rawframe_len - 1))
              Serial.printf("  NOTE: byte 0 is %02X, but %u bytes follow it "
                            "(expected %02X)\n",
                            rawframe_buf[0], (unsigned)(rawframe_len - 1),
                            (uint8_t)(rawframe_len - 1));
            if (rawframe_len > 3 && (rawframe_buf[3] == 0x07 || rawframe_buf[3] == 0x08))
              Serial.println("  NOTE: cmd 07/08 are broadcast, ignore the "
                             "destination address, and rewrite preset flash.");
#if defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)
            const int wrc = OC::PresetBus::SendRawFrame(rawframe_buf, rawframe_len);
            if (wrc == 0)       Serial.println("  ACK");
            else if (wrc == -1) Serial.println("  refused: bus not quiet (tx gate closed) -- retry");
            else if (wrc == -2) Serial.println("  refused: bad args");
            else                Serial.printf("  Wire error %d (2=NAK, 4=other)\n", wrc);
#endif
            continue;
          }
          int v = -1;
          if (cmd >= '0' && cmd <= '9') v = cmd - '0';
          else if (cmd >= 'a' && cmd <= 'f') v = cmd - 'a' + 10;
          else if (cmd >= 'A' && cmd <= 'F') v = cmd - 'A' + 10;
          if (v < 0) {
            Serial.println("rawframe: cancelled (not a hex digit)");
            rawframe_pending = false;
            continue;
          }
          if (rawframe_len >= sizeof(rawframe_buf)) {
            Serial.println("rawframe: too long, cancelled");
            rawframe_pending = false;
            continue;
          }
          if (rawframe_nib == 0) {
            rawframe_buf[rawframe_len] = (uint8_t)(v << 4);
            rawframe_nib = 1;
          } else {
            rawframe_buf[rawframe_len] |= (uint8_t)v;
            rawframe_len++;
            rawframe_nib = 0;
          }
          continue;
        }
#if defined(ARDUINO_TEENSY41) && defined(PRINT_DEBUG)
        if (meter_swallow_lf) {
          meter_swallow_lf = false;
          if (cmd == '\n') continue;
        }
        if (meter_line_discard) {
          if (cmd == '\r' || cmd == '\n') {
            meter_line_discard = false;
            meter_swallow_lf = (cmd == '\r');
          }
          continue;
        }
        if (meter_line_pending) {
          if (cmd == '\r' || cmd == '\n') {
            meter_line_pending = false;
            meter_swallow_lf = (cmd == '\r');
            if (!meter_line_len) {
              Serial.println("METER,ERR,cancelled (empty line)");
              continue;
            }
            meter_line[meter_line_len] = 0;
            MeterConsoleSubmit(meter_line);
            continue;
          }
          if (cmd < 0x20 || cmd > 0x7E) {
            meter_line_pending = false;
            Serial.println("METER,ERR,cancelled (control byte)");
            continue;
          }
          if (meter_line_len >= USBTMCDevice::kMaxLine) {
            meter_line_pending = false;
            meter_line_discard = true;
            Serial.println("METER,ERR,cancelled (line over 64 chars)");
            continue;
          }
          meter_line[meter_line_len++] = (char)cmd;
          continue;
        }
#endif
#if defined(ARDUINO_TEENSY41) && defined(PRINT_DEBUG)
        // '=' (259e read-only access) arguments: CalRoutinePorts.h.
        if (CalRoutinePorts::Cal259Consume(cmd)) continue;
#endif
#ifdef CVMETER_ENABLED
        // 'd' and 'Q' arguments, and the input-calibration dialog, which
        // owns every byte while it is open (CvMeter.h).
        if (OC::CvMeter::Consume(cmd)) continue;
#endif
#if defined(__IMXRT1062__) && defined(PRINT_DEBUG)
        // '%' (frequency counter): %r read, %c+0012.3 clock ppm, %cx clear, %gf/%gs gate.
        // After every consumer above: a dialog that owns the console (the CV
        // meter's d/Q prompts, the 259e arguments) must see every byte, '%' included.
        if (FreqConsoleByte(cmd)) continue;
#endif
#ifdef BUSCAP_CONSOLE
        // '~' (200e bus capture): ~a ~o ~t ~x ~s ~d ~p. Last in the chain.
        if (BusCapConsoleByte(cmd)) continue;
#endif
        switch (cmd) {
#ifdef PRINT_DEBUG
          case 'z':
            Serial.println("-=[ PEW PEW NERDS! ]=-");
            Serial.println("-- system --");
#if defined(__IMXRT1062__)
            Serial.println("t selftest   a activate Captain MIDI   A switch app by index (lists them)");
            Serial.println("X force 16 ADC capture re-aligns at varied trigger phases (ADC,REALIGN,count=n)");
            Serial.println("j<key> press the panel: l r a b z x y tap, capitals hold, [ ] encL, - + encR");
            Serial.println("%r frequency counter reading (SFREQ,...)  %c+0012.3 clock ppm  %cx clear  %gf/%gs gate");
#ifdef BUSCAP_CONSOLE
            Serial.println("~a arm bus capture on ALF  ~o on our next transmit  ~t trigger now  ~x disarm  ~s status  ~d dump  ~p pads");
#endif
#endif
            Serial.printf("I app ISR [%s]   D display [%s]   L app loop [%s]\n",
                          OC::CORE::app_isr_enabled ? "on" : "OFF",
                          OC::CORE::display_update_enabled ? "on" : "OFF",
                          OC::CORE::app_loop_enabled ? "on" : "OFF");
#if defined(__IMXRT1062__)
#if defined(ARDUINO_TEENSY41)
            Serial.println("i i2c scan   u host devices + MIDI profiles   g save globals+app data");
            Serial.println("e<SCPI line>Enter one allowlisted query to the USB bench DMM (METER,...)");
            Serial.println("-- preset bus --");
            Serial.println("local:  ( save0  ) recall0  { save1  } recall1");
#if defined(PRESET_BUS)
            Serial.println("bus:    > save0  < recall0  . save1  , recall1  (broadcast!)");
#endif
            Serial.printf("p overlay UI [%s]   b bus dump   B verbose [%s]   k card serve [%s]\n",
                          OC::PresetBusUI::Active() ? "open" : "closed",
                          OC::PresetBus::Verbose() ? "on" : "off",
                          OC::PresetBus::CardServing() ? "on" : "off");
            Serial.printf("H load firmware-card image (host tool)   M arm/disarm FW card at boot [%s%s]\n",
                          OC::PresetBus::FwCardArmed() ? "armed" : "off",
                          OC::PresetBus::FwCardMode() ? ", serving" : "");
            Serial.println("m master BACKUP <2 hex digit addr>   c dump last capture (hex)");
            Serial.println("q QUERY module identity <2 hex digit addr>");
            Serial.printf("y USB bridge status + fallback usbMIDI poll [%s]\n",
                          OC::Bus200eBridgeUsb::Polling() ? "on" : "off");
#endif
#ifdef CVMETER_ENABLED
            OC::CvMeter::PrintHelp();
#endif
            Serial.println("-- files --");
            Serial.println("l list LittleFS   s list SD   h LittleFS health (open() cost)");
            Serial.println("-- DANGER --");
            Serial.println("C RESET config file   F ERASE ALL LittleFS files");
#endif
            Serial.println("(any other key = screen capture)");
            break;

          case 'I':
            OC::CORE::app_isr_enabled = !OC::CORE::app_isr_enabled;
            Serial.printf("App ISR = %s\n", OC::CORE::app_isr_enabled ? "ON" : "OFF");
            break;
          case 'D':
            OC::CORE::display_update_enabled = !OC::CORE::display_update_enabled;
            Serial.printf("Display Redraw = %s\n", OC::CORE::display_update_enabled ? "ON" : "OFF");
            break;
          case 'L':
            OC::CORE::app_loop_enabled = !OC::CORE::app_loop_enabled;
            Serial.printf("App Loop = %s\n", OC::CORE::app_loop_enabled ? "ON" : "OFF");
            break;

#if defined(__IMXRT1062__)
#if defined(ARDUINO_TEENSY41)
          case 'i':
            ScanI2C();
            break;
          // preset-engine bench triggers: [ = save, ] = recall (slot 0);
          // { and } use slot 1
          case '(': OC::PresetEngine::RequestSave(0); break;
          case ')': OC::PresetEngine::RequestRecall(0); break;
          case '{': OC::PresetEngine::RequestSave(1); break;
          case '}': OC::PresetEngine::RequestRecall(1); break;
          // Preset export/import to the SD card. Presets themselves always
          // live on internal flash; the card is how one moves between modules.
          // Console-only for now -- there is deliberately no panel gesture
          // yet, because a half-built one would be worse than none.
          case 'E': {   // export every used slot
            int n = 0, fail = 0, legacy = 0, nocard = 0, damaged = 0;
            for (uint8_t i = 0; i < OC::PresetEngine::kNumSlots; ++i) {
              switch (OC::PresetEngine::ExportSlot(i)) {
                case OC::PresetEngine::EXPORT_OK:     ++n; break;
                case OC::PresetEngine::EXPORT_EMPTY:  break;
                case OC::PresetEngine::EXPORT_LEGACY: ++legacy; break;
                case OC::PresetEngine::EXPORT_NO_CARD: ++nocard; break;
                case OC::PresetEngine::EXPORT_BAD_FILE:
                  Serial.printf("slot %d is damaged on the module\n", i);
                  ++damaged; break;
                default: ++fail; break;
              }
            }
            // Report each cause separately. "N failed" alone sent someone
            // looking at the card when the real answer was that every slot
            // predated the container format.
            if (nocard) { Serial.println("no card"); break; }
            Serial.printf("exported %d slot(s)\n", n);
            if (legacy)
              Serial.printf("%d slot(s) are pre-container: save each one once "
                            "to convert it, then export again\n", legacy);
            if (damaged)
              Serial.printf("%d slot(s) are damaged on the module and were not "
                            "exported: a recall would refuse them too; re-save "
                            "each one to replace it\n", damaged);
            if (fail) Serial.printf("%d slot(s) FAILED to copy\n", fail);
            break;
          }
          // 'J', not 'I': 'I' is the app-ISR toggle thirty lines up, and this
          // clashed with it. It compiled everywhere the four-target build gate
          // looks because none of those define PRINT_DEBUG -- which is also
          // why nobody noticed the whole export/import feature was compiled
          // OUT of every shipping target. The gate must include T41_console.
          case 'J': {   // import every slot the card holds
            const int have = OC::PresetEngine::CardSlotCount();
            if (have < 0) { Serial.println("no card"); break; }
            int n = 0, fail = 0;
            for (uint8_t i = 0; i < OC::PresetEngine::kNumSlots; ++i) {
              const OC::PresetEngine::ExportResult r =
                  OC::PresetEngine::ImportSlot(i);
              if (r == OC::PresetEngine::EXPORT_OK) ++n;
              else if (r != OC::PresetEngine::EXPORT_EMPTY) ++fail;
            }
            OC::PresetEngine::FlushSlotNames();   // one write for the batch
            Serial.printf("card holds %d, imported %d, %d failed\n",
                          have, n, fail);
            break;
          }
          case 'g':
            Serial.println("Saving global settings + app data...");
            OC::SaveAppData();
            break;
          case 'u':  // USB host port device identities + profile table
            for (int hp = 0; hp < 2; ++hp) {
              const char *pn = (const char *)usbHostMIDI[hp].product();
              Serial.printf("host%d: vid=%04X pid=%04X product=%s\n", hp + 1,
                            usbHostMIDI[hp].idVendor(), usbHostMIDI[hp].idProduct(),
                            (usbHostMIDI[hp].idVendor() && pn) ? pn : "-");
            }
            Serial.printf("meter: vid=%04X pid=%04X connected=%d\n",
                          usbMeter.idVendor(), usbMeter.idProduct(),
                          usbMeter.connected() ? 1 : 0);
            CaptainDumpProfiles();
            break;
#if defined(ARDUINO_TEENSY41) && defined(PRINT_DEBUG)
          case 'e':  // bench DMM: e<SCPI line>Enter (collected above)
            // Not 'U': that key is AudioGraph::Reorder (docs/Timing-Budget.md).
            meter_line_pending = true;
            meter_line_len = 0;
            break;
#endif
          case 'p':  // toggle the preset-bus overlay (remote UI inspection)
            if (OC::PresetBusUI::Active()) OC::PresetBusUI::Exit();
            else OC::PresetBusUI::Enter();
            Serial.printf("PresetBusUI %s\n",
                          OC::PresetBusUI::Active() ? "open" : "closed");
            break;
          case 'P':  // poke a MESSAGE_POPUP, so the cross-app popup path can
                     // actually be TESTED on the bench instead of reasoned
                     // about. Every real producer of these is a failure that
                     // cannot be provoked safely from here: PhzConfig's
                     // "Corrupt File!!" needs a damaged file, PresetEngine's
                     // "Disk full !!" needs a full card, and "Empty preset"
                     // needs a preset recall, which changes this module's own
                     // state. This pokes the same popup those do, and touches
                     // nothing else.
            HS::PokePopup(HS::MESSAGE_POPUP, "BENCH POPUP");
            Serial.println("poked MESSAGE_POPUP");
            break;
          case 'b': OC::PresetBus::DebugDump(); break;
          case 'H':  // load a firmware-card image into FWCARD.BIN (host tool streams it)
            if (OC::PresetBus::FwCardBegin(0) == 0) {
              fwload_pending = true;
              fwload_phase = 0;
              fwload_nib = -1;
              fwload_count = 0;
              Serial.println("fwcard: send the image as hex bytes, then # and 8 hex crc32 + 8 hex length");
            } else {
              Serial.println("fwcard: cannot start (card serving on)");
            }
            break;
          case 'M':  // arm/disarm serving FWCARD.BIN at every boot
            OC::PresetBus::FwCardArm(!OC::PresetBus::FwCardArmed());
            break;
          case 'k':  // toggle 0x50 card serving (WPM-less bus only; hard-gated)
            if (CalRoutinePorts::CalRunActive() && CalRec::ConsoleCommandBlockedDuringRun('k')) {
              Serial.println("card serving: refused, a Cal Routine run is open (CALR,BUSY_CAL)");
              break;
            }
            OC::PresetBus::CardServeEnable(!OC::PresetBus::CardServing());
            break;
          case 'B':
            OC::PresetBus::SetVerbose(!OC::PresetBus::Verbose());
            Serial.printf("PresetBus verbose = %d\n", OC::PresetBus::Verbose());
            break;
          case 'm':  // master BACKUP from a foreign module (address: see above)
            if (CalRoutinePorts::CalRunActive()) {
              Serial.println("master backup: refused, a Cal Routine run is open (CALR,BUSY_CAL)");
              break;
            }
            Serial.println("master backup: type 2 hex digits for the target "
                           "module address");
            master_addr_pending = true;
            master_addr_digits = 0;
            master_addr_value = 0;
            break;
          case 'q':  // master QUERY at a foreign module: "who are you?"
            Serial.println("query: type 2 hex digits for the module address "
                           "to identify");
            query_addr_pending = true;
            query_addr_digits = 0;
            query_addr_value = 0;
            break;
          case 'c': OC::PresetBus::DumpCard(); break;  // hex-dump the last capture
          case 'w':  // patch one byte in the resident card image: 4 hex
                     // digits offset + 2 hex digits value, no bus traffic
            if (CalRoutinePorts::CalRunActive() && CalRec::ConsoleCommandBlockedDuringRun('w')) {
              Serial.println("patch: refused, a Cal Routine run is open (CALR,BUSY_CAL)");
              break;
            }
            Serial.println("patch: type 4 hex digits for the offset, then "
                           "2 hex digits for the new byte value");
            patch_pending = true;
            patch_digits = 0;
            patch_offset = 0;
            patch_value = 0;
            break;
          case 'x':  // MasterRestore() the resident card image to a module.
                     // 2 hex digits for the address; press 'x' + the SAME
                     // 2 digits again within 3s to actually fire.
            if (CalRoutinePorts::CalRunActive()) {
              Serial.println("master restore: refused, a Cal Routine run is open (CALR,BUSY_CAL)");
              break;
            }
            Serial.println("master restore: type 2 hex digits for the "
                           "target module address");
            restore_addr_pending = true;
            restore_addr_digits = 0;
            restore_addr_value = 0;
            break;
          case 'y':  // browser bridge status; toggles the fallback usbMIDI poll
            OC::Bus200eBridgeUsb::SetPolling(!OC::Bus200eBridgeUsb::Polling());
            Serial.printf("bridge fallback poll = %s (leave OFF under any app "
                          "that reads USB MIDI itself)\n",
                          OC::Bus200eBridgeUsb::Polling() ? "ON" : "off");
            OC::Bus200eBridgeUsb::DebugDump();
            break;
          case 'r': {  // print LittleFS CRASH.LOG (bench diagnostic, one-off)
            File f = PhzConfig::myfs.open("CRASH.LOG", FILE_READ);
            if (!f) {
              Serial.println("CRASH.LOG: not present");
              break;
            }
            Serial.printf("--- CRASH.LOG (%lu bytes) ---\n",
                          (unsigned long)f.size());
            while (f.available()) Serial.write(f.read());
            Serial.println("\n--- end CRASH.LOG ---");
            f.close();
            break;
          }
          case 'V':  // LOCAL save to slot NN -- this module only, no bus
            Serial.println("local save: type 2 decimal digits (00-29)");
            lsave_pending = true; lsave_digits = 0; lsave_value = 0;
            break;
          case 'N':  // LOCAL recall of slot NN -- this module only, no bus
            Serial.println("local recall: type 2 decimal digits (00-29)");
            lrecall_pending = true; lrecall_digits = 0; lrecall_value = 0;
            break;
          case 'S':  // broadcast SAVE to slot NN (2 decimal digits, 00-29)
            Serial.println("broadcast save: type 2 decimal digits for the "
                           "target slot (00-29)");
            save_slot_pending = true;
            save_slot_digits = 0;
            save_slot_value = 0;
            break;
          case 'R':  // broadcast RECALL from slot NN (2 decimal digits, 00-29)
            Serial.println("broadcast recall: type 2 decimal digits for the "
                           "target slot (00-29)");
            recall_slot_pending = true;
            recall_slot_digits = 0;
            recall_slot_value = 0;
            break;
          case 'G': {  // set the RTC: unix seconds (local), then Enter
            // The RTC has no battery, so it powers up at 2019-01-01 and every file
            // timestamp becomes uptime wearing a date. setup() corrects that from
            // the build time, but only when the clock reads EARLIER than the build.
            // A clock wrong in the other direction -- a UTC epoch handed to a part
            // that reads it as local, say -- is indistinguishable from one that is
            // simply right and later, so it needs saying explicitly. This is that.
            Serial.println("rtc: type unix seconds (local) then Enter");
            char rbuf[16];
            size_t rn = 0;
            Serial.setTimeout(10000);
            uint32_t deadline = millis() + 10000;
            while (rn < sizeof(rbuf) - 1 && millis() < deadline) {
              int ch = Serial.read();
              if (ch < 0) { delay(2); continue; }
              if (ch == '\r' || ch == '\n') break;
              if (ch < '0' || ch > '9') { rn = 0; break; }
              rbuf[rn++] = (char)ch;
            }
            rbuf[rn] = 0;
            if (rn == 0) { Serial.println("rtc: cancelled"); break; }
            const uint32_t rt = (uint32_t)strtoul(rbuf, nullptr, 10);
            if (rt < 1700000000UL) { Serial.println("rtc: refusing a value before 2023"); break; }
            Teensy3Clock.set(rt);
            Serial.printf("rtc: set to %lu\n", (unsigned long)rt);
            break;
          }
          case 'W':  // send a RAW general-call frame: hex bytes then Enter
            // Example is a QUERY: read-only, addressed, and the exact frame
            // Bus200eBuildQueryFrame already sends, so it is known-good on a
            // real bus. It used to be a block-move (cmd 0x07), which was a bad
            // first thing to hand someone twice over: that opcode is broadcast
            // with no address check, is gated only by remote-enable, and
            // rewrites flash on every module that hears it -- the decoded
            // reference for the 259e says in as many words to stay away from
            // 0x07 and 0x08 on a live bus. The example was also malformed: seven
            // bytes carrying a length byte of 0x04, and only three of the four
            // arguments cmd 0x07 reads.
            Serial.println("rawframe: type hex bytes then Enter/space to send "
                           "on the general call, e.g. 045C221AFF (QUERY the "
                           "251e at 0x5C -- read-only). Odd nibble count or a "
                           "non-hex char cancels.");
            Serial.println("  byte 0 is nBytes = total - 1; then dest, src 0x22,"
                           " cmd, args.");
            Serial.println("  EXPERT: back up first. A bad frame can hang a "
                           "module, and 0x07/0x08 rewrite the preset bank of "
                           "EVERY remote-enabled module on the bus.");
            rawframe_pending = true;
            rawframe_len = 0;
            rawframe_nib = 0;
            break;
#endif
          // destructive keys need a second press within 3s ('pew!' stops
          // robots typing garbage; this stops human typos)
          case 'C':
            if (millis() - destructive_arm_ms < 3000 && destructive_arm_key == 'C') {
              destructive_arm_ms = 0;
              Serial.println("Resetting Config File!!");
              PhzConfig::clear_config();
              PhzConfig::save_config();
            } else {
              destructive_arm_ms = millis();
              destructive_arm_key = 'C';
              Serial.println("'C' RESETS the config - press 'C' again within 3s");
            }
            break;
#ifdef CVMETER_ENABLED
          // bench CV meter: stream, DAC hold, input calibration, frequency
          // counter. Arguments and the calibration dialog: CvMeter::Consume.
          case 'v':
          case 'd':
          case 'Q':
          case 'n':
            OC::CvMeter::Command((char)cmd);
            break;
#endif
          case 't': SelfTest(); break;  // one-shot system health report
#if defined(ARDUINO_TEENSY41)
          // 259e calibration module, read-only: =<aa>s status, =<aa>r record,
          // =<aa>a0/a1 ADC words. Every letter is taken, so '='. The arguments
          // are consumed before this switch (Cal259Consume).
          case '=': CalRoutinePorts::Cal259Command(); break;
#endif
#if defined(ARDUINO_TEENSY41)
          case 'X': {
            // Force 16 ADC33131D capture restarts, each at a different point
            // in the 3.33 us trigger cycle (a growing step plus up to ~1 us of
            // pseudo-random jitter), so the trigger output is high at some of
            // them. Panel n must still read as firmware n afterwards.
            uint32_t r = micros();
            for (int i = 0; i < 16; ++i) {
              r = r * 1664525u + 1013904223u;
              delayNanoseconds(5000u + uint32_t(i) * 419u + (r >> 22));
              OC::ADC::Realign();
            }
            Serial.printf("ADC,REALIGN,count=%lu\r\n", (unsigned long)OC::ADC::realign_count());
            break;
          }
#endif
          case 'T': {  // real-time budget report; 'T' again within 3s resets
            static uint32_t last_T_ms = 0;
            const uint32_t now = millis();
            const bool reset = last_T_ms && now - last_T_ms < 3000;
#if defined(ARDUINO_TEENSY41)
            Serial.printf("adc capture: realigns=%lu (restarts after a data overrun, or 'X'; 0 is normal)\n",
                          (unsigned long)OC::ADC::realign_count());
#endif
            OC::RT::Report(reset);
            last_T_ms = reset ? 0 : now;
            break;
          }
#if defined(XENO_CODEC_AUDIO) && defined(AUDIO_DEBUG_CLASS)
          case 'O':  // audio graph update order: which cables run backwards
            OC::AudioGraph::Report(Serial);
            break;
          case 'U':  // rewrite the update list into dependency order
            OC::AudioGraph::Reorder(&Serial);
            break;
#endif
#ifdef XENO_CODEC_AUDIO
          case 'Y': {  // round-trip latency; needs AUDIO OUT jumped to IN
            using namespace OC::LoopbackProbe;
            state = IDLE;
            t_out = t_in = 0;
            state = ARMED;
            // Bounded wait. 100 ms is ~37 audio blocks; anything that has
            // not come back by then is not a latency measurement, it is a
            // missing cable.
            const uint32_t deadline = millis() + 100;
            while (state != DONE && millis() < deadline) { /* spin */ }
            if (state != DONE) {
              Serial.println("loopback: no marker returned -- is AUDIO OUT patched to AUDIO IN?");
              state = IDLE;
              break;
            }
            const uint32_t cycles = t_in - t_out;
            const uint32_t per_us = (F_CPU_ACTUAL / 1000000u);
            const uint32_t us = cycles / per_us;
            // AUDIO_SAMPLE_RATE_EXACT is 48000 here, so a block is 2666 us.
            const uint32_t block_us =
                (uint32_t)((1000000ull * AUDIO_BLOCK_SAMPLES) / (uint32_t)AUDIO_SAMPLE_RATE_EXACT);
            Serial.printf("loopback round trip: %lu.%03lu ms (%lu us, %lu cycles)\n",
                          (unsigned long)(us / 1000), (unsigned long)(us % 1000),
                          (unsigned long)us, (unsigned long)cycles);
            Serial.printf("  = %lu.%02lu audio blocks of %lu.%03lu ms\n",
                          (unsigned long)(us / block_us),
                          (unsigned long)(((us % block_us) * 100) / block_us),
                          (unsigned long)(block_us / 1000), (unsigned long)(block_us % 1000));
            Serial.println("  covers TX DMA + DAC + cable + ADC + RX DMA, both ends timed in the DMA ISRs");
            state = IDLE;
            break;
          }
#endif
          case 'K': ButtonWatch(); break;  // name the physical buttons
          case 'a': OC::SwitchToDefaultApp(); break;  // remote: activate Captain
          case 'j':  // press the panel: one more character names the control
            Serial.println("press: l r a b z x y tap, capitals hold, [ ] encL, - + encR");
            press_pending = true;
            break;
          case 'o':  // press a chord: two more characters, modifier then key
            Serial.println("chord: two of l r a b z x y -- modifier then key "
                           "(ar = hold A, push encR: the app switcher)");
            chord_digits = 1;
            break;
          case 'A':  // switch to any app by container index (2 decimal digits)
            Serial.println("app switch: type 2 decimal digits for the index");
            OC::ListApps();
            app_switch_pending = true; app_switch_digits = 0; app_switch_value = 0;
            break;
          case 'f': {  // BENCH TOOL (2026-09-03, Sampler concurrent-voice test):
            // receive a raw file over serial, write straight to SD. No
            // MTP/host client needed -- this is temporary scaffolding to get
            // WAV files onto the card for a bench test, not a shipped
            // feature. Wire protocol, no delimiters: 3 ASCII digits (the
            // file number, "000".."999"), 8 ASCII hex digits (payload length,
            // big-endian text), then exactly that many raw bytes.
            // Prints "FTOK" or "FTFAIL <reason>".
            if (!SDcard_Ready) { Serial.println("FTFAIL no card"); break; }
            // (Do NOT discard queued bytes here: the header usually arrives
            // in the same USB burst as 'f' itself, so it is very often
            // already sitting in the buffer the instant this case starts --
            // an earlier version of this discarded exactly those bytes
            // before ever reading them. Genuinely stale bytes from a prior
            // failed attempt are handled by the drain on the failure path
            // below instead.)
            const uint32_t saved_timeout = 1000;  // Stream default; restored below
            Serial.setTimeout(5000);
            char numbuf[4] = {0};
            const size_t n_got = Serial.readBytes(numbuf, 3);
            bool ok = n_got == 3;
            for (int i = 0; ok && i < 3; ++i) ok = isdigit((unsigned char)numbuf[i]);
            char lenbuf[9] = {0};
            size_t l_got = 0;
            if (ok) { l_got = Serial.readBytes(lenbuf, 8); ok = l_got == 8; }
            for (int i = 0; ok && i < 8; ++i) ok = isxdigit((unsigned char)lenbuf[i]);
            if (!ok) {
              // DEBUG (temporary): show exactly what arrived, not just that
              // it was wrong -- printable bytes as chars, everything else as
              // hex, so a control/garbage byte in the header is visible.
              Serial.printf("FTFAIL bad header: n_got=%u numbuf=[", (unsigned)n_got);
              for (size_t i = 0; i < n_got; ++i)
                isprint((unsigned char)numbuf[i]) ? Serial.write(numbuf[i])
                                                  : Serial.printf("\\x%02X", (unsigned char)numbuf[i]);
              Serial.printf("] l_got=%u lenbuf=[", (unsigned)l_got);
              for (size_t i = 0; i < l_got; ++i)
                isprint((unsigned char)lenbuf[i]) ? Serial.write(lenbuf[i])
                                                  : Serial.printf("\\x%02X", (unsigned char)lenbuf[i]);
              Serial.println("]");
              while (Serial.available()) Serial.read();  // drop whatever else is queued
              Serial.setTimeout(saved_timeout);
              break;
            }
            const uint32_t len = strtoul(lenbuf, nullptr, 16);
            // Sanity cap: nothing this bench test sends is anywhere near
            // this size, and refusing outright beats a multi-hour loop
            // waiting for bytes that were never coming, if the header ever
            // does get misparsed despite the checks above.
            if (len > 2000000UL) {
              Serial.println("FTFAIL length too large");
              Serial.setTimeout(saved_timeout);
              break;
            }
            char fname[12];
            snprintf(fname, sizeof(fname), "%s.WAV", numbuf);
            SD.remove(fname);
            File f = SD.open(fname, FILE_WRITE);
            if (!f) { Serial.println("FTFAIL open"); Serial.setTimeout(saved_timeout); break; }
            // Header parsed and file opened -- explicitly hand back to the
            // sender before it sends a single payload byte. The small USB-
            // CDC RX ring buffer overflows (silently, oldest bytes lost) if
            // the sender blasts header+payload as one continuous stream
            // faster than loop() drains it; this handshake keeps the
            // payload from ever starting until we're actually ready to
            // drain it chunk by chunk.
            Serial.println("FTGO");
            uint32_t remaining = len;
            uint8_t buf[512];
            while (remaining && ok) {
              watchdog_feed();
              const size_t chunk = remaining < sizeof(buf) ? remaining : sizeof(buf);
              const size_t n = Serial.readBytes((char *)buf, chunk);
              if (n != chunk) { ok = false; break; }
              f.write(buf, n);
              remaining -= n;
            }
            watchdog_feed();
            f.close();
            watchdog_feed();
            Serial.setTimeout(saved_timeout);
            Serial.printf("%s %s (%lu bytes)\n", ok ? "FTOK" : "FTFAIL short",
                          fname, (unsigned long)(len - remaining));
            break;
          }
          case 'l':
            Serial.println(" -=- LittleFS -=- ");
            PhzConfig::listFiles();
            break;
          case 's':
            Serial.println(" -=- SD Card -=- ");
            PhzConfig::listFiles(SD);
            break;
          case 'h': {
            // LittleFS health: what one open() costs right now, and why.
            // Recall and save timings drifted 3-5x slower across a crash
            // loop that appended dozens of CrashReports; this is the number
            // that says whether the root metadata log is the reason.
            Serial.println(" -=- LittleFS health -=- ");
            const uint32_t t0 = micros();
            int opened = 0;
            for (int i = 0; i < 10; ++i) {
              File f = PhzConfig::myfs.open(PhzConfig::CONFIG_FILENAME, FILE_READ);
              if (f) { ++opened; f.close(); }
            }
            const uint32_t per_open_us = (micros() - t0) / 10;
            const uint32_t log = PhzConfig::myfs.rootLogBytes();
            const uint32_t cap = PhzConfig::myfs.metadataMax();
            Serial.printf("open(%s): %lu us each (%d/10 ok)\n",
                          PhzConfig::CONFIG_FILENAME, (unsigned long)per_open_us, opened);
            const uint32_t block = PhzConfig::myfs.blockBytes();
            Serial.printf("root metadata log: %lu bytes used, compacts at %lu\n",
                          (unsigned long)log, (unsigned long)(cap ? cap : block));
            Serial.printf("blocks: %lu / %lu used (%lu KB each)\n",   // no %llu on Teensy printf
                          (unsigned long)(PhzConfig::myfs.usedSize() / block),
                          (unsigned long)(PhzConfig::myfs.totalSize() / block),
                          (unsigned long)(block >> 10));
            break;
          }
          case 'F':
            if (millis() - destructive_arm_ms >= 3000 || destructive_arm_key != 'F') {
              destructive_arm_ms = millis();
              destructive_arm_key = 'F';
              Serial.println("'F' ERASES ALL LittleFS files - press 'F' again within 3s");
              break;
            }
            destructive_arm_ms = 0;
            Serial.println("!! ERASING ALL FILES on LittleFS !!");
            // worst-case format outlives the 128s watchdog: timer-fed
            watchdog_feed_during([] { PhzConfig::eraseFiles(); });
            break;
          case 'Z':
            // Drop into HalfKay so the host can flash us, WITHOUT anybody
            // touching the module.
            //
            // This board is mounted with the Teensy's PROGRAM button
            // unreachable, so the only way into the bootloader was the
            // front panel (SETTINGS -> Reflash). That is fine at a bench
            // and impossible from the Orin, which is where every build
            // actually comes from -- a deploy that needs a human to walk
            // over is a deploy that does not happen. docs/bench-console.md
            // and FAQ.md both still say "press the PROGRAM button"; they
            // are inherited from upstream hardware that exposes one.
            //
            // Same double-press guard as C and F: this stops the
            // instrument dead until something re-flashes it, which mid-set
            // would be the worst possible surprise.
            if (millis() - destructive_arm_ms >= 3000 || destructive_arm_key != 'Z') {
              destructive_arm_ms = millis();
              destructive_arm_key = 'Z';
              Serial.println("'Z' REBOOTS to the bootloader (stops playing) "
                             "- press 'Z' again within 3s");
              break;
            }
            destructive_arm_ms = 0;
            Serial.println("rebooting into HalfKay -- run teensy_loader_cli now");
            Serial.flush();
            delay(50);          // let the line reach the host before USB drops
            _reboot_Teensyduino_();
            break;
#endif

            // TODO:
          case '+':
          case '-':
            // simulate UP and DOWN buttons
            break;
          case '[':
          case ']':
            // simulate Encoder button press
            break;
#if defined(ARDUINO_TEENSY41) && defined(PRESET_BUS)
          // commander mode: bus-wide preset ops (every module + local engine)
          case '<': OC::PresetBus::BroadcastRecall(0); break;
          case '>': OC::PresetBus::BroadcastSave(0); break;
          case ',': OC::PresetBus::BroadcastRecall(1); break;
          case '.': OC::PresetBus::BroadcastSave(1); break;
#else
          case ',':
          case '.':
            // simulate Left Encoder turn
            break;
          case '<':
          case '>':
            // simulate Right Encoder turn
#endif
            break;
#endif
          default:
            capreq = true;
            break;
        }
      } while (Serial.available() > 0);
      if (capreq) {
        display::frame_buffer.capture_request();
        cap_idx = 0;
      }
    }

    // check for frame buffer to have capture data ready
    const uint8_t *capture_data = display::frame_buffer.captured();
    if (capture_data && cap_send_time > 950) {
      cap_send_time = 0;
      capture_data += cap_idx; // start where we left off

      // limit to n bytes every 950 micros
      const size_t chunk_size = 32;
      for (size_t i=0; i < chunk_size; i++) {
        uint8_t n = *capture_data++;
        if (n < 16) Serial.print("0");
        Serial.print(n, HEX);

        if (++cap_idx >= display::frame_buffer.kFrameSize) {
          // we're done sending this one
          Serial.println();
          Serial.flush();
          cap_idx = 0;
          display::frame_buffer.capture_retire();
          break;
        }
      }
    }

  }
}


