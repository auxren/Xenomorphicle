#include "TuneScale.h"
#include "OC_config.h"

namespace OC {
// 0 = none, 1 = 1 V/oct, 2 = 1.2 V/oct. Kept beside, not inside,
// AutotuneChannelCalibrationData: T3.2 builds store that struct as is.
uint8_t autotune_scale[DAC_CHANNEL_COUNT];
}  // namespace OC
