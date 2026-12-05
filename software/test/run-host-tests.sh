#!/usr/bin/env bash
# Every host suite, in one place.
#
# This exists because CI and the bench had drifted apart. The bench ran a
# hand-maintained copy of the list, the two disagreed about both the suites
# and the warnings, and two real bugs went to main green because of it: a
# sign-compare GCC rejects and clang does not, and a test overrunning its own
# array, which only corrupted anything under GCC's layout. CI, the sanitizer
# job and whoever is sitting at the module now run this same file.
#
#   ./run-host-tests.sh              normal build, what CI gates on
#   SAN=1 ./run-host-tests.sh        AddressSanitizer + UBSan, aborts on any
#
# CXX overrides the compiler. Exits non-zero on the first failure.
set -e
cd "$(dirname "$0")"
mkdir -p build

CXX=${CXX:-g++}
# -Wsign-compare is named explicitly: GCC has it in -Wall for C++, Apple clang
# only in -Wextra. Without it the bench cannot reproduce a CI failure.
WARN="-std=c++17 -Wall -Wsign-compare -Werror"

if [ "${SAN:-0}" = "1" ]; then
  OPT="-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all"
  TAG="san_"
else
  OPT="-O2"
  TAG=""
fi

# suite <name> [extra sources / flags ...]
suite_count=0
suite() {
  local name="$1"; shift
  suite_count=$((suite_count + 1))
  printf '\n--- %s%s ---\n' "$TAG" "$name"
  # shellcheck disable=SC2086
  $CXX $WARN $OPT -o "build/${TAG}${name}" "${name}.cpp" "$@"
  "./build/${TAG}${name}"
}

