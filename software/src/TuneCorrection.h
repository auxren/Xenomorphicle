// Whether an output's oscillator-Tune / autotune table corrects its pitch.
//
// Owner decision 2026-12-04, "on everywhere": the correction is a property of
// the hardware table, not of any app's I/O setting. A physical output whose
// table is valid is corrected in every app until the user Clears it. An app
// may opt single outputs out (LinnStrument does for gate, pulse, pressure...).
// The default is no opt-out. Pure, so the host tests can pin it.
#pragma once
#include <cstdint>

namespace OC {

// phys = physical DAC channel (the index of the table and of IO::Write).
inline bool TuneCorrectionApplies(bool table_valid, uint32_t optout_mask, int phys) {
  return table_valid && !((optout_mask >> phys) & 1u);
}

}  // namespace OC