# The module's snprintf (newlib-nano, no -u _printf_float) prints NOTHING for %f,
# %e, %g: a field formatted with one is blank on the OLED and in the console while
# every host test, whose libc prints floats, passes. Sources that format text on
# the module must use ScopeFmt::Fixed (src/ScopeFmt.h). The first check greps the
# files below for a float conversion in a format string; the second is the
# nofloat_printf.h shim on the formatter suites (snprintf aborts on one).
float_guard() {
  local files="../src/Scope*.h ../src/Scope*.cpp ../src/ClockStats.h ../src/ClockStats.cpp ../src/apps/ScopeApp.h"
  local bad
  # code only: a format string is "...%[flags][width][.prec][l]f...", comments are dropped first
  bad=$(for f in $files; do sed -e 's://.*$::' "$f" | grep -nE '"[^"]*%[-+ #0-9.*]*(l|L|z)?[fFeEgGaA]' | sed "s:^:$f\::"; done)
  # the console handler lives in Main.cpp among a lot of older code: only its own span
  bad="$bad$(awk '/static bool FreqConsoleByte/,/^}/' ../src/Main.cpp | sed -e 's://.*$::' | grep -nE '"[^"]*%[-+ #0-9.*]*(l|L|z)?[fFeEgGaA]' | sed 's:^:Main.cpp FreqConsoleByte\::')"
  if [ -n "$bad" ]; then
    echo "float conversion in a format string (blank on the module; use ScopeFmt::Fixed):"
    echo "$bad"
    return 1
  fi
  echo "float-printf guard: no %f/%e/%g in the Scope and counter sources"
}
float_guard

# RAM2 heap guards, on source text because the firmware classes need the Audio
# library and cannot be built on the host.
#  1. The crossfade tables are constexpr flash (src/Audio/XfadeTable.h). A
#     per-instance `new float[...]` / malloc in these two classes would put 16 KB
#     of RAM2 heap per instance back, which the unit tests of the table cannot see.
#  2. The Sampler decides where its read-ahead buffers go in exactly one place,
#     SamplerMath::PreferPsramBuffers (opt-in AND chip fitted). A literal
#     setBufferInPSRAM(true), or a second call site, would bypass the no-PSRAM
#     guarantee.
heap_guard() {
  local bad="" f
  for f in ../src/Audio/AudioDelayExtF32.h ../src/Audio/AudioTweightyF32.h; do
    bad="$bad$(sed -e 's://.*$::' "$f" | grep -nE '\bnew\b[^;]*float|vector *<[^>]*float|\bmalloc\(|\bcalloc\(|extmem_(m|c)alloc\(' | sed "s:^:$f\::")"
  done
  if [ -n "$bad" ]; then
    echo "heap allocation in a crossfade-table class (use XfadeLut::kTable):"
    echo "$bad"
    return 1
  fi
  # The table must stay in flash: without section .progmem + externally_visible
  # the linker script (and LTO) put it in DTCM, 16 KB of the scarcest RAM.
  if ! grep -q 'section(".progmem"), externally_visible' ../src/Audio/XfadeTable.h; then
    echo "XfadeTable.h: kTable must carry section(\".progmem\"), externally_visible (else it lands in DTCM)"
    return 1
  fi
  local calls
  calls=$(sed -e 's://.*$::' ../src/apps/SamplerApp.h | grep -c 'setBufferInPSRAM(')
  if [ "$calls" != "1" ] || ! sed -e 's://.*$::' ../src/apps/SamplerApp.h \
      | grep -q 'setBufferInPSRAM(SamplerMath::PreferPsramBuffers(SamplerAppNS::kPsramOptIn, external_psram_size))'; then
    echo "SamplerApp.h must call setBufferInPSRAM once, through SamplerMath::PreferPsramBuffers"
    return 1
  fi
  # The opt-in constant: true only under the define, false in the #else branch.
  local optin
  optin=$(sed -e 's://.*$::' ../src/apps/SamplerApp.h | grep -B1 'kPsramOptIn = ' | tr -d '\n ')
  if [ "$optin" != '#ifdefXENO_SAMPLER_PSRAMinlineconstexprboolkPsramOptIn=true;#elseinlineconstexprboolkPsramOptIn=false;' ]; then
    echo "SamplerApp.h: kPsramOptIn must be true only under XENO_SAMPLER_PSRAM and false in the #else branch"
    return 1
  fi
  echo "heap guard: no heap table in Tweighty/Delay; Sampler PSRAM choice is gated"
}
heap_guard

suite test_bus200e                  ../src/PresetBus200e.cpp
suite test_bus200e_master           ../src/Bus200eMaster.cpp ../src/PresetBus200e.cpp
suite test_bus200e_sysex            ../src/Bus200eSysEx.cpp
suite test_bus200e_bridge           ../src/Bus200eBridge.cpp ../src/Bus200eModXfer.cpp ../src/Bus200eSysEx.cpp
suite test_bus200e_modxfer          ../src/Bus200eModXfer.cpp ../src/Bus200eSysEx.cpp
suite test_buscard                  ../src/PresetBusCard.cpp -DBUSCARD_TEST_HOOKS
suite test_csr_capture              ../src/Bus200eMaster.cpp ../src/PresetBus200e.cpp ../src/PresetBusCard.cpp
suite test_midi_types
suite test_miditxring
suite test_rtstats
suite test_defer_ring
suite test_heap_walk
suite test_preset_stage
suite test_card_sectors
suite test_audio_graph_order
suite test_f32_int_convert
suite test_arp_engine
suite test_linn_engine
suite test_linn_rxring
suite test_linn_clock
suite test_audio_graph_topo
suite test_fade
suite test_xfade_table
suite test_buchla251e_slot_codec    -I host_stubs ../src/Buchla251eSlotCodec.cpp \
                                    ../src/Buchla251eGenerator.cpp ../src/src/extern/bjorklund.cpp
suite test_buchla251e_recorder      ../src/Buchla251eSlotCodec.cpp ../src/Buchla251eRecorder.cpp
suite test_buchla259e_slot_codec    ../src/Buchla259eSlotCodec.cpp
suite test_buchla227e_slot_codec    ../src/Buchla227eSlotCodec.cpp
suite test_buchla200e_module_table  ../src/Buchla200eModuleTable.cpp
suite test_buchla200e_fw_versions   ../src/Buchla200eFwVersions.cpp
suite test_buchla200e_write_guard   ../src/Buchla200eWriteGuard.cpp
suite test_buchla200e_uigate        ../src/Buchla200eUiGate.cpp
suite test_buchla251e_editgenrec    -I host_stubs ../src/Buchla251eSlotCodec.cpp \
                                    ../src/Buchla251eGenerator.cpp ../src/Buchla251eRecorder.cpp \
                                    ../src/src/extern/bjorklund.cpp
suite test_tweighty_transport       ../src/TweightyTransport.cpp
suite test_tweighty_tap_phase       ../src/TweightyTapPhase.cpp
suite test_scope_sources            ../src/ScopeSources.cpp ../src/ScopeSettings.cpp ../src/ScopeRange.cpp
suite test_scope_ring
suite test_scope_range              ../src/ScopeRange.cpp
suite test_scope_trigger            ../src/ScopeTrigger.cpp
suite test_scope_fft                ../src/ScopeFft.cpp
suite test_scope_decim            -pthread ../src/ScopeFft.cpp
suite test_scope_freq
suite test_scope_fmt
suite test_fwcard_screen
suite test_xy_chord
suite test_buscap_core
suite test_bus_debug
suite test_debug_test_sender
suite test_bus_release
suite test_bus_thru_defaults
suite test_etx_stale_fef
suite test_tune_store
suite test_osc_tune
suite test_osc_tune_glue
suite test_linn_no_bus
suite test_linn_resume_handback
suite test_tune_everywhere
suite test_scope_freq_line          -include host_stubs/nofloat_printf.h ../src/ScopeFreqLine.cpp
suite test_scope_freq_service       -pthread ../src/ScopeFreqService.cpp ../src/ScopeFreqLine.cpp ../src/ScopeSources.cpp
suite test_scope_freq_console       ../src/ScopeFreqConsole.cpp
suite test_clock_stats              -include host_stubs/nofloat_printf.h ../src/ClockStats.cpp
suite test_sampler_math             ../src/SamplerMath.cpp
suite test_sample_convert
suite test_preset_op_queue
suite test_cvmeter_math             ../src/CvMeterMath.cpp
suite test_calroutine_math          ../src/CalRoutineMath.cpp ../src/CvMeterMath.cpp
suite test_usbtmc                   ../src/UsbTmc.cpp
suite test_app_folders              ../src/OC_app_folders.cpp
suite test_input_curve_store        ../src/InputCurveStore.cpp
suite test_adc_slot_map             ../src/CvMeterMath.cpp ../src/InputCurveStore.cpp
suite test_input_cal                ../src/InputCal.cpp ../src/CalRoutineMath.cpp \
                                    ../src/CvMeterMath.cpp ../src/InputCurveStore.cpp
suite test_calrec                   ../src/CalRec.cpp
suite test_cal259e_bus              ../src/Cal259eBus.cpp ../src/CalRec.cpp
suite test_calroutine_measure       ../src/CalRoutineMeasure.cpp \
                                    ../src/CalRoutineMath.cpp ../src/CvMeterMath.cpp ../src/UsbTmc.cpp
suite test_cal259e_flow             ../src/Cal259eFlow.cpp ../src/Cal259eBus.cpp ../src/CalRec.cpp \
                                    ../src/CalRoutineMeasure.cpp ../src/CalRoutineMath.cpp \
                                    ../src/CvMeterMath.cpp ../src/UsbTmc.cpp
suite test_cal259e_backup           ../src/Cal259eBackup.cpp ../src/Cal259eFlow.cpp ../src/Cal259eBus.cpp \
                                    ../src/CalRec.cpp ../src/CalRoutineMeasure.cpp \
                                    ../src/CalRoutineMath.cpp ../src/CvMeterMath.cpp ../src/UsbTmc.cpp
suite test_cal259e_hold
suite test_cal259e_text             ../src/Cal259eText.cpp ../src/Cal259eBackup.cpp ../src/Cal259eFlow.cpp \
                                    ../src/Cal259eBus.cpp ../src/CalRec.cpp ../src/CalRoutineMeasure.cpp \
                                    ../src/CalRoutineMath.cpp ../src/CvMeterMath.cpp ../src/UsbTmc.cpp
# The 259e write path is unreachable in the firmware (Cal259eFlow::kAllowWrite is
# false until a real write is proven on a bench 259e and the target scale is proven;
# kAllowCompaction is false until a tested restore path for CAL259BK.BIN exists). Their
# code and tests are kept alive by building the same suite with the constants on. The
# plain build above runs the read-only half and the write-disabled checks.
flow_variant() {  # <label> <define>
  suite_count=$((suite_count + 1))
  printf '\n--- %stest_cal259e_flow (%s) ---\n' "$TAG" "$1"
  # shellcheck disable=SC2086
  $CXX $WARN $OPT "$2" -o "build/${TAG}test_cal259e_flow_$3" \
    test_cal259e_flow.cpp ../src/Cal259eFlow.cpp ../src/Cal259eBus.cpp ../src/CalRec.cpp \
    ../src/CalRoutineMeasure.cpp ../src/CalRoutineMath.cpp ../src/CvMeterMath.cpp ../src/UsbTmc.cpp
  "./build/${TAG}test_cal259e_flow_$3"
}
flow_variant "CAL259E_ALLOW_WRITE=0 (stays read-only)" -DCAL259E_ALLOW_WRITE=0 write0
flow_variant "CAL259E_ALLOW_COMPACTION=0 (stays read-only)" -DCAL259E_ALLOW_COMPACTION=0 compaction0
flow_variant "CAL259E_ALLOW_WRITE=1" -DCAL259E_ALLOW_WRITE=1 write
flow_variant "CAL259E_ALLOW_COMPACTION=1" -DCAL259E_ALLOW_COMPACTION=1 compaction
# The 251e target (docs/specs/cal-251e.md). Its flow measures with the Xeno's own inputs, so it
# links the input window of CalRoutineFlow.cpp.
suite test_calrec251e               ../src/CalRec251e.cpp ../src/CalRec.cpp
suite test_cal251e_bus              ../src/Cal251eBus.cpp ../src/CalRec.cpp ../src/CalRec251e.cpp
FLOW251_SRCS="test_cal251e_flow.cpp ../src/Cal251eFlow.cpp ../src/Cal251eBus.cpp ../src/CalRec.cpp \
  ../src/CalRec251e.cpp ../src/CalRoutineFlow.cpp ../src/CalRoutineMeasure.cpp \
  ../src/CalRoutineMath.cpp ../src/CvMeterMath.cpp ../src/UsbTmc.cpp"
# Cal251eFlow::kAllowWrite is false in the firmware (CAL251E_ALLOW_WRITE is defined by no shipped
# build file; CI checks). The plain build and the =0 build run the read-only half and the
# write-disabled checks; the =1 build keeps the write path and its tests alive.
flow251_variant() {  # <label> <define> <suffix>
  suite_count=$((suite_count + 1))
  printf '\n--- %stest_cal251e_flow (%s) ---\n' "$TAG" "$1"
  # shellcheck disable=SC2086
  $CXX $WARN $OPT $2 -o "build/${TAG}test_cal251e_flow_$3" $FLOW251_SRCS
  "./build/${TAG}test_cal251e_flow_$3"
}
suite test_cal251e_flow             ../src/Cal251eFlow.cpp ../src/Cal251eBus.cpp ../src/CalRec.cpp \
                                    ../src/CalRec251e.cpp ../src/CalRoutineFlow.cpp \
                                    ../src/CalRoutineMeasure.cpp ../src/CalRoutineMath.cpp \
                                    ../src/CvMeterMath.cpp ../src/UsbTmc.cpp
flow251_variant "CAL251E_ALLOW_WRITE=0 (stays read-only)" -DCAL251E_ALLOW_WRITE=0 write0
flow251_variant "CAL251E_ALLOW_WRITE=1" -DCAL251E_ALLOW_WRITE=1 write
suite test_cal251e_text             ../src/Cal251eText.cpp ../src/Cal251eFlow.cpp ../src/Cal251eBus.cpp \
                                    ../src/CalRec.cpp ../src/CalRec251e.cpp ../src/CalRoutineFlow.cpp \
                                    ../src/CalRoutineMeasure.cpp ../src/CalRoutineMath.cpp \
                                    ../src/CvMeterMath.cpp ../src/UsbTmc.cpp
suite test_calroutine_flow          ../src/CalRoutineFlow.cpp ../src/CalRoutineMeasure.cpp \
                                    ../src/CalRoutineMath.cpp ../src/CvMeterMath.cpp ../src/UsbTmc.cpp

# Counted, not typed: the literal that used to live here said 25 while 26
# suites ran, which is the same hand-maintained-list drift this file exists
# to end.
printf '\n%s%d host suites passed.\n' "$TAG" "$suite_count"
